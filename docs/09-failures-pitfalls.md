# 09 · 失败路线、事故与工程坑

> 本篇回答：哪些路我们走过且走不通、为什么、证据是什么；哪些事故踩过、怎么恢复的；以及那些"看起来是玄学、其实有明确处理方式"的环境坑。
> 目标不是罗列历史，而是**让后来者不再重走**。配套阅读：[01-overview.md](01-overview.md)（规则）、[02-architecture.md](02-architecture.md)（最终架构）、[04-build-deploy.md](04-build-deploy.md)（部署/回滚）、[07-remote-control.md](07-remote-control.md)（遥控通道）、[08-future-directions.md](08-future-directions.md)（后续路线）。
> 脱敏副本：[history/2026-12-04_Gate1_depth_deadends.md](history/2026-12-04_Gate1_depth_deadends.md)、[history/2026-12-05_environment_and_toolchain.md](history/2026-12-05_environment_and_toolchain.md)、[history/2026-12-04_gate0-3_records.md](history/2026-12-04_gate0-3_records.md)。

## 1. 总览：旧架构的门禁结论

在换到"宿主 Vulkan 深度桥"之前，项目按 Gate 推进。旧架构（DirectX 模式 + dxgi 注入 + 在 D3D11 里取深度）的结论：

| Gate | 内容 | 结论 | 一句话原因 |
|---|---|---|---|
| Gate 0 | ReShade 6.8 add-on 版以 `dxgi.dll` 注入 `MuMuVMMHeadless.exe` | **PASS** | 注入目标、图形 API（D3D11 FL 11_0）、交换链、2 个 runtime 全部确认 |
| Gate 1 | 在 ReShade 所在的 D3D11 层取游戏场景深度 | **FAIL** | 渲染设备与呈现设备分离，D3D11 里没有游戏 |
| Gate 2 | Feeder identity / 接线（特征创建、连续出帧） | **PASS** | 驱动升到 621.47、补齐 NGX/RenoDX 组件后 `feature ready`，出帧 48,000+（约 19.5 ms/帧 ≈51 fps） |
| Gate 3 | A/B 画质 | **无材质细节增益** | 对已合成的 2D 成品帧做 DLAA，只能产生 UI/边缘噪点 |
| Gate 4 | 性能基线 | 有基线、未达全部预算 | 成本随交换链像素线性增长 |

三条死路都围绕"让深度进入 ReShade"展开，**全部实测失败**；根因在 Gate 1 探针后确定，之后所有"在 D3D11 里调参数"的思路都被判死。新架构（M0–M3）的结论是另一套：M0 层加载、M1 抓深度、M2 桥打通、M3 性能回基线，全部 PASS。两条时间线见 [03-timeline-results.md](03-timeline-results.md)。

## 2. 死路一：DirectX 模式 + dxgi 注入（在 D3D11 里取深度）

**做法**：ReShade 挂 D3D11，开 Generic Depth，调 depth filter / copy 时机 / 分辨率过滤，指望拿到场景深度。

**证据**（自写 D3D11 代理探针，`src/probes/d3d11_probe.c`，导出 `D3D11CreateDevice(AndSwapChain)` 并 patch vtable）：

- D3D11 里 **`draws=0`**：`[SUMMARY] binds=2400 draws=0 depthTextures=11 bound=8 usedByDraws=0 | clearRTV=1 clearDSV=0 copyRes=0 copySub=0 updSub=0 execList=0 dispatch=0`。
- 12 个深度目标全是 `R24G8_TYPELESS`（fmt 44）+ D24_UNORM_S8_UINT，尺寸为 1920×1080 ×5、1920×42 ×1、35×1080 ×2、11×1080 ×2、24×24 ×2；对它们做 **31 次内容采样全部 `min=max=mean=var=0`**（1920×42 / 11×1080 / 24×24 是 UI 合成临时目标，不是 3D 场景深度）。
- 调用方全是 `libGLESv2.dll ← libRenderer.dll`（ANGLE 在用 D3D11，不是游戏）。
- 日志活跃度随游戏进退变化：游戏前台 140 s 只增 +448 B；`am force-stop` 后 12 s 增 +37,103 B（≈30 绑定/秒）。
- 游戏自己说走 Vulkan：`adb logcat` 里 `E/vulkan: Load vulkan library directly. so ...`、`D/goldfish_vulkan: ...`；GPU Engine 计数器只有 `MuMuVMMHeadless` 的 3D 引擎在跑（12.5%），但不在 D3D11。

