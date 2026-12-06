# PLAN — 宿主 Vulkan 深度泵（A1）

> **发布副本说明**：本文是工作区原文的脱敏副本（2026-12-06），保留原文结构与结论。`<workspace>` = 原工作区根目录，`<MUMU_DIR>` = MuMu Hypervisor 目录，`<MUMU_ROOT>` = MuMu 安装根目录，`<USER>` = 已脱敏的 Windows 用户名。文中 `probe/`、`evidence/`、`_stage/`、`docs/` 是原工作区目录结构；发布仓库中对应实现位于 `src/`、`tools/`、`configs/`、`docs/`。

> 日期：2026-12-05。状态：设计完成、关键 API 已核实、未写代码。
> 上位文档：`HANDOFF.md`（§2 现状、§5 操作手册）。调研记录：`docs/RESEARCH_host-vulkan-depth.md`。

## 1. 目标与约束

**目标**：让 ReShade 的 D3D11 effect runtime 拿到 ExAstris 的**真场景深度**，从而让 DLSS5-Feeder 的 DLAA 契约成立（color + depth + MV → 真 DLSS/NGX → 写回）。

**约束**：
- 不改 ReShade 源码、不改 Feeder（宿主侧注入，与现有 ReShade 同风险类别）。
- ~~不碰 guest/游戏文件、不需要 root~~ → **2026-12-05 用户取消了这条约束**（见 [08-future-directions.md](../08-future-directions.md) §5）；本方案本身仍不需要 root。
- 不使用假深度/单目估计（用户规则）。
- 可逆：层可通过 HKLM 注销，add-on 可通过删 `.addon64` 移除。

**为什么不是旧的三条路**：那三条都在「让 ReShade 自己的深度检测看见深度」；本方案是「把真深度直接送到 ReShade 的 `DEPTH` 绑定上」，绕开 `Skipping device ... VK_KHR_swapchain`（`_stage/reshade-src/reshade-6.8.0/source/vulkan/vulkan_hooks_device.cpp:288-295`）这个结构性障碍。

## 2. 已确认机制（证据索引）

| 事实 | 证据 |
|---|---|
| D3D11 层没有游戏（draw=0、深度全 0） | `evidence/gate1-probe/PROBE_RESULTS.md` |
| 游戏 3D 在宿主 Vulkan「渲染设备」上（无 swapchain） | 同上 §3.7；`evidence/gate1-probe/VULKAN_GLES_ROUTES.md` §1.3 |
| ReShade 的 `DEPTH` 语义绑定可由 add-on 覆盖 | `include/reshade_api.hpp:523`；`examples/09-depth/generic_depth_addon.cpp:476-480` |
| Generic Depth 是内置 add-on，可禁用 | `source/addon_manager.cpp:161-175`；`ReShade.ini [ADDON] DisabledAddons` |
| add-on 可创建/导入共享资源（`MISC_SHARED`/`MISC_SHARED_NTHANDLE`） | `source/d3d11/d3d11_impl_device.cpp:238-263`、`:212-236`；`d3d11_impl_type_convert.cpp:189-195` |
| Feeder 的深度来自 ReShade 的 `DEPTH` 绑定（`ReShade.fxh:75` `texture DepthBufferTex : DEPTH`） | 二进制字符串 `depth source: Generic Depth gives the shader a %ux%u buffer...`、`DepthBufferTex`、`RESHADE_DEPTH_INPUT_IS_REVERSED` |
| 同进程内同时有 D3D11(ReShade) 与 Vulkan(游戏/解码器) | `MuMuVMMHeadless.exe` 模块表：`dxgi.dll`(ReShade)、`libRenderer/libGLESv2`、`vulkan-1.dll`(System32)、`nvoglv64.dll` |
| 提权进程 Vulkan loader 只读 HKLM | `VK_LOADER_DEBUG=all` 原话；`probe/vklayer_probe.c` 对照实验 |
| MuMu 自身使用 Vulkan↔GL 外部内存/信号量互操作 | `libRenderer.dll` 字符串：`vkGetMemoryWin32Handle`/`glImportMemoryWin32`/`EGL_ANGLE_`/`vkImportSemaphore` |

## 3. 架构与数据流

