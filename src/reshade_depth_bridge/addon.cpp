/*
 * depth_bridge.addon64 -- M2 ReShade add-on
 *
 * 从宿主 Vulkan 层（vk_depth_shim）写的命名共享内存 Local\DLSS5DepthShim 读 R32F 深度，
 * 上传到 ReShade 的 D3D11 资源，并每帧把 "DEPTH" 语义绑定指向它。
 * 这样 ReShade.fxh 的 texture DepthBufferTex : DEPTH 以及 Feeder 读到的就是真场景深度。
 *
 * 关键点：必须用 **effect runtime 自己的 device**（D3D11），不能用进程里最后 init 的 device
 * （RenoDX 会创建一个私有 D3D12 device，在它上面建资源会失败/绑不上 D3D11 runtime）。
 *
 * 共享内存协议见 vk_depth_shim/vk_layer.c 的 ShmHeader（与这里逐字节一致）。
 * 构建：powershell -File build.ps1（g++ -static）
 */

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include <reshade.hpp>

using namespace reshade::api;

/* ---- 与层保持一致的共享内存布局 ---- */
#pragma pack(push, 1)
struct ShmHeader {
    volatile LONG frame;
    volatile LONG ready;
    volatile LONG slot;
    uint32_t width, height;
    uint32_t format;        /* 1 = R32F */
    uint32_t reversed;      /* 1 = reversed-Z */
    uint32_t flip_y;        /* 0 = 层已翻转 */
    uint32_t bytes;
    uint32_t reserved[6];
};
#pragma pack(pop)

static const wchar_t *kShmName   = L"Local\\DLSS5DepthShim";
static const uint32_t kShmHeader = 4096u;
static const uint32_t kSlotMax   = 1920u * 1080u * 4u;

/* ---- 运行期可配置的 shim 目录 -------------------------------------------------
   优先级：
     1) 环境变量 DLSS5_SHIM_DIR
     2) 编译期宏 DLSS5_SHIM_DIR_DEFAULT（build.ps1 -BaseDir 注入；默认 C:\DLSS5DepthShim）
     3) DLL 所在目录的上一级 ..\_stage\shim（存在时；便于在源码树里直接调试）
     4) %LOCALAPPDATA%\DLSS5DepthBridge（自动创建）
   发布版不内嵌任何本机绝对路径。 */
static std::string resolve_shim_dir()
{
    char  buf[MAX_PATH] = {0};
    DWORD n = GetEnvironmentVariableA("DLSS5_SHIM_DIR", buf, (DWORD)sizeof(buf));
    if (n > 0 && n < (DWORD)sizeof(buf)) return std::string(buf);

#ifdef DLSS5_SHIM_DIR_DEFAULT
    return std::string(DLSS5_SHIM_DIR_DEFAULT);
#endif

    HMODULE mod = nullptr;
    /* 传本模块内任意地址即可定位“这个 add-on DLL 自己” */
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCSTR>(&kSlotMax), &mod)) {
        char  dll[MAX_PATH] = {0};
        DWORD len = GetModuleFileNameA(mod, dll, (DWORD)sizeof(dll));
        if (len > 0 && len < (DWORD)sizeof(dll)) {
            char *slash = strrchr(dll, '\\');
            if (slash != nullptr) {
                *slash = 0;
                std::string rel = std::string(dll) + "\\..\\_stage\\shim";
                if (GetFileAttributesA(rel.c_str()) != INVALID_FILE_ATTRIBUTES)
                    return rel;
            }
        }
    }

    n = GetEnvironmentVariableA("LOCALAPPDATA", buf, (DWORD)sizeof(buf));
    if (n > 0 && n < (DWORD)sizeof(buf)) {
        std::string dir = std::string(buf) + "\\DLSS5DepthBridge";
        CreateDirectoryA(dir.c_str(), nullptr);   /* 失败也无妨，后面写文件自然不会成功 */
        return dir;
    }
    return std::string(".\\DLSS5DepthBridge");
}

static const std::string g_shim_dir = resolve_shim_dir();

static std::string shim_file(const char *name)
{
    return g_shim_dir + "\\" + name;
}

/* 日志/标记文件路径：随 shim 目录解析，只初始化一次 */
static const std::string g_log_path          = shim_file("depth_bridge.log");
static const std::string g_mv_marker         = shim_file("MV_PROVIDER");
static const std::string g_uniforms_marker   = shim_file("UNIFORMS");
static const std::string g_techniques_marker = shim_file("TECHNIQUES");
static const std::string g_commit_marker     = shim_file("PRESET_COMMIT");
static const std::string g_reload_marker     = shim_file("PRESET_RELOAD");
static const std::string g_dump_marker       = shim_file("UNIFORMS_DUMP");
static const std::string g_state_path        = shim_file("uniform_state.log");
static const std::string g_experiment_marker = shim_file("EXPERIMENT_MV");
static const std::string g_no_upload_marker  = shim_file("NO_UPLOAD");

