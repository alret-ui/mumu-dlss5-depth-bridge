# 08 · 未来方向：L0–L4 与「生成式超分必须进渲染管线」

> 本篇回答：深度桥打通、性能回到基线之后，还有哪些路可走、各自的上限与代价，哪些是死路、为什么，以及建议的优先级。
> 这是**规划文档**，不是实施记录：给出假设、探测方法与预期，未验证的地方会明确标出。配套阅读：[01-overview.md](01-overview.md)（规则与术语）、[02-architecture.md](02-architecture.md)（现有链路）、[05-performance.md](05-performance.md)（Feeder 的 ~16 ms 地板）、[06-quality-tuning.md](06-quality-tuning.md)（已完成的画质调优）、[07-remote-control.md](07-remote-control.md)（参数热切换通道）、[09-failures-pitfalls.md](09-failures-pitfalls.md)（踩过的坑）、[10-research-notes.md](10-research-notes.md)（社区调研）。

## 1. L0：现在的做法与它的能力边界

### 1.1 L0 数据流（现状）

```
guest（Android，Unity/URP）
  游戏以 1632×920（resolutionScale=1.18 后为 1920×1080）渲染
  → guest 内部 TAAU 上采样/合成 → 以最终成品帧交给宿主呈现侧
        │
        ▼
宿主 D3D11 / ANGLE / ReShade（呈现层）
  DLSS5_Feed.fx 读「成品帧 + 我们的真深度 + Feeder 估计的 MV」
  → NGX（DLAA/NR）→ 写回交换链
        ▲
        │ 真深度（本项目打通的部分）
  vk_depth_shim（宿主 Vulkan 层，从渲染设备抓 D24）→ shm → depth_bridge add-on
```

### 1.2 L0 的输入、输出与代价

| 项 | L0 现状 | 说明 |
|---|---|---|
| 颜色输入 | **成品帧**（已合成、已上采样） | 没有低分辨率原图可用 |
| 深度 | **真深度** | 本项目的核心成果 |
| 运动矢量 | Feeder 用光学流**估计** | 无引擎真值 |
| Jitter | **无** | 相机矩阵由游戏决定，宿主层看不到也改不了 |
| 上采样位置 | guest 内部（Unity/URP 的 TAAU） | 宿主侧没有任何上采样器调用 |
| 输出 | 全分辨率 DLAA/NR 结果 | 修复式增强，不是超分 |
| 代价 | Feeder FX **~16 ms 地板**（1080p）；桥自身 0.75–0.82 ms/帧 | 见 [05-performance.md](05-performance.md) |
| 结果 | **47–48 fps = 基线**；画质待人工验收 | 桥不再拖性能，但 Feeder 的满分辨率 pass 是固定成本 |

### 1.3 结论：成品帧后处理 ≠ 超分

- 生成式超分的本质是"**低分辨率输入 + 引擎级 jitter + 真 MV → 重建高分辨率细节**"；
- 这三个量在 L0 全都不具备：颜色已是成品帧、MV 是估的、jitter 控制不了；
- 所以 L0 能做的是**降噪 / 时域修复 / 边缘稳定**，不可能"无中生有"地生成材质细节，也不可能降低游戏自身的渲染成本；
- Feeder 的满分辨率 pass（`Luma` + `Guides` + `History`，~16 ms）是"对成品帧再算一遍"的固有开销。要去掉这 16 ms、要真正的生成式细节，就必须把超分放进渲染管线——这正是 L0/L1 与 L3 的分界。

> 补充：M5 阶段把游戏 `resolutionScale` 从 1.0 调到 1.18，内部 3D 渲染从 1632×920 提到 1920×1080（+38% 像素），这是**提高游戏自身渲染分辨率**，仍属于 L0 范畴，不是 DLSS 式低分重建；详见 [06-quality-tuning.md](06-quality-tuning.md)。本地原始证据在 `<workspace>/evidence/`（不随仓库分发），索引见 [11-evidence-map.md](11-evidence-map.md)。

## 2. 路线总览