```
游戏 3D（guest）→ 宿主 Vulkan 解码器（渲染设备，离屏）
        │  [我们的隐式层]
        ▼
  ① 跟踪渲染通道深度附件（format/extent/samples/draws/layout）
  ② 每帧在 vkQueueSubmit 末尾追加 copy：深度 → staging buffer
  ③ fence 后 map → 写入命名共享内存（Local\DLSS5DepthShim）
        │
        ▼
  ReShade add-on（D3D11 runtime，同一进程）
  ④ 读共享内存 → device->update_texture_region 上传 R32_FLOAT 纹理
  ⑤ device->create_resource_view 建 SRV
  ⑥ 每帧 reshade_begin_effects：runtime->update_texture_bindings("DEPTH", srv, srv)
        │
        ▼
  ReShade 着色器 / DLSS5_Feed.fx → Feeder → NGX
```

M4 优化：把 ③④ 换成 GPU 共享纹理。方向固定为 **D3D11/D3D12 创建共享资源 → Vulkan 导入**（ReShade add-on 用 `shared|shared_nt_handle` 创建 → `IDXGIResource1::CreateSharedHandle` 导出 NT 句柄 → Vulkan `VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT` 导入；反向不成立），消除每帧 8 MB CPU 回读。同步不能靠 keyed mutex：先 CPU 双缓冲，后续用 D3D12 共享 fence ↔ Vulkan timeline semaphore。

**帧时序**：Vulkan 帧 N 的深度在 ANGLE 合成彩色帧 N 之前准备好；D3D11 present 时读到的是最近一帧深度。允许 1 帧延迟（先用双缓冲/帧号，不做跨 API 硬同步；必要时再加 D3D11.4 shared fence / Vulkan timeline semaphore）。

## 4. 实现分解

### 4.1 Vulkan 隐式层 `probe/vk_depth_shim/`
| 文件 | 职责 |
|---|---|
| `vk_layer.c` | 导出 `vkNegotiateLoaderLayerInterfaceVersion`/`vkGetInstanceProcAddr`/`vkGetDeviceProcAddr`；链式转发（`VkLayerInstanceCreateInfo`/`VK_LAYER_LINK_INFO`）；feature 开关（存在 `_stage\shim\ENABLE` 才激活） |
| `track.c` | 设备/队列族记录；`vkCreateImage`（给深度格式 OR 上 `TRANSFER_SRC`，必要时 `SAMPLED`）；`vkCreateRenderPass`/`vkCmdBeginRenderPass`/`vkCmdEndRenderPass`/`vkCmdBeginRendering` 记录深度附件；draw 计数；每个 image 的 layout 跟踪（barrier + render pass initial/final layout） |
| `capture.c` | 每 `vkQueueSubmit` 追加自己的 cmd buffer：barrier→`vkCmdCopyImageToBuffer`→barrier；自建 command pool/buffer、staging buffer；fence 轮询/map |
| `shm.c` | 命名共享内存 `Local\DLSS5DepthShim`（布局见 §6）；双缓冲 + 帧号 + dims/format/flags |
| `manifest.json` | 隐式层清单；`library_path` 指向构建 DLL；层名含 `renderdoc` 以兼容 MuMu 的 `VK_LOADER_LAYERS_ALLOW=*renderdoc*` |
| `build.ps1` | mingw `cc.exe` 编译；`$env:TEMP` 先指向 `_stage\tmp` |

依赖：`vulkan/vulkan.h` + `vulkan/vk_layer.h`（Vulkan-Headers，见 HANDOFF §5 获取方式）。不链接 loader（全部用链式函数指针）。

参考实现：公开仓库 `jlrouzies-fr/DLSS5-Feeder` 的 `layer/feed_vk_layer.cpp`（13 KB 最小层骨架：GIPA/GDPA 链、`.def` 导出、manifest 样例、build/run bat）可作 M0 结构参考；同仓 `docs/PLAN-VULKAN.md` 有 D3D12↔Vulkan 跨 API 传输设计。**license 为 NOASSERTION，仅参考、不直接复制代码。**

