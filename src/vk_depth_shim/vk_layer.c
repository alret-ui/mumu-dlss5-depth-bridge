/*
 * vk_depth_shim -- M0 最小宿主 Vulkan 隐式层（只打日志，不改行为）
 *
 * 目标（HANDOFF §5 M0）：证明 MuMuVMMHeadless.exe 里游戏 3D 的 Vulkan 渲染设备
 * 会经过我们的层，并记录 instance / 物理设备 / 逻辑设备 / 队列族 / 扩展 /
 * 深度格式 image / 带深度附件的 render pass / framebuffer / swapchain 情况。
 *
 * 设计原则：
 *   - 只读：不修改应用的任何 Vk*CreateInfo（M1 才给深度图追加 TRANSFER_SRC）。
 *   - 链式转发：用 loader 给的 pLayerInfo 取下一层 GIPA/GDPA，严格转发。
 *   - 零风险开关：<SHIM_BASE_DIR>\ENABLE 不存在时层只做纯透传（连日志都不写）。
 *   - 日志写 <SHIM_BASE_DIR>\vk_shim.log（每行一次 WriteFile，进程内加锁）。
 *   - 不依赖 CRT 堆（静态表，无 malloc），避免在图形驱动/loader 环境里出新问题。
 * 参考：Khronos Vulkan-Headers include/vulkan/vk_layer.h。
 */

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdint.h>
#include <string.h>

#include <vulkan/vulkan.h>
#include <vulkan/vk_layer.h>

/* SHIM_BASE_DIR：运行期开关/日志/输出所在目录（编译期宏，可被 build.ps1 -BaseDir 覆盖）。
 * 默认 C:\DLSS5DepthShim 只是一个中性的安全默认值，不含任何用户/工程路径。 */
#ifndef SHIM_BASE_DIR
#define SHIM_BASE_DIR    "C:\\DLSS5DepthShim"
#endif
#define SHIM_LOG_PATH    SHIM_BASE_DIR "\\vk_shim.log"
#define SHIM_ENABLE_PATH SHIM_BASE_DIR "\\ENABLE"
#define SHIM_VERSION     "0.1.0-m0"

#define MAX_INSTANCES     32
#define MAX_DEVICES       32
#define MAX_PHYS_DEVICES  32
#define MAX_QUEUES        64
#define MAX_DEPTH_IMAGES  512
#define MAX_RENDERPASSES  512

/* M1：深度捕获相关 */
#define MAX_VIEWS         4096
#define MAX_FBS           1024
#define MAX_CMDS          1024
#define VIEW_HASH         8192
#define FB_HASH           2048
#define CMD_HASH          2048

#define SHIM_DIR          SHIM_BASE_DIR "\\"
#define SHIM_CAPTURE_FLAG SHIM_DIR "CAPTURE"

/* 触发策略：先等多个深度 render pass（跳过加载画面），再抓一次 */
#define CAPTURE_ARM_PASSES     45     /* 第 N 个“带目标深度图”的 pass 之后抓 */
#define CAPTURE_FALLBACK_PASS  400    /* 若一直没遇到 storeOp=STORE 的 pass，退而求其次 */
#define CAPTURE_MIN_WIDTH      1024
#define CAPTURE_MIN_HEIGHT     600

/* ------------------------------------------------------------------ */
/* 基础状态                                                            */
/* ------------------------------------------------------------------ */

static INIT_ONCE        g_once = INIT_ONCE_STATIC_INIT;
static CRITICAL_SECTION g_lock_maps;
static CRITICAL_SECTION g_lock_log;
static int              g_enabled     = 0;
static int              g_initialized = 0;
static DWORD            g_pid         = 0;
static ULONGLONG        g_start_ms    = 0;

static PFN_vkGetInstanceProcAddr g_next_gipa = NULL;
static PFN_vkGetDeviceProcAddr   g_next_gdpa = NULL;

/* 计数 */
static unsigned g_instance_created  = 0;
static unsigned g_device_created    = 0;
static unsigned g_image_total       = 0;
static unsigned g_image_depth       = 0;
static unsigned g_renderpass_total  = 0;
static unsigned g_framebuffer_total = 0;
static unsigned g_swapchain_total   = 0;

/* ------------------------------------------------------------------ */
/* 对象登记表                                                          */
/* ------------------------------------------------------------------ */

typedef struct InstRec {
    VkInstance instance;
    unsigned   id;
    int        used;
} InstRec;

typedef struct PhysRec {
    VkPhysicalDevice phys;
    VkInstance       instance;
    int              used;
} PhysRec;

typedef struct DevRec {
    VkDevice                  dev;
    VkPhysicalDevice          phys;
    VkInstance                instance;
    PFN_vkGetInstanceProcAddr next_gipa;
    PFN_vkGetDeviceProcAddr   next_gdpa;
    unsigned                  id;
    int                       has_swapchain_ext;
    volatile LONG             submit_calls;
    volatile LONG             present_calls;
    /* M1 深度回读用的 staging buffer（每设备一次分配） */
    VkBuffer                  staging;
    VkDeviceMemory            staging_mem;
    void                     *staging_map;
    VkDeviceSize              staging_size;
    int                       staging_coherent;   /* 0 -> 读完要 invalidate */
    /* COPY_VIA_DEVICE：显存里的线性中转缓冲（绕开 image->host 的慢路径） */
    VkBuffer                  devbuf;
    VkDeviceMemory            devbuf_mem;
    VkDeviceSize              devbuf_size;
    int                       used;
} DevRec;

typedef struct QueueRec {
    VkQueue  queue;
    VkDevice dev;
    int      used;
} QueueRec;

typedef struct DepthImageRec {
    VkImage               image;
    VkFormat              format;
    uint32_t              width, height;
    uint32_t              mip_levels, array_layers;
    VkSampleCountFlagBits samples;
    VkImageUsageFlags     usage;
    VkImageTiling         tiling;
    unsigned              id;
    int                   used;
} DepthImageRec;

typedef struct RpRec {
    VkRenderPass          rp;
    int32_t               depth_att;   /* -1 = 无 */
    VkFormat              depth_format;
    VkImageLayout         depth_initial_layout;
    VkImageLayout         depth_final_layout;
    VkAttachmentLoadOp    depth_load_op;
    VkAttachmentStoreOp   depth_store_op;
    VkSampleCountFlagBits depth_samples;
    unsigned              id;
    int                   used;
} RpRec;

/* M1：handle -> 索引 的小哈希表 */
typedef struct HIndex {
    uintptr_t key;
    int32_t   idx;     /* -1 = 空槽 */
    int       used;
} HIndex;

typedef struct ViewRec {
    VkImageView view;
    VkImage     image;
    int         used;
} ViewRec;

typedef struct FbRec {
    VkFramebuffer         fb;
    VkImage               depth_image;
    VkFormat              depth_format;
    VkImageLayout         depth_initial_layout;
    VkImageLayout         depth_final_layout;
    VkAttachmentLoadOp    depth_load_op;
    VkAttachmentStoreOp   depth_store_op;
    uint32_t              width, height;
    int                   used;
} FbRec;

typedef struct CmdRec {
    VkCommandBuffer cmd;
    VkDevice        dev;
    VkFramebuffer   fb;
    int             in_pass;
    int             used;
} CmdRec;

static InstRec       g_insts[MAX_INSTANCES];
static PhysRec       g_phys[MAX_PHYS_DEVICES];
static DevRec        g_devs[MAX_DEVICES];
static QueueRec      g_queues[MAX_QUEUES];
static DepthImageRec g_depth_images[MAX_DEPTH_IMAGES];
static RpRec         g_rps[MAX_RENDERPASSES];

static ViewRec g_views[MAX_VIEWS];
static FbRec   g_fbs[MAX_FBS];
static CmdRec  g_cmds[MAX_CMDS];

/* M1 捕获状态 */
static volatile LONG g_capture_wanted  = 1;   /* 1 = 还想抓一次 */
static volatile LONG g_capture_pending = 0;   /* 1 = copy 已录制，等 submit 完成 */
static VkDevice      g_capture_dev;
static VkImage       g_capture_image;
static VkFormat      g_capture_format;
static uint32_t      g_capture_w, g_capture_h;
static VkImageLayout g_capture_restore_layout;
static VkFramebuffer g_capture_fb;
static volatile LONG g_depth_pass_seen = 0;
static volatile LONG g_passes_store   = 0;
static volatile LONG g_passes_dontcare = 0;
static volatile LONG g_force_capture  = 0;
static volatile LONG g_capture_done    = 0;
static volatile LONG g_draws_in_pass   = 0;   /* 诊断：当前 pass 的 draw 数（多线程下近似） */
static unsigned      g_capture_img_id  = 0;

/* ================================================================== */
/* M2：命名共享内存桥（层写 / ReShade add-on 读）                      */
/* ================================================================== */

#define DLSS5_SHM_NAME      L"Local\\DLSS5DepthShim"
#define DLSS5_SHM_HEADER    4096u
#define DLSS5_SHM_SLOT_MAX  (1920u * 1080u * 4u)
#define DLSS5_SHM_SIZE      (DLSS5_SHM_HEADER + 2u * DLSS5_SHM_SLOT_MAX)

typedef struct ShmHeader {
    volatile LONG frame;     /* 每发布一帧 +1 */
    volatile LONG ready;
    volatile LONG slot;      /* 最近写好的 slot（0/1） */
    uint32_t width, height;
    uint32_t format;         /* 1 = R32F */
    uint32_t reversed;       /* 1 = reversed-Z 原始值（近=大） */
    uint32_t flip_y;         /* 0 = 层已翻转好，消费方不用再翻 */
    uint32_t bytes;          /* 单 slot 字节数 = w*h*4 */
    uint32_t reserved[6];
} ShmHeader;

static HANDLE         g_shm_map  = NULL;
static unsigned char *g_shm_base = NULL;
static ShmHeader     *g_shm_hdr  = NULL;
static int            g_shm_failed = 0;
static int            g_shm_enabled = 0;   /* <SHIM_BASE_DIR>\SHM 存在才启用连续桥 */


/* M2：候选场景深度图集合（游戏双缓冲，通常 2 张） */
static VkImage g_depth_set[4];
static int     g_depth_set_count = 0;

/* m9（2026-12-05 15:2x）：画质阶段需要的健壮性——场景切换会销毁旧深度图。
   旧集合不淘汰 -> 4 个槽被死图占满 -> 新场景的深度图进不来，桥永久停摆
   （实测 15:10:27 场景切换后所有 capture/shm 停止，force 仍可抓）。
   这里加：LRU 淘汰 + vkDestroyImage 清理 + 全平图冷却 + pending 看门狗 +
   热恢复开关 CLEAR_CANDIDATES / DRAWS_MIN。 */
static unsigned g_depth_set_use[4];   /* 每槽最近使用序号（LRU） */
static unsigned g_depth_use_seq = 0;
static VkImage  g_flat_ban_image[8]; /* 发布全平被剔除的图（冷却期内不再进集合） */
static LONG     g_flat_ban_until[8]; /* 冷却到 g_pub_count >= 该值 */
static LONG     g_flat_ban_rr = 0;
static volatile LONG g_stall_submits = 0; /* pending 未完成时的 submit 计数（看门狗） */
static volatile LONG g_draws_min_override = -1; /* <SHIM_BASE_DIR>\DRAWS_MIN；-1 = 默认 */

static volatile LONG g_frame_seq    = 0;    /* vkQueueSubmit 计数 */
static volatile LONG g_captured_seq = -1;   /* 已抓过的 frame_seq */
static int       g_pending_is_float = 0;
static VkFence   g_pending_fence = VK_NULL_HANDLE;
static VkDevice  g_pending_dev = VK_NULL_HANDLE;
static int       g_pending_waits = 0;
static volatile LONG g_dump_png = 0;
static uint32_t  g_shm_frame = 0;
static LONG      g_shm_publish_count = 0;

/* 诊断：每帧抓取/发布的耗时统计 + PAUSE 总开关（A/B 测性能用） */
static volatile LONG g_paused        = 0;   /* <SHIM_BASE_DIR>\PAUSE 存在 -> 暂停抓取 */
static volatile LONG g_no_publish    = 0;   /* <SHIM_BASE_DIR>\NO_PUBLISH 存在 -> 只 copy 不发布 */
static LONG          g_pub_count     = 0;
static LONG          g_cap_log_count = 0;
static double        g_pub_ms_total  = 0.0;
static double        g_rec_ms_total  = 0.0;
static LONG          g_stat_n0       = 0;   /* 上一次统计时的发布计数（窗口起点） */
static DWORD         g_stat_tick0    = 0;
static LARGE_INTEGER g_qpc_freq;
static int           g_qpc_ok        = 0;

static volatile LONG g_begin_rendering_calls = 0;
static volatile LONG g_execute_commands_calls = 0;
static volatile LONG g_view_count = 0;
static volatile LONG g_cmd_count = 0;

/* ------------------------------------------------------------------ */
/* 日志（前置声明）                                                    */
/* ------------------------------------------------------------------ */

static void shim_log(const char *fmt, ...);
static void shim_warn(const char *fmt, ...);

/* ------------------------------------------------------------------ */
/* 小工具                                                              */
/* ------------------------------------------------------------------ */

static int file_exists(const char *path)
{
    DWORD a = GetFileAttributesA(path);
    return (a != INVALID_FILE_ATTRIBUTES) && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

/* QPC 毫秒时钟（诊断用；频率只取一次） */
static double qpc_ms(void)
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

/* M1 开关：<SHIM_BASE_DIR>\FORCE_STORE_DEPTH 存在时，把“深度附件 storeOp=DONT_CARE”
   的 render pass 改成 STORE。否则 tiled/优化路径会在 pass 结束时丢弃深度内容，
   导致回读到全 0（实测见 evidence/m1）。 */
static int force_store_depth(void)
{
    return file_exists(SHIM_DIR "FORCE_STORE_DEPTH");
}

static void wide_to_utf8(const wchar_t *w, char *out, size_t cap)
{
    if (!w || !cap) { if (cap) out[0] = 0; return; }
    if (WideCharToMultiByte(CP_UTF8, 0, w, -1, out, (int)cap, NULL, NULL) <= 0)
        out[0] = 0;
}

static int process_is_elevated(void)
{
    HANDLE tok = NULL;
    TOKEN_ELEVATION elev;
    DWORD ret = 0;
    int result;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok))
        return -1;
    if (GetTokenInformation(tok, TokenElevation, &elev, sizeof(elev), &ret))
        result = elev.TokenIsElevated ? 1 : 0;
    else
        result = -1;
    CloseHandle(tok);
    return result;
}

static void env_dump_line(const char *name)
{
    char  buf[512];
    DWORD n;
    SetLastError(0);
    n = GetEnvironmentVariableA(name, buf, sizeof(buf));
    if (n > 0 && n < sizeof(buf))
        shim_log("%s=%s", name, buf);
    else if (n == 0 && GetLastError() == ERROR_ENVVAR_NOT_FOUND)
        shim_log("%s=(unset)", name);
    else
        shim_log("%s=(too long or unreadable)", name);
}

/* ------------------------------------------------------------------ */
/* 日志实现                                                            */
/* ------------------------------------------------------------------ */

static void shim_logv(const char *level, const char *fmt, va_list ap)
{
    char       msg[4096];
    char       line[4600];
    SYSTEMTIME st;
    HANDLE     h;
    DWORD      written = 0;
    int        n;

    if (!g_enabled || !g_initialized)
        return;

    vsnprintf(msg, sizeof(msg) - 1, fmt, ap);
    msg[sizeof(msg) - 1] = 0;

    GetLocalTime(&st);
    n = snprintf(line, sizeof(line), "%04u-%02u-%02u %02u:%02u:%02u.%03u [+%6llums] %-4s %s\n",
                 (unsigned)st.wYear, (unsigned)st.wMonth, (unsigned)st.wDay,
                 (unsigned)st.wHour, (unsigned)st.wMinute, (unsigned)st.wSecond,
                 (unsigned)st.wMilliseconds,
                 (unsigned long long)(GetTickCount64() - g_start_ms),
                 level, msg);
    if (n <= 0)
        return;
    if ((size_t)n >= sizeof(line))
        n = (int)sizeof(line) - 1;

    EnterCriticalSection(&g_lock_log);
    h = CreateFileA(SHIM_LOG_PATH, FILE_APPEND_DATA,
                    FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                    OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h != INVALID_HANDLE_VALUE) {
        WriteFile(h, line, (DWORD)n, &written, NULL);
        CloseHandle(h);
    }
    LeaveCriticalSection(&g_lock_log);
}

static void shim_log(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    shim_logv("INFO", fmt, ap);
    va_end(ap);
}

static void shim_warn(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    shim_logv("WARN", fmt, ap);
    va_end(ap);
}

static size_t cat(char *buf, size_t cap, size_t off, const char *fmt, ...)
{
    va_list ap;
    int     n;
    if (off >= cap - 1) return cap - 1;
    va_start(ap, fmt);
    n = vsnprintf(buf + off, cap - off, fmt, ap);
    va_end(ap);
    if (n < 0) return off;
    if ((size_t)n >= cap - off) return cap - 1;
    return off + (size_t)n;
}

/* ------------------------------------------------------------------ */
/* 名称表                                                              */
/* ------------------------------------------------------------------ */

static int format_is_depth(VkFormat f)
{
    switch (f) {
    case VK_FORMAT_D16_UNORM:
    case VK_FORMAT_X8_D24_UNORM_PACK32:
    case VK_FORMAT_D32_SFLOAT:
    case VK_FORMAT_S8_UINT:
    case VK_FORMAT_D16_UNORM_S8_UINT:
    case VK_FORMAT_D24_UNORM_S8_UINT:
    case VK_FORMAT_D32_SFLOAT_S8_UINT:
        return 1;
    default:
        return 0;
    }
}

static const char *format_name(VkFormat f)
{
    switch (f) {
    case VK_FORMAT_UNDEFINED:           return "UNDEFINED";
    case VK_FORMAT_R32_SFLOAT:          return "R32_SFLOAT";
    case VK_FORMAT_R8G8B8A8_UNORM:      return "R8G8B8A8_UNORM";
    case VK_FORMAT_B8G8R8A8_UNORM:      return "B8G8R8A8_UNORM";
    case VK_FORMAT_R16G16_SFLOAT:       return "R16G16_SFLOAT";
    case VK_FORMAT_R16G16B16A16_SFLOAT: return "R16G16B16A16_SFLOAT";
    case VK_FORMAT_R8G8B8A8_SRGB:       return "R8G8B8A8_SRGB";
    case VK_FORMAT_D16_UNORM:           return "D16_UNORM";
    case VK_FORMAT_X8_D24_UNORM_PACK32: return "X8_D24_UNORM_PACK32";
    case VK_FORMAT_D32_SFLOAT:          return "D32_SFLOAT";
    case VK_FORMAT_S8_UINT:             return "S8_UINT";
    case VK_FORMAT_D16_UNORM_S8_UINT:   return "D16_UNORM_S8_UINT";
    case VK_FORMAT_D24_UNORM_S8_UINT:   return "D24_UNORM_S8_UINT";
    case VK_FORMAT_D32_SFLOAT_S8_UINT:  return "D32_SFLOAT_S8_UINT";
    default:                            return "other";
    }
}

static const char *phys_type_name(VkPhysicalDeviceType t)
{
    switch (t) {
    case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU: return "INTEGRATED_GPU";
    case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU:   return "DISCRETE_GPU";
    case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU:    return "VIRTUAL_GPU";
    case VK_PHYSICAL_DEVICE_TYPE_CPU:            return "CPU";
    default:                                     return "OTHER";
    }
}

