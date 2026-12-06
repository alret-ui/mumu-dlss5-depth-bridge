# vk_depth_shim — 宿主 Vulkan 隐式层（M0 ✅ / M1 ✅）

> 上位文档：`../../docs/reference/PLAN_host-vulkan-depth.md`；架构总览：`../../docs/02-architecture.md`。
> 实测报告（M0/M1/M2/M3）在原工作区 `evidence/` 下，未随本仓库发布。
> 当前源码线：M3/M4 版本（深度捕获 + 共享内存发布 + 性能优化），逻辑与当时部署的 DLL 一致。

## 1. 它做什么

在宿主进程（`MuMuVMMHeadless.exe` 等）的 Vulkan loader 链上插入一层：

**M0（只读日志）**
- `vkCreateInstance` / `vkDestroyInstance`（app/engine/apiVersion/扩展）
- `vkEnumeratePhysicalDevices`（设备名、类型、apiVersion、队列族、关键扩展）
- `vkCreateDevice` / `vkDestroyDevice`（队列族、启用扩展、是否 `VK_KHR_swapchain`）
- `vkCreateImage`（仅深度/模板：格式、尺寸、samples、usage、`TRANSFER_SRC`、是否外部内存）
- `vkCreateRenderPass(2/2KHR)`、`vkCreateFramebuffer`、`vkCreateSwapchainKHR`、`vkQueueSubmit/Present`

**M1+（深度捕获 / 发布）**
- 登记 `vkCreateImageView`→image、`vkCreateFramebuffer`→深度 image、`vkAllocateCommandBuffers`→device
- 跟踪 `vkCmdBegin/EndRenderPass(2/2KHR)`、draw 计数（筛空 pass）、`vkCmdBeginRendering`/`vkCmdExecuteCommands` 计数
- 一次性 dump：在目标深度 pass 结束时追加 `barrier → vkCmdCopyImageToBuffer → barrier`，
  submit 后等待、map staging、解码（D24/D32）→ 8-bit PNG + `candidates.txt`
- 连续桥：每帧把深度读回、做 Y 翻转，写入命名共享内存 `Local\DLSS5DepthShim`（R32F，双槽），
  供 [ReShade 深度桥 add-on](../reshade_depth_bridge/README.md) 使用；含缓存内存选择、两段拷贝
  （`COPY_VIA_DEVICE`）等性能路径。

## 2. 运行期目录与开关（`<SHIM_BASE_DIR>`）

`<SHIM_BASE_DIR>` 是编译期宏（默认 **`C:\DLSS5DepthShim`**，不含任何用户/工程路径）。
用 `build.ps1 -BaseDir <dir>` 或环境变量 `DLSS5_SHIM_DIR` 改成别的目录。
该目录下：

| 文件 | 作用 |
|---|---|
| `ENABLE` | 总开关；不存在 = 纯透传（不记录、不抓取），零风险 |
| `FORCE_STORE_DEPTH` | 把深度附件 `storeOp=DONT_CARE` 改成 `STORE`（本游戏必须，否则回读全 0） |
| `SHM` | 启用共享内存连续桥（add-on 侧读深度） |
| `CAPTURE` | 手工触发一次性抓取：连抓最多 8 张不同的深度图（只抓 `storeOp=STORE` 且 `draws≥50` 的 pass），抓完自动删除 |
| `CAPTURE_FORCE` | 诊断用：下一次深度 pass 立即抓，不看 storeOp/draws |
| `DEPTH_SIZE` | 内容形如 `1920x1080`；只接受该尺寸的深度图 |
| `PAUSE` / `NO_PUBLISH` / `NO_UPLOAD` | A/B 性能分段开关（层停抓 / 只拷贝不发布 / add-on 停上传） |
| `COPY_DIRECT` / `COPY_ROWS` / `CAPTURE_EVERY` / `DRAWS_MIN` | 回读路径与节流调优（见源码注释） |

输出：日志 `<SHIM_BASE_DIR>\vk_shim.log`（UTF-8，PowerShell 里用 `-Encoding UTF8` 读）；
一次性抓取的深度图 `<SHIM_BASE_DIR>\depth_*_<w>x<h>_img<id>.png`；候选清单 `<SHIM_BASE_DIR>\candidates.txt`。

## 3. 构建 / 注册 / 注销

```powershell
# 编译（默认从当前目录推导 _stage\vulkan-headers\... 与 _stage\msys64\...）
powershell -ExecutionPolicy Bypass -File .\build.ps1

# 指定工作区 / 头文件 / 运行目录
powershell -ExecutionPolicy Bypass -File .\build.ps1 `
    -Root 'D:\path\to\workspace' `
    -VulkanInclude 'D:\path\to\workspace\_stage\vulkan-headers\Vulkan-Headers-main\include' `
    -BaseDir 'D:\path\to\shimdir'

# 顺带编译自检客户端 build\test_client.exe
powershell -ExecutionPolicy Bypass -File .\build.ps1 -BuildTestClient

