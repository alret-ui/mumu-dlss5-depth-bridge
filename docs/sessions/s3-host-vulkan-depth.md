# S3 · M0–M3：宿主 Vulkan 隐式层与深度桥（2026-12-05）

| 项 | 值 |
|---|---|
| 会话短 id | `91b59ba0`（完整 session id 保留在本地记录） |
| 时间跨度 | 2026-12-05 10:03:10 – 23:02:27（约 13 小时；13:30–22:29 为空档） |
| 规模 | 30 个 turn / 36 条 user 消息（含后台任务回执与自动检查点）/ 691 次工具调用 |
| 主题 | M0→M3：宿主 Vulkan 隐式层抓游戏深度 → 命名共享内存桥 → ReShade add-on 覆盖 `DEPTH` → 深度桥性能归零；末尾转入性能原理问答与路线调研 |
| 结果 | M0/M1/M2 PASS；M3 性能达标（全链路 47–48 fps = 基线），画质人工验收仍待做 |
| 环境 | MuMu 12 实例 1（DirectX 模式，1920×1080）；ReShade 6.8 以 `dxgi.dll` 注入；DLSS5-Feeder + RenoDX NR；RTX 5060 8GB / 驱动 621.47 |
| 产物 | 源码 `<workspace>/probe/`、证据 `<workspace>/evidence/m0–m4/`、文档 `<workspace>/docs/` |

> 脱敏说明：本机路径以 `<workspace>`（工作区）与 `<MUMU_DIR>`（MuMu 渲染器目录）占位；原始会话与日志未公开。数字取自会话内实测与 `evidence/m0–m3` 记录，未能复核处标注 "(待核对)"。

## 1. 起点与诉求

- 起点（Turn 1）：上一阶段结论是 Gate 1 FAIL —— D3D11 侧拿不到游戏的场景深度（渲染设备与呈现设备分离）。新方向 A1 改为**宿主侧**解决：在宿主进程 `MuMuVMMHeadless.exe` 内注册 Vulkan 隐式层抓"游戏渲染设备"的深度，再写 ReShade add-on 用公开 API 覆盖 `DEPTH` 语义绑定。
- 前情（HANDOFF §2.2/§2.3）：游戏 3D 走 guest Vulkan → 宿主 Vulkan（离屏渲染设备），上屏走 GLES → ANGLE → D3D11（ReShade 所在层）；ReShade 的 Vulkan 层会跳过没有 swapchain 的渲染设备，所以 D3D11 侧 `draws=0`、深度恒 0。旧路线都在呈现侧找深度，A1 改为到渲染设备所在进程里抓。
- 用户要求从 `HANDOFF.md` §5 开始做 M0：先确认 Vulkan 头文件是否就绪（没有就按 §5 获取），写最小层 + HKLM 注册，重启 MuMu 实例 1 验证层是否被加载；背景看 §2–§4，方案看 `docs/PLAN_host-vulkan-depth.md`，调研看 `docs/RESEARCH_host-vulkan-depth.md`。
- 会话开始时的用户规则：**不碰 guest/root；不重跑旧的三条死路**（dxgi 注入、ReShade Vulkan 隐式层、收走 guest Vulkan HAL）；深度不可得即判 Gate 1 失败、不许用假深度/单目估计绕过；审美判定只由人做；中文交流。（guest/root 限制在 Turn 30 被用户主动取消，见 §2.6。）
- 协作形态：agent 负责编码、部署、度量与文档，用户负责 agent 无法替代的两件事——手动"进游戏 3D 场景"（adb 合成触摸点击一直不生效，疑似被游戏 SDK 过滤）与最终画质判断。
- 用户过程中追加过几条硬约束：不要自动抓取开关（Turn 3）、"先不要动我的电脑"（Turn 14，性能方案只写文档不执行）、把替代通道整理成文档（Turn 20）。

> 原文（Turn 1）："从 §5 开始做 M0：写宿主 Vulkan 隐式层抓 MuMuVMMHeadless 里游戏渲染设备的深度……不要重跑旧的三条死路（§2.3），不要碰 guest/root。"

## 2. 时间线（按 Turn）

30 个 turn 按阶段分组如下，随后按里程碑展开关键证据与数字。

