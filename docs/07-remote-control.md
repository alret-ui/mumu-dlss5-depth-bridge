# 07 · 遥控：覆盖层不可用时的标记文件通道

> 本篇回答：为什么 ReShade 覆盖层在这个进程里不可用，以及我们用什么替代通道在**不重启模拟器**的前提下改 effect 参数、切 technique、保存/回滚 preset。
> 配套阅读：[02-architecture.md](02-architecture.md)（add-on 在链路中的位置）、[05-performance.md](05-performance.md)（用这条通道测出的 Feeder 瓶颈）、[09-failures-pitfalls.md](09-failures-pitfalls.md)（add-on v4 崩溃事故）。
> 原始设计文档（脱敏副本）：[reference/REMOTE_CONTROL.md](reference/REMOTE_CONTROL.md)；实现：[src/reshade_depth_bridge/addon.cpp](../src/reshade_depth_bridge/addon.cpp)、[tools/quality_ctl.ps1](../tools/quality_ctl.ps1)。

## 1. 为什么覆盖层在本进程不可用

ReShade 的覆盖层是它画在交换链 backbuffer 上的 UI（本现场以 `dxgi.dll` 形态注入 `MuMuVMMHeadless.exe`，`ReShade.log` 首行为 `loaded from '<MUMU_DIR>\dxgi.dll'`）。在本现场它不是"忘了按哪个键"，而是这条注入路径下的结构性问题：

| 因素 | 实测事实 | 证据 |
|---|---|---|
| 一个进程、两套 effect runtime | 游戏窗用 `ReShade.ini`，小预览窗用 `ReShade2.ini`；日志有 `Recreated runtime environment on runtime ... ('...ReShade2.ini')` | `ReShade.log` |
| 多 runtime 时下游 add-on 主动暂停覆盖层控制 | RenoDX 日志明确写 `2 ReShade effect runtimes are live ...`，以及 `NR's overlay controls are paused`（覆盖层热键/状态 HUD 受影响） | `dlss5-feed.log` / RenoDX 日志 |
| 键盘输入到不了 ReShade | MuMu 的键盘走自己的输入链路，交换链窗口（`MuMuNxDevice`）收不到 `WM_KEYDOWN`；`PostMessage(VK_HOME)` 打顶层窗口与设备窗口、`SendInput` + `SetForegroundWindow`、人工按 Home 全部无效 | 2026-12-05 实测 |
| 该 runtime 还关掉了输入处理 | `ReShade.ini [INPUT] InputProcessing=0`（预览窗的 `ReShade2.ini` 是 2），即游戏窗 runtime 不处理输入 | `<MUMU_DIR>/ReShade.ini` |
| 窗口最小化时更不可能显示 | `IsIconic(hwnd)=1` 时 `PrintWindow` 也拿不到画面 | 截图工具实测 |

结论：覆盖层在本现场**按设计不可用**。它唯一能提供而我们没有的是"Statistics 里逐 pass 的 GPU 时间"；FX 总时间已经能从 `dlss5-feed.log` 的 `feed GPU` 行拿到，其余参数（preprocessor / uniform / technique / preset）都能用下面的 add-on 通道代替。

## 2. 通道设计：标记文件 + 每 64 帧轮询

### 2.1 协议总表

add-on 每 64 帧扫描一次编译期确定的 `<BaseDir>`（本仓库默认 `<workspace>/_stage/shim/`，公开构建脚本用 `-BaseDir` 参数指定）。五个遥控 marker 分两类（另有一个 v3 实验项 `MV_PROVIDER`）：