| 层级 | 做法 | 是否改游戏/guest | 通用性 | 预期收益 | 工程量 | 当前判断 |
|---|---|---|---|---|---|---|
| **L0 现状** | ReShade 事后重建 MV/引导图（DLSS5-Feeder） | 否 | 高 | 已达标（47–48 fps = 基线） | 已完成 | ✅ 在用，保留为基线 |
| **L1 抓真 MV** | 在宿主 Vulkan 层识别并桥接游戏自带的 motion vector 目标 | 否（只读资源） | 中（每游戏认图） | 画质↑；性能 **≤ +8%** | 小（探测）/ 中（桥接） | ⏳ 最值得先做 |
| **L2 换宿主侧上采样器** | 拦截游戏的上采样器调用换成 DLSS（OptiScaler 类） | 否 | 高 | 大（DLSS 只 1–2 ms） | 中 | ❌ 不适用（见 §3） |
| **L3 guest 内注入** | 在 Android/Unity 里注入 C#/native hook，自己造 jitter/MV，宿主或 guest 调 NGX | **是**（改 APK/系统） | 低（单游戏） | 大（接近原生 DLSS） | **大**（DLSS mod 级） | 规则已放开，先做最小验证 |
| **L4 外部捕获** | 捕获窗口 + 估计运动 + NR（AMDNR Anywhere / Magpie 模式） | 否 | 高 | 低–中 | 小 | 兜底，质量上限低 |

## 3. L2：为什么「换宿主侧上采样器」不适用

OptiScaler 这一类工具是**中间件**：拦截游戏对 DLSS/FSR/XeSS 的调用，转给另一个后端。它的前提是"**游戏已经支持某种上采样器**"。

我们的宿主侧（D3D11）只有 **GLES/ANGLE 合成后的最终画面**，没有任何上采样器调用可拦——guest 的 Unity 用的是自己的 Vulkan 管线，游戏自己的渲染缩放/上采样发生在 guest 内部。所以 OptiScaler / DLSS-Enabler / DLSSTweaks / CyberFSR2 这一族**在这个注入点没有对象可拦**。

值得借鉴的是它们的**工程组织方式**：per-game ini、兼容列表、日志、overlay、版本探测。参考链接见 §8 与 [10-research-notes.md](10-research-notes.md)。

## 4. L1：抓游戏真 MV（最值得先做）

### 4.1 假设与未知

- 我们现在只有**深度**（宿主 Vulkan 层抓的 D24），MV 是 Feeder 用光学流估的；
- Unity URP 在启用 **TAA / Motion Vector pass** 时会渲染 `_MotionVectorTexture`（常见格式 `R16G16_SFLOAT` / `RG16_SFLOAT`，尺寸=渲染分辨率或半分辨率）；
- ExAstris 是否启用：**未知，必须先探测**（这也决定 L3 的第一步难不难）。

### 4.2 低成本探测方法（只加日志、一次重启）

在宿主 Vulkan 层的 `vkCreateImage` 里，给**非深度**图像也记一条日志：`fmt / extent / usage / samples / tiling`（现在只记深度）。跑一局 3D 场景，过滤出：

- 格式：`R16G16*`、`RG16*`、`RGBA16F` 之类；
- 尺寸：等于渲染分辨率（1632×920 / 1920×1080）或其一半（816×460 / 960×540）；
- usage 带 `COLOR_ATTACHMENT | SAMPLED`；
- 在渲染通道里**被写**、又被后处理**采样**。

判据：如果存在"被写 + 被采样 + 尺寸匹配"的双通道浮点图，基本可判定为 MV 候选；再把它 dump 出来与相机运动方向比对（见 §4.4 的坑）。

### 4.3 若命中：桥接方案

1. 复用现有 shm 模式：`Local\DLSS5DepthShim` 加一个 MV 区，或新开一个 `Local\DLSS5MVShim`（同样的 header + 双槽思路）；
2. 层里"每帧拷贝一次 MV 图"，走与深度相同的 `COPY_VIA_DEVICE` 两段拷贝（先显存线性缓冲再主机，见 [02-architecture.md](02-architecture.md) §3.3）；
3. add-on 上传成 `RG16F` 纹理，写进 ReShade 的 `texMotionVectors`（Feeder 的 `DLSS5_MV_PROVIDER=6` 语义）；
4. ReShade 侧用 `DLSS5_MV_PROVIDER=6` 切到外部 MV——可走 [07-remote-control.md](07-remote-control.md) 的 `MV_PROVIDER` 热切换，不用重启。

### 4.4 预期与限制

- **画质**：真 MV 比光学流准，快速运动、遮挡、边缘的拖影/抖动会明显改善——这是 L1 的主要价值。
- **性能**：最多 **+8%**。已实测：把内置估计器整段编译掉，FX 的 GPU 时间不降反升（16.0→17.2 ms），帧率只 +8%（47.9→52.0 fps）——满分辨率 `Guides`/`History` pass 不会因为 MV 来源变了而消失。
- **坑**：MV 的坐标约定（像素 vs UV、y 方向、current-minus-previous）、是否半分辨率、是否带 jitter 的亚像素偏移。对齐错了会比重建还差，必须先做小样本验证（dump MV 图，与相机运动对比）。
- 若探测无果：L3 的第一步（自己造 MV）就得自己做，工程量再上一档。

