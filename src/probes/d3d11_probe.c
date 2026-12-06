/*
 * d3d11_probe.c -- D3D11 proxy/instrumentation probe for MuMu 12 (ANGLE -> D3D11).
 *
 * Purpose: ground truth about whether the emulator's GLES layer (ANGLE, DirectX mode)
 * creates D3D11 depth-stencil resources, on which device/context, and whether those
 * resources are bound/cleared/drawn.  This is the *same* layer ReShade's Generic Depth
 * add-on sees, but recorded directly at the ANGLE -> d3d11.dll boundary.
 *
 * Deployment:
 *   build -> d3d11.dll, copy next to MuMuVMMHeadless.exe (app dir wins DLL search),
 *   REMOVE/rename ReShade's dxgi.dll while probing (avoid hook-order fights),
 *   start emulator + game, then read the log.
 *
 * The DLL forwards the two d3d11.dll exports to the real system module and then
 * patches vtable slots in place (chaining to the original function pointers).
 *
 * No C++ required; builds with mingw-w64 gcc (x86_64) or MSVC.
 */

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <stdlib.h>

/* ------------------------------------------------------------------ config */

/* Log path: %DLSS5_PROBE_LOG% overrides; default %TEMP%\d3d11_probe.log.
 * (No machine-specific path is compiled in; resolved lazily in ensure_init().) */
static char kLogPath[MAX_PATH] = "";
static const int kContentDumpAtDraw = 300;   /* dump depth content at this draw # */
static const int   kSummaryEveryDraws = 300;   /* periodic summary interval          */
static const int   kMaxFirstDrawDumps = 64;    /* cap on first-draw content probes   */

/* --------------------------------------------------------- vtable indices
 * 0..2 = IUnknown, 3..6 = ID3D11DeviceChild (GetDevice, Get/SetPrivateData...).
 * Every index below is cross-checked against the ID3D11DeviceContext4 / ID3D11Device5
 * declaration order in ReShade 6.8.0 (source/d3d11/d3d11_device_context.hpp,
 * d3d11_device.hpp), which mirrors the SDK d3d11.h ABI 1:1 (index = 7 + line offset).
 *
 * ID3D11DeviceContext:  7 VSSetConstantBuffers       8 PSSetShaderResources
 *   9 PSSetShader       10 PSSetSamplers            11 VSSetShader
 *  12 DrawIndexed       13 Draw                      14 Map
 *  15 Unmap             16 PSSetConstantBuffers      17 IASetInputLayout
 *  18 IASetVertexBuffers 19 IASetIndexBuffer         20 DrawIndexedInstanced
 *  21 DrawInstanced     22 GSSetConstantBuffers      23 GSSetShader
 *  24 IASetPrimitiveTopology 25 VSSetShaderResources 26 VSSetSamplers
 *  27 Begin             28 End                       29 GetData
 *  30 SetPredication    31 GSSetShaderResources      32 GSSetSamplers
 *  33 OMSetRenderTargets 34 OMSetRenderTargetsAndUnorderedAccessViews
 *  35 OMSetBlendState   36 OMSetDepthStencilState   37 SOSetTargets
 *  38 DrawAuto          39 DrawIndexedInstancedIndirect 40 DrawInstancedIndirect
 *  41 Dispatch          42 DispatchIndirect          43 RSSetState
 *  44 RSSetViewports    45 RSSetScissorRects         46 CopySubresourceRegion
 *  47 CopyResource      48 UpdateSubresource         49 CopyStructureCount
 *  50 ClearRenderTargetView 51/52 ClearUnorderedAccessViewUint/Float
 *  53 ClearDepthStencilView  54 GenerateMips
 */
#define VTI_PS_SET_SHADER_RESOURCES    8
#define VTI_DRAW_INDEXED              12
#define VTI_DRAW                      13
#define VTI_IASET_INPUT_LAYOUT        17
#define VTI_DRAW_INDEXED_INSTANCED    20
#define VTI_DRAW_INSTANCED            21
#define VTI_VS_SET_SHADER_RESOURCES   25
#define VTI_OM_SET_RENDER_TARGETS     33
#define VTI_OM_SET_RT_AND_UAV         34
#define VTI_DISPATCH                  41
#define VTI_COPY_SUBRESOURCE_REGION   46
#define VTI_COPY_RESOURCE             47
#define VTI_UPDATE_SUBRESOURCE        48
#define VTI_CLEAR_RTV                 50
#define VTI_CLEAR_DEPTH_STENCIL_VIEW  53
#define VTI_EXECUTE_COMMAND_LIST      58

/* ID3D11Device: 3 CreateBuffer, 4 CreateTexture1D, 5 CreateTexture2D,
 * 6 CreateTexture3D, 7/8/9 CreateSRV/UAV/RTV, 10 CreateDepthStencilView,
 * 11 CreateInputLayout ... 26 CreateCounter, 27 CreateDeferredContext. */
#define DVI_CREATE_TEXTURE2D           5
#define DVI_CREATE_DSV                10
#define DVI_CREATE_DEFERRED_CONTEXT   27

/* ------------------------------------------------------------------ logging */

static CRITICAL_SECTION g_cs;
static FILE *g_log = NULL;
static int   g_inited = 0;
static DWORD g_pid = 0;
static long  g_totalDraws = 0;
static long  g_totalTextures = 0;
static int   g_firstDrawDumps = 0;
static long  g_clearRTV = 0, g_updateSub = 0, g_execCmdList = 0, g_dispatch = 0;
static long  g_clearDSV = 0, g_copyRes = 0, g_copySub = 0;
static long  g_totalBinds = 0;

static void log_printf(const char *fmt, ...)
{
    va_list ap;
    if (!g_log)
        return;
    EnterCriticalSection(&g_cs);
    va_start(ap, fmt);
    vfprintf(g_log, fmt, ap);
    va_end(ap);
    fputc('\n', g_log);
    fflush(g_log);
    LeaveCriticalSection(&g_cs);
}

