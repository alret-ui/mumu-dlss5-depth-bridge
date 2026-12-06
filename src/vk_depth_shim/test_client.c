/*
 * test_client.c -- vk_depth_shim 的受控自检客户端（不经 MuMu，避免层 bug 弄崩模拟器）
 *
 * 覆盖 M0 层的全部 hook 路径：
 *   vkCreateInstance / vkEnumeratePhysicalDevices / vkCreateDevice
 *   vkCreateImage(D32_SFLOAT, DEPTH_STENCIL_ATTACHMENT) / vkCreateRenderPass(深度附件)
 *   vkCreateFramebuffer / vkGetDeviceQueue / vkQueueSubmit
 * 全部函数通过 loader 的 GIPA/GDPA 解析（不链接 vulkan-1.lib），与真实程序一致。
 *
 * 编译（见 build.ps1 底部注释）：
 *   cc -O2 -I <vulkan headers> -o build\test_client.exe test_client.c
 */

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <string.h>

#include <vulkan/vulkan.h>

typedef PFN_vkVoidFunction (VKAPI_PTR *PFN_gipa)(VkInstance, const char *);
typedef PFN_vkVoidFunction (VKAPI_PTR *PFN_gdpa)(VkDevice, const char *);

static PFN_gipa g_gipa;
static PFN_gdpa g_gdpa;

static PFN_vkVoidFunction inst_fn(VkInstance inst, const char *name)
{
    PFN_vkVoidFunction f = g_gipa(inst, name);
    if (!f) printf("  [client] GIPA(%s) == NULL\n", name);
    return f;
}

static PFN_vkVoidFunction dev_fn(VkDevice dev, const char *name)
{
    PFN_vkVoidFunction f = g_gdpa(dev, name);
    if (!f) {
        printf("  [client] GDPA(%s) == NULL, fallback GIPA\n", name);
        f = g_gipa(NULL, name);
    }
    return f;
}