**结论**：`renderer_mode=dx` 只切换 GLES 后端，Vulkan 游戏不受影响。ReShade 拿到的是 ANGLE 合成后的 2D 画面：DisplayDepth 实测"左半纯紫（法线恒定）/右半纯白（depth=1）"，Feeder `Depth probe` 恒 0。**在 D3D11 侧无论怎么调都不可能拿到深度**；Gate 1 判 FAIL 并终止旧架构。

> 当时已经排除的 9 类假说（不要再查）：ReShade 未注入 / 非 add-on 版 / 网络锁深度 / 交换链尺寸不匹配 / Generic Depth 尺寸过滤 / 深度拷贝时机 / 测量时在 2D 画面 / MSAA 干扰 / 注入错进程或 API。

## 3. 死路二：Vulkan 模式 + ReShade Vulkan 隐式层

**做法**：MuMu 切 Vulkan 模式，把 ReShade 的 Vulkan 隐式层注册到 HKLM（`VK_LAYER_reshade_renderdoc`），指望它接管游戏 3D 渲染设备、直接读到深度。

**证据**：

- ReShade 确实被加载：`ReShade.log` 有 `Redirecting vkCreateInstance(...)`，两个 add-on 注册成功；Feeder 的 Vulkan 路径也在跑（`d12 in=1080 out=1079 | vk in=1080 out=1079`、`home: frame 1200 writes OUTPUT -> backbuffer image ...`）。
- **但**：`Skipping device because it is not created with the "VK_KHR_swapchain" extension.` —— 3 次 `vkCreateDevice` 中有 1 个（游戏 3D 渲染设备）被跳过；ReShade 只给呈现设备建 runtime。深度仍平（DisplayDepth "左紫右白"，`Depth probe`/`MV probe` 恒 0）。
- **附加雷**：进 3D 场景时 Feeder 的 D3D12↔Vulkan 共享资源互操作崩溃：
  `CreateFeature raised 0xC0000005 (reading address FFFFFFFFFFFFFFFF) (caught; nothing submitted)`，
  `CreateFeature fault stack: renodx-dlss5.addon64 <- dlss5-feed.addon64 <- ReShade64.dll <- libGLESv2.dll <- libRenderer.dll`。
  随后 `MuMuVMMHeadless` 渲染线程死锁（CPU 3 s 只走 109 ms、双日志冻结），`am force-stop` 救不回，只能杀进程重启实例。
- 注册位置的坑（也是重要环境事实）：MuMu 三个进程全是 **ELEVATED**，提权进程的 Vulkan loader **只读 HKLM**，忽略 HKCU 与所有 `VK_LOADER_LAYERS_*` / `VK_LAYER_PATH` 环境变量（`VK_LOADER_DEBUG=all` 原话：`Loader is running with elevated permissions ...`）。普通目录下可见的层，在 `<MUMU_DIR>` 下不可见；改 HKLM 后才生效。

**结论**：ReShade 的 Vulkan 层对"没有 swapchain 的离屏渲染设备"是**结构性跳过**，不是配置问题；而且该模式下 Feeder 互操作会崩溃并锁死模拟器。不要再走。

## 4. 死路三：收走 guest Vulkan HAL 逼回 GLES

**做法**：`adb root` + `system_disk_readonly=false`，把 `/system/lib64/hw/vulkan.ranchu.so` 改名，逼游戏走 GLES/ANGLE，这样深度就会出现在 D3D11。

**证据与结果**：

1. GLES 回退**确实发生**：logcat 出现 `Load vulkan library directly. so 0x0`（加载失败）、`libEGL: loaded /system/lib64/egl/libGLESv2_emulation.so`，`goldfish_vulkan` 消失。
2. 但游戏**黑屏**且每帧报错（ExAstris = Unity 2020.3.45f1 + 自定义 URP，强依赖 compute shader kernel）：
   `E/Unity: Kernel 'Init' not found`、`UnityEngine.ComputeShader:FindKernel(String)`、`SplineGpuInstancingDispatchPass:SetCompute(...)`、`GRNClusterForwardRendererData ...`。
