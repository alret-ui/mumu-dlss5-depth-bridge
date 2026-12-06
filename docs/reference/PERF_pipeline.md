# 性能分析与优化方案 — MuMu + ReShade + DLSS5-Feeder + 宿主 Vulkan 深度桥

> **发布副本说明**：本文是工作区原文的脱敏副本（2026-12-06），保留原文结构与结论。`<workspace>` = 原工作区根目录，`<MUMU_DIR>` = MuMu Hypervisor 目录，`<MUMU_ROOT>` = MuMu 安装根目录，`<USER>` = 已脱敏的 Windows 用户名。文中 `probe/`、`evidence/`、`_stage/`、`docs/` 是原工作区目录结构；发布仓库中对应实现位于 `src/`、`tools/`、`configs/`、`docs/`。

> 2026-12-05。适用对象：任何在模拟器里跑「ReShade 效果 + DLSS5-Feeder 神经网络」的人，
> 以及后续维护深度桥的人。所有数字都是本轮实测（RTX 5060 8GB、驱动 621.47、MuMu 12 DirectX 模式）。
> 相关证据：`../evidence/m3/M3_PERF.md`（深度桥）、`../HANDOFF.md` §2.9–§2.10。

---

## 0. 一句话结论

- **深度桥已经是零头**：全链路 47–48 fps = 基线 48 fps，层每帧只花 **0.75–0.82 ms**（CPU 发布），GPU 那次回读走显存中转后基本免费。
- **真正的性能天花板是 ReShade 的像素成本**：`DLSS5_Feed.fx` 所有 pass 都用 `BUFFER_WIDTH/HEIGHT`（= 交换链尺寸），而模拟器的交换链尺寸 = **窗口客户区尺寸**。于是窗口越大越慢，4K 全屏 ≈ 4 倍成本。
- **所以第一条优化不是改代码，而是定一条"分辨率契约"：模拟器渲染表面 = 游戏原生分辨率（本机 1920×1080）。**

## 1. 成本模型（实测三点，线性验证）

| 渲染表面 | 像素 | Feeder GPU/帧 | 实测 fps | 备注 |
|---|---|---|---|---|
| 1950×1098 | 2.14 MPix | **15.7 ms** | **47 fps** | ≈1080p，基线水平 |
| 3381×1902 | 6.43 MPix | **45.7 ms** | **18.7 fps** | 用户把窗口最大化时的真实值 |
| 3840×2160（外推） | 8.29 MPix | ≈59 ms | ≈16 fps | 4K 全屏 |

- 拟合：`GPU ≈ 7.3 ms × MPix`（不含 NR 的独立设备开销），**完全按像素线性**。
- 深度桥在这三种表面下都是 `发布 0.75–0.82 ms/帧`，与表面尺寸**无关**（深度恒为 1632×920）。
- 也就是说：窗口放大 4 倍 → 总帧时间从 21 ms 变 ~60+ ms，其中 0.8 ms 是我们的。

## 2. 优化方案清单（按"收益 × 可行性"排序）

### 方案 1（首选，零代码）：分辨率契约

**做**：让 MuMu 的渲染表面保持 1920×1080。

| 用法 | 操作 | 结果 |
|---|---|---|
| 窗口 | 窗口拉到 ≈1920×1080（约半屏宽） | 47 fps、1:1 缩放 |
| 全屏 | **把 Windows 桌面分辨率设为 1920×1080**，再在 MuMu 按 F11 | 交换链=桌面尺寸=1080p，显示器负责拉满 4K 面板；47 fps、缩放正确 |
| 折中 | 桌面 2560×1440 + 全屏 | ≈26 ms/38 fps |

**注意**：玩完把桌面分辨率改回原值；MuMu 的 guest 分辨率（设置里 1920×1080）不用动。

### 方案 2（低风险配置）：让 NR 跟随尺寸变化

`ReShade.ini` → `[RenoDX.DLSS5] NRFollowInputRes=1`：
- 好处：任何窗口/分辨率变化后，神经网络工作集会重建，**不会出现"固定 1950×1098 软放大"导致的模糊/比例错**。
- 代价：每次变化有一次 ~100–200 ms 重建（`setup_us_max` 实测 113 / 140 ms，表现为一次卡顿）。
- 只修"缩放/清晰度"，**不改善 4K 下的帧率**（FX 仍在满尺寸跑）。

### 方案 3（可选小项）：关掉用不到的技术与仪表

- `DLSS5_Feed_Restore` 是可选第二 technique：不用就保持关闭（每关一个全屏 pass 就省一次全尺寸开销）。
- `ReShade.ini`：`NRCostMeter=0`（关掉 GPU 计时器查询，省一点同步）、`PerformanceMode=1`（减少状态跟踪，收益小但要实测兼容性）。
- 深度桥侧：`_stage\shim\CAPTURE_EVERY=2` 可把回读与发布减半（深度 24 Hz），**本轮无必要**（桥只占 0.8 ms）。