### 4.2 ReShade add-on `probe/reshade_depth_bridge/`
| 文件 | 职责 |
|---|---|
| `addon.cpp` | `ReShadeGetAddonApiVersion`/`ReShadeRegisterAddon` 等导出；`init_device` 存 device；`init_effect_runtime`/`reshade_begin_effects` 每帧：确保纹理存在（按共享内存 dims 建 `R32_FLOAT`，usage=shader_resource）→ `update_texture_region` 上传 → `update_texture_bindings("DEPTH", srv, srv)` |
| `build.ps1` | mingw g++ 编译为 `.addon64`（PE DLL，扩展名改为 `.addon64`）；include 路径指向 `_stage\reshade-src\reshade-6.8.0\include` |

部署：`build\depth_bridge.addon64` 复制到 Hypervisor 目录；`ReShade.ini` 设 `[ADDON] DisabledAddons=Generic Depth`（避免内置 add-on 覆盖绑定）。

### 4.3 目录与调试产物
- 层日志：`_stage\shim\vk_shim.log`
- 深度 dump：`_stage\shim\depth_<frame>.png|pfm` + `candidates.txt`
- add-on 日志：`_stage\shim\depth_bridge.log`
- M0 开关：无 `_stage\shim\ENABLE` 时层只做透传（零风险）；M0 阶段先只开日志。

## 5. 里程碑（每步有验收/止损）

| 里程碑 | 交付 | 验收 | 预估 |
|---|---|---|---|
| M0 ✅ | 最小层 + HKLM 注册 | `_stage\shim\vk_shim.log` 出现 `vkCreateInstance`/`vkCreateDevice`、物理设备名、设备数；MuMu 不崩 | 1–3 h（**已完成 2026-12-05**，见 `../evidence/m0/M0_RESULTS.md`） |
| M1 ✅ | 跟踪 + 一次性深度 dump | `depth_*.png` 可见人物/地形层次；`candidates.txt` 列出深度候选（格式/尺寸/samples/draw 数） | 1–2 d（**已完成 2026-12-05**，见 `../evidence/m1/M1_RESULTS.md`） |
| M2 ✅ | 共享内存桥 + add-on 覆盖 DEPTH | DisplayDepth 出真深度；`dlss5-feed.log` 的 Depth probe `variance > 0` | 2–3 d（**已完成 2026-12-05**，见 `../evidence/m2/M2_RESULTS.md`；probe 实测 7.8e-05 且逐帧变化） |
| M3 | Feeder 端到端 + 约定调参 | DLAA 生效、无鬼影；人工审美通过 | 1–2 d（**性能部分已完成 2026-12-05：全链路 47–48 fps = 基线**，见 `../evidence/m3/M3_PERF.md`；剩画质人工验收） |
| M4 | 零拷贝（可选） | 60 fps 不掉帧 | 1–2 d（**M3 已达成"不掉帧"，此项降级为可选**） |

**止损门 = M1**：若游戏 3D 设备上没有任何深度附件/全部是 2D 目标，则 A1 不成立，按用户规则终止。

## 6. 共享内存协议（草案）

```c
#define DLSS5_DEPTH_SHM_NAME "Local\\DLSS5DepthShim"
struct ShmHeader {
    volatile uint32_t frame;      // 每次写入递增
    uint32_t width, height;
    uint32_t format;              // 0=D32,1=D24,2=D16,3=R32F
    uint32_t inverted;            // 1 = 原始值需 1-x 才是常规深度
    uint32_t bytes;               // 单帧像素字节数
    uint32_t slot;                // 当前可读槽 0/1
    uint32_t ready;               // 1=有数据
};
// 其后紧接两块 slot 缓冲（每块 width*height*4）
```
写入方（层）与读取方（add-on）都用 `CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, ...)`；add-on 用 `frame` 变化判断新帧；不做跨进程句柄传递（同进程）。

## 7. 风险与对策

