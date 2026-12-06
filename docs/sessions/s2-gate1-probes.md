# S2 · Gate 0/1 取证：D3D11 深度探针与三条死路（2026-12-04 → 12-05）

> 会话主题：继续部署 D3D11 深度探针，为 Gate 1（ReShade 能否拿到 ExAstris 的场景深度）取证；三条路线全部实测失败后，判 Gate 1 FAIL 并收尾转向新方向 A1。
> 脱敏约定：`<workspace>` = 本地工作区根目录；`<MUMU_DIR>` = MuMu 的 Hypervisor 安装目录（宿主侧注入点）。本机用户名、其余绝对路径、原始日志与截图均不进入公开仓库。

## 元信息

| 项 | 内容 |
|---|---|
| 会话短 id | `2639f958`（完整 session id 保留在本地记录） |
| 时间跨度 | 2026-12-04 21:20:05（创建）→ 2026-12-05 12:38:58（末次事件）；首次实际交互在 2026-12-05 07:42 |
| Turn 数 | 13 |
| user 消息数 | 20（其中 1 条为自动压缩 checkpoint、1 条后台 subagent 回报、1 条 plan mode 通知；人类输入约 17 条）(待核对) |
| 工具调用数 | 394 |
| 主题 | Gate 0/1 取证：D3D11 深度探针与三条死路；收尾重写 HANDOFF、立项新方向 A1 |
| 结论 | Gate 1 = **FAIL**（机制性失败）；现场恢复；A1（宿主 Vulkan 隐式层 + ReShade add-on 深度桥）转入 S3 |
| 核心证据 | `<workspace>/evidence/gate1-probe/`、`<workspace>/evidence/gate1/`（私有，未公开） |

## 1. 起点与诉求

- **项目目标**：让 DLSS5-Feeder 在 MuMu 12（Windows 上的 Android 模拟器）里对 Unity 游戏 ExAstris 工作。Feeder 需要 ReShade 提供 `color + depth + motion vector` 三项输入，合成 DLAA 契约后调用真 DLSS/NGX 并写回；Gate 0（注入）此前已 PASS，唯一缺口是**场景深度**。
- **前序状态**（更早的会话，详见 `<workspace>/history/2026-12-04_Gate1_depth_deadends.md`）：12-04 20:12–21:54 已做第一轮 Gate 1 排查，把问题当参数问题逐条验证，排除 9 类假说（注入失败 / add-on 构建 / 网络锁定 / 尺寸不匹配 / Generic Depth 过滤 / 拷贝时机 / 2D 时序 / MSAA / 错进程）后终判不通过；现象是 `Depth probe` 恒 0，而 `MV probe` 正常（mean |mv| 0.045 px、69% 非零）。当时的疑点集中在 ANGLE 是否把 3D 画到离屏 FBO、深度是否根本没进 D3D11。
- **本会话起点**：HANDOFF §5 留了一份操作手册——写一个与系统 `d3d11.dll` 同名的代理 DLL，插在 ANGLE 与系统 D3D11 之间，直接读「这一层到底有没有真深度」。S2 的第一条人类指令就是：读 HANDOFF.md，从第 5 节操作手册继续，先部署 `probe/build/d3d11.dll` 取深度真值。
- **贯穿规则**：深度不可得 → 直接判 Gate 1 失败并终止；**不许提出绕过深度的替代方案**（假深度 / 单目估计等）；审美判定权在人类；中文交流。
- **本会话内的规则变更伏笔**：为验证「逼游戏回退 GLES」路线，用户在 12-05 08:45 明确授权改 MuMu 系统盘为可写并给 root（此前“不碰 guest/root”的约束）。该变更在 Turn 12 收尾时写入 HANDOFF §1：**取消“不碰 guest/root”约束，但改动前必须可回滚**；“不许绕过深度”的规则不变。

## 2. 时间线（按 Turn）

### 2.1 Turn 一览

