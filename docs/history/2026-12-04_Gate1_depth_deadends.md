# 历史：Gate 1 深度调查与三条死路（2026-12-04 ~ 12-05）

> **发布副本说明**：本文是工作区原文的脱敏副本（2026-12-06），保留原文结构与结论。`<workspace>` = 原工作区根目录，`<MUMU_DIR>` = MuMu Hypervisor 目录，`<MUMU_ROOT>` = MuMu 安装根目录，`<USER>` = 已脱敏的 Windows 用户名。文中 `probe/`、`evidence/`、`_stage/`、`docs/` 是原工作区目录结构；发布仓库中对应实现位于 `src/`、`tools/`、`configs/`、`docs/`。

> 归档文档。内容自包含，供复盘/避免重走；原始证据在 `evidence/`。
> 结论一句话：**ReShade 在任何配置下都拿不到 ExAstris 的场景深度，因为游戏 3D 根本不在 ReShade 所在的那一层渲染。**
> 本文合并自旧版 `HANDOFF.md` §0/§5/§12/§14 与 `evidence/gate1-probe/PROBE_RESULTS.md`、`VULKAN_GLES_ROUTES.md`、`evidence/gate1/*`、`evidence/gate2/STATUS_2122.md`。

## 0. 结论

- **Gate 1 = FAIL**（按用户规则终止）：① DirectX 模式 + dxgi 注入；② Vulkan 模式 + ReShade Vulkan 层；③ 收走 guest Vulkan HAL 逼回 GLES —— 三条全部实测失败。
- **机制已定**：游戏 3D 走 guest Vulkan → 宿主 Vulkan「渲染设备」（离屏、无 swapchain）；上屏走 GLES→ANGLE→D3D11（ReShade 所在层）。ReShade 的 Vulkan 层会跳过渲染设备，所以 D3D11 里没有游戏 draw、没有场景深度。
- 历史上关于「注入失败 / add-on 构建 / 网络锁定 / 尺寸不匹配 / 深度过滤器 / 拷贝时机 / 2D 时序 / MSAA / 错进程」的 9 类假说**全部无关**，不必再查。

## 1. 时间线

| 时间（Asia/Shanghai） | 事件 |
|---|---|
| 12-04 20:01 | Gate 0 注入 PASS（详见 `2026-12-04_gate0-3_records.md`） |
| 12-04 20:12–20:25 | 第一轮深度判定：三次常量深度，列 4 假说排除、2 个嫌疑 |
| 12-04 20:36 | 更正：Feeder 日志证明 Generic Depth 提供了深度缓冲；暴露两个硬阻塞（驱动 610.88 过旧、三个二进制缺失） |
| 12-04 21:22 | 驱动升级 621.47 + 组件补齐 → Feeder 首次成功出帧（DLAA feature ready） |
| 12-04 21:32 | 场景内 DisplayDepth 视觉：左紫（法线恒定）/右白（深度=1）；Feeder Depth probe 全 0 |
| 12-04 21:54 | Gate 1 终判：9 假说排除，不通过 |
| 12-05 07:47–07:57 | 自写 D3D11 代理探针取证 → 根因确认为「游戏走 Vulkan」 |
| 12-05 08:24–08:52 | 第二轮两条正路实测：Vulkan 层、GLES 回退 → 均失败，Gate 1 终止 |
| 12-05 09:00+ | 现场恢复；转入新方向（见 `../HANDOFF.md`） |

## 2. 第一轮：把问题当"参数问题"排查（全部排除）

### 2.1 20:12–20:25 第一次测量（`evidence/gate1/FINDINGS.md`）
三次测量（标题界面 ×2、重启后 ×1）均为常量深度：depth-only 纯白（恒 1，只有 1/255 抖动）、normal 视图恒 (127,127,255)。当时已排除：
| 假设 | 排除方式 | 结果 |
|---|---|---|
| ReShade 没挂上/效果没跑 | ReShade.log 编译成功；切预设画面随动 | 排除 |
| 预设不能热加载 | 空预设↔DisplayDepth 双向切换生效 | 排除 |
| 交换链与深度尺寸不匹配 | 窗口缩到 644×402 使交换链回 1920×1080 后重测 | 排除 |
| ReShade 联网锁深度 | 防火墙阻断该进程出站 + 重启 | 排除 |

剩余两个嫌疑：① ANGLE 把 3D 画到离屏 FBO 再合成，ReShade 只看到 blit/已清深度；② 深度在 ANGLE depth-stencil renderbuffer 里但 ReShade 没选中。

