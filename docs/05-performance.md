# 05 · 性能：像素成本模型、深度桥 0.75 ms 与 Feeder 的 16 ms 地板

> 主题：为什么 4K 窗口不可玩、为什么深度桥几乎免费、1080p 下 Feeder 的 ~16 ms 花在哪、下一步该优化什么。
> 数据时间：2026-12-05（M3 性能收口、M4 归因），2026-12-06 补充分辨率实验；环境：RTX 5060 8GB、驱动 621.47、MuMu 12（DirectX 模式）、ExAstris（Unity）3D 场景。
> 来源：`<workspace>/docs/PERF_pipeline.md`、`<workspace>/docs/PERF_dlss5_feed.md`、`<workspace>/evidence/m3/M3_PERF.md`、`<workspace>/evidence/m4/`。
> **本地证据（日志、截图、录屏、原始配置）未随本仓库公开**；本文只引用其中的数字与文件名，数字 ↔ 证据映射见 [11-evidence-map.md](11-evidence-map.md)。
> 相关：架构与数据流见 [02-architecture.md](02-architecture.md)，时间线见 [03-timeline-results.md](03-timeline-results.md)，画质调优见 [06-quality-tuning.md](06-quality-tuning.md)。

---

## 0. 一句话结论

- **深度桥已经是零头**：全链路 47–48 fps = 基线 48 fps，层每帧只花 **0.75–0.82 ms**（CPU 发布）；GPU 回读走"显存中转"后基本免费。
- **真正的性能天花板是 ReShade 的像素成本**：`DLSS5_Feed.fx` 所有 pass 都按交换链尺寸（= 窗口客户区）渲染，表面越大越慢，4K 全屏约 4 倍成本。
- **1080p 下还有一个 ~16 ms 的 Feeder 地板**：由满分辨率的 `Guides`/`History`/`Luma` 与逐像素细化决定，**不是** MV 估计器。
- 所以优化顺序是：**先定分辨率契约（4K→1080p 有 3–4× 收益）> 满分辨率可选项 > NR/CPU 侧 > 换 MV 来源（实测上限 +8%）**。

## 1. 成本模型：ReShade 效果按交换链像素线性

`DLSS5_Feed.fx` 的所有 pass 都用 `BUFFER_WIDTH/HEIGHT` 作为渲染尺寸；ReShade 里的
`BUFFER_WIDTH/HEIGHT` = **交换链尺寸**，而 MuMu（DirectX 模式）的交换链尺寸 = **窗口客户区尺寸**。
因此整条效果链的 GPU 成本只跟"表面有多少像素"成正比，与游戏内部分辨率无关。

实测三点（同一 3D 场景、角色静止、`MV_PROVIDER=5`）：

| 渲染表面 | 像素 | Feeder GPU/帧 | 实测 fps | 备注 |
|---|---|---|---|---|
| 1950×1098 | 2.14 MPix | **15.7 ms** | **47 fps** | ≈1080p，基线水平 |
| 3381×1902 | 6.43 MPix | **45.7 ms** | **18.7 fps** | 窗口最大化时的真实值 |
| 3840×2160（外推） | 8.29 MPix | ≈59 ms | ≈16 fps | 4K 全屏 |

线性拟合：`GPU ≈ 7.3 ms × MPix`（不含 NR、不含深度桥的独立设备开销），三点基本落在一条线上：

- 2.14 × 7.3 ≈ 15.6 ms（实测 15.7）
- 6.43 × 7.3 ≈ 46.9 ms（实测 45.7）
- 8.29 × 7.3 ≈ 60.5 ms（外推 ~59）

再叠加固定成本：1080p 下总帧时间约 **21 ms（47–48 fps）**，其中 FX 约 16 ms、
深度桥 0.75–0.82 ms、游戏本身与 NR 合计约 5 ms。窗口从 1080p 放大到 4K，
总帧时间会从 21 ms 变成 ~60 ms —— 其中 0.8 ms 是深度桥的。

### 1.1 1080p 契约：1950×1098 与 1920×1080

- 游戏原生输出是 **1920×1080**；S0 画质对照时 MuMu 的窗口表面是 **1950×1098**，即 1920×1080 再乘 ≈1.0156
  （多一次重采样，+3.3% 像素，2.14 vs 2.07 MPix）；两者都在"1080p 契约"范围内（FX 都在 ~16 ms 一档）。