| Turn | 时间（12-05） | 用户输入（摘要） | 关键动作 → 结果 |
|---|---|---|---|
| 1 | 07:42 | 从 HANDOFF §5 继续部署 d3d11 探针取深度真值；并追问“没进游戏是不是本来就没深度” | 核对 vtable 发现探针 4 个致命 bug → 修复重编 → 部署 `<MUMU_DIR>` 与 ANGLE 目录 → 被 ANGLE 加载，深度资源存在但 draws=0、31 次采样全 0 → 起游戏取证 → 日志冻结 → GPU 计数器 / 模块表 / logcat 证明游戏走 Vulkan → 写 `PROBE_RESULTS.md`、恢复现场 |
| 2 | 08:11 | 读 `PROBE_RESULTS.md` 新增内容，先讲方法再行动 | 判断补 `OpenSharedResource`/`Present` 钩子只补叙事、不改结论；提出两项只读检查 + 一次「装 v5 探针并禁 guest Vulkan」的实验，请用户在动 / 不动 root 间二选一 |
| 3 | 08:15 | 指出拿错了文件，应看 HANDOFF 新增的第 13 部分 | 读懂 §13 的 Vulkan 配方并纠正两处：DLL 提取必须按 EOCD 切片、否则读 0 条目；计划先做 B（只读准备）再做 A（实测），请用户关 NVIDIA App 的 Smooth Motion 并确认知情同意 |
| 4 | 08:24 | Smooth Motion 找不到、MuMu 模式已切；叠加层挡住画面无法操作；要求先关 DisplayDepth | 提取 `ReShade64.dll`（5,592,064 B / 6.8.0.2155，与 `dxgi.dll` 同源）、写 manifest、HKCU 注册失败 → 1114 → 定位「提权 loader 只读 HKLM」→ HKLM 注册成功；ReShade 以 Vulkan 层驻留（api=vulkan、presents=446）；F11 关效果把画面还给用户 |
| 5 | 08:40 | 已进入 3D 场景 | 复查：层生效、Feeder Vulkan 路径在写回 backbuffer；但 `Skipping device … VK_KHR_swapchain` → 深度仍平；`/system` 只读导致 `mv` 失败；提出「系统盘可写 + root + 改回 dx + 收 HAL」四步，请用户拍板 |
| 6 | 08:45 | 已改系统盘可写、给 root、渲染模式回 dx（并提醒 MuMu 反作弊严苛）；反馈屏幕全紫 | 收走 guest Vulkan HAL → GLES 回退成功但 URP compute 起不来 → 黑屏；紫色是效果层异常；关效果、还原现场、写 `VULKAN_GLES_ROUTES.md`；**判 Gate 1 FAIL** |
| 7 | 08:53 | 问能否在虚拟机内抓深度图再同步给宿主 | 否：时序、闭源摄入端、反作弊三个硬障碍；改提「宿主侧 Vulkan 深度 dump 探针」（只取证，不救项目） |
| 8 | 08:57 | 要求按文档复盘之前做了什么、试了哪些方法 | 完整复盘：Gate 0 通过、9 假说排除、D3D11 探针三轮的证据链 |
| 9 | 09:02 | 不甘心沉没成本（用户自述约 2 亿 tokens），要求发散新思路 | 挖出四条新事实（同进程双栈、`DEPTH` 绑定可由 add-on 覆盖、Feeder 只认该绑定、GLES 支线复核）→ 发散清单，选定 A1 为主线：1–1.5 周、把握 40–60%；C2 最小观察层 1–2 天、80–90% 先做 |
| 10 | 09:34 | 给了一个知乎链接 | 知乎服务端反爬，直连 / API / 镜像 / 代理全部 403；请用户贴正文、存 PDF/HTML 或截图 |
| 11 | 09:37 | 提供 `ziliao.txt`（用户粘贴的 RenderDoc 魔改文章） | 文章独立复现「渲染设备与呈现设备分离」，A1 前提由推断升级为第三方佐证；RenderDoc 取证降级为可选；进入 plan mode |
| 12 | 09:45 | 计划模式；决定新开对话，本期收尾：精简 HANDOFF、死路归档、社区调研、整理工作区 | HANDOFF 36 KB/274 行 → 15.3 KB/149 行；拆出 3 篇 history；产出 `RESEARCH_host-vulkan-depth.md`（84 KB）；归档 62 张现场截图、35 件探针现场、62.7 MB 过时下载；写新会话开场提示 |
| 13 | 12:37 | 问 ReShade 图层切换的信息是否已入库 | 补 `RESHADE_VULKAN_LAYER_SWITCH.md`（14 KB/172 行）；全仓 51 条本地链接 0 失效；标注 HKLM 当前已是 A1 的层、文档仅作历史参考 |

### 2.2 重点事件一：D3D11 探针取证（Turn 1）