## 5. L3：guest 内注入（规则已放开，工程量大）

### 5.1 为什么只有 L3 能达成"生成式超分"

需要**低分辨率颜色 + jitter 矩阵 + 引擎真值 MV**，这三样必须出现在 guest 的渲染管线里、且在游戏自己的 TAAU/上采样**之前**。宿主侧（L0/L1/L2/L4）都拿不到低分辨率输入，只能事后处理成品帧——上限有限（L1 也只能改善 MV 一项）。

### 5.2 目标架构

```
Android guest（ARM64, IL2CPP）                    Windows 宿主
┌───────────────────────────────┐                ┌──────────────────────────┐
│ Unity 运行时                   │                │ 我们的 shm 桥 / add-on    │
│  ├─ C# hook（相机回调）        │  Vulkan        │  └─ NGX（DLSS/DLAA）      │
│  ├─ 注入 jitter 到投影矩阵     │ ─gfxstream─►   │      ↑ color+depth+MV    │
│  └─ 生成 MV/深度（引擎真值）   │  宿主 Vulkan    │      │                   │
└───────────────────────────────┘                └──────────────────────────┘
```

两条子路线：

- **A. guest 内算 MV、宿主跑 NGX**：复用现有 shm/Vulkan 桥把 color + depth + MV 送宿主（我们的层已经在做 depth），宿主 add-on 调 NGX。改动集中在 guest 注入 + 数据通道。
- **B. 全部在 guest 内**：需要 guest 侧有 NGX（Android 版没有）→ 不可行；除非用 Vulkan 的 FSR/XeSS 替代，那是另一条产品线。

### 5.3 参考实现