| Turn | 时间 | 主要动作 | 结果 |
|---|---|---|---|
| 1 | 10:03–10:25 | 取 Vulkan-Headers；写最小隐式层 + HKLM 注册；重启实例 1 看层日志 | **M0 PASS**（3 次独立启动可复现） |
| 2–4 | 10:25–11:01 | M1：深度图跟踪、draw 计数、回读与 PNG；崩溃修复与 staging 扩容；用户进场景配合 | **M1 PASS**（人工逐像素确认） |
| 5–6 | 11:07–11:39 | M2：层每帧回读 → 命名共享内存 → add-on 上传并覆盖 `DEPTH`；关内置 Generic Depth | **M2 PASS**（Feeder 深度方差非零） |
| 7–9 | 11:43–11:55 | 三段 A/B 暴露 24.7 ms 发布开销 → 改 `HOST_CACHED` | 发布 24.7 → 0.67–0.79 ms |
| 10–12 | 11:55–12:17 | 四段 A/B 定位 copy ≈19 ms，再用 `COPY_ROWS` 切片证实；改 `COPY_VIA_DEVICE`；顺带查清全屏掉帧 | **全链路 47–48 fps（= 基线）** |
| 13–14 | 12:23–12:30 | 解释"桌面设 1080p 再 F11"用法；写 `PERF_pipeline.md`；给优化排序 | 分辨率契约定稿 |
| 15–17 | 12:30–13:08 | `DLSS5_Feed.fx` 80 pass 静态分解；确认覆盖层不可用；MV provider 热切换 A/B | 瓶颈=满分辨率 pass；估计器只值 +8% |
| 18–20 | 13:13–13:30 | 成果总结；解释 ReShade 注入形态；整理遥控/画质计划文档 | 画质调优计划就绪 |
| 21–27 | 22:29–22:52 | 性能归因、一帧渲染流程、MV/DLSS/注入点原理问答 | 确认"输入齐全就不需要重建" |
| 28–30 | 22:52–23:02 | 调研外部 DLSS/Unity 注入器；写未来方向文档；取消 guest/root 限制 | L0–L4 路线文档化 |

里程碑关键数字（速览，详见以下各节）：

| 里程碑 | 关键数字 |
|---|---|
| M0 | 3 instance / 2 逻辑设备 / 8 张深度图（全 `samples=1`）/ 20 个深度 renderpass2 / 12 个深度 framebuffer / 0 swapchain；层 DLL 89,828 B |
| M1 | 场景深度 `D24_UNORM_S8_UINT 1632×920`（0.85×）、reversed-Z `0..0.0521`、Y 翻转；人工逐像素确认 |
| M2 | shm 16,592,896 B（4 KB header + 2 × 8,294,400 B）/ 28.5 次发布每秒 / Depth probe 首次方差 7.81e-05 |
| M3 | 基线 47.9–48.4 fps；只 copy 25.1；修复后全链路 47.1–48.2；发布 0.75–0.82 ms/帧 |
| 性能分析（evidence/m4） | 80 pass / 29.56 满屏等效写入；估计器 58 pass 但整段编译掉仅 +8% |

### 2.1 M0 · 层加载验证（Turn 1）

- Vulkan 头文件本机没有：从 `codeload.github.com` 取 `Vulkan-Headers` tar.gz（3.46 MB / 58 s ≈ 60 KB/s）解到 `<workspace>/_stage/vulkan-headers/`（v1.3.370）；同期 `api.github.com` 限流、gitclone 502、raw/jsDelivr 被 reset。
- 最小层：链式转发 + 只读日志 + 静态登记表；产出 `vk_depth_shim.dll` **89,828 B**（x86-64，三个未修饰导出已用 `objdump -p` 校验）。先写 `test_client.c` 在受控客户端跑通全部 hook，再动模拟器。
- 注册与加载：HKLM `SOFTWARE\Khronos\Vulkan\ImplicitLayers` 注册（注册前备份原有 Steam 两个层）；loader 为 System32 `vulkan-1.dll`（`loaderMaxApi=1.4.357`）。MuMu 给子进程设了 `VK_LOADER_LAYERS_DISABLE=~implicit~`，但**提权 loader 忽略 `VK_LOADER_LAYERS_*`** → 层照样加载（再次印证 HANDOFF §3.4）。
- 关键现场：每次启动 3 个 instance / **2 个逻辑设备**；devId=1（`app="MuMu"`）只有 external memory/semaphore win32、无 swapchain、无深度；devId=2（`app="Unity"`）带 `create_renderpass2`/`fragment_shading_rate`/`timeline_semaphore`/`swapchain` 扩展，但**全程 0 次创建 swapchain**，**深度全在 devId=2**。
- 深度资源：8 张全部 `samples=1` —— 3×`D24_UNORM_S8_UINT 1920×1080`、2×1632×920、1×816×460、2×D16（204×116 / 1×1）；1920×1080 三张自带 `TRANSFER_SRC`；20 个带深度附件的 `vkCreateRenderPass2KHR`、12 个带深度的 framebuffer、`vkCreateRenderPass`(v1)=0。
- 结论：M0 PASS，模拟器与游戏未崩（40 s 内 6000+ 次 `vkQueueSubmit` 无异常）；四条发现改变后续设计（无 MSAA、已带 TRANSFER_SRC、全走 renderpass2、深度是 D24 不是 D32）。

### 2.2 M1 · 抓深度并人工确认（Turn 2–4）

