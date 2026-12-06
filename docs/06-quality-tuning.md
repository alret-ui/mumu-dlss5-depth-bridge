# 06 · 画质调优：S0 参数矩阵、Restore/NR 试验与 resolutionScale 发现

> 主题：深度桥与性能达标之后，把"可接受/更好"落到可复现的 A/B 上：哪些改动被数据支持、哪些被用户否决，
> 以及一个意外发现——改游戏自己的配置文件能真正提高 **3D 内部分辨率**。
> 时间：2026-12-05 17:30 – 2026-12-06 11:10；测试点：S0（峡谷营地）3D 场景，窗口表面 1950×1098（后期 1920×1080）。
> 环境：RTX 5060 8GB、驱动 621.47、MuMu 12（DirectX 模式）、ReShade 6.8 + DLSS5-Feeder、层 m9 + add-on v4.1。
> 来源：`<workspace>/docs/QUALITY_TUNING_PLAN.md`、`<workspace>/evidence/m5_quality/`（TRIALS / BASELINE / DATA_INDEX / cold_batch_E1_max_strength / guest_config）。
> **本地证据（截图、录屏、日志、原始配置）未随本仓库公开**；本文只引用其中的数字、文件名与用户判定，数字 ↔ 证据映射见 [11-evidence-map.md](11-evidence-map.md)。
> 相关：性能模型见 [05-performance.md](05-performance.md)，时间线见 [03-timeline-results.md](03-timeline-results.md)，改参数通道见 [07-remote-control.md](07-remote-control.md)。

---

## 0. 一句话结论

- **M3 交付的默认基线本身就是"可接受"状态**；本轮所有激进改动（Restore 满强度、NR 双 pass、强灵敏度、Character mask）
  都被数据和用户判定否决并回滚。
- `DLSS5_Feed_Restore` 是唯一"静态就能看出"的提升（人物区清晰度 +111%），但把衣服边缘变成一圈光晕，
  用户明确"不能开"；**低强度 Restore 尚未试验**。
- A/B/D 组在 S0 的静止 + 慢速移动强度下难以分辨：**不能据此证明无效，只能说不可复现**。
- 真正有效的清晰度手段是 **提高游戏内部 3D 渲染分辨率**：`GraphicOptionSaveSetting` 的 `resolutionScale 1.0→1.18`
  把 3D 从 1632×920 提到 1920×1080（**+38% 像素**），已验证生效。

## 1. 目标与验收协议

**目标**：把 DLSS5-Feeder（+ RenoDX NR）的画面调到"可接受/更好"，且**性能回退不超过 5%**（基线 47–48 fps，闸门 ≥45 fps）。

**验收规则（项目硬规则：审美只由人判，AI 只给数据）**：

1. 用户按固定场景清单逐项给结论：`正常 / 重影 / 闪烁 / 发虚 / 文字糊 / 其他`；
2. 每个"改前/改后"必须**同场景、同视角、同窗口尺寸**（S0 固定 1950×1098）截图对比；
3. 通过后把最终参数固化进 `ReShadePreset.ini` / `dlss5-feed.cfg` / `ReShade.ini`，并记录到
   `evidence/m5_quality/RESULT.md`（本轮未完成，见 §9）。

**客观指标**（只辅助判断，不替代判断）：

| 指标 | 定义 | 采集 |
|---|---|---|
| 清晰度 | 人物固定区域（1950×1098 坐标 `520,640,500,440`）的 Laplacian 方差均值 | 截图 |
| fps | `dlss5-feed.log` 的 `600 frames` 行（改后 20 s 窗口，`ab_perf.ps1 -Mode full`） | 日志 |
| 性能闸门 | 窗口内最小 fps ≥45 | `ab_perf.ps1 -MinFps 45` |

