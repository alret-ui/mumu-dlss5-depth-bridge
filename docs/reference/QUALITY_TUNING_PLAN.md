# 下一阶段：画质调参计划（M3 收口）

> **发布副本说明**：本文是工作区原文的脱敏副本（2026-12-06），保留原文结构与结论。`<workspace>` = 原工作区根目录，`<MUMU_DIR>` = MuMu Hypervisor 目录，`<MUMU_ROOT>` = MuMu 安装根目录，`<USER>` = 已脱敏的 Windows 用户名。文中 `probe/`、`evidence/`、`_stage/`、`docs/` 是原工作区目录结构；发布仓库中对应实现位于 `src/`、`tools/`、`configs/`、`docs/`。

> 2026-12-05 13:30 整理。前置：深度桥已打通且性能达标（47–48 fps = 基线），**M3 只剩画质验收与调参**。
> 相关：[PERF_dlss5_feed.md](PERF_dlss5_feed.md)（参数速查 §5、瓶颈 §2）、[REMOTE_CONTROL.md](REMOTE_CONTROL.md)（怎么改参数）、
> [PERF_pipeline.md](PERF_pipeline.md)（分辨率契约，画质对比必须在最后做，否则缩放会干扰判断）。

---

## 1. 目标与验收标准

**目标**：把 DLSS5-Feeder 的画面调到"可接受/更好"，且**性能不回退 >5%**（基线 47–48 fps）。

**验收（只由人判，这是用户规则）**：
1. 用户按 §7 的场景清单逐项给出结论：`正常 / 重影 / 闪烁 / 发虚 / 文字糊 / 其他`；
2. 所有"改前/改后"都要有 **同场景、同视角、同窗口尺寸** 的截图对比；
3. 通过后把最终参数固化进 `ReShadePreset.ini` / `dlss5-feed.cfg` / `ReShade.ini` 并记录到 `evidence/m5_quality/RESULT.md`。

## 2. 当前基线快照（2026-12-05 13:13）

| 层 | 项 | 值 |
|---|---|---|
| 深度桥 | 层/ADDON | 层 164,423 B（m8）/ add-on 286,113 B（v3） |
| 深度桥 | 共享内存 | `Local\DLSS5DepthShim`，R32F 1632×920，`reversed=1`、`flip_y=0`（层已翻转） |
| 深度桥 | 标记 | `DEPTH_SIZE=1632x920`、`MV_PROVIDER=5`、`COPY_VIA_DEVICE=on`、`COPY_ROWS=0`、`CAPTURE_EVERY=1`、`ENABLE`/`FORCE_STORE_DEPTH`/`SHM` 在 |
| 深度桥 | 成本 | `发布 0.76 ms/帧`，抓取 48.5 fps |
| Feeder | 性能 | 48.5 fps，`feed GPU 15.7 ms`、`feed CPU 10.7 ms`，stalls 0 |
| Feeder | 深度探针 | `min 3.9e-05 / max 0.0329 / variance 1.39e-04`（实时变化） |
| Feeder | MV 探针 | `mean 0.017 px, 98% non-zero` |
| ReShade | preset 预处理 | `RESHADE_DEPTH_INPUT_IS_REVERSED=1`、`DLSS5_MV_PROVIDER=5`（*注意：后者是遥控写进去的*） |
| ReShade | 关键 uniform | `MV_PIPELINE=0`、`MV_VALIDATE=1`、`MV_CONSISTENCY=1.4`、`REFINE_SUBPIXEL=1`、`MOVING_HISTORY=0`、`DEPTH_USE=0`、`DEPTH_TOLERANCE=0.1`、`VALIDATE_DEPTH=1`、`VALIDATE_STATIC=1`、`GEOM_ENABLE=0`、`CAMERA_MODEL=0`、`CAMERA_DEPTH=0`、`MASK_STRENGTH=1`、`STATIC_*` 见 preset |
| Feeder | cfg | `mode=2`、`flags=-1`（自动，日志里 `flags=0x4a`）、`preset=0`(=L)、`work_resolution=100`、`work_upscale=0`、`work_sharpness=0.3`、`depth_inverted=-1`、`hdr=-1`、`hdr_bridge=-1`、`hdr_paper_white=203`、`mv_scale_x/y=1`、`hold_strength=0`、`hold_tolerance=0.04`、`reset_every=0`、`warmup_rebuild=180`、`rebuild=0` |
| RenoDX | NR | `NRPasses=1`、`NRResolutionScale=1`、`NREnableUpscaling=0`、`NRFollowInputRes=0`、`NRChainedHistory=1`、`NRChromaClamp=1`、`NRDetailStability=0`、`NRIntensity=1`、`NRPreset=0` |
| 环境 | 窗口 | 表面 1950×1098（**调画质必须保持这个尺寸**；不要全屏/最大化） |