# 注册到 HKLM\SOFTWARE\Khronos\Vulkan\ImplicitLayers（提权 loader 唯一认的位置，需管理员）
powershell -ExecutionPolicy Bypass -File .\register.ps1
# 用现成 DLL（自动生成 manifest）
powershell -ExecutionPolicy Bypass -File .\register.ps1 -DllPath 'D:\path\to\shimdir\vk_depth_shim.dll'

# 注销（保留 DLL/manifest/日志）
powershell -ExecutionPolicy Bypass -File .\unregister.ps1
```

构建脚本参数/环境变量：

| 参数 | 环境变量 | 默认 |
|---|---|---|
| `-Root` | `DLSS5_WORKSPACE` | 当前目录 |
| `-BaseDir` | `DLSS5_SHIM_DIR` | `C:\DLSS5DepthShim`（编译期宏 `SHIM_BASE_DIR`） |
| `-VulkanInclude` | `VULKAN_HEADERS_INCLUDE` | `<Root>\_stage\vulkan-headers\Vulkan-Headers-main\include` |
| `-MSys` | `MSYS_MINGW64` | `<Root>\_stage\msys64\msys64\mingw64` |
| `-TmpDir` | `DLSS5_TMP_DIR` | `<Root>\_stage\tmp` |

> 实现说明：源码用 `#ifndef SHIM_BASE_DIR` 给出安全默认值；`build.ps1` 在 `build\shim_config.h`
> 里按 `-BaseDir` 生成宏，并通过 `-include` 注入（Windows PowerShell 5.1 调原生 exe 会吞掉
> `-DNAME="..."` 里的双引号，直接 `-D` 不可靠）。`build\` 是构建产物目录，不提交。

要点：
- 注册/换 DLL 后**必须重启 MuMu 进程**（层只在进程启动时加载）：
  `MuMuManager.exe control -v 1 restart`。
- 层名 `VK_LAYER_renderdoc_depth_shim_m0` 故意含 `renderdoc`（MuMu 给子进程设
  `VK_LOADER_LAYERS_ALLOW=*renderdoc*`；提权时被忽略，非提权场景兜底）。
- manifest `api_version` 固定 `1.3.268`，必须带 `disable_environment`。

## 4. 自检客户端（不经 MuMu）

```powershell
.\build.ps1 -BuildTestClient
.\build\test_client.exe     # 输出 "== test client PASS ==" 即 hook 链正常
```
创建 instance→device→D32 深度图→带深度附件的 render pass→framebuffer→50 个 render pass→queue submit，
会触发一次捕获并写 `<SHIM_BASE_DIR>\depth_m1_1280x720_img1.png`（clear 到 1.0 的纯白图）。
**改层之后先跑它，再重启 MuMu**——层 bug 会弄崩模拟器。

## 5. 已知事实（2026-12-05 实测，供复现参考）

- loader：`C:\Windows\SYSTEM32\vulkan-1.dll`，`loaderMaxApi=1.4.357`；提权进程忽略 `VK_LOADER_LAYERS_*`。
- `MuMuVMMHeadless.exe` 里 2 个逻辑设备：devId=1（`app="MuMu"`，external memory/semaphore win32）；
  devId=2（`app="Unity"`，`create_renderpass2`/`fragment_shading_rate`/`timeline_semaphore`/`swapchain`
  扩展但 0 swapchain）。
- **场景深度**：devId=2、`D24_UNORM_S8_UINT 1632×920`（0.85 渲染缩放），samples=1、reversed-Z
  （值域 0..0.052）、**Y 翻转**。
- 1920×1080 的 D24 深度图不是场景深度（pass 无 draw、回读全 0）；`4096×2048 D16` 是阴影图。
- 渲染全走 `vkCreateRenderPass2KHR`，无动态渲染、无次级命令缓冲。
- **崩溃坑**：`vkCmdCopyImageToBuffer` 的区域必须 ≤ staging 大小；候选图可能比预期大
  （4096×2048），staging 必须按实际尺寸扩容。
- 共享内存槽容量上限 1920×1080×4 ×2；分辨率再高（如 resolutionScale 1.3）需要同步调大
  `vk_layer.c` 的槽大小和 add-on 的 `kSlotMax`。

## 6. 文件

| 文件 | 说明 |
|---|---|
| `vk_layer.c` | 层实现（链式转发 + 日志 + 深度捕获 + 共享内存发布 + 极简 PNG 写出） |
| `vk_depth_shim.def` | 导出表（三个未修饰名） |
| `manifest.template.json` | manifest 模板，`build.ps1` 把 `__DLL_PATH__` 换成绝对路径 |
| `build.ps1` | 编译 + 生成 manifest + 生成 `shim_config.h` + 建 `ENABLE` |
| `register.ps1` / `unregister.ps1` | HKLM 注册/注销（注册前备份现有值） |
| `test_client.c` | 受控自检客户端 |
| `build/` | 构建输出（`vk_depth_shim.dll`、`vk_depth_shim.json`、`shim_config.h`、日志），不提交 |