- S4 通过游戏配置文件里的 `resolutionScale` 把 3D 渲染提到 1920×1080 后，窗口也改成 **1920×1080（1:1）**，
  等于同时去掉了 MuMu 的 1.0156 倍缩放（详见 [06-quality-tuning.md](06-quality-tuning.md)）。

契约的三条落地规则（给任何复用这套管线的人）：

1. **模拟器渲染表面 = 游戏原生分辨率**（本机 1920×1080）；窗口拉到 ≈1920×1080。
2. **全屏时先把 Windows 桌面分辨率设成 1920×1080，再在 MuMu 按 F11**：
   交换链 = 桌面尺寸 = 1080p，由显示器把 1080p 内容拉满 4K 面板；玩完改回原分辨率。
3. **不要动 guest 里的设备分辨率设置**（保持 1920×1080）。

| 用法 | 操作 | 结果 |
|---|---|---|
| 窗口 | 拉到 ≈1920×1080（约半屏宽） | **47 fps**、1:1 缩放 |
| 全屏（推荐） | 桌面设 1920×1080 + MuMu 按 F11 | 交换链=桌面=1080p，47 fps，缩放正确 |
| 4K 全屏 | 桌面 3840×2160 + F11（或 2560×1440 折中；后者 ≈26 ms / 38 fps） | ≈59 ms / ≈16 fps，不可用 |

**结论：4K → 1080p 有 3–4× 收益（45.7 ms → 16 ms），这是全项目性价比最高的"优化"。**

## 2. 深度桥成本：0.75–0.82 ms/帧

### 2.1 成本构成

深度桥在渲染线程上的确定成本只有两块：

| 阶段 | 内容 | 实测 |
|---|---|---|
| 发布（CPU） | 6 MB memcpy + 逐行 Y 翻转 + D24→R32F 归一化（`v/2^24`） | **0.75–0.82 ms/帧** |
| 录制（GPU 命令） | barrier + 两段拷贝（图像→显存线性缓冲→主机 staging） | 0.01 ms/帧 |

另有一块 6,005,760 B 的 `D24_UNORM_S8_UINT 1632×920` 深度图回读，走 GPU/驱动的 buffer 拷贝，
不占渲染线程。最终状态：**全链路 47.1–48.2 fps（基线 47.9–48.4）**、`stalls 0`、
深度内容 `mean 0.0181`、**93.9% 非零**、方向正确（`reversed=1`、`flip_y=0`）。

这个 0.75–0.82 ms 是**修完两个根因之后**的结果；修复前的四段 A/B 能看出每一段各花多少：

| 配置 | 标记 | fps | 帧时间 | stalls |
|---|---|---|---|---|
| 基线（桥全停） | `PAUSE` + `NO_UPLOAD` | **47.9–48.4** | 20.8 ms | 0 |
| 只插 copy+barrier | `NO_PUBLISH` + `NO_UPLOAD` | 25.1 | 39.9 ms | 123 |
| copy + CPU 发布 | `NO_UPLOAD` | 25.1 | 39.9 ms | 133 |
| 全链路（旧实现） | 无 | 24.3–24.7 | 40.4 ms | 137–165 |

→ 旧实现下 **copy 本身约 19 ms/帧**，CPU 发布与 add-on 上传各只有 ~0.5 ms。
也就是说桥的 24 fps 不是 CPU 造成的，而是回读路径造成的。

### 2.2 根因一：staging 用了非缓存（WC）内存

- 旧代码按 `HOST_VISIBLE | HOST_COHERENT` 选内存类型，实际落在 **WC（write-combined）** 类型上；
  CPU 读 6 MB 做行翻转约 **24.7 ms/帧**。
- 修法：优先 `HOST_CACHED`（实测选中 `index=3 flags=0xe (cached=1 coherent=1)`），
  只有 cached-非 coherent 时自动 `vkInvalidateMappedMemoryRanges`。
- 效果：**发布 24.7 ms → 0.67–0.79 ms/帧**。

### 2.3 根因二：gfxstream 的"图像 → 主机可见缓冲"是慢速逐像素回读

用 `COPY_ROWS=N` 切片测出**开销与数据量成正比**，不是固定同步：