3. 期间出现过一次 `Process ... exited due to signal 9 (Killed)`（疑似反作弊或系统改动反应，**待核对**）。
4. 已立即还原 `vulkan.ranchu.so`，游戏恢复正常（标题页 + 60 FPS）。

**结论**：GLES 路径跑不起这条渲染管线；改系统 HAL 还会引入反作弊/稳定性风险。**不要再试**。

三条死路的对照：

| 路线 | 深度进 ReShade？ | 失败点 |
|---|---|---|
| ① DirectX + dxgi 注入 | 否 | 游戏 3D 不在 D3D11；`draws=0`、深度全 0 |
| ② Vulkan 模式 + ReShade Vulkan 层 | 否 | 3D 设备无 `VK_KHR_swapchain` 被跳过；Feeder 互操作崩溃并锁死模拟器 |
| ③ 收走 Vulkan HAL 逼 GLES | 未测到 | 回退成功但 URP compute shader 不可用 → 黑屏；signal 9 风险 |

## 5. 事故：add-on v4 启动崩溃（2026-12-05 15:28–15:36）

### 5.1 现象

v4 add-on 部署后，MuMu **每次启动约 3.2–3.5 s 稳定崩溃**；连续 5 次后实例进入 `VERR_VBOX_INVALID_VM_STATE`（`launch_err_code=-2135228414`），MuMu 界面报"运行异常"。

- `RenoDX-DLSS5-crash.log`：`code=0xC0000005 READ at 0x1 at=dxgi.dll+0x3d6e40`；
  `[stack] dxgi.dll+0x3d6e40 dxgi.dll+0xc1079 depth_bridge.addon64+0x21e8 depth_bridge.addon64+0x2f78 dxgi.dll+0x9f29c ...`。
- `depth_bridge.log`：每次都走 `AddonInit ok (v4 ...)` → `init_device api=45056` → `init_effect_runtime` → `experiment: DLSS5_MV_PROVIDER -> 5 ... (reload queued, reads '5')` → 进程死亡。v3 同样打 experiment 行，但接下来是 `init_device api=49152 / shm opened`，不崩。

### 5.2 反汇编定位

- `addon+0x21e8` = `poll_remote_controls` 里 `rt->find_uniform_variable("DLSS5_Feed.fx","MV_PIPELINE")` 虚调用（vtable +0xa0）的返回点；
- `dxgi.dll+0x3d6e40` = ReShade 里的 `strlen`（`mov (%rax),%dl`，rax=1）；
- 即：MuMu 启动阶段（effect runtime 刚建、`DLSS5_Feed.fx` 刚编译、实验钩子刚排队 reload）调 uniform API，ReShade 内部指针未就绪 → `strlen(1)` 崩溃。

### 5.3 根因

v4 新增的遥控通道在 `on_begin_effects` 里**每 64 帧无条件**调用 `find_uniform_variable`（用来判断 effect 是否加载），包括启动阶段；同时 add-on 会读 `MV_PROVIDER` 自动热切换 preprocessor，启动时就排队一次 effect reload（Feeder 2.0.0 已内置 provider=5，这一步本来就是多余的）。**两个新增行为叠加，放大了启动期 ReShade 内部状态的风险。**

### 5.4 修复（v4.1，已部署）

- 遥控/实验通道都挪到 `open_shm()` 且 `hdr->ready != 0` 之后（"真帧"之后才启用）；启动阶段只做深度绑定，不碰 uniform/technique/preset API。
- 不再使用 `find_uniform_variable`：uniform 改 `enumerate_uniform_variables(nullptr)`、technique 改 `enumerate_techniques(nullptr)`，按名字匹配（正是 v3 每帧都在用、从未出问题的路径）。
- 实验开关（`MV_PROVIDER` 热切换）保留，但要额外放 `EXPERIMENT_MV` 标记才生效。
- 产物：`depth_bridge.addon64` 317,320 B，sha256 `040F3774…FAAEC6`；回退用已知可用的 v3（286,113 B）。版本串 `AddonInit ok (v4.1 enum-remote, ...)`。

