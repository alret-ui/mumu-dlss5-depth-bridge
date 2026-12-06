# 11 · 证据索引（关键数字 ↔ 本地证据）

> 本仓库**不公开**原始证据（游戏截图/录像/日志体积大且含游戏版权内容）。下表用于说明每个关键数字/结论在本地工作区里对应哪份文件，方便复现者核对或作者回溯。
> 占位符：`<workspace>` = 本地工作区根目录；`<MUMU_DIR>` = 模拟器 Hypervisor 目录（含 ReShade 部署文件）。

## 1. 里程碑证据

| 结论 | 本地证据 |
|---|---|
| Gate 0：ReShade 以 `dxgi.dll` 注入成功 | `<workspace>/evidence/gate0/GATE0.md` |
| Gate 1 FAIL：D3D11 无游戏 draw/深度全 0 | `<workspace>/evidence/gate1-probe/PROBE_RESULTS.md`、`<workspace>/evidence/gate1/FINDINGS.md` |
| 三条死路（D3D11 / Vulkan 层 / 收 HAL） | `<workspace>/docs/refs/` 与 `<workspace>/history/2026-12-04_Gate1_depth_deadends.md`、`<workspace>/evidence/gate1-probe/VULKAN_GLES_ROUTES.md` |
| M0：层加载、2 device、深度在 devId=2 | `<workspace>/evidence/m0/M0_RESULTS.md`、`vk_shim_full.log` |
| M1：深度 1632×920、reversed-Z、Y 翻转、人工确认 | `<workspace>/evidence/m1/M1_RESULTS.md`、`M1_depth_1632x920_img14_flip_stretch.png` |
| M2：shm 桥 + DEPTH 覆盖，Feeder probe 非零 | `<workspace>/evidence/m2/M2_RESULTS.md`、`M2_shm_depth_live*.png` |
| M3：47–48 fps、两处根因修复 | `<workspace>/evidence/m3/M3_PERF.md`、`ab_*.txt` |
| M4：FX 16 ms 地板、80 pass、MV 估计器 A/B | `<workspace>/evidence/m4/fx_pass_table.md`、`fx_pixel_budget.md`、`ab_mv_*.txt` |
| M5：S0 试验、E1 批次、分辨率发现 | `<workspace>/evidence/m5_quality/TRIALS.md`、`BASELINE.md`、`cold_batch_E1_max_strength.md`、`guest_config/RESOLUTION_SCALE_TEST.md` |

## 2. 关键数字

| 数字 | 来源 |
|---|---|
| 深度格式/尺寸 `D24_UNORM_S8_UINT 1632×920` | `evidence/m1/M1_RESULTS.md`、`evidence/m2/M2_RESULTS.md` |
| 改配置后深度 `1920×1080` | `evidence/m5_quality/guest_config/RESOLUTION_SCALE_TEST.md`（含操作步骤与验证） |
| shm 结构：4KB header + 2×8,294,400B 槽 | `probe/vk_depth_shim/vk_layer.c` 常量、`_stage/tmp/dump_shm.py` |
| 桥 0.75–0.82 ms/帧 | `evidence/m3/M3_PERF.md` |
| gfxstream 慢回读 6MB≈19ms / WC 内存读 24.7ms | `docs/PERF_pipeline.md`、`evidence/m3/M3_PERF.md` |
| 基线 47–48 fps | `evidence/m3/M3_PERF.md`、`evidence/m5_quality/baseline/S0_perf.csv` |
| FX 15.9–16.1 ms、MV provider A/B | `docs/PERF_dlss5_feed.md`、`evidence/m4/ab_mv_*.txt` |
| 4K 窗口 3381×1902 → 45.7ms/18.7fps | `docs/PERF_pipeline.md` |
| resolutionScale 1.0→1.18、+38% 像素 | `evidence/m5_quality/guest_config/RESOLUTION_SCALE_TEST.md` |
| 画质静态 A/B 指标（C1 +111%、B1b +19% 等） | `evidence/m5_quality/TRIALS.md` |
| 运动视频用户反馈（A/B/C/D 组） | `evidence/m5_quality/VIDEOS.md`、`videos/*.timeline.txt`（本仓库不公开） |
| E1 最高强度/NR 被否与回滚 | `evidence/m5_quality/cold_batch_E1_max_strength.md`、`config_20261206_pre_nr/` |
| add-on v4 崩溃事故 | `evidence/m5_quality/INCIDENT_20261205_addon_v4_crash.md` |

## 3. 代码与工具的对照

| 结论/机制 | 代码位置 |
|---|---|
| 深度图登记/过滤/storeOp/回读/发布 | `<workspace>/probe/vk_depth_shim/vk_layer.c` → 本仓库 `src/vk_depth_shim/vk_layer.c` |
| shm → R32F → `DEPTH` 绑定 | `<workspace>/probe/reshade_depth_bridge/addon.cpp` → `src/reshade_depth_bridge/addon.cpp` |
| 遥控标记文件协议 | `_stage/tmp/quality_ctl.ps1`、`tools/quality_ctl.ps1`、`docs/REMOTE_CONTROL.md` |
| shm dump | `_stage/tmp/dump_shm.py` → `tools/dump_shm.py` |
| 性能 A/B | `_stage/tmp/ab_perf.ps1` → `tools/ab_perf.ps1` |
| 录屏/截图 | `_stage/tmp/record.ps1`、`nv_record.py`、`quality_capture.py` → `tools/` |

## 4. 未公开内容清单（有意排除）

- `evidence/` 下所有截图、深度 PNG、录屏 mp4（体积 + 游戏版权）。
- `docs/refs/` 里的原始 prompt docx 与外部文章全文（第三方版权/个人信息）。
- DSH 会话原始记录（`*.jsonl.zstd`）与 `_stage/` 工具链、`assets/` 第三方安装包。
- 部署现场快照（`config_before/`、`config_20261206_pre_nr/`）仅保留在本地，仓库只包含脱敏后的示例。