| 拷贝量 | fps |
|---|---|
| 全图 1632×920（6 MB） | 23.7 |
| 只 1 行（6 KB） | **48.3**（抓取 48.4） |

即 6 MB ≈ 19 ms ≈ **315 MB/s**，是典型的宿主端逐像素 readback 路径。

**修法：`COPY_VIA_DEVICE`（默认开启）** —— 先 `vkCmdCopyImageToBuffer` 到**显存线性缓冲**
（`DEVICE_LOCAL`，`TRANSFER_SRC|DST`），再 `vkCmdCopyBuffer` 到主机可见 staging：

- 实测 `devbuf 就绪: size=6005760 type=1`；
- 全链路回到 **47.7–48.2 fps**，深度内容不变（`mean 0.0181, 93.9% 非零`）；
- 关掉它（标记 `COPY_DIRECT`）即回到 24 fps，可随时对照。

### 2.4 深度桥与表面尺寸无关

在 `1950×1098` 与 `3381×1902` 两种窗口下，层都是 **发布 0.75–0.82 ms/帧、抓取 46–48 fps（游戏侧）**，
因为抓到的深度恒为 1632×920、与交换链尺寸无关——**FX 按表面像素花，桥按固定深度尺寸花**。

> S4 把游戏内部分辨率提到 1920×1080 后，深度也变成 1920×1080，共享内存单槽上限正好是 `1920×1080`
> （8,294,400 B = SLOT_MAX）——槽位已用满，桥成本未重新统计（待核对）。

### 2.5 桥侧微优化（收益 ≤0.8 ms，1080p 下不值得做）

还能再压 0.3–0.8 ms 的手段（工作线程发布、GPU compute 转换、半分辨率发布、`CAPTURE_EVERY=2`、M4 零拷贝）
在 1080p 契约下都不值得：**0.8 ms 已可接受**，这些只在必须支持高分辨率表面时才有意义，与虚拟分辨率是两条路线。

## 3. Feeder 内部：1080p 的 ~16 ms 地板

### 3.1 实测分解（1080p、角色静止）

| 指标 | 常态（`MV_PROVIDER=5`，内置估计器） | 估计器关闭（`=0`） |
|---|---|---|
| 帧率 | **47.6–48.4 fps** | **51.4–52.5 fps** |
| 帧时间 | 20.7–21.0 ms | 19.0–19.5 ms |
| Feeder GPU（FX） | **15.9–16.1 ms**（77%） | **17.0–17.4 ms**（89%） |
| Feeder CPU | 10.6–11.1 ms | 8.0–8.6 ms |
| MV probe | 95–99% 非零（有真 MV） | 0%（无 MV，画面拖影，仅测时） |
| 深度桥发布 | 0.74–0.82 ms/帧 | 0.75–0.80 ms/帧 |
| 抓取 fps（=游戏提交率） | 47.7–48.5 | 51.8–52.3 |

### 3.2 pass 结构：80 个 pass 里大部分是低分辨率估计器

`DLSS5_Feed` technique 共 **80 个 pass**（另有未启用的 `DLSS5_Feed_Restore` 2 个 pass；静态解析合计 82 行、纹理声明 83 张）：

| 类别 | pass 数 | 说明 |
|---|---|---|
| 内置 MV 估计器（block-match + 光流 6 级） | 58 | `#if DLSS5_MV_BUILTIN` 包住；`provider≠5` 时整段消失 |
| `Guides` + `History` | 3 | **满分辨率 MRT：一次写 7 / 6 张 RT**，任何 MV 来源都跑 |
| 金字塔 PyrP/PyrC ×6 级 | 12 | 低分辨率 |
| `Luma` | 1 | 满分辨率 |
| 其它（Changed/Global/DepthCheck/FitSamples/FitSolve/GlobalHistory/DepthKeep） | 6 | 极小 / 1×1（misc 4 + fit/camera 2） |

静态像素预算（每帧满屏等效写入，来自 `<workspace>/evidence/m4/fx_pixel_budget.md`）：

| 类别 | pass 数 | 满屏等效写入 | 占比 |
|---|---|---|---|
| estimator-flow（内置估计器） | 58 | 13.47 | 45.6% |
| guides/history（MRT，满分辨率） | 3 | 13.00 | 44.0% |
| pyramid（PyrP/PyrC） | 12 | 1.97 | 6.7% |
| luma（满分辨率） | 1 | 1.00 | 3.4% |
| misc | 4 | 0.12 | 0.4% |
| fit/camera（极小） | 2 | 0.00 | 0.0% |
| **合计** | **80** | **29.56** | 100% |