## 3. 调参分层（先修错，再调风格）

| 层 | 改哪里 | 需要重启？ | 影响面 |
|---|---|---|---|
| L1 深度约定 | `RESHADE_DEPTH_INPUT_IS_REVERSED`、`RESHADE_DEPTH_INPUT_IS_UPSIDE_DOWN`、Feeder `depth_inverted`、桥的 `reversed`/`flip_y` | 改 ini/preset 需重启；桥标记不需要 | 方向错 = 全错，第一优先 |
| L2 FX uniform | `ReShadePreset.ini [DLSS5_Feed.fx]`（推荐改成 add-on uniform 遥控） | 需要 reload（遥控可热） | 鬼影/细节/文字 |
| L3 预处理器 | `DLSS5_MV_PROVIDER`、`RESHADE_DEPTH_*` | 遥控可热 | MV 来源（性能/画质） |
| L4 Feeder cfg | `dlss5-feed.cfg` | 改后需重启游戏/模拟器 | DLSS 契约、HDR、保持/锐化 |
| L5 NR 参数 | `ReShade.ini [RenoDX.DLSS5]` | 需重启 | 风格/细节/性能 |

## 4. 实验矩阵（按顺序做，每项单独记录）

> 每项：改 → 稳定 10 s → 用户看 → 记录 `before/after` 截图与结论 → 回滚或保留。
> 改前统一备份：`ReShadePreset.ini.bak-q-YYYYMMDD`、`dlss5-feed.cfg.bak-q-YYYYMMDD`、`ReShade.ini.bak-q-YYYYMMDD`。

### A. 深度约定与深度使用（最基础）

| 编号 | 改动 | 预期 | 风险 |
|---|---|---|---|
| A1 | 视觉校验：`dump_shm.py` 出深度 + `adb screencap` 出游戏画面，确认近/远、上下方向一致 | 建立"桥→Feeder"方向基准 | 无 |
| A2 | `DEPTH_USE` 0（自动）→ 2（强制使用深度） | 遮挡/远景处理更准，边缘更干净 | 若深度与本帧不同步会闪 |
| A3 | `DEPTH_TOLERANCE` 0.1 → 0.05 / 0.2 | 深度比较松紧，影响"同一表面"判定 | 过紧会误判、过松会粘滞 |

### B. 鬼影 / 拖影（最影响观感）

| 编号 | 改动 | 预期 | 风险 |
|---|---|---|---|
| B1 | `MOVING_HISTORY` 0 → 1（→2） | 移动物体丢历史，减少拖尾 | 可能引起闪动 |
| B2 | `MV_VALIDATE` 1→0、`MV_CONSISTENCY` 1.4→1.0/2.0 | 放宽/收紧 MV 校验 | 放太宽会引入坏 MV |
| B3 | Feeder `hold_strength` 0→0.1/0.2、`hold_tolerance` 0.04→0.06 | 冻结保持，减闪烁 | 太高变卡顿感 |
| B4 | `STATIC_MIN_CONTRAST`、`ZERO_BIAS`、`STATIC_HYSTERESIS` 微调 | 静止检测灵敏度 | 影响文字/边缘 |

### C. 文字 / HUD / 细节恢复

| 编号 | 改动 | 预期 | 风险 |
|---|---|---|---|
| C1 | 启用 `DLSS5_Feed_Restore` technique（+ `RESTORE_*`） | 文字/细纹更接近原始 | 多一轮全屏 pass，掉 1–2 ms |
| C2 | `MASK_STRENGTH` 1→0.5/1.5、`RESTORE_TEXTURE_CONTRAST` 0.012→0.02 | UI 保护强度 | 太高会把画面"抠"掉 |

### D. 细节 / 锐度 / 稳定性（NR 侧为主）