/* ------------------------------------------------------------- callers */
/* RtlCaptureStackBackTrace is exported by kernel32 but not declared in the
 * mingw public headers, so declare it here. */
typedef ULONG(NTAPI *PFN_RtlCaptureStackBackTrace)(ULONG FramesToSkip, ULONG FramesToCapture, PVOID *BackTrace,
                                                   ULONG *BackTraceHash);
static PFN_RtlCaptureStackBackTrace g_capture = NULL;

static void log_callers(const char *tag)
{
    void *frames[8];
    ULONG n, i;
    if (!g_capture)
        g_capture = (PFN_RtlCaptureStackBackTrace)GetProcAddress(GetModuleHandleW(L"kernel32.dll"),
                                                                 "RtlCaptureStackBackTrace");
    if (!g_capture)
        return;
    n = g_capture(2, 6, frames, NULL);
    for (i = 0; i < n; ++i)
    {
        MEMORY_BASIC_INFORMATION mbi;
        char path[MAX_PATH];
        if (VirtualQuery(frames[i], &mbi, sizeof(mbi)) && mbi.AllocationBase &&
            GetModuleFileNameA((HMODULE)mbi.AllocationBase, path, MAX_PATH))
        {
            const char *base = strrchr(path, '\\');
            base = base ? base + 1 : path;
            log_printf("[CALLER] %-22s #%lu %s+0x%llx", tag, (unsigned long)i, base,
                       (unsigned long long)((char *)frames[i] - (char *)mbi.AllocationBase));
        }
    }
}

/* ------------------------------------------------------------------ textures */

typedef struct
{
    ID3D11Texture2D *tex;
    UINT w, h, samples, mips, arraySize;
    DXGI_FORMAT fmt;
    UINT bind, misc, cpu;
    int  isDepth;
    int  bound;       /* times bound as DSV              */
    int  cleared;     /* times cleared                   */
    int  drawn;       /* draws while bound               */
    int  sampled;     /* times bound as SRV              */
    int  contentDumped;
    int  firstDumpDone;
    int  bindDumps;
    long firstDrawSeen;
} TexInfo;

static TexInfo *g_tex = NULL;
static int g_texN = 0, g_texCap = 0;

static TexInfo *tex_find(ID3D11Texture2D *t)
{
    int i;
    for (i = 0; i < g_texN; ++i)
        if (g_tex[i].tex == t)
            return &g_tex[i];
    return NULL;
}

static TexInfo *tex_add(ID3D11Texture2D *t, const D3D11_TEXTURE2D_DESC *d)
{
    TexInfo *ti;
    if (g_texN == g_texCap)
    {
        int ncap = g_texCap ? g_texCap * 2 : 64;
        TexInfo *nt = (TexInfo *)realloc(g_tex, (size_t)ncap * sizeof(TexInfo));
        if (!nt)
            return NULL;
        g_tex = nt;
        g_texCap = ncap;
    }
    ti = &g_tex[g_texN++];
    memset(ti, 0, sizeof(*ti));
    ti->tex = t;
    ti->w = d->Width;
    ti->h = d->Height;
    ti->samples = d->SampleDesc.Count;
    ti->mips = d->MipLevels;
    ti->arraySize = d->ArraySize;
    ti->fmt = d->Format;
    ti->bind = d->BindFlags;
    ti->misc = d->MiscFlags;
    ti->cpu = d->CPUAccessFlags;
    ti->isDepth = (d->BindFlags & D3D11_BIND_DEPTH_STENCIL) != 0;
    return ti;
}

/* ------------------------------------------------------------------ dsv map */

typedef struct
{
    ID3D11DepthStencilView *dsv;
    TexInfo *tex;
} DsvInfo;

static DsvInfo *g_dsv = NULL;
static int g_dsvN = 0, g_dsvCap = 0;

static TexInfo *dsv_find(ID3D11DepthStencilView *v)
{
    int i;
    for (i = 0; i < g_dsvN; ++i)
        if (g_dsv[i].dsv == v)
            return g_dsv[i].tex;
    return NULL;
}

static void dsv_set(ID3D11DepthStencilView *v, TexInfo *tex)
{
    if (g_dsvN == g_dsvCap)
    {
        int ncap = g_dsvCap ? g_dsvCap * 2 : 32;
        DsvInfo *nv = (DsvInfo *)realloc(g_dsv, (size_t)ncap * sizeof(DsvInfo));
        if (!nv)
            return;
        g_dsv = nv;
        g_dsvCap = ncap;
    }
    g_dsv[g_dsvN].dsv = v;
    g_dsv[g_dsvN].tex = tex;
    ++g_dsvN;
}

/* ------------------------------------------------------------------ contexts */

typedef struct
{
    ID3D11DeviceContext *ctx;
    ID3D11DepthStencilView *dsv;
    TexInfo *depthTex;
    long drawsWithDepth;
} CtxState;

static CtxState g_ctx[32];
static int g_ctxN = 0;

static CtxState *ctx_state(ID3D11DeviceContext *c)
{
    int i;
    for (i = 0; i < g_ctxN; ++i)
        if (g_ctx[i].ctx == c)
            return &g_ctx[i];
    if (g_ctxN < (int)(sizeof(g_ctx) / sizeof(g_ctx[0])))
    {
        CtxState *s = &g_ctx[g_ctxN++];
        memset(s, 0, sizeof(*s));
        s->ctx = c;
        return s;
    }
    return NULL;
}

/* ------------------------------------------------------------------ patching */

static HMODULE g_real = NULL;

typedef HRESULT(WINAPI *PFN_CreateDevice)(IDXGIAdapter *, D3D_DRIVER_TYPE, HMODULE, UINT,
                                          const D3D_FEATURE_LEVEL *, UINT, UINT, ID3D11Device **,
                                          D3D_FEATURE_LEVEL *, ID3D11DeviceContext **);