满分辨率（1.00x）的 pass 只有 4 个，但单个很重：`Luma` 1.0、`FlowEq1` 1.5 满屏写入、
**`Guides` 7.0 满屏写入（7 张全屏 RT）、`History` 6.0 满屏写入（6 张全屏 RT）**。
`Luma + Guides + History` 合计占每帧满屏等效写入的 **≈48%**，且 shader 复杂度最高
（多目标写、多个 tap、分支）——这就是 ~16 ms 地板的来源。

### 3.3 MV 估计器 A/B（`MV_PROVIDER=5 → 0`）：不是瓶颈

把内置估计器整段编译掉（运行中遥控 + 热重载，显式写回 5 才恢复）后的原始数据：

| 指标 | `MV_PROVIDER=5` | `MV_PROVIDER=0` |
|---|---|---|
| fps | 47.8 / 48.4 | 51.6 / 52.5 |
| frame interval | 20.93 / 20.65 ms | 19.39 / 19.06 ms |
| feed CPU | 11.05 / 10.58 ms | 8.51 / 8.10 ms |
| feed GPU（FX） | 16.10 / 15.94 ms | 17.36 / 17.05 ms |
| MV probe | 67% / 98% 非零 | 0%（无 MV） |
| 恢复 `=5` 后 | 47.6 fps / GPU 16.12 / CPU 11.09 ms | — |

结论：

1. **FX 的 GPU 时间不随估计器消失而下降**（16.0 → 17.2 ms，反而 +1.1 ms：provider 0 路径要采样全分辨率
   `texMotionVectors` 并照样跑逐像素细化）→ 58 个估计器 pass 大多在低分辨率，成本很小。
2. 帧率 +8%（47.9 → 52.0）主要来自 **feed CPU 少 2.6 ms** 与 NR 侧重投影更便宜，不是 FX。
3. 所以 **瓶颈是满分辨率的 `Luma`/`Guides`/`History`/逐像素细化/校验，不是 MV 估计器**。
4. 注意：`MV_PROVIDER=0` 只是测量手段（无 MV 会拖影）；删除标记文件不会恢复，必须显式写回 5。

## 4. NR 参数与成本速查

NR（RenoDX `[RenoDX.DLSS5]`，位于 `<MUMU_DIR>/ReShade.ini`）跑在**独立的 D3D12 设备**上，
和 FX 不是同一份 GPU 时间；本轮**没有**用 `NRGpuTimers` 做定量归因（见 §8 限制）。

| 参数 | 基线值 | 作用 | 与性能/成本的关系 |
|---|---|---|---|
| `NRPasses` | 1 | 神经渲染叠加遍数（**0 = 关 NR**；2+ 更强） | **每多一遍 = 多一份 NR GPU 时间** |
| `NRResolutionScale` | 1 | NR 工作分辨率缩放 | 降它省 GPU，但画面更糊 |
| `NREnableUpscaling` | 0 | NR 输出上采样（不是引擎内 SR） | 开着多一次上采样，不补信息 |
| `NRFollowInputRes` | 0 | 表面尺寸变化后是否重建 NR 工作集 | 改 1 后每次变化有 ~100–200 ms 重建（`setup_us_max` 实测 113 / 140 ms，表现为一次卡顿） |
| `NRIntensity` | 1 | 整体强度（1 = 默认且最大） | 画质项，不改性能 |
| `NRLook*`（`NRLookStrength` / `NRLookMode` / `NRLookHalo` / `NRLookHaloBrightSide` 等） | 1 / 0 / 0 | 风格强度、光晕抑制 | 画质项；halo 抑制可压衣服光晕（未系统试） |
| `NRModel*`（`Structure` / `Style` / `Tone` / `Skin` Sensitivity） | 1 | 模型对结构/风格/明暗/皮肤的改造强度 | 画质项；推高会变"滤镜感"（E1 试验） |
| `NRAutoMask` | 0 | 自动人物遮罩（开启整体亮度约 ±2%） | 画质项；实测不稳定，建议关 |
| `NRCostMeter` / `NRGpuTimers` | — | GPU 计时器/开销表 | 前者关掉省一点同步；后者用于测量 NR 真实成本 |
| Feeder `work_resolution` | 100 | NR 工作分辨率百分比 | **只影响 NR，不影响 FX 全屏 pass** |
| Feeder `work_sharpness` | 0.30 | NR 输出锐化 | 画质项（过高有白边） |

