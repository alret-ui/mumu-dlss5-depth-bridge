# 02 · 架构：宿主 Vulkan 深度捕获与 DEPTH 桥

> 本篇回答「怎么做的」：为什么必须换一层、层的捕获路径、共享内存协议、ReShade add-on 如何覆盖 `DEPTH`，以及这条链路的限制。

## 1. 问题：渲染设备与呈现设备分离

实测（M0/M1 探针）确认，在 MuMu 12 DirectX 模式下，同一个 `MuMuVMMHeadless.exe` 进程内有两套图形栈：

```
MuMuVMMHeadless.exe
├─ [呈现侧] dxgi.dll = ReShade 6.8  →  D3D11 FL11_0
│    └─ 游戏最终画面（合成后的 UI/3D），ReShade 效果按交换链尺寸运行
│    └─ 这里深度目标 = UI/合成用 R24G8_TYPELESS，内容恒 0
└─ [渲染侧] vulkan-1.dll (System32 loader) → nvoglv64.dll (ICD)
     ├─ devId=1 app="MuMu"/engine="MuMuVk"：跨 API 互操作设备，无 swapchain
     └─ devId=2 app="Unity"：游戏 3D 渲染设备，**所有场景深度/渲染通道在这里**
```

关键事实（全部实测，勿重复验证）：

- 游戏 3D 走 guest Vulkan → **宿主 Vulkan 渲染设备**（离屏，无 `VK_KHR_swapchain` 创建）；上屏走 **GLES → ANGLE → D3D11**。
- ReShade 的 Vulkan 层会跳过「没有用 `VK_KHR_swapchain` 创建」的设备 → 看不到渲染设备。
- D3D11 里没有游戏 draw call：`draws=0`；对 12 个深度目标共 31 次内容采样全部 `min=max=mean=var=0`；调用方全是 `libGLESv2.dll ← libRenderer.dll`（ANGLE），不是游戏。
- 因此「在 D3D11 里开 Generic Depth / 换 ReShade 版本 / 调 Filter 参数」不可能拿到深度（Gate 1 FAIL）。

结论：深度必须从**宿主 Vulkan 渲染设备**上抓，再跨 API 交给 ReShade。进程内可握手是前提（ReShade、ANGLE、vulkan-1 都在同一进程）。

## 2. 总体架构

```
┌──────────────────────────── MuMuVMMHeadless.exe ────────────────────────────┐
│                                                                             │
│  游戏 3D 渲染 (guest Vulkan → 宿主)                                          │
│        │ vkCreateImage(D24_UNORM_S8_UINT, 1632×920 / 1920×1080)             │
│        │ vkCmdBeginRenderPass2 → draw → vkCmdEndRenderPass                   │
│        ▼                                                                    │
│  ┌─────────────────────  vk_depth_shim（隐式层, HKLM）──────────────────┐   │
│  │ 1. 候选深度图登记（image / view / framebuffer / renderpass / draws）  │   │
│  │ 2. 把深度附件 storeOp DONT_CARE → STORE（必须，否则回读全 0）          │   │
│  │ 3. EndRenderPass 后插入 barrier + vkCmdCopyImageToBuffer              │   │
│  │    - 先拷到 DEVICE_LOCAL 线性缓冲，再 vkCmdCopyBuffer 到 HOST_CACHED  │   │
│  │ 4. fence 完成后 CPU 读 staging，做 D24→R32F + Y 翻转                  │   │
│  └──────────────────────────────┬────────────────────────────────────────┘   │
│                                 ▼                                            │
│   Local\DLSS5DepthShim（命名共享内存: 4KB header + 2 × R32F 槽）            │
│                                 │                                            │
│  ┌──────────────────────────────▼────────────────────────────────────────┐  │
│  │ depth_bridge.addon64（ReShade add-on, v4.1）                          │  │
│  │ - 每帧读 shm → runtime 自己的 D3D11 device 上 update_texture_region    │  │
│  │ - update_texture_bindings("DEPTH", srv, srv)                          │  │
│  │ - 同时置 bufready_depth=1；轮询 _stage/shim 标记文件做遥控             │  │
│  └──────────────────────────────┬────────────────────────────────────────┘  │
│                                 ▼                                            │
│  ReShade 6.8（dxgi.dll）── DLSS5_Feed.fx 读 COLOR + ReShade::DepthBuffer     │
│        └─ dlss5-feed.addon64 → NGX (DLAA) → 写回交换链                      │
└─────────────────────────────────────────────────────────────────────────────┘
```

