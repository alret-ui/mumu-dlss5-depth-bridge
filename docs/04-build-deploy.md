# 04 · 编译、部署、验证与回滚

> 本篇是「如何在自己的机器上重建这套桥」的操作手册。所有路径含 `<workspace>`/`<MUMU_DIR>`/`<SDK>` 占位符；脚本以仓库 `src/` / `tools/` 里参数化后的版本为准。

## 1. 前置条件

| 依赖 | 说明 |
|---|---|
| Windows 10/11 x64 | 管理员权限（注册 HKLM 隐式层需要） |
| MuMu 12 | **DirectX 渲染模式**；实例号需与脚本参数一致（默认 1） |
| ReShade 6.8 **add-on 版** | 以 `dxgi.dll` 方式部署到 `<MUMU_DIR>`；同目录含 `ReShade.ini`/`ReShade2.ini`/`ReShadePreset.ini` |
| DLSS5-Feeder 2.0.0 | `dlss5-feed.addon64`、`DLSS5_Feed.fx`、`dlss5-feed.cfg` 已部署；驱动 ≥616.56（实测 621.47） |
| Vulkan-Headers | 编译层用，例如 1.3.370：`<SDK>/Vulkan-Headers/include/vulkan/*` |
| ReShade 源码头文件 | 编译 add-on 用：`reshade-6.8.0/include/reshade_api*.hpp` 等 |
| MinGW-w64（`cc.exe`/g++） | 实测可用 `_stage/msys64/.../mingw64/bin/cc.exe`；**必须把 `mingw64/bin` 加进 `PATH`**，否则 cc1 起不来、表现为「无输出、exit=1」 |
| Python 3 + Pillow + NumPy | 运行 `tools/` 中的 dump/截图/指标脚本（可选） |
| MuMuManager CLI / adb | 控制模拟器与取 guest 截图（可选） |

> 部署前请先做**系统/模拟器快照或备份**（至少备份 `ReShade.ini`、`ReShadePreset.ini`、`dlss5-feed.cfg`、注册表 Vulkan ImplicitLayers 键）。本项目所有改动都应可回滚。

## 2. 编译 Vulkan 隐式层

```powershell
# 在 <workspace> 下
powershell -NoProfile -ExecutionPolicy Bypass -File .\src\vk_depth_shim\build.ps1 `
  -VulkanInclude <SDK>\Vulkan-Headers\include `
  -BaseDir <workspace>\_stage\shim
```

- 产物：`src\vk_depth_shim\build\vk_depth_shim.dll`（x64，导出三个未修饰名）、按模板生成的 manifest JSON。
- `-BaseDir` 决定层日志/标记文件目录（源码里通过编译期宏注入，避免硬编码本机路径）。
- 层是**纯透传**当 `<BaseDir>\ENABLE` 不存在时不产生任何行为；建议先以「无 ENABLE」状态确认模拟器不崩，再创建 `ENABLE` 开日志。

## 3. 注册隐式层（HKLM）

```powershell
# 管理员 PowerShell
powershell -NoProfile -ExecutionPolicy Bypass -File .\src\vk_depth_shim\register.ps1 `
  -DllPath (Resolve-Path .\src\vk_depth_shim\build\vk_depth_shim.dll) `
  -BaseDir <workspace>\_stage\shim
```

- 写入 `HKLM\SOFTWARE\Khronos\Vulkan\ImplicitLayers`：值名 = manifest 绝对路径，数据 DWORD 0；manifest 含 `disable_environment`。
- 注册前脚本会备份现有键（`hklm-vulkan-layers-backup-*.reg/.txt`）。
- 卸载：`unregister.ps1`（删除对应值，恢复备份可选）。
- **零风险降级**：不删注册也可，只要删除 `<BaseDir>\ENABLE`，层即纯透传。

## 4. 编译 ReShade add-on

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\src\reshade_depth_bridge\build.ps1 `
  -ReShadeInclude <SDK>\reshade-6.8.0\include `
  -BaseDir <workspace>\_stage\shim
