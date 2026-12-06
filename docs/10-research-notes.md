# 10 · 社区调研摘要（宿主 Vulkan 深度捕获）

> 完整调研保存在本地 `<workspace>/docs/RESEARCH_host-vulkan-depth.md`（约 84KB，含逐条来源与原文摘录，**不公开**）。本篇只保留**结论 + 关键链接**，供外部读者核对方向。

## 0. 一句话结论

调研未发现任何现成开源项目/文章实现「安卓模拟器宿主 Vulkan 深度 → ReShade/Feeder」，本项目处在空白区；但其中每个子机制都有官方/生产级先例可参考，因此方案可行但需自研。

## 1. 问题→结论速查（Q1–Q10）

| # | 问题 | 结论 | 对本项目的影响 |
|---|---|---|---|
| Q1 | 模拟器「离屏渲染→呈现分离」的级联捕获先例？ | **有**：AOSP gfxstream 的 `RenderDocWithMultipleVkInstances` 按 VkInstance 级联 Start/EndFrameCapture；但 RenderDoc 上游明确拒绝「同 VkInstance 多逻辑设备」（issue #2974 + 代码硬限制），不能依赖 RenderDoc 取深度 | 否决 RenderDoc 路线；参考其「级联/全局设备表」工程模式 |
| Q2 | MuMu/gfxstream 的 Vulkan 架构？ | guest Vulkan 命令经 ring buffer 送到宿主解码器，宿主独立 Vulkan 设备；guest 呈现由宿主合成器（MuMu：GLES/ANGLE→D3D11）完成 | 解释并确认「层要抓哪台设备」 |
| Q3 | 提权进程如何注册隐式层？ | 提权进程只读 HKLM 隐式层，HKCU 不扫、`VK_*_LAYER_PATH` 环境变量忽略；manifest 必须带 `disable_environment`；HKLM 值名=manifest 绝对路径、数据 DWORD 0 | 采用（唯一可行注册方式；实测生效） |
| Q4 | Vulkan 深度附件能否回读？ | 可以，但有硬限制：源必须带 `TRANSFER_SRC`、`sampleCount==1`、layout 限 TRANSFER_SRC_OPTIMAL/GENERAL、depth bufferOffset 4 对齐；MSAA 深度不能 copy，`vkCmdResolveImage` 不支持深度 | 本项目目标恰好 samples=1；需自己做 layout 跟踪与候选选择 |
| Q5 | D3D11↔Vulkan 共享纹理/内存？ | `D3D11_TEXTURE_BIT` = NT handle（`IDXGIResource1::CreateSharedHandle`）；方向只能 D3D11/D3D12 创建 → Vulkan 导入；D3D11 无 fence 可导出，需 D3D12 共享 fence ↔ timeline semaphore | 零拷贝路线（M4 未做）的理论依据；当前实现用 CPU 中转 |
| Q6 | ReShade add-on 能否覆写 `DEPTH`？ | 官方机制 `effect_runtime::update_texture_bindings("DEPTH", srv, srv)`；内置 Generic Depth add-on 即范例，可用 `[ADDON] DisabledAddons=Generic Depth` 停用 | 本项目 add-on 的标准做法（已实测） |
| Q7 | Feeder 的深度约定？ | Feeder 读 ReShade `DEPTH` 的**原始硬件深度**（R32F），按 `RESHADE_DEPTH_INPUT_IS_REVERSED` 等做方向修正；MSAA 会让 Generic Depth 选错/选不到 | 我们的输出必须 R32F + 方向对齐（层内 Y 翻转 + `reversed=1`） |
| Q8 | 稳定性/反作弊风险？ | guest 反作弊通常看不到宿主 Vulkan 层；但模拟器可被检测、FairGuard 明确检测 RenderDoc 抓帧、MuMuPlatformSDK 可在宿主跑 Windows 反作弊 | 单机低风险；联网/带 AC 的游戏不建议使用 |
| Q9 | 用 Vulkan NGX 兜底？ | Feeder 消费端是 D3D12-only NGX（`NVSDK_NGX_D3D12_*`），Vulkan NGX 无法接入其管线 | 否决（只属于替代整个 Feeder 的产品路线） |
| Q10 | 现成「模拟器 ReShade 拿深度」方案？ | **未找到**。公开先例只做到「把 ReShade/RenderDoc 注入模拟器并捕获上屏层」；有商业安装器承认 MuMu 里 ReShade 拿不到深度 | 确认自研必要性 |

## 2. 关键链接

- ReShade add-on API：`update_texture_bindings`（[reshade_api.hpp](https://github.com/crosire/reshade/blob/v6.8.0/include/reshade_api.hpp)）、Generic Depth 范例（[generic_depth_addon.cpp](https://github.com/crosire/reshade/blob/v6.8.0/examples/09-depth/generic_depth_addon.cpp)）。
- Vulkan 层：Loader 文档（[LoaderLayerInterface](https://github.com/KhronosGroup/Vulkan-Loader/blob/main/docs/LoaderLayerInterface.md)、[Elevated Privilege](https://github.com/KhronosGroup/Vulkan-Loader/blob/main/docs/LoaderInterfaceArchitecture.md#elevated-privilege-caveats)）；[`vkCmdCopyImageToBuffer`](https://docs.vulkan.org/refpages/latest/refpages/source/vkCmdCopyImageToBuffer.html)。
- 级联捕获参考：gfxstream [RenderDoc.h](https://github.com/google/gfxstream/blob/main/host/renderdoc/include/gfxstream/host/RenderDoc.h)；RenderDoc 限制 [issue #2974](https://github.com/baldurk/renderdoc/issues/2974)。
- 跨 API 共享：Feeder [PLAN-VULKAN.md](https://github.com/jlrouzies-fr/DLSS5-Feeder/blob/main/docs/PLAN-VULKAN.md)、[malstraem/vulkan-interop-directx](https://github.com/malstraem/vulkan-interop-directx)、[wgpu-hal](https://github.com/gfx-rs/wgpu)。
- Feeder 行为：`PLAN-VULKAN.md`、issue [#145](https://github.com/jlrouzies-fr/DLSS5-Feeder/issues/145)（MSAA/Generic Depth）、issue [#138](https://github.com/jlrouzies-fr/DLSS5-Feeder/issues/138)（模拟器 + host64）。
- 风险背景：MuMu 开发者适配手册（[TapTap](https://developer.taptap.cn/docs/pc-store/sim-intro/sim-tech-manual/)）、FairGuard 功能页、Promon App Threat Report Q3 2026（GPU debugger abuse）。

## 3. 调研中未能核实/提醒

- 中文社区「RenderDoc 多设备魔改」文章正文已本地归档，但原始 URL 缺失；引用时建议用 gfxstream 的公开实现。
- `renderdoc.net` 的「RenderDoc Pro」疑似营销站（非官方 renderdoc.org），**不可信、不要下载**。
- 各模拟器对 Vulkan 层的处理可能随版本变化；本项目结论以 MuMu 12 实测为准。
