# 1080p 下 DLSS5-Feeder 的性能瓶颈与调参手册

> **发布副本说明**：本文是工作区原文的脱敏副本（2026-12-06），保留原文结构与结论。`<workspace>` = 原工作区根目录，`<MUMU_DIR>` = MuMu Hypervisor 目录，`<MUMU_ROOT>` = MuMu 安装根目录，`<USER>` = 已脱敏的 Windows 用户名。文中 `probe/`、`evidence/`、`_stage/`、`docs/` 是原工作区目录结构；发布仓库中对应实现位于 `src/`、`tools/`、`configs/`、`docs/`。

> 2026-12-05 13:02–13:08 实测（MuMu 12 DirectX 模式、RTX 5060 8GB、驱动 621.47、表面 1950×1098、
> 洞窟/沙漠 3D 场景、角色静止）。相关：[PERF_pipeline.md](PERF_pipeline.md)（窗口尺寸与分辨率契约）、
> `../evidence/m4/`（pass 表与像素预算）、`../evidence/m3/M3_PERF.md`（深度桥成本）。

---

## 0. 一句话结论

- 1080p 下帧时间约 **21 ms（47–48 fps）**，其中 **ReShade 效果（DLSS5_Feed.fx）占 ~16 ms**，深度桥只占 **0.75–0.82 ms**，游戏本身与 NR 合计约 5 ms。
- **把内置 MV 估计器整段编译掉（`DLSS5_MV_PROVIDER=0`）FX 的 GPU 时间没有下降**（16.0 → 17.2 ms），帧率只从 47.9 涨到 52.0 fps（+8%，来自 feed CPU 与 NR 侧的变化）。
  → **估计器不是瓶颈；瓶颈是"满分辨率的那几个 pass"**（Luma、Guides 7 张 RT、History 6 张 RT、逐像素细化/校验）。
- 因此 1080p 下的优化空间排序是：**先保证分辨率契约（4K→1080p 有 4× 收益）> 关掉满分辨率的可选工作量（`MV_PIPELINE` 等待实测）> NR/CPU 侧**。

## 1. 怎么测的（覆盖层不可用时的办法）

> 完整的遥控机制、验证方法与坑见 [REMOTE_CONTROL.md](REMOTE_CONTROL.md)；这里只保留最小用法。

本进程里 ReShade 覆盖层热键失效（日志：`2 ReShade effect runtimes are live ... the overlay hotkeys ...`），
键盘也到不了 ReShade（MuMu 的输入不走设备窗口），所以**不用覆盖层**，改用两条通道：

1. **add-on 遥控**：`probe/reshade_depth_bridge/addon.cpp` 读 `_stage\shim\MV_PROVIDER`，变化时调用
   `effect_runtime::set_preprocessor_definition()` + `reload_effect_next_frame()`（`reshade_api.hpp:656/832`）
   → 运行中改 `DLSS5_MV_PROVIDER` 并热重载，日志出现
   `experiment: DLSS5_MV_PROVIDER -> N on runtime ... (reload queued, reads 'N')`。
   **注意**：删除标记文件不会恢复，必须显式写回旧值。
2. **日志窗口取样**：`_stage\tmp\ab_mv.ps1 -Provider <N|none> -Seconds <s>`，等 12 s 稳定后按时间戳窗口取
   `dlss5-feed.log` 的 `600 frames` 行（fps / feed CPU / feed GPU / stalls）与层 `shm 统计`。

## 2. 实测分解（1080p，角色静止）

| 指标 | 常态（`MV_PROVIDER=5`，内置估计器） | 估计器关闭（`=0`） |
|---|---|---|
| 帧率 | **47.6–48.4 fps** | **51.4–52.5 fps** |
| 帧时间 | 20.7–21.0 ms | 19.0–19.5 ms |
| Feeder GPU（FX） | **15.9–16.1 ms**（77%） | **17.0–17.4 ms**（89%） |
| Feeder CPU | 10.6–11.1 ms | 8.0–8.6 ms |
| MV probe | 95–99% 非零（有真 MV） | 0%（无 MV，画面拖影，仅测时） |
| 深度桥发布 | 0.74–0.82 ms/帧 | 0.75–0.80 ms/帧 |
| 抓取 fps（=游戏提交率） | 47.7–48.5 | 51.8–52.3 |