场景清单（每场景停 10–15 s）：静止远景（岩壁/天空/雾）、缓慢平移视角、角色快速移动/战斗、文字/UI、HDR/亮部。
过程约束：一次只改一项；改前备份（`ReShadePreset.ini.bak-q-*`、`dlss5-feed.cfg.bak-q-*`、`ReShade.ini.bak-q-*`）；
画质对比必须保持 **1950×1098 窗口**（最大化/全屏会改变 ReShade 分辨率，结论不可比，见 [05-performance.md](05-performance.md)）；
`AutoSavePreset=1` 会覆盖手改的 preset；深度方向一旦改动，必须回到 A1 重新校验。

## 2. 基线快照（S0 测试点，2026-12-05 17:31）

| 层 | 项 | 基线值 |
|---|---|---|
| 深度桥 | 共享内存 | `Local\DLSS5DepthShim`，R32F **1632×920**，`reversed=1`、`flip_y=0`，bytes=6005760 |
| 深度桥 | 内容 | `mean 0.017566`、`variance 4.67e-04`、`96.2%` 非零 |
| 深度桥 | 成本 | 发布 **0.73 ms/帧**，抓取 47.1 fps |
| Feeder | 性能 | **47.1 fps**，feed CPU 10.40 ms（49%）、feed GPU 16.58 ms（78%）、stalls 0 |
| Feeder | Depth probe | `min 0.00338438 / max 0.0221894 / variance 7e-05`（随镜头变化，首批抓取 variance 1.02e-03） |
| Feeder | MV probe | `mean 0.000 px / max 0.67 px / 1%` 非零（角色静止时正常；运动基准 0.017 px / 98%） |
| ReShade | 遥控冒烟 | `UNIFORMS_DUMP` OK（69 uniforms / 9 techniques）、`PRESET_COMMIT` 后 `PRESET_DIFF_LINES=0`、`PRESET_RELOAD` 后 `REVERT_OK=1` |
| 窗口 | 表面 | 1950×1098（顶层 2175×1224），`quality_env Verify` → `VERIFY=PASS` |

**A1 深度方向校验（通过）**：深度图的左右/上下与游戏画面一致（无镜像、无翻转），近处地面深度值大、
远景岩壁/天空接近 0，符合 `reversed=1`、`flip_y=0`。A2/A3 及后续所有观感判断都建立在这个基准上。

关键 uniform 现场值：`MV_PIPELINE=0`、`MV_VALIDATE=1`、`MV_CONSISTENCY=1.4`、`REFINE_SUBPIXEL=1`、
`MOVING_HISTORY=0`、`DEPTH_USE=0`、`DEPTH_TOLERANCE=0.1`、`VALIDATE_DEPTH=1`、`GEOM_ENABLE=0`、
`CAMERA_MODEL=0`、`CAMERA_DEPTH=0`、`MASK_STRENGTH=1`、`STATIC_MIN_CONTRAST=0.012`、`STATIC_NOISE=0.003`、
`ZERO_BIAS=0.15`、`RESTORE_STRENGTH=1`；techniques：`DLSS5_Feed=1`、`DLSS5_Feed_Restore=0`。

## 3. 参数分层（先修错，再调风格）

| 层 | 改哪里 | 需重启？ | 影响面 |
|---|---|---|---|
| L1 深度约定 | `RESHADE_DEPTH_INPUT_IS_REVERSED`、`..._UPSIDE_DOWN`、Feeder `depth_inverted`、桥的 `reversed`/`flip_y` | ini/preset 需重启；桥标记不用 | 方向错 = 全错，第一优先 |
| L2 FX uniform | `ReShadePreset.ini [DLSS5_Feed.fx]`（本轮起用 add-on 遥控，可热改） | 热改 | 鬼影/细节/文字 |
| L3 预处理器 | `DLSS5_MV_PROVIDER`、`RESHADE_DEPTH_*` | 热改（reload） | MV 来源（性能/画质） |
| L4 Feeder cfg | `<MUMU_DIR>/dlss5-feed.cfg` | 需重启游戏/模拟器 | DLSS 契约、HDR、保持/锐化 |
| L5 NR 参数 | `<MUMU_DIR>/ReShade.ini [RenoDX.DLSS5]` | 需重启 | 风格/细节/性能 |