建议：默认 `NRFollowInputRes=1`（避免换尺寸后固定工作集导致的软放大），
需要测 NR 成本时再开 `NRGpuTimers=1`；`work_resolution` / `NRResolutionScale` 只能省 NR，救不了 4K 的 FX。

## 5. 优化排序（按收益 × 可行性）

| # | 做法 | 预期收益 | 风险/代价 | 状态 |
|---|---|---|---|---|
| 1 | **分辨率契约**：表面 = 游戏原生分辨率（1080p 窗口 / 桌面 1080p 后 F11） | 4K 下 **3–4×**（45.7 → 16 ms） | 无（只是用法） | ✅ 首选 |
| 2 | `MV_PIPELINE=1`（关逐像素细化） / 关校验类开关 | 几 %（待实测） | 画质下降（细边缘 MV 变粗），需人工验收 | ⏳ 待实测 |
| 3 | NR 侧：`NRPasses` / `NRResolutionScale` / `NREnableUpscaling` / `NRCostMeter` | 未知（~5 ms 以内，待核对） | 画质/精度 | ⏳ 待实测 |
| 4 | 换 MV 来源（LumeniteFX 1/8 光流 provider 3–4；Vulkan 层抓真 MV → provider 6） | **实测上限 +8%** | 装第三方 FX / 新增一条桥 | 已证上限 |
| 5 | 桥侧微优化（工作线程发布、GPU 转换、半分辨率） | ≤0.8 ms | 工程量 | 1080p 下不值得 |
| 6 | 虚拟分辨率（hook `CreateSwapChainForHwnd`/`ResizeBuffers` 钳到 1080p，DWM 放大） | 让 4K 窗口回到 ~47 fps | DXGI detour，风险中高 | 未实施 |
| 7 | 降 FX 满分辨率工作量（改 FX 结构 / 换更轻实现） | 大（16 ms 地板本身） | 超出"不碰 Feeder 二进制"边界 | 未立项 |

**"换更好的 MV"不是性能解药**：FX 的满分辨率工作绕不开，实测上限 +8%；真正的杠杆是别让表面超过原生分辨率。

反面证据（2026-12-06，S4）：把窗口表面抬到 **2240×1260**（比 1950×1098 多 32% 像素）后，3D 深度仍是 **1632×920**，
`feed GPU 20.4 ms`、**37.6 fps**——多花的像素没换来新信息。印证：**要更快缩表面，要更清晰改游戏内部分辨率**。

## 6. 可复现测法

### 6.1 四段 A/B 脚本

`<workspace>/_stage/tmp/ab_perf.ps1`（公开仓库中为 `tools/ab_perf.ps1`）四个模式，靠标记文件分段：

| `-Mode` | 标记 | 含义 |
|---|---|---|
| `baseline` | `PAUSE` + `NO_UPLOAD` | 桥全停（纯游戏，基线） |
| `copy` | `NO_PUBLISH` + `NO_UPLOAD` | 层只插 copy+barrier，不发布、不上传 |
| `publish` | `NO_UPLOAD` | 层 copy + CPU 发布，add-on 不上传 |
| `full` | 无标记 | 全链路 |

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File tools\ab_perf.ps1 -Mode full -Seconds 40
```

### 6.2 取样规则

- 只取 `600 frames` 行：每 600 帧一行，内容含 feed CPU / frame interval / fps / feed GPU / worst / stalls；
  按时间戳过滤，只保留落在测量窗口内的行。
- 窗口 ≥25 s：脚本先等 6 s 让标记传播，再按 `start+8 s ~ end+3 s` 过滤（默认 `-Seconds 40`；
  M5 性能闸门用 `-Seconds 25 -MinFps 45`）。48 fps 下 600 帧 ≈12.5 s，25 s 窗口约 2 行。
- 性能闸门：`-MinFps 45` → 窗口内最小 fps ≥45 为 `PASS`（S0 基线 47.1 fps / `PERF GATE 45 → PASS`）。
  层侧对照看 `vk_shim.log` 的 `shm 统计 #N: ... | 发布 X ms/帧, 录制 Y ms/帧, 抓取 Z fps`（每 600 帧）。