static const char *const kLogPath            = g_log_path.c_str();
static const char *const kMvMarker           = g_mv_marker.c_str();
static const char *const kUniformsMarker     = g_uniforms_marker.c_str();
static const char *const kTechniquesMarker   = g_techniques_marker.c_str();
static const char *const kCommitMarker       = g_commit_marker.c_str();
static const char *const kReloadMarker       = g_reload_marker.c_str();
static const char *const kDumpMarker         = g_dump_marker.c_str();
static const char *const kStatePath          = g_state_path.c_str();
static const char *const kExperimentMvMarker = g_experiment_marker.c_str();
static const char *const kNoUploadMarker     = g_no_upload_marker.c_str();

/* 每个 D3D11 device 一份深度资源（通常只有 1~2 个） */
struct DevSlot {
    device       *dev;
    resource      tex;
    resource_view srv;
    uint32_t      w, h;
    bool          need_bind;
};
static DevSlot g_slots[4];
static int     g_slot_count = 0;

static HANDLE  g_map  = nullptr;
static const uint8_t *g_base = nullptr;
static LONG    g_last_frame = 0;
static uint32_t g_uploads = 0;
static bool    g_log_api = false;
static int     g_shm_logged = 0;

/* 诊断/AB：<shim 目录>\NO_UPLOAD 存在时不往 D3D11 纹理上传（只保留绑定），
   用来把“层的回读发布” 和 “add-on 的上传” 两段开销分开测。 */
static bool     g_no_upload = false;
static uint32_t g_marker_tick = 0;
static double   g_up_ms_total = 0.0;
static LARGE_INTEGER g_qpc_freq;
static int      g_qpc_ok = 0;

static double qpc_ms()
{
    LARGE_INTEGER c;
    if (!g_qpc_ok) {
        if (!QueryPerformanceFrequency(&g_qpc_freq) || g_qpc_freq.QuadPart == 0)
            return 0.0;
        g_qpc_ok = 1;
    }
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1000.0 / (double)g_qpc_freq.QuadPart;
}

static bool marker_exists(const char *path)
{
    DWORD a = GetFileAttributesA(path);
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

static void dbg(const char *fmt, ...)
{
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf) - 1, fmt, ap);
    va_end(ap);
    buf[sizeof(buf) - 1] = 0;

    HANDLE h = CreateFileA(kLogPath, FILE_APPEND_DATA,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                           OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h != INVALID_HANDLE_VALUE) {
        DWORD w = 0;
        WriteFile(h, buf, (DWORD)strlen(buf), &w, NULL);
        WriteFile(h, "\r\n", 2, &w, NULL);
        CloseHandle(h);
    }
    if (g_log_api)
        reshade::log::message(reshade::log::level::info, buf);
}

static bool open_shm()
{
    if (g_base) return true;
    g_map = OpenFileMappingW(FILE_MAP_READ, FALSE, kShmName);
    if (g_map == nullptr) return false;
    g_base = (const uint8_t *)MapViewOfFile(g_map, FILE_MAP_READ, 0, 0, 0);
    if (g_base == nullptr) {
        CloseHandle(g_map);
        g_map = nullptr;
        return false;
    }
    if (!g_shm_logged) { dbg("shm opened"); g_shm_logged = 1; }
    return true;
}

/* ------------------------------------------------------------------ */
/* 实验遥控器：覆盖层热键在本进程失效（2 个 runtime + MuMu 输入路径），   */
/* 改成读 <shim 目录>\MV_PROVIDER 文件 -> set_preprocessor_definition +  */
/* reload_effect_next_frame，运行中即可切换 DLSS5_MV_PROVIDER 做 A/B。    */
/* ------------------------------------------------------------------ */

static int g_mv_tick = 0;

/* 每 runtime 各记一份已应用的值：本进程有 2 个 runtime（游戏窗 + 预览窗），
   全局只应用一次会让先轮询的那个独占，游戏窗可能永远收不到。 */
struct RtApplied {
    effect_runtime *rt;
    int             value;
};
static RtApplied g_rt_applied[8];
static int       g_rt_count = 0;

static int *rt_applied_slot(effect_runtime *rt)
{
    int i;
    for (i = 0; i < g_rt_count; i++)
        if (g_rt_applied[i].rt == rt) return &g_rt_applied[i].value;
    if (g_rt_count >= (int)(sizeof(g_rt_applied) / sizeof(g_rt_applied[0])))
        g_rt_count = 0;   /* 满了就整体重置（不会发生，防御） */
    g_rt_applied[g_rt_count].rt = rt;
    g_rt_applied[g_rt_count].value = -1;
    return &g_rt_applied[g_rt_count++].value;
}

static int read_int_marker_file(const char *path, int fallback)
{
    HANDLE h;
    char   buf[32] = {};
    DWORD  rd = 0;
    int    v;

    h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return fallback;
    v = fallback;
    if (ReadFile(h, buf, sizeof(buf) - 1, &rd, nullptr) && rd > 0) {
        buf[rd] = 0;
        v = atoi(buf);
    }
    CloseHandle(h);
    return v;
}