## 4. 实验矩阵 A–E

每项流程：改 → 稳定 10 s → 用户看 → 记录 `before/after` 截图与结论 → 回滚或保留。

| 组 | 编号 | 改动 | 预期 | 风险 |
|---|---|---|---|---|
| A 深度 | A1 | 视觉校验方向（dump shm + guest 截图） | 建立方向基准 | 无 |
| A 深度 | A2 | `DEPTH_USE` 0（自动）→ 2（强制用深度） | 遮挡/远景更准 | 深度不同步会闪 |
| A 深度 | A3a / A3b | `DEPTH_TOLERANCE` 0.1 → 0.05 / 0.2 | 收紧/放宽"同一表面" | 过紧误判、过松粘滞 |
| B 鬼影 | B1a / B1b | `MOVING_HISTORY` 0 → 1 / 2 | 运动物丢历史，减拖尾 | 可能闪动 |
| B 鬼影 | B2a / B2b | `MV_VALIDATE` 1→0；`MV_CONSISTENCY` 1.4→2.0 | 放宽/收紧 MV 校验 | 坏 MV/鬼影 |
| B 鬼影 | B3 | Feeder `hold_strength` 0→0.1/0.2、`hold_tolerance` 0.04→0.06 | 冻结保持，减闪 | 太高变卡顿 |
| B 鬼影 | B4 | `STATIC_MIN_CONTRAST`/`ZERO_BIAS`/`STATIC_HYSTERESIS` 微调 | 静止检测灵敏度 | 影响文字/边缘 |
| C 文字/细节 | C1 | 启用 `DLSS5_Feed_Restore` technique | 文字/细纹更接近原始 | 多一轮全屏 pass（-1–2 ms） |
| C 文字/细节 | C2a / C2b / C2c | `MASK_STRENGTH` 1→0.5/1.5；C1 + `RESTORE_TEXTURE_CONTRAST` 0.012→0.02 | UI 保护/纹理对比 | 太高把画面"抠"掉 |
| D 细节/性能 | D1 | `NRDetailStability` 0→1/2 | 细节更稳 | 可能"磨皮" |
| D 细节/性能 | D2 | `NRModelStructureSensitivity` 1→1.2/0.8 | 结构保留强弱 | 过高出伪影 |
| D 细节/性能 | D3 | Feeder `work_sharpness` 0.3→0.2/0.5 | 锐化 | 过高白边 |
| D 细节/性能 | D4 | `REFINE_SUBPIXEL` 1→0 | 省 GPU，MV 变粗 | 边缘精度下降 |
| D 细节/性能 | D5 | `MV_PIPELINE` 0→1 | 省一次全屏细化，MV 变粗 | 需先加 uniform 遥控 |
| E NR/强度 | E1 | 冷改：`NRPasses` 1→2 + 结构/风格/明暗灵敏度 + `NRAutoMask=1` + `work_sharpness` 0.30→0.45（详见 §7） | 推高 NR 强度，看"最多能补出多少内容" | 需重启；实测否决 |

另：原计划还有一项 E（Feeder `preset` 0(L)→11(K)/5(E)，冷改、需重启）——本轮**未做**，只做了上表的 NR 强度 E1。

## 5. 静态 A/B 结果（17:31–17:38，13 组，1950×1098 截图 + 拼图）

清晰度 = 人物固定区域 Laplacian 方差均值；fps 来自 `600 frames` 行（改后窗口）。基线行同时给出全屏 lap_var 参考。