设计原则：**不改 ReShade/Feeder 二进制**、**不注入 guest**、所有新增组件可通过开关/删除快速回退（层有 `ENABLE` 空转开关，add-on 与 Generic Depth 互斥可恢复）。

## 3. Vulkan 隐式层（`src/vk_depth_shim/vk_layer.c`）

### 3.1 注册与加载

- HKLM 隐式层：`HKLM\SOFTWARE\Khronos\Vulkan\ImplicitLayers`，值名 = manifest 绝对路径，数据 DWORD 0；manifest 带 `disable_environment`。
- 实测：MuMu 给 `MuMuVMMHeadless` 设了 `VK_LOADER_LAYERS_DISABLE=~implicit~` 等环境变量，但**提权进程的 loader 忽略环境变量**，只读 HKLM，因此隐式层仍被加载（loader = `C:\Windows\SYSTEM32\vulkan-1.dll`，`loaderMaxApi=1.4.357`）。
- 层实现用链式转发（`vkNegotiateLoaderLayerInterfaceVersion` + `VK_LAYER_LINK_INFO`，同时匹配 `sType` 与 `function`），不依赖 CRT 堆。

### 3.2 深度图选择

- 登记所有 image/view/framebuffer/renderpass2；深度附件在 renderpass 中的 attachment index 为 1/2。
- 候选过滤：`sampleCount==1`、格式带深度、尺寸合理、usage 含 `TRANSFER_SRC`（引擎未带时在 `vkCreateImage` 追加）、render pass 的 draw 数 ≥ 阈值（`DRAWS_MIN`，默认随 `DEPTH_SIZE` 放宽，过场镜头 draws 只有 102–112）。
- **全平自愈**：发布内容若全平（相同尺寸的空 pass，如 draws=16 的占位），从候选集剔除，避免占位图抢位。
- **`DEPTH_SIZE=WxH` 标记**：只接受指定尺寸的候选，并在尺寸切换时清空候选集重新学习（游戏内部分辨率变化后必须更新该标记，否则抓不到）。
- 实测正确目标：`D24_UNORM_S8_UINT 1632×920`（初始）→ 改配置后 `1920×1080`；值域只有 `0..0.0521`，近大远小 → **reversed-Z、far=∞**（`depth≈near/z`）。

### 3.3 捕获路径（每帧）

1. `vkCmdEndRenderPass` 后追加 barrier：深度附件 → `TRANSFER_SRC_OPTIMAL`。
2. `vkCmdCopyImageToBuffer` 到 **`DEVICE_LOCAL` 线性缓冲**（避免 gfxstream 的「图像→主机可见缓冲」逐像素慢回读，6 MB ≈ 19 ms）。
3. `vkCmdCopyBuffer` 到 **`HOST_CACHED` staging**（非 coherent 时 `vkInvalidateMappedMemoryRanges`；避免 WC 内存 CPU 读 6 MB 要 24.7 ms）。
4. 原 barrier 恢复深度附件 layout（尽量不影响游戏渲染）。
5. `vkQueueSubmit` 后不 `vkQueueWaitIdle`：记录 pending，下一次 submit 时 poll fence（`pump_pending`）；超过 240 次 submit 未完成则看门狗强制推进并告警。
6. CPU 读 staging：D24 UNORM 值 `v/2^24` → R32F，**层内做 Y 翻转**，写共享内存槽。

### 3.4 运行期开关（`<BaseDir>` 下标记文件）

| 标记 | 作用 |
|---|---|
| `ENABLE` | 不存在 = 层只做纯透传（零风险降级） |
| `FORCE_STORE_DEPTH` | 深度附件 storeOp 改 STORE（保留历史语义；默认开） |
| `SHM` | 是否发布到共享内存 |
| `DEPTH_SIZE=WxH` | 只抓指定尺寸（热切换会清候选集） |
| `DRAWS_MIN=N` | 候选 draw 数阈值 |
| `COPY_VIA_DEVICE=on/off` | 先显存线性缓冲再主机（默认 on）；off 退回慢路径对照 |
| `COPY_ROWS=N` / `CAPTURE_EVERY=N` | 调试用行数/跳帧；文件不存在 = 恢复默认 |
| `PAUSE` / `NO_PUBLISH` / `NO_UPLOAD` | A/B 分段：停抓 / 只拷贝 / add-on 停上传 |

## 4. 共享内存协议