static void poll_experiment_controls(effect_runtime *rt)
{
    int  v;
    int *applied;
    char cur[16] = "?";
    size_t sz = sizeof(cur) - 1;

    if ((g_mv_tick++ & 63) != 0) return;

    v = read_int_marker_file(kMvMarker, -1);
    if (v < 0 || v > 6) return;

    applied = rt_applied_slot(rt);
    if (v == *applied) return;

    {
        char val[8];
        snprintf(val, sizeof(val), "%d", v);
        rt->set_preprocessor_definition("DLSS5_MV_PROVIDER", val);
        rt->reload_effect_next_frame(nullptr);
    }
    *applied = v;
    if (rt->get_preprocessor_definition("DLSS5_MV_PROVIDER", cur, &sz))
        dbg("experiment: DLSS5_MV_PROVIDER -> %d on runtime %p (reload queued, reads '%s')",
            v, (void *)rt, cur);
    else
        dbg("experiment: DLSS5_MV_PROVIDER -> %d on runtime %p (reload queued, readback failed)",
            v, (void *)rt);
}

/* ------------------------------------------------------------------ */
/* v4：画质阶段的遥控通道（一次重启部署，之后免重启热改）                */
/*                                                                     */
/*   <shim 目录>\UNIFORMS      NAME=value（换行或 ';' 分隔；# 注释）     */
/*   <shim 目录>\TECHNIQUES    NAME=0/1                                 */
/*   <shim 目录>\PRESET_COMMIT 一次性整数 -> save_current_preset()      */
/*   <shim 目录>\PRESET_RELOAD 一次性整数 -> 按磁盘 preset 重新加载     */
/*   <shim 目录>\UNIFORMS_DUMP 一次性整数 -> 写 uniform_state.log       */
/*                                                                     */
/* 语义：UNIFORMS/TECHNIQUES 是状态型（文本变化才应用，删文件≠恢复）；    */
/* 三个一次性 marker 成功执行后由 add-on 删除；两个 runtime 各记一份状态。 */
/* ------------------------------------------------------------------ */

static const char *kEffectName       = "DLSS5_Feed.fx";
static const int   kMaxEntries       = 24;

struct RemoteEntry {
    char name[64];
    char value[64];
};

struct RtRemote {
    effect_runtime *rt;
    char            uniforms[4096];
    char            techniques[1024];
    int             commit;
    int             reload;
    int             dump;
};

static RtRemote g_remote[8];
static int      g_remote_count = 0;
static int      g_remote_tick  = 0;
static RemoteEntry g_entries[kMaxEntries];

static RtRemote *remote_slot(effect_runtime *rt)
{
    int i;
    for (i = 0; i < g_remote_count; i++)
        if (g_remote[i].rt == rt) return &g_remote[i];
    if (g_remote_count >= (int)(sizeof(g_remote) / sizeof(g_remote[0]))) g_remote_count = 0;
    RtRemote &r = g_remote[g_remote_count++];
    r = {};
    r.rt = rt;
    r.commit = r.reload = r.dump = -1;
    return &r;
}

/* 读一个文本 marker；返回读到的字节数（0 = 不存在/空） */
static int read_text_marker(const char *path, char *out, int cap)
{
    HANDLE h;
    DWORD  rd = 0;
    int    n;
    if (cap <= 1) return 0;
    out[0] = 0;
    h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return 0;
    if (!ReadFile(h, out, (DWORD)(cap - 1), &rd, nullptr)) rd = 0;
    CloseHandle(h);
    n = (int)rd;
    out[n] = 0;
    return n;
}

/* 解析 `# seq=N`（供脚本等待应用完成）；没有返回 -1 */
static int parse_seq(const char *text)
{
    const char *p = text;
    while (p && *p) {
        const char *e = strpbrk(p, "\r\n");
        const char *s = strstr(p, "seq=");
        if (s && (p == text || s[-1] == '#' || s[-1] == ' ')) return atoi(s + 4);
        if (!e) break;
        p = e + 1;
    }
    return -1;
}

/* 解析 NAME=value 列表；行/分号分隔，# 开头为注释 */
static int parse_entries(const char *text, RemoteEntry *out, int max)
{
    const char *p = text;
    int n = 0;
    while (p && *p && n < max) {
        const char *e = p;
        while (*e && *e != '\n' && *e != '\r' && *e != ';') e++;
        {
            const char *s = p;
            size_t      len;
            const char *eq;
            while (s < e && (*s == ' ' || *s == '\t')) s++;
            while (e > s && (e[-1] == ' ' || e[-1] == '\t')) e--;
            len = (size_t)(e - s);
            if (len > 0 && s[0] != '#') {
                eq = (const char *)memchr(s, '=', len);
                if (eq && eq > s) {
                    size_t nlen = (size_t)(eq - s);
                    size_t vlen = (size_t)(e - eq - 1);
                    if (nlen >= sizeof(out[n].name)) nlen = sizeof(out[n].name) - 1;
                    if (vlen >= sizeof(out[n].value)) vlen = sizeof(out[n].value) - 1;
                    memcpy(out[n].name, s, nlen);
                    out[n].name[nlen] = 0;
                    memcpy(out[n].value, eq + 1, vlen);
                    out[n].value[vlen] = 0;
                    n++;
                }
            }
        }
        p = (*e) ? e + 1 : e;
    }
    return n;
}