| ID | 改动 | 人物区清晰度 改前→改后 | 变化 | fps | 最终处理 |
|---|---|---|---|---|---|
| — | 基线 | 81.7（**全屏** lap_var，不可与下表直接比） | — | 47.1 | 基线 |
| A2 | `DEPTH_USE` 0→2 | 75.2 → 75.1 | ~0 | — | 运动组未见差异 → 保持默认 |
| A3a | `DEPTH_TOLERANCE` 0.1→0.05 | 74.0 → 73.8 | ~0 | — | 同上 → 保持默认 |
| A3b | `DEPTH_TOLERANCE` 0.1→0.2 | 74.7 → 74.1 | ~0 | — | 同上 → 保持默认 |
| B1a | `MOVING_HISTORY` 0→1 | 74.2 → 76.7 | +3.4% | — | 与 B1b 同组，未保留 |
| B1b | `MOVING_HISTORY` 0→2 | 73.8 → 87.8 | **+19%** | — | 运动组"几乎没区别" → 保持默认 |
| B2a | `MV_VALIDATE` 1→0 | 73.7 → 73.4 | ~0 | — | 保持默认 |
| B2b | `MV_CONSISTENCY` 1.4→2.0 | 72.3 → 73.1 | ~0 | — | 保持默认 |
| C1 | 启用 `DLSS5_Feed_Restore` | 73.4 → **154.8** | **+111%** | 45.2（-4.6%，闸门 PASS） | **否决（衣服光晕）** |
| C2a | `MASK_STRENGTH` 1→0.5 | 75.1 → 73.5 | ~0 | — | 保持默认 |
| C2b | `MASK_STRENGTH` 1→1.5 | 75.0 → 75.6 | ~0 | — | 保持默认 |
| C2c | C1 + `RESTORE_TEXTURE_CONTRAST` 0.012→0.02 | 156.3 → 169.8 | +8.6% | — | 依附 C1，随 C1 否决 |
| D4 | `REFINE_SUBPIXEL` 1→0 | 74.4 → 72.8 | ~0 | 47.5（PASS） | 用户"没感觉" → 保持默认 |
| D5 | `MV_PIPELINE` 0→1 | 74.3 → 73.0 | ~0 | 47.4（PASS） | 同上 → 保持默认 |

读法：**A2/A3/B2/C2/D4/D5 在静止画面没有可测差异**（这类参数主要影响运动/遮挡，必须运动 A/B）；
B1b 与 C1 是静止画面就能看出的两组：C1 提升最大但吃 4.6% 帧率、且被用户判为光晕来源。
注：静态截图对比会被"角色待机动画 + 时间累积状态"干扰，同组 before/after 取景会有 1–2 px 漂移，
所以结论以固定裁剪区指标 + 用户观感为准，不能只看整图；所有改动事后都已还原并 `quality_ctl -Action Revert` 校验。

## 6. 运动组、视频批次与用户判定

### 6.1 数据批次

| 项 | 内容 |
|---|---|
| 视频 | **10 个**（9 组运动 A/B + 1 个运动基线），4K 全桌面录制（H.264 ~63 Mbps），15–19 s/段，共约 **1.29 GB** |
| 结构 | `0–2.5 s 基线 → 切换 → 约 7 s 生效（对比重点）→ 还原 → 结尾基线`，切点在同名 `.timeline.txt` |
| 补充截图 | 8 组 × 3+3 张（17:43–17:45 用户移动中热切换抓拍）：A2/A3a/A3b/B1b/B2a/B2b/D4/D5 |
| 覆盖 | A2、A3a、A3b、B1b、B2a、B2b、D4、D5、C1；B1a 只有静态截图 |
| 已删除 | 17:56–17:59 录的 9 个"静止组"视频（录制时用户仍在移动，不满足静止对比前提，属无效数据，共 1.23 GB） |
| 证据总量 | 整个数据集 **134 张截图**（含基线/运动补充连拍）+ **10 个视频**，约 1.59 GB；**本地未公开，本文只引用文件名与数字** |

### 6.2 用户判定（原话归纳）