typedef HRESULT(WINAPI *PFN_CreateDeviceSwapChain)(IDXGIAdapter *, D3D_DRIVER_TYPE, HMODULE, UINT,
                                                   const D3D_FEATURE_LEVEL *, UINT, UINT,
                                                   const DXGI_SWAP_CHAIN_DESC *, IDXGISwapChain **,
                                                   ID3D11Device **, D3D_FEATURE_LEVEL *,
                                                   ID3D11DeviceContext **);

static PFN_CreateDevice g_origCreateDevice = NULL;
static PFN_CreateDeviceSwapChain g_origCreateDeviceSwapChain = NULL;

/* device vtable */
typedef HRESULT(WINAPI *PFN_CreateTexture2D)(ID3D11Device *, const D3D11_TEXTURE2D_DESC *,
                                             const D3D11_SUBRESOURCE_DATA *, ID3D11Texture2D **);
typedef HRESULT(WINAPI *PFN_CreateDSV)(ID3D11Device *, ID3D11Resource *, const D3D11_DEPTH_STENCIL_VIEW_DESC *,
                                       ID3D11DepthStencilView **);
typedef HRESULT(WINAPI *PFN_CreateDeferredContext)(ID3D11Device *, UINT, ID3D11DeviceContext **);

static PFN_CreateTexture2D g_origCreateTexture2D = NULL;
static PFN_CreateDSV g_origCreateDSV = NULL;
static PFN_CreateDeferredContext g_origCreateDeferred = NULL;

/* context vtable */
typedef void(WINAPI *PFN_OMSetRenderTargets)(ID3D11DeviceContext *, UINT, ID3D11RenderTargetView *const *,
                                             ID3D11DepthStencilView *);
typedef void(WINAPI *PFN_OMSetRenderTargetsAndUAV)(ID3D11DeviceContext *, UINT,
                                                   ID3D11RenderTargetView *const *, ID3D11DepthStencilView *,
                                                   UINT, UINT, ID3D11UnorderedAccessView *const *, const UINT *);
typedef void(WINAPI *PFN_ClearDSV)(ID3D11DeviceContext *, ID3D11DepthStencilView *, UINT, FLOAT, UINT8);
typedef void(WINAPI *PFN_Draw)(ID3D11DeviceContext *, UINT, UINT);
typedef void(WINAPI *PFN_DrawIndexed)(ID3D11DeviceContext *, UINT, UINT, INT);
typedef void(WINAPI *PFN_DrawInstanced)(ID3D11DeviceContext *, UINT, UINT, UINT, UINT);
typedef void(WINAPI *PFN_DrawIndexedInstanced)(ID3D11DeviceContext *, UINT, UINT, UINT, INT, UINT);
typedef void(WINAPI *PFN_CopyResource)(ID3D11DeviceContext *, ID3D11Resource *, ID3D11Resource *);
typedef void(WINAPI *PFN_CopySubresourceRegion)(ID3D11DeviceContext *, ID3D11Resource *, UINT, UINT, UINT, UINT,
                                                ID3D11Resource *, UINT, const D3D11_BOX *);
typedef void(WINAPI *PFN_PSSetShaderResources)(ID3D11DeviceContext *, UINT, UINT, ID3D11ShaderResourceView *const *);
typedef void(WINAPI *PFN_VSSetShaderResources)(ID3D11DeviceContext *, UINT, UINT, ID3D11ShaderResourceView *const *);
typedef void(WINAPI *PFN_ClearRTV)(ID3D11DeviceContext *, ID3D11RenderTargetView *, const FLOAT *);
typedef void(WINAPI *PFN_UpdateSubresource)(ID3D11DeviceContext *, ID3D11Resource *, UINT, const D3D11_BOX *,
                                            const void *, UINT, UINT);
typedef void(WINAPI *PFN_ExecuteCommandList)(ID3D11DeviceContext *, ID3D11CommandList *, BOOL);
typedef void(WINAPI *PFN_Dispatch)(ID3D11DeviceContext *, UINT, UINT, UINT);

static PFN_OMSetRenderTargets g_origOMSetRT = NULL;
static PFN_OMSetRenderTargetsAndUAV g_origOMSetRTAndUAV = NULL;
static PFN_ClearDSV g_origClearDSV = NULL;
static PFN_Draw g_origDraw = NULL;
static PFN_DrawIndexed g_origDrawIndexed = NULL;
static PFN_DrawInstanced g_origDrawInstanced = NULL;
static PFN_DrawIndexedInstanced g_origDrawIndexedInstanced = NULL;
static PFN_CopyResource g_origCopyResource = NULL;
static PFN_CopySubresourceRegion g_origCopySubresourceRegion = NULL;
static PFN_PSSetShaderResources g_origPSSetSRV = NULL;
static PFN_VSSetShaderResources g_origVSSetSRV = NULL;
static PFN_ClearRTV g_origClearRTV = NULL;
static PFN_UpdateSubresource g_origUpdateSub = NULL;
static PFN_ExecuteCommandList g_origExecCmdList = NULL;
static PFN_Dispatch g_origDispatch = NULL;

static void **g_patchedDevVtbl = NULL;
static void **g_patchedCtxVtbl[64];
static int g_patchedCtxN = 0;

static const char *module_of(const void *addr)
{
    static char path[MAX_PATH];
    MEMORY_BASIC_INFORMATION mbi;
    if (addr && VirtualQuery(addr, &mbi, sizeof(mbi)) && mbi.AllocationBase &&
        GetModuleFileNameA((HMODULE)mbi.AllocationBase, path, MAX_PATH))
        return path;
    return "?";
}