- 新增能力：`vkCreateImageView`→image、`vkCreateFramebuffer`→深度 image 登记、cmd buffer→device 映射、renderpass2 边界 hook、draw 计数；在 `vkCmdEndRenderPass` 后追加 barrier + `vkCmdCopyImageToBuffer` + 恢复 barrier，`vkQueueSubmit` 后 `vkQueueWaitIdle` 一次、map staging、写 PNG；`candidates.txt` 记录全部候选。
- 关键坑（必须保持的改写）：游戏把深度附件的 `storeOp` 设成 `DONT_CARE`，pass 结束内容即丢弃，直接回读**全 0**。层加 `FORCE_STORE_DEPTH` 开关把 `DONT_CARE → STORE`（日志标 `[storeOp DONT_CARE -> STORE]`），M2/M3 全程依赖它。
- 空 pass 与选图：`draws=0/4` 的 pass 回读全 0，真正画场景的是 `draws=274/400` 的 pass → 先改为只抓 draws≥50；后来发现过场/对话镜头只有 102–112 draws，M3 再放宽为"尺寸 1632×920 + draws≥16"。
- 第一次抓取事故：选中 `4096×2048 D16` 阴影图，而 staging 仍按 1920×1080 分配 → `vkCmdCopyImageToBuffer` 越界，`MuMuVMMHeadless` 被弄崩（MuMu 提示"运行异常，请重启"）。修复为 `staging_ensure()` 按实际尺寸扩容后，33.5 MB 阴影图也能安全拷贝。
- 中途插曲：用户说"没必要加上这个开关"，于是删掉源码里的 `CAPTURE_AUTO_OFF` 自动抓开关及其标记文件，层最终只保留 `ENABLE` + `FORCE_STORE_DEPTH`。
- **M1 PASS（Turn 4）**：游戏内抓到 `D24_UNORM_S8_UINT 1632×920`（= 1920×1080 × **0.85 渲染缩放**）、`samples=1`、usage `TRANSFER_SRC|TRANSFER_DST|SAMPLED|DEPTH_STENCIL_ATT|INPUT_ATT`、非外部内存、在 devId=2。值域只有 `0..0.0521`（max=874384/16777215）→ 符合 **reversed-Z、far=∞**（`depth≈near/z`：角色≈0.05、岩壁≈0.01、天空=0）；PNG 上下颠倒 → **Y 翻转**后与游戏截图逐像素对应（三角色/岩壁/天空），人工确认通过。
- 反例保留：`4096×2048 D16` 是主光阴影图；`816×460` / `204×116` / `512×512` / `1×1` 是 URP 金字塔/阴影/占位；3 张 1920×1080 D24 是 UI/后处理用的"诱饵"（回读全 0）。

### 2.3 M2 · shm 桥 + add-on 覆盖 DEPTH（Turn 5–6）

- 层侧：不再每帧 `vkQueueWaitIdle`，改成"第 N 帧录制 copy → fence 轮询完成后发布"；staging 6,005,760 B 单块复用；D24→R32F 用 CPU 归一化 `v/2^24`，行翻转在层内完成（header `reversed=1`、`flip_y=0`）。
- 共享内存协议：命名对象 `Local\DLSS5DepthShim`，header 4 KB + 2 个槽 × 8,294,400 B（R32F 1920×1080 槽容量），实测 `shm 就绪 size=16,592,896`。
- add-on：在 **effect runtime 自己的 D3D11 device** 上建 R32F 纹理，每帧 `update_texture_region` + `update_texture_bindings("DEPTH", srv, srv)` 并置 `bufready_depth`；`ReShade.ini` 用 `[ADDON] DisabledAddons=Generic Depth` 关掉内置 Generic Depth，避免抢绑定。
- 打通证据：add-on 日志 `depth texture created 1632x920 (api=45056=D3D11)`、逐帧 `upload`/`DEPTH bound 1632x920`；`ReShade.log` 注册 `depth_bridge`、API version 20。进场景后层自动收入 imgId=14/12（draws 208/217），稳态 `draws=439`、实测 **28.5 次/秒**、两图交替双缓冲。
- 端到端验收：Feeder `Depth probe` 标题页全 0（11:32–11:34:31）；进场景后 11:34:50 首次 **`min 0.00261027 / max 0.0273807 / variance 7.81e-05`**，之后方差逐次变化（9.41e-06、4.58e-05、1.03e-05…）→ **M2 PASS**（真深度、逐帧更新）。
- 遗留观察到 M3：进场景后帧率从标题页 49 fps 掉到 **26.4–27.6 fps**，当时未归因（stalls 89–136/600），为 M3 埋下任务。

### 2.4 M3 · 两处性能根因与 47–48 fps（Turn 7–12）

- 四段 A/B（每段 40 s，取 `dlss5-feed.log` 的 `600 frames` 行）：

| 配置 | fps | 帧时间 | 结论 |
|---|---|---|---|
| 基线（`PAUSE`+`NO_UPLOAD`，桥全停） | **47.9–48.4** | 20.8 ms | 游戏本身 48 fps |
| 只插 copy（`NO_PUBLISH`） | 25.1 | 39.9 ms | **copy ≈19 ms/帧** |
| copy + CPU 发布 | 25.1 | 39.9 ms | 发布只占 ~0.67 ms |
| 全链路 | 24.3–24.7 | 40.4 ms | add-on 上传仅 ~0.5 ms |