要点：
1. **FX 的 GPU 时间不随估计器消失而下降**（反而 +1.1 ms：provider 0 路径要采样全分辨率
   `texMotionVectors` 并照样跑逐像素细化）。说明 58 个估计器 pass 大多在低分辨率、成本很小。
2. 帧率 +8% 主要来自 **feed CPU 少 2.6 ms** 与 NR 侧（无 MV 时的重投影更便宜），不是 FX。
3. **FX 的 ~16 ms 地板由满分辨率 pass 决定**：`Luma`(1×) + `Guides`(7 张全屏 RT) + `History`(6 张全屏 RT)
   + 逐像素细化/校验。静态像素预算（`../evidence/m4/fx_pixel_budget.md`）里这三类占每帧满屏等效写入的 **~48%**，
   且它们的 shader 复杂度最高（多目标写、多个 tap、分支）。

## 3. 静态 pass 地图（`../evidence/m4/fx_pass_table.md`）

`DLSS5_Feed.fx` 的 `DLSS5_Feed` technique 共 **80 个 pass**（另 `DLSS5_Feed_Restore` 2 个，未启用）：

| 类别 | pass 数 | 满屏等效写入 | 说明 |
|---|---|---|---|
| 内置 MV 估计器（block-match + 光流 6 级） | 58 | 13.47 | `#if DLSS5_MV_BUILTIN` 包住；provider≠5 时整段消失 |
| `Guides` + `History` | 3 | 13.00 | **满分辨率 MRT：一次写 7 / 6 张 RT**，任何 MV 来源都跑 |
| 金字塔 PyrP/PyrC ×6 级 | 12 | 1.97 | 低分辨率 |
| `Luma` | 1 | 1.00 | 满分辨率 |
| 其它（Changed/Global/DepthCheck/FitSamples/FitSolve/GlobalHistory/DepthKeep） | 6 | 0.12 | 极小/1×1 |

## 4. 优化空间（按收益/风险排序）

| # | 做法 | 预期收益 | 风险/代价 |
|---|---|---|---|
| 1 | **分辨率契约**：表面 = 游戏原生分辨率（1080p 窗口，或桌面设 1080p 后 F11 全屏） | 4K 下 **3–4×**（45.7 ms → 16 ms） | 无（只是用法）；见 [PERF_pipeline.md](PERF_pipeline.md) |
| 2 | **`MV_PIPELINE=1`**（关掉逐像素细化，改用 cell 级 MV） | 可能省掉一次全屏细化（待实测） | 画质下降（细边缘 MV 变粗），需人工验收 |
| 3 | **验证类开关**：`VALIDATE_MV/VALIDATE_STATIC/VALIDATE_DEPTH`、`MV_CONSISTENCY` | 小幅（几 %） | 假 MV/鬼影风险 |
| 4 | **`GEOM_ENABLE`/`CAMERA_MODEL`/`CAMERA_DEPTH`** 保持 0（当前就是关） | 已是最省 | 开了会更贵 |
| 5 | **`RESTORE` technique** 保持关闭（不启用 `DLSS5_Feed_Restore`） | 省一整轮全屏 pass | 无 |
| 6 | **NR 侧**：`NRPasses`、`NRResolutionScale`、`NREnableUpscaling`、`NRCostMeter`、`NRGpuTimers` | 未知（NR 在独立 D3D12 设备，~5 ms 以内） | 画质/精度 |
| 7 | **换 MV 来源**（LumeniteFX provider 3 = 1/8 res 光流，或我们从 Vulkan 层抓游戏自身 MV → provider 6） | **实测上限只有 +8%**（因为 FX 地板不变），主要价值在"省 CPU/让 NR 更便宜"与画质 | 装第三方 FX 或新增一条桥 |
| 8 | **降深度桥开销**（工作线程发布、GPU 侧转换、半分辨率） | ≤0.8 ms | 1080p 下不值得 |
| 9 | **虚拟分辨率**（把交换链钳到 1080p 交给 DWM 放大） | 让 4K 窗口也能跑 1080p 管线（=方案 1 的"免改桌面"版） | 需 hook DXGI，工程量大，见 PERF_pipeline §4 |