static void patch_slot(void **vtbl, int idx, void *hook, void **orig, const char *name)
{
    DWORD old;
    void **slot = (void **)((char *)vtbl + (size_t)idx * sizeof(void *));
    if (VirtualProtect(slot, sizeof(void *), PAGE_READWRITE, &old))
    {
        if (orig)
            *orig = *slot;
        log_printf("[PATCH] %-32s slot=%2d old=%p mod=%s", name, idx, *slot, module_of(*slot));
        *slot = hook;
        VirtualProtect(slot, sizeof(void *), old, &old);
    }
    else
    {
        log_printf("[PATCH] %-32s slot=%2d FAILED to make writable (err=%lu)", name, idx,
                   (unsigned long)GetLastError());
    }
}

static int ctx_vtbl_seen(void **vtbl)
{
    int i;
    for (i = 0; i < g_patchedCtxN; ++i)
        if (g_patchedCtxVtbl[i] == vtbl)
            return 1;
    if (g_patchedCtxN < (int)(sizeof(g_patchedCtxVtbl) / sizeof(g_patchedCtxVtbl[0])))
        g_patchedCtxVtbl[g_patchedCtxN++] = vtbl;
    return 0;
}

/* ------------------------------------------------------------------ hooks: device */

static void on_context_created(ID3D11DeviceContext *ctx);
static void on_device_created(ID3D11Device *dev, ID3D11DeviceContext *ctx);

static void dump_depth_content(ID3D11DeviceContext *ctx, TexInfo *t, const char *reason)
{
    ID3D11Device *dev = NULL;
    D3D11_TEXTURE2D_DESC d, s;
    ID3D11Texture2D *staging = NULL;
    HRESULT hr;
    D3D11_MAPPED_SUBRESOURCE m;
    float mn = 1e30f, mx = -1e30f, sum = 0.0f, sum2 = 0.0f;
    UINT x, y, step, rows, cols, n = 0, zeros = 0, ones = 0;

    if (t->samples != 1 || t->mips != 1)
    {
        log_printf("[CONTENT] draws=%ld reason=%s tex=%p skipped (samples=%u mips=%u)", g_totalDraws, reason,
                   (void *)t->tex, t->samples, t->mips);
        return;
    }
    t->tex->lpVtbl->GetDesc(t->tex, &d);
    s = d;
    s.Usage = D3D11_USAGE_STAGING;
    s.BindFlags = 0;
    s.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    s.MiscFlags = 0;

    ctx->lpVtbl->GetDevice(ctx, &dev);
    if (!dev || !g_origCreateTexture2D)
    {
        if (dev)
            dev->lpVtbl->Release(dev);
        return;
    }
    hr = g_origCreateTexture2D(dev, &s, NULL, &staging);
    if (FAILED(hr) || !staging)
    {
        log_printf("[CONTENT] draws=%ld reason=%s tex=%p staging create failed hr=0x%08lx fmt=%d %ux%u", g_totalDraws,
                   reason, (void *)t->tex, (unsigned long)hr, (int)d.Format, d.Width, d.Height);
        dev->lpVtbl->Release(dev);
        return;
    }
    g_origCopyResource(ctx, (ID3D11Resource *)staging, (ID3D11Resource *)t->tex);
    hr = ctx->lpVtbl->Map(ctx, (ID3D11Resource *)staging, 0, D3D11_MAP_READ, 0, &m);
    if (SUCCEEDED(hr) && m.pData)
    {
        /* sample up to ~64x64 grid */
        step = d.Width / 64; if (step < 1) step = 1;
        rows = d.Height / 64; if (rows < 1) rows = 1;
        if (rows < 1) rows = 1;
        for (y = 0; y < d.Height; y += rows)
        {
            const BYTE *row = (const BYTE *)m.pData + (size_t)y * m.RowPitch;
            for (x = 0; x < d.Width; x += step)
            {
                float v;
                const BYTE *p = row;
                switch (d.Format)
                {
                case DXGI_FORMAT_D32_FLOAT:
                case DXGI_FORMAT_R32_FLOAT:
                    v = *(const float *)(p + (size_t)x * 4);
                    break;
                case DXGI_FORMAT_D24_UNORM_S8_UINT:   /* 24-bit UNORM depth packed in low 24 bits */
                case 44:                              /* DXGI_FORMAT_R24G8_TYPELESS */
                case 46:                              /* DXGI_FORMAT_R24_UNORM_X8_TYPELESS */
                {
                    UINT u = *(const UINT *)(p + (size_t)x * 4) & 0x00FFFFFFu;
                    v = (float)u / 16777215.0f;
                    break;
                }
                case DXGI_FORMAT_D16_UNORM:
                case DXGI_FORMAT_R16_UNORM:
                    v = (float)(*(const USHORT *)(p + (size_t)x * 2)) / 65535.0f;
                    break;
                default:
                    v = (float)p[x]; /* unknown/8-bit fallback */
                    break;
                }
                if (v < mn) mn = v;
                if (v > mx) mx = v;
                sum += v; sum2 += v * v;
                if (v == 0.0f) ++zeros;
                if (v == 1.0f) ++ones;
                ++n;
            }
        }
        ctx->lpVtbl->Unmap(ctx, (ID3D11Resource *)staging, 0);
        log_printf("[CONTENT] draws=%ld reason=%s tex=%p fmt=%d %ux%u samples=%u  n=%u min=%.6f max=%.6f mean=%.6f var=%.6f zeros=%u ones=%u",
                   g_totalDraws, reason, (void *)t->tex, (int)d.Format, d.Width, d.Height, d.SampleDesc.Count, n,
                   mn, mx, n ? sum / n : 0.0f, (n ? sum2 / n - (sum / n) * (sum / n) : 0.0f), zeros, ones);
    }
    else
    {
        log_printf("[CONTENT] draws=%ld reason=%s tex=%p map failed hr=0x%08lx fmt=%d %ux%u", g_totalDraws, reason,
                   (void *)t->tex, (unsigned long)hr, (int)d.Format, d.Width, d.Height);
    }
    staging->lpVtbl->Release(staging);
    dev->lpVtbl->Release(dev);
}