- 根因 1（CPU 侧）：staging 按 `HOST_VISIBLE|HOST_COHERENT` 选型落到**非缓存 WC 内存**，CPU 读 6 MB 做行翻转 **24.7 ms/帧**。改为优先 `HOST_CACHED`（实测 `index=3 flags=0xe`，非 coherent 时自动 `vkInvalidateMappedMemoryRanges`）→ **发布 0.67–0.79 ms/帧**。
- 根因 2（驱动/翻译层）：gfxstream 的「图像 → 主机可见缓冲」是**逐像素慢回读**，开销与字节数成正比——全图 6 MB → 23.7 fps；只拷 1 行 6 KB → **48.3 fps**（≈315 MB/s）。修法 `COPY_VIA_DEVICE`（默认开启）：先 `vkCmdCopyImageToBuffer` 到 `DEVICE_LOCAL` 线性缓冲（6,005,760 B），再 `vkCmdCopyBuffer` 到主机 staging。
- 结果：全链路 **47.1–48.2 fps**（基线 47.9–48.4），深度完整（`mean 0.0181`、**93.9% 非零**），层 `发布 0.75–0.82 ms/帧`、抓取 46–48 fps、stalls 0。
- 健壮性补齐：`DEPTH_SIZE=1632x920` 热切换 + draws≥16；发布内容全平则从候选集剔除（同尺寸空 pass 自愈）；`COPY_ROWS`/`CAPTURE_EVERY` 标记改为"文件不存在=恢复默认"。
- 同期事故：上一轮 `COPY_ROWS=1` 标记残留且"删文件不生效"，导致误测出"48 fps + 深度几乎全 0"的矛盾数据；统计口径 `win=n-prev` 把 `prev` 取成上一帧、打印成累计值假象 —— 两处都在本段修掉（`frame` 双自增的问题已在 M2 收尾修复）。
- 部署迭代：M3 阶段多次重启换层（层体积 110,828 → 113,432 → 161,669 B…，最终 m8 164,423 B），每次都要 `shutdown`/`launch`；补齐运行中开关（`PAUSE`/`NO_UPLOAD`/`NO_PUBLISH`/`COPY_ROWS`/`DEPTH_SIZE`/`CAPTURE_EVERY`）后，后续 A/B 全部免重启。
- 全屏/分辨率：窗口最大化后 Feeder GPU 15.7 → 45.7 ms、fps 47 → 18.7；深度桥与表面尺寸**无关**（两种窗口都是 0.75–0.82 ms）→ 定下"**渲染表面 = 游戏原生 1080p**"的分辨率契约，写入 `docs/PERF_pipeline.md`。

### 2.5 M3 尾段 · 覆盖层不可用、MV 热切换与瓶颈分析（Turn 13–20）

- Turn 13–14：解释"把 Windows 桌面分辨率设成 1920×1080 再在 MuMu 按 F11"的用法；用户要求先写文档、不要动电脑 → 产出 `docs/PERF_pipeline.md` 与优化排序：分辨率契约（零代码、4K 有 3–4× 收益）≫ `NRFollowInputRes=1`（只修缩放）≫ 小项 ≫ 虚拟分辨率工程解法。
- Turn 15（plan mode）：`DLSS5_Feed.fx` 静态分解 —— **80 个 pass / 29.56 个满屏等效写入每帧**；内置 MV 估计器 58 个 pass 占 45.6%（但都在 1/2–1/64 低分辨率），`Guides`（一次写 7 张全屏 RT）+ `History`（6 张全屏 RT）合计 44.0%，这两组任何 MV 来源都绕不开。
- 计划模式里的一个死胡同：想用覆盖层 Statistics 读逐 pass GPU 时间，但 agent 用 `PostMessage`/`SendInput` 模拟 Home 打不开，用户手动也无效 → 只能退回静态像素预算 + A/B 推断。
- Turn 16：覆盖层不可用的机制被确认 —— ReShade 是画在交换链 backbuffer 上的 UI，进程内有 **2 个 effect runtime**；MuMu 键盘输入走自己的输入链路，交换链窗口收不到 `WM_KEYDOWN`，`PostMessage(VK_HOME)`、`SendInput`、手动 Home 全无效。替代通道改为 add-on 读 `<workspace>/_stage/shim/MV_PROVIDER` → `set_preprocessor_definition()` + `reload_effect_next_frame()`（ReShade API 20），并按 runtime 分别记录已应用值。
- 部署侧：Turn 16 部署了 v3 add-on（286,113 B），修掉"两个 runtime 抢遥控、预览窗先应用导致游戏窗不生效"的隐患；每次换 DLL 都必须先关实例（运行中被映射的 DLL 无法覆盖）。
- Turn 17：MV provider A/B（同一场景、角色静止）：`MV_PROVIDER=5`（内置估计器）**47.6–48.4 fps / FX GPU 15.9–16.1 ms**；`=0`（整段编译掉）**51.4–52.5 fps（+8%）/ FX GPU 17.0–17.4 ms（+1.1）**、feed CPU 10.6–11.1 → 8.0–8.6 ms、MV 95–99% → 0%。→ **估计器不是瓶颈**，满分辨率 pass 才是；"换真 MV"最多值 +8%，价值在画质。
- Turn 18–20：汇总成果（M0/M1/M2 PASS、M3 性能达标、M4 降级为可选）；向用户解释 ReShade 以 `dxgi.dll` 注入、hook D3D11 `Present`、覆盖层非独立窗口；整理 `docs/REMOTE_CONTROL.md`、`docs/QUALITY_TUNING_PLAN.md`，HANDOFF 更新到 §2.6–§2.11，并写好"新会话开场提示"。

