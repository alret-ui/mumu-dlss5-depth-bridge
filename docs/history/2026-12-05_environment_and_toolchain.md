# 历史：环境事实与工具链手册（2026-12-04 ~ 12-05）

> **发布副本说明**：本文是工作区原文的脱敏副本（2026-12-06），保留原文结构与结论。`<workspace>` = 原工作区根目录，`<MUMU_DIR>` = MuMu Hypervisor 目录，`<MUMU_ROOT>` = MuMu 安装根目录，`<USER>` = 已脱敏的 Windows 用户名。文中 `probe/`、`evidence/`、`_stage/`、`docs/` 是原工作区目录结构；发布仓库中对应实现位于 `src/`、`tools/`、`configs/`、`docs/`。

> 归档文档。新会话只需看 `../HANDOFF.md` §7 的速查版；本文保留完整细节与可复现步骤。
> 所有结论均为本机实测。

## 1. 机器与环境

- Windows 11 22621，i5-12400F（12 线程），15.8 GB RAM，C: 322 GB / D: 249 GB 空闲；GPU RTX 5060 8 GB。
- 当前用户 = 内置 `<USER>`（High integrity），**EnableLUA=0（UAC 已关闭）**；审批弹窗在会话中被禁用。
- MuMu 12 实例 **1**：`MuMuVMMHeadless.exe`（宿主渲染进程，注入目标）、`MuMuNxMain/MuMuNxDevice/MuMuVMMSVC` 等；adb `127.0.0.1:16416`；`MuMuManager.exe control -v 1 [launch|shutdown|restart]`。
- MuMu 目录：程序在 `<MUMU_DIR>\`（Hypervisor、驱动）；数据在 `<MUMU_ROOT>\`（`nx_device\12.0\device\` = ANGLE 运行时；`nx_main\adb.exe` = adb；`vms\MuMuPlayer-12.0-1\configs\customer_config.json` = 渲染模式等）。
- Vulkan：宿主加载 `C:\Windows\SYSTEM32\vulkan-1.dll`（标准 Khronos loader）+ `nvoglv64.dll`（NVIDIA ICD）。

### TEMP 坑（每次编译前必做）
`%TEMP%` 是 8.3 短路径 `C:\Users\<USER>~1\AppData\Local\Temp`，VS bootstrapper 与 gcc 都会因此报 "Permission denied / 无法创建临时文件"：
```powershell
$env:TEMP = '<workspace>\_stage\tmp'
$env:TMP  = '<workspace>\_stage\tmp'
```

## 2. 网络实测（2026-12-04）

| 目标 | 实测 |
|---|---|
| 微软 CDN `aka.ms` / `download.visualstudio.microsoft.com` | ~1 MB/s，可用 |
| USTC msys2 镜像 | ~31 MB/s（42 MB 基座 1.4 s；注意目录列表 403 但文件可下） |
| GitHub 主站 / `raw.githubusercontent.com` | **不可达** |
| `codeload.github.com` | 可达但 ~17 KB/s（靠它拿到 ReShade 6.8.0 源码 2.68 MB） |
| `api.github.com` | **可达**（curl 加 `--ssl-no-revoke`；可搜仓库/issue，base64 读文件） |
| ghproxy 系（ghfast/gh-proxy/ghproxy/moeyy）、jsdelivr、gitmirror | 全挂 |
| `gitclone.com` | 可用（可 clone GitHub 仓库） |
| nuget.org / 7-zip.org | 可达 |
| SourceForge | master.dl ~46 KB/s / netix.dl ~86 KB/s / phoenixnap.dl ~63 KB/s；jaist/nchc/iweb 不可达 |
| ziglang.org | ~6 KB/s（放弃） |
| 知乎（zhuanlan.zhihu.com） | 服务器端抓取一律 403（API 403 10003/40362；代理 allorigins/codetabs 520/522；r.jina.ai 连不上）→ 只能人工贴文本/存 PDF |

本机 WinINET 遗留：`ProxyEnable=1` 但 `ProxyServer` 为空；curl 需 `--ssl-no-revoke`；防火墙三配置文件曾恢复为 off；Steam++（Watt Toolkit）在跑但无监听端口。

## 3. VS Build Tools 安装失败（MSVC 本机不可用）

`vs_BuildTools.exe` 三次尝试全部失败（exit 5002）：
1. 原 TEMP（8.3 短路径）→ 解压失败 exit 5；
2. 换干净 TEMP → `0x80070005 对路径 C:\ProgramData\Microsoft\VisualStudio\Packages\_bootstrapper 的访问被拒绝`；
3. 临时放开 ACL → 复制 `vs_setup_bootstrapper_*.json` 仍 access denied。

日志（已归档）：`archive/stage_vsinst/vsinst2/temp/dd_bootstrapper_*.log`。
判断：**UAC 关闭（EnableLUA=0）导致 VS 引导器沙箱/提权路径失效**（VS 安装器要求 UAC）。修复需 `EnableLUA=1` + **重启**（会打断 MuMu 会话），或改用另一台电脑编译 MSVC 产物。
→ 本项目后续方案**全部改用 mingw（gsys2 gcc）**，MSVC 不再是必需。

## 4. MSYS2 / mingw 工具链

- 安装：USTC 镜像 `.../msys2/mingw/$repo/`（`$repo`=mingw64/ucrt64/mingw32/clang64）与 `.../msys2/msys/$arch/`；`pacman.conf` 里 6 个 repo 共用 mirrorlist。
- 已装 gcc 16.2.0。**`gcc.exe` 缺失，用 `cc.exe`/`c++.exe`**：
```powershell
$env:PATH = '<workspace>\_stage\msys64\msys64\mingw64\bin;' + $env:PATH
cc.exe -shared -O2 -o out.dll in.c
```
- pacman 解压偶发 "Can't create" 时：从 `var\cache\pacman\pkg\*.pkg.tar.zst` 用 `mingw64\bin\zstd.exe -d` + Windows `tar -xf` 手动补装（本次已用此法修好 binutils/gcc）。
- 7-Zip：`_stage/dl/7zr.exe`（支持 7z/xz，不支持 zst）。
- gcc 16.2 现在位于 `_stage/msys64/`（1.27 GB，勿删）。

## 5. ReShade 6.8 的获取、注入与操作

### 5.1 从官方安装器提取 DLL（EOCD zip 切片）
`ReShade_Setup_6.8.0_Addon.exe` = .NET PE + 尾部追加 zip；`[IO.Compression.ZipFile]::OpenRead(exe)` 返回 **0 条目**。正确做法：
```
扫 EOCD → start = eocd - cdSize - cdOffset → 用 MemoryStream 切出 zip → 打开
```
提取结果：`ReShade64.dll` = 5,592,064 B / 6.8.0.2155，SHA256 `0CEE63F9…4B94F7`（与 Hypervisor 的 `dxgi.dll` 同源）。

### 5.2 注入与部署
- 目标目录 `<MUMU_DIR>\`：`dxgi.dll`(ReShade)、`ReShade.ini`、`ReShadePreset.ini`、`ReShade.log`、`dlss5-feed.addon64`、`dlss5-feed.cfg`、`dlss5-feed.log`、`nvngx_dlssnr.dll`、`nvngx_dlss.dll`、`renodx-dlss5.addon64`、`reshade-shaders\Shaders\`（DLSS5_Feed.fx、DisplayDepth.fx、ReShade.fxh 等）。
- 两个 runtime：`ReShade.ini`（大交换链=游戏画面）、`ReShade2.ini`（小预览）；只配前者。
- overlay 操作：可用 PostMessage `VK_HOME(0x24)` 开关；效果总开关 F11（`KeyEffects=122`）；合成鼠标事件前需清 `nemuwin` 的 `WS_DISABLED`，用完恢复。
- 截图必须 `SetProcessDPIAware()`（DPI 300%，逻辑 1280×720 vs 物理 3840×2160）。
- `AutoSavePreset=1` 会覆盖手改的 `ReShadePreset.ini` → 改 technique 要么走 overlay，要么关自动保存后重启。
- 窗口物理尺寸 × ~0.883 = 交换链尺寸。
- 卸载/回滚：删 `dxgi.dll` + `ReShade*.ini/log` 后重启模拟器即恢复。

## 6. 探针工具（保留在 `probe/`）

### 6.1 D3D11 代理探针（历史取证用）
- 源码 `probe/d3d11_probe.c`（~32 KB），产物 `probe/build/d3d11.dll`（78,564 B，SHA256 `359F0F86…DBE9009A`）；依赖仅 KERNEL32+msvcrt；日志路径写死 `_stage\probe\d3d11_probe.log`。
- 部署：同时放 `<MUMU_DIR>\` 与 `<MUMU_ROOT>\nx_device\12.0\device\`；测试前把 ReShade `dxgi.dll` 改名移走。
- 修过的 4 个 bug（DrawInstanced 槽位 17→21、context 钩子死条件、24 位深度只读 byte0、SUMMARY 只挂 draw）见 `2026-12-04_Gate1_depth_deadends.md` §3.2。

### 6.2 Vulkan 层诊断探针
`probe/vklayer_probe.c` + `probe/build/vklayer_probe.exe`：`vkEnumerateInstanceLayerProperties` + `vkCreateInstance`，并检查 `GetModuleHandle("ReShade64.dll")`。用于对照"同一 manifest 在普通目录 vs 系统 `Program Files` 目录下的可见性"，是发现「提权进程只读 HKLM」的关键工具。

## 7. Vulkan 隐式层配方与提权 loader 发现

来源：`KIexster/DestinyRising-ReShade-MuMu` 的 `installer/Installer.ps1`（已解码保存在 `_stage/dl/KIexster-Installer.ps1`，README 在 `_stage/dl/KIexster-README.md`）。

1. 清单 `%LOCALAPPDATA%\ReShade\MuMu\ReShade64_MuMu_Vulkan.json`：`name` 必须含 `renderdoc`（`VK_LAYER_reshade_renderdoc`，才能通过 MuMu 的 `VK_LOADER_LAYERS_ALLOW=*renderdoc*` 过滤）；`library_path` 指向 ReShade64.dll；`api_version` 1.3.268；`device_extensions` 声明 `VK_EXT_tooling_info` / `vkGetPhysicalDeviceToolPropertiesEXT`；`disable_environment` 为 `{"DISABLE_VK_LAYER_reshade_mumu_1":"1"}`。
2. **注册位置必须是 `HKLM\SOFTWARE\Khronos\Vulkan\ImplicitLayers`**（值名=清单绝对路径，DWORD 0）。HKCU 无效。
3. 原因（实测，`VK_LOADER_DEBUG=all`）：
```
Loader is running with elevated permissions. Environment variable VK_LOADER_LAYERS_ALLOW will be ignored
Loader is running with elevated permissions. Environment variable VK_LOADER_LAYERS_DISABLE will be ignored
LAYER: Checking for Layer Manifest files in Registry at HKEY_LOCAL_MACHINE\SOFTWARE\Khronos\Vulkan\ImplicitLayers
```
即：**进程提权时 loader 只读 HKLM、忽略 HKCU 与所有 `VK_LOADER_LAYERS_*`/`VK_LAYER_PATH` 环境变量**。MuMu 三个进程实测全是 ELEVATED。
4. MuMu 还有 `libRenderer.dll` 的 `gi::DisableVulkanImplicitLayers` 设置 `VK_LOADER_LAYERS_DISABLE=~implicit~`、`VK_LOADER_LAYERS_ALLOW=*renderdoc*`（提权时同样被忽略，但保留兼容命名更稳）。
5. 副作用：层注册是"当前用户/机器全局"，测试期其它 Vulkan 程序也会加载；测完删除注册值即可（清单文件可留）。

## 8. guest（Android）侧操作与风险

- `adb root` 可用（uid=0）；guest 是 Android 12 x86_64（`ro.build.version.release=12`，ABI 列表含 x86_64/arm64-v8a）。
- `/system` 默认只读；改系统需 MuMu 设置 `system_disk_readonly=false`（用户已改过）；`mv` 系统文件实测可生效。
- Vulkan HAL：`/system/lib64/hw/vulkan.ranchu.so`；GLES 驱动：`/system/lib64/egl/libEGL_emulation.so`、`libGLESv2_emulation.so`（guest 侧编码器 `/system/lib64/libGLESv2_enc.so` 导出 `glDispatchCompute`/`glMemoryBarrier`；`ro.opengles.version=196609`=GLES 3.1）。
- 输入：游戏菜单对 adb tap 不响应；`input motionevent DOWN/UP` 带 0.12 s 延时可用；`input keyevent BACK` 无效（需人类手动操作游戏）。
- **反作弊提示（用户原话）**："mumu模拟器本身反作弊相当严苛"。改系统分区/root/强制 GLES 期间出现过一次 `signal 9 (Killed)`。→ 新方向 A1 全部在宿主侧做，不碰 guest。

## 9. 现场恢复清单（2026-12-05 已执行的项目）

- guest：`vulkan.ranchu.so` 已改回原名；游戏可正常启动（标题页 60 FPS）。
- 宿主：`dxgi.dll`（5,592,064 B）已放回 Hypervisor；`dlss5-feed.addon64` / `renodx-dlss5.addon64` 已复位；`ReShadePreset.ini` 的 `Techniques=DLSS5_Feed@DLSS5_Feed.fx`、`AutoSavePreset=1` 恢复。
- Vulkan 隐式层：已从 HKLM 注销（清单文件保留在 `%LOCALAPPDATA%\ReShade\MuMu\`）。
- 探针：`probe/d3d11_probe.c`、`probe/vklayer_probe.c`、`probe/build/*` 保留；`_stage/probe/` 与 `_stage/tmp/` 保留空目录（硬编码路径约定）。
- 用户侧仍生效、建议回退：root（`customer_config.json root_mode=1`、`vm_config.json root=true`）；`system_disk_readonly`（本次未在配置文件中检索到该键，可能已被重置/键名不同）。

## 10. 协作协议（用户确认过的约定）

- 原则：**消灭第二台机器**，本机能编就本地编。
- 必须用另一台 PC 时，它只作**无状态编译服务**：我方出 `req-N.zip`（源码树/patch + 冻结的 `build.ps1` + `inputs.sha256`）；对方只运行 `.\build.ps1 -Req req-N.zip -Out out-N.zip`；返回 `out-N.zip`（产物 + `.pdb` + `build.log` + `toolchain.txt` + `outputs.sha256`）。
- 注入前校验：产物 sha256、PDB 内嵌版本串、ReShade.log 版本行；不一致直接丢弃。
- 一次构建 = 一整类问题（配置开关驱动，不做"一问一编"）；跨机往返目标 ≤2 轮。
- 通道优先级：同局域网 HTTP 拉取（本机 `192.168.10.145/24`，WLAN）> 共享云盘 > U 盘。
- 人只做审美判定与物理动作；不建工单。

## 11. 文件与路径速查

| 用途 | 路径 |
|---|---|
| 注入目标 | `<MUMU_DIR>\MuMuVMMHeadless.exe` |
| ANGLE 运行时 | `<MUMU_ROOT>\nx_device\12.0\device\` |
| MuMu 配置 | `<MUMU_ROOT>\vms\MuMuPlayer-12.0-1\configs\{customer_config,vm_config}.json` |
| adb | `<MUMU_ROOT>\nx_main\adb.exe`（`-s 127.0.0.1:16416`） |
| 管理 | `<MUMU_ROOT>\nx_main\MuMuManager.exe control -v 1 ...` |
| ReShade 层清单 | `%LOCALAPPDATA%\ReShade\MuMu\ReShade64_MuMu_Vulkan.json` |
| 工具链 | `<workspace>\_stage\msys64\msys64\mingw64\bin\cc.exe` |
| ReShade 源码 | `<workspace>\_stage\reshade-src\reshade-6.8.0\` |
| 下载缓存 | `<workspace>\_stage\dl\` |
| 隐藏证据原件 | `<workspace>\evidence\` |