- 部署前逐个对照 ReShade 6.8 的 vtable 顺序，发现原探针 4 个致命缺陷：`DrawInstanced` 槽位写成 17（实际 21，17 是 `IASetInputLayout`，照原样部署会崩模拟器）；context 钩子死守卫（`g_origOMSetRT` 正是该函数里才填的指针，首调必 NULL）；24 位深度只读最低字节；`[SUMMARY]` 只挂在 draw 计数上（draws 恒 0 时什么都不打）。
- 修复后补上「绑定时直接读深度内容」与「调用方模块回溯」，部署到 `<MUMU_DIR>` 与 ANGLE 目录各一份，同时把 ReShade 的 `dxgi.dll` 改名移走，避免 vtable 钩子互踩。
- 硬数据（3D 场景、游戏前台约 140 s）：
  - **0 draw**：`Draw/DrawIndexed/DrawInstanced/DrawIndexedInstanced` 四个钩子合计 0；2400 次绑定中 `clearDSV/copyRes/copySub/updSub/execList/dispatch` 全 0，`clearRTV` 仅 1。
  - **深度全 0**：12 个深度目标全是 `R24G8_TYPELESS`(fmt 44)、DSV 格式 `D24_UNORM_S8_UINT`(45)、`bind=0x48`，尺寸为 1920×1080 ×5、1920×42、35×1080 ×2、11×1080 ×2、24×24 ×2（都是 UI 合成用的临时目标）；31 次内容采样（覆盖 bind#1/2/3 与每 200 次绑定的稳态点）**全部 min=max=mean=var=0**。
  - **调用方不是游戏**：调用栈全为 `libGLESv2.dll ← libRenderer.dll`，即 ANGLE 在用 D3D11。
  - **调用量随游戏进退切换**：游戏前台 140 s 日志只增 +448 B（约 5 行）；`am force-stop` 后 12 s 增 +37,103 B（约 30 次绑定/秒），说明钩子没坏、是渲染路径换了。
  - **GPU 在但不在 D3D11**：系统 3D 引擎占用只有 `MuMuVMMHeadless` 的 12.5%，而该进程 D3D11 draw=0；模块表有 `vulkan-1.dll`（Khronos loader）与 `nvoglv64.dll`（NVIDIA Vulkan ICD），**没有 `opengl32.dll`**。
  - **游戏自证走 Vulkan**：logcat 出现 `Load vulkan library directly`、`goldfish_vulkan`、`UnityGfxDeviceW` 等行。
- 两条从原始日志里摘出的代表行（完整日志为本地私有）：

  ```
  [SUMMARY] why=binds binds=2400 draws=0 depthTextures=11 bound=8 usedByDraws=0 | clearRTV=1 clearDSV=0 copyRes=0 ...
  [CONTENT] draws=0 reason=bind#1 fmt=44 1920x1080 n=4352 min=0 max=0 mean=0 var=0 zeros=4352 ones=0
  ```

- 结论：`renderer_mode=dx` 只切换 **GLES 后端**（ANGLE→D3D11 服务 Android 桌面），Vulkan 游戏完全绕开它。**深度从来没有出现在 ReShade 所在的 D3D11 层**——这解释了此前所有「深度常量、法线纯紫」的现象。

### 2.3 重点事件二：Vulkan 模式尝试（Turn 3–5）

- 做法：把 ReShade 从 dxgi/D3D11 代理换成 **Vulkan 隐式层**，挂到宿主真正跑游戏的 Vulkan 设备上。层名必须含 `renderdoc`（MuMu 用 `VK_LOADER_LAYERS_ALLOW=*renderdoc*` 过滤），注册进 HKLM；`dxgi.dll` 移走（一个进程只允许一个 ReShade）；MuMu 切 `render.mode.highperformance`（Vulkan 模式）让上屏也走 Vulkan。
- 两处配方级修正（后续写进 HANDOFF §14，避免下次重踩）：
  1. **层必须注册到 HKLM，不是 HKCU**：MuMu 三个进程全是提权进程，提权进程的 Vulkan loader 只读 HKLM。loader 自己的调试日志说得很直白：

     ```
     Loader is running with elevated permissions. Environment variable VK_LOADER_LAYERS_ALLOW will be ignored
     ```

  2. **ReShade64.dll 不能直接 `ZipFile.OpenRead` 安装器**：官方安装器是 .NET PE 尾部追加 zip，直接读是 0 条目；必须扫 EOCD、按 `start = eocd - cdSize - cdOffset` 切出 zip 再打开。