### 2.6 晚间问答、外部调研与规则变更（Turn 21–30）

- Turn 21–27（22:29–22:52）：连续原理问答。现场账：帧 19.8–21.4 ms，`DLSS5_Feed.fx` GPU **15.2–16.3 ms（76–77%）**，游戏渲染 + NR ≈4–5 ms（反推），Feeder CPU 1.3 ms，深度桥 0.73 ms；成本严格按像素线性（≈7.3 ms/MPix）。解释了"MV 估计器不慢，而是便宜到测不出来"、"`DLSS5_Feed.fx` 是输入合成/适配层而非 DLSS 本身"、"原生 DLSS 便宜是因为输入是游戏渲染的副产品"；结论：**输入齐全 = 不需要重建 = 原生 DLSS**，L0 现状的 ~16 ms 是重建 + 打包的结构性成本。
- Turn 28–29（22:52–23:00）：外部调研 dlss 注入器 —— A 类换后端（OptiScaler、DLSSTweaks、DLSS-Enabler 等，前提是游戏已有上采样器调用可拦）；B 类重建输入（DLSS5-Feeder，本会话路线）；C 类窗口捕获（AMDNR Anywhere / Magpie / Lossless Scaling）。Unity 注入器（BepInEx + `NVUnityPlugin.dll`、IL2CPP hook、universal-modder 的"给没有 MV 的游戏造 MV"方法论）都要求"在游戏进程内"，在模拟器形态里位置不对（guest 是 ARM64 IL2CPP，NGX 在宿主 Windows）。
- Turn 30（23:01）：用户要求把未来方向写成文档，并取消"禁止 root/guest"约束（判断游戏小众、定制后可能只有自己能跑，不担心麻烦）。产出 `docs/FUTURE_DIRECTIONS.md`（L0 现状 / L1 抓真 MV / L2 换宿主侧上采样器 / L3 guest 内注入 / L4 外部捕获，含参考实现、难点、预期与优先级），HANDOFF §0/§1/§6/§10 同步。

## 3. 关键决策与理由

1. **由 add-on 覆盖 `DEPTH` 语义，而不是改 ReShade 或 Feeder 二进制**：ReShade 6.8 的 `effect_runtime::update_texture_bindings("DEPTH", srv, srv)` 是公开 API，内置 Generic Depth 本身就这么做；关掉内置项后由我们的 add-on 独占绑定，既避免抢绑定，又保持"未改 ReShade/Feeder 二进制"的边界（后续调参只动 preset/cfg）。
2. **先 CPU 回读 + 命名共享内存，而不是一上来做零拷贝**：M2 的目标是"打通并验收"，CPU 路径实现快、可回滚；`Local\DLSS5DepthShim` 协议（header 带 `src_w/h`、`format`、`reversed`、`flip_y`）让 add-on 与层解耦，也便于用 `dump_shm.py` 直接从共享内存验深度。等性能成为问题再考虑零拷贝。
3. **必须改写 `storeOp=DONT_CARE → STORE`**：不改写则 pass 结束深度内容按规范即"未定义"，实测回读全 0；改写成本是多写一次深度缓存（本场景 1632×920 约 6 MB），换来可回读——这是整条路线的必要条件，不是可选优化。
4. **选 1632×920 而不是 1920×1080**：1920×1080 的 D24 是 UI/后处理用的"诱饵"（draws 极少、回读全 0）；1632×920（0.85 渲染缩放）才是真场景深度。选图启发式最终定为"尺寸 1632×920 + D24 + draws≥16 + 候选集最多 4 张 + 全平自愈剔除"。
5. **用标记文件 + add-on 遥控做实验通道**：覆盖层在本进程结构性不可用（2 runtime + MuMu 输入链路），但调参与 A/B 必须能在不重启的前提下反复切换；于是 add-on 轮询标记文件，用 ReShade 公开 API 改预处理器定义并热重载。代价是"删文件不恢复、必须显式写回"这类语义坑，后来全部写进 `REMOTE_CONTROL.md`。
6. **把"分辨率契约"当第一优化，而不是继续抠 FX 代码**：实测 Feeder 成本 ≈7.3 ms/MPix、严格随交换链像素线性，4K 窗口下 3–4× 成本；深度桥只占 0.8 ms 且与尺寸无关。结论是"模拟器渲染表面 = 游戏原生分辨率"是使用契约，4K 全屏不适合这套管线（需要虚拟分辨率工程解法，另立项）。
7. **最终放弃 M4 零拷贝（降级为可选）**：零拷贝需要 devId=2 追加 `VK_KHR_external_memory_win32`、GPU 侧 D24→R32F、D3D11 共享句柄与约定对齐，工程量和风险都不小；而深度桥修完后只占 **0.75–0.82 ms/帧**、全链路已等于基线，收益不足以支撑这条复杂链路。桥侧工作线程化/GPU 转换同样"锦上添花"，未做。
8. **保留零风险退路**：`ENABLE` 标记不存在时层退化为纯透传（连日志都不写），注销可走 `unregister.ps1`，注册表改动前已备份；崩溃/异常时先关桥保现场。
9. **不改 ReShade/Feeder 二进制是硬边界**：所有实验都通过 add-on + preset/cfg/ini + 标记文件完成；这样回滚简单、版本升级不受影响，结论对别人也可复现（`PERF_*`/`REMOTE_CONTROL` 文档只依赖公开 API 与配置）。
10. **A/B 只切文件、不重启**：每段 40 s、取 `600 frames` 行，是为了排除重启与加载抖动；像 MV provider 这种需要重编译的项只切换少量次数（10–12 s 生效），避免把 100–200 ms 卡顿算进帧率。

