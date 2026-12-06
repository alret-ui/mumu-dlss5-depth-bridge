# tools — 测量 / 调参脚本（依赖 MuMu + ReShade + DLSS5-Feeder 环境）

> 本目录是画质/性能验收阶段（M5）用的**复现工具**，不是运行深度桥的必需品。
> 它们假设整套管线已经在跑：MuMu 12（DirectX 模式）+ ReShade 6.8（DLSS5_Feed effect）+
> ReNODX-DLSS5 + DLSS5-Feeder add-on + 本仓库的深度层/add-on。
> 没有这套环境时，大多数脚本只能跑 `--check`/`Wait` 这类无副作用动作。

## 0. 通用路径配置（仓库内无任何本机绝对路径）

所有脚本都按「**参数 > 环境变量 > 安全默认值**」解析路径：

| 环境变量 | 用途 | 默认值 |
|---|---|---|
| `DLSS5_WORKSPACE` | 工作区根（日志/证据/_stage 所在） | 当前目录 |
| `DLSS5_SHIM_DIR` | 深度层/add-on 的标记与日志目录 | `<workspace>\_stage\shim` |
| `DLSS5_TMP_DIR` | 脚本临时输出目录 | `<workspace>\_stage\tmp` |
| `DLSS5_EVIDENCE_DIR` | 验收证据目录 | `<workspace>\evidence\m5_quality` |
| `DLSS5_PYTHON` | Python 解释器（需 numpy/Pillow） | `python`（PATH） |
| `DLSS5_ADB_SERIAL` | adb 目标序列号 | `127.0.0.1:16416` |
| `MUMU_ROOT` | MuMu 安装根目录（`nx_main` 所在） | `%ProgramFiles%\MuMuVMMVbox` |
| `MUMU_MANAGER` | `MuMuManager.exe` 完整路径 | `%MUMU_ROOT%\nx_main\MuMuManager.exe` |
| `MUMU_HYPERVISOR_DIR` | Hypervisor 目录（ReShade/Feeder 配置与日志所在） | `%ProgramFiles%\MuMuVMMVbox\Hypervisor` |
| `MUMU_ADB` | `adb.exe` 完整路径 | `%MUMU_ROOT%\nx_main\adb.exe` |

> 本机部署时这些值可能分散在不同盘（例如 Hypervisor 在 `%ProgramFiles%`、MuMuPlayer 数据目录在别的盘），
> 用环境变量显式覆盖即可。`.ps1` 子集刻意保持 **ASCII-only**（Windows PowerShell 5.1 会把无 BOM 文件
> 按 ANSI 读），中文说明统一放在本 README。

## 1. 工具清单