| 文件 | 类型 | 内容格式 | 作用 | 执行后 |
|---|---|---|---|---|
| `UNIFORMS` | 状态型 | `NAME=value` 行（换行或 `;` 分隔，`#` 开头为注释） | 按名设置 effect uniform（bool/int/float/float1–4） | 保留；文本变化才重放 |
| `TECHNIQUES` | 状态型 | `NAME=0/1` | 开关 technique | 保留；文本变化才重放 |
| `PRESET_COMMIT` | 一次性 | 单个整数 | `save_current_preset()`：把当前 live 值固化进磁盘 preset | add-on 删除 |
| `PRESET_RELOAD` | 一次性 | 单个整数 | 按磁盘 preset 重新加载（`set_current_preset_path(当前路径)`） | add-on 删除 |
| `UNIFORMS_DUMP` | 一次性 | 单个整数 | 把全部 uniform/technique 状态写到 `uniform_state.log` | add-on 删除 |
| `MV_PROVIDER` | v3 实验项 | 0–6 | `set_preprocessor_definition("DLSS5_MV_PROVIDER", …)` + `reload_effect_next_frame()` | 文本变化才重放；额外受 `EXPERIMENT_MV` 门控 |

注意：层（`vk_depth_shim`）还有自己的一套开关（`ENABLE`/`SHM`/`DEPTH_SIZE`/`COPY_VIA_DEVICE` 等，见 [02-architecture.md](02-architecture.md) §3.4）。两套都读同一个 `<BaseDir>`，但由不同组件消费，不要混写。

### 2.2 文本格式与 `# seq=N`

```
# seq=117
DEPTH_USE=2
DEPTH_TOLERANCE=0.05
DLSS5_Feed_Restore=1
```

- 解析：逐行或分号分隔；`#` 开头整行为注释；`NAME=value`，名字大小写敏感；单次最多 24 条，name/value 各 64 字节，`UNIFORMS` 读取上限 4096 字节（`TECHNIQUES` 为 1024 字节）。
- `# seq=N` 不是给 add-on 的指令，而是脚本的"回执号"：add-on 把解析到的 seq 打进日志（`remote: uniforms seq=N ...`），脚本据此确认这一份内容确实被处理。
- 状态型 marker 只在**文本变化**时重放；重发完全相同的文本不会触发第二次应用。改 `seq` 即可强制重放同样的内容（回滚/复位时会用到）。
- 删除状态型 marker **不等于**恢复默认值：add-on 只是不再重放，runtime 里的当前值还在。要恢复必须显式写回基线值（见 §5 坑 1）。

### 2.3 一次性标记为什么必须用 epoch-ms

- add-on 对每个 runtime 记录"上次执行过的整数值"（`RtRemote::commit/reload/dump`），只有读到**不同的值**才执行；成功后删除 marker 文件。
- 若脚本用 1、2、3 递增：只要出现"值重复"（另一个 runtime 先消费、文件删除失败、脚本重启后从头计数），同值再次出现会被**静默忽略**，脚本只能等到超时。
- 因此脚本用单调递增的 epoch-ms：`(UtcNow - 2026-01-01).TotalMilliseconds % 2_000_000_000`，保证每次调用值都不同、且落在 int32 范围内。日志里的 `value=N` 与脚本写入值一一对应，便于对账。
- 一次性动作还有一道"effect 已加载"闸门：add-on 先枚举 `MV_PIPELINE` 这个 uniform 判断 `DLSS5_Feed.fx` 是否加载；未加载时只打 `skipped (DLSS5_Feed.fx not loaded)`，**不删除 marker**，等进入 3D 场景后再重试。这同时避免预览窗 runtime 在加载阶段把 preset 写坏。

### 2.4 add-on 端实现要点