## 4. 失败与事故

| # | 事故 / 坑 | 现象 | 根因 | 处理 |
|---|---|---|---|---|
| 1 | staging 越界崩 MuMu | 抓 4096×2048 阴影图时 `MuMuVMMHeadless` 消失、MuMu 提示"运行异常，请重启" | staging 按 1920×1080 固定分配，`vkCmdCopyImageToBuffer` 区域越界 | `staging_ensure()` 按实际尺寸按需扩容；33.5 MB 阴影图此后可安全抓 |
| 2 | "假深度"陷阱 | 1920×1080 D24 回读全 0，容易被误判为桥失败 | 那些 pass 的 draws 极少，深度不落盘 | 改按 1632×920 选图；保留 1920×1080/阴影图作为反例记录 |
| 3 | 选图阈值过高 | 用户进入的过场/对话镜头只有 102–112 draws，层一直不发布 | 原先卡 `draws≥200` | `DEPTH_SIZE=1632x920` + `draws≥16`，正常游玩与过场都能抓 |
| 4 | 同尺寸空 pass 占位 | 发布内容全平 | 放宽阈值后 draws=16 的空 pass 进入候选集 | 自愈：发布内容全平就从候选集剔除，下一帧让真场景深度补进来 |
| 5 | 6 MB 回读 ≈19 ms | 全链路只有 24–25 fps | gfxstream "图像→主机可见缓冲"逐像素回读，与字节数成正比 | `COPY_VIA_DEVICE`：先显存线性缓冲再拷主机（默认开，`COPY_DIRECT` 可对照） |
| 6 | WC 内存发布 24.7 ms | 发布一帧 24.7 ms，CPU 侧吃满 | staging 选到 `HOST_VISIBLE|HOST_COHERENT` 的非缓存 WC 类型 | 优先 `HOST_CACHED` + 非 coherent 时 `vkInvalidateMappedMemoryRanges` |
| 7 | 标记残留导致误测 | 测出"48 fps + 深度几乎全 0" | 上一轮 `COPY_ROWS=1` 没清，且旧版"删文件不生效" | marker 语义改为"文件不存在=恢复默认"；重测前先核对标记 |
| 8 | 统计口径 bug | 日志出现"发布 14791 ms/帧、抓取 0.0 fps" | `win=n-prev` 的 prev 取成上一帧而非上次统计 | 改用上次统计基准（`g_stat_n0`），修后数字与 A/B 对得上 |
| 9 | frame 双自增 | 日志看不到 `shm 发布` 行，误以为没发布 | `shm_publish()` 与 `capture_finish()` 各自 `++` 一次 | 独立计数；诊断时改用 `dump_shm.py` 直接 map 共享内存 |
| 10 | 工具链/编码坑 | 源码中文注释被二次编码写坏；mingw 编译无输出、exit=1 | PS 5.1 默认 ANSI 读写；`mingw64\bin` 未入 PATH | 显式 UTF-8 读写；PATH 前置；含中文 `.ps1` 存 UTF-8 with BOM |
| 11 | 早段沙箱权限 | HKLM 写入全被拒、看不到 MuMu 进程 | 当时 DSH 沙箱为 Low 完整性级别 | 注册表注册这一步提权执行一次；后转 danger-full-access/High |
| 12 | 覆盖层不可用 | Home / `PostMessage` / `SendInput` 全部无效，用户手动按也不出 | 2 个 effect runtime + MuMu 输入不走交换链窗口 | 改 add-on 读标记 + ReShade API 热重载；只能拿到 FX 总时间，拿不到逐 pass 统计 |
| 13 | MuMu 启动偶发失败 | `control -v 1 launch` 返回 errcode 0 但 `is_process_started:false` | 偶发（与层无关） | 再跑一次 launch；别急着怀疑层 |
| 14 | 最小化/挂起误判 | 层日志"抓取 0.1 fps"、截图黑 | 游戏被挂起或窗口被最小化 | 采样/截图前先还原窗口并点击画面 |
| 15 | 日志过热误伤测量 | 帧率测不准、文件快速膨胀 | 层与 add-on 每帧各写一行日志（`CreateFileA`+`WriteFile` 约 27 次/秒） | 层每 120 帧、add-on 每 300 帧一行；测 fps 前先确认日志已节流 |

## 5. 产出文件