static void on_texture_created(ID3D11Texture2D *tex, const D3D11_TEXTURE2D_DESC *d)
{
    TexInfo *t;
    if (!d)
        return;
    if (!(d->BindFlags & D3D11_BIND_DEPTH_STENCIL) && d->Format != DXGI_FORMAT_D32_FLOAT &&
        d->Format != DXGI_FORMAT_D24_UNORM_S8_UINT && d->Format != DXGI_FORMAT_D16_UNORM &&
        d->Format != DXGI_FORMAT_D32_FLOAT_S8X24_UINT)
        return; /* only log depth-stencil candidates + depth formats */
    t = tex_add(tex, d);
    ++g_totalTextures;
    if (g_totalTextures == 1)
        log_callers("first-depth-tex");
    log_printf("[CREATE] tex=%p %ux%u fmt=%d samples=%u mips=%u array=%u bind=0x%x misc=0x%x cpu=0x%x depth=%d",
               (void *)tex, d->Width, d->Height, (int)d->Format, d->SampleDesc.Count, d->MipLevels,
               d->ArraySize, d->BindFlags, d->MiscFlags, d->CPUAccessFlags, t ? t->isDepth : -1);
}

static HRESULT WINAPI Hook_CreateTexture2D(ID3D11Device *self, const D3D11_TEXTURE2D_DESC *desc,
                                           const D3D11_SUBRESOURCE_DATA *init, ID3D11Texture2D **out)
{
    HRESULT hr = g_origCreateTexture2D(self, desc, init, out);
    if (SUCCEEDED(hr) && out && *out)
        on_texture_created(*out, desc);
    return hr;
}

static HRESULT WINAPI Hook_CreateDSV(ID3D11Device *self, ID3D11Resource *res,
                                     const D3D11_DEPTH_STENCIL_VIEW_DESC *desc,
                                     ID3D11DepthStencilView **out)
{
    HRESULT hr = g_origCreateDSV(self, res, desc, out);
    if (SUCCEEDED(hr) && out && *out)
    {
        TexInfo *t = tex_find((ID3D11Texture2D *)res);
        dsv_set(*out, t);
        log_printf("[DSV] view=%p res=%p fmt=%d tracked=%d", (void *)*out, (void *)res,
                   desc ? (int)desc->Format : -1, t ? 1 : 0);
    }
    return hr;
}

static HRESULT WINAPI Hook_CreateDeferredContext(ID3D11Device *self, UINT flags, ID3D11DeviceContext **out)
{
    HRESULT hr = g_origCreateDeferred(self, flags, out);
    if (SUCCEEDED(hr) && out && *out)
    {
        log_printf("[CTX] deferred context=%p", (void *)*out);
        on_context_created(*out);
    }
    return hr;
}

/* ------------------------------------------------------------------ hooks: context */

static void log_summary(const char *why)
{
    int i, ndepth = 0, nused = 0, nbound = 0;
    for (i = 0; i < g_texN; ++i)
    {
        if (g_tex[i].isDepth)
        {
            ++ndepth;
            if (g_tex[i].drawn > 0)
                ++nused;
            if (g_tex[i].bound > 0)
                ++nbound;
        }
    }
    log_printf("[SUMMARY] why=%s binds=%ld draws=%ld depthTextures=%d bound=%d usedByDraws=%d | clearRTV=%ld clearDSV=%ld copyRes=%ld copySub=%ld updSub=%ld execList=%ld dispatch=%ld",
               why, g_totalBinds, g_totalDraws, ndepth, nbound, nused, g_clearRTV, g_clearDSV, g_copyRes, g_copySub,
               g_updateSub, g_execCmdList, g_dispatch);
}

static void on_omset(ID3D11DeviceContext *self, ID3D11DepthStencilView *dsv)
{
    CtxState *st = ctx_state(self);
    if (!st)
        return;
    if (st->dsv == dsv)
        return;
    st->dsv = dsv;
    st->depthTex = dsv ? dsv_find(dsv) : NULL;
    ++g_totalBinds;
    if (g_totalBinds % 600 == 0)
        log_summary("binds");
    if (st->depthTex)
    {
        TexInfo *t = st->depthTex;
        ++t->bound;
        log_printf("[BIND] ctx=%p depthView=%p tex=%p fmt=%d %ux%u samples=%u (bind#%d)",
                   (void *)self, (void *)dsv, (void *)t->tex, (int)t->fmt, t->w, t->h, t->samples, t->bound);
        if (t->bound == 1)
            log_callers("first-bind");
        /* Content probe straight off the bind (does not depend on draw hooks firing).
         * bind#1/#2 catch the freshly cleared state, later probes catch steady state. */
        if (t->bindDumps < 20 && (t->bound <= 3 || (t->bound % 200) == 0))
        {
            char why[48];
            ++t->bindDumps;
            sprintf(why, "bind#%d", t->bound);
            dump_depth_content(self, t, why);
        }
    }
}

static void WINAPI Hook_OMSetRenderTargets(ID3D11DeviceContext *self, UINT num, ID3D11RenderTargetView *const *rtvs,
                                           ID3D11DepthStencilView *dsv)
{
    g_origOMSetRT(self, num, rtvs, dsv);
    on_omset(self, dsv);
}

static void WINAPI Hook_OMSetRenderTargetsAndUAV(ID3D11DeviceContext *self, UINT num,
                                                 ID3D11RenderTargetView *const *rtvs, ID3D11DepthStencilView *dsv,
                                                 UINT uavStart, UINT uavNum, ID3D11UnorderedAccessView *const *uavs,
                                                 const UINT *counts)
{
    g_origOMSetRTAndUAV(self, num, rtvs, dsv, uavStart, uavNum, uavs, counts);
    on_omset(self, dsv);
}

