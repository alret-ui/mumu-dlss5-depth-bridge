# 历史：Gate 0 / Gate 2 / Gate 3 / Gate 4 记录（2026-12-04）

> **发布副本说明**：本文是工作区原文的脱敏副本（2026-12-06），保留原文结构与结论。`<workspace>` = 原工作区根目录，`<MUMU_DIR>` = MuMu Hypervisor 目录，`<MUMU_ROOT>` = MuMu 安装根目录，`<USER>` = 已脱敏的 Windows 用户名。文中 `probe/`、`evidence/`、`_stage/`、`docs/` 是原工作区目录结构；发布仓库中对应实现位于 `src/`、`tools/`、`configs/`、`docs/`。

> 归档文档。Gate 1（深度）的失败过程见 `2026-12-04_Gate1_depth_deadends.md`。
> 用途：复盘"注入/身份/画质/性能"各 Gate 在旧的 D3D11 架构下到了什么程度，避免重新摸索。

## 1. Gate 0 — 注入可行性：PASS（2026-12-04 20:01）

| 判据 | 结果 | 证据 |
|---|---|---|
| 找到真正创建交换链并占 GPU 的进程 | 通过 | GPU Engine 计数器：pid 2516 `MuMuVMMHeadless` = 35.1%，其余 ≤1% |
| ReShade 完整版（含 add-on）挂载成功 | 通过 | `dxgi.dll` 6.8.0.2155 → `MuMuVMMHeadless.exe`，ReShade.log "Initialized." |
| 识别图形 API | D3D11（FeatureLevel `b100` = 11_0） | ReShade.log `D3D11CreateDevice ... FeatureLevels = 4` |
| 交换链 | 1920×1080, R8G8B8A8_UNORM, BufferCount=1, SwapEffect=1 | ReShade.log `CreateSwapChainForHwnd` dump |
| 截图含水印 | 通过 | `evidence/gate0/reshade_watermark_1920x1080.png` |
| 面板可开 | 用 Preset 自动加载替代按键（输入可能不经过 Win32） | — |

关键事实：
1. 注入目标：`<MUMU_DIR>\MuMuVMMHeadless.exe`（**不在** `<MUMU_ROOT>` 下；D 盘 `nx_device\12.0\device\` 只放 ANGLE 运行时 `libRenderer/libEGL/libGLESv2` 与 `d3dcompiler_47`）。
2. DirectX 模式 = ANGLE on D3D11（`libEGL`/`libGLESv2` + `d3d11.dll` + `dxgi.dll`）。
3. MuMu 实例索引是 **1**；adb `127.0.0.1:16416`。
4. 该进程创建 **两个交换链** → 两个 ReShade runtime：`ReShade.ini`（1920×1080 游戏画面，**要配的那个**）、`ReShade2.ini`（100×100 → 576×324 辅助预览）。
5. 宿主窗口截图可行（`PrintWindow(main_wnd)`），Gate 3 的 A/B 图不需要 OBS。

注入方式：从 `ReShade_Setup_6.8.0_Addon.exe`（.NET PE + 尾部 zip）提取 `ReShade64.dll` 改名 `dxgi.dll` 放入 Hypervisor 目录。回滚：删 `dxgi.dll` + `ReShade*.ini/log` 后重启模拟器。
证据：`evidence/gate0/GATE0.md`、`evidence/gate0/install_reshade_as_dxgi.ps1`、`evidence/gate0/ReShade.log`。

## 2. 组件补齐与驱动升级（Gate 1 前的前置条件）

- 初始驱动 **610.88**：Feeder 报 `NGX feature requirements: feature 18 ... 0xBAD0000C (OutOfDate)`，DLSS 5 神经渲染不可用；要求 ≥ **616.56**（Windows 编号）。
- 缺失文件：`nvngx_dlssnr.dll`（NGX 神经渲染运行时）、`nvngx_dlss.dll`（DLSS 超分运行时）、`renodx-dlss5*.addon64`（神经消费者）。
- 处理结果：驱动升级到 **621.47**；三个文件补齐（`assets/` 与 `_stage/dl/` 有安装包）；Feeder 首次成功：
```
[feed] building: 1920x1080 work resolution (100%) -> 1920x1080 backbuffer R8G8B8A8_UNORM
       (mv R16G16_FLOAT, depth R32_FLOAT, depth reversed=1, feature level 11_1)
[feed] feature ready: 1920x1080 DLAA, flags=74 (SDR MVLowRes DepthInverted AutoExposure),
       depth R32_FLOAT (reversed), mv R16G16_FLOAT