- 进展：层加载成功，`ReShade.log` 出现 `Redirecting vkCreateInstance`，实例扩展含 `VK_KHR_win32_surface`（证明 Vulkan 模式的上屏确实走 Vulkan 交换链）；Feeder 的 Vulkan 路径在跑、能写回 backbuffer。
- 卡点：3 次 `vkCreateDevice` 中有一个（**游戏 3D 的渲染设备**）被 ReShade 跳过——因为该设备没有 `VK_KHR_swapchain`，ReShade 只给呈现设备建了 runtime：

  ```
  Skipping device because it is not created with the "VK_KHR_swapchain" extension.
  ```

- 附加雷：Feeder 的 D3D12↔Vulkan 共享资源互操作一进 3D 场景就崩溃（`CreateFeature` 0xC0000005），并把 MuMu 渲染线程一起锁死——只能杀进程重启实例（详见 §4）。

### 2.4 重点事件三：收走 guest Vulkan HAL 逼回 GLES（Turn 6）

- 前提：用户改 `system_disk_readonly=false`（`/system` 变 rw）+ root + 渲染模式回 `dx`。
- 操作：`adb root` 后把 `/system/lib64/hw/vulkan.ranchu.so` 改名为 `.so.off`；重启游戏后 logcat 出现 `Load vulkan library directly … so 0x0`（加载失败），随后加载 `/system/lib64/egl/libGLESv2_emulation.so`，`goldfish_vulkan` 消失 → **GLES 回退确实发生**。
- 结果：黑屏、每帧刷错。ExAstris 是 Unity 2020.3.45f1 + 自定义 URP，强依赖 compute shader kernel；GLES 路径下 kernel 找不到，渲染管线建不起来，不可玩。期间还出现一次 `signal 9 (Killed)`（疑似模拟器 / 反作弊对 root + 改系统分区的反应）。
- 插曲：全屏紫色不是游戏问题，而是 `DLSS5_Feed.fx` 在无效深度 / MV 下整屏输出异常的效果层；F11 关掉效果后画面恢复（标题页、60 FPS）。
- 处置：立即把 `vulkan.ranchu.so` 改回原名，游戏恢复；宿主侧 `dxgi.dll`、两个 add-on、`ReShadePreset.ini` 全部复位。

### 2.5 重点事件四：终判与规则变更

- 12-05 上午三条路全部实测失败，按用户规则**判 Gate 1 FAIL 并终止**。其中 D3D11 侧「编带日志的 Generic Depth add-on 看它为什么不选深度」被明确作废——因为该层根本没有游戏，插桩没有意义。
- 三条路的终判对照：

| 路线 | 结果 | 卡在哪 |
|---|---|---|
| DirectX 模式 + dxgi 注入（原方案） | 深度拿不到 | 游戏走 guest Vulkan → host Vulkan；D3D11 里 draw=0、31 次深度采样全 0 |
| Vulkan 模式 + ReShade Vulkan 隐式层 | 深度仍拿不到 | 游戏 3D 画在不带 swapchain 的设备上，ReShade 只挂了呈现设备 |
| 强制 GLES（收走 guest Vulkan HAL） | 游戏黑屏 | 回退成功（`libGLESv2_emulation.so`），但 URP 要 compute shader，管线起不来 |

- 规则变更时间点：08:45 用户口头授权 guest / 系统盘改动（推翻此前“不碰 guest”的约束）；Turn 12（09:45 起）收尾写文档时形式化进 HANDOFF §1——**guest 侧修改（root、系统分区、APK/IL2CPP 注入）技术上开放，但改动前必须可回滚；能宿主侧解决的不优先改 guest；不做假深度**。

### 2.6 重点事件五：转向宿主 Vulkan 隐式层（Turn 9–11）