static bool parse_bool_value(const char *s, bool *out)
{
    if (s[0] == 't' || s[0] == 'T') { *out = true; return true; }
    if (s[0] == 'f' || s[0] == 'F') { *out = false; return true; }
    *out = (atoi(s) != 0);
    return true;
}

/* 把 UNIFORMS 应用到本 runtime。做法：枚举全部 uniform + 按名字匹配。
   v4.1：不再用 find_uniform_variable —— runtime 刚初始化/刚重编译时那条路径会把
   ReShade 打崩（MuMu 启动阶段稳定复现，见 <shim 目录>/depth_bridge.log 与
   RenoDX-DLSS5-crash.log：dxgi.dll strlen(1)）。枚举(nullptr) 这条路径 v3 每帧都在用，
   从未出过问题。 */
static int g_entry_count = 0;

struct UniMatch {
    effect_uniform_variable var;
    int                     entry;
};

struct UniPickCtx {
    UniMatch *out;
    int       cap;
    int       count;
};

static void uniform_pick_cb(effect_runtime *rt, effect_uniform_variable var, void *ud)
{
    UniPickCtx *c = (UniPickCtx *)ud;
    char name[128] = "";
    int  i;
    if (c->count >= c->cap) return;
    rt->get_uniform_variable_name(var, name);
    for (i = 0; i < g_entry_count; i++) {
        if (strcmp(name, g_entries[i].name) == 0) {
            c->out[c->count].var   = var;
            c->out[c->count].entry = i;
            c->count++;
            return;
        }
    }
}

