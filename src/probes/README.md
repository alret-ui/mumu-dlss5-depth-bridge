# probes — 历史取证与诊断探针

> 本目录是**历史取证工具**，用于验证项目早期假设；正常使用深度桥不需要它们。
> 结论已固化在 `../../docs/reference/` 与 `../../docs/history/` 里，重跑成本/风险都不低。

## 1. d3d11_probe.c（历史取证，已完成使命）

- **作用**：以同名 `d3d11.dll` 代理 ANGLE 与系统 d3d11 之间的调用，patch 设备/上下文 vtable，
  记录 Draw/Clear/Copy 与深度内容，用来回答「DirectX 模式下游戏 3D 是否走 D3D11 深度」。
- **结论（2026-12-05）**：DirectX 模式下 D3D11 里没有游戏（`draws=0`、31 次深度内容采样全 0）；
  游戏走宿主 Vulkan。→ 直接导致方案转向宿主 Vulkan 隐式层（见 `../vk_depth_shim/`）。
  详见 `../../docs/history/2026-12-04_Gate1_depth_deadends.md`。
- **构建**（mingw-w64；需要 `d3d11.h` / `dxgi.h`）：
  ```powershell
  # 从源码目录构建；输出目录用 -o 指定
  cc.exe -shared -O2 -o build\d3d11.dll d3d11_probe.c -lole32 -loleaut32
  ```
- **部署**（测试前必须把 ReShade 的 `dxgi.dll` 改名移走，避免钩子互踩）：
  - 复制到 MuMu 注入目标目录：`<MUMU_DIR>\d3d11.dll`（`MuMuVMMHeadless.exe` 同目录）；
  - 复制到 ANGLE 运行时目录：`<MUMU_ROOT>\nx_device\12.0\device\d3d11.dll`。
  - `<MUMU_DIR>` / `<MUMU_ROOT>` 因机器而异，用环境变量 `MUMU_HYPERVISOR_DIR` / `MUMU_ROOT` 指定。
- **日志**：默认 `%TEMP%\d3d11_probe.log`；可用环境变量 `DLSS5_PROBE_LOG` 指定完整路径。
- **注意**：这是**历史工具，不要重跑**（结论已定；注入宿主进程有崩溃风险）。

## 2. vklayer_probe.c（可复用诊断）

- **作用**：`vkEnumerateInstanceLayerProperties` + `vkCreateInstance`，并检查
  `GetModuleHandle("ReShade64.dll")`；用于判断「同一 Vulkan 层清单在不同目录/不同提权状态下
  是否可见」。只依赖 `vulkan-1.dll`（动态 `LoadLibrary`），不需要 Vulkan SDK 头文件。
- **构建**：
  ```powershell
  cc.exe -O2 -o build\vklayer_probe.exe vklayer_probe.c
  ```
- **运行**：普通权限与管理员各跑一次，对比输出的层数量与 ReShade 模块是否映射；也可用
  `VK_LOADER_LAYERS_ALLOW=*renderdoc*` / `VK_LOADER_LAYERS_DISABLE=~implicit~` 模拟 MuMu 环境。
- **结论（2026-12-05）**：MuMu 三个进程是 ELEVATED，Vulkan loader 只读 HKLM、忽略 HKCU 与
  `VK_LOADER_*` 环境变量（普通目录 count=5 / 提权目录 count=4 的对照实验直接得出）。

## 3. 与主项目的关系

| 目录 | 说明 |
|---|---|
| `../vk_depth_shim/` | 由本目录探针结论发展出的宿主 Vulkan 隐式层（真正在用的深度来源） |
| `../reshade_depth_bridge/` | 把深度接进 ReShade 的 add-on |
| `d3d11_probe.c` | 早期 D3D11 路线取证（已否决） |
| `vklayer_probe.c` | Vulkan 层可见性诊断（可复用） |

## 4. 构建产物

`build/` 是构建输出目录，不提交（仓库 `.gitignore` 已排除 `*.dll` / `*.exe` / `build/`）。