#define RESOLVE_INST(type, inst, name) \
    type name = (type)inst_fn((inst), #name)
#define RESOLVE_DEV(type, dev, name) \
    type name = (type)dev_fn((dev), #name)

#define CHECK(expr)                                                        \
    do {                                                                   \
        VkResult r_ = (expr);                                              \
        if (r_ != VK_SUCCESS) {                                            \
            printf("  [client] FAIL %s -> %d\n", #expr, (int)r_);          \
            return 1;                                                      \
        }                                                                  \
        printf("  [client] ok   %s\n", #expr);                             \
    } while (0)

int main(void)
{
    HMODULE      loader;
    PFN_gipa     gipa;
    VkInstance   inst = VK_NULL_HANDLE;
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    VkDevice     dev = VK_NULL_HANDLE;
    VkQueue      queue = VK_NULL_HANDLE;
    VkImage      image = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkImageView  view = VK_NULL_HANDLE;
    VkRenderPass rp = VK_NULL_HANDLE;
    VkFramebuffer fb = VK_NULL_HANDLE;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence      fence = VK_NULL_HANDLE;
    uint32_t     phys_count = 0, fam_count = 0, fam_index = UINT32_MAX, i;
    VkResult     r;
    VkApplicationInfo ai;
    VkInstanceCreateInfo ici;
    VkDeviceQueueCreateInfo qci;
    VkDeviceCreateInfo dci;
    VkImageCreateInfo img_ci;
    VkImageViewCreateInfo view_ci;
    VkAttachmentDescription att;
    VkAttachmentReference att_ref;
    VkSubpassDescription sub;
    VkRenderPassCreateInfo rp_ci;
    VkFramebufferCreateInfo fb_ci;
    VkCommandPoolCreateInfo pool_ci;
    VkCommandBufferAllocateInfo cmd_ai;
    VkCommandBufferBeginInfo begin_ci;
    VkFenceCreateInfo fence_ci;
    VkSubmitInfo submit;
    VkMemoryRequirements mem_req;
    VkPhysicalDeviceMemoryProperties mem_props;
    VkMemoryAllocateInfo mem_ai;
    float prio = 1.0f;
    int   mi;

    printf("== vk_depth_shim test client ==\n");

    loader = LoadLibraryW(L"vulkan-1.dll");
    if (!loader) { printf("LoadLibrary(vulkan-1) failed %lu\n", (unsigned long)GetLastError()); return 1; }
    gipa = (PFN_gipa)GetProcAddress(loader, "vkGetInstanceProcAddr");
    if (!gipa) { printf("no vkGetInstanceProcAddr\n"); return 1; }
    g_gipa = gipa;

    memset(&ai, 0, sizeof(ai));
    ai.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    ai.pApplicationName = "vk_shim_test_client";
    ai.apiVersion = VK_API_VERSION_1_2;
    memset(&ici, 0, sizeof(ici));
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.pApplicationInfo = &ai;

    {
        RESOLVE_INST(PFN_vkCreateInstance, NULL, vkCreateInstance);
        CHECK(vkCreateInstance(&ici, NULL, &inst));
    }

    {
        RESOLVE_INST(PFN_vkEnumeratePhysicalDevices, inst, vkEnumeratePhysicalDevices);
        CHECK(vkEnumeratePhysicalDevices(inst, &phys_count, NULL));
        printf("  [client] physical devices = %u\n", phys_count);
        if (!phys_count) return 1;
        {
            VkPhysicalDevice devs[8];
            uint32_t n = phys_count < 8 ? phys_count : 8;
            CHECK(vkEnumeratePhysicalDevices(inst, &n, devs));
            phys = devs[0];
        }
    }

    {
        RESOLVE_INST(PFN_vkGetPhysicalDeviceQueueFamilyProperties, inst, vkGetPhysicalDeviceQueueFamilyProperties);
        RESOLVE_INST(PFN_vkGetPhysicalDeviceMemoryProperties, inst, vkGetPhysicalDeviceMemoryProperties);
        RESOLVE_INST(PFN_vkCreateDevice, inst, vkCreateDevice);

        vkGetPhysicalDeviceQueueFamilyProperties(phys, &fam_count, NULL);
        {
            VkQueueFamilyProperties fams[16];
            uint32_t n = fam_count < 16 ? fam_count : 16;
            vkGetPhysicalDeviceQueueFamilyProperties(phys, &n, fams);
            for (i = 0; i < n; i++)
                if ((fams[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && fam_index == UINT32_MAX)
                    fam_index = i;
        }
        printf("  [client] graphics queue family = %u (of %u)\n", fam_index, fam_count);
        if (fam_index == UINT32_MAX) return 1;

        memset(&qci, 0, sizeof(qci));
        qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
        qci.queueFamilyIndex = fam_index;
        qci.queueCount = 1;
        qci.pQueuePriorities = &prio;
        memset(&dci, 0, sizeof(dci));
        dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
        dci.queueCreateInfoCount = 1;
        dci.pQueueCreateInfos = &qci;
        CHECK(vkCreateDevice(phys, &dci, NULL, &dev));

        vkGetPhysicalDeviceMemoryProperties(phys, &mem_props);
    }

    g_gdpa = (PFN_gdpa)inst_fn(inst, "vkGetDeviceProcAddr");
    if (!g_gdpa) return 1;

    RESOLVE_DEV(PFN_vkGetDeviceQueue, dev, vkGetDeviceQueue);
    vkGetDeviceQueue(dev, fam_index, 0, &queue);
    printf("  [client] queue = %p\n", (void *)queue);
    if (!queue) return 1;

    /* 深度图：D32_SFLOAT + DEPTH_STENCIL_ATTACHMENT（M1 观察对象的样子） */
    {
        RESOLVE_DEV(PFN_vkCreateImage, dev, vkCreateImage);
        RESOLVE_DEV(PFN_vkGetImageMemoryRequirements, dev, vkGetImageMemoryRequirements);
        RESOLVE_DEV(PFN_vkAllocateMemory, dev, vkAllocateMemory);
        RESOLVE_DEV(PFN_vkBindImageMemory, dev, vkBindImageMemory);

        memset(&img_ci, 0, sizeof(img_ci));
        img_ci.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        img_ci.imageType = VK_IMAGE_TYPE_2D;
        img_ci.format = VK_FORMAT_D32_SFLOAT;
        img_ci.extent.width = 1280;
        img_ci.extent.height = 720;
        img_ci.extent.depth = 1;
        img_ci.mipLevels = 1;
        img_ci.arrayLayers = 1;
        img_ci.samples = VK_SAMPLE_COUNT_1_BIT;
        img_ci.tiling = VK_IMAGE_TILING_OPTIMAL;
        img_ci.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        img_ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        CHECK(vkCreateImage(dev, &img_ci, NULL, &image));
        if (!image) { printf("  [client] image == VK_NULL_HANDLE\n"); return 1; }

        vkGetImageMemoryRequirements(dev, image, &mem_req);
        for (mi = -1, i = 0; i < mem_props.memoryTypeCount; i++) {
            if ((mem_req.memoryTypeBits & (1u << i)) &&
                (mem_props.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
                mi = (int)i;
                break;
            }
        }
        if (mi < 0) { printf("  [client] no device-local memory type\n"); return 1; }
        memset(&mem_ai, 0, sizeof(mem_ai));
        mem_ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        mem_ai.allocationSize = mem_req.size;
        mem_ai.memoryTypeIndex = (uint32_t)mi;
        CHECK(vkAllocateMemory(dev, &mem_ai, NULL, &mem));
        CHECK(vkBindImageMemory(dev, image, mem, 0));
    }

    {
        RESOLVE_DEV(PFN_vkCreateImageView, dev, vkCreateImageView);
        memset(&view_ci, 0, sizeof(view_ci));
        view_ci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        view_ci.image = image;
        view_ci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        view_ci.format = VK_FORMAT_D32_SFLOAT;
        view_ci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
        view_ci.subresourceRange.levelCount = 1;
        view_ci.subresourceRange.layerCount = 1;
        CHECK(vkCreateImageView(dev, &view_ci, NULL, &view));
    }

    {
        RESOLVE_DEV(PFN_vkCreateRenderPass, dev, vkCreateRenderPass);
        RESOLVE_DEV(PFN_vkCreateFramebuffer, dev, vkCreateFramebuffer);

        memset(&att, 0, sizeof(att));
        att.format = VK_FORMAT_D32_SFLOAT;
        att.samples = VK_SAMPLE_COUNT_1_BIT;
        att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        att.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        att.finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

        memset(&att_ref, 0, sizeof(att_ref));
        att_ref.attachment = 0;
        att_ref.layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

        memset(&sub, 0, sizeof(sub));
        sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        sub.colorAttachmentCount = 0;
        sub.pDepthStencilAttachment = &att_ref;

        memset(&rp_ci, 0, sizeof(rp_ci));
        rp_ci.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
        rp_ci.attachmentCount = 1;
        rp_ci.pAttachments = &att;
        rp_ci.subpassCount = 1;
        rp_ci.pSubpasses = &sub;
        CHECK(vkCreateRenderPass(dev, &rp_ci, NULL, &rp));

        memset(&fb_ci, 0, sizeof(fb_ci));
        fb_ci.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
        fb_ci.renderPass = rp;
        fb_ci.attachmentCount = 1;
        fb_ci.pAttachments = &view;
        fb_ci.width = 1280;
        fb_ci.height = 720;
        fb_ci.layers = 1;
        CHECK(vkCreateFramebuffer(dev, &fb_ci, NULL, &fb));
    }

    {
        RESOLVE_DEV(PFN_vkCreateCommandPool, dev, vkCreateCommandPool);
        RESOLVE_DEV(PFN_vkAllocateCommandBuffers, dev, vkAllocateCommandBuffers);
        RESOLVE_DEV(PFN_vkBeginCommandBuffer, dev, vkBeginCommandBuffer);
        RESOLVE_DEV(PFN_vkEndCommandBuffer, dev, vkEndCommandBuffer);
        RESOLVE_DEV(PFN_vkCreateFence, dev, vkCreateFence);
        RESOLVE_DEV(PFN_vkWaitForFences, dev, vkWaitForFences);
        RESOLVE_DEV(PFN_vkQueueSubmit, dev, vkQueueSubmit);

        memset(&pool_ci, 0, sizeof(pool_ci));
        pool_ci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        pool_ci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        pool_ci.queueFamilyIndex = fam_index;
        CHECK(vkCreateCommandPool(dev, &pool_ci, NULL, &pool));

        memset(&cmd_ai, 0, sizeof(cmd_ai));
        cmd_ai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        cmd_ai.commandPool = pool;
        cmd_ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cmd_ai.commandBufferCount = 1;
        CHECK(vkAllocateCommandBuffers(dev, &cmd_ai, &cmd));

        memset(&begin_ci, 0, sizeof(begin_ci));
        begin_ci.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        begin_ci.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        CHECK(vkBeginCommandBuffer(cmd, &begin_ci));

        /* 录 50 个带深度附件的 render pass（CLEAR/STORE），让层的 M1 捕获逻辑有东西可抓 */
        {
            PFN_vkCmdBeginRenderPass  begin_rp = (PFN_vkCmdBeginRenderPass)dev_fn(dev, "vkCmdBeginRenderPass");
            PFN_vkCmdEndRenderPass    end_rp   = (PFN_vkCmdEndRenderPass)dev_fn(dev, "vkCmdEndRenderPass");
            VkRenderPassBeginInfo rp_begin;
            VkClearValue clears[1];
            int i;
            if (!begin_rp || !end_rp) { printf("  [client] 缺 vkCmdBeginRenderPass/vkCmdEndRenderPass\n"); return 1; }
            memset(&rp_begin, 0, sizeof(rp_begin));
            rp_begin.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
            rp_begin.renderPass = rp;
            rp_begin.framebuffer = fb;
            rp_begin.renderArea.extent.width = 1280;
            rp_begin.renderArea.extent.height = 720;
            rp_begin.clearValueCount = 1;
            rp_begin.pClearValues = clears;
            memset(clears, 0, sizeof(clears));
            clears[0].depthStencil.depth = 1.0f;
            for (i = 0; i < 50; i++) {
                begin_rp(cmd, &rp_begin, VK_SUBPASS_CONTENTS_INLINE);
                end_rp(cmd);
            }
            printf("  [client] 已录制 50 个 depth render pass\n");
        }
        CHECK(vkEndCommandBuffer(cmd));

        memset(&fence_ci, 0, sizeof(fence_ci));
        fence_ci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        CHECK(vkCreateFence(dev, &fence_ci, NULL, &fence));

        memset(&submit, 0, sizeof(submit));
        submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &cmd;
        CHECK(vkQueueSubmit(queue, 1, &submit, fence));
        r = vkWaitForFences(dev, 1, &fence, VK_TRUE, 2000000000ull);
        printf("  [client] vkWaitForFences -> %d\n", (int)r);
        if (r != VK_SUCCESS) return 1;
    }

    {
        RESOLVE_DEV(PFN_vkDestroyFence, dev, vkDestroyFence);
        RESOLVE_DEV(PFN_vkDestroyCommandPool, dev, vkDestroyCommandPool);
        RESOLVE_DEV(PFN_vkDestroyFramebuffer, dev, vkDestroyFramebuffer);
        RESOLVE_DEV(PFN_vkDestroyRenderPass, dev, vkDestroyRenderPass);
        RESOLVE_DEV(PFN_vkDestroyImageView, dev, vkDestroyImageView);
        RESOLVE_DEV(PFN_vkDestroyImage, dev, vkDestroyImage);
        RESOLVE_DEV(PFN_vkFreeMemory, dev, vkFreeMemory);
        RESOLVE_DEV(PFN_vkDestroyDevice, dev, vkDestroyDevice);
        RESOLVE_INST(PFN_vkDestroyInstance, inst, vkDestroyInstance);

        vkDestroyFence(dev, fence, NULL);
        vkDestroyCommandPool(dev, pool, NULL);
        vkDestroyFramebuffer(dev, fb, NULL);
        vkDestroyRenderPass(dev, rp, NULL);
        vkDestroyImageView(dev, view, NULL);
        vkDestroyImage(dev, image, NULL);
        vkFreeMemory(dev, mem, NULL);
        vkDestroyDevice(dev, NULL);
        vkDestroyInstance(inst, NULL);
    }

    printf("== test client PASS ==\n");
    return 0;
}