| 组 | 用户观察 | 处理 |
|---|---|---|
| **A（深度）** | "使用深度确实有一定好处，但**淡白色石头与云雾的交界始终有闪烁**" | 深度使用保留默认 `DEPTH_USE=0`；交界闪烁记入未决项 |
| **B（鬼影/时域）** | "几乎没区别，**移动速度没有快到鬼影的地步**"（无法复现） | 保持默认，等战斗/冲刺等更快运动再验 |
| **C1（Restore）** | "给**衣服上了一群光晕**，不能开" | **否决**，technique 保持关闭 |
| **D（细化/pipeline）** | "没感觉" | 保持默认（D4/D5 也过性能闸门，但没有保留理由） |

补充：用户对默认配置的整体评价是"**找不到多少问题**"（当时 51.2 fps、feed CPU 1.2 ms、feed GPU 15.0 ms、NR 单帧 GPU ≈10.5 ms）；
也明确表示**不喜欢人物的塑胶感**，希望把调参重点放在**环境细节**而不是人物。

### 6.3 机制解释（为什么这样调）

- **石头/云雾交界闪**：云雾/薄雾不是几何体——深度图里它后面是石头，它在原地变形，MV 描述不了它；
  同时淡白色低对比区域低于 FX 静止判定门槛（`STATIC_MIN_CONTRAST=0.012`）会**弃权**、直接采用 provider 的 MV，
  于是逐帧 MV 抖动 → 闪。可试（本轮未做）：调低 `STATIC_MIN_CONTRAST`、调高 `STATIC_NOISE`、调高 `ZERO_BIAS`/`STATIC_BIAS`、
  开 `RESTORE_VOLATILE`（需 Restore）、实验性 `GEOM_ENABLE=1`。
- **C1 衣服光晕**：Restore 用了默认"全开"——`RESTORE_STRENGTH=1.0`（满强度）、`RESTORE_TEXTURE=1`（移动细纹理）、
  `RESTORE_VOLATILE=1`（飘动/半透明），把模型平滑掉的细纹理按输入原样贴回，刺绣/布料纹/丝带边缘就出现高频"镶边/光圈"。
  可试的**环境向弱配置**（本轮未做）：`RESTORE_STRENGTH=0.3–0.5`、`RESTORE_SCOPE=1`、`RESTORE_WHAT=0`、
  `RESTORE_WIDTH=1.0–1.25`、`RESTORE_TEXTURE=0`、`RESTORE_VOLATILE=0`。

## 7. E1：NR"最高强度"冷测（2026-12-06 09:54）

用户诉求："先试试更高强度的环境与人物，看看最多能猜出多少内容。" 模拟器关闭时改配置，改完重启（NR 参数不能热改），
改前备份到 `evidence/m5_quality/config_20261206_pre_nr`（含哈希）。

| 文件 | 键 | 原值 | 新值 | 依据（add-on 内嵌文案） |
|---|---|---|---|---|
| `ReShade.ini [RenoDX.DLSS5]` | `NRIntensity` | 1 | 1（不变） | "1 is the default and **maximum**" → 全局强度已到顶 |
| 同上 | `NRPasses` | 1 | **2** | 再跑一遍 NR，每 pass 多一份 GPU 时间 |
| 同上 | `NRModelStructureSensitivity` | 1 | **1.4** | 对细结构/表面细节重塑更强 |
| 同上 | `NRModelStyleSensitivity` | 1 | **1.2** | 风格方向更强 |
| 同上 | `NRModelToneSensitivity` | 1 | **1.2** | 局部明暗重塑更强 |
| 同上 | `NRAutoMask` | 0 | **1** | 打开自动 Character mask（整体亮度约 ±2%） |
| 同上 | `NRSkinIndependent` | 1 | **0** | 让 Structure=1.4 也作用到人物皮肤 |
| `dlss5-feed.cfg` | `work_sharpness` | 0.30 | **0.45** | Feeder 输出锐化更强 |

预期：细节更"实"；`NRPasses=2` 多花 ~10 ms GPU（51 fps → 大约 35–40 fps）；halo/暗边更强。

**用户实测结果（2026-12-06 10:38）**：