### 5.5 恢复步骤（已执行）

1. `MuMuManager control -v <实例> shutdown`（实例停止）。
2. 部署 v4.1 add-on（备份旧 v4）→ 启动实例，脚本报 `ADDON_V4_OK=1`。
3. 约 48 s 后检查：`is_process_started=true` / `is_android_started=true` / `launch_err_code=0`；`RenoDX-DLSS5-crash.log` 无新增记录；adb 连通；窗口守卫 `VERIFY=PASS`。

### 5.6 事故教训

- 遥控/实验类 API **必须晚于"真帧"启用**，启动阶段只做已验证过的事（绑深度）。
- 不要在启动路径上"顺手"加第二个动作（自动 reload）；**一次只改一处**，出问题能直接归因。
- 保留已知可用的二进制（v3）和部署脚本；崩溃后先回退再分析，别在崩溃现场继续加功能。

## 6. 环境坑速查

| 类别 | 现象 / 坑 | 处理 / 结论 |
|---|---|---|
| 构建 | `%TEMP%` 是 8.3 短路径（用户名/目录被截断成 `XXXXXX~1` 这类形式），VS bootstrapper / gcc 报 Permission denied、无法创建临时文件 | 编译/安装前显式设 `$env:TEMP`/`$env:TMP = <workspace>\_stage\tmp` |
| 构建 | UAC 关闭（`EnableLUA=0`）时 VS BuildTools 安装失败（exit 5002 / `0x80070005`），MSVC 本机不可用 | 本站改用 MinGW（或恢复 UAC 并重启）；文档默认 MinGW |
| 构建 | MinGW 里 `gcc.exe` 缺失，用 `cc.exe` / `c++.exe`；不把 `mingw64\bin` 放进 PATH 时 `cc` **无任何输出、exit=1** | 先 `$env:PATH = '<mingw>\bin;' + $env:PATH`；`cc` 静默失败时先怀疑 `cc1.exe` 的 `STATUS_DLL_NOT_FOUND` |
| PowerShell | 执行策略禁止直接跑 `.ps1` | 一律 `powershell -NoProfile -ExecutionPolicy Bypass -File xxx.ps1` |
| PowerShell | 含中文的 `.ps1` 存成 UTF-8 **无 BOM** 时，PowerShell 5.1 按 ANSI 解析报语法错 | 含中文脚本必须 UTF-8 **with BOM**；纯 ASCII 工具可无 BOM |
| 编码 | 层日志是 UTF-8，`Get-Content` 默认 ANSI 把中文显示成乱码（文件没坏） | 读日志加 `-Encoding UTF8`；读写含中文的源码或文本时显式 UTF-8，否则 ANSI 往返会二次编码写坏 |
| 路径 | 不要依赖"当前目录"：脚本从不同 shell / 计划任务启动时 CWD 不同；add-on/层里的日志与 marker 路径是**编译期绝对路径** | 工具一律用绝对路径（脚本里的 `<workspace>` 根、`MuMuManager`/`adb` 可执行文件）；脚本写 marker 的 `<BaseDir>` 必须与 add-on 编译期一致，否则遥控"看起来没反应" |
| PowerShell | 5.1 的 `-match` **默认忽略大小写**，查大写标记会把小写行全捞进来 | 用 `-cmatch` 或 `[regex]` 显式选项 |
| Vulkan 层 | 提权进程 loader **只读 HKLM**，HKCU 注册、`VK_LOADER_LAYERS_*`、`VK_LAYER_PATH` 全部无效 | manifest 注册到 `HKLM\SOFTWARE\Khronos\Vulkan\ImplicitLayers`（值名=绝对路径、DWORD 0）；注册前备份 |
| 网络 | GitHub 主站 / `raw.githubusercontent.com` 不可达；`api.github.com` 可达但限流；jsDelivr/ghproxy 全挂；知乎对服务器端 403 | `codeload.github.com` 可取 tar.gz；限流时等一下；需登录的页面人工贴文本/存 PDF 到本地 |
| MuMu | 低完整性/受限沙箱里**看不见 MuMu 进程**、写不进注册表 | 以 `MuMuManager info -v <实例>` 的 JSON 判定状态（`pid`/`is_process_started`/`is_android_started`/`player_state`/`main_wnd`/`render_wnd`），不要依赖窗口枚举 |
| MuMu | adb 同时暴露 `127.0.0.1:<port>` 与 `emulator-XXXX`，直接 `adb ...` 会报 "more than one device/emulator" | 一律 `adb -s <serial> ...` |
| MuMu | 子窗口（`mumuwin`/`nemuwin`）输入被 `WS_DISABLED` 挡住 | 合成输入前清标志、用完恢复；但覆盖层热键仍不可用（见 [07-remote-control.md](07-remote-control.md)） |
| ReShade | 进程内 2 个 effect runtime；覆盖层在本现场结构性不可用 | 参数改动一律走 add-on 遥控通道（见 [07-remote-control.md](07-remote-control.md)） |
| ReShade | `AutoSavePreset=1`：手改 `ReShadePreset.ini` 会被覆盖；遥控写值也会进 preset | 改前备份；固化预设走 `PRESET_COMMIT` 并保留备份；回纯默认要手动删多余项 |
| 截图 | 窗口最小化（`IsIconic=1`）时 `PrintWindow` 拿不到画面；300% DPI 下坐标/像素都不对 | 截图前还原并点击画面；进程内先 `SetProcessDPIAware()` |
| 部署 | 运行中的 DLL/add-on 被 `MuMuVMMHeadless` 映射，`Copy-Item` 报占用 | 先 `control -v <实例> shutdown` → 覆盖 → `launch` |
| gfxstream | `vkCmdCopyImageToBuffer` 直接写主机可见缓冲是**逐像素慢回读**：6 MB ≈ 19 ms，且开销与字节数成正比（只拷 1 行 6 KB → 帧率回到 48 fps） | 先拷到 `DEVICE_LOCAL` 线性缓冲、再 `vkCmdCopyBuffer` 到主机（`COPY_VIA_DEVICE`，默认开） |
| 内存类型 | host-visible 默认按 `HOST_VISIBLE` + `HOST_COHERENT` 选型会落到 WC 内存，CPU 读 6 MB 做行翻转要 24.7 ms/帧 | 优先 `HOST_CACHED`（实测发布 0.67–0.79 ms/帧）；非 coherent 时 `vkInvalidateMappedMemoryRanges` |
| 层抓取 | `vkCmdCopyImageToBuffer` 区域必须 ≤ staging 大小；候选图可能比预期大（4096×2048 阴影图 vs 假定 1920×1080） | staging 按候选实际尺寸**按需扩容**；否则越界直接崩 `MuMuVMMHeadless`（MuMu 界面提示"运行异常，请重启"） |
| 统计 | `shm_publish()` 与 `capture_finish()` 各自 `++` 一次计数 → header `frame` 每次发布 +2、`n%300==1` 的统计日志永不触发 | "没有统计日志"不等于"没发布"；先查计数逻辑，用直接 map shm 的 `dump_shm.py` 最可靠 |
| 统计 | 帧窗口统计 `win = n - prev` 的 `prev` 取错（取成上一帧而非上次统计）→ 日志出现"发布 14791 ms/帧、抓取 0.0 fps"的累计值假象 | 统计口径要单元自证；异常数字先怀疑口径，再怀疑性能 |
| marker | 数值 marker 旧版"删文件不恢复默认" → 曾误测出"48 fps + 深度全 0" | 改成"文件不存在 = 恢复默认"；测试前显式写全开关值 |
| 日志 | 层/add-on 每帧一行日志 = 每帧 `CreateFile`+`WriteFile`+`CloseHandle`（约 27 次/秒），会误伤 fps 测量 | 测性能前确认日志已节流（统计行按 300 帧输出） |
| 启动 | `control -v <实例> launch` 返回 `errcode 0` 但 `is_process_started:false` | 直接再跑一次 `launch`，不要先怀疑层/add-on |
| 崩溃恢复 | 连续 5 次启动崩溃后实例进入 `VERR_VBOX_INVALID_VM_STATE` | 先替换/回退崩溃源（已知可用版本），再 `shutdown`/杀进程后 `launch`；不要对着坏实例反复重试 |
| 判断 | Generic Depth 报"1920×1080、the right size"，就以为深度存在；实际内容全 0 | **元数据 ≠ 内容**：尺寸/格式/绑定都对也可能全 0，必须采样内容（探针 31 次全 0 才定案） |

