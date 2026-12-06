# reshade_depth_bridge — ReShade add-on（把宿主 Vulkan 深度接进 ReShade）

把 [vk_depth_shim](../vk_depth_shim/README.md) 发布的命名共享内存 `Local\DLSS5DepthShim`
（R32F，双槽）接进 ReShade：每帧上传到 D3D11 纹理，并覆盖 `DEPTH` 语义绑定，使
`ReShade::DepthBuffer`（DLSS5-Feeder 用的那个）拿到**真场景深度**。

```
宿主 Vulkan 层 ──► Local\DLSS5DepthShim ──► depth_bridge.addon64
                  (header 4 KB + 2 槽)          │ update_texture_region(R32F)
                                                │ update_texture_bindings("DEPTH", srv, srv)
                                                ▼
                                        ReShade effect runtime (D3D11)
                                                ▼
                                        DLSS5_Feed.fx / dlss5-feed.addon64
```

## 文件

| 文件 | 说明 |
|---|---|
| `addon.cpp` | 全部逻辑：打开 shm、按 runtime device 建 R32F 纹理、逐帧上传、覆盖 DEPTH、遥控 marker 轮询 |
| `build.ps1` | `g++ -shared -O2 -std=c++17 -static` → `build\depth_bridge.addon64` |
| `build/depth_bridge.addon64` | 构建产物（不提交），部署到 MuMu Hypervisor 目录 |

## 构建

```powershell
# 默认：从当前目录推导 _stage\reshade-src\... 与 _stage\msys64\...
powershell -NoProfile -ExecutionPolicy Bypass -File .\build.ps1

# 指定 ReShade 头文件 / 编译期默认 shim 目录 / 工作区
powershell -NoProfile -ExecutionPolicy Bypass -File .\build.ps1 `
    -Root 'D:\path\to\workspace' `
    -ReShadeInclude 'D:\path\to\workspace\_stage\reshade-src\reshade-6.8.0\include' `
    -BaseDir 'D:\path\to\shimdir'
```

| 参数 | 环境变量 | 默认 |
|---|---|---|
| `-Root` | `DLSS5_WORKSPACE` | 当前目录 |
| `-BaseDir` | `DLSS5_SHIM_DIR` | `C:\DLSS5DepthShim`（写入编译期宏 `DLSS5_SHIM_DIR_DEFAULT`） |
| `-ReShadeInclude` | `RESHADE_INCLUDE` | `<Root>\_stage\reshade-src\reshade-6.8.0\include` |
| `-MSys` | `MSYS_MINGW64` | `<Root>\_stage\msys64\msys64\mingw64` |
| `-TmpDir` | `DLSS5_TMP_DIR` | `<Root>\_stage\tmp` |

- 依赖 ReShade 6.8 头文件（`reshade.hpp` / `reshade_api.hpp`；需与所部署的 ReShade 版本匹配）。
- **必须 `-static`**：否则引入 `libwinpthread-1.dll`，ReShade 加载 add-on 报 error 126。
- 产物导入表应只有 `KERNEL32.dll` / `msvcrt.dll`。

## 运行期目录（日志 / marker）

`addon.cpp` 不再写死任何本机路径，按以下优先级解析 shim 目录：

1. 环境变量 `DLSS5_SHIM_DIR`（最高优先级，适合调试）；
2. 编译期默认 `DLSS5_SHIM_DIR_DEFAULT`（`build.ps1 -BaseDir` 注入，默认 `C:\DLSS5DepthShim`）；
3. DLL 同级的上层 `..\_stage\shim`（存在时；便于在源码树里直接调试）；
4. `%LOCALAPPDATA%\DLSS5DepthBridge`（自动创建）。

日志 `<shim 目录>\depth_bridge.log`（同时 `reshade::log::message`）。
正常应有 `depth texture created 1920x1080 (api=45056)`、`upload #N`、`DEPTH bound 1920x1080`。

## 部署 / 回滚

1. `MuMuManager.exe control -v 1 shutdown`（DLL 被 MuMu 映射时无法覆盖）；
2. 复制 `build\depth_bridge.addon64` → MuMu Hypervisor 目录（`AddonPath=.\`）；
3. `ReShade.ini` 的 `[ADDON] DisabledAddons=Generic Depth`（内建 Generic Depth 会抢 `DEPTH` 绑定）；
4. `MuMuManager.exe control -v 1 launch`，进游戏内 3D 场景；
5. 回滚：删该 add-on 文件，恢复 `ReShade.ini` 备份。

> 以上路径因机器而异，仓库不内嵌；用 `MUMU_HYPERVISOR_DIR` 等环境变量在你自己的脚本里指定。

## 调试开关（都在运行期 shim 目录下）

| 文件 | 作用 |
|---|---|
| `NO_UPLOAD` | 存在时跳过上传（只保留绑定），用于 A/B 分离「层回读」与「add-on 上传」成本 |
| `MV_PROVIDER` | 实验遥控（v3 起）：值变化时调 `set_preprocessor_definition("DLSS5_MV_PROVIDER", …)` + `reload_effect_next_frame()` 热重载 effect，日志输出 `experiment: DLSS5_MV_PROVIDER -> N on runtime …` |
| `EXPERIMENT_MV` | 只有存在时才启用 MV_PROVIDER 热切换（v4.1 启动期安全门） |
| `UNIFORMS` / `TECHNIQUES` | 状态型遥控：`NAME=value`（换行或 `;` 分隔，`#` 注释；`# seq=N` 强制重放） |
| `PRESET_COMMIT` / `PRESET_RELOAD` / `UNIFORMS_DUMP` | 一次性整数 marker，执行后由 add-on 删除 |

上传统计：每 300 次输出一行 `avg X ms`。完整遥控用法见
[../../docs/reference/REMOTE_CONTROL.md](../../docs/reference/REMOTE_CONTROL.md)。

## 关键坑（都已踩过）

1. **必须用 effect runtime 自己的 device**（`runtime->get_device()`）；进程里还有 RenoDX 的私有
   D3D12 device（api=49152），在它上面建资源会失败。D3D11 的 api 枚举值 = 45056。
2. 覆盖 `DEPTH` 后还要把注解 `source="bufready_depth"` 的 uniform 置 `true`。
3. 共享内存里的深度**层已经 Y 翻转**（header `flip_y=0`、`reversed=1`），add-on 不要再翻。
4. `dbg()` 的日志文件被 MuMu 占用时要用 `FILE_SHARE_READ|FILE_SHARE_WRITE` 打开。
5. shm 槽容量上限 1920×1080×4 ×2（16,592,896 B）；游戏分辨率更高时要同步调大
   `vk_layer.c` 的槽位与这里 add-on 的 `kSlotMax`。
6. v4.1 起遥控通道只在 shm 就绪（真帧）之后启用：ReShade 效果 runtime 刚建好时调
   uniform/technique/preset API 会崩。
