# ReShade 覆盖层不可用时的实验通道（add-on 遥控）

> **发布副本说明**：本文是工作区原文的脱敏副本（2026-12-06），保留原文结构与结论。`<workspace>` = 原工作区根目录，`<MUMU_DIR>` = MuMu Hypervisor 目录，`<MUMU_ROOT>` = MuMu 安装根目录，`<USER>` = 已脱敏的 Windows 用户名。文中 `probe/`、`evidence/`、`_stage/`、`docs/` 是原工作区目录结构；发布仓库中对应实现位于 `src/`、`tools/`、`configs/`、`docs/`。

> 2026-12-05 13:08 实测。适用于本机这套 **MuMu 12 (DirectX) + dxgi.dll 形态 ReShade 6.8 + DLSS5-Feeder** 的现场。
> 相关：[PERF_dlss5_feed.md](PERF_dlss5_feed.md)（用这个通道测出的 Feeder 瓶颈）、[QUALITY_TUNING_PLAN.md](QUALITY_TUNING_PLAN.md)（下一阶段用它调画质）。

---

## 1. 为什么不能手动呼出覆盖层

| 事实 | 证据 |
|---|---|
| ReShade 以 `dxgi.dll` 注入 `MuMuVMMHeadless.exe`，覆盖层是它画在交换链 backbuffer 上的 UI | `ReShade.log` 首行 `loaded from '...\Hypervisor\dxgi.dll'` |
| 进程里有 **2 个 ReShade effect runtime**（`ReShade.ini` 游戏窗 + `ReShade2.ini` 预览窗） | `ReShade.log`：`Recreated runtime environment on runtime ... ('...ReShade2.ini')` |
| 多 runtime 时 RenoDX 明确报"覆盖层热键受影响、NR 覆盖层控制被暂停" | `[DLSS 5 Neural Rendering] ... 2 ReShade effect runtimes are live ... the status HUD, the overlay hotkeys ...`、`NR's overlay controls are paused` |
| MuMu 的键盘输入走自己的输入链路，交换链窗口（`MuMuNxDevice`）收不到 `WM_KEYDOWN` | 实测：`PostMessage(VK_HOME)` 打顶层窗口和设备窗口、`SendInput` + `SetForegroundWindow` 全部无效；用户手动按 Home 也无效 |
| 窗口最小化时更不可能显示 | `IsIconic(hwnd)=1` 时 `PrintWindow` 也拿不到画面 |

**结论**：这不是"忘了按哪个键"，而是这条注入路径下的结构性问题。覆盖层在本现场**按设计不可用**。

## 2. 替代通道：add-on 遥控（已实现）

`probe/reshade_depth_bridge/addon.cpp`（v3）在每帧的 `reshade_begin_effects` 里（每 64 帧轮询一次）
读取 `_stage\shim\MV_PROVIDER`，值变化时调用 ReShade 的公开 API：

```cpp
runtime->set_preprocessor_definition("DLSS5_MV_PROVIDER", value);
runtime->reload_effect_next_frame(nullptr);   // 下一帧重编译 effect
```

API 位置：`_stage\reshade-src\reshade-6.8.0\include\reshade_api.hpp:656`（set）与 `:832`（reload）。
效果等价于"在覆盖层 Home 页改 Preprocessor Definitions → 点 Reload"，但**不需要 UI、不需要键盘**。

### 2.1 支持的控制项

| 文件（`_stage\shim\`） | 取值 | 作用 | 状态 |
|---|---|---|---|
| `MV_PROVIDER` | 0–6 | 改 `DLSS5_MV_PROVIDER`：1 Launchpad / 2 VORT / 3-4 LumeniteFX(1/8 res) / **5 内置估计器** / 6 texMotionVectors（外部） | ✅ 已实现 |
| （预留）uniform 遥控 | — | `MV_PIPELINE`、`VALIDATE_*`、`DEPTH_USE`、`MOVING_HISTORY` 等 technique uniform，走 `enumerate_uniform_variables` + `set_uniform_value_int` | ⏳ 未实现（下一阶段要加） |

### 2.2 用法

```powershell
# 看当前值（默认 5 = 内置 MV 估计器）
Get-Content '<workspace>\_stage\shim\MV_PROVIDER' -Raw