## 7. 工程经验教训

1. **先立止损门**：开新方向前先写下"出现什么就判死"。M1 的止损门是"渲染设备上根本没有深度附件 → 新方向不成立"；Gate 1 的止损门是"深度不可得 → 终止旧架构"。判死后不恋战。
2. **A/B 单变量**：性能归因用四段 A/B（基线 `PAUSE`+`NO_UPLOAD` / 只 copy `NO_PUBLISH` / copy+发布 / 全链路），每段 40 s 看 `600 frames` 行；MV 估计器用 provider 0 vs 5。任何一项的实验设计都要能回答"如果变快/变慢，是哪个变量造成的"。
3. **一次只改一处**：v4 把"遥控通道"和"启动期自动 reload"同时加进去，两个都是启动期新行为，崩溃后无法直接归因；修复时拆开、只留必要的枚举 + 门控。
4. **日志要节流**：每帧写文件会自己制造瓶颈；性能测量前先确认日志频率，必要时先关日志再测。
5. **证据链优先于假设**：Gate 1 先排除了 9 类假设，最后靠自写 D3D11 代理探针的 `draws=0` 与 31 次全 0 采样定案；再用 `adb logcat`、模块表、GPU 计数器多源交叉。关键日志/截图/哈希都留档在本地 `evidence/`（不随仓库分发），引用时给出文件与数字。
6. **元数据不等于内容**：尺寸、格式、绑定、调用栈都对，内容也可能是空的；判定"有没有"必须看内容（采样/方差/图像）。
7. **指标口径要自证**：计数器别重复自增，窗口统计别用错起点；看到"0 fps / 14791 ms"这类极端数字，先查统计代码再看性能。
8. **可回滚优先**：DLL 有备份和已知可用版本（v3）；层有 `ENABLE` 空转开关；HKLM 注册前备份；preset 每次实验前备份；guest 侧任何改动前先做 VM 快照/磁盘备份。
9. **只读先行**：层从 M0 只打日志 → M1 一次性 dump → M2 每帧回读，每一步只增加最小必要写入（`FORCE_STORE` 是唯一必须改的渲染行为）；事故爆炸半径小。
10. **覆盖层不可用就别硬刚**：这是结构性问题（[07-remote-control.md](07-remote-control.md) §1），把精力放在替代通道上，比找热键/换输入法有效得多。