| 脚本 | 用途 | 前置 | 常用参数 | 已知坑 |
|---|---|---|---|---|
| `dump_shm.py` | 读 `Local\DLSS5DepthShim` 共享内存，打印 header/统计并导出归一化 PNG（验证层是否真在发布深度） | 层已启用 `SHM` 且在发布；Python + numpy/Pillow | `python tools\dump_shm.py [out.png]` | 只能在**同一台机器**打开命名共享内存；槽上限 1920×1080；`shm not ready` 时先进 3D 场景 |
| `quality_capture.py` | 窗口守卫的宿主+guest 截图：按 MuMuManager JSON 解析真实渲染表面，`PrintWindow` 抓 ReShade 后画面，另存 `adb screencap` 的 guest 图；输出 stats/meta JSON | MuMu 在跑且进 3D 场景；窗口**可见未最小化**；numpy/Pillow | `-Label -Scenario -OutDir -Burst -Interval -Expected 1950x1098 -AllowResize -NoGuest -AdbSerial` | 表面尺寸是硬契约（默认 1950×1098；resolutionScale 1.18 时是 1920×1080，需要 `-Expected` 或 `-AllowResize`）；最小化/缩放会失败；guest 截图必须走管道（不能在 PowerShell 里重定向） |
| `quality_ctl.ps1` | 运行中热改 DLSS5_Feed uniform/technique、dump live uniform 状态、Commit/Revert ReShade preset | add-on v4 已部署、游戏在 3D 场景、`-HypervisorDir` 指向真实 ReShade 目录 | `-Action Status\|Set\|Techniques\|Dump\|Commit\|Revert\|Clean\|InitBaseline\|Wait`，`-Uniforms "K=V;K=V"`，`-Techniques "NAME=1"`，`-Tag`，`-OutDir` | 一次性 marker 值会去重（脚本用 epoch 毫秒规避）；Revert 依赖 preset 路径，路径错会一直 mismatch；`-Python` 需带 numpy（窗口守卫用） |
| `quality_env.ps1` | 环境生命周期：配置快照/备份、MuMu 启停、改 `dlss5-feed.cfg` / `ReShade.ini`、部署新层/add-on、场景审计、环境 Verify | 同上 + 管理员权限（部署/改 Hypervisor 文件）；MuMu 停机才能改配置 | `-Action Snapshot\|Stop\|Launch\|Restart\|SetCfg\|SetIni\|DeployAddon\|SceneAudit\|Verify`，`-Pairs "k=v"`，`-Section`，`-AddonSrc`，`-LayerSrc`，`-Tag` | MuMu 运行时**禁止**改 cfg/ini（退出时会重写）；DeployAddon 会停/起 MuMu；脚本内不要用 `Get-Process` 枚举 MuMu（受限环境看不到），状态一律取 MuMuManager JSON |
| `ab_perf.ps1` | 四段 A/B 性能测量：baseline / copy / publish / full；从 `dlss5-feed.log` 的 600-frame 行按时间窗取 fps，可设最低 fps 门限 | 游戏在 3D 场景；层/Feeder 日志齐全 | `-Mode baseline\|copy\|publish\|full -Seconds 40 -MinFps 45 -OutFile` | marker 生效需要 ~6 s；日志时间戳窗口按脚本启动时间对齐；结果追加写 `<tmp>\ab_<mode>.txt` |
| `record.ps1` | 用 NVIDIA App 覆盖层热键（Alt+F9）编排录制：Start/Cue/Stop，自动把新视频移到证据目录并写 timeline sidecar | NVIDIA App 已登录、覆盖层录制可用；`nv_record.py` 同目录；`MUMU_MANAGER` 可用 | `-Action Start\|Cue\|Stop\|Status -Tag -Text` | 依赖 NVIDIA App 的“桌面/手动录制”设置与视频目录；Stop 后要等 NVIDIA 落盘；`-Python` 用于调用 `nv_record.py` |
| `nv_record.py` | Win32 热键注入/窗口聚焦/改窗口标题（`record.ps1` 的底层工具，也可单独用） | 无 | `focus <hwnd>` / `title <hwnd> <text>` / `hotkey alt f9` | 需要先把目标窗口聚焦；发送的是全局键盘事件，别在输入敏感场景乱用 |
| `dlss_hotkey.py` | 后台全局热键守护：按 F8 切换 `DLSS5_Feed` technique 总开关（写 TECHNIQUES marker，蜂鸣反馈） | add-on v4 已部署且在跑 | `python tools\dlss_hotkey.py`（后台运行，kill 停止） | F8 可能与其他软件冲突；状态/序列写 `<tmp>`；不会自己清理 marker |
| `make_pair.py` | 把 before/after 截图拼成并排对比图（可裁切/放大） | Python + Pillow；两个目录各有 PNG | `--before <dir> --after <dir> --label A2 --out pair.png [--width 975] [--crop x,y,w,h] [--zoom x,y,w,h]` | 每个目录取排序后第一张（排除 `_top.png`）；crop/zoom 坐标是对**原始帧**的坐标 |
| `deploy_m3.ps1` | 把预先编好的层 DLL / add-on 复制到目标位置（带 SHA256 校验、备份、MuMu 重启、marker 初始化） | 管理员权限；`-LayerSrc`/`-AddonSrc` 文件存在；未用 `-NoRestart` 时需要能操作 MuMu | `-NoRestart`，`-LayerSrc`，`-AddonSrc`，`-LayerDst`，`-AddonDst`，`-ShimDir`，`-MumuManager` | 目标 DLL/add-on 被 MuMu 映射时复制失败（先停 MuMu）；会写 `DEPTH_SIZE=1632x920` 并清 A/B marker；默认源文件名是历史产物名，按需覆盖 |

## 2. 典型流水线

```powershell
# 环境就绪检查（MuMu 状态 / 窗口表面 / 日志新鲜度 / 深度是否 live）
powershell -File tools\quality_env.ps1 -Action Verify

# 抓一组对照图（before）
python tools\quality_capture.py -Label A2_before -Scenario still -OutDir evidence\m5_quality\trials\A2\before -Burst 2

# 运行中热改参数并取证
powershell -File tools\quality_ctl.ps1 -Action Set -Uniforms "DEPTH_USE=2;DEPTH_TOLERANCE=0.05"
powershell -File tools\quality_ctl.ps1 -Action Dump -Tag A2_after
python tools\quality_capture.py -Label A2_after -Scenario still -OutDir evidence\m5_quality\trials\A2\after -Burst 2

# 拼对比图 + 性能守门
python tools\make_pair.py --before evidence\m5_quality\trials\A2\before --after evidence\m5_quality\trials\A2\after --label A2 --out evidence\m5_quality\pairs\A2.png
powershell -File tools\ab_perf.ps1 -Mode full -Seconds 25 -MinFps 45
```

## 3. 目录约定（原工作区布局）

| 路径 | 内容 |
|---|---|
| `<workspace>\_stage\shim\` | 深度层标记 + `vk_shim.log` + `depth_bridge.log`（`DLSS5_SHIM_DIR`） |
| `<workspace>\_stage\tmp\` | 脚本临时文件（`DLSS5_TMP_DIR`） |
| `<workspace>\evidence\m5_quality\` | 验收证据、对照图、录制视频（`DLSS5_EVIDENCE_DIR`） |
| `<MUMU_HYPERVISOR_DIR>\` | `ReShade.ini` / `ReShadePreset.ini` / `dlss5-feed.cfg` / `dlss5-feed.log` / add-on |

> 发布仓库里没有 `_stage/` 与 `evidence/`（它们属于本机实验数据）；把脚本拷到工作区按同样布局使用，
> 或直接用环境变量指向你的目录。