**结论**：在这套管线里，"换更好的 MV"不是性能解药（FX 的满分辨率工作绕不开）；真正的杠杆是**别让表面超过原生分辨率**。

## 5. 画质参数速查（调什么、影响什么）

### 5.1 深度约定（我们这座桥）

| 位置 | 键 | 当前 | 说明 |
|---|---|---|---|
| shm header | `reversed` / `flip_y` | `1` / `0` | 层已做 Y 翻转、reversed-Z（近=大）；消费方不用再翻 |
| `ReShadePreset.ini` | `PreprocessorDefinitions=RESHADE_DEPTH_INPUT_IS_REVERSED=1` | 1 | 与上面的 reversed 对应；若换深度源需同步 |
| `_stage\shim\DEPTH_SIZE` | `1632x920` | 1632x920 | 只认该尺寸的深度图（draws≥16），过场也能抓 |
| Feeder cfg | `depth_inverted` | -1（自动） | 自动判断深度方向；若发现效果方向反了改 0/1 |

### 5.2 `DLSS5_Feed.fx` 的 uniform（在 `ReShadePreset.ini [DLSS5_Feed.fx]`）

| 参数 | 当前 | 影响 |
|---|---|---|
| `MV_PIPELINE` | 0 | 0=逐像素细化（贵、准）；1=cell 级（便宜、粗） |
| `MV_VALIDATE` / `MV_CONSISTENCY` | 1 / 1.4 | 校验 MV 一致性；关掉更便宜但可能引入鬼影 |
| `DEPTH_USE` | 0 | 0=自动（上一帧深度 OK 就用）；1/2=关/强制用深度。用深度可改善遮挡判断 |
| `DEPTH_TOLERANCE` | 0.1 | 深度比较容差 |
| `VALIDATE_DEPTH` / `VALIDATE_LUMA` / `VALIDATE_STATIC` | 1 / 0 / 1 | 各类校验，关掉更快但更易出错 |
| `MOVING_HISTORY` | 0 | 0/1/2，>0 时对"动着的静止物"丢弃历史，减少拖影 |
| `GEOM_ENABLE` / `CAMERA_MODEL` / `CAMERA_DEPTH` | 0 / 0 / 0 | 几何拟合/相机模型（贵；默认关） |
| `MV_SNAP`, `MV_SCALE`, `MV_SIGN` | 0, 1, (1,1) | MV 对齐/缩放/符号；出现整体漂移时改 |
| `REFINE_SUBPIXEL` | 1 | 亚像素细化（更准，略贵） |
| `MASK_STRENGTH`, `STATIC_*`, `LUMA_TOLERANCE`, `FLOW_NOISE`, `DETAIL_CONTRAST` | 见 preset | 遮罩/静止判定/HUD 保护，影响鬼影与文字清晰度 |
| `RESTORE_*`（第二 technique） | 见 preset | 恢复文字/细节；启用会增加一轮全屏 pass |

### 5.3 预处理器定义（`ReShade.ini [GENERAL]` / preset）

| 定义 | 当前 | 影响 |
|---|---|---|
| `DLSS5_MV_PROVIDER` | 5 | 1 Launchpad / 2 VORT / 3-4 LumeniteFX（1/8 res）/ **5 内置估计器** / 6 texMotionVectors（外部） |
| `RESHADE_DEPTH_INPUT_IS_REVERSED` | 1 | 深度方向 |
| `RESHADE_DEPTH_INPUT_IS_UPSIDE_DOWN` | 未设 | 深度上下翻转；我们已在层里翻好，不要设 |

