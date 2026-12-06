# 03 · 时间线、里程碑与关键数字

> 本篇回答「做到哪、什么时候、用什么证据」。四段开发会话的详细叙事见 [sessions/](sessions/README.md)；每个数字对应的本地证据文件见 [11-evidence-map.md](11-evidence-map.md)。

## 1. 四段会话（总览）

四段会话由 DSH 在本地记录，**原始记录不公开**；以下 digest 均为脱敏整理。会话时间有交叠（用户常在前一段会话收尾时开下一段）。

| 会话 | 时间（本地） | 主题 | 关键产出 |
|---|---|---|---|
| [S1](sessions/s1-initial-study.md) | 2026-12-04 17:43 → 12-05 08:09 | 读工作区文档、理解 Feeder 任务、输出总结 | 项目认知、环境盘点、方向确认 |
| [S2](sessions/s2-gate1-probes.md) | 2026-12-04 21:20 → 12-05 12:38 | Gate 0/1 取证：D3D11 深度探针、三条死路、转向宿主 Vulkan | Gate1 FAIL 判定、`history/` 复盘、新方向 A1 |
| [S3](sessions/s3-host-vulkan-depth.md) | 2026-12-05 10:03 → 23:02 | M0–M3：宿主 Vulkan 隐式层 + 共享内存 + ReShade add-on | 深度桥打通、性能回到基线、M4 瓶颈分析 |
| [S4](sessions/s4-quality-tuning.md) | 2026-12-05 14:47 → 进行中 | 画质调优 S0、Restore/NR 试验、分辨率发现 | 静态/运动 A/B 数据、用户判定、`resolutionScale=1.18` |

## 2. 里程碑

| 里程碑 | 时间 | 验收标准 | 结果 | 证据（本地） |
|---|---|---|---|---|
| Gate 0 注入 | 2026-12-04 | ReShade 6.8 add-on 以 `dxgi.dll` 注入 `MuMuVMMHeadless.exe`，D3D11 出图 | **PASS** | `evidence/gate0/GATE0.md`、`evidence/gate1/GATE1_VERDICT.md` |
| Gate 1 取深度 | 2026-12-04/05 | D3D11 里能拿到游戏 3D 深度 | **FAIL**：draws=0、12 个深度目标采样全 0；ReShade Vulkan 层跳过无 swapchain 设备；收走 guest Vulkan HAL 后黑屏 | `evidence/gate1-probe/PROBE_RESULTS.md`、`VULKAN_GLES_ROUTES.md` |
| **M0** 隐式层加载 | 2026-12-05 | HKLM 注册的层在 `MuMuVMMHeadless.exe` 里被加载；3 次可复现 | **PASS**：3 instance / 2 device / 0 swapchain；深度在 devId=2（app="Unity"） | `evidence/m0/M0_RESULTS.md` |
| **M1** 抓场景深度 | 2026-12-05 11:01 | 深度 PNG 与游戏截图逐像素对应；候选清单可读 | **PASS**：`D24_UNORM_S8_UINT 1632×920`、reversed-Z、Y 翻转；必须 `FORCE_STORE_DEPTH` | `evidence/m1/M1_RESULTS.md` |
| **M2** 桥打通 | 2026-12-05 11:34–11:39 | shm → add-on → `DEPTH` 绑定；Feeder 深度探针非零且逐帧变化 | **PASS**：首次 `variance 7.81e-05`；add-on 每帧 upload/bind | `evidence/m2/M2_RESULTS.md` |
| **M3** 性能 | 2026-12-05 12:12 | 全链路 ≈ 无桥基线（47–48 fps） | **PASS**：47.1–48.2 fps；桥 0.75–0.82 ms/帧 | `evidence/m3/M3_PERF.md`、`evidence/m5_quality/baseline/S0_perf.csv` |
| **M4** 瓶颈分析 | 2026-12-05 13:08 | 找出 Feeder 内部瓶颈并给优化排序 | FX 有 ~16 ms 地板；MV 估计器不是瓶颈（编译掉后 FX 反升 16.0→17.2 ms） | `evidence/m4/fx_pass_table.md`、`fx_pixel_budget.md`、`docs/PERF_dlss5_feed.md` |
| **M5 S0** 画质 | 2026-12-05 15:25 起 | 参数分层 A/B、可复现对比、用户判定 | **部分**：13 组静态试验 + 运动视频；用户否掉 C1/E1 方向；发现 `resolutionScale` | `evidence/m5_quality/TRIALS.md`、`BASELINE.md`、`cold_batch_E1_max_strength.md` |

## 3. 关键数字

