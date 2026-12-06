/* vklayer_probe.c -- 最小 Vulkan 层探针
 *
 * 目的：把「清单文件本身是否被 loader 接受」和「MuMu 的层过滤器是否掐掉我们」分开。
 * 不需要 Vulkan SDK 头文件：只声明用到的两个结构体与两个入口。
 *
 * 用法：
 *   vklayer_probe.exe                 -> 原样环境
 *   VK_LOADER_LAYERS_DISABLE=~implicit~
 *   VK_LOADER_LAYERS_ALLOW=*renderdoc*  -> 模拟 MuMu 的环境
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>

typedef int32_t VkResult;
typedef struct VkInstance_T *VkInstance;

typedef struct
{
    char layerName[256];
    uint32_t specVersion;
    uint32_t implementationVersion;
    char description[256];
} VkLayerProperties;

typedef struct
{
    uint32_t sType;
    const void *pNext;
    const char *pApplicationName;
    uint32_t applicationVersion;
    const char *pEngineName;
    uint32_t engineVersion;
    uint32_t apiVersion;
} VkApplicationInfo;

typedef struct
{
    uint32_t sType;
    const void *pNext;
    uint32_t flags;
    const VkApplicationInfo *pApplicationInfo;
    uint32_t enabledLayerCount;
    const char *const *ppEnabledLayerNames;
    uint32_t enabledExtensionCount;
    const char *const *ppEnabledExtensionNames;
} VkInstanceCreateInfo;

typedef VkResult(WINAPI *PFN_enum_layers)(uint32_t *, VkLayerProperties *);
typedef VkResult(WINAPI *PFN_create_instance)(const VkInstanceCreateInfo *, const void *, VkInstance *);

static void show_env(const char *name)
{
    char buf[512];
    DWORD n = GetEnvironmentVariableA(name, buf, sizeof(buf));
    printf("  env %-28s = %s\n", name, n ? buf : "(unset)");
}

int main(void)
{
    HMODULE m;
    PFN_enum_layers enumerate;
    PFN_create_instance create;
    VkResult r;
    uint32_t count = 0, i;
    VkApplicationInfo ai;
    VkInstanceCreateInfo ci;
    VkInstance inst = NULL;

    printf("== environment ==\n");
    show_env("VK_LOADER_LAYERS_DISABLE");
    show_env("VK_LOADER_LAYERS_ALLOW");
    show_env("VK_LOADER_DEBUG");
    show_env("DISABLE_VK_LAYER_reshade_mumu_1");
    fflush(stdout);

    m = LoadLibraryW(L"vulkan-1.dll"); /* 标准 DLL 搜索路径会先找 System32 */
    if (!m)
    {
        printf("LoadLibrary(vulkan-1) failed err=%lu\n", (unsigned long)GetLastError());
        return 1;
    }
    enumerate = (PFN_enum_layers)GetProcAddress(m, "vkEnumerateInstanceLayerProperties");
    create = (PFN_create_instance)GetProcAddress(m, "vkCreateInstance");
    if (!enumerate || !create)
    {
        printf("missing vkEnumerateInstanceLayerProperties/vkCreateInstance\n");
        return 1;
    }

    r = enumerate(&count, NULL);
    printf("\n== vkEnumerateInstanceLayerProperties: r=%d count=%u ==\n", (int)r, count);
    if (count)
    {
        VkLayerProperties *lp = (VkLayerProperties *)malloc(sizeof(VkLayerProperties) * count);
        if (lp)
        {
            r = enumerate(&count, lp);
            for (i = 0; i < count; ++i)
                printf("  [%u] %s\n", i, lp[i].layerName);
            free(lp);
        }
    }
    fflush(stdout);

    ai.sType = 0; /* VK_STRUCTURE_TYPE_APPLICATION_INFO */
    ai.pNext = NULL;
    ai.pApplicationName = "layerprobe";
    ai.applicationVersion = 1;
    ai.pEngineName = "none";
    ai.engineVersion = 1;
    ai.apiVersion = (1u << 22) | (1u << 12); /* 1.1.0 */

    ci.sType = 1; /* VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO */
    ci.pNext = NULL;
    ci.flags = 0;
    ci.pApplicationInfo = &ai;
    ci.enabledLayerCount = 0;
    ci.ppEnabledLayerNames = NULL;
    ci.enabledExtensionCount = 0;
    ci.ppEnabledExtensionNames = NULL;

    printf("\n== vkCreateInstance (no layers requested) ==\n");
    fflush(stdout);
    r = create(&ci, NULL, &inst);
    printf("  r=%d (0=VK_SUCCESS) instance=%p\n", (int)r, (void *)inst);
    printf("  ReShade64.dll mapped in this process: %s\n",
           GetModuleHandleW(L"ReShade64.dll") ? "YES" : "no");
    if (inst && m)
    {
        typedef void(WINAPI * PFN_destroy)(VkInstance, const void *);
        PFN_destroy destroy = (PFN_destroy)GetProcAddress(m, "vkDestroyInstance");
        if (destroy)
            destroy(inst, NULL);
    }
    return 0;
}