### 5.4 `dlss5-feed.cfg`（Feeder 本体）

| 键 | 当前 | 影响 |
|---|---|---|
| `mode` | 2 | Feeder 工作模式 |
| `flags` | -1（自动） | DLAA/深度方向/自动曝光等位标志；日志 `feature ready ... flags=0x4a` |
| `preset` | 0（=L） | DLSS 渲染 preset：0=L、11=K、5=E；影响文字/HDR 表现 |
| `work_resolution` | 100 | NR 工作分辨率百分比（只影响 NR，不影响 FX 全屏 pass） |
| `work_upscale` / `work_sharpness` | 0 / 0.3 | NR 输出上采样与锐化 |
| `depth_inverted` | -1 | 自动判断深度方向 |
| `hdr` / `hdr_bridge` / `hdr_paper_white` | -1 / -1 / 203 | HDR 相关 |
| `mv_scale_x/y` | 1.0 | MV 缩放（接外部 MV 时可能要调） |
| `hold_strength` / `hold_tolerance` | 0 / 0.04 | 冻结帧保持（减少闪烁） |
| `reset_every` / `warmup_rebuild` / `rebuild` | 0 / 180 / 0 | 历史重置与重建策略 |

### 5.5 NR（RenoDX add-on，`ReShade.ini [RenoDX.DLSS5]`）

`NRPasses=1`、`NRResolutionScale=1`、`NREnableUpscaling=0`、`NRFollowInputRes=0`、`NRChainedHistory=1`、
`NRChromaClamp=1`、`NRDetailStability=0`、`NRLook*`/`NRModel*`（风格/结构强弱）、`NRIntensity`、`NRPreset`。
性能相关优先看 `NRPasses`、`NRResolutionScale`、`NRCostMeter`/`NRGpuTimers`。

### 5.6 调参建议顺序（画质问题排查）

1. 先确认深度约定（`reversed`/`flip_y`/`RESHADE_DEPTH_INPUT_IS_REVERSED`）——方向反了会全错。
2. 有鬼影：`MOVING_HISTORY>0`、`MV_VALIDATE=1`、`VALIDATE_STATIC=1`、`hold_strength` 调低。
3. 文字/HUD 糊：`RESTORE` technique、`RESTORE_TEXTURE=1`、`STATIC_MIN_CONTRAST`。
4. 远处细节差：`NRDetailStability`、`NRModelStructureSensitivity`、`work_sharpness`。
5. 性能换画质：`MV_PIPELINE=1`（省一次全屏细化）、关 `RESTORE`。

## 6. 未决问题（下一批实验）

1. **`MV_PIPELINE=1` 的成本/画质**：需要 add-on 支持设置 uniform（`set_uniform_value_int`），再热重载。
2. **feed CPU 8–11 ms**：同一场景里从 1.3 ms 涨到 11 ms（12:14 对比 13:03），场景相关；若是渲染线程上的成本，会成为第二瓶颈，值得单独查（`NRCostMeter`/ETW）。
3. **NR 的真实 GPU 时间**：`NRGpuTimers=1` 后读 telemetry，确认它在 21 ms 里占多少。
4. **真 MV 路线**：本次 A/B 已证明"换 MV 来源"最多值 +8%，优先级降为"画质优化"而非"性能优化"。

## 7. 复现命令

```powershell
# 测某一组（运行中，无需重启；12 s 稳定 + N 秒窗口）
powershell -NoProfile -ExecutionPolicy Bypass -File _stage\tmp\ab_mv.ps1 -Provider 5 -Seconds 40
powershell -NoProfile -ExecutionPolicy Bypass -File _stage\tmp\ab_mv.ps1 -Provider 0 -Seconds 40
# 注意：删掉 MV_PROVIDER 文件不会恢复，必须显式写回 5
```