| 类别 | 路径 / 内容 |
|---|---|
| 宿主 Vulkan 隐式层 | `<workspace>/probe/vk_depth_shim/`：`vk_layer.c`（M0 日志 → M1 抓取 → M2 每帧 shm 发布 → m8 自愈/开关）、`vk_depth_shim.def`、`manifest.template.json`、`build.ps1`、`register.ps1`/`unregister.ps1`、`test_client.c`、`README.md` |
| ReShade add-on | `<workspace>/probe/reshade_depth_bridge/`：`addon.cpp`（shm 读取 → D3D11 R32F → 覆盖 `DEPTH` → 实验遥控）、`build.ps1`、`README.md` |
| 旧探针 | `<workspace>/probe/d3d11_probe.c`、`<workspace>/probe/vklayer_probe.c`、`<workspace>/probe/README.md`（Gate 1 取证用，保留可复用） |
| M0 证据 | `<workspace>/evidence/m0/`：`M0_RESULTS.md`、`vk_shim_full.log`、`vk_shim_mumu_run2/3.log`、加载层后的标题页截图 |
| M1 证据 | `<workspace>/evidence/m1/`：`M1_RESULTS.md`、`M1_depth_1632x920_img14_raw/_flip_stretch.png`、img16 连续帧、`M1_depth_4096x2048_shadow_img11_stretch.png`（反例）、`M1_inscene_reference.png`、`candidates.txt`、`vk_shim_m1_session.log` |
| M2 证据 | `<workspace>/evidence/m2/`：`M2_RESULTS.md`、`M2_shm_depth_live*.png`（直接 dump 共享内存）、层/add-on/Feeder 三份日志节选 |
| M3 证据 | `<workspace>/evidence/m3/`：`M3_PERF.md`、`M3_shm_depth_via_device.png`、四段 A/B 原始输出 `ab_*.txt` |
| M4（性能分析）证据 | `<workspace>/evidence/m4/`：`fx_pass_table.md`（80 pass 分类）、`fx_pixel_budget.md`（像素预算）、`ab_mv_*.txt`（MV provider A/B） |
| 运行现场（本地，不发布） | `<workspace>/_stage/shim/`：`ENABLE`、`FORCE_STORE_DEPTH`、`SHM`、`DEPTH_SIZE`、`MV_PROVIDER`、`COPY_VIA_DEVICE`、`COPY_ROWS`、`CAPTURE_EVERY`、`vk_shim.log`、`depth_bridge.log`；`<workspace>/_stage/tmp/` 下工具 |
| 文档 | `<workspace>/docs/`：`PLAN_host-vulkan-depth.md`（§12–§16 实测校准）、`PERF_pipeline.md`、`PERF_dlss5_feed.md`、`REMOTE_CONTROL.md`、`QUALITY_TUNING_PLAN.md`、`FUTURE_DIRECTIONS.md`；`HANDOFF.md` §0/§2.6–§2.11/§5/§6/§7/§9/§10 |
| 部署到 MuMu | `<MUMU_DIR>/depth_bridge.addon64`（最终 v3，286,113 B）；`ReShade.ini` 的 `[ADDON] DisabledAddons=Generic Depth`（备份 `ReShade.ini.bak-m2`）；层 DLL 最终 m8 164,423 B，HKLM 注册 |
| 工具 | `dump_shm.py`（直接 map 共享内存出 PNG，验桥最快）、`shot.py`（宿主窗口截图）、`ab_perf.ps1`（桥四段 A/B）、`ab_mv.ps1`（MV provider 热切换）、`deploy_m3.ps1`（部署层+add-on+重启）、`fx_passes.py`/`fx_pixel_budget.py`（解析 FX pass） |
| 证据索引 | `<workspace>/evidence/README.md`（按里程碑索引原始证据）；`HANDOFF.md` §9 资产索引同步更新 |

## 6. 遗留问题