### 方案 4（工程解法，收益最大）：虚拟分辨率 —— 把交换链钳到 1080p，让 DWM 放大

思路：
1. 在进程内 hook `IDXGIFactory2::CreateSwapChainForHwnd` / `IDXGISwapChain::ResizeBuffers`，
   把 `Width/Height` 钳到游戏原生分辨率（1080p），并确保 `DXGI_SCALING_STRETCH`。
2. 这样 ANGLE 按 1080p 建 EGL 表面（guest 1920×1080 → 1:1，连模拟器的放大都省了），
   ReShade 在 1080p 跑全部效果，最后由 DWM 把 1080p 拉伸到 4K 窗口。
3. 预期：4K 窗口也能回到 ~47 fps，且缩放正确（4K 屏上看 1080p 内容，观感等同全屏视频）。

风险与前提：
- ReShade 的**公开 add-on API 没有 create/resize swapchain 事件**（只有 `init_swapchain`/`destroy_swapchain`），
  只能自己装 DXGI detour；ReShade 自身也 hook 同一批函数，**安装顺序决定谁先看到 desc**（我们后装 → 先被调用 → 先改 desc，再转给 ReShade 的 hook），需要实测链式调用是否成立。
- ANGLE/MuMu 可能假定交换链尺寸 == 窗口客户区：鼠标映射用窗口坐标（一般无碍），但若它自己做 `glViewport`/blit 到窗口尺寸，可能出现画面只占一角或双重缩放 → **必须实测**。
- 全屏独占（exclusive fullscreen）不一定允许任意 buffer 尺寸；窗口化全屏（borderless）没问题。
- 建议做成**独立 add-on**（只做 swapchain 钳制），与深度桥解耦，方便别人单独用。

### 方案 5（桥侧微优化，收益 ~0.5 ms，不解决 4K）

当前 `发布 0.75–0.82 ms/帧` 的构成：6 MB memcpy + 逐行 Y 翻转 + D24→R32F 归一化（`v/2^24`）。
进一步压缩的手段：

| 手段 | 收益 | 代价 |
|---|---|---|
| 把发布挪到工作线程（双 staging） | 渲染线程 0.8 → ~0 ms | 线程同步、双缓冲，复杂度中 |
| GPU compute 做 D24→R32F + 翻转，CPU 只 memcpy | 发布 0.8 → ~0.3 ms | 层里要建 compute pipeline，复杂度中高 |
| 发布半分辨率（816×460） | 发布/回读减 4× | 深度精度下降，DLSS 边缘质量可能变差 |
| `CAPTURE_EVERY=2` | 全部减半 | 深度 24 Hz，快速运动时可能影响重投影 |
| M4 零拷贝（导出深度内存给 D3D11） | 回读完全消失 | 需 `VK_KHR_external_memory_win32` + D24→R32F 的 GPU 转换 + add-on 侧开共享句柄；工程量大 |

结论：**在 1080p 契约下，桥的 0.8 ms 已可接受**；上面这些只在"必须同时支持高分辨率表面"时才值得做，
而那正是方案 4 要解决的问题——两条路线不要混着做。

## 3. 建议的落地顺序（给别人用）

1. 安装文档写死：**模拟器渲染表面 = 游戏原生分辨率**；全屏前把桌面分辨率设成同一尺寸。
2. 默认 `NRFollowInputRes=1`，避免换尺寸后软放大。
3. 需要"大窗口/4K 全屏 + 高帧率"时，再做方案 4（独立 add-on），并优先在窗口化全屏上验证。
4. 深度桥保持现状（VIA_DEVICE 两段拷贝 + HOST_CACHED staging），除非将来 M4 零拷贝立项。

## 4. 测量方法（可复现）

- Feeder：`dlss5-feed.log` 的 `600 frames: ... frame interval ... fps ... feed GPU X ms/frame`，每 600 帧一行；按时间戳取窗口内样本。
- 层：`_stage\shim\vk_shim.log` 的 `shm 统计 #N: ... 发布 X ms/帧, 录制 Y ms/帧, 抓取 Z fps`（每 600 帧）。
- 分段：`_stage\shim\` 下 `PAUSE`（层停抓）、`NO_PUBLISH`（只 copy）、`NO_UPLOAD`（add-on 停上传）、`COPY_DIRECT`（回退慢速直拷）、`COPY_ROWS=N`、`CAPTURE_EVERY=N`、`DEPTH_SIZE=WxH`（热切换，无需重启）。
- 窗口尺寸：`_stage\tmp\shot.py` 会打印 MuMu 各窗口尺寸并截图；ReShade.log 里 `ResizeBuffers(...)` 行给出交换链真实尺寸。