| 风险 | 影响 | 对策 |
|---|---|---|
| dx 模式下层不被加载 | 全线阻断 | M0 先验证；HKLM 注册 + 层名含 `renderdoc`；备用：`vulkan-1.dll` 代理 DLL（Hypervisor 目录） |
| layout 跟踪错误 | 验证层报错/崩溃 | 先只读 + 每 N 帧 copy 一次；用 `GENERAL` 作为最保守中间态也不可行时，回退到"只在 render pass 结束时刻 copy"策略 |
| 深度附件选错（shadow map） | 喂错深度 | 用尺寸≈backbuffer、draw 数最多、最后使用优先的启发式；M1 的 `candidates.txt` 人工确认 |
| 深度格式/约定不符 | Feeder 输出异常 | `RESHADE_DEPTH_INPUT_IS_REVERSED`、`dlss5-feed.cfg depth_inverted` 调参；Feeder 日志有 `depth is FLAT` 等诊断 |
| MSAA 深度 | 无法直接 copy | `vkCmdCopyImageToBuffer` 禁止多采样源、`vkCmdResolveImage` 不支持深度；Feeder issue #145 同坑。先探测本游戏是否 MSAA（大概率否），若是则优先设法关 MSAA |
| 崩溃/锁死模拟器 | 打乱现场 | 开关化（ENABLE 文件）、先只读、崩溃即注销层；测试前记录 HKLM 现有值 |
| CPU 回读性能 | 帧率下降 | M4 换共享纹理；或降低回读频率（隔帧） |
| 抗检测 | 封号风险 | 宿主侧注入，guest 反作弊不可见；不修改 MuMu/游戏文件；层名/文件名中性化 |

## 8. 关键不确定点（M0/M1 必须回答）

1. dx 模式下游戏渲染设备的 Vulkan 实例/设备是否被我们的隐式层捕获（还是用了别的 loader 路径）？
2. 渲染设备的深度附件是否真的存在（vs 只有 color）？尺寸/格式/samples 是多少？
3. 渲染设备上是否每帧都有可识别的"帧边界"（`vkQueueSubmit` 频率/信号量语义），还是需要更聪明的启发式？
4. 深度值与 Feeder 期望的 reversed 约定是否一致（M2 实测）。
5. D3D11 侧 add-on 上传/绑定是否能被 ReShade 6.8 的 `update_texture_bindings` 正确解析（M2 实测）。

## 9. 兜底方案（若 A1 卡死）

1. **渲染设备假 swapchain**：层给渲染设备注入 `VK_KHR_swapchain` + 创建隐藏窗口真 swapchain，让 ReShade Vulkan runtime 接管该设备（需切 MuMu Vulkan 模式，会触发 Feeder Vulkan 互操作崩溃史，风险高）。
2. **自研 Vulkan DLSS 注入器**：层里直接 capture color+depth、自己调 NGX Vulkan —— **调研已否决**（Feeder 的 DLSS5 消费端是 D3D12-only NGX，Vulkan NGX 无法把结果喂进 add-on；仅当彻底放弃 Feeder 才考虑），且 MV 估计也要自己写。
3. **换模拟器/换 MuMu 版本**：赌渲染栈差异（成本低、把握低）。

## 10. 参考

- 本地 ReShade 6.8 源码：`_stage/reshade-src/reshade-6.8.0/`
- 外部佐证文章：`docs/refs/2026-12-05_renderedoc-multidevice_article.txt`
- 社区调研（完整版）：`docs/RESEARCH_host-vulkan-depth.md`

## 11. 社区调研要点（2026-12-05）

> 完整版见 `docs/RESEARCH_host-vulkan-depth.md`（Q1–Q10、34 条外链、坑清单）。

- **A1 属首创**：未发现任何"安卓模拟器宿主 Vulkan 深度 → ReShade/Feeder"的公开项目或文章；商业安装器同样只做到"能注入、无深度"。
- **可参考思路**：gfxstream 生产代码 `RenderDocWithMultipleVkInstances` 按 VkInstance 级联 `Start/EndFrameCapture`，说明"多设备一起抓"可行；但 RenderDoc 上游拒绝同 VkInstance 多逻辑设备（issue #2974），**不要依赖 RenderDoc 取深度**，自研层是正路。
- **ReShade 侧官方范例**：内置 Generic Depth 就是 `update_texture_bindings("DEPTH", srv, srv)`；`[ADDON] DisabledAddons=Generic Depth` 可禁用内置 add-on，避免抢绑定。
- **跨 API 方向唯一**：D3D11/D3D12 创建 → Vulkan 导入（`D3D11_TEXTURE_BIT` = `IDXGIResource1::CreateSharedHandle` 的 NT 句柄）；反向不存在；keyed mutex 不能跨 API 同步。Feeder 自己的 `docs/PLAN-VULKAN.md` 已验证"私有 D3D12 + 共享纹理/fence + timeline semaphore"路线。
- **硬约束**：MSAA 深度不能 `vkCmdCopyImageToBuffer`（禁止多采样源）、`vkCmdResolveImage` 不支持深度；D24/D16 需 GPU 转换；深度图可能没有 `TRANSFER_SRC` usage（在 `vkCreateImage` 追加）；帧边界可用 Generic Depth 的"clear 前拷贝"启发式。
- **风险分层**：guest 反作弊看不到宿主 Vulkan 层（OS 边界）；但 MuMuPlatformSDK `callHost` 允许游戏接入 Windows 反作弊，FairGuard 类会检测模拟器/抓帧 → 单机 ExAstris 风险低，联网游戏不建议。
- **Feeder 仓库公开**：`jlrouzies-fr/DLSS5-Feeder`（1206 stars，2026-11 更新）含 `layer/` 最小 Vulkan 层骨架（`feed_vk_layer.cpp` 13 KB + `.def` + manifest + build bat）与 `docs/PLAN-VULKAN.md`，可作 M0 结构参考；**license 为 NOASSERTION，仅参考不要直接复制代码**。

