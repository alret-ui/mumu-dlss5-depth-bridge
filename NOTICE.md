# NOTICE — 第三方组件、许可与分发边界

本项目（`mumu-dlss5-depth-bridge`）的**原创代码与文档**以 MIT 许可发布（见 `LICENSE`）。
仓库中**不包含**以下第三方组件的源码、二进制、模型或素材；它们由使用者自行从官方渠道获取，并受各自许可约束。

## 1. 运行时依赖（不随仓库分发）

| 组件 | 用途 | 许可/获取 | 备注 |
|---|---|---|---|
| **ReShade 6.8**（crosire） | 注入、effect runtime、add-on API | BSD-3-Clause（`reshade-src/LICENSE.md` 已确认）；[github.com/crosire/reshade](https://github.com/crosire/reshade) | 仓库只包含我们自己写的 add-on 源码；ReShade 本体（`dxgi.dll`）不随仓库分发 |
| **ReShade Shaders**（reshade-shaders） | `ReShade.fxh`、`DisplayDepth.fx` 等 | 各自许可，见原仓库 | 不随仓库分发 |
| **DLSS5-Feeder 2.0.0**（jlrouzies-fr） | Feeder 的 DLAA/NGX 消费管线、`DLSS5_Feed.fx`、host64 | 见 [github.com/jlrouzies-fr/DLSS5-Feeder](https://github.com/jlrouzies-fr/DLSS5-Feeder) 及其 README/许可 | 我们**未修改** Feeder 二进制；文档只描述其行为 |
| **RenoDX DLSS5 add-on v10.8.0** | NR/画质后处理 | 见 RenoDX 项目官方发布页 | 不随仓库分发 |
| **NVIDIA NGX/DLSS 运行时**（`nvngx_dlss.dll` 等） | DLAA/DLSS 推理 | NVIDIA 专有许可，需自行安装/更新 | **禁止**再分发；仓库不含模型/DLL |
| **MuMu 模拟器 12**（NetEase） | Android 模拟器（DirectX 模式） | 专有软件，官方渠道获取 | 不随仓库分发 |
| **ExAstris / 来自星尘**（Hypergryph） | 被测游戏（Unity） | 专有；游戏素材版权归开发者 | 仓库**不含**任何截图/录像/APK/资源 |
| **LumeniteFX** | 曾被评估为 MV 来源 | 见其官方仓库 | 未分发；最终未采用 |

## 2. 构建依赖（不随仓库分发）

| 组件 | 用途 | 许可 |
|---|---|---|
| **Vulkan-Headers**（Khronos） | 编译 Vulkan 隐式层 | Apache-2.0（[github.com/KhronosGroup/Vulkan-Headers](https://github.com/KhronosGroup/Vulkan-Headers)） |
| **ReShade add-on API 头文件** | 编译 `depth_bridge` add-on | BSD-3-Clause（ReShade 仓库 `include/`） |
| **MinGW-w64 / MSYS2** 或 MSVC | 编译器 | 各自许可；不随仓库分发 |
| **Python 3 + Pillow + NumPy**（部分工具） | dump shm/图像/指标 | PSF / HPND / BSD；仅作为运行环境依赖 |

## 3. 引用与致谢（研究与实现参考）

本项目在调研与实现中参考了以下公开资料/代码（**只引用，不复制**；详见 [docs/10-research-notes.md](docs/10-research-notes.md)）：

- ReShade `examples/09-depth/generic_depth_addon.cpp`：`update_texture_bindings("DEPTH", …)` 的官方范例。
- ReShade `include/reshade_api.hpp` / `reshade_api_device.hpp` / `runtime_api.cpp`：add-on API 与共享资源语义。
- Khronos Vulkan-Loader 文档：提权进程的隐式层发现（只读 HKLM）、`disable_environment`。
- gfxstream（Google）`RenderDoc.h`：多 VkInstance 级联捕获的工程模式。
- gfxreconstruct（LunarG）：深度 copy-to-buffer / staging 的参考实现。
- DLSS5-Feeder `docs/PLAN-VULKAN.md` 与 issue #145/#138：D3D11↔Vulkan 互操作方向、feeder 深度约定、模拟器场景经验。
- wgpu-hal、malstraem/vulkan-interop-directx：Vulkan 导入 D3D11 NT 共享句柄的示例。

## 4. 免责声明

本项目为**个人学习/研究记录**，与上述任何公司/项目无隶属或背书关系。所有商标归其所有者。
不包含、不提供任何规避技术保护措施或绕过反作弊的内容；将本技术用于在线游戏可能违反游戏服务条款，风险自负。