- Turn 9 从四条新事实出发提出 A1：① 同一进程 `MuMuVMMHeadless.exe` 里同时有 ANGLE/D3D11 栈与 `vulkan-1.dll`+`nvoglv64.dll` 的 Vulkan 栈，深度就在后者，**可以在进程内握手**；② ReShade 的 `DEPTH` 语义绑定是 add-on 可写的（`update_texture_bindings("DEPTH", …)`，Generic Depth 本身就这么干）；③ Feeder 只读 ReShade 的 `DepthBufferTex`，所以问题从“让 ReShade 自己找到深度”变成“把深度送到 ReShade 手上”；④ GLES 支线复核：guest `ro.opengles.version=196609`（GLES 3.1）、`libGLESv2_enc.so` 导出 `glDispatchCompute`，上次黑屏更可能是游戏 APK 只带 Vulkan shader 变体。
- 发散清单按性价比排序：A1 宿主 Vulkan 深度泵为主线（1–1.5 周、40–60%）；A1a CPU 桥为第一个里程碑（3–5 天、55–65%）；C2 最小只读观察层先做（1–2 天、80–90%）；C1 RenderDoc/Nsight 抓帧为加速器（2–4 小时、约 50%）；B1 GLES 路线复活为低成本支线。
- A1 形态：宿主进程内自写一个 **Vulkan 隐式层**抓「渲染设备」的深度 → 共享内存 / 共享纹理 → 自写 **ReShade add-on** 覆盖 `DEPTH` 绑定。与失败的路线②区别在于：不指望 ReShade 自己的 Vulkan runtime 接管无 swapchain 设备，而是绕过 ReShade 的 Vulkan 侧，直接把深度塞进它的 D3D11 runtime。
- Turn 11 拿到外部佐证：用户粘贴的 RenderDoc 魔改文章指出模拟器里「渲染设备（离屏）与呈现设备分离，原版工具只盯呈现设备」——与本项目探针结论完全一致，A1 的前提从“推断”升级为“第三方独立验证”。

### 2.7 收尾：文档重写、工作区整理与社区调研（Turn 12–13）

- **HANDOFF 重写**：36 KB / 274 行 → 15.3 KB / 149 行，变成「新方向入口」：§0 现状、§1 规则（含 guest/root 解禁）、§2 已确认事实与三条死路速查、§3 A1 关键机制（带 ReShade 源码行号）、§4 架构图 + M0–M4 里程碑 + 止损门、§5 M0/M1 操作手册、§6 现场、§7 环境坑、§9 资产索引、§10 开场提示。
- **历史归档**：死路与环境内容拆成 3 篇自包含 history 文档（Gate1 三条死路、Gate0-3 记录、环境与工具链）；工作区整理为 `HANDOFF.md`、`README.md`、`docs/`、`history/`、`evidence/`、`probe/`、`assets/`、`archive/`、`_stage/`，归档 62 张现场截图、35 件探针现场、VS 安装失败日志、62.7 MB 过时下载，并写归档清单与还原命令。
- **社区调研**（后台 subagent）：产出 84 KB / 7 章 / 34 条外链的调研报告。关键结论：Q1 有直接先例（AOSP gfxstream 的 `RenderDocWithMultipleVkInstances` 级联捕获 + 一篇中文 RenderDoc 魔改文章），但 RenderDoc 上游明确拒绝同 `VkInstance` 多 `VkDevice`，**不要指望 RenderDoc 取深度**；Q6 ReShade 官方支持（Generic Depth 就用 `update_texture_bindings("DEPTH")`，可用 `DisabledAddons=Generic Depth` 关闭）；Q5 共享句柄方向唯一（D3D11/D3D12 → Vulkan 可导入，反向不成立，keyed mutex 不能跨 API 同步）；Q4 硬约束（MSAA 深度不能直拷、D24 需转换、帧边界启发式）；Q10 没有同类项目先例 → **A1 属首创，需自研**。
- **Turn 13 补文档**：把散落在 history 与日志里的「ReShade 形态切换（dxgi ↔ Vulkan 隐式层）」整理成 `RESHADE_VULKAN_LAYER_SWITCH.md`（172 行），覆盖两种形态、HKLM 前置事实、资产清单、完整步骤、验证清单、回滚四步、排错表；挂进 HANDOFF §9 与 README 后，全仓 51 条本地链接 0 失效。

## 3. 关键决策与理由

