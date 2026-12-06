# guest 画质配置（`GraphicOptionSaveSetting`）与 resolutionScale 试验

> 本文记录本项目在 M5 画质阶段对**游戏 guest 侧**画质配置的实测结论，用于复现分辨率/清晰度试验。
> guest 配置文件是游戏私有格式，字段含义来自实测对照，非官方文档；不同游戏/版本可能不同。

## 1. 配置文件位置

```
/sdcard/Android/data/<游戏包名>/files/GraphicOptionSaveSetting
```

- 本项目的测试环境为 `com.hypergryph.exastris`（ExAstris）；换成别的游戏时把 `<游戏包名>` 替换掉。
- 文件是 JSON；游戏可能在**退出/改设置时重写**它（把 `resolutionScale` 钳回允许值），
  所以写入后要确认生效，回滚时直接推回备份。
- 改动 guest 文件需要 adb（MuMu 自带 `adb.exe`；本机环境 adb serial 形如 `127.0.0.1:16416`，
  可用 `DLSS5_ADB_SERIAL` 覆盖）。

## 2. 实测样例（resolutionScale = 1.18）

```json
{
    "isSaveValid": true,
    "performanceLevel": 0,
    "graphicsPerformanceLevel": 0,
    "hasApplyNewPerformanceLevel": true,
    "customSettingData": {
        "screenBrightness": 0.0,
        "sceneDetailQuality": 4,
        "shaderQuality": 2,
        "resolutionScale": 1.18,
        "TAAUQuality": 0,
        "effectQuality": 2,
        "shadowQuality": 3,
        "characterQuality": 4,
        "frameRate": 60,
        "postProcessingQuality": 2,
        "antiAliasingMethod": 1
    }
}
```

## 3. 字段说明（按实测推断）

| 字段 | 取值 | 说明 |
|---|---|---|
| `isSaveValid` | `true` | 存档有效标记；手改 JSON 时保持 `true` |
| `performanceLevel` | `0` | 性能档位索引；`0` = 自定义档（`customSettingData` 生效） |
| `graphicsPerformanceLevel` | `0` | 图形档位索引；与 `performanceLevel` 配合 |
| `hasApplyNewPerformanceLevel` | `true` | 是否已应用新档位 |
| `customSettingData.sceneDetailQuality` | `4` | 场景细节质量（0–4，越大越精细） |
| `customSettingData.shaderQuality` | `2` | 着色器质量 |
| `customSettingData.resolutionScale` | `1.18` | **3D 渲染分辨率缩放**；1.0 = 窗口 1:1 渲染（本项目关键项） |
| `customSettingData.TAAUQuality` | `0` | TAAU（时域上采样）质量档；游戏原生方案，深度桥不依赖它 |
| `customSettingData.effectQuality` | `2` | 特效质量 |
| `customSettingData.shadowQuality` | `3` | 阴影质量 |
| `customSettingData.characterQuality` | `4` | 角色质量 |
| `customSettingData.frameRate` | `60` | 帧率上限 |
| `customSettingData.postProcessingQuality` | `2` | 后处理质量 |
| `customSettingData.antiAliasingMethod` | `1` | 抗锯齿方式索引（具体枚举属游戏私有） |
| `customSettingData.screenBrightness` | `0.0` | 亮度 |

> 等级 0–4 的含义按「低→极高」推断；只改 `resolutionScale` 时其余字段保持游戏写出的值即可。

## 4. resolutionScale = 1.18 试验结论（2026-12-06）

**结论：改配置文件有效，且是真正提升清晰度的手段（相对深度桥本身不改变渲染分辨率）。**

- 改前：`resolutionScale = 1.0` 时 3D 深度图 **1632×920** = 1920×1080 × 0.85，
  游戏内部先低分辨率渲染再由 TAAU 上采样。
- 改后：`resolutionScale = 1.18` 时 3D 深度图 **1920×1080**（与窗口 1:1）→ **+38% 像素**（线性 +17.6%）。
- 深度桥适配：层标记 `DEPTH_SIZE` 从 `1632x920` 改为 `1920x1080`（热切换，无需重建）；
  共享内存头变为 `1920x1080 R32F reversed=1 flip_y=0`；Feeder `Depth probe` 非平
  （variance ≈ 4.2e-04、约 62% 非零），并打印深度源尺寸正确。
- 窗口表面 1920×1080（与游戏 1:1，无模拟器缩放）；测试场景帧率 ≈ 49–51 fps。

### 限制 / 坑

- 深度桥共享内存单槽上限正好 **1920×1080**（8,294,400 B）。当前已用满；
  再往上（如 `resolutionScale=1.3` ≈ 2176×1224）必须同时重建层与 add-on 的槽位大小
  （`src/vk_depth_shim/vk_layer.c` 的槽位大小、`src/reshade_depth_bridge/addon.cpp` 的 `kSlotMax`，
  以及 `tools/dump_shm.py` 的 `SLOT_MAX`），并重启 MuMu 部署；拷贝开销也会随像素数上升。
- 游戏可能在退出/改设置时重写 `GraphicOptionSaveSetting`（把 `resolutionScale` 钳回允许值），
  届时需要重新写入。
- 首次进场景时共享内存短暂全平/映射失败是加载阶段瞬态，进 3D 场景后自动恢复。
- 本试验把窗口从最初的 1950×1098 对照契约变成 1920×1080；做历史画质对照时注意两者不同。

## 5. 复现 / 回滚

```powershell
# 1) 备份（保留到 evidence 目录或任意位置）
adb -s $env:DLSS5_ADB_SERIAL pull /sdcard/Android/data/<游戏包名>/files/GraphicOptionSaveSetting GraphicOptionSaveSetting.orig.json

# 2) 本地改好 JSON（把 resolutionScale 改成目标值）后推回；游戏重启/重进场景后生效
adb -s $env:DLSS5_ADB_SERIAL push GraphicOptionSaveSetting.1.18.json /sdcard/Android/data/<游戏包名>/files/GraphicOptionSaveSetting

# 3) 回滚：推送回 orig 备份；或游戏内设置里改一次画质（会重写该文件）
```

改完后用 [`tools/quality_capture.py`](../tools/README.md) 抓对照图、用层日志确认深度图尺寸。