# 改成 0（把内置估计器整段编译掉，用于性能 A/B；画面会拖影）
Set-Content '<workspace>\_stage\shim\MV_PROVIDER' '0' -Encoding ASCII
# 恢复
Set-Content '<workspace>\_stage\shim\MV_PROVIDER' '5' -Encoding ASCII
```

生效等待：**约 64 帧轮询 + 一次 effect 重编译 + NR 重建**，实测 10–12 s 内稳定（期间会看到一次 100–200 ms 卡顿）。

### 2.3 验证是否生效

```powershell
# add-on 日志（_stage\shim\depth_bridge.log）
experiment: DLSS5_MV_PROVIDER -> 0 on runtime 000000000f8ff390 (reload queued, reads '0')
```
- `reads '0'` = 该 runtime 的 preprocessor 定义已改；
- 再看 `dlss5-feed.log` 的 `MV probe`：provider 5 时 95–99% 非零；provider 0 时 0%（说明估计器确实被编译掉了）。

## 3. 注意事项（踩过的坑）

1. **删除标记文件不会恢复原值**：add-on 只在"文件存在且值变化"时动作。必须**显式写回** `5`。
2. **`AutoSavePreset=1` 会把值写进 `ReShadePreset.ini`**：实测当前文件已变成
   `PreprocessorDefinitions=RESHADE_DEPTH_INPUT_IS_REVERSED=1,DLSS5_MV_PROVIDER=5`。
   这等于把该值固化成预设的一部分（值本身与默认一致，无副作用；但换回"纯默认"时要手动删掉这一项）。
3. **两个 runtime 各记一份已应用值**：add-on 用 `RtApplied{rt,value}` 数组按 runtime 记录，
   否则先轮询的预览窗会"独占"应用、游戏窗永远收不到。
4. **热重载会重建 NR feature**：`NR setup_us_max` 100–200 ms，测帧率前先稳定 10 s。
5. **不要用它做每帧变化的东西**（例如逐帧切 provider）——每次重编译都会卡一下。

## 4. 如何加一个新的遥控项（给下一次会话）

在 `probe/reshade_depth_bridge/addon.cpp` 里：

1. 加标记路径常量（如 `kPipelineMarker = "...\\_stage\\shim\\MV_PIPELINE"`）；
2. 在 `poll_experiment_controls()` 里读文件 + 去重 + 应用；
3. uniform 需要先用 `runtime->enumerate_uniform_variables("DLSS5_Feed.fx", cb, ...)` 按名字找到
   `effect_uniform_variable`，再 `runtime->set_uniform_value_int(var, value)`（不触发重编译，比 preprocessor 更轻）；
4. `g++ -shared -O2 -std=c++17 -static` 编译 → `_stage\tmp\deploy_m3.ps1` 部署（**需要重启 MuMu**，DLL 被映射时无法覆盖）。

## 5. 手动备选（成功率低，仅记录）

1. 还原并聚焦 MuMu 窗口 → 点一下游戏画面 → 按 **Home**（若输入能到 ReShade 就能开）；
2. **Alt+C**：DLSS5-Feeder 自己的菜单热键，走 add-on 路径，有机会绕开 ReShade 的 overlay 热键；
3. 改 `ReShade.ini [INPUT] KeyOverlay=<别的键>` + 重启 MuMu（若根因是输入到不了 ReShade，换键也没用）；
4. 覆盖层能提供的、我们没有的只有"Statistics 逐 pass GPU 时间"；FX 总时间已能从 `dlss5-feed.log` 的 `feed GPU` 拿到。