static void WINAPI Hook_ClearDSV(ID3D11DeviceContext *self, ID3D11DepthStencilView *dsv, UINT flags, FLOAT depth,
                                 UINT8 stencil)
{
    ++g_clearDSV;
    if (dsv)
    {
        TexInfo *t = dsv_find(dsv);
        if (t)
        {
            ++t->cleared;
            log_printf("[CLEAR] ctx=%p view=%p tex=%p flags=0x%x depth=%.6f stencil=%u",
                       (void *)self, (void *)dsv, (void *)t->tex, flags, depth, stencil);
        }
    }
    g_origClearDSV(self, dsv, flags, depth, stencil);
}

static void on_draw(ID3D11DeviceContext *self)
{
    CtxState *st;
    ++g_totalDraws;
    if (g_totalDraws == 1)
        log_callers("first-draw");
    st = ctx_state(self);
    if (st && st->depthTex)
    {
        TexInfo *t = st->depthTex;
        ++t->drawn;
        ++st->drawsWithDepth;
        if (t->drawn == 1)
        {
            t->firstDrawSeen = g_totalDraws;
            log_printf("[DRAW] FIRST draw with depth tex=%p (globalDraw=%ld) fmt=%d %ux%u",
                       (void *)t->tex, g_totalDraws, (int)t->fmt, t->w, t->h);
        }
        if (!t->firstDumpDone && g_firstDrawDumps < kMaxFirstDrawDumps)
        {
            /* content right at the first draw that uses this depth target:
             * distinguishes "never written" from "valid only in a narrow window" */
            t->firstDumpDone = 1;
            ++g_firstDrawDumps;
            dump_depth_content(self, t, "first-draw");
        }
        if (!t->contentDumped && g_totalDraws >= kContentDumpAtDraw)
        {
            t->contentDumped = 1;
            dump_depth_content(self, t, "steady");
        }
    }
    if (g_totalDraws > 0 && g_totalDraws % kSummaryEveryDraws == 0)
        log_summary("draws");
}
static void WINAPI Hook_Draw(ID3D11DeviceContext *s, UINT vc, UINT vs)
{
    g_origDraw(s, vc, vs);
    on_draw(s);
}
static void WINAPI Hook_DrawIndexed(ID3D11DeviceContext *s, UINT ic, UINT si, INT bv)
{
    g_origDrawIndexed(s, ic, si, bv);
    on_draw(s);
}
static void WINAPI Hook_DrawInstanced(ID3D11DeviceContext *s, UINT vc, UINT inst, UINT vs, UINT is)
{
    g_origDrawInstanced(s, vc, inst, vs, is);
    on_draw(s);
}
static void WINAPI Hook_DrawIndexedInstanced(ID3D11DeviceContext *s, UINT ic, UINT inst, UINT si, INT bv, UINT is)
{
    g_origDrawIndexedInstanced(s, ic, inst, si, bv, is);
    on_draw(s);
}

static void WINAPI Hook_CopyResource(ID3D11DeviceContext *self, ID3D11Resource *dst, ID3D11Resource *src)
{
    TexInfo *td = tex_find((ID3D11Texture2D *)dst);
    TexInfo *ts = tex_find((ID3D11Texture2D *)src);
    ++g_copyRes;
    if (ts || td)
    {
        log_printf("[COPY] ctx=%p dst=%p(srcTracked=%d) src=%p(dstTracked=%d)", (void *)self,
                   (void *)dst, td ? 1 : 0, (void *)src, ts ? 1 : 0);
        if (ts)
            ts->sampled++;
    }
    g_origCopyResource(self, dst, src);
}

static void WINAPI Hook_CopySubresourceRegion(ID3D11DeviceContext *self, ID3D11Resource *dst, UINT dstSub,
                                              UINT dx, UINT dy, UINT dz, ID3D11Resource *src, UINT srcSub,
                                              const D3D11_BOX *box)
{
    TexInfo *td = tex_find((ID3D11Texture2D *)dst);
    TexInfo *ts = tex_find((ID3D11Texture2D *)src);
    ++g_copySub;
    if (ts || td)
    {
        log_printf("[COPYSUB] ctx=%p dst=%p(tracked=%d) src=%p(tracked=%d)", (void *)self, (void *)dst,
                   td ? 1 : 0, (void *)src, ts ? 1 : 0);
        if (ts)
            ts->sampled++;
    }
    g_origCopySubresourceRegion(self, dst, dstSub, dx, dy, dz, src, srcSub, box);
}

/* "who is doing the work" catches: cheap, fixed-signature D3D11 calls whose callers
 * identify the renderer module (libGLESv2/ANGLE vs libRenderer). */
static void WINAPI Hook_ClearRTV(ID3D11DeviceContext *self, ID3D11RenderTargetView *rtv, const FLOAT color[4])
{
    ++g_clearRTV;
    if (g_clearRTV == 1)
        log_callers("ClearRenderTargetView");
    g_origClearRTV(self, rtv, color);
}

static void WINAPI Hook_UpdateSubresource(ID3D11DeviceContext *self, ID3D11Resource *res, UINT sub,
                                          const D3D11_BOX *box, const void *data, UINT rowPitch, UINT depthPitch)
{
    ++g_updateSub;
    if (g_updateSub == 1)
        log_callers("UpdateSubresource");
    g_origUpdateSub(self, res, sub, box, data, rowPitch, depthPitch);
}

static void WINAPI Hook_ExecuteCommandList(ID3D11DeviceContext *self, ID3D11CommandList *list, BOOL restore)
{
    ++g_execCmdList;
    if (g_execCmdList == 1)
        log_callers("ExecuteCommandList");
    g_origExecCmdList(self, list, restore);
}

static void WINAPI Hook_Dispatch(ID3D11DeviceContext *self, UINT x, UINT y, UINT z)
{
    ++g_dispatch;
    if (g_dispatch == 1)
        log_callers("Dispatch");
    g_origDispatch(self, x, y, z);
}