1. **轮询点**：`reshade_begin_effects` 每帧事件里做，`(tick & 63) == 0` 时才真正读文件（48 fps 下约 1.3 s 一次）。
2. **v4.1 的硬门控**：先 `open_shm()` 并检查 `hdr->ready != 0`（层已经在发布真深度帧），之后才允许碰遥控 API；启动阶段只做深度绑定。这条规则来自 v4 崩溃事故（[09-failures-pitfalls.md](09-failures-pitfalls.md) §5）。
3. **不用 `find_uniform_variable`**：uniform 用 `enumerate_uniform_variables(nullptr, cb, ud)` 枚举全部变量 + `get_uniform_variable_name` 按名匹配；technique 用 `enumerate_techniques(nullptr, cb, ud)` 同法（ReShade 没有 `enumerate_technique_variables` 这个接口，technique 侧的枚举 API 就是 `enumerate_techniques`；v4 的崩溃点就在 `find_uniform_variable` 内部 `strlen`）。
4. **类型分派**：按 `get_uniform_variable_type` 的 base format 分派——`r32_typeless`→bool、`r32_sint/r16_sint`→int、`r32_float/r16_float`（含 1–4 分量）→float；写后立即读回并打 `uniform: NAME ... v -> readback`。
5. **每个 runtime 一份状态**：`g_remote[8]` 按 `effect_runtime*` 分槽保存已应用文本与一次性值。进程里有游戏窗 + 预览窗两个 runtime，只记全局会让先轮询的那个独占。
6. **重载后重放**：effect 重编译会让 uniform 值回到 preset，`reshade_reloaded_effects` 事件里清空该 runtime 的"已应用文本"缓存，下一轮 poll 自动重放当前 marker。
7. **preprocessor 通道**（v3 起）：`set_preprocessor_definition` + `reload_effect_next_frame(nullptr)`，等价于在覆盖层里改 Preprocessor Definitions 再点 Reload；一次热重载会重建 NR 工作集（100–200 ms 卡顿），实测 10–12 s 内稳定。该通道额外受 `EXPERIMENT_MV` 标记门控，避免启动期多余的 reload。
8. **日志**：统一写 `<BaseDir>/depth_bridge.log`（同时可转发到 `ReShade.log`），带 `remote:` / `uniform:` / `technique:` 前缀供脚本按字节偏移 tail。

### 2.5 `AutoSavePreset=1` 的副作用

- ReShade 配置里 `AutoSavePreset=1`。任何走 ReShade 的保存路径（包括我们的 `PRESET_COMMIT`）都会把当前 `PreprocessorDefinitions` 写进 `ReShadePreset.ini`；实测该文件被写成 `PreprocessorDefinitions=RESHADE_DEPTH_INPUT_IS_REVERSED=1,DLSS5_MV_PROVIDER=5`。
- 值本身与默认一致（`MV_PROVIDER` 默认就是 5），没有功能副作用；但"恢复纯默认"时要手动删掉 `DLSS5_MV_PROVIDER=5` 这一项。
- `PRESET_COMMIT` 是**故意**把通过验收的 live 值固化进 preset，属于预期行为；因此它只应在有备份、且用户确认后执行。

## 3. 使用流程（`quality_ctl.ps1`）

工具：[tools/quality_ctl.ps1](../tools/quality_ctl.ps1)（原 `_stage/tmp/quality_ctl.ps1` 的脱敏/参数化版本）。所有路径以 `<workspace>` 为根；脚本只写 `<workspace>/_stage/shim/` 下的 marker，并对 `depth_bridge.log` 做按字节偏移的 tail 验证。