### 2.2 20:36 更正（`evidence/gate1/GATE1_VERDICT.md`）
装上游 Feeder add-on 后，其日志给出直接证据：
```
[feed] depth source: Generic Depth gives the shader a 1920x1080 buffer, 1 sample(s), at the 1920x1080 back buffer -- the right size
[feed] effects: DLSS5_Feed.fx technique found, ColorInput found, DLSS5_MV found, DLSS5_Depth found, DLSS5_Mask found
```
→ 深度**缓冲存在**，但内容为空（采样恒定）。同时暴露两个硬阻塞：
1. 驱动 610.88 → 日志 `NGX feature requirements: feature 18 ... 0xBAD0000C (OutOfDate)`，要求 ≥616.56（后来升级 621.47 解决）。
2. 缺 `nvngx_dlssnr.dll`、`nvngx_dlss.dll`、`renodx-dlss5*.addon64`（后来补齐）。

### 2.3 21:32 场景内视觉复测（`evidence/gate1/DEPTH_VISUAL_2132.md`）
DisplayDepth（左法线/右深度）：左半纯紫 RGB(127,127,255)、右半纯白。与 Feeder 探针对齐 `min 0 max 0 mean 0 variance 0`。
限定条件：当时是对话/过场（可能预渲染 2D），不能据此判死 —— 需在可自由操作的实时 3D 画面复测。

### 2.4 21:32 现场状态（`evidence/gate2/STATUS_2122.md`）
场景内（用户确认已进入 3D）Feeder 仍 `Depth probe ... variance 0`；已排除：Aspect ratio heuristic=None、Copy before clear=on、before fullscreen draw calls=on、交换链尺寸干扰、2D 画面干扰。待排除：MSAA、ANGLE 是否用 deferred context（统计页 draw call 数）。

### 2.5 21:54 终判（`evidence/gate1/GATE1_FINAL_VERDICT.md`）
9 类假说全排除：
| # | 假设 | 排除方式 |
|---|---|---|
| 1 | ReShade 未注入/效果未运行 | 日志正常、着色器全编译、切技术画面变化 |
| 2 | 非 add-on 版 | PE 导出表 494 导出含 `ReShadeRegisterAddon`，DLL 内含 "Generic Depth" |
| 3 | 网络活动锁深度 | 防火墙阻断出站 + 重启 |
| 4 | 交换链与深度尺寸不匹配 | 窗口还原 + 游戏 `resolutionScale` 2.0→1.0 |
| 5 | Generic Depth 尺寸过滤 | heuristics None/Multiples、精确尺寸过滤 |
| 6 | 深度拷贝时机 | `DepthCopyBeforeClears`/`before fullscreen draw calls` 全组合 |
| 7 | 测量时机（2D） | 用户在自由操作 3D 场景内复测，多轮一致 |
| 8 | MSAA 干扰 | 游戏无 MSAA 选项，只有 TAA |
| 9 | 注入错进程/API | `MuMuVMMHeadless.exe`、D3D11 FL 11_0、GPU 与帧输出均在此进程 |

## 3. 第二轮（关键）：自写 D3D11 代理探针取证（12-05 07:47–07:57）