static const char *samples_name(VkSampleCountFlagBits s)
{
    switch (s) {
    case VK_SAMPLE_COUNT_1_BIT:  return "1";
    case VK_SAMPLE_COUNT_2_BIT:  return "2";
    case VK_SAMPLE_COUNT_4_BIT:  return "4";
    case VK_SAMPLE_COUNT_8_BIT:  return "8";
    case VK_SAMPLE_COUNT_16_BIT: return "16";
    case VK_SAMPLE_COUNT_32_BIT: return "32";
    case VK_SAMPLE_COUNT_64_BIT: return "64";
    default:                     return "?";
    }
}

static const char *loadop_name(VkAttachmentLoadOp op)
{
    switch (op) {
    case VK_ATTACHMENT_LOAD_OP_LOAD:      return "LOAD";
    case VK_ATTACHMENT_LOAD_OP_CLEAR:     return "CLEAR";
    case VK_ATTACHMENT_LOAD_OP_DONT_CARE: return "DONT_CARE";
    default:                              return "?";
    }
}

static const char *storeop_name(VkAttachmentStoreOp op)
{
    switch (op) {
    case VK_ATTACHMENT_STORE_OP_STORE:     return "STORE";
    case VK_ATTACHMENT_STORE_OP_DONT_CARE: return "DONT_CARE";
    default:                               return "?";
    }
}

static const char *layout_name(VkImageLayout l)
{
    switch (l) {
    case VK_IMAGE_LAYOUT_UNDEFINED:                        return "UNDEFINED";
    case VK_IMAGE_LAYOUT_GENERAL:                          return "GENERAL";
    case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:         return "COLOR_ATT";
    case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL: return "DS_ATT";
    case VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL:  return "DS_READ";
    case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:         return "SHADER_READ";
    case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:             return "TRANSFER_SRC";
    case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:             return "TRANSFER_DST";
    case VK_IMAGE_LAYOUT_PRESENT_SRC_KHR:                  return "PRESENT_SRC";
    default:                                               return "other";
    }
}

static const char *tiling_name(VkImageTiling t)
{
    switch (t) {
    case VK_IMAGE_TILING_OPTIMAL: return "OPTIMAL";
    case VK_IMAGE_TILING_LINEAR:  return "LINEAR";
    default:                      return "other";
    }
}

static void usage_str(VkImageUsageFlags u, char *buf, size_t cap)
{
    size_t off = 0;
    buf[0] = 0;
    if (u & VK_IMAGE_USAGE_TRANSFER_SRC_BIT)             off = cat(buf, cap, off, "TRANSFER_SRC|");
    if (u & VK_IMAGE_USAGE_TRANSFER_DST_BIT)             off = cat(buf, cap, off, "TRANSFER_DST|");
    if (u & VK_IMAGE_USAGE_SAMPLED_BIT)                  off = cat(buf, cap, off, "SAMPLED|");
    if (u & VK_IMAGE_USAGE_STORAGE_BIT)                  off = cat(buf, cap, off, "STORAGE|");
    if (u & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)         off = cat(buf, cap, off, "COLOR_ATT|");
    if (u & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT) off = cat(buf, cap, off, "DEPTH_STENCIL_ATT|");
    if (u & VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT)     off = cat(buf, cap, off, "TRANSIENT|");
    if (u & VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT)         off = cat(buf, cap, off, "INPUT_ATT|");
    if (off > 0 && buf[off - 1] == '|') buf[off - 1] = 0;
    else if (off == 0) cat(buf, cap, 0, "0");
}

static void queue_flags_str(VkQueueFlags f, char *buf, size_t cap)
{
    size_t off = 0;
    buf[0] = 0;
    if (f & VK_QUEUE_GRAPHICS_BIT)       off = cat(buf, cap, off, "GRAPHICS|");
    if (f & VK_QUEUE_COMPUTE_BIT)        off = cat(buf, cap, off, "COMPUTE|");
    if (f & VK_QUEUE_TRANSFER_BIT)       off = cat(buf, cap, off, "TRANSFER|");
    if (f & VK_QUEUE_SPARSE_BINDING_BIT) off = cat(buf, cap, off, "SPARSE|");
    if (off > 0 && buf[off - 1] == '|') buf[off - 1] = 0;
    else if (off == 0) cat(buf, cap, 0, "0");
}

/* ------------------------------------------------------------------ */
/* 初始化                                                              */
/* ------------------------------------------------------------------ */

static void log_banner(void)
{
    char    exe[1024] = {0};
    char    dll[1024] = {0};
    wchar_t wbuf[1024];
    HMODULE self = NULL;
    int     elev;

    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                       GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       (LPCWSTR)(void *)&log_banner, &self);
    if (self && GetModuleFileNameW(self, wbuf, 1024))
        wide_to_utf8(wbuf, dll, sizeof(dll));
    if (GetModuleFileNameW(NULL, wbuf, 1024))
        wide_to_utf8(wbuf, exe, sizeof(exe));
    elev = process_is_elevated();

    shim_log("================================================================");
    shim_log("=== vk_depth_shim %s (M0, log-only) loaded ===", SHIM_VERSION);
    shim_log("  process   : %s", exe);
    shim_log("  pid       : %lu   elevated=%d (-1=unknown)", (unsigned long)g_pid, elev);
    shim_log("  layer dll : %s", dll);
    shim_log("  cmdline   : %s", GetCommandLineA());
    shim_log("  enable    : %s", SHIM_ENABLE_PATH);
    {
        wchar_t loader[1024];
        HMODULE hv = GetModuleHandleW(L"vulkan-1.dll");
        if (hv && GetModuleFileNameW(hv, loader, 1024)) {
            char a[1024];
            wide_to_utf8(loader, a, sizeof(a));
            shim_log("  loader    : %s", a);
        } else {
            shim_log("  loader    : vulkan-1.dll not mapped (?)");
        }
    }
    env_dump_line("VK_LOADER_DEBUG");
    env_dump_line("VK_LOADER_LAYERS_ALLOW");
    env_dump_line("VK_LOADER_LAYERS_DISABLE");
    env_dump_line("VK_LOADER_LAYERS_ENABLE");
    env_dump_line("VK_LAYER_PATH");
    env_dump_line("VK_ADD_LAYER_PATH");
    env_dump_line("VK_ICD_FILENAMES");
    env_dump_line("VK_DRIVER_FILES");
    env_dump_line("VK_INSTANCE_LAYERS");
    env_dump_line("DISABLE_VK_LAYER_renderdoc_depth_shim_m0");
    shim_log("================================================================");
}

/* M3：<SHIM_BASE_DIR>\DEPTH_SIZE 内容形如 "1632x920"。存在时只接受该尺寸的深度图，
   并把 draws 阈值从 200 放宽到 16 —— 过场/对话场景只画关键角色，draw 会掉到 100 左右，
   但深度仍然是主相机深度（实测 2026-12-05 11:49 对话场景 draws=112）。 */
static uint32_t g_depth_size_w = 0;
static uint32_t g_depth_size_h = 0;
static volatile LONG g_copy_rows = 0;   /* 压测用：只 copy 前 N 行（0=全图） */
static volatile LONG g_capture_every = 1;  /* 每 N 帧抓一次（1=每帧） */
/* 默认走"image -> 显存线性缓冲 -> 主机"两段拷贝：
   直接 image->host 可见缓冲在 gfxstream 上是逐像素慢回读（6 MB ≈ 19 ms），
   两段拷贝实测把全链路从 24 fps 拉回 48 fps（2026-12-05 12:10）。 */
static volatile LONG g_copy_via_device = 1; /* 0 = 老路径（COPY_DIRECT 标记） */