- **细节没有明显补全**：结构/纹理没有被"补"出更多内容。
- 最明显的变化是**光影/色彩**：像加了一层改颜色的滤镜，画面**没那么鲜艳**。
- **人物识别不稳定**：偶尔只给腿加阴影、脸没有 → 两个肤色，观感诡异。
- 用户判断残影"可能真不是 DLSS 的锅"（关掉 DLSS 后残影仍在）。

**结论：E1 否决，已回退**到 `config_20261206_pre_nr`（哈希校验一致）并重启 MuMu。

机制（写给后续）：这套 NR 是**时域修复/重整型**网络，不是生成式补全——它用历史帧和运动向量做平滑/重建，
不会凭空猜出输入里没有的细节；游戏大量使用**预烘焙贴图**，没有可供"推测"的新信息。强度推高时最先被放大的
不是细节，而是模型的**色调/明暗重塑**（Tone/Style + 2 个 pass 叠加）→ 像滤镜、变淡；Character mask 在遮挡/光照
复杂时会局部失效，不建议开。"生成式补细节"需要进渲染管线（见 [08-future-directions.md](08-future-directions.md)）。

## 8. 意外发现：`resolutionScale` 与真正的清晰度来源

### 8.1 先证伪：提高模拟器分辨率 ≠ 提高游戏渲染分辨率

先把模拟器设备抬到 **2240×1260**（窗口表面 2241×1260，比 1950×1098 多 32% 像素）进 3D 场景：层抓到的深度**仍是 1632×920**
（游戏按固定内部分辨率渲染再放大）。结果：**画质没提升**（3D 内容还是那个分辨率，只是放大到更大窗口），
`feed GPU 20.4 ms`、**37.6 fps**（之前 ~51 fps）——多处理 32% 的像素，信息没变多。随后回滚到 1920×1080。

### 8.2 再验证：改 guest 配置文件有效

游戏配置文件（guest）：

```
/sdcard/Android/data/com.hypergryph.exastris/files/GraphicOptionSaveSetting
```

字段 `customSettingData.resolutionScale`：**1.0 → 1.18**（只改配置文件，没动游戏设置菜单；原文件已备份）。

| 项目 | 改前 | 改后（`resolutionScale=1.18`） |
|---|---|---|
| 游戏 3D 渲染 | **1632×920**（=1920×1080 的 0.85 倍，游戏内 TAAU 上采样） | **1920×1080**（**+38% 像素**，线性 +17.6%） |
| 深度桥 | `DEPTH_SIZE=1632x920` | 热切到 **`DEPTH_SIZE=1920x1080`**，shm 头部 `1920×1080 R32F reversed=1 flip_y=0` |
| 窗口表面 | 1950×1098（模拟器缩放） | **1920×1080（与游戏 1:1，无缩放）** |
| 帧率 | ~50 | **~49–51（这个场景没掉）** |
| 深度探针 | — | `variance 4.2e-04`、`62%` 非零、实时；Feeder 报 `depth source: 1920x1080 ... the right size` |

### 8.3 与窗口/交换链契约的关系

- 清晰度由**游戏内部 3D 渲染像素**决定，不是模拟器窗口大小：窗口拉大只会让 ReShade 处理更多像素（**更慢**），
  不增加信息（§8.1 的 2240×1260 实验）。
- 分辨率提高后，**契约仍然成立**：交换链（窗口表面）仍应等于游戏原生输出（现在 1920×1080），
  否则 ReShade 的 FX 成本按交换链像素线性上涨（见 [05-performance.md](05-performance.md)）。
- 深度桥的单槽上限**正好是 1920×1080（8,294,400 B = SLOT_MAX）**，当前尺寸**已用满**；
  再往上（如 `resolutionScale` 1.3 → 约 2176×1224）必须同时重建层/add-on 的槽位（`DLSS5_SHM_SLOT_MAX` / `kSlotMax`）
  与 `dump_shm.py` 的 SLOT_MAX，重启部署，且共享内存与拷贝开销随像素数上升。