1. **判死 D3D11 路线（机制性失败，不是参数问题）**：0 draw、31 次采样全 0、调用栈全为 ANGLE、游戏 logcat 自证 Vulkan——四项互证说明深度不在这一层。因此继续调 ReShade `[DEPTH]` 参数、Generic Depth heuristics、拷贝时机全部无意义，后续会话不再重跑。
2. **不补 `OpenSharedResource`/`Present` 钩子**：补了只能证明「画面经共享纹理进 D3D11」这最后一环叙事，不改变 Gate 1 结论；且 `Present` 钩需要自造 trampoline，风险大于收益。
3. **优先 GLES 回退、其次 Vulkan 层**：GLES 路线复用已经跑通的 D3D11 ReShade+Feeder 栈，代价最小、收益最直接；Vulkan 层要动 ReShade 的 Vulkan runtime 与 Feeder 的 Vulkan 路径，是另一个量级的工程。实测后 GLES 失败（URP compute），但据此彻底排除了一条路。
4. **层注册从 HKCU 改到 HKLM**：不是猜的，是 `VK_LOADER_DEBUG=all` 直接给出 loader 自述（提权进程忽略环境变量、只查 HKLM），并用自写 `vklayer_probe.c` 做了同 exe 不同目录 / 有无 MuMu 环境变量的 A/B 对照。
5. **最终判 Gate 1 FAIL，而不是“改 ReShade 源码硬上”**：ReShade 只给带 swapchain 的设备建 runtime，要改它需 MSVC + 大量 Vulkan 侧改动；本机 UAC 关闭导致 MSVC 不可用，且这超出“取证”范围。用户规则是“深度不可得即终止”，继续硬改违背规则。
6. **RenderDoc/Nsight 只作可选取证，不做实时深度源**：它们是「抓一帧 → 离线重放」的工具，没有实时纹理输出通道；原版在 MuMu 的 dx 模式下大概率定不了帧（靠 present 定帧边界，而渲染设备不 present）；文章里那个级联补丁需要 MSVC 编译 RenderDoc，本机装不上 VS。
7. **转向 A1（宿主 Vulkan 隐式层）**：四项技术事实 + 三方面成本优势（不改 ReShade、不改 Feeder、不碰 guest）+ 进程内双栈可握手；且 A1 是“让真深度可得”，不属于被禁止的“绕过深度”。A1 的第一步 C2（最小只读观察层，1–2 天、把握 80–90%）无论后续走不走都能把「深度到底存不存在」钉死。
8. **收尾方式：新开会话 + 精简 HANDOFF + 旧内容归档**：S2 上下文已很长且有大量试错，新方向需要干净的入口；HANDOFF 重写为「现状 / 已确认事实 / A1 机制 / 里程碑 / 操作手册 / 资产索引 / 开场提示」，死路与环境坑拆成自包含 history 文档，避免旧结论污染新会话。

## 4. 失败与事故

| 事件 | 经过 | 影响 / 处理 |
|---|---|---|
| 探针 4 个致命 bug | vtable 槽位错（DrawInstanced 17→21）、context 钩子死守卫、24 位深度读错、SUMMARY 只挂 draw | 原样部署会崩模拟器；部署前核对 ReShade 头文件后全修，重编成功 |
| 首轮探针数据缺口 | 日志只有 `[DEV]` 没有 `[CTX]`，绑定全没记录 | 定位为守卫条件逻辑错误；修复后补「绑定时读内容」，才拿到 31 次全 0 |
| 日志在 7:54:00 冻结 | 游戏进 3D 场景时段 D3D11 日志完全停止增长 | 一度怀疑探针锁死渲染线程；后经 GPU 计数器 + 模块表 + logcat 证实是游戏切到 Vulkan 路径，探针无责 |
| Vulkan 层一开始不加载 | HKCU 注册、manifest 正确、过滤器已模拟，但 `ReShade64.dll` 未被映射；loader 报 `error 1114`（DLL 初始化例程失败） | 逐层排除清单 / 过滤 / ReShade 条件加载，最终定位提权 loader 只读 HKLM；改 HKLM 后立即生效 |
| DisplayDepth 覆盖游戏画面 | 叠加层挡住游戏画面，用户无法操作 | 用户要求先关效果；F11 关闭后画面归还——此后的远程开关都优先保证可操作性 |
| Feeder D3D12↔Vulkan 互操作崩溃 | 进 3D 场景即 `CreateFeature` 抛 0xC0000005 访问违例，抛异常后重试 | `MuMuVMMHeadless` 渲染线程死锁（CPU 3 秒只走 109 ms、两个日志同时冻结），`am force-stop` 救不回，只能杀进程重启实例 |
| GLES 回退黑屏 | HAL 收走后回退成功，但 URP compute kernel 找不到，Unity 每帧刷同类报错 | 不可玩；立即还原 `vulkan.ranchu.so`，游戏恢复标题页 + 60 FPS |
| 疑似反作弊反应 | 改系统分区 + root 期间出现一次 `Process … exited due to signal 9 (Killed)` | 无法归因，但用户提醒 MuMu 反作弊严苛；用户侧 root / 系统盘可写被建议改回 |
| 紫色全屏 | 效果层在无效深度 / MV 下整屏输出异常 | 关闭效果即恢复；记录为“先关效果再操作”的经验 |
| 知乎 403 | 直链、API、appview、第三方代理、r.jina.ai、搜索引擎全部失败 | 拿不到原文；改为请用户粘贴文本（`ziliao.txt`）后继续，不阻塞主线 |