static void WINAPI Hook_PSSetSRV(ID3D11DeviceContext *self, UINT start, UINT num, ID3D11ShaderResourceView *const *srv)
{
    UINT i;
    for (i = 0; srv && i < num; ++i)
    {
        if (srv[i])
        {
            ID3D11Resource *res = NULL;
            srv[i]->lpVtbl->GetResource(srv[i], &res);
            if (res)
            {
                TexInfo *t = tex_find((ID3D11Texture2D *)res);
                if (t)
                {
                    ++t->sampled;
                    if (t->sampled == 1)
                        log_printf("[SRV] depth tex=%p bound as PS shader resource (slot %u)", (void *)t->tex,
                                   start + i);
                }
                res->lpVtbl->Release(res);
            }
        }
    }
    g_origPSSetSRV(self, start, num, srv);
}

static void WINAPI Hook_VSSetSRV(ID3D11DeviceContext *self, UINT start, UINT num, ID3D11ShaderResourceView *const *srv)
{
    UINT i;
    for (i = 0; srv && i < num; ++i)
    {
        if (srv[i])
        {
            ID3D11Resource *res = NULL;
            srv[i]->lpVtbl->GetResource(srv[i], &res);
            if (res)
            {
                TexInfo *t = tex_find((ID3D11Texture2D *)res);
                if (t)
                {
                    ++t->sampled;
                    if (t->sampled == 1)
                        log_printf("[SRV] depth tex=%p bound as VS shader resource (slot %u)", (void *)t->tex,
                                   start + i);
                }
                res->lpVtbl->Release(res);
            }
        }
    }
    g_origVSSetSRV(self, start, num, srv);
}

/* ------------------------------------------------------------------ hook install */

static void on_context_created(ID3D11DeviceContext *ctx)
{
    void **vt;
    /* NOTE: must NOT test g_origOMSetRT here - it is only filled in by patch_slot
     * below, so checking it would always bail out on the first context. */
    if (!ctx || !g_real)
        return;
    vt = (void **)ctx->lpVtbl;
    if (ctx_vtbl_seen(vt))
        return;
    patch_slot(vt, VTI_OM_SET_RENDER_TARGETS, (void *)Hook_OMSetRenderTargets, (void **)&g_origOMSetRT,
               "OMSetRenderTargets");
    patch_slot(vt, VTI_OM_SET_RT_AND_UAV, (void *)Hook_OMSetRenderTargetsAndUAV, (void **)&g_origOMSetRTAndUAV,
               "OMSetRenderTargetsAndUAV");
    patch_slot(vt, VTI_CLEAR_DEPTH_STENCIL_VIEW, (void *)Hook_ClearDSV, (void **)&g_origClearDSV,
               "ClearDepthStencilView");
    patch_slot(vt, VTI_DRAW_INDEXED, (void *)Hook_DrawIndexed, (void **)&g_origDrawIndexed, "DrawIndexed");
    patch_slot(vt, VTI_DRAW, (void *)Hook_Draw, (void **)&g_origDraw, "Draw");
    patch_slot(vt, VTI_DRAW_INSTANCED, (void *)Hook_DrawInstanced, (void **)&g_origDrawInstanced, "DrawInstanced");
    patch_slot(vt, VTI_DRAW_INDEXED_INSTANCED, (void *)Hook_DrawIndexedInstanced,
               (void **)&g_origDrawIndexedInstanced, "DrawIndexedInstanced");
    patch_slot(vt, VTI_COPY_RESOURCE, (void *)Hook_CopyResource, (void **)&g_origCopyResource, "CopyResource");
    patch_slot(vt, VTI_COPY_SUBRESOURCE_REGION, (void *)Hook_CopySubresourceRegion,
               (void **)&g_origCopySubresourceRegion, "CopySubresourceRegion");
    patch_slot(vt, VTI_PS_SET_SHADER_RESOURCES, (void *)Hook_PSSetSRV, (void **)&g_origPSSetSRV, "PSSetShaderResources");
    patch_slot(vt, VTI_VS_SET_SHADER_RESOURCES, (void *)Hook_VSSetSRV, (void **)&g_origVSSetSRV, "VSSetShaderResources");
    patch_slot(vt, VTI_CLEAR_RTV, (void *)Hook_ClearRTV, (void **)&g_origClearRTV, "ClearRenderTargetView");
    patch_slot(vt, VTI_UPDATE_SUBRESOURCE, (void *)Hook_UpdateSubresource, (void **)&g_origUpdateSub,
               "UpdateSubresource");
    patch_slot(vt, VTI_EXECUTE_COMMAND_LIST, (void *)Hook_ExecuteCommandList, (void **)&g_origExecCmdList,
               "ExecuteCommandList");
    patch_slot(vt, VTI_DISPATCH, (void *)Hook_Dispatch, (void **)&g_origDispatch, "Dispatch");
    log_printf("[CTX] patched context vtable=%p", (void *)vt);
}

static void on_device_created(ID3D11Device *dev, ID3D11DeviceContext *ctx)
{
    void **vt;
    if (!dev)
        return;
    vt = (void **)dev->lpVtbl;
    if (g_patchedDevVtbl != vt)
    {
        g_patchedDevVtbl = vt;
        patch_slot(vt, DVI_CREATE_TEXTURE2D, (void *)Hook_CreateTexture2D, (void **)&g_origCreateTexture2D,
                   "CreateTexture2D");
        patch_slot(vt, DVI_CREATE_DSV, (void *)Hook_CreateDSV, (void **)&g_origCreateDSV, "CreateDepthStencilView");
        patch_slot(vt, DVI_CREATE_DEFERRED_CONTEXT, (void *)Hook_CreateDeferredContext,
                   (void **)&g_origCreateDeferred, "CreateDeferredContext");
        log_printf("[DEV] patched device vtable=%p", (void *)vt);
    }
    if (ctx)
        on_context_created(ctx);
}

/* ------------------------------------------------------------------ exports */