工具：`probe/d3d11_probe.c`（自写，mingw gcc 16.2 编译，78,564 B，导出 `D3D11CreateDevice`/`D3D11CreateDeviceAndSwapChain`）。
部署：放 `<MUMU_DIR>\`（exe 目录优先搜索）和 `<MUMU_ROOT>\nx_device\12.0\device\`（ANGLE 目录）；同时把 ReShade 的 `dxgi.dll` 改名移走，避免 vtable 钩子互踩。日志写 `_stage/probe/d3d11_probe.log`。

### 3.1 探针设计
- 转发 `D3D11CreateDevice(AndSwapChain)`，就地 patch 设备/上下文 vtable；
- 记录 `[DEV]`/`[CREATE]`（深度候选）/`[DSV]`/`[BIND]`/`[CLEAR]`/`[DRAW]`/`[COPY]`/`[SRV]`；
- **绑定时直接读深度内容**（不依赖 draw）× `[CONTENT]` 统计 min/max/mean/var；
- `RtlCaptureStackBackTrace` 记录调用方模块；
- `[SUMMARY]` 每 600 次绑定 + detach 时打印。

### 3.2 修掉的 4 个致命 bug
1. `DrawInstanced` vtable 槽位写成 17（实际 21，17 是 `IASetInputLayout`）→ 原样部署会崩模拟器。
2. context 钩子永远装不上：`on_context_created()` 开头 `if (!ctx || !g_origOMSetRT) return;`，而 `g_origOMSetRT` 正是该函数里才填的 → 首调必 NULL。第一轮只有 `[DEV]` 没 `[CTX]` 即此因。
3. 24 位深度只读最低字节：改为 `(word & 0x00FFFFFF)/16777215.0`；D16 补 `/65535`。
4. `[SUMMARY]` 只挂在 draw 上（draws 恒 0 时什么都看不到）：改为每 600 次绑定 + detach 都打。

### 3.3 硬证据
1. 代理确实被 ANGLE 加载：模块表出现 `...\Hypervisor\d3d11.dll`，首行 `[DEV] D3D11CreateDevice ok featlevel=0xb100`。
2. D3D11 客户端是 ANGLE 不是游戏：调用栈全为 `libGLESv2.dll ← libRenderer.dll`。
3. 12 个深度目标全是 `R24G8_TYPELESS`(fmt 44) + `bind=0x48`、单采样单 mip，DSV 格式 `D24_UNORM_S8_UINT`(45)：

| 尺寸 | 个数 |
|---|---|
| 1920×1080 | 5 |
| 1920×42 | 1 |
| 35×1080 | 2 |
| 11×1080 | 2 |
| 24×24 | 2 |

（1920×42/11×1080/24×24 是 UI 合成临时目标，非 3D 场景深度。）

4. **31 次内容采样全部 0**（覆盖 bind#1/2/3 与每 200 次稳态点）：
```
[CONTENT] draws=0 reason=bind#1 tex=... fd342b0 fmt=44 1920x1080 n=4352 min=0 max=0 mean=0 var=0 zeros=4352 ones=0
[CONTENT] ... 31 samples all identical
```
5. **全程 0 draw / 0 copy / 0 dispatch**：
```
[SUMMARY] why=binds binds=2400 draws=0 depthTextures=11 bound=8 usedByDraws=0 | clearRTV=1 clearDSV=0 copyRes=0 copySub=0 updSub=0 execList=0 dispatch=0
```
6. **调用量随游戏进退切换**：游戏前台 140 s 日志只增 +448 B（≈5 行）；`am force-stop` 后 12 s 增 +37,103 B（≈30 绑定/秒）。
7. **GPU 算力在但不在 D3D11**：游戏运行时 `\GPU Engine(*)\Utilization Percentage` 只有 `MuMuVMMHeadless` 的 3D 引擎 12.5%。
8. **进程模块表**：`nvwgf2umx.dll`(NVIDIA D3D11 UMD)、`vulkan-1.dll`(loader)、`nvoglv64.dll`(Vulkan ICD)、`nvgpucomp64.dll`、`d3dcompiler_47.dll`；**没有 `opengl32.dll`**。
9. **游戏自己说用 Vulkan**（`adb logcat`，游戏 pid 2796）：
```
V/GraphicsEnvironment: ANGLE Developer option for 'com.hypergryph.exastris' set to: 'default'
E/vulkan: Load vulkan library directly. so ...
D/goldfish_vulkan: on_vkEnumerateDeviceExtensionProperties: host has ext semaphore? win32 1 posix 0
E/goldfish_vulkan: vkCreateDevice return 0
I/UnityGfxDeviceW: ...
```

### 3.4 结论
D3D11 里根本没有游戏；`renderer_mode=dx` 只切换 GLES 后端，Vulkan 游戏不受影响。DisplayDepth「左紫右白」= ReShade 拿到全 0 深度；Gate 3「只有 UI 噪点」= 对已合成 2D 彩图做 DLAA 必然结果。

### 3.5 复现命令（摘要）
```powershell
Move-Item '<MUMU_DIR>\dxgi.dll' '...\dxgi.dll.reshade-off'
Copy-Item 'probe\build\d3d11.dll' '<MUMU_DIR>\d3d11.dll'
Copy-Item 'probe\build\d3d11.dll' '<MUMU_ROOT>\nx_device\12.0\device\d3d11.dll'
& '<MUMU_ROOT>\nx_main\MuMuManager.exe' control -v 1 launch
# 进 3D 场景后读 _stage\probe\d3d11_probe.log 的 [SUMMARY]/[CONTENT]/draws
# 恢复：删两处 d3d11.dll，dxgi.dll.reshade-off 改回 dxgi.dll
```

## 4. 第三轮：MuMu Vulkan 模式 + ReShade Vulkan 隐式层（12-05 08:24–08:52）

### 4.1 配方（来自 KIexster 安装器，`_stage/dl/KIexster-Installer.ps1`）
- 从 `ReShade_Setup_6.8.0_Addon.exe` 提取 `ReShade64.dll`（5,592,064 B / 6.8.0.2155，SHA256 `0CEE63F9…4B94F7`，与 Hypervisor 的 dxgi.dll 同源）；
- 清单 `%LOCALAPPDATA%\ReShade\MuMu\ReShade64_MuMu_Vulkan.json`：`name` 必须含 `renderdoc`（`VK_LAYER_reshade_renderdoc`），`api_version` 1.3.268，声明 `VK_EXT_tooling_info`；
- 注册位置：**必须 HKLM**（见 4.2）；
- MuMu 切 `render.mode.highperformance`（Vulkan）；把 dxgi.dll 改名避免 ReShade 双实例。

### 4.2 两处配方修正（实测）
1. **HKCU 注册无效**：MuMu 三个进程（`MuMuNxMain/MuMuNxDevice/MuMuVMMHeadless`）全是 ELEVATED，提权进程的 Vulkan loader **只读 HKLM、忽略 HKCU 与所有 `VK_LOADER_LAYERS_*`/`VK_LAYER_PATH` 环境变量**。`VK_LOADER_DEBUG=all` 原话：
```
Loader is running with elevated permissions. Environment variable VK_LOADER_LAYERS_ALLOW will be ignored
LAYER: Checking for Layer Manifest files in Registry at HKEY_LOCAL_MACHINE\SOFTWARE\Khronos\Vulkan\ImplicitLayers
```
用自写 `probe/vklayer_probe.c`（`vkEnumerateInstanceLayerProperties` + `vkCreateInstance`）对照：普通目录运行可见（count=5），系统 `Program Files` 目录下不可见（count=4）。改 HKLM 后层立刻生效。
2. **DLL 提取**：`[IO.Compression.ZipFile]::OpenRead(exe)` 返回 0 条目；必须扫 EOCD，`start = eocd - cdSize - cdOffset` 切出尾部 zip 再开。

### 4.3 实况（有进展但不够）
- `ReShade.log`：`Redirecting vkCreateInstance(...)`，实例扩展含 `VK_KHR_win32_surface`（Vulkan 模式确实用 Vulkan 交换链上屏）；两个 add-on 注册成功。
- `dlss5-feed.log`：`d12 in=1080 out=1079 | vk in=1080 out=1079`、`home: frame 1200 writes OUTPUT -> backbuffer image ...` → **Feeder Vulkan 路径在跑、能写回 backbuffer**。
- **但**：`Skipping device because it is not created with the "VK_KHR_swapchain" extension.` —— 3 次 `vkCreateDevice` 中有 1 个（游戏 3D 渲染设备）被 ReShade 跳过；ReShade 只给呈现设备建 runtime。
- 深度依旧平：真实 3D 场景里 DisplayDepth 仍「左半纯紫（127,127,255）+ 右半纯白（depth=1）」，`Depth probe`/`MV probe` 恒 0。
- **附加雷**：Feeder 的 D3D12↔Vulkan 共享资源互操作在进 3D 场景时崩溃：
```
[feed] MV 1950x1098 R16G16_FLOAT shared D3D12 -> imported as VkImage
[feed] CreateFeature raised 0xC0000005 (reading address FFFFFFFFFFFFFFFF) (caught; nothing submitted)
[feed] CreateFeature fault stack: renodx-dlss5.addon64 <- dlss5-feed.addon64 <- ReShade64.dll <- libGLESv2.dll <- libRenderer.dll
[feed] feature create crashed (caught; nothing was submitted); retrying ...
[feed] failure: resource build
```
随后 `MuMuVMMHeadless` 渲染线程死锁（CPU 3 s 只走 109 ms、双日志冻结），`am force-stop` 救不回，只能杀进程重启实例。

## 5. 第四轮：收走 guest Vulkan HAL 逼回 GLES（12-05 08:40–08:52）

前提：用户改 `system_disk_readonly=false`（`/system` rw）+ root + 渲染模式回 `dx`。

操作与结果：
1. `adb root` + `mv /system/lib64/hw/vulkan.ranchu.so /system/lib64/hw/vulkan.ranchu.so.off`；
2. 重启游戏 → logcat：`Load vulkan library directly. so 0x0`（加载失败），随后 `libEGL: loaded /system/lib64/egl/libGLESv2_emulation.so`，`goldfish_vulkan` 消失 → **GLES 回退确实发生**；
3. 但游戏黑屏、每帧刷错：
```
E/Unity: Kernel 'Init' not found
E/Unity: UnityEngine.ComputeShader:FindKernel(String)
E/Unity: UnityEngine.Rendering.Universal.SplineGpuInstancingDispatchPass:SetCompute(ComputeShader)
E/Unity: HG.Gryphon.GRNClusterForwardRenderer:.ctor(GRNClusterForwardRendererData)
```
ExAstris = Unity 2020.3.45f1 + 自定义 URP，强依赖 compute shader kernel；GLES 路径下 kernel 找不到 → 管线建不起来 → 不可玩。期间出现一次 `Process ... exited due to signal 9 (Killed)`（疑似模拟器/反作弊对系统改动或 root 的反应）。
4. **已立即还原**：`vulkan.ranchu.so` 改回原名，游戏恢复（标题页 + 60 FPS）。

补充（2026-12-05 09:0x 供参考）：guest `ro.opengles.version = 196609`（GLES 3.1），`/system/lib64/libGLESv2_enc.so` 导出 `glDispatchCompute`/`glMemoryBarrier` —— 说明系统层并非没有 compute；黑屏更可能是游戏 APK 只带 Vulkan shader 变体（或 ANGLE 编译失败）。这条线仍属"低把握备选"。

## 6. 三条路汇总

| 路线 | 深度进 ReShade | 失败点 |
|---|---|---|
| ① DirectX 模式 + dxgi 注入 | 否 | 游戏走 guest Vulkan→host Vulkan；D3D11 里 draw=0、深度全 0 |
| ② Vulkan 模式 + ReShade Vulkan 层 | 否 | 3D 设备无 `VK_KHR_swapchain` 被跳过；Feeder 互操作崩溃并锁死模拟器 |
| ③ 强制 GLES（收走 Vulkan HAL） | 未测到 | 回退成功但 URP compute shader 不可用 → 黑屏 |

## 7. "不要再试"清单

- ❌ 重跑 D3D11 探针（结论已定）；
- ❌ 调 ReShade `[DEPTH]` 参数 / Generic Depth heuristics / Copy 时机（层里根本没有游戏）；
- ❌ 再装 ReShade Vulkan 层指望它接管渲染设备（结构性 skip）；
- ❌ 改 guest `/system` / root 逼 GLES（黑屏 + 反作弊 signal 9 风险）；
- ❌ 在 D3D11 侧编译插桩版 ReShade（探针已证明该层无游戏，无意义）。

## 8. 证据索引

| 文件 | 内容 |
|---|---|
| `evidence/gate1-probe/PROBE_RESULTS.md` | D3D11 探针完整报告（本文 §3 的原始版） |
| `evidence/gate1-probe/d3d11_probe_run1.log` | 原始日志 1,598 行 / 179,614 B |
| `evidence/gate1-probe/scene_3d_evidence.png` | 取证时 3D 场景截图 |
| `evidence/gate1-probe/VULKAN_GLES_ROUTES.md` | Vulkan 层 + GLES 回退完整记录（本文 §4/§5 原始版） |
| `evidence/gate1-probe/vulkan-attempt1|2/` | 两次 Vulkan 尝试的 ReShade.log / dlss5-feed.log / DisplayDepth 截图 |
| `evidence/gate1/*.md` | 第一轮判定、更正、视觉复测、终判 |
| `evidence/gate2/STATUS_2122.md` | 场景内实测状态 |
| `evidence/gate1/RESEARCH_reshade_emulator_depth.md` | ReShade 上游对模拟器深度的修复调研（PCSX2/RPCS3） |
| `probe/d3d11_probe.c`、`probe/vklayer_probe.c` | 探针源码（保留） |

## 9. 现场（截至 2026-12-05）

guest HAL 已还原、游戏可启动；`dxgi.dll` 与两个 add-on 已复位；`ReShadePreset.ini` 的 `Techniques=DLSS5_Feed@DLSS5_Feed.fx` 与 `AutoSavePreset=1` 复原；HKLM 的 Vulkan 层已注销（清单文件保留在 `%LOCALAPPDATA%\ReShade\MuMu\`）。用户侧待回退：root（`root_mode=1`）建议关；`system_disk_readonly` 建议改回 true。