- 游戏可能在退出/改设置时**重写该文件**把 `resolutionScale` 钳回允许值，届时需重新写入。

### 8.4 复现/回滚

```powershell
# 备份（已在 evidence/m5_quality/guest_config/，文件名 GraphicOptionSaveSetting.bak_20261206.json）
adb pull /sdcard/Android/data/com.hypergryph.exastris/files/GraphicOptionSaveSetting backup_GraphicOptionSaveSetting.json
# 写入 1.18（本地改好 JSON 后）
adb push new_GraphicOptionSaveSetting.json /sdcard/Android/data/com.hypergryph.exastris/files/GraphicOptionSaveSetting
# 回滚：同 push 用备份覆盖；或游戏内设置里改一次画质（会重写该文件）
```

注意：此时窗口是 **1920×1080**（不是最初的 1950×1098 对照契约），做历史画质对照时不能跨两者比较；
首次进场景时 shm 短暂全平 / Mapping 打开失败是加载瞬态，进入 3D 场景后自动恢复。

## 9. 结论与未完成项

**结论**

1. **默认基线（M3 交付参数）就是当前最佳可用状态**：所有激进改动（Restore 满强度、NR 2 pass、强灵敏度、Character mask）
   弊大于利，已全部回滚；用户对默认配置"找不到多少问题"。
2. Restore 满强度是唯一静态可见的大提升（清晰度 +111%），但产生衣服光晕、且 -4.6% 帧率 → 否决；**低强度 Restore 是仍未试的中间档**。
3. A/B/D 组在 S0 的静止 + 慢速运动强度下不可分辨：**不等于无效，只是不可复现**；要下结论需要更快运动/战斗场景。
4. 清晰度的正确杠杆是**提高游戏内部 3D 渲染分辨率**（`resolutionScale` 1.0→1.18，1632×920→1920×1080，+38% 像素）；
   模拟器窗口/设备分辨率只增加 ReShade 成本。
5. 宿主侧 NR/Restore 只能"少丢、少闪、稳边"，不能"多补内容"（E1 实测 + 机制分析）。

**未完成项**

| 项 | 状态 | 下一步 |
|---|---|---|
| **S0 收尾** | `RESULT.md` 未产出、`config_final/` 为空、最终"不录屏性能验收"未跑、preset commit 未做 | 固化最终参数 + 快照 + 写 RESULT + 回填 05/HANDOFF |
| **泛化验证** | 只测 S0 单个场景（营地/峡谷），未覆盖战斗、文字 UI、HDR、其他地图/存档 | 按 §1 场景清单逐项验，再判断参数是否通用 |
| **NR / Restore 未决** | 低强度 Restore（0.3–0.5 + `SCOPE=1` + `TEXTURE=0` + `VOLATILE=0`）未试；NR 的 `NRIntensity`/`NRDetailStability`/`NRModelSkinSensitivity`/halo 抑制未试；`work_sharpness=0.4` 冷改未做 | 每项一次重启，用 [07-remote-control.md](07-remote-control.md) 的遥控 + 录屏，逐项用户判定 |
| 岩石/云雾交界闪烁 | 未解决（A 组遗留） | 试 `STATIC_MIN_CONTRAST` / `STATIC_NOISE` / `ZERO_BIAS` / `GEOM_ENABLE` 组合 |
| E1 | 否决并回滚（哈希一致） | 不再用"推强度补细节"这条路 |
| `resolutionScale` 固化 | 1.18 已生效，但未写入正式基线快照；`config_final/` 未生成 (待核对) | 用户确认后固化（并重测桥成本）或回滚 |
| L1 真 MV 探测 | 未开始 | 方案见 [08-future-directions.md](08-future-directions.md) |

> 本文所有截图/录屏/日志/原始配置都在本地证据目录（`<workspace>/evidence/m5_quality/`），**未随公开仓库发布**；
> 需要复核时按 [11-evidence-map.md](11-evidence-map.md) 的映射找回对应文件。