| 参考 | 价值 |
|---|---|
| [universal-modder：给没有 MV 的游戏造 MV](https://github.com/rehan-remade/universal-modder/blob/main/knowledge/techniques/motion-vectors-for-a-neural-upscaler-in-a-game-that-has-none.md) | **完整方法论**：相机单应/逐像素 reproject 生成 MV、CPU 填充 MV + 解析深度、验证误差 <1 px；Unity 2022.3 Mono/DX11 实测 CPU 1.18 ms/帧 |
| [Dyson Sphere Program DLSS mod](https://github.com/SAOG0721/Dyson-Sphere-Program-DLSS) | Unity 游戏加 DLSS SR/DLAA 的实例；记录传送带/粒子/半透明的时域残影问题 |
| 《异界揭踪》DLSS+补帧 mod（[游侠](https://patch.ali213.net/showpatch/322181.html)） | **BepInEx 5 + `NVUnityPlugin.dll`** 的注入范式：C# 插件 + Unity 原生插件 |
| [unitycoder/DLSS-Support-For-Unity-3D](https://github.com/unitycoder/DLSS-Support-For-Unity-3D) | Unity 侧集成 DLSS 的工程参考（URP/HDRP） |
| RE_TrueDLSS5_Loader | 反例：**通用注入器拦不到引擎内部的 MV 管线**，所以只能按游戏做 loader |

### 5.4 主要难点

1. **Android 侧没有 BepInEx**：需要等价物（Il2CppDumper 找函数 → native hook / Frida / Zygisk / 重打包 APK）；游戏更新/换版本就要重做。
2. **jitter 注入**：改投影矩阵，且剔除/LOD 必须用未抖动矩阵（否则闪烁）；还要与游戏自己的 TAA 不冲突。
3. **跨 VM 数据通道**：低分辨率 color + depth + MV 需要每帧从 guest 送到宿主；现有层送 depth 在 0.7 ms 量级，扩成 3 路要评估带宽与延迟。
4. **验证成本**：MV 约定、分辨率、抖动相位，任一项错了都会让画质变差。
5. **反作弊与稳定性**：本环境的模拟器反作弊相当严苛，改系统分区/root 期间出现过一次 `signal 9`（疑似，待核对）；L3 必须假定"可能被检测/被终止"，只在可回滚、离线/单机场景做。
6. **可维护性**：只服务单个游戏/版本——这是"只为自己跑"的代价，用户已接受。

### 5.5 收益预期

- 接近原生 DLSS：游戏按低分辨率渲染（1632×920 甚至更低）、DLSS 只花 **1–2 ms**、**不需要 Feeder 的 ~16 ms 重建**；
- 去掉 Feeder 地板后，理论上帧率可**翻倍以上**（当前 47–48 fps 的瓶颈主要在 Feeder 的满分辨率 FX，而非游戏渲染）；
- 还能"低分渲染换细节"：渲染成本下降 + 超分质量接近原生，两者同时成立；
- 但必须先确认 ExAstris 的 URP 到底有没有 MV/TAA（§4 的 L1 探测同样适用），否则 L3 第一步"造 MV"就得自己做。

### 5.6 规则与回滚硬要求

- **2026-12-05 规则变更**：用户明确取消"不要碰 guest/root"的约束。原话大意：这游戏小众，定制完可能只有自己能跑，不怕麻烦。→ 从此 guest 侧修改（root、系统分区、APK/IL2CPP 注入）在技术上开放。
- **仍然保留、不可违背的约束**：
  1. **审美判定只由人做**（AI 只给数据与可行性判断）；
  2. **改动前必须可回滚**（VM 快照/磁盘备份、保留原始 APK 与系统镜像）；
  3. **宿主侧优先**：能在宿主层（Vulkan 层/add-on）解决的，不优先改 guest；
  4. **不做绕过深度的假深度方案**（原规则未变）。
- 说明：`history/` 与 `evidence/` 里的"未碰 guest/root"是**当时的执行记录**，不改写；规则以 [01-overview.md](01-overview.md) §4 与本篇 §5.6 为准。
- L3 任何一步动手前的回滚清单：VM 快照/整盘备份；原始 APK、原始 `/system` 镜像、原始 `vulkan.ranchu.so` 等留档；每一步单独记录"改了什么、怎么还原"；注入物可一键卸载。

## 6. L4：外部捕获（兜底）

- 做法：捕获窗口画面 + 估计运动 + NR（Magpie 类捕获/缩放宿主、AMD-NR "Anywhere" 一类）；
- 优点：不碰 guest/宿主渲染层，通用性最高，工程量小；
- 上限低：输入已经是合成/上采样后的成品帧，没有深度、没有真 MV，无法降低游戏渲染成本，延迟还多一跳；只能做后处理增强，质量上限低于 L0；
- 判断：兜底选项，不作为主线。

## 7. 结论与优先级建议

- **生成式超分 / 去掉 Feeder 16 ms 开销只能走 L3**：低分输入、jitter、真 MV 只在渲染管线内可得。宿主侧四条路线都拿不到完整三要素——L1 只能把 MV 这一项换成真值（收益 ≤+8%，以画质为主），L2 无对象可拦，L4 质量上限更低。
- **优先级**：
  1. **L1 先探测**（只加日志、一次重启）：确认游戏有没有 MV 目标。有 → 走 L1 桥接，画质收益立竿见影、风险低。
  2. L1 无果 → **L3 最小验证**：先只验证"能不能在 guest 里 hook 到 Unity 相机回调"（不追求画质），再决定是否投入 MV 生成 + jitter 注入。
  3. **始终保留 L0 作为可用基线**（47–48 fps）：L3 失败/不稳定时 Feeder 仍能跑。
  4. 只想改善 4K/全屏体验 → 先做 [05-performance.md](05-performance.md) 的分辨率契约/虚拟分辨率，与 L1/L3 独立。
  5. 画质调参（[06-quality-tuning.md](06-quality-tuning.md)）与上述路线并行，不冲突。
- 所有 L3 动作前先过 §5.6 的回滚硬要求；未验证的假设在实践中标成"未知/待探测"，不要写进结论。

## 8. 参考文献

- DLSS5-Feeder（L0 实现）：<https://github.com/jlrouzies-fr/DLSS5-Feeder>
- 给没有 MV 的游戏造 MV 的方法论：<https://github.com/rehan-remade/universal-modder/blob/main/knowledge/techniques/motion-vectors-for-a-neural-upscaler-in-a-game-that-has-none.md>
- OptiScaler（换后端中间件）：<https://github.com/optiscaler/OptiScaler>
- OptiScaler DLSS-NR / PreSR（神经渲染前置）：<https://github.com/Dagherbou/OptiScaler_DLSSNR>、<https://github.com/wilsjo2/OptiScaler-DLSSNR-PreSR-Multipass>
- AMDNR（AMD 上的 DLSS5 NR + Anywhere 捕获宿主）：<https://github.com/3zwr1/AMD-NR---OptiScaler>
- DLSS-Enabler：<https://github.com/artur-graniszewski/DLSS-Enabler>
- DLSSTweaks：<https://github.com/emoose/DLSSTweaks>
- CyberFSR2：<https://github.com/PotatoOfDoom/CyberFSR2>
- dlssg-to-fsr3：<https://github.com/Nukem9/dlssg-to-fsr3>
- Dyson Sphere Program DLSS mod：<https://github.com/SAOG0721/Dyson-Sphere-Program-DLSS>
- Unity 官方 DLSS 支持范围（仅 HDRP）：<https://docs.unity3d.com/2023.1/Documentation/Manual/deep-learning-super-sampling.html>
- Magpie（捕获宿主）：<https://github.com/Blinue/Magpie>