```

- 产物：`depth_bridge.addon64`（x64）。
- 把 `depth_bridge.addon64` 复制到 ReShade 所在目录（`<MUMU_DIR>`，与 `dxgi.dll` 同级）。
- **运行中的 DLL 无法覆盖**：先 `MuMuManager.exe control -v 1 shutdown`，覆盖后再 `launch`。

## 5. 配置 ReShade / Feeder

1. `ReShade.ini`：
   - `[ADDON] DisabledAddons=Generic Depth`（必须；否则内置深度 add-on 会覆盖我们的 `DEPTH` 绑定）
   - `[RenoDX.DLSS5]` 按需调 NR（见 [05-performance.md](05-performance.md)）
2. `ReShadePreset.ini`（示例见 [configs/ReShadePreset.sample.ini](../configs/ReShadePreset.sample.ini)）：
   - `Techniques=DLSS5_Feed@DLSS5_Feed.fx`
   - `PreprocessorDefinitions=RESHADE_DEPTH_INPUT_IS_REVERSED=1,DLSS5_MV_PROVIDER=5`
   - 其余 uniform 按画质试验取值
3. `dlss5-feed.cfg`（示例见 [configs/dlss5-feed.sample.cfg](../configs/dlss5-feed.sample.cfg)）：`mode=2`、`preset=0`、`work_resolution=100`、`work_upscaling=0`、`work_sharpness=0.30` 等。
4. **分辨率契约**：MuMu 窗口/交换链 ≈ 游戏原生 1080p（或设备分辨率 = 窗口 = 1080p）。全屏 4K 会让 ReShade 成本按像素线性涨到 ~60 ms（见 [05-performance.md](05-performance.md)）。

## 6. 启动与验证

```powershell
MuMuManager.exe control -v 1 launch
# 进游戏 3D 场景后：
Get-Content <BaseDir>\vk_shim.log -Tail 30 -Encoding UTF8     # 层日志
Get-Content <MUMU_DIR>\ReShade.log -Tail 30 -Encoding UTF8    # add-on 注册/绑定
Get-Content <MUMU_DIR>\dlss5-feed.log -Tail 30 -Encoding UTF8 # Feeder 深度探针
python .\tools\dump_shm.py --out depth.png                    # 共享内存 -> PNG
```

期望信号：

- 层日志出现 `vkCreateDevice`/深度候选登记；`ENABLE` + `SHM` 打开后出现发布日志（发布统计类日志有节流）。
- `ReShade.log` 出现 `Registered add-on "depth_bridge"`；add-on 日志出现 `depth texture created WxH (api=45056=D3D11)` 与逐帧 `DEPTH bound`。
- Feeder 日志 `Depth probe` 从全 0 变为有方差的实时值（例如 `min 0.0026 / max 0.0274 / variance 7.8e-05` 且逐帧变化）。
- `dump_shm.py` 输出的 PNG 有近大远小的场景层次（拉伸 + 翻转后与游戏截图对应）。

## 7. 运行期遥控与 A/B（覆盖层不可用）

ReShade 覆盖层在本进程不可用（2 个 runtime + MuMu 输入链路），所有参数实验走 add-on 轮询标记文件：

```powershell
# 示例：读当前 uniform / 改单个参数 / 提交
powershell -NoProfile -ExecutionPolicy Bypass -File .\tools\quality_ctl.ps1 -Action Status
powershell -NoProfile -ExecutionPolicy Bypass -File .\tools\quality_ctl.ps1 -Action Set -Pairs "MV_PROVIDER=6"
powershell -NoProfile -ExecutionPolicy Bypass -File .\tools\quality_ctl.ps1 -Action Commit
```

- 一次性标记（`PRESET_COMMIT`/`PRESET_RELOAD`/`UNIFORMS_DUMP`）用 epoch-ms 值，不要复用 1/2/3（add-on 按值去重）。
- 完整协议与坑见 [07-remote-control.md](07-remote-control.md)。
- 性能 A/B：`tools/ab_perf.ps1 -Mode baseline|copy|publish|full -Seconds 30`；判据用 `dlss5-feed.log` 里的 `600 frames` 行（窗口 ≥25 s，避免漏行）。

## 8. 回滚清单

| 操作 | 回滚 |
|---|---|
| 注册了隐式层 | `unregister.ps1`；或删 `<BaseDir>\ENABLE`（纯透传） |
| 部署了 add-on | 删除 `depth_bridge.addon64`，恢复 `ReShade.ini` 备份（`DisabledAddons=` 还原） |
| 改了 ReShade/Feeder 配置 | 用备份覆盖（本项目全程保留 `config_before/`、`config_20261206_pre_nr/` 等快照） |
| 改了游戏画质配置 | 恢复 `GraphicOptionSaveSetting` 备份（见 [06-quality-tuning.md](06-quality-tuning.md)） |
| MuMu 异常 | `MuMuManager control -v 1 shutdown` 后重启；必要时恢复 VM 快照 |

## 9. 环境坑速查

| 坑 | 处置 |
|---|---|
| `%TEMP%` 是 8.3 短路径 → 编译器/安装器 Permission denied | 设 `$env:TEMP/$env:TMP` 到普通长路径（如 `<workspace>\_stage\tmp`） |
| mingw 编译无输出、exit=1 | `mingw64/bin` 未进 `PATH`（cc1 起不来）；或用 `-###` 干跑排查 |
| 提权进程注册的层不生效 | 必须 HKLM；HKCU/`VK_LAYER_PATH`/`VK_LOADER_*` 环境变量对提权 loader 无效 |
| 运行时覆盖 DLL 报占用 | 先 shutdown MuMu，再覆盖，再 launch |
| 游戏内部分辨率变了后抓不到深度 | 把 `DEPTH_SIZE` 标记改成新尺寸（切换会清候选集） |
| 直接 `vkCmdCopyImageToBuffer` 到主机可见缓冲很慢 | 用 `COPY_VIA_DEVICE`（默认开）：先 device-local 线性缓冲，再拷主机 |
| staging 用 WC 内存，CPU 读回很慢 | 选 `HOST_CACHED`；非 coherent 时 `vkInvalidateMappedMemoryRanges` |
| 日志中文乱码/按字符切片错位 | 一律按 UTF-8 + 字节偏移处理；PowerShell 读写含中文源码显式 UTF-8/BOM |
| MuMu 进程在 `Get-Process`/`tasklist` 不可见 | 用 `MuMuManager info -v 1` 的 JSON |
| 改 `/system/lib64/hw/vulkan.ranchu.so` 等 guest 文件 | 只在可回滚（VM 快照/系统备份）前提下操作；本项目最终未改 guest |

## 10. 版本与可复现性说明

本仓库记录的是**一次具体环境下的研究结果**。图形驱动版本、MuMu 版本、ReShade/Feeder 版本、游戏版本变化都可能让上述行为失效；文档中的数字仅代表记录时环境。所有脚本都按「参数化 + 可回滚」原则重写，但**不保证其他环境直接可用**。