| Action | 用法要点 | 做什么 | 成功标志 |
|---|---|---|---|
| `Status` | `-Action Status` | MuMuManager JSON、窗口守卫、marker 现状、add-on/Feeder 近况、preset 两行 | 打印 `pid=... state=...`、`WINDOW_CHECK=...` |
| `InitBaseline` | `-Action InitBaseline` | 从 `ReShadePreset.ini [DLSS5_Feed.fx]` 读全部 uniform → `_stage/tmp/quality_baseline.txt` | `BASELINE=... entries=N` |
| `Set` | `-Action Set -Uniforms "DEPTH_USE=2;DEPTH_TOLERANCE=0.05"` | 写 `UNIFORMS`（带 `# seq=N`）并等待回执 | `SET_OK=1 seq=N`，日志有 `uniform:` readback |
| `Techniques` | `-Action Techniques -Techniques "DLSS5_Feed_Restore=1"` | 写 `TECHNIQUES` | `TECH_OK=1 seq=N` |
| `Dump` | `-Action Dump -Tag A2_after [-OutDir <dir>]` | 写 `UNIFORMS_DUMP`，把 `uniform_state.log` 拷成 `uniform_<tag>.log` | `DUMP=<path>` |
| `Commit` | `-Action Commit` | 备份 preset → 写 `PRESET_COMMIT` → 校验 `Techniques`/`PreprocessorDefinitions`/diff | `COMMIT_OK=1`、`PRESET_BACKUP=...` |
| `Revert` | `-Action Revert` | 清 state marker → `PRESET_RELOAD` → dump 比对；不一致则显式写回 preset 值并二次比对 | `REVERT_OK=1` 或 `REVERT_OK=2` |
| `Clean` | `-Action Clean` | 删掉全部 5 个 marker | `CLEAN_OK=1` |
| `Wait` | `-Action Wait -Seconds 12` | 纯等待（稳定 / 让用户看画面） | `WAITED=12` |

推荐顺序（每次只动一个变量）：

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File <workspace>\tools\quality_ctl.ps1 -Action Status
# 进入 3D 场景、确认深度桥活着（Feeder Depth probe 有方差）后：
... -Action InitBaseline
... -Action Set -Uniforms "DEPTH_USE=2"
... -Action Dump -Tag A2_before
... -Action Wait -Seconds 12
... -Action Dump -Tag A2_after
# 用户看画面 → 记录结论 → 回滚
... -Action Revert
```

注意：`Set`/`Techniques` 的 marker 是状态型，下一次实验直接覆盖文本即可；`Revert` 只保证"值回到磁盘 preset"，不负责清空你自己写进 preset 的内容。

## 4. 验证方法：日志 tail 与字节偏移

add-on 日志：`<workspace>/_stage/shim/depth_bridge.log`（append-only，ASCII/UTF-8 文本）。可用的独立验证点：

| 日志行（示例） | 说明 |
|---|---|
| `remote: uniforms seq=117 rt=000000000f8ff390 applied=3` | 某 runtime 应用了一份 UNIFORMS；`applied` 是匹配到的条目数 |
| `uniform: DEPTH_USE int 2 -> 2` | 单个 uniform 的写入/读回 |
| `uniform: FOO not found` | 名字打错，或该 effect 未加载（脚本打 `SET_WARN` 但不失败） |
| `remote: techniques seq=118 rt=... applied=1` | technique 已应用 |
| `remote: preset commit value=173354... path="..."` | 一次性保存成功 |
| `remote: state dump seq=... -> "...uniform_state.log" uniforms=N techniques=M bytes=B` | dump 成功，之后脚本拷贝该文件 |
| `remote: preset reload value=... path="..."` | 按磁盘 preset 重新加载 |

脚本的等待方式不是 `Get-Content -Tail`，而是**字节偏移 tail**：

1. 写 marker 前先记 `Get-FileLen(depth_bridge.log)`；
2. 打开文件（`FileShare.ReadWrite`）seek 到该偏移，只读新增字节；
3. 轮询新增内容直到匹配 `remote: uniforms seq=<本次 seq>`；
4. 超时（默认 8 s）则把 seq +1 重写一次 marker 再等。

字节偏移的坑：

- **偏移是字节，不是字符**；日志含中文时不要用字符长度换算（脚本按 UTF-8 解码字节块）。
- **同一条日志很容易"假匹配"**：上一次 `remote: uniforms seq=117` 可能还在文件里。先记偏移 + 每次 `seq` 唯一，才能确认是本次的。
- 读日志要与 add-on 的写并发：双方都必须带共享读写打开（add-on 用 `FILE_SHARE_READ|FILE_SHARE_WRITE`，脚本用 `FileShare.ReadWrite`），否则偶发"文件被占用"。
- 不要用固定 sleep 代替 tail：热重载有 100–200 ms 卡顿、层帧率会波动，固定 1 s 可能读在半行上；轮询到匹配为止。

另外两类端到端验证（不依赖 `depth_bridge.log`）：

- **`UNIFORMS_DUMP` 产物**：`uniform_state.log` 头部含时间戳、preset 路径、`# preprocess DLSS5_MV_PROVIDER=5`、`# shm ready=1 frame=... 1632x920 ...`；正文是 `uniform NAME type value` 与 `technique NAME enabled=N` 全量列表。拿它和 `ReShadePreset.ini` 的 `[DLSS5_Feed.fx]` 段比对（`Revert` 就是这么做的）。
- **Feeder 侧**：`dlss5-feed.log` 的 `Depth probe` / `MV probe` / `600 frames` 行。例：`DLSS5_MV_PROVIDER=5` 时 MV probe 实测 95–99% 非零；改成 0（把内置估计器整段编译掉）后为 0%——说明 preprocessor 遥控确实改变了着色器。