## 8. 不要再试清单（汇总）

- ❌ 重跑 D3D11 探针，或调 ReShade `[DEPTH]` 参数 / Generic Depth heuristics / copy 时机 / 换 ReShade 版本——D3D11 层里根本没有游戏。
- ❌ 在 D3D11 侧编译插桩版 ReShade——探针已证明该层无游戏，无意义。
- ❌ 再装 ReShade Vulkan 层指望它接管渲染设备——对无 swapchain 设备的 skip 是结构性的。
- ❌ 改 guest `/system` / 收走 Vulkan HAL 逼 GLES——黑屏 + 反作弊/`signal 9` 风险。
- ❌ 在启动阶段调 uniform/technique/preset API，或使用 `find_uniform_variable`（v4.1 起全部改枚举）。
- ❌ 删除 marker 当作"回滚"（状态型语义，见 [07-remote-control.md](07-remote-control.md) §5）。
- ❌ 运行中覆盖 DLL/add-on——先 shutdown 模拟器。
- ❌ 用大窗口/4K 全屏测桥或 Feeder 性能——成本随交换链像素线性增长（分辨率契约见 [05-performance.md](05-performance.md)）。
- ❌ 把"尺寸/格式对"当成"深度对"——必须采样内容。
- ❌ 用 1/2/3 当一次性 marker 值——必须 epoch-ms（见 [07-remote-control.md](07-remote-control.md) §2.3）。

> 证据索引见 [11-evidence-map.md](11-evidence-map.md)；原始复盘（脱敏）见 [history/](history/) 与 [sessions/](sessions/)。