- 日志节流：每帧写一行日志本身会误伤 fps（`CreateFileA`+`WriteFile`+`CloseHandle` ×27 次/秒）；
  测 fps 前先确认 add-on/层日志已节流，再开始计时。
- 场景固定：同一 3D 场景、角色静止、窗口可见（不可最小化）；不要在全屏/最大化时和 1080p 数据对比。

常用标记（`<workspace>/_stage/shim/`，热切换）：`PAUSE`（层停抓）、`NO_PUBLISH`（只 copy）、
`NO_UPLOAD`（add-on 停上传）、`COPY_DIRECT`（退回慢速直拷）、`COPY_ROWS=N`（只拷前 N 行）、
`CAPTURE_EVERY=N`（隔帧抓取）、`DEPTH_SIZE=WxH`（深度尺寸）。

注意：数值标记的文件不存在 = 恢复默认（旧版删文件不生效曾导致误测）；`MV_PROVIDER` 删除后不会自动恢复，必须显式写回 5。

## 7. 数字总表

| 指标 | 值 | 说明 |
|---|---|---|
| FX GPU（1080p） | 15.9–16.1 ms | 占帧时间 77% |
| 深度桥发布 | 0.75–0.82 ms/帧 | 与表面尺寸无关 |
| 深度桥修复前 copy / 发布 | ~19 ms/帧（6 MB ≈315 MB/s）/ 24.7 ms/帧 | gfxstream 慢回读 / WC 内存 |
| HOST_CACHED 后发布 | 0.67–0.79 ms/帧 | 第一个根因修复 |
| COPY_VIA_DEVICE 后全链路 | 47.7–48.2 fps | 第二个根因修复 |
| 线性拟合 | GPU ≈ 7.3 ms × MPix | 不含 NR/桥；4K 为外推 |
| MV 估计器 | 58 / 80 个 pass，低分辨率 | 不是瓶颈 |
| MV 关掉后 fps | +8%（47.9 → 52.0） | 来自 CPU 与 NR，不是 FX |
| 满分辨率 pass 占比 | Luma+Guides+History ≈48% 满屏等效写入 | ~16 ms 地板来源 |
| NR 工作集重建 | ~100–200 ms（`setup_us_max` 113 / 140 ms） | 换尺寸时一次卡顿 |
| 性能闸门 | ≥45 fps | `-MinFps 45` |

## 8. 结论与限制

**结论**

1. 深度桥已不是问题：**0.75–0.82 ms/帧**，全链路与基线持平；两个根因（WC 内存、gfxstream 慢回读）修法明确、可开关对照。
2. ReShade 效果成本**完全按交换链像素线性**（7.3 ms/MPix）：4K 表面 ≈4× 成本，只有分辨率契约能改这条。
3. 1080p 的 ~16 ms 是满分辨率 pass 的固有成本（`Guides`/`History`/`Luma`/逐像素细化）；MV 估计器只有低分辨率开销，换 MV 来源最多 +8%。
4. 优化顺序：**契约（3–4×）> 满分辨率可选项（几 %）> NR（未知）> 换 MV（+8% 上限）> 桥（<1 ms）**。

**限制**

- 硬件/驱动单一（RTX 5060 8GB、驱动 621.47、MuMu 12 DirectX、ExAstris），换环境数字会变；成本模型由 3 点拟合，4K/2K 行是外推（`≈` 非实测）。
- 测量时深度是 1632×920；S4 提到 1920×1080 后桥成本未重新统计（待核对）。
- NR 的真实 GPU 时间未定量（`NRGpuTimers` 未做），NR 参数对帧率的影响只有"未知/几 ms"级别描述。
- feed CPU 在同一场景曾从 1.3 ms 涨到 8–11 ms（场景相关，未归因）；若它涨到渲染线程上，会成为第二瓶颈。
- FX pass 统计基于当时部署的 `DLSS5_Feed.fx` 版本（80 pass / 82 行）；换 Feeder 版本后需重跑静态解析。
- 本文所有数据来自**本地未公开的证据**（日志/录屏/截图/原始配置）；公开仓库只保留数字与文件名，映射见 [11-evidence-map.md](11-evidence-map.md)。