## 5. 坑列表

1. **删 marker 不会恢复原值**（状态型语义）；必须显式写回基线（例：`MV_PROVIDER` 写回 5）。
2. **一次性标记重复用同一个数会被静默忽略**；必须 epoch-ms（§2.3）。
3. **重发相同文本不会重放**；要加 `# seq=N`（或改变内容）才会。
4. **`UNIFORMS` 单次最多 24 条**，而当前 preset 的 `[DLSS5_Feed.fx]` 有 42 个 uniform；`Revert` 的显式回写兜底只能覆盖解析到的 24 条，完整回滚主要依赖 `PRESET_RELOAD`。需要一次写很多项时分批。
5. **`AutoSavePreset=1` 会改磁盘 preset**（§2.5）；`PRESET_COMMIT` 之前先自动备份。
6. **effect 重编译 = 值回到 preset**；热重载后要等 add-on 重放或重新 `Set`。
7. **`DLSS5_Feed.fx` 未加载时一次性动作被跳过且 marker 保留**；看到 `skipped (DLSS5_Feed.fx not loaded)` 就等进入 3D 场景，别反复写 marker。
8. **两个 runtime 都要应用**：日志里 `rt=` 指针不同是正常的；只改一个窗口不代表生效（注意游戏窗对应哪个 ini）。
9. **遥控在 shm ready 之后才轮询**；启动/切分辨率/加载阶段写的 marker 可能不执行——先确认 `depth_bridge.log` 有 `shm opened` / `upload` 行再发指令。
10. **热重载有代价**：每次 reload 重建 NR 工作集，100–200 ms 卡顿 + 10–12 s 稳定期；不要用它做逐帧变化，也不要刚 reload 就测 fps。
11. **名字大小写敏感**；`#` 注释必须整行开头（行内 `#` 不会截断）；解析不到只打 `not found` 日志，不报错。
12. **脚本编码**：PowerShell 5.1 把无 BOM 文件按 ANSI 读，含中文的 `.ps1` 必须存成 UTF-8 **with BOM**；工具本身写 marker 用 UTF-8 no BOM + `.tmp` 原子替换，避免 add-on 读到半截文件。
13. **不要指望覆盖层做同一件事**：即使某次输入侥幸到达，`InputProcessing=0` 也会把它吞掉；也不要在最小化窗口下操作。

## 6. 下一步

- 协议扩展（新的 uniform 组、新的一次性动作）照 `addon.cpp` 的 `parse_entries` + enumerate 模式加即可；每次改动都要重新部署 add-on（运行中的 DLL 不能覆盖，先 `MuMuManager control -v <实例> shutdown`，完整流程见 [04-build-deploy.md](04-build-deploy.md)）。
- 若要把遥控纳入自动化：`Dump` 的产物是 JSON 化的好候选（当前是行文本，解析逻辑在 `tools/quality_ctl.ps1` 的 `Get-StateUniforms`）；先把"Set→Dump→比对"做成断言，再接实验矩阵（[06-quality-tuning.md](06-quality-tuning.md)）。