- 名称：`Local\DLSS5DepthShim`（见 `ShmHeader`，层与 add-on 逐字节一致）。
- 大小：**16,592,896 B** = 4,096 B header + 2 × 8,294,400 B 槽；单槽上限 = **1920×1080×4 B**。
- Header 字段（语义）：`frame`（发布计数）、`ready`、`slot`、`w`、`h`、`format`、`reversed`、`flip_y`、`bytes`；双槽交替，add-on 读最新完整槽。
- 内容：**R32F**，原始硬件深度归一化值（D24 `v/2^24`）；`reversed=1`、`flip_y=0`（层内已翻转，与 ReShade 的 Y 方向约定对齐）。

限制：深度分辨率一旦超过 1920×1080，必须同时改层/add-on/`tools/dump_shm.py` 的槽上限并重新部署（不只是改个配置）。

## 5. ReShade add-on（`src/reshade_depth_bridge/addon.cpp`）

- 在 **effect runtime 自己的 D3D11 device** 上创建 R32F 纹理（不能用进程里最后 init 的 device：RenoDX 会建私有 D3D12 device）。
- 每帧把 shm 槽 `update_texture_region` 上传到该纹理，然后 `update_texture_bindings("DEPTH", srv, srv)`；同时把 ReShade 的 `bufready_depth` 置 1（否则依赖深度的 effect 不运行）。
- 需在 `ReShade.ini` 的 `[ADDON] DisabledAddons=Generic Depth` 停用内置深度 add-on，避免它覆盖我们的绑定。
- **遥控**：ReShade 覆盖层在本进程不可用（2 个 runtime + MuMu 输入链路），add-on 轮询 `<BaseDir>` 下标记文件（`UNIFORMS`/`TECHNIQUES`/`PRESET_COMMIT` 等），通过 ReShade API 改 preprocessor/uniform/technique，详见 [07-remote-control.md](07-remote-control.md)。
- **v4.1 修复**：v4 用 `find_uniform_variable` 在 `on_begin_effects` 里按名字找 uniform，实测撞 vtable 崩溃（`strlen(1)`）；v4.1 改为 `enumerate_uniform_variables` / `enumerate_technique_variables` 枚举 + 名字匹配，并等 shm ready 后才轮询遥控。

## 6. 每帧数据流时序

```
游戏帧：
  layer: EndRenderPass → barrier → copy(dev-local) → copy(host staging) → restore barrier
  layer: vkQueueSubmit
  layer: 下一次 submit 前 poll fence → CPU 读 staging → 写 shm 槽（frame++）
ReShade 帧（异步，最多晚 1 帧）：
  addon: 读 shm 最新槽 → upload R32F → update_texture_bindings("DEPTH")
  ReShade: 运行 DLSS5_Feed.fx（DEPTH 可用）→ Feeder/NGX → 写回
```

实测代价：桥全链路 **0.75–0.82 ms/帧**（1080p），游戏稳态 **47–48 fps**（与无桥基线持平）。详见 [05-performance.md](05-performance.md)。

## 7. 限制与未做项

- 槽上限 1920×1080；更高分辨率需重建（层/add-on/dump 三处）。
- MSAA 深度不能 `vkCmdCopyImageToBuffer`（Vulkan 规范），`vkCmdResolveImage` 也不支持深度；本项目目标恰好是 samples=1，若换游戏命中 MSAA 深度需另做 resolve 方案。
- 零拷贝（M4）未实现：方向必须是 **D3D11/D3D12 创建 NT 共享资源 → Vulkan 导入**；D3D11 侧无 fence 可导出，需 D3D12 共享 fence↔timeline semaphore。当前 CPU 中转已够快（0.75 ms），暂不做。
- 只读语义：层只追加 `TRANSFER_SRC`/`STORE` 与复制，不改变游戏的渲染结果（除 storeOp 与 layout 往返）。
- 需要与游戏渲染节奏同步的假设：以 `vkQueueSubmit` 为帧边界；若某游戏在单帧多次 submit，可能出现同帧多发布（当前实现以 fence 串行化，不破坏正确性）。

## 8. 关键 API 参考

- ReShade：`effect_runtime::update_texture_bindings("DEPTH", srv, srv_srgb)`（`reshade_api.hpp`）；Generic Depth 内置 add-on 的官方范例（`examples/09-depth/generic_depth_addon.cpp`）。
- Vulkan：`vkCmdCopyImageToBuffer`（源必须 `TRANSFER_SRC`、samples=1）、`vkGetImageMemoryRequirements`、隐式层 `VK_LAYER_LINK_INFO` 链式转发、HKLM 隐式层注册与 `disable_environment`。
- gfxstream 慢回读：`vkCmdCopyImageToBuffer` 直接写主机可见缓冲是逐像素回读，必须经 device-local 线性缓冲中转。