[feed] frame 37800 delivered (1920x1080 at 100% -> 1920x1080)
```

## 3. Gate 2 — identity / 接线：PASS（旧架构下）

证据 `evidence/gate2/STATUS_2122.md`（2026-12-04 21:32，驱动 621.47）：
- DLSS 5 神经渲染特征创建成功并持续出帧（48,000+ 帧）。
- 帧时间约 19.5 ms/帧（≈51 fps）：feed CPU ≈9.5 ms、feed GPU ≈15.2 ms。
- 显存本进程约 1.4–2.3 GB / 7.1 GB 预算。
- 运动矢量：内置估计器工作；场景内 mean 0.02–0.04 px、max 1.4–2.3 px、13–67% 非零。
- ReShade 叠加层可通过 PostMessage 打开；鼠标输入需临时清除渲染窗口 `WS_DISABLED`。
- **未通过项**：Depth probe 场景内仍全 0（细节见 Gate 1 归档）。

## 4. Gate 3 — A/B 画质：效果信号存在，但无材质细节增益（旧架构，深度缺失导致）

- 结论：处理前后 diff 集中在角色轮廓/发丝边缘、HUD 文字；整体 +2.0 luma / +1.3 contrast / +0.18 sharpness；用户评价"只是 UI 噪点"。
- 解释（Gate 1 探针后）：ReShade 拿到的是**已合成 2D 彩色图**，对 2D 图做 DLAA 只会产生边缘/文字噪声，不可能有材质细节增益。
- 证据文件：`evidence/gate3/AB_dlss5_full_1080p_scene.png`、`AB_dlss5_FULLFRAME.png`、`AB_dlss5_final.png`、`AB_dlss5_open_vs_off.png`、`raw_dlss5_on/off.png`；`_stage` 里曾有一批 4K A/B（已归档 `archive/stage_screenshots_2026-12-04/`）。

## 5. Gate 4 — 性能基线（2026-12-04 实测）

窗口物理尺寸 ↔ 交换链 ↔ 帧率（读 `dlss5-feed.log` 的 600 帧窗口）：

| 窗口物理 | 交换链 | 像素量 | FPS | feed CPU | feed GPU | VRAM |
|---|---|---|---|---|---|---|
| 3540×1992 | 3315×1866 | 6.19 MP | 19.0 | 42–45 ms | 42–43 ms | 3.9 GB |
| 2560×1440 | 2334×1314 | 3.07 MP | 35.4 | 20.5 ms | 23.4 ms | 2.8–2.9 GB |
| 2175×1224 | 1950×1098 | 2.14 MP | 49.0 | 10.7 ms | 16.7 ms | 2.9 GB |
| 1920×1080 | 1695×954 | 1.62 MP | 60.0 | 1.3 ms | 13.1 ms | 3.7 GB |

结论：分辨率是主杠杆；60 fps 临界在 GPU≈16.6 ms；显存不紧张。可选旋钮（未逐一实测）：`work_resolution`（默认 100%，降到 67% 预计 GPU 13→7–8 ms，改 `dlss5-feed.cfg` 后需重启）、`work_upscale`/FSR1、关 Generic Depth（拿不到深度但每帧仍在拷贝）、关游戏 TAA（`antiAliasingMethod` 1→0）、只保留 DLSS5_Feed 一个 technique。

## 6. 游戏配置参考（旧架构调参记录）

- 游戏配置（adb push 可改）：`/sdcard/Android/data/com.hypergryph.exastris/files/GraphicOptionSaveSetting`：`resolutionScale`（已从 2.0 改 1.0）、`antiAliasingMethod:1`(TAA)、`frameRate:60`、`sceneDetail:4`、`shaderQuality:2`、`effectQuality:2`。备份：`archive/stage_screenshots_2026-12-04/misc/GraphicOptionSaveSetting.json`。
- `dlss5-feed.cfg` 当时值（节选）：`enabled=1 mode=2 preset=0 work_resolution=100 work_upscale=0 work_sharpness=0.30 depth_inverted=-1 mv_scale_x=1.000 mv_scale_y=1.000 reset_every=0 warmup_rebuild=180 rebuild=0 log_frames=3 create_delay=60`。

## 7. 旧架构下的判定汇总

| Gate | 旧结论 | 备注 |
|---|---|---|
| Gate 0 注入 | **PASS** | 注入 D3D11 正确进程 |
| Gate 1 深度 | **FAIL（机制已定）** | 游戏不在 D3D11 层，见 Gate1 归档 |
| Gate 2 identity | PASS | 特征创建/出帧正常 |
| Gate 3 A/B | 效果存在、无材质增益 | 深度缺失的必然结果 |
| Gate 4 性能 | 有基线、未达全部预算 | 见上表 |

> 旧架构（DirectX 模式 + dxgi 注入）在 Gate 1 终止后不再投入；新方向 A1 见 `../HANDOFF.md` 与 `../docs/PLAN_host-vulkan-depth.md`。

## 8. 证据索引

`evidence/gate0/`（GATE0.md、install_reshade_as_dxgi.ps1、ReShade.log、水印截图）、`evidence/gate2/`（STATUS_2122.md、feature-ready 日志、overlay 截图、Generic Depth 面板）、`evidence/gate3/`（A/B 原图）、`evidence/pre_installer/`（安装前 ReShade.ini/Preset 备份）。