- **M3 画质人工验收未做**：性能修好后还没让用户对 DLAA/神经渲染画面下结论（重影、闪烁、文字糊等）；这是 M3 唯一剩余验收项，且按规则只能由人判。
- **MV 来源未定**：ExAstris（Unity URP）到底有没有渲染运动矢量目标（`R16G16_SFLOAT` 之类）未知。最小探测动作是给层里非深度 `vkCreateImage` 加一行格式日志、重启一次即可判断；本会话没做（Turn 27/30 只把它列为下一步）。
- **`DEPTH_SIZE=1632x920` 与渲染缩放绑定**：深度尺寸来自 1920×1080 × 0.85；若 guest 改分辨率/渲染缩放，层选图会失配，需同步改标记并重新校准。这层"尺寸/阈值耦合"是后续维护的脆弱点。
- **覆盖层 Statistics 拿不到**：只有 FX 总 GPU 时间（`feed GPU 15.2–16.3 ms`），没有逐 pass GPU 时间，`DLSS5_Feed.fx` 内部的精确拆分只能靠静态像素预算 + A/B 推断。
- **feed CPU 波动未归因**：同一场景里曾观察到 1.3 ms 与 8–11 ms，疑似场景相关；NR 在独立 D3D12 设备上，`feed GPU` 统计不含 NR 的真实时间（`NRGpuTimers=1` 未启用）。
- **遥控通道副作用**：删除 `MV_PROVIDER` 标记不会恢复原值，必须显式写回 5；`AutoSavePreset=1` 会把 `RESHADE_DEPTH_INPUT_IS_REVERSED=1,DLSS5_MV_PROVIDER=5` 写进 `ReShadePreset.ini`（值与默认一致，但会固化进预设）。
- **`NRFollowInputRes=1` 仅建议、未实施**：用户要求先不动电脑；全屏/尺寸切换后的缩放问题有文档方案，但配置未改。
- **虚拟分辨率工程解法未做**：hook `CreateSwapChainForHwnd`/`ResizeBuffers` 把交换链钳到 1080p、由 DWM 放大；需解决与 ReShade 的 hook 顺序及 ANGLE 假设，建议做成独立 add-on。
- **M4 零拷贝未做**：devId=2 缺 `VK_KHR_external_memory_win32`，需追加扩展 + GPU 侧格式转换；当前桥只占 0.8 ms，明确降级为可选。
- **规则放开后的 guest 路线未验证**：Turn 30 取消 guest/root 限制，但 L3（guest 内注入：抓低分辨率 color/MV、注入 jitter、直接调 NGX）只做了调研与文档；真要做必须先做 VM 快照/磁盘备份，保证可回滚。
- **桥侧微优化未做**：发布挪工作线程、GPU compute 做 D24→R32F + 翻转、半分辨率发布等都评估过，1080p 下收益 ≤0.8 ms，判定不值得。
- **日志/统计口径要一直警惕**：本会话修了两轮统计 bug，读数仍要区分"累计值 vs 每帧值"；层 `shm 统计` 与 Feeder `600 frames` 行是两套口径，不能混用。
- **截图与输入通道有限制**：宿主截图需窗口可见（`shot.py`；DPI 300% 时要 `SetProcessDPIAware()`），guest 截图走 `adb exec-out screencap`；adb 会同时暴露两个设备，命令必须 `-s` 指定，否则报 "more than one device/emulator"。
- **`adb input tap` 不可用**：点"开始游戏"始终不生效（疑似游戏 SDK 过滤合成触摸事件），这是整个会话反复请用户手动进场景的疑似根因；后续任何需要进入 3D 场景的测试都要预留人工步骤。

## 7. 对 S4 的影响

- **主线交接**：Turn 20（13:30）已产出 `docs/QUALITY_TUNING_PLAN.md`（L1 深度约定 → L2 FX uniform → L3 预处理器 → L4 Feeder cfg → L5 NR 的分层；实验矩阵 A–E；人工验收协议；基线快照），并写好"新会话开场提示"。下一段画质调优会话（S4）直接从这里开始，不需要重做基础设施。
- **可直接依赖的结论**：深度桥已稳定（`Local\DLSS5DepthShim`，R32F 1632×920，`reversed=1`/`flip_y=0`），全链路 47–48 fps = 基线，层发布 0.75–0.82 ms；深度方向约定已对齐 `RESHADE_DEPTH_INPUT_IS_REVERSED=1`；MV provider 默认 5；窗口表面需保持 1950×1098 做同尺寸对比。
- **S4 第一步工具缺口**：add-on 目前只支持 `MV_PROVIDER` 遥控，uniform 遥控（`MV_PIPELINE`、`DEPTH_USE`、`VALIDATE_*`、`MOVING_HISTORY` 等）未实现。需加 `enumerate_uniform_variables` + `set_uniform_value_int`，一次重启部署后即可全部运行中切换。
- **必须遵守的调参前提**：审美只由人判；每项"改前/改后"要同场景、同视角、同窗口尺寸截图；性能不回退超过 5%；改参数走标记文件/遥控通道（覆盖层不可用）。
- **留给 S4 的风险提示**：`AutoSavePreset` 会写 preset、标记删除不恢复、`NRFollowInputRes` 尚未验证实际效果、FX 满分辨率地板（~16 ms）不会因换 MV 消失——这些都会在画质调优中反复遇到。
- **可选分叉**：若 S4 想先确认"真 MV"是否值得做，最小动作仍是 L1 探测（非深度 image 格式日志，一次重启）；否则优先完成静态 A/B 与人工验收，再评估 guest 侧路线。
- **建议执行顺序**：先加 uniform 遥控（需要一次重启）→ 再做 L1 深度约定校验（`dump_shm.py` + guest 截图对齐方向）→ 最后做运动场景 A/B；否则参数无法热切换，实验成本会失控。
- **证据纪律**：每项"改前/改后"存同场景、同视角、同窗口尺寸的截图到 `evidence/m5_quality/`，最终参数固化进 preset/cfg/ini，并回填 `QUALITY_TUNING_PLAN.md` 的基线快照。
- **回滚准备**：调参前备份 `ReShadePreset.ini`/`dlss5-feed.cfg`/`ReShade.ini`（计划已约定 `.bak-q-YYYYMMDD`）；桥侧开关全部是文件语义，可即时回退。
- **M3 画质验收**：S4 应把"DLAA/神经渲染画面是否可接受"与新的画质 A/B 合并做，避免只优化参数却没有完成里程碑验收。

> 本文由本地会话记录整理；本地原始证据未公开。
