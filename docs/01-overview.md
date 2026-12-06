# 01 · 背景、目标与环境

> 本篇回答：这个项目要解决什么、现场是什么、有哪些硬约束。配套阅读：[02-architecture.md](02-architecture.md)（怎么做）、[03-timeline-results.md](03-timeline-results.md)（做到哪）。

## 1. 背景

**DLSS5-Feeder**（第三方项目，作者 jlrouzies-fr）是一个 ReShade 生态的 **DLSS/DLAA 消费端**：它把 ReShade 里的最终画面当作输入，在进程内创建 NVIDIA NGX 特性（DLAA），通过一套 effect 管线（MV 估计、掩码、引导图、时域 history、校验）把画面送进 NGX，再把结果写回屏幕。它解决的核心问题不是「无中生有地生成细节」，而是「让不支持 DLSS 的游戏也能用上 DLAA 级别的时域抗锯齿与降噪」。

**DLSS5-Feeder 是「成品帧上的修复式增强」**：没有低分辨率输入、没有引擎级 jitter、没有真运动矢量，MV 只能从画面里估计。这一点决定了后面所有画质/生成式讨论的边界（见 [08-future-directions.md](08-future-directions.md)）。

**目标场景**：MuMu 12 模拟器以 **DirectX 模式**运行 Android 游戏 `ExAstris`（《来自星尘》，Unity）。宿主进程是 `MuMuVMMHeadless.exe`；ReShade 6.8（add-on 版）以 `dxgi.dll` 注入该进程的 D3D11 层；Feeder 在 ReShade 里工作。

**初始问题**：Feeder 依赖 ReShade 的 `DEPTH` 语义绑定来获得场景深度。但在该模拟器里，ReShade 所在的 D3D11 层拿不到游戏 3D 深度（所有深度目标全 0），Feeder 的深度探针恒为 0，DLAA 的时域/边缘判定能力被严重削弱。

## 2. 目标

1. 让 Feeder 在 MuMu 12 上拿到**真实**场景深度（不是假深度、不是单目估计），不修改 ReShade/Feeder 二进制。
2. 端到端跑通后做**性能收尾**：把桥的开销压回基线（桥不能成为新的瓶颈）。
3. 做**画质调优/验收**：给用户可控的参数与可复现的 A/B 流程，审美判定权在用户。
4. 记录并收敛**失败路线**，为后续方向（真 MV、guest 内注入）留下判断依据。

## 3. 实测环境（本项目所有数字均基于此）

| 项目 | 值 |
|---|---|
| 宿主 OS | Windows，300% DPI，桌面 3840×2160 |
| 模拟器 | MuMu 12，**DirectX 渲染模式**，实例 1；宿主进程 `MuMuVMMHeadless.exe` |
| ReShade | 6.8.0.2155，add-on 版，以 `dxgi.dll` 注入；同进程有 2 个 effect runtime（`ReShade.ini` / `ReShade2.ini`） |
| DLSS5-Feeder | 2.0.0（commit `9bd0af3`），`dlss5-feed.addon64` + `DLSS5_Feed.fx` |
| RenoDX DLSS5 add-on | v10.8.0（NR/画质后处理） |
| GPU / 驱动 | RTX 5060 8GB / 驱动 621.47（Feeder 要求 ≥616.56） |
| 游戏 | `ExAstris`（Unity，包名 `com.hypergryph.exastris`），guest 分辨率 1920×1080 |
| 游戏 3D 内部分辨率 | 初始固定 **1632×920**（=0.85×1080p）；改配置后 **1920×1080**（见 [06-quality-tuning.md](06-quality-tuning.md)） |
| 深度桥 | 自研 Vulkan 隐式层（HKLM 注册）+ 自研 ReShade add-on（`depth_bridge.addon64`） |
| 窗口/交换链契约 | 初始 1950×1098；分辨率实验回滚后变为 1920×1080（1:1） |

## 4. 约束与用户规则（贯穿项目）

- **深度不可得 → 判失败并终止**；不允许用假深度/单目估计绕过（这是 Gate 1 的止损规则）。
- **审美/好不好看只由用户判定**；AI 只提供数据、可行性与实现。
- **中文交流**；文档与脚本默认中文注释。
- **不修改 ReShade/Feeder 二进制**；只增加我们自己的 add-on/层，并在配置里停用冲突项（如 Generic Depth）。
- 规则变更（2026-12-05，用户明确要求）：**取消「不碰 guest/root」的硬约束**。guest 侧修改（root、系统分区、APK/IL2CPP 注入）技术上开放，但仍要求：① 改动前可回滚（VM 快照/磁盘备份、保留原始 APK/系统镜像）；② 能宿主侧解决的不优先改 guest；③ 不做假深度。
- ReShade 覆盖层在本进程**不可用**（2 个 runtime + MuMu 输入链路），实验必须走 add-on 遥控（见 [07-remote-control.md](07-remote-control.md)）。

## 5. 术语表

| 术语 | 含义 |
|---|---|
| **渲染设备 / 呈现设备** | 游戏 3D 在宿主 Vulkan 离屏设备上渲染；上屏走 GLES→ANGLE→D3D11。ReShade 位于呈现侧 |
| **`DEPTH` 语义** | ReShade effect 里 `texture DepthBufferTex : DEPTH;` 的绑定；add-on 可用 `update_texture_bindings` 覆盖 |
| **隐式层（implicit layer）** | 通过注册表（HKLM）自动加载的 Vulkan 层；提权进程只读 HKLM |
| **shm 桥** | 命名共享内存 `Local\DLSS5DepthShim`：4KB header + 2 个 R32F 深度槽 |
| **分辨率契约** | ReShade 效果按交换链尺寸运行；交换链应等于游戏原生分辨率，否则软缩放且成本暴涨 |
| **MV** | Motion Vector，运动矢量；Feeder 无真 MV，只能估计 |
| **NR** | ReShade 的 RenoDX DLSS5 add-on 提供的降噪/画质处理 |
| **DLAA** | 以原生分辨率为输入的 NGX 抗锯齿特性；Feeder 用它改善时域稳定性 |
| **TAAU** | 游戏自带的时域上采样（Unity URP）；与本次「内部分辨率」改动相关 |
| **M0–M5** | 本项目的里程碑编号：M0 层加载、M1 抓深度、M2 桥打通、M3 性能、M4 性能分析/可选零拷贝、M5 画质 |

## 6. 项目范围

- **已验证**：MuMu 12 + DirectX 模式 + ExAstris（Unity）+ 上述驱动/版本组合；M0–M3 全 PASS，M5 只做了 S0（可行性验证）。
- **未验证/不承诺**：其他模拟器（雷电/BlueStacks）、MuMu 的 Vulkan 模式、其他游戏、其他 GPU/驱动、4K 全屏（按交换链像素线性外推会掉到 ~16 fps）。
- **不包含**：游戏/模拟器/ReShade/Feeder/NVIDIA 的二进制与素材；任何规避/作弊功能。