static void read_depth_size_marker(void)
{
    HANDLE h;
    char   buf[64];
    DWORD  rd = 0;
    int    w = 0, hh = 0;

    g_depth_size_w = 0;
    g_depth_size_h = 0;
    h = CreateFileA(SHIM_DIR "DEPTH_SIZE", GENERIC_READ,
                    FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return;
    if (ReadFile(h, buf, sizeof(buf) - 1, &rd, NULL) && rd > 0) {
        buf[rd] = 0;
        if (sscanf(buf, "%dx%d", &w, &hh) == 2 && w > 0 && hh > 0) {
            g_depth_size_w = (uint32_t)w;
            g_depth_size_h = (uint32_t)hh;
        }
    }
    CloseHandle(h);
}

/* 读一个"内容为整数"的可选 marker；不存在返回 -1 */
static int read_int_marker(const char *path)
{
    HANDLE h;
    char   buf[32];
    DWORD  rd = 0;
    int    v = 0;

    h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return -1;
    if (ReadFile(h, buf, sizeof(buf) - 1, &rd, NULL) && rd > 0) {
        buf[rd] = 0;
        if (sscanf(buf, "%d", &v) != 1) v = 0;
    } else {
        v = 0;
    }
    CloseHandle(h);
    return v;
}

static BOOL CALLBACK shim_init_cb(PINIT_ONCE once, PVOID param, PVOID *ctx)
{
    (void)once; (void)param; (void)ctx;
    InitializeCriticalSection(&g_lock_maps);
    InitializeCriticalSection(&g_lock_log);
    g_pid      = GetCurrentProcessId();
    g_start_ms = GetTickCount64();
    memset(g_insts, 0, sizeof(g_insts));
    memset(g_phys, 0, sizeof(g_phys));
    memset(g_devs, 0, sizeof(g_devs));
    memset(g_queues, 0, sizeof(g_queues));
    memset(g_depth_images, 0, sizeof(g_depth_images));
    memset(g_rps, 0, sizeof(g_rps));
    g_enabled     = file_exists(SHIM_ENABLE_PATH);
    g_shm_enabled = file_exists(SHIM_DIR "SHM") ? 1 : 0;
    g_copy_via_device = file_exists(SHIM_DIR "COPY_DIRECT") ? 0 : 1;
    read_depth_size_marker();
    g_initialized = 1;
    if (g_enabled) {
        log_banner();
        shim_log("vk_depth_shim build: m9 (LRU candidates + vkDestroyImage cleanup + pending watchdog + DRAWS_MIN/CLEAR_CANDIDATES)");
        if (g_depth_size_w && g_depth_size_h)
            shim_log("DEPTH_SIZE 限定: %ux%u（draws>=16 即抓；过场/对话场景也用这张）",
                     g_depth_size_w, g_depth_size_h);
    }
    return TRUE;
}

static void shim_init(void)
{
    InitOnceExecuteOnce(&g_once, shim_init_cb, NULL, NULL);
}

/* ------------------------------------------------------------------ */
/* 表操作（调用方必须持有 g_lock_maps）                                 */
/* ------------------------------------------------------------------ */

static InstRec *inst_add(VkInstance instance)
{
    unsigned i;
    for (i = 0; i < MAX_INSTANCES; i++) {
        if (!g_insts[i].used) {
            g_insts[i].used     = 1;
            g_insts[i].instance = instance;
            g_insts[i].id       = ++g_instance_created;
            return &g_insts[i];
        }
    }
    return NULL;
}

static InstRec *inst_find(VkInstance instance)
{
    unsigned i;
    for (i = 0; i < MAX_INSTANCES; i++)
        if (g_insts[i].used && g_insts[i].instance == instance)
            return &g_insts[i];
    return NULL;
}

static void inst_remove(VkInstance instance)
{
    InstRec *r = inst_find(instance);
    if (r) r->used = 0;
}

static void phys_set(VkPhysicalDevice phys, VkInstance instance)
{
    unsigned i, free_i = MAX_PHYS_DEVICES;
    for (i = 0; i < MAX_PHYS_DEVICES; i++) {
        if (g_phys[i].used && g_phys[i].phys == phys) {
            g_phys[i].instance = instance;
            return;
        }
        if (!g_phys[i].used && free_i == MAX_PHYS_DEVICES)
            free_i = i;
    }
    if (free_i < MAX_PHYS_DEVICES) {
        g_phys[free_i].used     = 1;
        g_phys[free_i].phys     = phys;
        g_phys[free_i].instance = instance;
    }
}

static VkInstance phys_instance(VkPhysicalDevice phys)
{
    unsigned i;
    for (i = 0; i < MAX_PHYS_DEVICES; i++)
        if (g_phys[i].used && g_phys[i].phys == phys)
            return g_phys[i].instance;
    return VK_NULL_HANDLE;
}

static VkInstance inst_any(void)
{
    unsigned i;
    for (i = 0; i < MAX_INSTANCES; i++)
        if (g_insts[i].used)
            return g_insts[i].instance;
    return VK_NULL_HANDLE;
}

static DevRec *dev_add(VkDevice dev, VkInstance instance, PFN_vkGetDeviceProcAddr next_gdpa,
                       PFN_vkGetInstanceProcAddr next_gipa, int has_swapchain_ext)
{
    unsigned i;
    for (i = 0; i < MAX_DEVICES; i++) {
        if (!g_devs[i].used) {
            memset(&g_devs[i], 0, sizeof(g_devs[i]));
            g_devs[i].used              = 1;
            g_devs[i].dev               = dev;
            g_devs[i].instance          = instance;
            g_devs[i].next_gdpa         = next_gdpa;
            g_devs[i].next_gipa         = next_gipa;
            g_devs[i].has_swapchain_ext = has_swapchain_ext;
            g_devs[i].id                = ++g_device_created;
            return &g_devs[i];
        }
    }
    return NULL;
}

static DevRec *dev_find(VkDevice dev)
{
    unsigned i;
    for (i = 0; i < MAX_DEVICES; i++)
        if (g_devs[i].used && g_devs[i].dev == dev)
            return &g_devs[i];
    return NULL;
}

static DevRec *dev_any(void)
{
    unsigned i;
    for (i = 0; i < MAX_DEVICES; i++)
        if (g_devs[i].used)
            return &g_devs[i];
    return NULL;
}

static void dev_remove(VkDevice dev)
{
    DevRec *r = dev_find(dev);
    if (r) r->used = 0;
}

static void queue_add(VkQueue queue, VkDevice dev)
{
    unsigned i;
    for (i = 0; i < MAX_QUEUES; i++) {
        if (g_queues[i].used && g_queues[i].queue == queue) {
            g_queues[i].dev = dev;
            return;
        }
    }
    for (i = 0; i < MAX_QUEUES; i++) {
        if (!g_queues[i].used) {
            g_queues[i].used  = 1;
            g_queues[i].queue = queue;
            g_queues[i].dev   = dev;
            return;
        }
    }
}

static VkDevice queue_device(VkQueue queue)
{
    unsigned i;
    for (i = 0; i < MAX_QUEUES; i++)
        if (g_queues[i].used && g_queues[i].queue == queue)
            return g_queues[i].dev;
    return VK_NULL_HANDLE;
}

static DepthImageRec *depth_image_add(VkImage image, const VkImageCreateInfo *ci)
{
    unsigned i;
    for (i = 0; i < MAX_DEPTH_IMAGES; i++) {
        if (!g_depth_images[i].used) {
            DepthImageRec *r = &g_depth_images[i];
            memset(r, 0, sizeof(*r));
            r->used         = 1;
            r->image        = image;
            r->format       = ci->format;
            r->width        = ci->extent.width;
            r->height       = ci->extent.height;
            r->mip_levels   = ci->mipLevels;
            r->array_layers = ci->arrayLayers;
            r->samples      = ci->samples;
            r->usage        = ci->usage;
            r->tiling       = ci->tiling;
            r->id           = ++g_image_depth;
            return r;
        }
    }
    return NULL;
}

static RpRec *rp_add(VkRenderPass rp, int32_t depth_att, VkFormat depth_format,
                     VkImageLayout initial_layout, VkImageLayout final_layout,
                     VkAttachmentLoadOp load_op, VkAttachmentStoreOp store_op,
                     VkSampleCountFlagBits samples)
{
    unsigned i;
    for (i = 0; i < MAX_RENDERPASSES; i++) {
        if (!g_rps[i].used) {
            g_rps[i].used                 = 1;
            g_rps[i].rp                   = rp;
            g_rps[i].depth_att            = depth_att;
            g_rps[i].depth_format         = depth_format;
            g_rps[i].depth_initial_layout = initial_layout;
            g_rps[i].depth_final_layout   = final_layout;
            g_rps[i].depth_load_op        = load_op;
            g_rps[i].depth_store_op       = store_op;
            g_rps[i].depth_samples        = samples;
            g_rps[i].id                   = ++g_renderpass_total;
            return &g_rps[i];
        }
    }
    return NULL;
}

static RpRec *rp_find(VkRenderPass rp)
{
    unsigned i;
    for (i = 0; i < MAX_RENDERPASSES; i++)
        if (g_rps[i].used && g_rps[i].rp == rp)
            return &g_rps[i];
    return NULL;
}

/* ------------------------------------------------------------------ */
/* 前向解析                                                            */
/* ------------------------------------------------------------------ */

static PFN_vkVoidFunction resolve_next_inst(VkInstance instance, const char *name)
{
    PFN_vkGetInstanceProcAddr gipa = g_next_gipa;
    if (!gipa) return NULL;
    return gipa(instance, name);
}

static PFN_vkVoidFunction resolve_next_dev(VkDevice device, const char *name)
{
    PFN_vkGetDeviceProcAddr   gdpa = NULL;
    PFN_vkGetInstanceProcAddr gipa = NULL;
    VkInstance                inst = VK_NULL_HANDLE;

    EnterCriticalSection(&g_lock_maps);
    {
        DevRec *d = dev_find(device);
        if (d) { gdpa = d->next_gdpa; gipa = d->next_gipa; inst = d->instance; }
    }
    LeaveCriticalSection(&g_lock_maps);
    if (gdpa) return gdpa(device, name);
    if (gipa) return gipa(inst, name);
    gdpa = g_next_gdpa;
    if (gdpa) return gdpa(device, name);
    return NULL;
}

/* ------------------------------------------------------------------ */
/* hook 前置声明                                                       */
/* ------------------------------------------------------------------ */

static VKAPI_ATTR VkResult VKAPI_CALL shim_CreateInstance(
    const VkInstanceCreateInfo *pCreateInfo, const VkAllocationCallbacks *pAllocator,
    VkInstance *pInstance);
static VKAPI_ATTR void VKAPI_CALL shim_DestroyInstance(
    VkInstance instance, const VkAllocationCallbacks *pAllocator);
static VKAPI_ATTR VkResult VKAPI_CALL shim_EnumeratePhysicalDevices(
    VkInstance instance, uint32_t *pCount, VkPhysicalDevice *pDevices);
static VKAPI_ATTR VkResult VKAPI_CALL shim_CreateDevice(
    VkPhysicalDevice physicalDevice, const VkDeviceCreateInfo *pCreateInfo,
    const VkAllocationCallbacks *pAllocator, VkDevice *pDevice);
static VKAPI_ATTR void VKAPI_CALL shim_DestroyDevice(
    VkDevice device, const VkAllocationCallbacks *pAllocator);
static VKAPI_ATTR VkResult VKAPI_CALL shim_CreateImage(
    VkDevice device, const VkImageCreateInfo *pCreateInfo,
    const VkAllocationCallbacks *pAllocator, VkImage *pImage);
static VKAPI_ATTR VkResult VKAPI_CALL shim_CreateRenderPass(
    VkDevice device, const VkRenderPassCreateInfo *pCreateInfo,
    const VkAllocationCallbacks *pAllocator, VkRenderPass *pRenderPass);
static VKAPI_ATTR VkResult VKAPI_CALL shim_CreateRenderPass2(
    VkDevice device, const VkRenderPassCreateInfo2 *pCreateInfo,
    const VkAllocationCallbacks *pAllocator, VkRenderPass *pRenderPass);
static VKAPI_ATTR VkResult VKAPI_CALL shim_CreateRenderPass2KHR(
    VkDevice device, const VkRenderPassCreateInfo2 *pCreateInfo,
    const VkAllocationCallbacks *pAllocator, VkRenderPass *pRenderPass);
static VKAPI_ATTR VkResult VKAPI_CALL shim_CreateFramebuffer(
    VkDevice device, const VkFramebufferCreateInfo *pCreateInfo,
    const VkAllocationCallbacks *pAllocator, VkFramebuffer *pFramebuffer);
static VKAPI_ATTR VkResult VKAPI_CALL shim_CreateSwapchainKHR(
    VkDevice device, const VkSwapchainCreateInfoKHR *pCreateInfo,
    const VkAllocationCallbacks *pAllocator, VkSwapchainKHR *pSwapchain);
static VKAPI_ATTR void VKAPI_CALL shim_GetDeviceQueue(
    VkDevice device, uint32_t queueFamilyIndex, uint32_t queueIndex, VkQueue *pQueue);
static VKAPI_ATTR void VKAPI_CALL shim_GetDeviceQueue2(
    VkDevice device, const VkDeviceQueueInfo2 *pQueueInfo, VkQueue *pQueue);
static VKAPI_ATTR VkResult VKAPI_CALL shim_QueueSubmit(
    VkQueue queue, uint32_t submitCount, const VkSubmitInfo *pSubmits, VkFence fence);
static VKAPI_ATTR VkResult VKAPI_CALL shim_QueuePresentKHR(
    VkQueue queue, const VkPresentInfoKHR *pPresentInfo);

/* M1 深度捕获：辅助函数（定义在文件后半段，供前面的 hook 调用） */
static VkImage view_find(VkImageView view);
static void    fb_record(VkFramebuffer fb, VkImage depth_image, VkFormat fmt,
                         VkImageLayout initial_layout, VkImageLayout final_layout,
                         VkAttachmentLoadOp load_op, VkAttachmentStoreOp store_op,
                         uint32_t width, uint32_t height);
static DepthImageRec *depth_image_find(VkImage image);
static void    pump_pending(VkDevice dev, VkFence fence);
static int     staging_ensure(DevRec *d, VkDeviceSize size);

/* ------------------------------------------------------------------ */
/* 辅助：pNext 链                                                      */
/* ------------------------------------------------------------------ */

static VkLayerInstanceCreateInfo *find_instance_link(const VkInstanceCreateInfo *ci)
{
    const VkBaseInStructure *p;
    if (!ci) return NULL;
    for (p = (const VkBaseInStructure *)ci->pNext; p; p = p->pNext) {
        if (p->sType == VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO) {
            VkLayerInstanceCreateInfo *li = (VkLayerInstanceCreateInfo *)p;
            if (li->function == VK_LAYER_LINK_INFO)
                return li;
        }
    }
    return NULL;
}

static VkLayerDeviceCreateInfo *find_device_link(const VkDeviceCreateInfo *ci)
{
    const VkBaseInStructure *p;
    if (!ci) return NULL;
    for (p = (const VkBaseInStructure *)ci->pNext; p; p = p->pNext) {
        if (p->sType == VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO) {
            VkLayerDeviceCreateInfo *li = (VkLayerDeviceCreateInfo *)p;
            if (li->function == VK_LAYER_LINK_INFO)
                return li;
        }
    }
    return NULL;
}

static int image_has_external_memory(const void *pnext)
{
    const VkBaseInStructure *p = (const VkBaseInStructure *)pnext;
    while (p) {
        if (p->sType == VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO)
            return 1;
        p = p->pNext;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* 实例级 hook 实现                                                    */
/* ------------------------------------------------------------------ */

static const char *g_ext_interest[] = {
    "VK_KHR_swapchain",
    "VK_KHR_external_memory",
    "VK_KHR_external_memory_win32",
    "VK_KHR_external_semaphore",
    "VK_KHR_external_semaphore_win32",
    "VK_KHR_dedicated_allocation",
    "VK_KHR_copy_commands2",
    "VK_EXT_tooling_info",
    "VK_KHR_buffer_device_address",
    "VK_KHR_image_format_list",
};

static void log_physical_device(VkInstance instance, VkPhysicalDevice phys, unsigned idx)
{
    PFN_vkGetPhysicalDeviceProperties            gp  = NULL;
    PFN_vkGetPhysicalDeviceQueueFamilyProperties gqf = NULL;
    PFN_vkEnumerateDeviceExtensionProperties     gde = NULL;
    VkPhysicalDeviceProperties props;
    uint32_t fam_count = 0, i;

    gp  = (PFN_vkGetPhysicalDeviceProperties)resolve_next_inst(instance, "vkGetPhysicalDeviceProperties");
    gqf = (PFN_vkGetPhysicalDeviceQueueFamilyProperties)resolve_next_inst(instance, "vkGetPhysicalDeviceQueueFamilyProperties");
    gde = (PFN_vkEnumerateDeviceExtensionProperties)resolve_next_inst(instance, "vkEnumerateDeviceExtensionProperties");

    if (!gp) { shim_warn("phy[%u]: vkGetPhysicalDeviceProperties resolved NULL", idx); return; }
    memset(&props, 0, sizeof(props));
    gp(phys, &props);
    shim_log("phy[%u] %p name=\"%s\" type=%s vendorID=0x%04X deviceID=0x%04X api=%u.%u.%u driver=0x%08X",
             idx, (void *)phys, props.deviceName, phys_type_name(props.deviceType),
             (unsigned)props.vendorID, (unsigned)props.deviceID,
             (unsigned)VK_VERSION_MAJOR(props.apiVersion),
             (unsigned)VK_VERSION_MINOR(props.apiVersion),
             (unsigned)VK_VERSION_PATCH(props.apiVersion),
             (unsigned)props.driverVersion);

    if (gqf) {
        gqf(phys, &fam_count, NULL);
        if (fam_count) {
            VkQueueFamilyProperties fams[16];
            uint32_t want = fam_count < 16 ? fam_count : 16;
            gqf(phys, &want, fams);
            for (i = 0; i < want; i++) {
                char qf[128];
                queue_flags_str(fams[i].queueFlags, qf, sizeof(qf));
                shim_log("  phy[%u].queueFamily[%u]: flags=%s count=%u ts=%u granularity=%ux%ux%u",
                         idx, i, qf, (unsigned)fams[i].queueCount,
                         (unsigned)fams[i].timestampValidBits,
                         (unsigned)fams[i].minImageTransferGranularity.width,
                         (unsigned)fams[i].minImageTransferGranularity.height,
                         (unsigned)fams[i].minImageTransferGranularity.depth);
            }
            if (fam_count > 16)
                shim_log("  phy[%u].queueFamily: ... %u more", idx, fam_count - 16);
        }
    }

    if (gde) {
        uint32_t ext_count = 0;
        int      has_swapchain = 0;
        char     interest[900];
        size_t   ioff = 0;
        VkResult er = gde(phys, NULL, &ext_count, NULL);

        interest[0] = 0;
        if (er == VK_SUCCESS || er == VK_INCOMPLETE) {
            shim_log("  phy[%u].deviceExtensions: count=%u", idx, ext_count);
            if (ext_count) {
                VkExtensionProperties *exts = (VkExtensionProperties *)HeapAlloc(
                    GetProcessHeap(), 0, sizeof(VkExtensionProperties) * (size_t)ext_count);
                if (exts) {
                    uint32_t want = ext_count, k;
                    VkResult lr = gde(phys, NULL, &want, exts);
                    if (lr == VK_SUCCESS || lr == VK_INCOMPLETE) {
                        unsigned n;
                        for (k = 0; k < want; k++)
                            if (strcmp(exts[k].extensionName, "VK_KHR_swapchain") == 0)
                                has_swapchain = 1;
                        for (n = 0; n < sizeof(g_ext_interest) / sizeof(g_ext_interest[0]); n++) {
                            for (k = 0; k < want; k++) {
                                if (strcmp(exts[k].extensionName, g_ext_interest[n]) == 0) {
                                    ioff = cat(interest, sizeof(interest), ioff, "%s ", g_ext_interest[n]);
                                    break;
                                }
                            }
                        }
                    }
                    HeapFree(GetProcessHeap(), 0, exts);
                }
            }
            shim_log("  phy[%u].hasSwapchain=%d interest=[%s]", idx, has_swapchain, interest);
        }
    }
}

static VKAPI_ATTR VkResult VKAPI_CALL shim_CreateInstance(
    const VkInstanceCreateInfo *pCreateInfo, const VkAllocationCallbacks *pAllocator,
    VkInstance *pInstance)
{
    VkLayerInstanceCreateInfo *chain;
    PFN_vkGetInstanceProcAddr  next_gipa;
    PFN_vkCreateInstance       fp;
    PFN_vkEnumerateInstanceVersion venum;
    VkResult                   r;
    char                       exts[1400];
    size_t                     off = 0;
    uint32_t                   i, api_ver = 0;

    shim_init();

    chain = find_instance_link(pCreateInfo);
    if (!chain || !chain->u.pLayerInfo) {
        shim_warn("vkCreateInstance: no VK_LAYER_LINK_INFO in pNext chain");
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    next_gipa = chain->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    chain->u.pLayerInfo = chain->u.pLayerInfo->pNext;
    g_next_gipa = next_gipa;
    if (!next_gipa) {
        shim_warn("vkCreateInstance: pfnNextGetInstanceProcAddr == NULL");
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    fp = (PFN_vkCreateInstance)next_gipa(NULL, "vkCreateInstance");
    if (!fp) {
        shim_warn("vkCreateInstance: next layer has no vkCreateInstance");
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    venum = (PFN_vkEnumerateInstanceVersion)next_gipa(NULL, "vkEnumerateInstanceVersion");
    if (venum) {
        uint32_t v = 0;
        if (venum(&v) == VK_SUCCESS) api_ver = v;
    }

    exts[0] = 0;
    for (i = 0; i < pCreateInfo->enabledExtensionCount && i < 24; i++)
        off = cat(exts, sizeof(exts), off, "%s ", pCreateInfo->ppEnabledExtensionNames[i]);

    shim_log("vkCreateInstance: app=\"%s\" appVer=%u engine=\"%s\" engineVer=%u apiVersion=%u.%u.%u loaderMaxApi=%u.%u.%u",
             (pCreateInfo->pApplicationInfo && pCreateInfo->pApplicationInfo->pApplicationName)
                 ? pCreateInfo->pApplicationInfo->pApplicationName : "(null)",
             pCreateInfo->pApplicationInfo ? pCreateInfo->pApplicationInfo->applicationVersion : 0,
             (pCreateInfo->pApplicationInfo && pCreateInfo->pApplicationInfo->pEngineName)
                 ? pCreateInfo->pApplicationInfo->pEngineName : "(null)",
             pCreateInfo->pApplicationInfo ? pCreateInfo->pApplicationInfo->engineVersion : 0,
             pCreateInfo->pApplicationInfo ? (unsigned)VK_VERSION_MAJOR(pCreateInfo->pApplicationInfo->apiVersion) : 0,
             pCreateInfo->pApplicationInfo ? (unsigned)VK_VERSION_MINOR(pCreateInfo->pApplicationInfo->apiVersion) : 0,
             pCreateInfo->pApplicationInfo ? (unsigned)VK_VERSION_PATCH(pCreateInfo->pApplicationInfo->apiVersion) : 0,
             (unsigned)VK_VERSION_MAJOR(api_ver), (unsigned)VK_VERSION_MINOR(api_ver),
             (unsigned)VK_VERSION_PATCH(api_ver));
    shim_log("  create: flags=0x%X layers=%u exts=%u [%s]",
             (unsigned)pCreateInfo->flags, (unsigned)pCreateInfo->enabledLayerCount,
             (unsigned)pCreateInfo->enabledExtensionCount, exts);

    r = fp(pCreateInfo, pAllocator, pInstance);
    if (r == VK_SUCCESS && pInstance) {
        InstRec *ir;
        EnterCriticalSection(&g_lock_maps);
        ir = inst_add(*pInstance);
        LeaveCriticalSection(&g_lock_maps);
        shim_log("  -> VK_SUCCESS instance=%p instId=%u", (void *)*pInstance, ir ? ir->id : 0);
    } else {
        shim_warn("  -> vkCreateInstance failed r=%d", (int)r);
    }
    return r;
}

static VKAPI_ATTR void VKAPI_CALL shim_DestroyInstance(VkInstance instance,
                                                       const VkAllocationCallbacks *pAllocator)
{
    PFN_vkDestroyInstance fp = NULL;
    shim_init();
    fp = (PFN_vkDestroyInstance)resolve_next_inst(instance, "vkDestroyInstance");
    shim_log("vkDestroyInstance: instance=%p", (void *)instance);
    if (fp) fp(instance, pAllocator);
    EnterCriticalSection(&g_lock_maps);
    inst_remove(instance);
    LeaveCriticalSection(&g_lock_maps);
}

static VKAPI_ATTR VkResult VKAPI_CALL shim_EnumeratePhysicalDevices(VkInstance instance,
                                                                   uint32_t *pCount,
                                                                   VkPhysicalDevice *pDevices)
{
    PFN_vkEnumeratePhysicalDevices fp = NULL;
    VkResult r;
    uint32_t i;

    shim_init();
    fp = (PFN_vkEnumeratePhysicalDevices)resolve_next_inst(instance, "vkEnumeratePhysicalDevices");
    if (!fp) {
        shim_warn("vkEnumeratePhysicalDevices: next NULL");
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    r = fp(instance, pCount, pDevices);
    shim_log("vkEnumeratePhysicalDevices: instance=%p args=%s -> r=%d count=%u",
             (void *)instance, pDevices ? "list" : "NULL", (int)r,
             (unsigned)(pCount ? *pCount : 0));
    if ((r == VK_SUCCESS || r == VK_INCOMPLETE) && pDevices && pCount) {
        for (i = 0; i < *pCount; i++) {
            EnterCriticalSection(&g_lock_maps);
            phys_set(pDevices[i], instance);
            LeaveCriticalSection(&g_lock_maps);
            log_physical_device(instance, pDevices[i], i);
        }
    }
    return r;
}

static int ext_enabled(const VkDeviceCreateInfo *ci, const char *name)
{
    uint32_t i;
    for (i = 0; i < ci->enabledExtensionCount; i++)
        if (ci->ppEnabledExtensionNames[i] && strcmp(ci->ppEnabledExtensionNames[i], name) == 0)
            return 1;
    return 0;
}

static VKAPI_ATTR VkResult VKAPI_CALL shim_CreateDevice(VkPhysicalDevice physicalDevice,
                                                        const VkDeviceCreateInfo *pCreateInfo,
                                                        const VkAllocationCallbacks *pAllocator,
                                                        VkDevice *pDevice)
{
    VkLayerDeviceCreateInfo  *chain;
    PFN_vkGetDeviceProcAddr   next_gdpa;
    PFN_vkGetInstanceProcAddr next_gipa_dev;
    PFN_vkCreateDevice        fp = NULL;
    VkInstance                instance = VK_NULL_HANDLE;
    VkResult                  r;
    char                      qs[900];
    char                      es[1600];
    size_t                    off;
    uint32_t                  i;
    int                       has_swapchain;

    shim_init();

    chain = find_device_link(pCreateInfo);
    if (!chain || !chain->u.pLayerInfo) {
        shim_warn("vkCreateDevice: no VK_LAYER_LINK_INFO in pNext chain");
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    next_gdpa     = chain->u.pLayerInfo->pfnNextGetDeviceProcAddr;
    next_gipa_dev = chain->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    chain->u.pLayerInfo = chain->u.pLayerInfo->pNext;
    if (next_gdpa) g_next_gdpa = next_gdpa;

    EnterCriticalSection(&g_lock_maps);
    instance = phys_instance(physicalDevice);
    if (instance == VK_NULL_HANDLE) instance = inst_any();
    LeaveCriticalSection(&g_lock_maps);

    if (next_gipa_dev)
        fp = (PFN_vkCreateDevice)next_gipa_dev(instance, "vkCreateDevice");
    if (!fp && g_next_gipa)
        fp = (PFN_vkCreateDevice)g_next_gipa(instance, "vkCreateDevice");
    if (!fp) {
        shim_warn("vkCreateDevice: cannot resolve next vkCreateDevice (instance=%p)", (void *)instance);
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    qs[0] = 0;
    off = 0;
    for (i = 0; i < pCreateInfo->queueCreateInfoCount && i < 8; i++) {
        const VkDeviceQueueCreateInfo *q = &pCreateInfo->pQueueCreateInfos[i];
        off = cat(qs, sizeof(qs), off, "[fam=%u cnt=%u] ",
                  (unsigned)q->queueFamilyIndex, (unsigned)q->queueCount);
    }
    es[0] = 0;
    off = 0;
    for (i = 0; i < pCreateInfo->enabledExtensionCount && i < 32; i++)
        off = cat(es, sizeof(es), off, "%s ", pCreateInfo->ppEnabledExtensionNames[i]);
    has_swapchain = ext_enabled(pCreateInfo, "VK_KHR_swapchain");

    shim_log("vkCreateDevice: physDev=%p instance=%p queues=%u %s exts=%u [%s] hasSwapchainExt=%d",
             (void *)physicalDevice, (void *)instance,
             (unsigned)pCreateInfo->queueCreateInfoCount, qs,
             (unsigned)pCreateInfo->enabledExtensionCount, es, has_swapchain);

    r = fp(physicalDevice, pCreateInfo, pAllocator, pDevice);
    if (r == VK_SUCCESS && pDevice) {
        DevRec  *d;
        unsigned dev_id = 0;
        unsigned total  = 0;
        EnterCriticalSection(&g_lock_maps);
        d = dev_add(*pDevice, instance, next_gdpa, next_gipa_dev, has_swapchain);
        if (d) { d->phys = physicalDevice; dev_id = d->id; total = g_device_created; }
        LeaveCriticalSection(&g_lock_maps);
        shim_log("  -> VK_SUCCESS device=%p devId=%u devicesCreated=%u hasSwapchainExt=%d",
                 (void *)*pDevice, dev_id, total, has_swapchain);
    } else {
        shim_warn("  -> vkCreateDevice failed r=%d", (int)r);
    }
    return r;
}

/* ------------------------------------------------------------------ */
/* 设备级 hook 实现                                                    */
/* ------------------------------------------------------------------ */

static VKAPI_ATTR void VKAPI_CALL shim_DestroyDevice(VkDevice device,
                                                     const VkAllocationCallbacks *pAllocator)
{
    PFN_vkDestroyDevice fp = NULL;
    shim_init();
    fp = (PFN_vkDestroyDevice)resolve_next_dev(device, "vkDestroyDevice");
    shim_log("vkDestroyDevice: device=%p", (void *)device);
    if (fp) fp(device, pAllocator);
    EnterCriticalSection(&g_lock_maps);
    dev_remove(device);
    LeaveCriticalSection(&g_lock_maps);
}

static VKAPI_ATTR VkResult VKAPI_CALL shim_CreateImage(VkDevice device,
                                                       const VkImageCreateInfo *pCreateInfo,
                                                       const VkAllocationCallbacks *pAllocator,
                                                       VkImage *pImage)
{
    PFN_vkCreateImage fp = NULL;
    VkResult          r;
    int               is_depth;

    shim_init();
    fp = (PFN_vkCreateImage)resolve_next_dev(device, "vkCreateImage");
    if (!fp) return VK_ERROR_INITIALIZATION_FAILED;

    is_depth = format_is_depth(pCreateInfo->format);
    r = fp(device, pCreateInfo, pAllocator, pImage);

    if (is_depth) {
        char           usage[256];
        DepthImageRec *rec = NULL;
        usage_str(pCreateInfo->usage, usage, sizeof(usage));
        if (r == VK_SUCCESS && pImage) {
            EnterCriticalSection(&g_lock_maps);
            rec = depth_image_add(*pImage, pCreateInfo);
            LeaveCriticalSection(&g_lock_maps);
        }
        shim_log("vkCreateImage DEPTH dev=%p imgId=%u: fmt=%s(%d) %ux%u samples=%s mips=%u layers=%u tiling=%s usage=%s flags=0x%X transferSrc=%s sampled=%s extMem=%d -> r=%d image=%p",
                 (void *)device, rec ? rec->id : 0, format_name(pCreateInfo->format), (int)pCreateInfo->format,
                 pCreateInfo->extent.width, pCreateInfo->extent.height,
                 samples_name(pCreateInfo->samples),
                 pCreateInfo->mipLevels, pCreateInfo->arrayLayers,
                 tiling_name(pCreateInfo->tiling), usage, (unsigned)pCreateInfo->flags,
                 (pCreateInfo->usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) ? "YES" : "NO",
                 (pCreateInfo->usage & VK_IMAGE_USAGE_SAMPLED_BIT) ? "YES" : "NO",
                 image_has_external_memory(pCreateInfo->pNext), (int)r,
                 (void *)(pImage ? *pImage : VK_NULL_HANDLE));
    } else {
        unsigned n;
        EnterCriticalSection(&g_lock_maps);
        n = ++g_image_total;
        LeaveCriticalSection(&g_lock_maps);
        if ((n % 500) == 0)
            shim_log("images(non-depth) total=%u depth=%u last=%s %ux%u usage=%s",
                     n, g_image_depth, format_name(pCreateInfo->format),
                     pCreateInfo->extent.width, pCreateInfo->extent.height,
                     (pCreateInfo->usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)
                         ? "COLOR_ATT" : "other");
    }
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL shim_CreateRenderPass(VkDevice device,
                                                            const VkRenderPassCreateInfo *pCreateInfo,
                                                            const VkAllocationCallbacks *pAllocator,
                                                            VkRenderPass *pRenderPass)
{
    PFN_vkCreateRenderPass fp = NULL;
    VkResult       r;
    int32_t        depth_att = -1;
    VkFormat       depth_fmt = VK_FORMAT_UNDEFINED;
    uint32_t       i;
    VkRenderPassCreateInfo ci_local;
    VkAttachmentDescription atts_local[8];
    int            rewrote = 0;

    shim_init();
    fp = (PFN_vkCreateRenderPass)resolve_next_dev(device, "vkCreateRenderPass");
    if (!fp) return VK_ERROR_INITIALIZATION_FAILED;

    for (i = 0; i < pCreateInfo->attachmentCount; i++) {
        if (format_is_depth(pCreateInfo->pAttachments[i].format)) {
            depth_att = (int32_t)i;
            depth_fmt = pCreateInfo->pAttachments[i].format;
            break;
        }
    }

    /* M1 开关：深度附件 storeOp=DONT_CARE 时改成 STORE，否则 pass 结束后深度内容被丢弃、无法回读 */
    ci_local = *pCreateInfo;
    if (depth_att >= 0 && force_store_depth() &&
        pCreateInfo->pAttachments[depth_att].storeOp == VK_ATTACHMENT_STORE_OP_DONT_CARE &&
        pCreateInfo->attachmentCount <= 8) {
        memcpy(atts_local, pCreateInfo->pAttachments,
               sizeof(VkAttachmentDescription) * pCreateInfo->attachmentCount);
        atts_local[depth_att].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        ci_local.pAttachments = atts_local;
        rewrote = 1;
    }

    r = fp(device, rewrote ? &ci_local : pCreateInfo, pAllocator, pRenderPass);

    if (r == VK_SUCCESS && pRenderPass) {
        RpRec *rec;
        VkImageLayout         il = VK_IMAGE_LAYOUT_UNDEFINED;
        VkImageLayout         fl = VK_IMAGE_LAYOUT_UNDEFINED;
        VkAttachmentLoadOp    lo = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        VkAttachmentStoreOp   so = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        VkSampleCountFlagBits sm = VK_SAMPLE_COUNT_1_BIT;
        if (depth_att >= 0) {
            const VkAttachmentDescription *da = &pCreateInfo->pAttachments[depth_att];
            il = da->initialLayout; fl = da->finalLayout;
            lo = da->loadOp; so = da->storeOp; sm = da->samples;
            if (rewrote) so = VK_ATTACHMENT_STORE_OP_STORE;
        }
        EnterCriticalSection(&g_lock_maps);
        rec = rp_add(*pRenderPass, depth_att, depth_fmt, il, fl, lo, so, sm);
        if (!rec) g_renderpass_total++;
        LeaveCriticalSection(&g_lock_maps);
        if (depth_att >= 0) {
            const VkAttachmentDescription *a = &pCreateInfo->pAttachments[depth_att];
            shim_log("vkCreateRenderPass DEPTH dev=%p rpId=%u: rp=%p depthAtt=%d fmt=%s(%d) samples=%s load=%s store=%s stLayout=%s finLayout=%s subpasses=%u atts=%u%s",
                     (void *)device, rec ? rec->id : 0, (void *)*pRenderPass, (int)depth_att,
                     format_name(a->format), (int)a->format, samples_name(a->samples),
                     loadop_name(a->loadOp), storeop_name(a->storeOp),
                     layout_name(a->initialLayout), layout_name(a->finalLayout),
                     (unsigned)pCreateInfo->subpassCount, (unsigned)pCreateInfo->attachmentCount,
                     rewrote ? "  [storeOp DONT_CARE -> STORE]" : "");
            for (i = 0; i < pCreateInfo->subpassCount; i++) {
                const VkSubpassDescription *sp = &pCreateInfo->pSubpasses[i];
                shim_log("  subpass[%u]: colors=%u inputs=%u depthAtt=%d (%s)",
                         i, (unsigned)sp->colorAttachmentCount, (unsigned)sp->inputAttachmentCount,
                         sp->pDepthStencilAttachment ? (int)sp->pDepthStencilAttachment->attachment : -1,
                         sp->pDepthStencilAttachment
                             ? layout_name(sp->pDepthStencilAttachment->layout) : "none");
            }
        }
    } else if (r != VK_SUCCESS) {
        shim_warn("vkCreateRenderPass failed r=%d", (int)r);
    }
    return r;
}

/* vkCreateRenderPass2 / vkCreateRenderPass2KHR：gfxstream 常用这条路径，M0 先只记录 */
static VKAPI_ATTR VkResult VKAPI_CALL shim_CreateRenderPass2KHR(VkDevice device,
                                                                const VkRenderPassCreateInfo2 *pCreateInfo,
                                                                const VkAllocationCallbacks *pAllocator,
                                                                VkRenderPass *pRenderPass)
{
    PFN_vkCreateRenderPass2KHR fp = NULL;
    VkResult       r;
    int32_t        depth_att = -1;
    VkFormat       depth_fmt = VK_FORMAT_UNDEFINED;
    uint32_t       i;
    VkRenderPassCreateInfo2 ci_local;
    VkAttachmentDescription2 atts_local[8];
    int            rewrote = 0;

    shim_init();
    fp = (PFN_vkCreateRenderPass2KHR)resolve_next_dev(device, "vkCreateRenderPass2KHR");
    if (!fp) {
        shim_warn("vkCreateRenderPass2KHR: next has no such function");
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    for (i = 0; i < pCreateInfo->attachmentCount; i++) {
        if (format_is_depth(pCreateInfo->pAttachments[i].format)) {
            depth_att = (int32_t)i;
            depth_fmt = pCreateInfo->pAttachments[i].format;
            break;
        }
    }

    ci_local = *pCreateInfo;
    if (depth_att >= 0 && force_store_depth() &&
        pCreateInfo->pAttachments[depth_att].storeOp == VK_ATTACHMENT_STORE_OP_DONT_CARE &&
        pCreateInfo->attachmentCount <= 8) {
        memcpy(atts_local, pCreateInfo->pAttachments,
               sizeof(VkAttachmentDescription2) * pCreateInfo->attachmentCount);
        atts_local[depth_att].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        ci_local.pAttachments = atts_local;
        rewrote = 1;
    }

    r = fp(device, rewrote ? &ci_local : pCreateInfo, pAllocator, pRenderPass);

    if (r == VK_SUCCESS && pRenderPass) {
        RpRec *rec;
        VkImageLayout         il = VK_IMAGE_LAYOUT_UNDEFINED;
        VkImageLayout         fl = VK_IMAGE_LAYOUT_UNDEFINED;
        VkAttachmentLoadOp    lo = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        VkAttachmentStoreOp   so = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        VkSampleCountFlagBits sm = VK_SAMPLE_COUNT_1_BIT;
        if (depth_att >= 0) {
            const VkAttachmentDescription2 *da = &pCreateInfo->pAttachments[depth_att];
            il = da->initialLayout; fl = da->finalLayout;
            lo = da->loadOp; so = da->storeOp; sm = da->samples;
            if (rewrote) so = VK_ATTACHMENT_STORE_OP_STORE;
        }
        EnterCriticalSection(&g_lock_maps);
        rec = rp_add(*pRenderPass, depth_att, depth_fmt, il, fl, lo, so, sm);
        if (!rec) g_renderpass_total++;
        LeaveCriticalSection(&g_lock_maps);
        if (depth_att >= 0) {
            const VkAttachmentDescription2 *a = &pCreateInfo->pAttachments[depth_att];
            shim_log("vkCreateRenderPass2KHR DEPTH dev=%p rpId=%u: rp=%p depthAtt=%d fmt=%s(%d) samples=%s load=%s store=%s stLayout=%s finLayout=%s subpasses=%u atts=%u%s",
                     (void *)device, rec ? rec->id : 0, (void *)*pRenderPass, (int)depth_att,
                     format_name(a->format), (int)a->format, samples_name(a->samples),
                     loadop_name(a->loadOp), storeop_name(a->storeOp),
                     layout_name(a->initialLayout), layout_name(a->finalLayout),
                     (unsigned)pCreateInfo->subpassCount, (unsigned)pCreateInfo->attachmentCount,
                     rewrote ? "  [storeOp DONT_CARE -> STORE]" : "");
            for (i = 0; i < pCreateInfo->subpassCount; i++) {
                const VkSubpassDescription2 *sp = &pCreateInfo->pSubpasses[i];
                shim_log("  subpass[%u]: colors=%u inputs=%u depthAtt=%d (%s)",
                         i, (unsigned)sp->colorAttachmentCount, (unsigned)sp->inputAttachmentCount,
                         sp->pDepthStencilAttachment ? (int)sp->pDepthStencilAttachment->attachment : -1,
                         sp->pDepthStencilAttachment
                             ? layout_name(sp->pDepthStencilAttachment->layout) : "none");
            }
        }
    } else if (r != VK_SUCCESS) {
        shim_warn("vkCreateRenderPass2KHR failed r=%d", (int)r);
    }
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL shim_CreateRenderPass2(VkDevice device,
                                                             const VkRenderPassCreateInfo2 *pCreateInfo,
                                                             const VkAllocationCallbacks *pAllocator,
                                                             VkRenderPass *pRenderPass)
{
    PFN_vkCreateRenderPass2 fp = NULL;
    VkResult       r;
    int32_t        depth_att = -1;
    VkFormat       depth_fmt = VK_FORMAT_UNDEFINED;
    uint32_t       i;
    VkRenderPassCreateInfo2 ci_local;
    VkAttachmentDescription2 atts_local[8];
    int            rewrote = 0;

    shim_init();
    fp = (PFN_vkCreateRenderPass2)resolve_next_dev(device, "vkCreateRenderPass2");
    if (!fp) return VK_ERROR_INITIALIZATION_FAILED;

    for (i = 0; i < pCreateInfo->attachmentCount; i++) {
        if (format_is_depth(pCreateInfo->pAttachments[i].format)) {
            depth_att = (int32_t)i;
            depth_fmt = pCreateInfo->pAttachments[i].format;
            break;
        }
    }

    ci_local = *pCreateInfo;
    if (depth_att >= 0 && force_store_depth() &&
        pCreateInfo->pAttachments[depth_att].storeOp == VK_ATTACHMENT_STORE_OP_DONT_CARE &&
        pCreateInfo->attachmentCount <= 8) {
        memcpy(atts_local, pCreateInfo->pAttachments,
               sizeof(VkAttachmentDescription2) * pCreateInfo->attachmentCount);
        atts_local[depth_att].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        ci_local.pAttachments = atts_local;
        rewrote = 1;
    }

    r = fp(device, rewrote ? &ci_local : pCreateInfo, pAllocator, pRenderPass);

    if (r == VK_SUCCESS && pRenderPass) {
        RpRec *rec;
        VkImageLayout         il = VK_IMAGE_LAYOUT_UNDEFINED;
        VkImageLayout         fl = VK_IMAGE_LAYOUT_UNDEFINED;
        VkAttachmentLoadOp    lo = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        VkAttachmentStoreOp   so = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        VkSampleCountFlagBits sm = VK_SAMPLE_COUNT_1_BIT;
        if (depth_att >= 0) {
            const VkAttachmentDescription2 *da = &pCreateInfo->pAttachments[depth_att];
            il = da->initialLayout; fl = da->finalLayout;
            lo = da->loadOp; so = da->storeOp; sm = da->samples;
            if (rewrote) so = VK_ATTACHMENT_STORE_OP_STORE;
        }
        EnterCriticalSection(&g_lock_maps);
        rec = rp_add(*pRenderPass, depth_att, depth_fmt, il, fl, lo, so, sm);
        if (!rec) g_renderpass_total++;
        LeaveCriticalSection(&g_lock_maps);
        if (depth_att >= 0) {
            const VkAttachmentDescription2 *a = &pCreateInfo->pAttachments[depth_att];
            shim_log("vkCreateRenderPass2 DEPTH dev=%p rpId=%u: rp=%p depthAtt=%d fmt=%s(%d) samples=%s load=%s store=%s subpasses=%u atts=%u%s",
                     (void *)device, rec ? rec->id : 0, (void *)*pRenderPass, (int)depth_att,
                     format_name(a->format), (int)a->format, samples_name(a->samples),
                     loadop_name(a->loadOp), storeop_name(a->storeOp),
                     (unsigned)pCreateInfo->subpassCount, (unsigned)pCreateInfo->attachmentCount,
                     rewrote ? "  [storeOp DONT_CARE -> STORE]" : "");
        }
    }
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL shim_CreateFramebuffer(VkDevice device,
                                                             const VkFramebufferCreateInfo *pCreateInfo,
                                                             const VkAllocationCallbacks *pAllocator,
                                                             VkFramebuffer *pFramebuffer)
{
    PFN_vkCreateFramebuffer fp = NULL;
    VkResult r;
    RpRec   *rec = NULL;
    int      has_depth = 0;

    shim_init();
    fp = (PFN_vkCreateFramebuffer)resolve_next_dev(device, "vkCreateFramebuffer");
    if (!fp) return VK_ERROR_INITIALIZATION_FAILED;

    EnterCriticalSection(&g_lock_maps);
    rec = rp_find(pCreateInfo->renderPass);
    has_depth = rec ? (rec->depth_att >= 0) : 0;
    g_framebuffer_total++;
    LeaveCriticalSection(&g_lock_maps);

    r = fp(device, pCreateInfo, pAllocator, pFramebuffer);
    if (r == VK_SUCCESS && pFramebuffer && *pFramebuffer) {
        /* M1：把“这个 framebuffer 的深度附件是哪张 image”缓存下来（深度图靠 view 反查） */
        VkImage depth_img = VK_NULL_HANDLE;
        if (rec && rec->depth_att >= 0 &&
            (uint32_t)rec->depth_att < pCreateInfo->attachmentCount) {
            VkImageView dv = pCreateInfo->pAttachments[rec->depth_att];
            EnterCriticalSection(&g_lock_maps);
            depth_img = view_find(dv);
            fb_record(*pFramebuffer, depth_img,
                      rec->depth_format, rec->depth_initial_layout, rec->depth_final_layout,
                      rec->depth_load_op, rec->depth_store_op,
                      pCreateInfo->width, pCreateInfo->height);
            LeaveCriticalSection(&g_lock_maps);
        }
        if (has_depth) {
            shim_log("vkCreateFramebuffer DEPTH: dev=%p fb=%p rp=%p depthAtt=%d fmt=%s depthImg=%p extent=%ux%u layers=%u atts=%u",
                     (void *)device, (void *)*pFramebuffer, (void *)pCreateInfo->renderPass,
                     rec ? (int)rec->depth_att : -1,
                     rec ? format_name(rec->depth_format) : "?",
                     (void *)depth_img,
                     pCreateInfo->width, pCreateInfo->height, pCreateInfo->layers,
                     (unsigned)pCreateInfo->attachmentCount);
        }
    } else if (has_depth) {
        shim_warn("vkCreateFramebuffer(DEPTH) failed r=%d", (int)r);
    }
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL shim_CreateSwapchainKHR(VkDevice device,
                                                              const VkSwapchainCreateInfoKHR *pCreateInfo,
                                                              const VkAllocationCallbacks *pAllocator,
                                                              VkSwapchainKHR *pSwapchain)
{
    PFN_vkCreateSwapchainKHR fp = NULL;
    VkResult r;

    shim_init();
    fp = (PFN_vkCreateSwapchainKHR)resolve_next_dev(device, "vkCreateSwapchainKHR");
    if (!fp) {
        shim_warn("vkCreateSwapchainKHR: next has no vkCreateSwapchainKHR");
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    r = fp(device, pCreateInfo, pAllocator, pSwapchain);
    g_swapchain_total++;
    shim_log("vkCreateSwapchainKHR: device=%p %ux%u fmt=%d presentMode=%d images=%u usage=0x%X compositeAlpha=0x%X clipped=%d old=%p -> r=%d",
             (void *)device, pCreateInfo->imageExtent.width, pCreateInfo->imageExtent.height,
             (int)pCreateInfo->imageFormat, (int)pCreateInfo->presentMode,
             (unsigned)pCreateInfo->minImageCount, (unsigned)pCreateInfo->imageUsage,
             (unsigned)pCreateInfo->compositeAlpha, (int)pCreateInfo->clipped,
             (void *)pCreateInfo->oldSwapchain, (int)r);
    return r;
}

static VKAPI_ATTR void VKAPI_CALL shim_GetDeviceQueue(VkDevice device, uint32_t queueFamilyIndex,
                                                      uint32_t queueIndex, VkQueue *pQueue)
{
    PFN_vkGetDeviceQueue fp = NULL;
    shim_init();
    fp = (PFN_vkGetDeviceQueue)resolve_next_dev(device, "vkGetDeviceQueue");
    if (!fp) return;
    fp(device, queueFamilyIndex, queueIndex, pQueue);
    if (pQueue && *pQueue) {
        EnterCriticalSection(&g_lock_maps);
        queue_add(*pQueue, device);
        LeaveCriticalSection(&g_lock_maps);
    }
}

static VKAPI_ATTR void VKAPI_CALL shim_GetDeviceQueue2(VkDevice device,
                                                       const VkDeviceQueueInfo2 *pQueueInfo,
                                                       VkQueue *pQueue)
{
    PFN_vkGetDeviceQueue2 fp = NULL;
    shim_init();
    fp = (PFN_vkGetDeviceQueue2)resolve_next_dev(device, "vkGetDeviceQueue2");
    if (!fp) return;
    fp(device, pQueueInfo, pQueue);
    if (pQueue && *pQueue) {
        EnterCriticalSection(&g_lock_maps);
        queue_add(*pQueue, device);
        LeaveCriticalSection(&g_lock_maps);
    }
}

static VKAPI_ATTR VkResult VKAPI_CALL shim_QueueSubmit(VkQueue queue, uint32_t submitCount,
                                                       const VkSubmitInfo *pSubmits, VkFence fence)
{
    PFN_vkQueueSubmit fp = NULL;
    VkDevice  dev = VK_NULL_HANDLE;
    LONG      n = 0;

    shim_init();
    EnterCriticalSection(&g_lock_maps);
    dev = queue_device(queue);
    if (dev == VK_NULL_HANDLE) {
        DevRec *d = dev_any();
        dev = d ? d->dev : VK_NULL_HANDLE;
    }
    if (dev != VK_NULL_HANDLE) {
        DevRec *d = dev_find(dev);
        if (d) n = InterlockedIncrement(&d->submit_calls);
    }
    LeaveCriticalSection(&g_lock_maps);

    if (dev == VK_NULL_HANDLE) {
        shim_warn("vkQueueSubmit: queue %p has no known device", (void *)queue);
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    fp = (PFN_vkQueueSubmit)resolve_next_dev(dev, "vkQueueSubmit");
    if (!fp) return VK_ERROR_INITIALIZATION_FAILED;

    if (n <= 3 || (n % 2000) == 0)
        shim_log("vkQueueSubmit: dev=%p submitCount=%u fence=%p (submit#%ld)",
                 (void *)dev, (unsigned)submitCount, (void *)fence, (long)n);
    {
        VkResult rr;
        InterlockedIncrement(&g_frame_seq);       /* M2：一帧一次 capture 的节奏 */
        rr = fp(queue, submitCount, pSubmits, fence);
        pump_pending(dev, fence);                 /* M2：fence 完成 -> 读回上一帧 staging -> 写共享内存 */
        return rr;
    }
}

static VKAPI_ATTR VkResult VKAPI_CALL shim_QueuePresentKHR(VkQueue queue, const VkPresentInfoKHR *pPresentInfo)
{
    PFN_vkQueuePresentKHR fp = NULL;
    VkDevice dev = VK_NULL_HANDLE;
    LONG     n = 0;

    shim_init();
    EnterCriticalSection(&g_lock_maps);
    dev = queue_device(queue);
    if (dev == VK_NULL_HANDLE) {
        DevRec *d = dev_any();
        dev = d ? d->dev : VK_NULL_HANDLE;
    }
    if (dev != VK_NULL_HANDLE) {
        DevRec *d = dev_find(dev);
        if (d) n = InterlockedIncrement(&d->present_calls);
    }
    LeaveCriticalSection(&g_lock_maps);

    if (dev == VK_NULL_HANDLE) {
        shim_warn("vkQueuePresentKHR: queue %p has no known device", (void *)queue);
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    fp = (PFN_vkQueuePresentKHR)resolve_next_dev(dev, "vkQueuePresentKHR");
    if (!fp) return VK_ERROR_INITIALIZATION_FAILED;

    if (n <= 3 || (n % 600) == 0)
        shim_log("vkQueuePresentKHR: dev=%p swapchains=%u (present#%ld)", (void *)dev,
                 (unsigned)(pPresentInfo ? pPresentInfo->swapchainCount : 0), (long)n);
    return fp(queue, pPresentInfo);
}

/* ================================================================== */
/* M1：深度观察器 + 一次性 dump                                        */
/*                                                                     */
/* 思路：在“带目标深度图的 render pass”结束时，向应用自己的 command   */
/* buffer 末尾追加：                                                   */
/*   barrier(旧 layout -> TRANSFER_SRC_OPTIMAL)                        */
/*   vkCmdCopyImageToBuffer(深度 -> 自己的 staging buffer)              */
/*   barrier(TRANSFER_SRC_OPTIMAL -> 渲染通道的 finalLayout)           */
/* 然后在 vkQueueSubmit 之后 queueWaitIdle 一次，map staging buffer，  */
/* 把 D24 归一化成 8-bit 灰度写 PNG。                                  */
/* ================================================================== */

static ViewRec *view_slot(VkImageView view, int add)
{
    unsigned i;
    for (i = 0; i < MAX_VIEWS; i++)
        if (g_views[i].used && g_views[i].view == view)
            return &g_views[i];
    if (!add)
        return NULL;
    for (i = 0; i < MAX_VIEWS; i++) {
        if (!g_views[i].used) {
            g_views[i].used = 1;
            g_views[i].view = view;
            g_views[i].image = VK_NULL_HANDLE;
            InterlockedIncrement(&g_view_count);
            return &g_views[i];
        }
    }
    return NULL;
}

static VkImage view_find(VkImageView view)
{
    ViewRec *r = view_slot(view, 0);
    return r ? r->image : VK_NULL_HANDLE;
}

static void view_record(VkImageView view, VkImage image)
{
    ViewRec *r = view_slot(view, 1);
    if (r) r->image = image;
}

static void view_remove(VkImageView view)
{
    ViewRec *r = view_slot(view, 0);
    if (r) r->used = 0;
}

static FbRec *fb_slot(VkFramebuffer fb, int add)
{
    unsigned i;
    for (i = 0; i < MAX_FBS; i++)
        if (g_fbs[i].used && g_fbs[i].fb == fb)
            return &g_fbs[i];
    if (!add)
        return NULL;
    for (i = 0; i < MAX_FBS; i++) {
        if (!g_fbs[i].used) {
            memset(&g_fbs[i], 0, sizeof(g_fbs[i]));
            g_fbs[i].used = 1;
            g_fbs[i].fb = fb;
            return &g_fbs[i];
        }
    }
    return NULL;
}

static void fb_record(VkFramebuffer fb, VkImage depth_image, VkFormat fmt,
                      VkImageLayout initial_layout, VkImageLayout final_layout,
                      VkAttachmentLoadOp load_op, VkAttachmentStoreOp store_op,
                      uint32_t width, uint32_t height)
{
    FbRec *r = fb_slot(fb, 1);
    if (!r) return;
    r->depth_image          = depth_image;
    r->depth_format         = fmt;
    r->depth_initial_layout = initial_layout;
    r->depth_final_layout   = final_layout;
    r->depth_load_op        = load_op;
    r->depth_store_op       = store_op;
    r->width                = width;
    r->height               = height;
}

static void fb_remove(VkFramebuffer fb)
{
    FbRec *r = fb_slot(fb, 0);
    if (r) r->used = 0;
}

static CmdRec *cmd_slot(VkCommandBuffer cmd, int add)
{
    unsigned i;
    for (i = 0; i < MAX_CMDS; i++)
        if (g_cmds[i].used && g_cmds[i].cmd == cmd)
            return &g_cmds[i];
    if (!add)
        return NULL;
    for (i = 0; i < MAX_CMDS; i++) {
        if (!g_cmds[i].used) {
            memset(&g_cmds[i], 0, sizeof(g_cmds[i]));
            g_cmds[i].used = 1;
            g_cmds[i].cmd = cmd;
            InterlockedIncrement(&g_cmd_count);
            return &g_cmds[i];
        }
    }
    return NULL;
}

static CmdRec *cmd_add(VkCommandBuffer cmd, VkDevice dev)
{
    CmdRec *r = cmd_slot(cmd, 1);
    if (r) { r->dev = dev; r->in_pass = 0; r->fb = VK_NULL_HANDLE; }
    return r;
}

static void cmd_remove(VkCommandBuffer cmd)
{
    CmdRec *r = cmd_slot(cmd, 0);
    if (r) r->used = 0;
}

static DepthImageRec *depth_image_find(VkImage image)
{
    unsigned i;
    for (i = 0; i < MAX_DEPTH_IMAGES; i++)
        if (g_depth_images[i].used && g_depth_images[i].image == image)
            return &g_depth_images[i];
    return NULL;
}

/* ---- m9：候选集 / 全平冷却（调用方必须持有 g_lock_maps） ---- */

static int depth_set_index(VkImage image)
{
    int i;
    for (i = 0; i < g_depth_set_count; i++)
        if (g_depth_set[i] == image) return i;
    return -1;
}

/* 从候选集移除一张图（vkDestroyImage 时调用，保证死图不占槽） */
static void depth_set_forget(VkImage image)
{
    int i = depth_set_index(image);
    if (i < 0) return;
    g_depth_set[i]                    = g_depth_set[g_depth_set_count - 1];
    g_depth_set_use[i]                = g_depth_set_use[g_depth_set_count - 1];
    g_depth_set_count--;
    g_depth_set[g_depth_set_count]    = VK_NULL_HANDLE;
    g_depth_set_use[g_depth_set_count] = 0;
}

static void depth_set_clear(void)
{
    g_depth_set_count = 0;
    memset(g_depth_set, 0, sizeof(g_depth_set));
    memset(g_depth_set_use, 0, sizeof(g_depth_set_use));
}

/* 发布内容全平的图冷却约 600 次发布（≈12 s @48fps）后才允许再次进集合。
   不冷却的话，loading/菜单场景会出现「抓 -> 全平 -> 剔除 -> 再抓」循环
   （实测 15:04–15:07 每分钟上千条日志、白耗 copy 带宽）。 */
static void flat_ban_add(VkImage image)
{
    int i, slot = -1;
    LONG until = InterlockedCompareExchange(&g_pub_count, 0, 0) + 600;
    for (i = 0; i < 8; i++)
        if (g_flat_ban_image[i] == image) { slot = i; break; }
    if (slot < 0)
        for (i = 0; i < 8; i++)
            if (g_flat_ban_image[i] == VK_NULL_HANDLE) { slot = i; break; }
    if (slot < 0) slot = (int)(InterlockedIncrement(&g_flat_ban_rr) & 7);
    g_flat_ban_image[slot] = image;
    g_flat_ban_until[slot] = until;
}

static int flat_ban_hit(VkImage image)
{
    int i;
    LONG now = InterlockedCompareExchange(&g_pub_count, 0, 0);
    for (i = 0; i < 8; i++) {
        if (g_flat_ban_image[i] != image) continue;
        if (now < g_flat_ban_until[i]) return 1;
        g_flat_ban_image[i] = VK_NULL_HANDLE;
        return 0;
    }
    return 0;
}

static void flat_ban_forget(VkImage image)
{
    int i;
    for (i = 0; i < 8; i++)
        if (g_flat_ban_image[i] == image) g_flat_ban_image[i] = VK_NULL_HANDLE;
}

static int shm_ensure(void)
{
    if (g_shm_base) return 1;
    if (g_shm_failed) return 0;
    g_shm_map = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0,
                                   (DWORD)DLSS5_SHM_SIZE, DLSS5_SHM_NAME);
    if (g_shm_map == NULL) {
        g_shm_failed = 1;
        shim_warn("shm: CreateFileMapping 失败 err=%lu", (unsigned long)GetLastError());
        return 0;
    }
    g_shm_base = (unsigned char *)MapViewOfFile(g_shm_map, FILE_MAP_ALL_ACCESS, 0, 0, DLSS5_SHM_SIZE);
    if (g_shm_base == NULL) {
        CloseHandle(g_shm_map);
        g_shm_map = NULL;
        g_shm_failed = 1;
        shim_warn("shm: MapViewOfFile 失败 err=%lu", (unsigned long)GetLastError());
        return 0;
    }
    memset(g_shm_base, 0, DLSS5_SHM_HEADER);
    g_shm_hdr = (ShmHeader *)g_shm_base;
    shim_log("shm 就绪: Local\\DLSS5DepthShim size=%u (header=%u, slot=%u x2)",
             (unsigned)DLSS5_SHM_SIZE, (unsigned)DLSS5_SHM_HEADER,
             (unsigned)DLSS5_SHM_SLOT_MAX);
    return 1;
}

/* words = staging 里的原始深度（D24: 32-bit 字低 24 位；D32: float 位模式） */
static void shm_publish(const void *words, uint32_t w, uint32_t h, int is_float_fmt)
{
    ShmHeader *hdr = g_shm_hdr;
    int slot;
    float *dst;
    uint32_t x, y;
    size_t slot_bytes;

    if (!hdr || !words) return;
    if (w == 0 || h == 0 || (size_t)w * h * 4 > DLSS5_SHM_SLOT_MAX) {
        shim_warn("shm_publish: 尺寸不合法 %ux%u", w, h);
        return;
    }
    slot = ((int)InterlockedCompareExchange(&hdr->slot, 0, 0) + 1) & 1;
    slot_bytes = (size_t)w * h * 4;
    dst = (float *)(g_shm_base + DLSS5_SHM_HEADER + (size_t)slot * DLSS5_SHM_SLOT_MAX);

    if (is_float_fmt) {
        const float *src = (const float *)words;
        for (y = 0; y < h; y++) {
            const float *src_row = src + (size_t)(h - 1 - y) * w;   /* 垂直翻转 */
            float *dst_row = dst + (size_t)y * w;
            for (x = 0; x < w; x++) dst_row[x] = src_row[x];
        }
    } else {
        const uint32_t *src = (const uint32_t *)words;
        for (y = 0; y < h; y++) {
            const uint32_t *src_row = src + (size_t)(h - 1 - y) * w;
            float *dst_row = dst + (size_t)y * w;
            for (x = 0; x < w; x++) {
                uint32_t v = src_row[x] & 0xFFFFFFu;
                dst_row[x] = (float)v / 16777215.0f;
            }
        }
    }

    hdr->width    = w;
    hdr->height   = h;
    hdr->format   = 1;             /* R32F */
    hdr->reversed = 1;             /* 原始硬件深度：reversed-Z，近=大 */
    hdr->flip_y   = 0;             /* 层已翻转 */
    hdr->bytes    = (uint32_t)slot_bytes;
    InterlockedExchange(&hdr->slot, slot);
    InterlockedExchange(&hdr->ready, 1);
    InterlockedExchange(&hdr->frame, (LONG)InterlockedIncrement(&g_shm_publish_count));
    g_shm_frame = (uint32_t)hdr->frame;
}

/* ------------------------------------------------------------------ */
/* staging buffer（每设备一块 8 MB 左右，HOST_VISIBLE|HOST_COHERENT）    */
/* ------------------------------------------------------------------ */

static void staging_release(DevRec *d)
{
    PFN_vkDestroyBuffer  db = NULL;
    PFN_vkFreeMemory     fm = NULL;
    PFN_vkUnmapMemory    um = NULL;
    if (!d) return;
    if (d->staging || d->staging_mem) {
        db = (PFN_vkDestroyBuffer)resolve_next_dev(d->dev, "vkDestroyBuffer");
        fm = (PFN_vkFreeMemory)resolve_next_dev(d->dev, "vkFreeMemory");
        um = (PFN_vkUnmapMemory)resolve_next_dev(d->dev, "vkUnmapMemory");
    }
    if (d->staging_map && um && d->staging_mem) um(d->dev, d->staging_mem);
    if (d->staging && db) db(d->dev, d->staging, NULL);
    if (d->staging_mem && fm) fm(d->dev, d->staging_mem, NULL);
    d->staging = VK_NULL_HANDLE;
    d->staging_mem = VK_NULL_HANDLE;
    d->staging_map = NULL;
    d->staging_size = 0;
}

static int staging_ensure(DevRec *d, VkDeviceSize size)
{
    PFN_vkCreateBuffer cb;
    PFN_vkGetBufferMemoryRequirements greq;
    PFN_vkGetPhysicalDeviceMemoryProperties gm;
    PFN_vkAllocateMemory am;
    PFN_vkBindBufferMemory bm;
    PFN_vkMapMemory mm;
    VkBufferCreateInfo bi;
    VkMemoryRequirements req;
    VkPhysicalDeviceMemoryProperties mp;
    VkMemoryAllocateInfo ai;
    uint32_t i;
    int type = -1;

    if (!d) return 0;
    if (d->staging != VK_NULL_HANDLE && d->staging_map && d->staging_size >= size) return 1;
    if (d->staging != VK_NULL_HANDLE || d->staging_mem != VK_NULL_HANDLE)
        staging_release(d);   /* 尺寸不够就重建（否则 vkCmdCopyImageToBuffer 会越界） */

    cb   = (PFN_vkCreateBuffer)resolve_next_dev(d->dev, "vkCreateBuffer");
    greq = (PFN_vkGetBufferMemoryRequirements)resolve_next_dev(d->dev, "vkGetBufferMemoryRequirements");
    am   = (PFN_vkAllocateMemory)resolve_next_dev(d->dev, "vkAllocateMemory");
    bm   = (PFN_vkBindBufferMemory)resolve_next_dev(d->dev, "vkBindBufferMemory");
    mm   = (PFN_vkMapMemory)resolve_next_dev(d->dev, "vkMapMemory");
    gm   = (PFN_vkGetPhysicalDeviceMemoryProperties)resolve_next_inst(d->instance,
                                                                     "vkGetPhysicalDeviceMemoryProperties");
    if (!cb || !greq || !am || !bm || !mm || !gm || !d->phys) {
        shim_warn("staging: 缺函数指针 (cb=%p greq=%p am=%p bm=%p mm=%p gm=%p phys=%p)",
                  (void *)cb, (void *)greq, (void *)am, (void *)bm, (void *)mm,
                  (void *)gm, (void *)d->phys);
        return 0;
    }

    memset(&bi, 0, sizeof(bi));
    bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bi.size = size;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (cb(d->dev, &bi, NULL, &d->staging) != VK_SUCCESS) {
        shim_warn("staging: vkCreateBuffer 失败 size=%llu", (unsigned long long)size);
        d->staging = VK_NULL_HANDLE;
        return 0;
    }
    greq(d->dev, d->staging, &req);
    gm(d->phys, &mp);
    /* 关键：优先挑 HOST_CACHED 的类型。非缓存（WC）的 host-visible 内存
       CPU 读 6 MB 要 ~25 ms/帧（M3 实测），cached 类型只要 ~2 ms。 */
    {
        int cached_coherent = -1, cached_any = -1, coherent_any = -1;
        for (i = 0; i < mp.memoryTypeCount; i++) {
            VkMemoryPropertyFlags fl = mp.memoryTypes[i].propertyFlags;
            if (!(req.memoryTypeBits & (1u << i))) continue;
            if (!(fl & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) continue;
            if (fl & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) {
                if (fl & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) {
                    if (cached_coherent < 0) cached_coherent = (int)i;
                } else if (cached_any < 0) {
                    cached_any = (int)i;
                }
            } else if ((fl & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) && coherent_any < 0) {
                coherent_any = (int)i;
            }
        }
        type = (cached_coherent >= 0) ? cached_coherent
             : (cached_any >= 0)      ? cached_any
             :                          coherent_any;
        if (type >= 0) {
            VkMemoryPropertyFlags fl = mp.memoryTypes[type].propertyFlags;
            int coherent = (fl & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) ? 1 : 0;
            shim_log("staging 内存类型: index=%d flags=0x%x (cached=%d coherent=%d) 候选: cc=%d ca=%d co=%d",
                     type, (unsigned)fl,
                     (fl & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) ? 1 : 0, coherent,
                     cached_coherent, cached_any, coherent_any);
            d->staging_coherent = coherent;
        }
    }
    if (type < 0) {
        shim_warn("staging: 没有 HOST_VISIBLE 内存类型");
        return 0;
    }
    memset(&ai, 0, sizeof(ai));
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = (uint32_t)type;
    if (am(d->dev, &ai, NULL, &d->staging_mem) != VK_SUCCESS) {
        shim_warn("staging: vkAllocateMemory 失败");
        return 0;
    }
    if (bm(d->dev, d->staging, d->staging_mem, 0) != VK_SUCCESS) {
        shim_warn("staging: vkBindBufferMemory 失败");
        return 0;
    }
    if (mm(d->dev, d->staging_mem, 0, VK_WHOLE_SIZE, 0, &d->staging_map) != VK_SUCCESS) {
        shim_warn("staging: vkMapMemory 失败");
        return 0;
    }
    d->staging_size = size;
    shim_log("staging 就绪: dev=%p size=%llu bytes map=%p coherent=%d",
             (void *)d->dev, (unsigned long long)size, d->staging_map, d->staging_coherent);
    return 1;
}

/* 非 coherent 的 cached 内存：GPU 写完要 invalidate 才能读到新数据 */
static void staging_invalidate(DevRec *d)
{
    PFN_vkInvalidateMappedMemoryRanges inv;
    VkMappedMemoryRange r;
    if (!d || !d->staging_mem || d->staging_coherent) return;
    inv = (PFN_vkInvalidateMappedMemoryRanges)resolve_next_dev(d->dev,
                                                              "vkInvalidateMappedMemoryRanges");
    if (!inv) return;
    memset(&r, 0, sizeof(r));
    r.sType  = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
    r.memory = d->staging_mem;
    r.offset = 0;
    r.size   = VK_WHOLE_SIZE;
    inv(d->dev, 1, &r);
}

/* ------------------------------------------------------------------ */
/* COPY_VIA_DEVICE：显存线性中转缓冲（image -> devbuf -> staging）      */
/*   gfxstream 的 image->host 路径是逐像素慢回读（6 MB ≈ 19 ms），      */
/*   先让 GPU 拷到线性显存，再用 buffer->buffer 拷到主机可能快得多。      */
/* ------------------------------------------------------------------ */

static void devbuf_release(DevRec *d)
{
    PFN_vkDestroyBuffer db;
    PFN_vkFreeMemory    fm;
    if (!d) return;
    db = (PFN_vkDestroyBuffer)resolve_next_dev(d->dev, "vkDestroyBuffer");
    fm = (PFN_vkFreeMemory)resolve_next_dev(d->dev, "vkFreeMemory");
    if (d->devbuf && db) db(d->dev, d->devbuf, NULL);
    if (d->devbuf_mem && fm) fm(d->dev, d->devbuf_mem, NULL);
    d->devbuf     = VK_NULL_HANDLE;
    d->devbuf_mem = VK_NULL_HANDLE;
    d->devbuf_size = 0;
}

static int devbuf_ensure(DevRec *d, VkDeviceSize size)
{
    PFN_vkCreateBuffer  cb;
    PFN_vkGetBufferMemoryRequirements greq;
    PFN_vkGetPhysicalDeviceMemoryProperties gm;
    PFN_vkAllocateMemory am;
    PFN_vkBindBufferMemory bm;
    VkBufferCreateInfo bi;
    VkMemoryRequirements req;
    VkPhysicalDeviceMemoryProperties mp;
    VkMemoryAllocateInfo ai;
    uint32_t i;
    int type = -1;

    if (!d) return 0;
    if (d->devbuf != VK_NULL_HANDLE && d->devbuf_size >= size) return 1;
    if (d->devbuf != VK_NULL_HANDLE || d->devbuf_mem != VK_NULL_HANDLE)
        devbuf_release(d);

    cb   = (PFN_vkCreateBuffer)resolve_next_dev(d->dev, "vkCreateBuffer");
    greq = (PFN_vkGetBufferMemoryRequirements)resolve_next_dev(d->dev, "vkGetBufferMemoryRequirements");
    am   = (PFN_vkAllocateMemory)resolve_next_dev(d->dev, "vkAllocateMemory");
    bm   = (PFN_vkBindBufferMemory)resolve_next_dev(d->dev, "vkBindBufferMemory");
    gm   = (PFN_vkGetPhysicalDeviceMemoryProperties)resolve_next_inst(d->instance,
                                                                     "vkGetPhysicalDeviceMemoryProperties");
    if (!cb || !greq || !am || !bm || !gm || !d->phys) return 0;

    memset(&bi, 0, sizeof(bi));
    bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bi.size  = size;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (cb(d->dev, &bi, NULL, &d->devbuf) != VK_SUCCESS) {
        d->devbuf = VK_NULL_HANDLE;
        return 0;
    }
    greq(d->dev, d->devbuf, &req);
    gm(d->phys, &mp);
    for (i = 0; i < mp.memoryTypeCount; i++) {
        if ((req.memoryTypeBits & (1u << i)) &&
            (mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
            type = (int)i;
            break;
        }
    }
    if (type < 0) {
        shim_warn("devbuf: 没有 DEVICE_LOCAL 内存类型");
        return 0;
    }
    memset(&ai, 0, sizeof(ai));
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = (uint32_t)type;
    if (am(d->dev, &ai, NULL, &d->devbuf_mem) != VK_SUCCESS) {
        shim_warn("devbuf: vkAllocateMemory 失败");
        return 0;
    }
    if (bm(d->dev, d->devbuf, d->devbuf_mem, 0) != VK_SUCCESS) {
        shim_warn("devbuf: vkBindBufferMemory 失败");
        return 0;
    }
    d->devbuf_size = size;
    shim_log("devbuf 就绪: dev=%p size=%llu type=%d", (void *)d->dev,
             (unsigned long long)size, type);
    return 1;
}

/* ------------------------------------------------------------------ */
/* 极简 PNG（灰度 8-bit，stored deflate，无外部依赖）                   */
/* ------------------------------------------------------------------ */

static unsigned long g_crc_table[256];
static int g_crc_ready = 0;

static void crc32_init(void)
{
    unsigned long c;
    int n, k;
    for (n = 0; n < 256; n++) {
        c = (unsigned long)n;
        for (k = 0; k < 8; k++)
            c = (c & 1) ? (0xEDB88320UL ^ (c >> 1)) : (c >> 1);
        g_crc_table[n] = c;
    }
    g_crc_ready = 1;
}

static unsigned long crc32_update(unsigned long crc, const unsigned char *buf, size_t len)
{
    size_t i;
    for (i = 0; i < len; i++)
        crc = g_crc_table[(crc ^ buf[i]) & 0xFF] ^ (crc >> 8);
    return crc;
}

static unsigned long adler32_buf(const unsigned char *data, size_t len)
{
    unsigned long a = 1, b = 0;
    size_t i;
    for (i = 0; i < len; i++) {
        a = (a + data[i]) % 65521;
        b = (b + a) % 65521;
    }
    return (b << 16) | a;
}

static void put_be32(unsigned char *p, unsigned v)
{
    p[0] = (unsigned char)((v >> 24) & 0xFF);
    p[1] = (unsigned char)((v >> 16) & 0xFF);
    p[2] = (unsigned char)((v >> 8) & 0xFF);
    p[3] = (unsigned char)(v & 0xFF);
}

static int write_all(HANDLE h, const void *buf, unsigned n)
{
    const unsigned char *p = (const unsigned char *)buf;
    while (n) {
        DWORD w = 0;
        if (!WriteFile(h, p, n, &w, NULL) || w == 0) return 0;
        p += w;
        n -= w;
    }
    return 1;
}

static int write_png_chunk(HANDLE h, const char *type, const unsigned char *data, unsigned len)
{
    unsigned char hdr[8];
    unsigned char crcbuf[4];
    unsigned long crc;
    if (!g_crc_ready) crc32_init();
    put_be32(hdr, len);
    memcpy(hdr + 4, type, 4);
    if (!write_all(h, hdr, 8)) return 0;
    if (len && !write_all(h, data, len)) return 0;
    crc = crc32_update(0xFFFFFFFFUL, hdr + 4, 4);
    if (len) crc = crc32_update(crc, data, len);
    crc ^= 0xFFFFFFFFUL;
    put_be32(crcbuf, (unsigned)crc);
    return write_all(h, crcbuf, 4);
}

static int write_png_gray8(const char *path, const unsigned char *pixels, unsigned w, unsigned h)
{
    static const unsigned char sig[8] = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };
    HANDLE fh;
    unsigned char ihdr[13];
    unsigned char *raw;
    unsigned char *z;
    size_t raw_size = (size_t)h * (size_t)(w + 1);
    size_t off = 0, zoff = 0, zcap, pos = 0;
    unsigned y;
    int ok = 0;

    raw = (unsigned char *)HeapAlloc(GetProcessHeap(), 0, raw_size);
    if (!raw) return 0;
    for (y = 0; y < h; y++) {
        raw[off++] = 0;   /* filter = none */
        memcpy(raw + off, pixels + (size_t)y * w, w);
        off += w;
    }
    zcap = 2 + ((raw_size / 65535) + 1) * 5 + raw_size + 4;
    z = (unsigned char *)HeapAlloc(GetProcessHeap(), 0, zcap);
    if (!z) { HeapFree(GetProcessHeap(), 0, raw); return 0; }
    z[zoff++] = 0x78;
    z[zoff++] = 0x01;
    while (pos < raw_size) {
        size_t chunk = raw_size - pos;
        int final;
        if (chunk > 65535) chunk = 65535;
        final = (pos + chunk >= raw_size) ? 1 : 0;
        z[zoff++] = (unsigned char)final;
        z[zoff++] = (unsigned char)(chunk & 0xFF);
        z[zoff++] = (unsigned char)((chunk >> 8) & 0xFF);
        z[zoff++] = (unsigned char)(~chunk & 0xFF);
        z[zoff++] = (unsigned char)((~chunk >> 8) & 0xFF);
        memcpy(z + zoff, raw + pos, chunk);
        zoff += chunk;
        pos += chunk;
    }
    put_be32(z + zoff, (unsigned)adler32_buf(raw, raw_size));
    zoff += 4;

    put_be32(ihdr, w);
    put_be32(ihdr + 4, h);
    ihdr[8] = 8;   /* bit depth */
    ihdr[9] = 0;   /* gray */
    ihdr[10] = 0;  /* deflate */
    ihdr[11] = 0;  /* filter */
    ihdr[12] = 0;  /* no interlace */

    fh = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (fh != INVALID_HANDLE_VALUE) {
        ok = write_all(fh, sig, 8)
          && write_png_chunk(fh, "IHDR", ihdr, 13)
          && write_png_chunk(fh, "IDAT", z, (unsigned)zoff)
          && write_png_chunk(fh, "IEND", NULL, 0);
        CloseHandle(fh);
    }
    HeapFree(GetProcessHeap(), 0, z);
    HeapFree(GetProcessHeap(), 0, raw);
    return ok;
}

/* ------------------------------------------------------------------ */
/* 候选清单（人工确认用）                                              */
/* ------------------------------------------------------------------ */

static void candidates_dump(VkImage chosen)
{
    char path[260];
    HANDLE h;
    char   line[512];
    int    n;
    unsigned i;

    snprintf(path, sizeof(path), "%scandidates.txt", SHIM_DIR);
    h = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return;

    n = snprintf(line, sizeof(line),
                 "# vk_depth_shim M1 candidates (%lu)\n"
                 "# device / format / extent / samples / usage / renderpass(load,store) / framebuffer / chosen\n",
                 (unsigned long)GetTickCount64());
    write_all(h, line, (unsigned)n);

    for (i = 0; i < MAX_DEPTH_IMAGES && i < MAX_DEPTH_IMAGES; i++) {
        DepthImageRec *d = &g_depth_images[i];
        char usage[256];
        unsigned k;
        if (!d->used) continue;
        usage_str(d->usage, usage, sizeof(usage));
        n = snprintf(line, sizeof(line), "image id=%u handle=%p fmt=%s(%d) %ux%u samples=%s usage=%s%s\n",
                     d->id, (void *)d->image, format_name(d->format), (int)d->format,
                     d->width, d->height, samples_name(d->samples), usage,
                     (d->image == chosen) ? "   <== CHOSEN" : "");
        write_all(h, line, (unsigned)n);
        for (k = 0; k < MAX_FBS; k++) {
            if (!g_fbs[k].used || g_fbs[k].depth_image != d->image) continue;
            n = snprintf(line, sizeof(line),
                         "    fb=%p %ux%u rpLayout=%s final=%s load=%s store=%s\n",
                         (void *)g_fbs[k].fb, g_fbs[k].width, g_fbs[k].height,
                         layout_name(g_fbs[k].depth_initial_layout),
                         layout_name(g_fbs[k].depth_final_layout),
                         loadop_name(g_fbs[k].depth_load_op),
                         storeop_name(g_fbs[k].depth_store_op));
            write_all(h, line, (unsigned)n);
        }
    }
    for (i = 0; i < MAX_RENDERPASSES; i++) {
        RpRec *r = &g_rps[i];
        if (!r->used || r->depth_att < 0) continue;
        n = snprintf(line, sizeof(line),
                     "renderpass id=%u rp=%p depthAtt=%d fmt=%s load=%s store=%s st=%s fin=%s samples=%s\n",
                     r->id, (void *)r->rp, (int)r->depth_att, format_name(r->depth_format),
                     loadop_name(r->depth_load_op), storeop_name(r->depth_store_op),
                     layout_name(r->depth_initial_layout), layout_name(r->depth_final_layout),
                     samples_name(r->depth_samples));
        write_all(h, line, (unsigned)n);
    }
    CloseHandle(h);
    shim_log("candidates 写入 %s", path);
}

/* ------------------------------------------------------------------ */
/* 录制 copy 序列                                                     */
/* ------------------------------------------------------------------ */

static int record_depth_copy(VkCommandBuffer cmd, DevRec *d,
                             const DepthImageRec *dir, const FbRec *fb)
{
    PFN_vkCmdPipelineBarrier    bar;
    PFN_vkCmdCopyImageToBuffer  cpy;
    VkImageMemoryBarrier        b1, b2;
    VkBufferImageCopy           region;

    bar = (PFN_vkCmdPipelineBarrier)resolve_next_dev(d->dev, "vkCmdPipelineBarrier");
    cpy = (PFN_vkCmdCopyImageToBuffer)resolve_next_dev(d->dev, "vkCmdCopyImageToBuffer");
    if (!bar || !cpy || !d->staging) {
        shim_warn("record_depth_copy: 缺函数指针 bar=%p cpy=%p staging=%p",
                  (void *)bar, (void *)cpy, (void *)d->staging);
        return 0;
    }

    memset(&b1, 0, sizeof(b1));
    b1.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b1.oldLayout = fb->depth_final_layout;
    b1.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    b1.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b1.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b1.image = dir->image;
    b1.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
    b1.subresourceRange.levelCount = 1;
    b1.subresourceRange.layerCount = 1;
    b1.srcAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                       VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT;
    b1.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    bar(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
        0, 0, NULL, 0, NULL, 1, &b1);

    memset(&region, 0, sizeof(region));
    region.bufferOffset = 0;
    region.bufferRowLength = 0;
    region.bufferImageHeight = 0;
    region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
    region.imageSubresource.mipLevel = 0;
    region.imageSubresource.baseArrayLayer = 0;
    region.imageSubresource.layerCount = 1;
    region.imageOffset.x = 0;
    region.imageOffset.y = 0;
    region.imageOffset.z = 0;
    region.imageExtent.width = dir->width;
    if (g_copy_rows > 0 && (uint32_t)g_copy_rows < dir->height)
        region.imageExtent.height = (uint32_t)g_copy_rows;
    else
        region.imageExtent.height = dir->height;
    region.imageExtent.depth = 1;
    if (InterlockedCompareExchange(&g_copy_via_device, 0, 0) != 0) {
        PFN_vkCmdCopyBuffer bcp =
            (PFN_vkCmdCopyBuffer)resolve_next_dev(d->dev, "vkCmdCopyBuffer");
        VkBufferMemoryBarrier bb;
        VkBufferCopy          bc;
        VkDeviceSize          bytes = (VkDeviceSize)dir->width *
                                      (VkDeviceSize)region.imageExtent.height * 4u;
        if (!bcp || !devbuf_ensure(d, bytes) || !d->staging) {
            shim_warn("record_depth_copy: devbuf 路径不可用 bcp=%p", (void *)bcp);
            return 0;
        }
        cpy(cmd, dir->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, d->devbuf, 1, &region);

        memset(&bb, 0, sizeof(bb));
        bb.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
        bb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        bb.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        bb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        bb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        bb.buffer = d->devbuf;
        bb.offset = 0;
        bb.size   = bytes;
        bar(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
            0, 0, NULL, 1, &bb, 0, NULL);

        bc.srcOffset = 0;
        bc.dstOffset = 0;
        bc.size      = bytes;
        bcp(cmd, d->devbuf, d->staging, 1, &bc);
    } else {
        cpy(cmd, dir->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, d->staging, 1, &region);
    }

    b2 = b1;
    b2.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    b2.newLayout = fb->depth_final_layout;
    b2.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    b2.dstAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                       VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                       VK_ACCESS_SHADER_READ_BIT;
    bar(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
        0, 0, NULL, 0, NULL, 1, &b2);
    return 1;
}

/* ------------------------------------------------------------------ */
/* render pass 结束时决定抓不抓                                        */
/* ------------------------------------------------------------------ */

static void capture_maybe(VkCommandBuffer cmd)
{
    VkDevice      dev = VK_NULL_HANDLE;
    VkFramebuffer fb  = VK_NULL_HANDLE;
    FbRec         fbc;
    DepthImageRec *dir;
    DevRec        *d;
    LONG           draws;
    int            force;
    int            have_fb = 0;
    int            in_set = 0;

    force = (InterlockedCompareExchange(&g_force_capture, 1, 1) != 0);

    if (!force && InterlockedCompareExchange(&g_paused, 0, 0) != 0)
        return;   /* PAUSE：A/B 测性能时完全停掉抓取 */

    if (!force) {
        if (g_shm_enabled) {
            if (InterlockedCompareExchange(&g_captured_seq, 0, 0) == (LONG)g_frame_seq)
                return;
            if (g_capture_every > 1 && ((LONG)g_frame_seq % g_capture_every) != 0)
                return;
        } else {
            if (InterlockedCompareExchange(&g_capture_wanted, 1, 1) == 0)
                return;
        }
    }
    if (InterlockedCompareExchange(&g_capture_pending, 1, 1) != 0)
        return;

    memset(&fbc, 0, sizeof(fbc));
    EnterCriticalSection(&g_lock_maps);
    {
        CmdRec *c = cmd_slot(cmd, 0);
        if (c) { dev = c->dev; fb = c->fb; c->in_pass = 0; }
    }
    if (fb != VK_NULL_HANDLE) {
        FbRec *f = fb_slot(fb, 0);
        if (f && f->depth_image != VK_NULL_HANDLE) { fbc = *f; have_fb = 1; }
    }
    dir = have_fb ? depth_image_find(fbc.depth_image) : NULL;
    d   = dev_find(dev);
    LeaveCriticalSection(&g_lock_maps);

    if (!d || !dir || !have_fb)
        return;
    if (dir->samples != VK_SAMPLE_COUNT_1_BIT)
        return;
    if (!(dir->usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT))
        return;
    if (dir->width < CAPTURE_MIN_WIDTH || dir->height < CAPTURE_MIN_HEIGHT)
        return;
    if (dir->width > 2048 || dir->height > 2048)
        return;
    if (g_depth_size_w && (dir->width != g_depth_size_w || dir->height != g_depth_size_h))
        return;
    if (!force && fbc.depth_store_op != VK_ATTACHMENT_STORE_OP_STORE)
        return;

    draws = InterlockedCompareExchange(&g_draws_in_pass, 0, 0);
    if (!force) {
        int min_draws;
        /* 阴影图是 D16（4096x2048），场景深度是 D24；只认画得多的 pass */
        if (dir->format == VK_FORMAT_D16_UNORM || dir->format == VK_FORMAT_D16_UNORM_S8_UINT)
            return;
        min_draws = (g_draws_min_override >= 0) ? (int)g_draws_min_override
                                               : (g_depth_size_w ? 16 : 200);
        if (draws < min_draws)
            return;
    }

    /* 目标集合：LRU 淘汰；死图由 vkDestroyImage 清理；全平图冷却期内不再进 */
    {
        int added = 0, evicted = 0;
        unsigned evicted_id = 0;
        EnterCriticalSection(&g_lock_maps);
        in_set = (depth_set_index(dir->image) >= 0);
        if (in_set) {
            g_depth_set_use[depth_set_index(dir->image)] = ++g_depth_use_seq;
        } else if (!force) {
            if (flat_ban_hit(dir->image)) {
                LeaveCriticalSection(&g_lock_maps);
                return;
            }
            if (g_depth_set_count >= 4) {
                int best = 0, j;
                for (j = 1; j < g_depth_set_count; j++)
                    if (g_depth_set_use[j] < g_depth_set_use[best]) best = j;
                {
                    DepthImageRec *old = depth_image_find(g_depth_set[best]);
                    evicted_id = old ? old->id : 0;
                }
                g_depth_set[best]     = dir->image;
                g_depth_set_use[best] = ++g_depth_use_seq;
                evicted = 1;
            } else {
                g_depth_set[g_depth_set_count]     = dir->image;
                g_depth_set_use[g_depth_set_count] = ++g_depth_use_seq;
                g_depth_set_count++;
                added = 1;
            }
        }
        LeaveCriticalSection(&g_lock_maps);
        if (added) {
            candidates_dump(dir->image);
            shim_log("M2 depth-set += image=%p(imgId=%u) %ux%u fmt=%s draws=%ld (set=%d)",
                     (void *)dir->image, dir->id, dir->width, dir->height,
                     format_name(dir->format), (long)draws, g_depth_set_count);
        } else if (evicted) {
            shim_log("M2 depth-set replace imgId=%u %ux%u draws=%ld (evicted imgId=%u, set=%d)",
                     dir->id, dir->width, dir->height, (long)draws, evicted_id, g_depth_set_count);
        }
    }

    if (!staging_ensure(d, (VkDeviceSize)dir->width * (VkDeviceSize)dir->height * 4))
        return;

    {
        double t0 = qpc_ms();
        if (!record_depth_copy(cmd, d, dir, &fbc))
            return;
        g_rec_ms_total += qpc_ms() - t0;
    }

    g_capture_dev            = dev;
    g_capture_image          = dir->image;
    g_capture_img_id         = dir->id;
    g_capture_format         = dir->format;
    g_capture_w              = dir->width;
    g_capture_h              = dir->height;
    g_capture_restore_layout = fbc.depth_final_layout;
    g_capture_fb             = fb;
    g_pending_is_float       = (dir->format == VK_FORMAT_D32_SFLOAT ||
                                dir->format == VK_FORMAT_D32_SFLOAT_S8_UINT);
    g_pending_fence          = VK_NULL_HANDLE;
    g_pending_dev            = dev;
    g_pending_waits          = 0;

    if (!force && !g_shm_enabled)
        InterlockedExchange(&g_capture_wanted, 0);
    if (force)
        InterlockedExchange(&g_force_capture, 0);   /* 强制只抓一次 */
    InterlockedExchange(&g_captured_seq, (LONG)g_frame_seq);
    InterlockedExchange(&g_capture_pending, 1);
    InterlockedExchange(&g_stall_submits, 0);

    /* 日志节流：每 120 帧一行，避免每帧写盘影响性能测量 */
    {
        LONG k = InterlockedIncrement(&g_cap_log_count);
        if (k <= 3 || (k % 120) == 0)
            shim_log("capture: 录制 depth copy dev=%p image=%p(imgId=%u) %ux%u fmt=%s (frame=%ld, draws=%ld, store=%s, final=%s)",
                     (void *)dev, (void *)dir->image, dir->id, dir->width, dir->height,
                     format_name(dir->format), (long)g_frame_seq, (long)draws,
                     storeop_name(fbc.depth_store_op), layout_name(fbc.depth_final_layout));
    }
}

/* ------------------------------------------------------------------ */
/* 读回 staging -> 写共享内存（可选 PNG dump）                          */
/* ------------------------------------------------------------------ */

static void capture_finish(DevRec *d)
{
    uint32_t w = g_capture_w, h = g_capture_h;
    LONG     n;

    InterlockedExchange(&g_capture_pending, 0);
    InterlockedExchange(&g_stall_submits, 0);

    if (!d || !d->staging_map) {
        shim_warn("capture_finish: staging 未映射，放弃");
        return;
    }
    if (w == 0 || h == 0) return;

    staging_invalidate(d);

    if (g_shm_enabled) {
        double t0;
        LONG   win;
        if (!shm_ensure()) return;
        if (!InterlockedCompareExchange(&g_no_publish, 0, 0)) {
            t0 = qpc_ms();
            shm_publish(d->staging_map, w, h, g_pending_is_float);
            g_pub_ms_total += qpc_ms() - t0;

            /* 自愈：发布内容全平 => 这张图不是场景深度，从候选集剔除并冷却，
               下一帧让别的候选（真正的主相机深度）补进来。 */
            if (g_depth_set_count > 0) {
                const float *f = (const float *)(g_shm_base + DLSS5_SHM_HEADER);
                float  mn = f[0], mx = f[0];
                size_t k;
                for (k = 0; k < (size_t)w * h; k += 1024) {
                    if (f[k] < mn) mn = f[k];
                    if (f[k] > mx) mx = f[k];
                }
                if (!(mx > mn)) {
                    int was_in_set;
                    EnterCriticalSection(&g_lock_maps);
                    was_in_set = (depth_set_index(g_capture_image) >= 0);
                    depth_set_forget(g_capture_image);
                    flat_ban_add(g_capture_image);
                    LeaveCriticalSection(&g_lock_maps);
                    if (was_in_set)
                        shim_log("capture: 候选剔除 image=%p(imgId=%u) 发布内容全平 (集合剩 %d, 冷却 600 次发布)",
                                 (void *)g_capture_image, g_capture_img_id, g_depth_set_count);
                }
            }
        }
        n = InterlockedIncrement(&g_pub_count);
        win = n - g_stat_n0;
        if (n == 1 || (n % 600) == 0) {
            const float *f = (const float *)(g_shm_base + DLSS5_SHM_HEADER);
            float  mn = f[0], mx = f[0];
            size_t k, step = 97;
            DWORD  nowt = GetTickCount();
            double fps  = 0.0;
            for (k = 0; k < (size_t)w * h; k += step) {
                if (f[k] < mn) mn = f[k];
                if (f[k] > mx) mx = f[k];
            }
            if (win <= 0) win = 1;
            if (g_stat_tick0 && nowt > g_stat_tick0)
                fps = (double)win * 1000.0 / (double)(nowt - g_stat_tick0);
            g_stat_tick0 = nowt;
            g_stat_n0    = n;
            shim_log("shm 统计 #%ld: %ux%u frame=%u slot=%ld min=%.6f max=%.6f %s | 发布 %.2f ms/帧, 录制 %.2f ms/帧, 抓取 %.1f fps%s",
                     (long)n, w, h, (unsigned)g_shm_frame,
                     (long)g_shm_hdr->slot, mn, mx,
                     (mx > mn) ? "" : "(FLAT!)",
                     g_pub_ms_total / (double)win,
                     g_rec_ms_total / (double)win,
                     fps,
                     InterlockedCompareExchange(&g_no_publish, 0, 0) ? " [NO_PUBLISH]" : "");
            g_pub_ms_total = 0.0;
            g_rec_ms_total = 0.0;
        }
    }

    if (InterlockedExchange(&g_dump_png, 0) != 0) {
        unsigned char *gray = (unsigned char *)HeapAlloc(GetProcessHeap(), 0, (size_t)w * h);
        if (gray) {
            float   mn = 1e30f, mx = -1e30f;
            size_t  i;
            char    path[260];
            if (g_pending_is_float) {
                const float *src = (const float *)d->staging_map;
                for (i = 0; i < (size_t)w * h; i++) {
                    if (src[i] < mn) mn = src[i];
                    if (src[i] > mx) mx = src[i];
                }
                for (i = 0; i < (size_t)w * h; i++) {
                    float v = (mx > mn) ? (src[i] - mn) / (mx - mn) : 0.0f;
                    gray[i] = (unsigned char)(v * 255.0f + 0.5f);
                }
            } else {
                const uint32_t *src = (const uint32_t *)d->staging_map;
                for (i = 0; i < (size_t)w * h; i++) {
                    uint32_t v = src[i] & 0xFFFFFFu;
                    if ((float)v < mn) mn = (float)v;
                    if ((float)v > mx) mx = (float)v;
                }
                for (i = 0; i < (size_t)w * h; i++) {
                    uint32_t v = src[i] & 0xFFFFFFu;
                    float nv = (mx > mn) ? ((float)v - mn) / (mx - mn) : 0.0f;
                    gray[i] = (unsigned char)(nv * 255.0f + 0.5f);
                }
            }
            snprintf(path, sizeof(path), "%sdepth_m2_%ux%u_img%u.png", SHIM_DIR, w, h, g_capture_img_id);
            shim_log("capture: PNG -> %s (auto-contrast, min=%.6f max=%.6f)",
                     path, mn, mx);
            write_png_gray8(path, gray, w, h);
            HeapFree(GetProcessHeap(), 0, gray);
        }
    }
}

/* ------------------------------------------------------------------ */
/* submit 之后推进“上一帧 copy 完成 -> 读回”状态机                      */
/* ------------------------------------------------------------------ */

static void pump_pending(VkDevice dev, VkFence fence)
{
    DevRec *d = NULL;

    /* PAUSE / NO_PUBLISH 开关：约每 32 次 submit 查一次（A/B 测性能用，不需重启） */
    if ((InterlockedCompareExchange(&g_frame_seq, 0, 0) & 31) == 0) {
        int p  = file_exists(SHIM_DIR "PAUSE") ? 1 : 0;
        int np = file_exists(SHIM_DIR "NO_PUBLISH") ? 1 : 0;
        if (p != (int)InterlockedCompareExchange(&g_paused, 0, 0)) {
            InterlockedExchange(&g_paused, p);
            shim_log("capture: PAUSE %s", p ? "on -> 暂停抓取" : "off -> 恢复抓取");
        }
        if (np != (int)InterlockedCompareExchange(&g_no_publish, 0, 0)) {
            InterlockedExchange(&g_no_publish, np);
            shim_log("capture: NO_PUBLISH %s", np ? "on -> 只 copy 不发布" : "off -> 恢复发布");
        }
        /* 压测：COPY_ROWS=N 只拷前 N 行；CAPTURE_EVERY=N 每 N 帧抓一次；DEPTH_SIZE 热切换 */
        {
            int cr = file_exists(SHIM_DIR "COPY_ROWS")    ? read_int_marker(SHIM_DIR "COPY_ROWS")    : 0;
            int ce = file_exists(SHIM_DIR "CAPTURE_EVERY") ? read_int_marker(SHIM_DIR "CAPTURE_EVERY") : 1;
            if (ce < 1) ce = 1;
            if (cr != (int)InterlockedCompareExchange(&g_copy_rows, 0, 0)) {
                InterlockedExchange(&g_copy_rows, cr);
                shim_log("capture: COPY_ROWS = %d", cr);
            }
            if (ce != (int)InterlockedCompareExchange(&g_capture_every, 1, 1)) {
                InterlockedExchange(&g_capture_every, ce);
                shim_log("capture: CAPTURE_EVERY = %d", ce);
            }
            {
                int cvd = file_exists(SHIM_DIR "COPY_DIRECT") ? 0 : 1;
                if (cvd != (int)InterlockedCompareExchange(&g_copy_via_device, 1, 1)) {
                    InterlockedExchange(&g_copy_via_device, cvd);
                    shim_log("capture: COPY_VIA_DEVICE %s", cvd ? "on" : "off (COPY_DIRECT)");
                }
            }
            {
                uint32_t ow = g_depth_size_w, oh = g_depth_size_h;
                read_depth_size_marker();
                if (ow != g_depth_size_w || oh != g_depth_size_h) {
                    EnterCriticalSection(&g_lock_maps);
                    depth_set_clear();
                    LeaveCriticalSection(&g_lock_maps);
                    shim_log("capture: DEPTH_SIZE -> %ux%u（清空候选集）",
                             g_depth_size_w, g_depth_size_h);
                }
            }
            {
                int dm = file_exists(SHIM_DIR "DRAWS_MIN") ? read_int_marker(SHIM_DIR "DRAWS_MIN") : -1;
                if (dm < 0) dm = -1;
                if (dm != (int)InterlockedCompareExchange(&g_draws_min_override, 0, 0)) {
                    InterlockedExchange(&g_draws_min_override, dm);
                    shim_log("capture: DRAWS_MIN = %d", dm);
                }
            }
        }
    }

    if (file_exists(SHIM_DIR "CLEAR_CANDIDATES")) {
        DeleteFileA(SHIM_DIR "CLEAR_CANDIDATES");
        EnterCriticalSection(&g_lock_maps);
        depth_set_clear();
        LeaveCriticalSection(&g_lock_maps);
        shim_log("capture: CLEAR_CANDIDATES -> 候选集清空（下一次深度 pass 重新选图）");
    }

    if (file_exists(SHIM_DIR "CAPTURE_FORCE")) {
        DeleteFileA(SHIM_DIR "CAPTURE_FORCE");
        InterlockedExchange(&g_force_capture, 1);
        InterlockedExchange(&g_capture_wanted, 1);
        shim_log("capture: CAPTURE_FORCE -> 下一次深度 pass 立即抓");
    }
    if (file_exists(SHIM_CAPTURE_FLAG)) {
        DeleteFileA(SHIM_CAPTURE_FLAG);
        if (g_shm_enabled) {
            InterlockedExchange(&g_dump_png, 1);
            shim_log("capture: CAPTURE -> 下一帧同时 dump PNG");
        } else {
            InterlockedExchange(&g_capture_wanted, 1);
            shim_log("capture: CAPTURE -> 重新武装（一次性）");
        }
    }

    if (InterlockedCompareExchange(&g_capture_pending, 1, 1) == 0)
        return;

    /* m9 看门狗：pending 的 copy 正常情况下几次 submit 内就被 fence 推进。
       场景切换/应用销毁 fence 时 fence 可能永远不置位，旧代码会永久停在
       pending=1（实测 15:10:18 后桥彻底停摆）。这里超时就强制推进。 */
    if (InterlockedIncrement(&g_stall_submits) > 240) {
        VkDevice pd = g_pending_dev;
        shim_warn("pump_pending: pending 超过 240 次 submit 仍未完成（fence 未置位），强制推进");
        g_pending_fence = VK_NULL_HANDLE;
        InterlockedExchange(&g_stall_submits, 0);
        EnterCriticalSection(&g_lock_maps);
        d = dev_find(pd);
        LeaveCriticalSection(&g_lock_maps);
        if (d) capture_finish(d);
        return;
    }

    if (dev == VK_NULL_HANDLE || dev != g_pending_dev)
        return;

    if (fence != VK_NULL_HANDLE && g_pending_fence == VK_NULL_HANDLE)
        g_pending_fence = fence;

    if (g_pending_fence != VK_NULL_HANDLE) {
        PFN_vkGetFenceStatus fst =
            (PFN_vkGetFenceStatus)resolve_next_dev(dev, "vkGetFenceStatus");
        if (fst) {
            VkResult r = fst(dev, g_pending_fence);
            if (r == VK_SUCCESS) {
                EnterCriticalSection(&g_lock_maps);
                d = dev_find(dev);
                LeaveCriticalSection(&g_lock_maps);
                g_pending_fence = VK_NULL_HANDLE;
                if (d) capture_finish(d);
                return;
            }
            if (r != VK_NOT_READY && ++g_pending_waits > 3) {
                /* fence 被应用 reset/复用：退化成等待计数 */
                g_pending_fence = VK_NULL_HANDLE;
            }
        }
    }
    if (g_pending_fence == VK_NULL_HANDLE && ++g_pending_waits >= 3) {
        EnterCriticalSection(&g_lock_maps);
        d = dev_find(dev);
        LeaveCriticalSection(&g_lock_maps);
        if (d) capture_finish(d);
        return;
    }
    if (g_pending_waits > 240) {
        shim_warn("pump_pending: 等待超过 240 次 submit，强制推进");
        EnterCriticalSection(&g_lock_maps);
        d = dev_find(dev);
        LeaveCriticalSection(&g_lock_maps);
        g_pending_waits = 0;
        if (d) capture_finish(d);
    }
}

/* ------------------------------------------------------------------ */
/* command buffer 相关的新 hook                                        */
/* ------------------------------------------------------------------ */

static PFN_vkVoidFunction cmd_next(VkCommandBuffer cmd, const char *name)
{
    VkDevice   dev = VK_NULL_HANDLE;
    VkInstance inst = VK_NULL_HANDLE;

    EnterCriticalSection(&g_lock_maps);
    {
        CmdRec *c = cmd_slot(cmd, 0);
        if (c) dev = c->dev;
        if (dev == VK_NULL_HANDLE) inst = inst_any();
    }
    LeaveCriticalSection(&g_lock_maps);
    if (dev != VK_NULL_HANDLE)
        return resolve_next_dev(dev, name);
    if (inst != VK_NULL_HANDLE)
        return resolve_next_inst(inst, name);
    return NULL;
}

static void cmd_mark_begin(VkCommandBuffer cmd, VkFramebuffer fb)
{
    InterlockedExchange(&g_draws_in_pass, 0);
    EnterCriticalSection(&g_lock_maps);
    {
        CmdRec *c = cmd_slot(cmd, 0);
        if (c) { c->fb = fb; c->in_pass = 1; }
    }
    LeaveCriticalSection(&g_lock_maps);
}

/* 诊断用 draw 计数（只加一个原子计数，不写日志） */
static VKAPI_ATTR void VKAPI_CALL shim_CmdDraw(VkCommandBuffer cmd, uint32_t vertexCount,
                                               uint32_t instanceCount, uint32_t firstVertex,
                                               uint32_t firstInstance)
{
    PFN_vkCmdDraw fp = (PFN_vkCmdDraw)cmd_next(cmd, "vkCmdDraw");
    InterlockedIncrement(&g_draws_in_pass);
    if (fp) fp(cmd, vertexCount, instanceCount, firstVertex, firstInstance);
}

static VKAPI_ATTR void VKAPI_CALL shim_CmdDrawIndexed(VkCommandBuffer cmd, uint32_t indexCount,
                                                      uint32_t instanceCount, uint32_t firstIndex,
                                                      int32_t vertexOffset, uint32_t firstInstance)
{
    PFN_vkCmdDrawIndexed fp = (PFN_vkCmdDrawIndexed)cmd_next(cmd, "vkCmdDrawIndexed");
    InterlockedIncrement(&g_draws_in_pass);
    if (fp) fp(cmd, indexCount, instanceCount, firstIndex, vertexOffset, firstInstance);
}

static VKAPI_ATTR void VKAPI_CALL shim_CmdDrawIndirect(VkCommandBuffer cmd, VkBuffer buffer,
                                                       VkDeviceSize offset, uint32_t drawCount,
                                                       uint32_t stride)
{
    PFN_vkCmdDrawIndirect fp = (PFN_vkCmdDrawIndirect)cmd_next(cmd, "vkCmdDrawIndirect");
    InterlockedIncrement(&g_draws_in_pass);
    if (fp) fp(cmd, buffer, offset, drawCount, stride);
}

static VKAPI_ATTR void VKAPI_CALL shim_CmdDrawIndexedIndirect(VkCommandBuffer cmd, VkBuffer buffer,
                                                              VkDeviceSize offset, uint32_t drawCount,
                                                              uint32_t stride)
{
    PFN_vkCmdDrawIndexedIndirect fp =
        (PFN_vkCmdDrawIndexedIndirect)cmd_next(cmd, "vkCmdDrawIndexedIndirect");
    InterlockedIncrement(&g_draws_in_pass);
    if (fp) fp(cmd, buffer, offset, drawCount, stride);
}

static VKAPI_ATTR VkResult VKAPI_CALL shim_CreateImageView(VkDevice device,
                                                           const VkImageViewCreateInfo *pCreateInfo,
                                                           const VkAllocationCallbacks *pAllocator,
                                                           VkImageView *pView)
{
    PFN_vkCreateImageView fp;
    VkResult r;
    shim_init();
    fp = (PFN_vkCreateImageView)resolve_next_dev(device, "vkCreateImageView");
    if (!fp) return VK_ERROR_INITIALIZATION_FAILED;
    r = fp(device, pCreateInfo, pAllocator, pView);
    if (r == VK_SUCCESS && pView && *pView && pCreateInfo) {
        EnterCriticalSection(&g_lock_maps);
        view_record(*pView, pCreateInfo->image);
        LeaveCriticalSection(&g_lock_maps);
    }
    return r;
}

static VKAPI_ATTR void VKAPI_CALL shim_DestroyImageView(VkDevice device, VkImageView view,
                                                        const VkAllocationCallbacks *pAllocator)
{
    PFN_vkDestroyImageView fp;
    shim_init();
    fp = (PFN_vkDestroyImageView)resolve_next_dev(device, "vkDestroyImageView");
    if (fp) fp(device, view, pAllocator);
    EnterCriticalSection(&g_lock_maps);
    view_remove(view);
    LeaveCriticalSection(&g_lock_maps);
}

static VKAPI_ATTR void VKAPI_CALL shim_DestroyFramebuffer(VkDevice device, VkFramebuffer fb,
                                                          const VkAllocationCallbacks *pAllocator)
{
    PFN_vkDestroyFramebuffer fp;
    shim_init();
    fp = (PFN_vkDestroyFramebuffer)resolve_next_dev(device, "vkDestroyFramebuffer");
    if (fp) fp(device, fb, pAllocator);
    EnterCriticalSection(&g_lock_maps);
    fb_remove(fb);
    LeaveCriticalSection(&g_lock_maps);
}

/* m9：场景切换时游戏会销毁旧深度图。旧代码只在“发布全平”时剔除候选，
   死图会一直占着候选集的 4 个槽（实测 15:07:29 set=4 后，15:10:27 场景切换
   创建的新 1632x920 深度图永远进不来，桥停摆）。这里在销毁时把图移出候选集。 */
static VKAPI_ATTR void VKAPI_CALL shim_DestroyImage(VkDevice device, VkImage image,
                                                    const VkAllocationCallbacks *pAllocator)
{
    PFN_vkDestroyImage fp;
    int      was_in_set = 0;
    unsigned img_id     = 0;
    shim_init();
    fp = (PFN_vkDestroyImage)resolve_next_dev(device, "vkDestroyImage");
    if (fp) fp(device, image, pAllocator);
    EnterCriticalSection(&g_lock_maps);
    {
        DepthImageRec *rec = depth_image_find(image);
        if (rec) { img_id = rec->id; rec->used = 0; rec->image = VK_NULL_HANDLE; }
        was_in_set = (depth_set_index(image) >= 0);
        depth_set_forget(image);
        flat_ban_forget(image);
    }
    LeaveCriticalSection(&g_lock_maps);
    if (was_in_set)
        shim_log("vkDestroyImage: 候选集移除 image=%p(imgId=%u)（场景切换/资源重建）",
                 (void *)image, img_id);
}

static VKAPI_ATTR VkResult VKAPI_CALL shim_AllocateCommandBuffers(
    VkDevice device, const VkCommandBufferAllocateInfo *pAllocateInfo, VkCommandBuffer *pCommandBuffers)
{
    PFN_vkAllocateCommandBuffers fp;
    VkResult r;
    uint32_t i;
    shim_init();
    fp = (PFN_vkAllocateCommandBuffers)resolve_next_dev(device, "vkAllocateCommandBuffers");
    if (!fp) return VK_ERROR_INITIALIZATION_FAILED;
    r = fp(device, pAllocateInfo, pCommandBuffers);
    if (r == VK_SUCCESS && pAllocateInfo && pCommandBuffers) {
        EnterCriticalSection(&g_lock_maps);
        for (i = 0; i < pAllocateInfo->commandBufferCount; i++)
            cmd_add(pCommandBuffers[i], device);
        LeaveCriticalSection(&g_lock_maps);
    }
    return r;
}

static VKAPI_ATTR void VKAPI_CALL shim_FreeCommandBuffers(VkDevice device, VkCommandPool pool,
                                                          uint32_t n, const VkCommandBuffer *pCmd)
{
    PFN_vkFreeCommandBuffers fp;
    uint32_t i;
    shim_init();
    fp = (PFN_vkFreeCommandBuffers)resolve_next_dev(device, "vkFreeCommandBuffers");
    if (fp) fp(device, pool, n, pCmd);
    EnterCriticalSection(&g_lock_maps);
    for (i = 0; i < n; i++)
        cmd_remove(pCmd[i]);
    LeaveCriticalSection(&g_lock_maps);
}

static VKAPI_ATTR void VKAPI_CALL shim_CmdBeginRenderPass(VkCommandBuffer cmd,
                                                          const VkRenderPassBeginInfo *pBegin,
                                                          VkSubpassContents contents)
{
    PFN_vkCmdBeginRenderPass fp = (PFN_vkCmdBeginRenderPass)cmd_next(cmd, "vkCmdBeginRenderPass");
    if (fp) fp(cmd, pBegin, contents);
    cmd_mark_begin(cmd, pBegin ? pBegin->framebuffer : VK_NULL_HANDLE);
}

static VKAPI_ATTR void VKAPI_CALL shim_CmdBeginRenderPass2(VkCommandBuffer cmd,
                                                           const VkRenderPassBeginInfo *pBegin,
                                                           const VkSubpassBeginInfo *pSubpassBegin)
{
    PFN_vkCmdBeginRenderPass2 fp = (PFN_vkCmdBeginRenderPass2)cmd_next(cmd, "vkCmdBeginRenderPass2");
    if (fp) fp(cmd, pBegin, pSubpassBegin);
    cmd_mark_begin(cmd, pBegin ? pBegin->framebuffer : VK_NULL_HANDLE);
}

static VKAPI_ATTR void VKAPI_CALL shim_CmdBeginRenderPass2KHR(VkCommandBuffer cmd,
                                                              const VkRenderPassBeginInfo *pBegin,
                                                              const VkSubpassBeginInfo *pSubpassBegin)
{
    PFN_vkCmdBeginRenderPass2KHR fp =
        (PFN_vkCmdBeginRenderPass2KHR)cmd_next(cmd, "vkCmdBeginRenderPass2KHR");
    if (fp) fp(cmd, pBegin, pSubpassBegin);
    cmd_mark_begin(cmd, pBegin ? pBegin->framebuffer : VK_NULL_HANDLE);
}

static VKAPI_ATTR void VKAPI_CALL shim_CmdEndRenderPass(VkCommandBuffer cmd)
{
    PFN_vkCmdEndRenderPass fp = (PFN_vkCmdEndRenderPass)cmd_next(cmd, "vkCmdEndRenderPass");
    if (fp) fp(cmd);
    capture_maybe(cmd);
}

static VKAPI_ATTR void VKAPI_CALL shim_CmdEndRenderPass2(VkCommandBuffer cmd,
                                                         const VkSubpassEndInfo *pSubpassEnd)
{
    PFN_vkCmdEndRenderPass2 fp = (PFN_vkCmdEndRenderPass2)cmd_next(cmd, "vkCmdEndRenderPass2");
    if (fp) fp(cmd, pSubpassEnd);
    capture_maybe(cmd);
}

static VKAPI_ATTR void VKAPI_CALL shim_CmdEndRenderPass2KHR(VkCommandBuffer cmd,
                                                            const VkSubpassEndInfo *pSubpassEnd)
{
    PFN_vkCmdEndRenderPass2KHR fp = (PFN_vkCmdEndRenderPass2KHR)cmd_next(cmd, "vkCmdEndRenderPass2KHR");
    if (fp) fp(cmd, pSubpassEnd);
    capture_maybe(cmd);
}

static VKAPI_ATTR void VKAPI_CALL shim_CmdBeginRendering(VkCommandBuffer cmd,
                                                         const VkRenderingInfo *pRenderingInfo)
{
    PFN_vkCmdBeginRendering fp = (PFN_vkCmdBeginRendering)cmd_next(cmd, "vkCmdBeginRendering");
    LONG n = InterlockedIncrement(&g_begin_rendering_calls);
    if (n <= 3)
        shim_log("vkCmdBeginRendering: cmd=%p colorAtts=%u hasDepth=%d (第 %ld 次)",
                 (void *)cmd,
                 (unsigned)(pRenderingInfo ? pRenderingInfo->colorAttachmentCount : 0),
                 (pRenderingInfo && pRenderingInfo->pDepthAttachment) ? 1 : 0, (long)n);
    if (fp) fp(cmd, pRenderingInfo);
}

static VKAPI_ATTR void VKAPI_CALL shim_CmdBeginRenderingKHR(VkCommandBuffer cmd,
                                                            const VkRenderingInfo *pRenderingInfo)
{
    PFN_vkCmdBeginRenderingKHR fp = (PFN_vkCmdBeginRenderingKHR)cmd_next(cmd, "vkCmdBeginRenderingKHR");
    LONG n = InterlockedIncrement(&g_begin_rendering_calls);
    if (n <= 3)
        shim_log("vkCmdBeginRenderingKHR: cmd=%p colorAtts=%u hasDepth=%d (第 %ld 次)",
                 (void *)cmd,
                 (unsigned)(pRenderingInfo ? pRenderingInfo->colorAttachmentCount : 0),
                 (pRenderingInfo && pRenderingInfo->pDepthAttachment) ? 1 : 0, (long)n);
    if (fp) fp(cmd, pRenderingInfo);
}

static VKAPI_ATTR void VKAPI_CALL shim_CmdExecuteCommands(VkCommandBuffer cmd, uint32_t n,
                                                          const VkCommandBuffer *pCmds)
{
    PFN_vkCmdExecuteCommands fp = (PFN_vkCmdExecuteCommands)cmd_next(cmd, "vkCmdExecuteCommands");
    LONG c = InterlockedIncrement(&g_execute_commands_calls);
    if (c <= 3)
        shim_log("vkCmdExecuteCommands: cmd=%p count=%u (第 %ld 次；次级命令缓冲会让 pass 跟踪失手)",
                 (void *)cmd, (unsigned)n, (long)c);
    if (fp) fp(cmd, n, pCmds);
}

/* ------------------------------------------------------------------ */
/* GIPA / GDPA                                                         */
/* ------------------------------------------------------------------ */

typedef struct HookEntry {
    const char        *name;
    PFN_vkVoidFunction fn;
    int                device_level;
} HookEntry;

static const HookEntry g_hooks[] = {
    { "vkCreateInstance",           (PFN_vkVoidFunction)shim_CreateInstance,          0 },
    { "vkDestroyInstance",          (PFN_vkVoidFunction)shim_DestroyInstance,         0 },
    { "vkEnumeratePhysicalDevices", (PFN_vkVoidFunction)shim_EnumeratePhysicalDevices, 0 },
    { "vkCreateDevice",             (PFN_vkVoidFunction)shim_CreateDevice,            0 },
    { "vkDestroyDevice",            (PFN_vkVoidFunction)shim_DestroyDevice,           1 },
    { "vkCreateImage",              (PFN_vkVoidFunction)shim_CreateImage,             1 },
    { "vkDestroyImage",             (PFN_vkVoidFunction)shim_DestroyImage,            1 },
    { "vkCreateRenderPass",         (PFN_vkVoidFunction)shim_CreateRenderPass,        1 },
    { "vkCreateRenderPass2",        (PFN_vkVoidFunction)shim_CreateRenderPass2,       1 },
    { "vkCreateRenderPass2KHR",     (PFN_vkVoidFunction)shim_CreateRenderPass2KHR,    1 },
    { "vkCreateFramebuffer",        (PFN_vkVoidFunction)shim_CreateFramebuffer,       1 },
    { "vkCreateSwapchainKHR",       (PFN_vkVoidFunction)shim_CreateSwapchainKHR,      1 },
    { "vkGetDeviceQueue",           (PFN_vkVoidFunction)shim_GetDeviceQueue,          1 },
    { "vkGetDeviceQueue2",          (PFN_vkVoidFunction)shim_GetDeviceQueue2,         1 },
    { "vkQueueSubmit",              (PFN_vkVoidFunction)shim_QueueSubmit,             1 },
    { "vkQueuePresentKHR",          (PFN_vkVoidFunction)shim_QueuePresentKHR,         1 },
    /* M1 深度捕获 */
    { "vkCreateImageView",          (PFN_vkVoidFunction)shim_CreateImageView,         1 },
    { "vkDestroyImageView",         (PFN_vkVoidFunction)shim_DestroyImageView,        1 },
    { "vkDestroyFramebuffer",       (PFN_vkVoidFunction)shim_DestroyFramebuffer,      1 },
    { "vkAllocateCommandBuffers",   (PFN_vkVoidFunction)shim_AllocateCommandBuffers,  1 },
    { "vkFreeCommandBuffers",       (PFN_vkVoidFunction)shim_FreeCommandBuffers,      1 },
    { "vkCmdBeginRenderPass",       (PFN_vkVoidFunction)shim_CmdBeginRenderPass,      1 },
    { "vkCmdBeginRenderPass2",      (PFN_vkVoidFunction)shim_CmdBeginRenderPass2,     1 },
    { "vkCmdBeginRenderPass2KHR",   (PFN_vkVoidFunction)shim_CmdBeginRenderPass2KHR,  1 },
    { "vkCmdEndRenderPass",         (PFN_vkVoidFunction)shim_CmdEndRenderPass,        1 },
    { "vkCmdEndRenderPass2",        (PFN_vkVoidFunction)shim_CmdEndRenderPass2,       1 },
    { "vkCmdEndRenderPass2KHR",     (PFN_vkVoidFunction)shim_CmdEndRenderPass2KHR,    1 },
    { "vkCmdBeginRendering",        (PFN_vkVoidFunction)shim_CmdBeginRendering,       1 },
    { "vkCmdBeginRenderingKHR",     (PFN_vkVoidFunction)shim_CmdBeginRenderingKHR,    1 },
    { "vkCmdExecuteCommands",       (PFN_vkVoidFunction)shim_CmdExecuteCommands,      1 },
    { "vkCmdDraw",                  (PFN_vkVoidFunction)shim_CmdDraw,                 1 },
    { "vkCmdDrawIndexed",           (PFN_vkVoidFunction)shim_CmdDrawIndexed,          1 },
    { "vkCmdDrawIndirect",          (PFN_vkVoidFunction)shim_CmdDrawIndirect,         1 },
    { "vkCmdDrawIndexedIndirect",   (PFN_vkVoidFunction)shim_CmdDrawIndexedIndirect,  1 },
};

static const HookEntry *find_hook(const char *name, int device_level_only)
{
    size_t i;
    for (i = 0; i < sizeof(g_hooks) / sizeof(g_hooks[0]); i++) {
        const HookEntry *e = &g_hooks[i];
        if (!e->fn) continue;
        if (device_level_only && !e->device_level) continue;
        if (strcmp(e->name, name) == 0)
            return e;
    }
    return NULL;
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL shim_GetInstanceProcAddr(VkInstance instance,
                                                                        const char *pName);
static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL shim_GetDeviceProcAddr(VkDevice device,
                                                                      const char *pName);

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL shim_GetInstanceProcAddr(VkInstance instance,
                                                                        const char *pName)
{
    const HookEntry *e;
    PFN_vkVoidFunction next;

    shim_init();
    if (!pName) return NULL;

    if (strcmp(pName, "vkGetInstanceProcAddr") == 0) return (PFN_vkVoidFunction)shim_GetInstanceProcAddr;
    if (strcmp(pName, "vkGetDeviceProcAddr") == 0)   return (PFN_vkVoidFunction)shim_GetDeviceProcAddr;

    e = find_hook(pName, 0);
    if (e) {
        if (strcmp(pName, "vkCreateInstance") == 0)
            return e->fn;
        next = resolve_next_inst(instance, pName);
        return next ? e->fn : NULL;
    }
    return resolve_next_inst(instance, pName);
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL shim_GetDeviceProcAddr(VkDevice device, const char *pName)
{
    const HookEntry *e;
    PFN_vkVoidFunction next;

    shim_init();
    if (!pName || !device) return NULL;
    if (strcmp(pName, "vkGetDeviceProcAddr") == 0) return (PFN_vkVoidFunction)shim_GetDeviceProcAddr;

    next = resolve_next_dev(device, pName);
    if (!next) return NULL;

    e = find_hook(pName, 1);
    return e ? e->fn : next;
}

/* ------------------------------------------------------------------ */
/* 透传模式（ENABLE 文件不存在时）                                      */
/* ------------------------------------------------------------------ */

static VKAPI_ATTR VkResult VKAPI_CALL passthrough_CreateInstance(
    const VkInstanceCreateInfo *pCreateInfo, const VkAllocationCallbacks *pAllocator,
    VkInstance *pInstance);

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL passthrough_GetInstanceProcAddr(
    VkInstance instance, const char *pName);

static VKAPI_ATTR VkResult VKAPI_CALL passthrough_CreateInstance(
    const VkInstanceCreateInfo *pCreateInfo, const VkAllocationCallbacks *pAllocator,
    VkInstance *pInstance)
{
    VkLayerInstanceCreateInfo *chain;
    PFN_vkCreateInstance       fp;

    chain = find_instance_link(pCreateInfo);
    if (!chain || !chain->u.pLayerInfo)
        return VK_ERROR_INITIALIZATION_FAILED;
    g_next_gipa = chain->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    chain->u.pLayerInfo = chain->u.pLayerInfo->pNext;
    if (!g_next_gipa)
        return VK_ERROR_INITIALIZATION_FAILED;
    fp = (PFN_vkCreateInstance)g_next_gipa(NULL, "vkCreateInstance");
    if (!fp)
        return VK_ERROR_INITIALIZATION_FAILED;
    return fp(pCreateInfo, pAllocator, pInstance);
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL passthrough_GetInstanceProcAddr(
    VkInstance instance, const char *pName)
{
    if (!pName) return NULL;
    if (strcmp(pName, "vkCreateInstance") == 0)    return (PFN_vkVoidFunction)passthrough_CreateInstance;
    if (strcmp(pName, "vkGetInstanceProcAddr") == 0) return (PFN_vkVoidFunction)passthrough_GetInstanceProcAddr;
    if (strcmp(pName, "vkGetDeviceProcAddr") == 0)  return (PFN_vkVoidFunction)shim_GetDeviceProcAddr;
    return g_next_gipa ? g_next_gipa(instance, pName) : NULL;
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL passthrough_GetDeviceProcAddr(VkDevice device,
                                                                              const char *pName)
{
    if (!pName) return NULL;
    if (g_next_gdpa) return g_next_gdpa(device, pName);
    return NULL;
}

/* ------------------------------------------------------------------ */
/* 导出                                                                */
/* ------------------------------------------------------------------ */

__declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL
vkNegotiateLoaderLayerInterfaceVersion(VkNegotiateLayerInterface *pVersionStruct)
{
    if (!pVersionStruct)
        return VK_ERROR_INITIALIZATION_FAILED;
    if (pVersionStruct->sType != LAYER_NEGOTIATE_INTERFACE_STRUCT)
        return VK_ERROR_INITIALIZATION_FAILED;
    if (pVersionStruct->loaderLayerInterfaceVersion > CURRENT_LOADER_LAYER_INTERFACE_VERSION)
        pVersionStruct->loaderLayerInterfaceVersion = CURRENT_LOADER_LAYER_INTERFACE_VERSION;
    if (pVersionStruct->loaderLayerInterfaceVersion < MIN_SUPPORTED_LOADER_LAYER_INTERFACE_VERSION)
        return VK_ERROR_INITIALIZATION_FAILED;

    shim_init();

    if (g_enabled) {
        pVersionStruct->pfnGetInstanceProcAddr = shim_GetInstanceProcAddr;
        pVersionStruct->pfnGetDeviceProcAddr   = shim_GetDeviceProcAddr;
    } else {
        pVersionStruct->pfnGetInstanceProcAddr = passthrough_GetInstanceProcAddr;
        pVersionStruct->pfnGetDeviceProcAddr   = passthrough_GetDeviceProcAddr;
    }
    pVersionStruct->pfnGetPhysicalDeviceProcAddr = NULL;
    return VK_SUCCESS;
}

__declspec(dllexport) VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL
vkGetInstanceProcAddr(VkInstance instance, const char *pName)
{
    shim_init();
    if (g_enabled)
        return shim_GetInstanceProcAddr(instance, pName);
    return passthrough_GetInstanceProcAddr(instance, pName);
}

__declspec(dllexport) VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL
vkGetDeviceProcAddr(VkDevice device, const char *pName)
{
    shim_init();
    if (g_enabled)
        return shim_GetDeviceProcAddr(device, pName);
    return passthrough_GetDeviceProcAddr(device, pName);
}