## 12. M0 实测校准（2026-12-05，修正 §8 的五个不确定点）

> 完整证据：`../evidence/m0/M0_RESULTS.md`。层：`../probe/vk_depth_shim/`。

1. **§8-1 层是否捕获渲染设备 → 是。** 提权 `MuMuVMMHeadless.exe` 加载了 HKLM 注册的隐式层（3 次启动可复现）。MuMu 设的 `VK_LOADER_LAYERS_ALLOW=*renderdoc*` / `VK_LOADER_LAYERS_DISABLE=~implicit~` 被 loader 忽略（提权）。loader 为 System32 `vulkan-1.dll`，`loaderMaxApi=1.4.357`。
2. **§8-2 深度附件是否存在 → 存在，且比预期好。** 进程内 2 个逻辑设备：devId=1 `app="MuMu"`（external memory/semaphore win32，无 swapchain）与 devId=2 `app="Unity"`（renderpass2 + fragment_shading_rate + timeline_semaphore + swapchain 扩展，但 **0 次 swapchain 创建**）。**全部深度资源在 devId=2**：3×`D24_UNORM_S8_UINT` 1920×1080 + 1632×920×2 + 816×460 + D16 204×116/1×1，**全部 samples=1**，1920×1080 三张**自带 `TRANSFER_SRC`**。→ MSAA 硬约束不存在；补 usage 的步骤可省。
3. **§8-3 帧边界 → 无 present 可用。** DirectX 模式下 0 次 `vkCreateSwapchainKHR` / `vkQueuePresentKHR`；起游戏 40 s 内 `vkQueueSubmit` 6000+ 次（~150/s）。M1 必须用「renderpass 深度 clear/结束」或 submit 计数做帧边界。
4. **§8-4 深度约定 → 仍未测（M2）。** 但已知格式是 D24（不是 D32），M2 的桥必须做 GPU 侧 D24→R32F 归一化。
5. **§8-5 ReShade 侧绑定 → 仍未测（M2）。**

其他校准：
- **`vkCreateRenderPass`(v1) 调用数为 0**，全部是 `vkCreateRenderPass2KHR` → M1 跟踪点改成 v2/KHR（层已加 hook）。
- 深度 renderpass 的 `initialLayout = finalLayout = DEPTH_STENCIL_ATTACHMENT_OPTIMAL`，load/store 覆盖 `DONT_CARE/DONT_CARE`～`CLEAR/STORE`；1920×1080 的 6 个 framebuffer 复用同一个 renderpass → layout 跟踪必须按「每个 image 当前 layout」做，不能假设 renderpass 后就回 UNDEFINED。
- **M4 风险升级**：深度所在 devId=2 **未启用** `VK_KHR_external_memory_win32`（只有 devId=1 有）。零拷贝路线需要在 `vkCreateDevice` 里替应用追加该扩展（可行但需实测），否则维持 M2 的 CPU 共享内存方案。
- 层名带 `renderdoc` 已足够（MuMu 的 ALLOW 过滤器）；DLL 放 `<workspace>\...` 也能被提权进程加载，无需挪 ProgramData。

## 13. M1 实测校准（2026-12-05，深度已抓到并人工确认）