| 指标 | 数值 | 说明 |
|---|---|---|
| 深度图 | `D24_UNORM_S8_UINT`，1632×920（初始）/ 1920×1080（改配置后） | reversed-Z，值域 0–0.0521，samples=1 |
| 游戏 3D 内部分辨率 | 1632×920 = 0.85×1080p；`resolutionScale=1.18` 后 1920×1080 | 改 `GraphicOptionSaveSetting`；+38% 像素 |
| 窗口/交换链 | 初始 1950×1098；实验回滚后 1920×1080 | ReShade 效果按交换链尺寸运行 |
| 桥成本 | 0.75–0.82 ms/帧 | 深度发布，含 CPU 读回/翻转 |
| 基线 fps | 47–48 fps | 1080p、窗口 ≈1080p |
| 慢回读根因 | 6 MB ≈ 19 ms/帧（gfxstream 逐像素回读） | 修复：先拷 device-local 线性缓冲 |
| WC 内存根因 | CPU 读 6 MB ≈ 24.7 ms/帧 | 修复：staging 用 `HOST_CACHED` |
| Feeder FX 地板 | 15.9–16.1 ms（1080p） | 满分辨率 pass 主导，不是 MV 估计器 |
| MV 估计器 A/B | `MV_PROVIDER 5→0`：FX 16.0→17.2 ms，fps 47.9→52.0（+8%） | 估计器不是瓶颈 |
| 4K 窗口代价 | 3381×1902：FX 45.7 ms → 18.7 fps | 成本随交换链像素线性增长 |
| 画质静态指标 | C1 Restore：人物区清晰度 +111%（但用户否掉服装光晕）；B1b `MOVING_HISTORY=2`：+19% | 指标只作参考，审美由用户判 |
| E1 最高强度批次 | NR 全开/Character mask 等 | 用户判定「像滤镜、细节没增加、mask 不稳定」→ 回滚 |

## 4. 失败/事故时间线

| 时间 | 事件 | 处置 |
|---|---|---|
| 12-04 | 三条常规路线全部失败（D3D11 无游戏 / Vulkan 层跳过 / 收 HAL 黑屏） | 判 Gate1 FAIL，写 `history/` 复盘，转向宿主 Vulkan |
| 12-05 M1 | staging 未按候选图尺寸扩容 → 抓到 4096×2048 阴影图越界，MuMu 崩溃 | 按实际尺寸扩容（`staging_ensure`），事故记录 |
| 12-05 M2 | `shm_publish` 与 `capture_finish` 重复自增 frame → 统计日志永不触发 | 修计数，日志口径修正 |
| 12-05 M5 | add-on v4 在 `on_begin_effects` 用 `find_uniform_variable` 撞 vtable → 每 3.2–3.5 s 崩溃循环 | v4.1 改枚举 API + shm ready 门控；事故文档化 |
| 12-05 M5 | 一次性 marker 按值去重，1/2/3 复用被忽略 | 改 epoch-ms 值 |
| 12-05 M5 | 日志 `Wait-Tail` 按字符偏移切 UTF-8 中文 → 误判旧行 | 改字节偏移 |
| 12-06 | 改 `resolutionScale` 后层仍按旧 `DEPTH_SIZE=1632x920` 过滤 → 无捕获 | 热改 `DEPTH_SIZE=1920x1080`，验证深度恢复 |
| 12-06 | E1 最高强度/NR 批次被用户否 → 配置回滚 | 用 `config_20261206_pre_nr` 恢复，hash 校验，重启 MuMu |

## 5. 结论（截至 2026-12-06）

1. **技术目标已达成**：在完全不改 guest、不碰 ReShade/Feeder 二进制的前提下，把宿主 Vulkan 渲染设备的真深度接进了 ReShade/Feeder，性能回到基线。
2. **画质目标未闭环**：S0 只验证了「哪些参数有可测效果、哪些方向被用户否掉」；最终稳定配置尚未定稿（NR/Restore 强度、是否常开 Restore、是否保留 `resolutionScale=1.18` 待定）。
3. **最重要的工程发现**：
   - 「渲染/呈现设备分离」是模拟器 + ReShade 场景的结构性问题，Generic Depth 永远拿不到深度；
   - 跨 API 桥的隐藏成本在模拟器的翻译层（慢回读/内存类型），不在 API 语义；
   - 1080p 下 Feeder 的成本由满分辨率 pass 决定，**分辨率契约**比调参更重要；
   - 游戏自己的配置文件能提高内部分辨率（+38% 像素），性价比远高于继续调 NR。
4. **后续路线**：先做低成本的 L1（宿主层日志找游戏真 MV），再评估 L3（guest 内注入，唯一通往「生成式细节 + 去掉 Feeder 16 ms 开销」的路）；详见 [08-future-directions.md](08-future-directions.md)。