static void ensure_init(void)
{
    if (g_inited)
        return;
    EnterCriticalSection(&g_cs);
    if (!g_inited)
    {
        char dir[MAX_PATH];
        DWORD n;
        g_pid = GetCurrentProcessId();
        if (kLogPath[0] == 0)
        {
            DWORD envLen = GetEnvironmentVariableA("DLSS5_PROBE_LOG", kLogPath, MAX_PATH);
            if (envLen == 0)
            {
                if (GetTempPathA(MAX_PATH, kLogPath) == 0)
                    lstrcpynA(kLogPath, ".\\", MAX_PATH);
                lstrcatA(kLogPath, "d3d11_probe.log");
            }
        }
        lstrcpynA(dir, kLogPath, MAX_PATH);
        {
            char *p = strrchr(dir, '\\');
            if (p)
            {
                *p = 0;
                CreateDirectoryA(dir, NULL); /* best effort, parents already exist */
            }
        }
        g_log = fopen(kLogPath, "a");
        if (g_log)
        {
            char exe[MAX_PATH];
            GetModuleFileNameA(NULL, exe, MAX_PATH);
            log_printf("==================== d3d11 probe attach pid=%lu exe=%s ====================",
                       (unsigned long)g_pid, exe);
        }
        g_real = LoadLibraryW(L"C:\\Windows\\System32\\d3d11.dll");
        if (g_real)
        {
            g_origCreateDevice = (PFN_CreateDevice)GetProcAddress(g_real, "D3D11CreateDevice");
            g_origCreateDeviceSwapChain =
                (PFN_CreateDeviceSwapChain)GetProcAddress(g_real, "D3D11CreateDeviceAndSwapChain");
            log_printf("[INIT] real d3d11=%p CreateDevice=%p CreateDeviceAndSwapChain=%p", (void *)g_real,
                       (void *)g_origCreateDevice, (void *)g_origCreateDeviceSwapChain);
        }
        else
        {
            log_printf("[INIT] FATAL: could not load real d3d11.dll (err=%lu)", (unsigned long)GetLastError());
        }
        g_inited = 1;
    }
    LeaveCriticalSection(&g_cs);
}

__declspec(dllexport) HRESULT WINAPI D3D11CreateDevice(
    IDXGIAdapter *pAdapter, D3D_DRIVER_TYPE DriverType, HMODULE Software, UINT Flags,
    const D3D_FEATURE_LEVEL *pFeatureLevels, UINT FeatureLevels, UINT SDKVersion, ID3D11Device **ppDevice,
    D3D_FEATURE_LEVEL *pFeatureLevel, ID3D11DeviceContext **ppImmediateContext)
{
    HRESULT hr;
    ensure_init();
    if (!g_origCreateDevice)
        return E_FAIL;
    hr = g_origCreateDevice(pAdapter, DriverType, Software, Flags, pFeatureLevels, FeatureLevels, SDKVersion,
                            ppDevice, pFeatureLevel, ppImmediateContext);
    if (SUCCEEDED(hr))
    {
        log_printf("[DEV] D3D11CreateDevice ok flags=0x%x featlevel=0x%x dev=%p ctx=%p", Flags,
                   pFeatureLevel ? (unsigned)*pFeatureLevel : 0, ppDevice ? (void *)*ppDevice : NULL,
                   ppImmediateContext ? (void *)*ppImmediateContext : NULL);
        on_device_created(ppDevice ? *ppDevice : NULL, ppImmediateContext ? *ppImmediateContext : NULL);
    }
    else
    {
        log_printf("[DEV] D3D11CreateDevice FAILED hr=0x%08lx flags=0x%x", (unsigned long)hr, Flags);
    }
    return hr;
}

__declspec(dllexport) HRESULT WINAPI D3D11CreateDeviceAndSwapChain(
    IDXGIAdapter *pAdapter, D3D_DRIVER_TYPE DriverType, HMODULE Software, UINT Flags,
    const D3D_FEATURE_LEVEL *pFeatureLevels, UINT FeatureLevels, UINT SDKVersion,
    const DXGI_SWAP_CHAIN_DESC *pSwapChainDesc, IDXGISwapChain **ppSwapChain, ID3D11Device **ppDevice,
    D3D_FEATURE_LEVEL *pFeatureLevel, ID3D11DeviceContext **ppImmediateContext)
{
    HRESULT hr;
    ensure_init();
    if (!g_origCreateDeviceSwapChain)
        return E_FAIL;
    hr = g_origCreateDeviceSwapChain(pAdapter, DriverType, Software, Flags, pFeatureLevels, FeatureLevels, SDKVersion,
                                     pSwapChainDesc, ppSwapChain, ppDevice, pFeatureLevel, ppImmediateContext);
    if (SUCCEEDED(hr))
    {
        log_printf("[DEV] D3D11CreateDeviceAndSwapChain ok flags=0x%x dev=%p ctx=%p swapchain=%p", Flags,
                   ppDevice ? (void *)*ppDevice : NULL, ppImmediateContext ? (void *)*ppImmediateContext : NULL,
                   ppSwapChain ? (void *)*ppSwapChain : NULL);
        on_device_created(ppDevice ? *ppDevice : NULL, ppImmediateContext ? *ppImmediateContext : NULL);
    }
    else
    {
        log_printf("[DEV] D3D11CreateDeviceAndSwapChain FAILED hr=0x%08lx flags=0x%x", (unsigned long)hr, Flags);
    }
    return hr;
}

/* ------------------------------------------------------------------ dllmain */

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID reserved)
{
    (void)inst;
    (void)reserved;
    if (reason == DLL_PROCESS_ATTACH)
    {
        InitializeCriticalSection(&g_cs);
        DisableThreadLibraryCalls(inst);
    }
    else if (reason == DLL_PROCESS_DETACH)
    {
        if (g_log)
        {
            log_summary("detach");
            log_printf("==================== d3d11 probe detach pid=%lu ====================", (unsigned long)g_pid);
            fclose(g_log);
            g_log = NULL;
        }
        DeleteCriticalSection(&g_cs);
    }
    return TRUE;
}