> 证据：`../evidence/m1/M1_RESULTS.md`（含游戏内截图 + 深度图）。层：`../probe/vk_depth_shim/`（110,828 B）。

1. **场景深度 = `D24_UNORM_S8_UINT 1632×920`**（1920×1080 × 0.85 渲染缩放），`samples=1`，usage 含 `TRANSFER_SRC|SAMPLED|DEPTH_STENCIL_ATT|INPUT_ATT`，在 devId=2（app="Unity"）。**不是 1920×1080**；1080p 的那几张 D24 回读全 0（UI/后处理用）。
2. **必须改写 `storeOp`**：游戏所有深度 pass 原始 `DONT_CARE`，不改写则回读全 0（规范上内容未定义）。层用 `_stage\shim\FORCE_STORE_DEPTH` 把深度附件改成 `STORE`，实测有效。
3. **深度约定 = reversed-Z（far=∞）**：UNORM 值域 `0..0.0521`，近大远小（角色≈0.05、岩壁≈0.01、天空=0），与 `depth≈near/z` 一致 → 转 R32F 后 Feeder 的 `RESHADE_DEPTH_INPUT_IS_REVERSED=1` 方向应匹配（M2 实测）。
4. **Y 翻转**：Unity/Vulkan 的深度图上下颠倒；M2 需要 `RESHADE_DEPTH_INPUT_IS_UPSIDE_DOWN` 或在 add-on 里翻转。
5. **渲染方式**：全 `vkCreateRenderPass2KHR`；无 `vkCmdBeginRendering`、无 `vkCmdExecuteCommands` → 只要跟 renderpass 即可。
6. **尺寸差**：color 1920×1080 vs depth 1632×920 → M2 喂 Feeder 前必须上采样（推荐 GPU blit 到 1920×1080 的 R32F）。
7. **性能**：M1 的 `vkQueueWaitIdle` 只用于一次性 dump；M2 要改成双 staging + 延迟一帧读，不能每帧等待。
8. **选图启发式（已实现）**：`samples=1` + `TRANSFER_SRC` + `draws≥50` + 尺寸≥1024×600；4096×2048 的 D16 是阴影图，必须排除。

## 14. M2 实测校准（2026-12-05，桥已端到端打通）

> 证据：`../evidence/m2/M2_RESULTS.md`（+ 直接 dump 的 `M2_shm_depth_live*.png`）。部署：层 111,998 B / add-on 283,696 B。

1. **协议落地与 §6 草案的差异**：header 仍是 4 KB，但字段定为 `{frame, ready, slot, width, height, format(=1 表示 R32F), reversed, flip_y, bytes, reserved[6]}`；**层内做 Y 翻转并把 `flip_y` 置 0**，add-on 不再翻。槽容量按 1920×1080×4 ×2 = 16,592,896 B（1632×920 数据只占前 6,005,760 B）。
2. **add-on 必须用 effect runtime 自己的 device**：进程里 `init_device` 会出现两个（api=45056 D3D11、api=49152 D3D12=RenoDX 私有设备）；用后者 `create_resource` 会失败/绑不上，`update_texture_region` 也必须走前者。
3. **覆盖 `DEPTH` 的两步缺一不可**：`update_texture_bindings("DEPTH", srv, srv)` + 把注解 `source="bufready_depth"` 的 uniform 置 true；否则 Feeder 侧 `bufready_depth` 仍为 0。
4. **必须关掉内建 Generic Depth**（`ReShade.ini [ADDON] DisabledAddons=Generic Depth`），否则它会用自己的（空的）深度覆盖绑定。
5. **Feeder 已吃到真深度**：`Depth probe` 从 `variance 0` 变为 7.8e-05 且逐帧变化；值域 0.0026–0.028（reversed-Z 的 UNORM 区间）→ **暂不需要 1-x / 上采样到 1920×1080**，Feeder 自己按 UV 采样 1632×920 纹理即可。
6. **每帧回读节奏**：`vkQueueSubmit` 计数当帧号，`g_captured_seq == g_frame_seq` 保证每帧只抓一次；fence 轮询（`vkGetFenceStatus`）在 submit 之后推进，无 `vkQueueWaitIdle`；实测 28.5 次/秒。
7. **性能待定**：场景稳态 26.4–27.6 fps vs 标题页 49 fps，`stalls` 89–136/600；已备 `PAUSE`（层停抓）/`NO_UPLOAD`（add-on 停上传）两个**运行中生效**的开关做三段 A/B（需先部署 `_stage\tmp\vk_m3.dll` + `depth_bridge_m3.addon64` 并重启 MuMu）。若层侧 CPU 成本高，候选优化：隔帧抓、工作线程双 staging、降采样发布、M4 零拷贝。
8. **已知 bug 已修未部署**：`g_shm_publish_count` 双自增（header frame 每次发布 +2、统计日志不触发）；日志每帧一行（层 1/帧、add-on 1/帧）已改节流。