| 编号 | 改动 | 预期 | 风险 |
|---|---|---|---|
| D1 | `NRDetailStability` 0→1/2 | 细节更稳（少噪点跳动） | 可能变"磨皮" |
| D2 | `NRModelStructureSensitivity` 1→1.2/0.8 | 结构保留强弱 | 过高出伪影 |
| D3 | Feeder `work_sharpness` 0.3→0.2/0.5 | 锐化 | 过高有白边 |
| D4 | `REFINE_SUBPIXEL` 1→0 | 省一点 GPU，MV 变粗 | 边缘精度下降 |
| D5 | `MV_PIPELINE` 0→1 | 省一次全屏细化（性能 +），MV 变粗（画质 −） | 需先加 uniform 遥控 |

### E. DLSS 渲染 preset

| 编号 | 改动 | 预期 | 风险 |
|---|---|---|---|
| E1 | `dlss5-feed.cfg preset` 0(L) → 11(K) / 5(E) | 文字/HDR 表现不同（README：L/M 对白字更干净） | 需重启；不同 preset 观感差异需人判 |

## 5. 需要的工具准备（下一会话第一步）

1. **uniform 遥控**（必需）：扩展 `probe/reshade_depth_bridge/addon.cpp`，用
   `enumerate_uniform_variables("DLSS5_Feed.fx", ...)` 按名字找变量 + `set_uniform_value_int/float`，
   标记文件建议：`_stage\shim\UNIFORMS`（内容 `MV_PIPELINE=1;DEPTH_USE=2;...`）。
   → **一次重启**部署（DLL 被映射时无法覆盖，用 `_stage\tmp\deploy_m3.ps1`）。
2. **截图对比**：
   - 宿主最终画面（含 ReShade）：`_stage\tmp\shot.py`（**窗口必须可见、未最小化**）；
   - guest 原始画面（不含 ReShade）：`<MUMU_ROOT>\nx_main\adb.exe exec-out screencap -p > raw.png`；
   - 两者并排看，能区分"游戏本身"与"Feeder 引入的"差异。
3. **证据目录**：`evidence/m5_quality/`（`before_*.png`、`after_*.png`、`RESULT.md`、日志摘录）。
4. **性能守门**：每组改完顺手跑 `_stage\tmp\ab_perf.ps1 -Mode full -Seconds 25`，确认 ≥45 fps。

## 6. 人工验收协议

场景清单（每个场景停 10–15 s，宿主截图 + 观察）：
1. **静止远景**（岩壁/天空/雾）——看远景发虚、色带；
2. **缓慢平移视角**——看鬼影/拖影、边缘抖动；
3. **角色快速移动/战斗**——看拖尾、粒子、HUD 是否糊；
4. **文字/UI**（菜单、对话）——看白字边缘、图标锐度；
5. **HDR/亮部**（爆炸/灯光）——看高光溢出、发灰。

每项结论模板：
```
场景: 静止远景 / 平移 / 战斗 / 文字UI / 高光
现象: 正常 | 重影(位置/程度) | 闪烁(频率) | 发虚(近/远) | 文字糊 | 其他
与改前比: 更好 | 一样 | 更差
```

## 7. 风险与边界

- **不动** ReShade/Feeder 二进制、游戏设置、桌面分辨率；只改它们的 ini/cfg 与我们的 add-on/层。
- 每次改配置**先备份**；`AutoSavePreset=1` 会覆盖 `ReShadePreset.ini`，所以手改该文件后不要随意开关游戏。
- 画质对比必须 **1950×1098 窗口**；全屏/最大化会让 ReShade 分辨率变化，结论不可比（见 [PERF_pipeline.md](PERF_pipeline.md)）。
- 任何"性能换画质"的取舍（`RESTORE`、`MV_PIPELINE`）都要同时记录 fps。
- 深度方向/翻转一旦改动，必须回到 A1 重新校验，否则后面所有观感判断都无意义。

## 8. 交付物

1. `evidence/m5_quality/RESULT.md`：最终参数 + 每组 before/after 截图 + 用户结论；
2. 固化后的 `ReShadePreset.ini` / `dlss5-feed.cfg` / `ReShade.ini` 快照（复制到 `evidence/m5_quality/config_final/`）；
3. HANDOFF 更新（§0 状态、§2.12 画质结论、§6 现场参数）；
4. 如启用/禁用了 technique，同步 `PERF_dlss5_feed.md` §5 的参数表。