static int apply_uniforms(effect_runtime *rt, const char *text)
{
    static UniMatch matches[kMaxEntries];
    UniPickCtx c;
    int applied = 0;
    int i;

    g_entry_count = parse_entries(text, g_entries, kMaxEntries);
    if (g_entry_count <= 0) { dbg("uniform: no entries in marker"); return 0; }
    c.out = matches; c.cap = kMaxEntries; c.count = 0;
    rt->enumerate_uniform_variables(nullptr, uniform_pick_cb, &c);

    for (i = 0; i < c.count; i++) {
        const char *name = g_entries[matches[i].entry].name;
        const char *val  = g_entries[matches[i].entry].value;
        effect_uniform_variable var = matches[i].var;
        format       base = format::unknown;
        uint32_t     rows = 0, cols = 0, arr = 0;
        rt->get_uniform_variable_type(var, &base, &rows, &cols, &arr);
        (void)rows;
        (void)arr;
        if (base == format::r32_typeless) {
            bool b = false, before = false;
            parse_bool_value(val, &b);
            rt->set_uniform_value_bool(var, b);
            rt->get_uniform_value_bool(var, &before, 1);
            dbg("uniform: %s bool %d -> %d", name, (int)b, (int)before);
            applied++;
        } else if (base == format::r32_sint || base == format::r16_sint) {
            int32_t v = (int32_t)strtol(val, nullptr, 0);
            int32_t readback = 0;
            rt->set_uniform_value_int(var, v);
            rt->get_uniform_value_int(var, &readback, 1);
            dbg("uniform: %s int %ld -> %ld", name, (long)v, (long)readback);
            applied++;
        } else if (base == format::r32_float || base == format::r16_float) {
            if (cols > 1 && cols <= 4) {
                float    vals[4]     = { 0.0f, 0.0f, 0.0f, 0.0f };
                float    readback[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
                char     tmp[64];
                char    *p = tmp;
                uint32_t count = 0;
                strncpy(tmp, val, sizeof(tmp) - 1);
                tmp[sizeof(tmp) - 1] = 0;
                while (p && *p && count < 4) {
                    vals[count++] = (float)strtod(p, &p);
                    if (*p == ',') p++;
                    else break;
                }
                rt->set_uniform_value_float(var, vals[0], vals[1], vals[2], vals[3]);
                rt->get_uniform_value_float(var, readback, cols);
                dbg("uniform: %s float%u (%.6g,%.6g) -> (%.6g,%.6g)", name,
                    (unsigned)cols, (double)vals[0], (double)vals[1],
                    (double)readback[0], (double)readback[1]);
                applied++;
            } else {
                float v = (float)strtod(val, nullptr);
                float readback = 0.0f;
                rt->set_uniform_value_float(var, v);
                rt->get_uniform_value_float(var, &readback, 1);
                dbg("uniform: %s float %.6g -> %.6g", name, (double)v, (double)readback);
                applied++;
            }
        } else {
            dbg("uniform: %s unsupported base type %d", name, (int)base);
        }
    }
    /* 没匹配到的名字单独记一笔（名字打错，或该 effect 还没加载） */
    for (i = 0; i < g_entry_count; i++) {
        int j, found = 0;
        for (j = 0; j < c.count; j++) if (matches[j].entry == i) { found = 1; break; }
        if (!found) dbg("uniform: %s not found", g_entries[i].name);
    }
    return applied;
}

/* 把 TECHNIQUES 应用到本 runtime（枚举全部 technique + 按名字匹配）。 */
struct TechMatch {
    effect_technique tech;
    int              entry;
};

struct TechPickCtx {
    TechMatch *out;
    int        cap;
    int        count;
};

static void technique_pick_cb(effect_runtime *rt, effect_technique tech, void *ud)
{
    TechPickCtx *c = (TechPickCtx *)ud;
    char name[128] = "";
    int  i;
    if (c->count >= c->cap) return;
    rt->get_technique_name(tech, name);
    for (i = 0; i < g_entry_count; i++) {
        if (strcmp(name, g_entries[i].name) == 0) {
            c->out[c->count].tech  = tech;
            c->out[c->count].entry = i;
            c->count++;
            return;
        }
    }
}

static int apply_techniques(effect_runtime *rt, const char *text)
{
    static TechMatch matches[kMaxEntries];
    TechPickCtx c;
    int applied = 0;
    int i;

    g_entry_count = parse_entries(text, g_entries, kMaxEntries);
    if (g_entry_count <= 0) { dbg("technique: no entries in marker"); return 0; }
    c.out = matches; c.cap = kMaxEntries; c.count = 0;
    rt->enumerate_techniques(nullptr, technique_pick_cb, &c);

    for (i = 0; i < c.count; i++) {
        const char *name = g_entries[matches[i].entry].name;
        bool        want = (atoi(g_entries[matches[i].entry].value) != 0);
        int         before = (int)rt->get_technique_state(matches[i].tech);
        if (before != (int)want) rt->set_technique_state(matches[i].tech, want);
        dbg("technique: %s enabled=%d (was %d)", name, (int)want, before);
        applied++;
    }
    for (i = 0; i < g_entry_count; i++) {
        int j, found = 0;
        for (j = 0; j < c.count; j++) if (matches[j].entry == i) { found = 1; break; }
        if (!found) dbg("technique: %s not found", g_entries[i].name);
    }
    return applied;
}

static void dump_state_to_file(effect_runtime *runtime);

/* 统计某个 uniform 名字是否存在于当前 runtime（判断 DLSS5_Feed.fx 是否已加载）。 */
struct NameCountCtx {
    const char *wanted;
    int         count;
};

static void name_count_cb(effect_runtime *rt, effect_uniform_variable var, void *ud)
{
    NameCountCtx *c = (NameCountCtx *)ud;
    char name[128] = "";
    if (c->count > 0) return;
    rt->get_uniform_variable_name(var, name);
    if (strcmp(name, c->wanted) == 0) c->count++;
}

static int count_named_uniforms(effect_runtime *rt, const char *wanted)
{
    NameCountCtx c = { wanted, 0 };
    rt->enumerate_uniform_variables(nullptr, name_count_cb, &c);
    return c.count;
}

/* 一次性动作 */
static void remote_one_shot(effect_runtime *rt, RtRemote *slot)
{
    int v;
    int has_effect = -1;

    v = read_int_marker_file(kCommitMarker, -1);
    if (v >= 0 && v != slot->commit) {
        if (has_effect < 0) has_effect = (count_named_uniforms(rt, "MV_PIPELINE") > 0);
        if (!has_effect) {
            dbg("remote: preset commit value=%d skipped (DLSS5_Feed.fx not loaded) rt=%p",
                v, (void *)rt);
        } else {
            char path[1024] = "";
            size_t sz = sizeof(path) - 1;
            rt->get_current_preset_path(path, &sz);
            rt->save_current_preset();
            slot->commit = v;
            dbg("remote: preset commit value=%d path=\"%s\"", v, path);
            DeleteFileA(kCommitMarker);
        }
    }

    v = read_int_marker_file(kReloadMarker, -1);
    if (v >= 0 && v != slot->reload) {
        if (has_effect < 0) has_effect = (count_named_uniforms(rt, "MV_PIPELINE") > 0);
        if (!has_effect) {
            dbg("remote: preset reload value=%d skipped (DLSS5_Feed.fx not loaded) rt=%p",
                v, (void *)rt);
        } else {
            char path[1024] = "";
            size_t sz = sizeof(path) - 1;
            rt->get_current_preset_path(path, &sz);
            if (path[0]) {
                rt->set_current_preset_path(path);
                slot->reload = v;
                dbg("remote: preset reload value=%d path=\"%s\"", v, path);
                DeleteFileA(kReloadMarker);
            } else {
                dbg("remote: preset reload value=%d skipped (no preset path)", v);
            }
        }
    }

    v = read_int_marker_file(kDumpMarker, -1);
    if (v >= 0 && v != slot->dump) {
        if (has_effect < 0) has_effect = (count_named_uniforms(rt, "MV_PIPELINE") > 0);
        if (!has_effect) {
            dbg("remote: state dump value=%d skipped (DLSS5_Feed.fx not loaded) rt=%p",
                v, (void *)rt);
        } else {
            dump_state_to_file(rt);
            slot->dump = v;
            DeleteFileA(kDumpMarker);
        }
    }
}

/* 每 64 帧轮询一次所有遥控 marker */
static void poll_remote_controls(effect_runtime *rt)
{
    RtRemote *slot;
    char      txt[4096];
    int       n;

    if ((g_remote_tick++ & 63) != 0) return;
    slot = remote_slot(rt);
    if (slot == nullptr) return;

    n = read_text_marker(kUniformsMarker, txt, sizeof(txt));
    if (n > 0 && strcmp(txt, slot->uniforms) != 0) {
        int seq;
        int applied;
        strncpy(slot->uniforms, txt, sizeof(slot->uniforms) - 1);
        slot->uniforms[sizeof(slot->uniforms) - 1] = 0;
        seq = parse_seq(txt);
        applied = apply_uniforms(rt, txt);
        dbg("remote: uniforms seq=%d rt=%p applied=%d", seq, (void *)rt, applied);
    }
    n = read_text_marker(kTechniquesMarker, txt, sizeof(txt));
    if (n > 0 && strcmp(txt, slot->techniques) != 0) {
        int seq;
        int applied;
        strncpy(slot->techniques, txt, sizeof(slot->techniques) - 1);
        slot->techniques[sizeof(slot->techniques) - 1] = 0;
        seq = parse_seq(txt);
        applied = apply_techniques(rt, txt);
        dbg("remote: techniques seq=%d rt=%p applied=%d", seq, (void *)rt, applied);
    }
    remote_one_shot(rt, slot);
}

/* ------------------------------------------------------------------ */
/* 状态 dump（画质阶段取证）：DLSS5_Feed.fx 全部 uniform + technique     */
/* 状态 + MV_PROVIDER + shm header -> <shim 目录>\uniform_state.log       */
/* ------------------------------------------------------------------ */

static int appendf(char *buf, int cap, int off, const char *fmt, ...)
{
    va_list ap;
    int     n;
    if (off < 0) off = 0;
    if (off >= cap - 1) return cap - 1;
    va_start(ap, fmt);
    n = vsnprintf(buf + off, (size_t)(cap - off), fmt, ap);
    va_end(ap);
    if (n < 0) return off;
    if (off + n >= cap) return cap - 1;
    return off + n;
}

struct DumpCtx {
    char *buf;
    int   cap;
    int   off;
    int   count;
};

static void dump_uniform_cb(effect_runtime *rt, effect_uniform_variable var, void *ud)
{
    DumpCtx     *c = (DumpCtx *)ud;
    char         name[128] = "";
    format       base = format::unknown;
    uint32_t     rows = 0, cols = 0, arr = 0;
    rt->get_uniform_variable_name(var, name);
    rt->get_uniform_variable_type(var, &base, &rows, &cols, &arr);
    (void)rows;
    (void)arr;
    if (base == format::r32_typeless) {
        bool v = false;
        rt->get_uniform_value_bool(var, &v, 1);
        c->off = appendf(c->buf, c->cap, c->off, "uniform %s bool %d\n", name, (int)v);
    } else if (base == format::r32_sint || base == format::r16_sint) {
        int32_t v = 0;
        rt->get_uniform_value_int(var, &v, 1);
        c->off = appendf(c->buf, c->cap, c->off, "uniform %s int %ld\n", name, (long)v);
    } else if (base == format::r32_float || base == format::r16_float) {
        float    v[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
        uint32_t n = (cols > 4) ? 4 : (cols ? cols : 1);
        rt->get_uniform_value_float(var, v, n);
        if (n <= 1)
            c->off = appendf(c->buf, c->cap, c->off, "uniform %s float %.6g\n", name, (double)v[0]);
        else
            c->off = appendf(c->buf, c->cap, c->off, "uniform %s float%u %.6g,%.6g\n",
                             name, (unsigned)n, (double)v[0], (double)v[1]);
    } else {
        c->off = appendf(c->buf, c->cap, c->off, "uniform %s unsupported %d\n", name, (int)base);
    }
    c->count++;
}

static void dump_technique_cb(effect_runtime *rt, effect_technique tech, void *ud)
{
    DumpCtx *c = (DumpCtx *)ud;
    char     name[128] = "";
    rt->get_technique_name(tech, name);
    c->off = appendf(c->buf, c->cap, c->off, "technique %s enabled=%d\n",
                     name, (int)rt->get_technique_state(tech));
    c->count++;
}

static void dump_state_to_file(effect_runtime *rt)
{
    char       out[8192];
    int        off = 0;
    int        n_uni = 0, n_tech = 0;
    DumpCtx    ctx;
    char       mv[32] = "?";
    size_t     mvsz = sizeof(mv) - 1;
    SYSTEMTIME st;
    static LONG dump_seq = 0;

    memset(out, 0, sizeof(out));
    GetLocalTime(&st);
    off = appendf(out, sizeof(out), off,
                  "# uniform_state %04d-%02d-%02d %02d:%02d:%02d runtime=%p\n",
                  st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, (void *)rt);
    {
        char   path[1024] = "";
        size_t sz = sizeof(path) - 1;
        rt->get_current_preset_path(path, &sz);
        off = appendf(out, sizeof(out), off, "# preset=%s\n", path);
    }
    if (rt->get_preprocessor_definition("DLSS5_MV_PROVIDER", mv, &mvsz))
        off = appendf(out, sizeof(out), off, "# preprocess DLSS5_MV_PROVIDER=%s\n", mv);
    if (g_base != nullptr) {
        const ShmHeader *hdr = (const ShmHeader *)g_base;
        off = appendf(out, sizeof(out), off,
                      "# shm ready=%ld frame=%ld slot=%ld %ux%u fmt=%u reversed=%u flip_y=%u bytes=%u\n",
                      (long)hdr->ready, (long)hdr->frame, (long)hdr->slot,
                      hdr->width, hdr->height, hdr->format, hdr->reversed, hdr->flip_y, hdr->bytes);
    } else {
        off = appendf(out, sizeof(out), off, "# shm not mapped\n");
    }
    ctx.buf = out; ctx.cap = (int)sizeof(out); ctx.off = off; ctx.count = 0;
    rt->enumerate_uniform_variables(nullptr, dump_uniform_cb, &ctx);
    off = ctx.off;
    n_uni = ctx.count;
    ctx.count = 0;
    rt->enumerate_techniques(nullptr, dump_technique_cb, &ctx);
    off = ctx.off;
    n_tech = ctx.count;

    {
        HANDLE h = CreateFileA(kStatePath, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            DWORD w = 0;
            WriteFile(h, out, (DWORD)off, &w, nullptr);
            CloseHandle(h);
        }
    }
    InterlockedIncrement(&dump_seq);
    dbg("remote: state dump seq=%d -> \"%s\" uniforms=%d techniques=%d bytes=%d",
        dump_seq, kStatePath, n_uni, n_tech, off);
}

static void destroy_slot(DevSlot &s)
{
    if (s.dev != nullptr) {
        if (s.srv.handle != 0) s.dev->destroy_resource_view(s.srv);
        if (s.tex.handle != 0) s.dev->destroy_resource(s.tex);
    }
    s = {};
}

static DevSlot *get_slot(device *dev)
{
    for (int i = 0; i < g_slot_count; i++)
        if (g_slots[i].dev == dev)
            return &g_slots[i];
    if (g_slot_count >= 4)
        return nullptr;
    DevSlot &s = g_slots[g_slot_count++];
    s = {};
    s.dev = dev;
    return &s;
}

static bool ensure_texture(DevSlot *s, uint32_t w, uint32_t h)
{
    if (s->tex.handle != 0 && s->w == w && s->h == h)
        return true;
    device *dev = s->dev;
    destroy_slot(*s);
    s->dev = dev;
    if (s->dev == nullptr)
        return false;

    const resource_desc desc(w, h, 1, 1, format::r32_float, 1, memory_heap::unknown,
                             resource_usage::shader_resource | resource_usage::copy_dest);
    if (!s->dev->create_resource(desc, nullptr, resource_usage::shader_resource, &s->tex)) {
        dbg("create_resource(%ux%u) failed (api=%d)", w, h, (int)s->dev->get_api());
        s->tex = {};
        return false;
    }
    const resource_view_desc vd(format::r32_float);
    if (!s->dev->create_resource_view(s->tex, resource_usage::shader_resource, vd, &s->srv)) {
        dbg("create_resource_view failed");
        destroy_slot(*s);
        return false;
    }
    s->w = w;
    s->h = h;
    s->need_bind = true;
    dbg("depth texture created %ux%u (api=%d)", w, h, (int)s->dev->get_api());
    return true;
}

static void bind_depth(effect_runtime *runtime, DevSlot *s, bool log_it)
{
    if (s->srv.handle == 0) return;
    runtime->update_texture_bindings("DEPTH", s->srv, s->srv);

    runtime->enumerate_uniform_variables(nullptr,
        [](effect_runtime *rt, effect_uniform_variable var) {
            char source[32] = "";
            if (rt->get_annotation_string_from_uniform_variable(var, "source", source) &&
                std::strcmp(source, "bufready_depth") == 0)
                rt->set_uniform_value_bool(var, true);
        });
    if (log_it)
        dbg("DEPTH bound %ux%u", s->w, s->h);
}

/* ------------------------------------------------------------------ */
/* 事件                                                                */
/* ------------------------------------------------------------------ */

static void on_init_device(device *dev)
{
    dbg("init_device api=%d", (int)dev->get_api());
}

static void on_destroy_device(device *dev)
{
    for (int i = 0; i < g_slot_count; i++) {
        if (g_slots[i].dev == dev) {
            destroy_slot(g_slots[i]);
            g_slots[i] = g_slots[g_slot_count - 1];
            g_slot_count--;
            dbg("destroy_device api=%d", (int)dev->get_api());
            return;
        }
    }
}

static void on_init_effect_runtime(effect_runtime *runtime)
{
    dbg("init_effect_runtime device=%p", (void *)runtime->get_device());
}

static void on_reloaded_effects(effect_runtime *runtime)
{
    DevSlot *s = get_slot(runtime->get_device());
    if (s) s->need_bind = true;
    /* 效果重编译后 uniform 值回到 preset，遥控状态失效，下一轮重放 */
    if (runtime != nullptr) {
        for (int i = 0; i < g_remote_count; i++) {
            if (g_remote[i].rt == runtime) {
                g_remote[i].uniforms[0] = 0;
                g_remote[i].techniques[0] = 0;
            }
        }
    }
}

static void on_begin_effects(effect_runtime *runtime, command_list *cmd_list,
                             resource_view rtv, resource_view rtv_srgb)
{
    (void)rtv;
    (void)rtv_srgb;

    if (runtime == nullptr) return;
    device *dev = runtime->get_device();
    if (dev == nullptr) return;

    if (!open_shm()) return;

    const ShmHeader *hdr = reinterpret_cast<const ShmHeader *>(g_base);
    if (hdr->ready == 0) return;

    /* v4.1：遥控通道只在“真帧”之后启用（shm 已就绪 = 层已经在发布深度）。
       MuMu 启动阶段 effect runtime 刚建好、DLSS5_Feed.fx 刚编译完时，ReShade 的
       uniform/technique/preset API 还不安全（v4 在这里稳定崩溃），所以这之前只绑深度。
       实验开关（MV_PROVIDER 热切换）仍保留，但要额外放 EXPERIMENT_MV 标记。 */
    if (marker_exists(kExperimentMvMarker))
        poll_experiment_controls(runtime);
    poll_remote_controls(runtime);

    const uint32_t w = hdr->width;
    const uint32_t h = hdr->height;
    if (w == 0 || h == 0 || (uint64_t)w * h * 4ull > kSlotMax) return;

    DevSlot *s = get_slot(dev);
    if (s == nullptr) return;
    if (!ensure_texture(s, w, h)) return;

    const LONG frame = hdr->frame;
    if (frame != g_last_frame) {
        g_last_frame = frame;

        /* 每 64 帧看一次 NO_UPLOAD 开关（A/B 测上传开销） */
        if ((g_marker_tick++ & 63) == 0)
            g_no_upload = marker_exists(kNoUploadMarker);

        if (!g_no_upload) {
            const LONG  slot = hdr->slot & 1;
            const void *data = g_base + kShmHeader + (size_t)slot * kSlotMax;
            double      t0   = qpc_ms();

            subresource_data sd = {};
            sd.data        = const_cast<void *>(data);
            sd.row_pitch   = w * 4;
            sd.slice_pitch = w * 4 * h;

            if (cmd_list != nullptr) {
                cmd_list->barrier(s->tex, resource_usage::shader_resource, resource_usage::copy_dest);
                s->dev->update_texture_region(sd, s->tex, 0, nullptr);
                cmd_list->barrier(s->tex, resource_usage::copy_dest, resource_usage::shader_resource);
            } else {
                s->dev->update_texture_region(sd, s->tex, 0, nullptr);
            }
            g_up_ms_total += qpc_ms() - t0;

            s->need_bind = true;
            g_uploads++;
            if ((g_uploads % 300) == 1)
                dbg("upload #%u frame=%ld %ux%u reversed=%u flip_y=%u avg %.2f ms",
                    g_uploads, (long)frame, w, h, hdr->reversed, hdr->flip_y, g_up_ms_total / 300.0);
            if ((g_uploads % 300) == 0)
                g_up_ms_total = 0.0;
        }
    }

    if (s->need_bind) {
        s->need_bind = false;
        bind_depth(runtime, s, (g_uploads % 300) <= 1);
    }
}

/* ------------------------------------------------------------------ */
/* 导出                                                                */
/* ------------------------------------------------------------------ */

extern "C" __declspec(dllexport) bool AddonInit(HMODULE addon_module, HMODULE reshade_module)
{
    if (!reshade::register_addon(addon_module, reshade_module))
        return false;
    g_log_api = true;

    reshade::register_event<reshade::addon_event::init_device>(on_init_device);
    reshade::register_event<reshade::addon_event::destroy_device>(on_destroy_device);
    reshade::register_event<reshade::addon_event::init_effect_runtime>(on_init_effect_runtime);
    reshade::register_event<reshade::addon_event::reshade_reloaded_effects>(on_reloaded_effects);
    reshade::register_event<reshade::addon_event::reshade_begin_effects>(on_begin_effects);
    dbg("AddonInit ok (v4.1 enum-remote, %s %s)", __DATE__, __TIME__);
    return true;
}

extern "C" __declspec(dllexport) void AddonUninit(HMODULE addon_module, HMODULE reshade_module)
{
    dbg("AddonUninit");
    for (int i = 0; i < g_slot_count; i++)
        destroy_slot(g_slots[i]);
    g_slot_count = 0;
    if (g_base) { UnmapViewOfFile(g_base); g_base = nullptr; }
    if (g_map)  { CloseHandle(g_map); g_map = nullptr; }
    reshade::unregister_addon(addon_module, reshade_module);
}