## 15. M3 实测校准（2026-12-05 12:12，性能打通）

> 证据：`../evidence/m3/M3_PERF.md`。层：`../probe/vk_depth_shim/`（164,389 B 在跑，164,423 B 已编好待部署）。

1. **四段 A/B（每段 40 s）**：基线（`PAUSE`+`NO_UPLOAD`）47.9–48.4 fps；只 copy（`NO_PUBLISH`）25.1；copy+发布 25.1；全链路 24.3–24.7 → **copy 一项 ≈19 ms/帧**。
2. **根因 A：staging 落在非缓存（WC）内存** → CPU 读 6 MB 翻转 24.7 ms/帧。改挑 `HOST_CACHED`（非 coherent 时 `vkInvalidateMappedMemoryRanges`）后 **0.67–0.79 ms/帧**。
3. **根因 B：gfxstream 的 image→host-visible buffer 是逐像素慢回读**（开销与字节数成正比：6 MB→23.7 fps，6 KB→48.3 fps）。改「image→`DEVICE_LOCAL` buffer→host staging」两段拷贝（`COPY_VIA_DEVICE`，**默认开**）→ **47.1–48.2 fps**，深度内容不变。
4. **结论：桥的稳态开销 ≈ 0–1 ms/帧**，已达到 M4 的"60fps 不掉帧"目标量级；**M4 零拷贝从"必须"降级为"可选"**。
5. **选图**：`DEPTH_SIZE=1632x920` + draws≥16 覆盖过场（102–112 draws）；新增"发布全平 → 剔除候选"自愈，避免同尺寸空 pass 占位。
6. **约定**：header `reversed=1`（近=大）、`flip_y=0`（层已翻）；Feeder Depth probe 实测 0.0067–0.0186 非零方差，说明 DLSS 侧拿到的是合理 reversed-Z。
7. **遗留**：MV probe 0 是挂机不动所致；画质验收仍只能人判。
8. **窗口尺寸 = 成本（与桥无关）**：ReShade 效果按交换链尺寸跑，MuMu 交换链 = 窗口客户区。实测 `1950×1098`→Feeder GPU 15.7 ms/47 fps；`3381×1902`→45.7 ms/18.7 fps。**分辨率契约：模拟器渲染表面 = 游戏原生分辨率（1080p）**；4K 全屏在这套管线下不可行（除非自己 hook DXGI 把交换链钳到 1080p 交给 DWM 放大，ReShade add-on API 无此事件）。

## 16. Feeder 内部瓶颈实测（2026-12-05 13:08，详见 `PERF_dlss5_feed.md`）

1. 1080p 稳态：帧 21 ms / 47–48 fps，其中 **FX GPU 15.9–16.1 ms**、feed CPU 8–11 ms、层发布 0.75–0.82 ms。
2. **`MV_PROVIDER=5→0`（整段估计器编译掉）FX GPU 不降反升**（16.0→17.2 ms），帧率仅 +8%（→52 fps）→ **估计器不是瓶颈，满分辨率 pass 才是**。
3. 优化杠杆：分辨率契约（3–4×）≫ `MV_PIPELINE`/校验开关（待测）> NR 侧；**换真 MV 最多 +8%**，价值在画质不在性能。
4. 覆盖层在本进程不可用；实验通过 add-on 读 `MV_PROVIDER` 标记 → `set_preprocessor_definition` + `reload_effect_next_frame` 热切换。
5. **下一阶段（画质调参）**：计划见 [QUALITY_TUNING_PLAN.md](QUALITY_TUNING_PLAN.md)，改参数的手段见 [REMOTE_CONTROL.md](REMOTE_CONTROL.md)。