**现场恢复（已执行）**：`dxgi.dll` 改名还原、两处 `d3d11.dll` 删除、实例 1 shutdown；guest `vulkan.ranchu.so` 改名还原；HKLM 的 ReShade 层注销（manifest 保留在 `%LOCALAPPDATA%\ReShade\MuMu\` 便于复现）；两个 add-on 与 `ReShadePreset.ini` 复位；F11 效果保持关闭，画面干净。用户侧 `system_disk_readonly` 与 root 当时仍生效，文档建议自行改回。

## 5. 产出文件

> 以下路径均为本地私有工作区；本次公开的只有本 digest，原始日志 / 截图 / 二进制不随仓库发布。

| 文件（占位符） | 内容 |
|---|---|
| `<workspace>/evidence/gate1-probe/PROBE_RESULTS.md` | D3D11 探针完整取证报告（195 行）：4 个探针 bug、31 次全 0 采样、0 draw、调用栈、复现步骤 |
| `<workspace>/evidence/gate1-probe/d3d11_probe_run1.log` | 原始探针日志（1,598 行 / 179,614 B） |
| `<workspace>/evidence/gate1-probe/scene_3d_evidence.png` | 取证时刻 ExAstris 真实 3D 场景截图 |
| `<workspace>/evidence/gate1-probe/VULKAN_GLES_ROUTES.md` | Vulkan 层 + GLES 回退完整记录（108 行）：两处配方修正、0xC0000005 崩溃栈、URP 黑屏日志、恢复清单 |
| `<workspace>/evidence/gate1-probe/vulkan-attempt1/` | 第一次 Vulkan 尝试的 `ReShade.log` / `dlss5-feed.log`（Feeder 崩溃） |
| `<workspace>/evidence/gate1-probe/vulkan-attempt2/` | 第二次 Vulkan 尝试日志 + `displaydepth_3d_scene.png` / `guest_3d_scene.png` |
| `<workspace>/probe/d3d11_probe.c`、`<workspace>/probe/build/d3d11.dll` | 代理探针源码与产物（78,564 B，mingw gcc 16.2 自编） |
| `<workspace>/probe/vklayer_probe.c` | 最小 Vulkan 层可见性诊断工具（HKCU/HKLM、提权 loader 对照实验用） |
| `<workspace>/HANDOFF.md` | 本会话两次更新：Turn 6 加 §14（第二轮结果 / 配方修正 / 清理）；Turn 12 精简重写为 149 行的新方向入口 |
| `<workspace>/history/2026-12-04_Gate1_depth_deadends.md` | 三条死路自包含归档（9 假说、探针硬数据、Vulkan 层 / GLES 崩溃与恢复） |
| `<workspace>/history/2026-12-04_gate0-3_records.md` | Gate 0/2/3 记录与性能表 |
| `<workspace>/history/2026-12-05_environment_and_toolchain.md` | 环境与工具链坑（TEMP、UAC、网络、MSYS2、guest 操作等） |
| `<workspace>/docs/PLAN_host-vulkan-depth.md` | 新方向 A1 完整方案（架构、API 证据、里程碑、代码布局、风险） |
| `<workspace>/docs/RESEARCH_host-vulkan-depth.md` | 社区调研（84 KB / 7 章 / 34 条外链）：先例、可复用代码、硬约束、关键词 |
| `<workspace>/docs/RESHADE_VULKAN_LAYER_SWITCH.md` | ReShade Vulkan 层切换手册（172 行）：两种形态、HKLM 注册、验证清单、回滚四步、排错表 |
| `<workspace>/README.md`、`<workspace>/evidence/README.md`、`<workspace>/probe/README.md`、`<workspace>/archive/ARCHIVE_MANIFEST.md` | 工作区地图、证据索引、探针索引、归档清单与还原命令 |

## 6. 遗留问题

- **渲染设备上到底有没有真深度**：S2 只到「机制推断 + 第三方文章佐证」，没有实测；这正是 A1 第一步 C2 要回答的问题（S3 后来实测为真，见 §7）。
- **GLES 支线能否复活**：guest GLES 3.1 且有 compute 入口，黑屏原因未定（游戏 APK 只带 Vulkan shader 变体，还是 ANGLE 编译该 compute 失败）；若只是后者，回退 GLES 就能直接复用 D3D11 栈，值得留一条低成本验证。
- **Feeder 的 D3D12↔Vulkan 互操作 0xC0000005 根因未定位**：只抓到故障栈（`renodx-dlss5.addon64 ← dlss5-feed.addon64 ← ReShade64.dll ← libGLESv2.dll ← libRenderer.dll`），没有完整调用栈与资源状态。
- **探针 v5 未部署**：原计划补 `OpenSharedResource` 钩子把「共享纹理进 D3D11」这环坐实，最终判断只补叙事而跳过。
- **改 ReShade 让无 swapchain 设备也建 runtime**：被列为范围外（需 MSVC + 大量 Vulkan 侧改动），未尝试。
- **反作弊行为未量化**：仅一次 `signal 9 (Killed)`，无法区分是模拟器、游戏还是反作弊所为。
- **用户侧回退项**：`system_disk_readonly=false` 与 root 在会话结束时仍生效，文档建议改回 `true` 并关 root（反作弊角度更安全）。
- **HKLM 层现场易混淆**：S2 结束时已注销 ReShade 层；S3 随后注册的是 A1 自己的 `vk_depth_shim.json`，两份 manifest 用途不同，不能按旧手册直接执行切换。
- **外部资料获取受限**：知乎文章原始 URL 无法抓取（403），只能依赖用户粘贴文本；后续调研需预留“人工贴文本 / PDF”的通道。
- **数字口径**：本文数字取自本地会话 skeleton 与 `evidence/gate1*` 报告，未复算项已标 (待核对)。

## 7. 对 S3 的影响（HANDOFF 重写、新方向 A1）

- **交接物**：Turn 12 把 HANDOFF 从 36 KB/274 行重写为 15.3 KB/149 行的「新方向入口」：§0 一句话现状（Gate 1 FAIL → A1）、§1 规则（含 guest/root 解禁）、§2 已确认事实与三条死路速查、§3 A1 关键机制（带 ReShade 源码行号）、§4 架构图 + M0–M4 里程碑与止损门、§5 M0/M1 可执行操作手册、§6 现场状态、§7 环境坑、§9 资产索引、§10 可直接复制的新会话开场提示。
- **新方向立项**：A1 定义为「在宿主 `MuMuVMMHeadless.exe` 内注册最小 Vulkan 隐式层，抓游戏渲染设备的深度 → 共享内存 / 纹理 → 自写 ReShade add-on 覆盖 `DEPTH` 绑定」，不改 ReShade、不改 Feeder、不碰 guest；里程碑 M0（1–3 h 只打日志）→ M1（1–2 d dump 深度 PNG，止损门）→ M2（2–3 d CPU 桥 + `DEPTH` 覆盖）→ M3（1–2 d 端到端与深度约定）→ M4（可选零拷贝）。
- **资产与经验转移**：`probe/vklayer_probe.c` 的最小层 / 注册经验直接成为 S3 的 `vk_depth_shim` 起点；HKLM 注册、`VK_LOADER_LAYERS_*` 失效、EOCD 切片提取、`_stage` 日志约定、mingw 编译坑等都已写进 HANDOFF §7 与 history，S3 不需要重踩。
- **证据链交接**：`evidence/gate1-probe/` 的「0 draw / 31 次全 0 / 设备跳过 / GLES 黑屏」成为 A1 的动机证据；S2 的「待实测」问题（渲染设备上有没有深度）成为 S3 的 M1 止损门。
- **结果闭环**：S3 于 12-05 10:03 新开（与 S2 尾声在时间上重叠，S2 最后一 Turn 12:37 还引用了 A1 已推进到 M2/M3 的状态）。S3 当日即完成 M0（层在提权进程中被加载、2 个逻辑设备、8 张深度资源）、M1（抓到真场景深度 `D24_UNORM_S8_UINT 1632×920`、reversed-Z、Y 翻转并人工确认）、M2（真深度进 ReShade/Feeder，Depth probe 由全 0 变为实时非零方差）；S2 留下的悬念被钉死，A1 从推断变成实测成立。
- **文档与现场约定**：S2 建立的「HANDOFF 入口 + 3 篇 history + evidence/probe README + 归档清单」成为后续会话的阅读约定；由于 S2 与 S3 并行推进，HANDOFF 与现场状态在两边同时被更新，S3 接手时以最新 HANDOFF 与现场核查为准（Turn 13 的层切换手册已带此警告）。
- **规则延续**：guest/root 改动开放但必须可回滚、先宿主后 guest、审美只由人类判定、不重跑三条死路——这几条在 S3/S4 继续生效（S4 的 resolutionScale 与画质调参均基于 A1 的成果）。

> 本文由本地会话记录整理；本地原始证据未公开。
