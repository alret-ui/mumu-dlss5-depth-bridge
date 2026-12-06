# MuMu × DLSS5-Feeder 宿主 Vulkan 深度桥

> 在 MuMu 12（DirectX 模式）里，把 Android 游戏 `ExAstris` 的**真实 3D 场景深度**从宿主 Vulkan 渲染设备捕获出来，通过命名共享内存交给 ReShade add-on，覆盖 ReShade 的 `DEPTH` 语义绑定，让 **DLSS5-Feeder** 的 DLAA/NGX 管线拿到正确深度。
>
> 这是一个**个人研究项目**的技术复盘与源码归档：记录问题、失败路线、最终架构、性能数据、画质调优结果与后续方向。**不是**通用工具，也不包含任何游戏/模拟器/ReShade/Feeder/NVIDIA 的二进制或素材。

[![License: MIT](https://img.shields.io/badge/license-MIT-blue.svg)](LICENSE)

## 摘要（Abstract）

**本项目解决的核心问题**：在 MuMu 12（DirectX 模式）里，ReShade/DLSS5-Feeder 拿不到游戏的真实场景深度——因为游戏的 3D 渲染发生在**宿主 Vulkan 离屏渲染设备**上（无 swapchain），而 ReShade 位于 **D3D11 呈现层**（GLES→ANGLE→D3D11），两套图形栈在同一进程内但互不相通。本项目为这个「模拟器特有的双设备结构」给出了一条**不注入 guest、不改游戏、不改 ReShade/Feeder 二进制**的深度捕获通道：注册一个宿主 **Vulkan 隐式层**，从渲染设备上抓真深度 → 经命名共享内存 → 自研 **ReShade add-on** 覆盖 `DEPTH` 语义绑定，让 Feeder 的 DLAA/NGX 管线第一次在 MuMu 里拿到正确深度。

**基础方法**（约 3 步）：① HKLM 注册的 Vulkan 隐式层跟踪渲染通道与深度附件，对候选深度图做 `storeOp DONT_CARE→STORE` 改写并 `copy image→buffer`（先 device-local 线性缓冲、再 `HOST_CACHED` staging）回读；② 层把深度归一化成 R32F 写入 `Local\DLSS5DepthShim`（4KB header + 2 槽）；③ add-on 在 effect runtime 自己的 D3D11 device 上 `update_texture_bindings("DEPTH", …)`，Feeder 无需任何修改。

**亮点：为什么这是「适配 MuMu」而不是通用后处理**

- **抓住唯一可行的注入点**：MuMu 的 3D 在宿主 Vulkan 离屏设备（devId=2，`app="Unity"`），上屏走 D3D11；ReShade 自带的 Vulkan 层会跳过无 swapchain 的渲染设备，Generic Depth 永远拿不到深度。本项目改为「宿主 Vulkan 隐式层 + add-on 覆盖语义绑定」，绕开整个 `Skipping device ... VK_KHR_swapchain` 死结；层用 HKLM 注册，绕开提权 loader 忽略环境变量的限制。
- **真实深度，不是假深度/单目估计**：捕获到 `D24_UNORM_S8_UINT` 真场景深度（初始 1632×920，改游戏配置后 1920×1080），reversed-Z、Y 翻转；层内完成 D24→R32F，Feeder 深度探针从全 0 变为实时非零方差（首次 `variance 7.81e-05` 且逐帧变化）。
- **近零开销**：桥自身 **0.75–0.82 ms/帧**，全链路 **47–48 fps**，与无桥基线持平；期间修掉两个模拟器翻译层专属坑——gfxstream「图像→主机可见缓冲」逐像素慢回读（6 MB≈19 ms）与 WC 内存回读（CPU 读 6 MB≈24.7 ms）。
- **无侵入、可回滚**：不改 ReShade/Feeder/游戏/模拟器文件；层删掉 `ENABLE` 标记即退化为纯透传，add-on 删文件即移除，注册表层可一键注销。
- **额外发现（适配 MuMu 的配置层）**：游戏 `GraphicOptionSaveSetting` 的 `resolutionScale` 1.0→1.18 可把 3D 内部渲染从 1632×920 提到 **1920×1080（+38% 像素）**，帧率基本不变——这是比继续调 NR 更有效的清晰度杠杆。
- **边界如实标注**：深度桥单槽上限 1920×1080；本链路是 DLAA 1:1 的修复式增强，不是生成式超分；要「低分→AI 补细节」或去掉 Feeder ~16 ms 开销，需要 L3（guest 内注入），见 [08-future-directions.md](docs/08-future-directions.md)。

> **English Abstract** — This project restores the missing **real scene depth** for ReShade / DLSS5-Feeder inside **MuMu 12 (DirectX mode)**, where the game's 3D rendering runs on a **host-side offscreen Vulkan device** (no swapchain) while ReShade lives in the **D3D11 presentation layer** (GLES → ANGLE → D3D11). Instead of touching the guest, the game, ReShade or Feeder, a self-written **host Vulkan implicit layer** captures the true depth buffer from the rendering device, publishes it through **named shared memory**, and a custom **ReShade add-on** overrides ReShade's `DEPTH` semantic binding.
> Basic method: (1) the layer tracks render passes and depth attachments, forces `storeOp DONT_CARE → STORE`, and reads back via a device-local linear buffer plus `HOST_CACHED` staging; (2) it publishes normalized **R32F** depth to `Local\DLSS5DepthShim` (4 KB header + 2 slots); (3) the add-on binds it with `update_texture_bindings("DEPTH", …)` on the effect runtime's own D3D11 device — Feeder works unmodified.
> Highlights: it targets the **only viable injection point in MuMu** (the offscreen Vulkan rendering device; ReShade's own Vulkan layer skips it) and uses HKLM registration to bypass the elevated loader's environment-variable restrictions. It captures **real `D24_UNORM_S8_UINT` depth** (1632×920 initially, 1920×1080 after raising the game's internal resolution), flipped and reversed-Z, with Feeder's depth probe going from all-zero to a live non-zero variance. The bridge costs only **0.75–0.82 ms/frame** and keeps **47–48 fps** (on par with the no-bridge baseline), after fixing two emulator-specific pitfalls: gfxstream's slow image→host-visible-buffer readback (≈19 ms for 6 MB) and WC-memory readback (≈24.7 ms). It is **non-invasive and reversible**: no ReShade/Feeder/game/emulator files are modified; deleting a marker makes the layer a pure pass-through and removing the add-on reverts everything. Bonus finding: the game's own `resolutionScale` (1.0 → 1.18) raises internal 3D rendering to 1920×1080 (+38% pixels) at virtually no fps cost. Limits are stated honestly: the depth slot is capped at 1920×1080, and this is a 1:1 DLAA-style restoration pipeline, **not generative super-resolution** — that would require guest-side injection (L3), see [docs/08-future-directions.md](docs/08-future-directions.md).

## 结果一览

| 阶段 | 内容 | 结果 |
|---|---|---|
| Gate 0 | ReShade 6.8 add-on 版以 `dxgi.dll` 注入 `MuMuVMMHeadless.exe` | **PASS** |
| Gate 1 | 在 ReShade 所在的 D3D11 层直接取游戏深度 | **FAIL**（渲染设备与呈现设备分离，见下） |
| M0 | 自研宿主 Vulkan 隐式层：HKLM 注册、只读日志 | **PASS**（层被加载，2 个逻辑设备，深度只在第二个） |
| M1 | 跟踪渲染通道、回读深度并人工确认 | **PASS**（`D24_UNORM_S8_UINT 1632×920`，reversed-Z，Y 翻转） |
| M2 | 共享内存桥 + ReShade add-on 覆盖 `DEPTH` | **PASS**（Feeder `Depth probe` 由全 0 变实时非零方差） |
| M3 | 性能：把桥的开销压回基线 | **PASS**（全链路 47–48 fps；桥自身 0.75–0.82 ms/帧） |
| M5 | 画质调优 S0（参数 A/B + Restore/NR） | **部分**（结论见 [06-quality-tuning.md](docs/06-quality-tuning.md)；审美由用户判定） |
| 额外发现 | 游戏配置文件可提高内部 3D 分辨率 | `resolutionScale 1.0→1.18`，3D 渲染 1632×920 → **1920×1080**（+38% 像素） |

## 为什么需要这个桥

MuMu 的 DirectX 模式里，同一个 `MuMuVMMHeadless.exe` 进程内有两套图形栈：

```
MuMuVMMHeadless.exe
├─ ReShade（dxgi.dll）── D3D11 呈现层 ── ANGLE ← 游戏「上屏」帧（无场景深度）
└─ vulkan-1.dll + 驱动 ── 宿主 Vulkan 渲染设备 ← 游戏 3D 真正在这里渲染（有场景深度）
```

ReShade 只看到 D3D11 上的合成结果，深度缓冲恒为 0；ReShade 自带的 Vulkan 层又会跳过没有 `VK_KHR_swapchain` 的离屏渲染设备。因此「在 D3D11 里开 Generic Depth」这条路必然失败（Gate 1，三条死路详见 [09-failures-pitfalls.md](docs/09-failures-pitfalls.md)）。

解法：在宿主进程内注册一个 **Vulkan 隐式层**，从游戏渲染设备上抓真深度 → 写命名共享内存 → 自研 **ReShade add-on** 每帧把 `DEPTH` 语义绑定到真深度，Feeder 无需任何修改即可工作。

```
游戏 Vulkan 渲染设备
  │  (D24 深度附件, 1632×920 / 1920×1080)
  ▼
vk_depth_shim（隐式层, HKLM 注册）
  │  barrier + vkCmdCopyImageToBuffer（先显存线性缓冲再主机）
  ▼
Local\DLSS5DepthShim（命名共享内存: 4KB header + 2 槽 R32F）
  │
  ▼
depth_bridge.addon64（ReShade add-on）
  │  update_texture_region + update_texture_bindings("DEPTH", …)
  ▼
ReShade / DLSS5-Feeder ── DLSS5_Feed.fx ── NGX (DLAA) → 写回画面
```

## 关键结论

- **深度必须从渲染设备拿**：D3D11 侧的「深度」全部是 UI/合成用目标，实测 12 个深度目标采样 31 次全部 `min=max=mean=var=0`。
- **ReShade 的 `DEPTH` 语义绑定可以被 add-on 覆盖**：`effect_runtime::update_texture_bindings("DEPTH", srv, srv)`；ReShade 自带的 Generic Depth 内置 add-on 就是同一机制，需在配置里停用它。
- **深度桥的性能瓶颈不在拷贝本身，而在 gfxstream 的「图像→主机可见缓冲」逐像素慢回读**（6 MB ≈ 19 ms）；「先拷显存线性缓冲再拷主机」后降到 0.75–0.82 ms/帧。staging 还必须选 `HOST_CACHED` 内存，否则 CPU 读 6 MB 要 24.7 ms。
- **1080p 下 Feeder 的 FX 有 ~16 ms 地板**：把内置 MV 估计器整段编译掉，FX 的 GPU 时间不降反升（16.0→17.2 ms），帧率只 +8%——瓶颈是满分辨率 pass（Luma/Guides/History），不是 MV 估计器。因此**分辨率契约**（交换链 = 游戏原生分辨率）是头号优化手段。
- **ReShade 覆盖层在本进程不可用**（2 个 runtime + MuMu 输入链路），实验通过 add-on 轮询标记文件 + ReShade API 热改参数完成；详见 [07-remote-control.md](docs/07-remote-control.md)。
- **游戏内部分辨率可以改**：`GraphicOptionSaveSetting` 的 `resolutionScale` 从 1.0 改到 1.18，3D 渲染从固定 1632×920 提到 1920×1080；纯粹改 MuMu 设备分辨率不会改变 3D 渲染大小。
- **真正的「生成式超分」需要进渲染管线**（guest 内注入），宿主侧事后处理只能做修复式增强；去 Feeder 16 ms 开销与生成式细节是同一件事的两面，详见 [08-future-directions.md](docs/08-future-directions.md)。

## 仓库结构

```
docs/                  # 技术文档（从概述到失败复盘，见下表）
  sessions/            # 四段开发会话的脱敏历史（S1–S4）
  history/             # 三条死路/环境坑的原始复盘（脱敏副本）
  reference/           # 方案/性能/画质/遥控等原始文档（脱敏副本）
src/
  vk_depth_shim/       # 宿主 Vulkan 隐式层（C，HKLM 注册，可开关）
  reshade_depth_bridge/# ReShade add-on（C++，共享内存 → DEPTH 语义）
  probes/              # D3D11/Vulkan 探针（历史取证，可复用）
tools/                 # Python/PowerShell 工具（捕获、A/B、录屏、遥控、dump shm）
configs/               # ReShade/Feeder 配置样例 + 游戏画质字段说明
```

## 文档索引

| 文档 | 内容 |
|---|---|
| [01-overview.md](docs/01-overview.md) | 背景、目标、环境、约束、术语 |
| [02-architecture.md](docs/02-architecture.md) | 双渲染设备根因、层/add-on 架构、shm 协议、数据流 |
| [03-timeline-results.md](docs/03-timeline-results.md) | 四段会话时间线、里程碑、关键数字 |
| [04-build-deploy.md](docs/04-build-deploy.md) | 编译、注册、部署、验证、回滚 |
| [05-performance.md](docs/05-performance.md) | 性能模型、Feeder 16 ms 地板、分辨率契约、NR |
| [06-quality-tuning.md](docs/06-quality-tuning.md) | 画质 A/B 矩阵、参数表、分辨率发现 |
| [07-remote-control.md](docs/07-remote-control.md) | 覆盖层不可用时的标记文件遥控协议 |
| [08-future-directions.md](docs/08-future-directions.md) | L0–L4 路线：抓真 MV / guest 注入 / 生成式超分 |
| [09-failures-pitfalls.md](docs/09-failures-pitfalls.md) | 三条死路、事故、环境坑 |
| [10-research-notes.md](docs/10-research-notes.md) | 社区调研摘要与关键链接 |
| [11-evidence-map.md](docs/11-evidence-map.md) | 关键数字 ↔ 本地证据索引 |
| [sessions/](docs/sessions/README.md) | S1 认知 → S2 探针 → S3 深度桥 → S4 画质调优 |

## 快速开始（简述）

详见 [04-build-deploy.md](docs/04-build-deploy.md)。

1. **准备**：Windows + MuMu 12（DirectX 模式）+ ReShade 6.8 add-on 版 + DLSS5-Feeder + Vulkan-Headers + MinGW/MSYS2（或 MSVC）+ ReShade SDK 头文件。
2. **编译层**：`src/vk_depth_shim/build.ps1`（参数化 `-VulkanInclude` / `-BaseDir`），产出 `vk_depth_shim.dll` + manifest。
3. **注册层**：以管理员权限运行 `register.ps1`（写 `HKLM\SOFTWARE\Khronos\Vulkan\ImplicitLayers`；注册前备份、之后可 `unregister.ps1` 回滚）。
4. **编译 add-on**：`src/reshade_depth_bridge/build.ps1`，把 `depth_bridge.addon64` 放到 ReShade 目录（`<MUMU_DIR>`）。
5. **配置**：`configs/ReShadePreset.sample.ini` 示例 + 停用 Generic Depth；启动 MuMu/游戏。
6. **验证**：层日志出现深度捕获；`tools/dump_shm.py` 能 dump 出深度 PNG；Feeder 日志 `Depth probe` 方差非零。

> ⚠️ 本项目所有脚本/文档按「研究记录」提供，路径与版本需按你的环境调整；不保证在其他模拟器/游戏/驱动上可复现。

## 限制与不包含

- 仅验证过 **MuMu 12 + DirectX 模式 + ExAstris (Unity)** 一个组合；其他模拟器/游戏需要自行适配深度图选择启发式。
- 不包含也不提供：游戏 APK/素材、MuMu/ReShade/Feeder/RenoDX/NVIDIA NGX 二进制或源码、DLSS 模型文件、任何截图/录像。
- 深度桥的共享内存槽上限为 **1920×1080**；更高渲染分辨率需要同时改层/add-on/dump 工具的槽大小并重新部署。
- 抗锯齿/画质结论是「用户主观审美判定 + 客观指标」的混合，原文会标明哪些是用户判定。
- 反作弊/联机风险：本项目不涉及绕过；对带反作弊的联网游戏请勿使用（调研见 [10-research-notes.md](docs/10-research-notes.md)）。

## 许可与第三方

- 本项目原创代码/文档：**MIT**（见 [LICENSE](LICENSE)）。
- 依赖的第三方组件不随仓库分发；各自的许可、引用与链接见 [NOTICE.md](NOTICE.md)。

## 会话历史

四段开发会话（本地 DSH 会话记录整理，**原始记录不公开**）：

1. [S1 初始认知](docs/sessions/s1-initial-study.md)：读文档、理解 Feeder 任务、确认方向。
2. [S2 Gate0/1 探针](docs/sessions/s2-gate1-probes.md)：D3D11 深度取证、三条死路、转向宿主 Vulkan。
3. [S3 宿主 Vulkan 深度桥](docs/sessions/s3-host-vulkan-depth.md)：M0–M3，层 + 共享内存 + add-on + 性能修复。
4. [S4 画质调优](docs/sessions/s4-quality-tuning.md)：S0 参数矩阵、Restore/NR 试验、分辨率发现。

> 免责声明：本文档为个人学习/研究记录，与 NVIDIA、NetEase/MuMu、Hypergryph、crosire/ReShade、DLSS5-Feeder 作者均无隶属关系；所有商标归其所有者。仅供技术交流，请遵守游戏与软件的使用条款。
