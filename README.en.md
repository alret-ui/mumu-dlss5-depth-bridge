# Host-side Vulkan Depth Bridge for ReShade / DLSS5-Feeder (MuMu 12)

A technical write-up and source archive of a personal research project: capture the **real 3D scene depth** of an Android game (`ExAstris`, Unity) rendered inside **MuMu 12** (DirectX mode) on a host Vulkan rendering device, hand it to a custom **ReShade add-on** through named shared memory, override ReShade's `DEPTH` semantic binding, and let **DLSS5-Feeder** run its DLAA/NGX pipeline with correct depth.

It is **not** a general-purpose tool. It contains **no** binaries or assets of the game, emulator, ReShade, Feeder, RenoDX or NVIDIA; only original source code, tools and documentation.

## Abstract

This project restores the missing **real scene depth** for ReShade / DLSS5-Feeder inside **MuMu 12 (DirectX mode)**, where the game's 3D rendering runs on a **host-side offscreen Vulkan device** (no swapchain) while ReShade lives in the **D3D11 presentation layer** (GLES → ANGLE → D3D11). Instead of touching the guest, the game, ReShade or Feeder, a self-written **host Vulkan implicit layer** captures the true depth buffer from the rendering device, publishes it through **named shared memory**, and a custom **ReShade add-on** overrides ReShade's `DEPTH` semantic binding.

Basic method: (1) the layer tracks render passes and depth attachments, forces `storeOp DONT_CARE → STORE`, and reads back via a device-local linear buffer plus `HOST_CACHED` staging; (2) it publishes normalized **R32F** depth to `Local\DLSS5DepthShim` (4 KB header + 2 slots); (3) the add-on binds it with `update_texture_bindings("DEPTH", …)` on the effect runtime's own D3D11 device — Feeder works unmodified.

Highlights — adapted to the **emulator's dual-device architecture**, not generic post-processing: it targets the only viable injection point in MuMu (the offscreen Vulkan rendering device; ReShade's own Vulkan layer skips it) and uses HKLM implicit-layer registration to bypass the elevated loader's environment-variable restrictions. It captures **real `D24_UNORM_S8_UINT` depth** (1632×920 initially, 1920×1080 after raising the game's internal resolution), flipped and reversed-Z, with Feeder's depth probe going from all-zero to a live non-zero variance. The bridge costs only **0.75–0.82 ms/frame** and keeps **47–48 fps** (on par with the no-bridge baseline), after fixing two emulator-specific pitfalls: gfxstream's slow image→host-visible-buffer readback (≈19 ms for 6 MB) and WC-memory readback (≈24.7 ms). It is **non-invasive and reversible**: no ReShade/Feeder/game/emulator files are modified; deleting a marker makes the layer a pure pass-through and removing the add-on reverts everything. Bonus finding: the game's own `resolutionScale` (1.0 → 1.18) raises internal 3D rendering to 1920×1080 (+38% pixels) at virtually no fps cost.

Limits are stated honestly: the depth slot is capped at 1920×1080, and this is a 1:1 DLAA-style restoration pipeline, **not generative super-resolution** — that would require guest-side injection (L3), see [docs/08-future-directions.md](docs/08-future-directions.md).

## Why

Inside `MuMuVMMHeadless.exe` there are two graphics stacks: the game's 3D rendering runs on a **host Vulkan device** (no swapchain), while ReShade hooks the **D3D11/ANGLE presentation** of the composed frame, where the depth buffer is always zero. ReShade's own Vulkan layer skips the offscreen device. Hence "just enable Generic Depth" can never work (Gate 1, three dead ends documented in [docs/09-failures-pitfalls.md](docs/09-failures-pitfalls.md)).

## Solution in one picture

```
game Vulkan device (D24 depth, 1632x920 / 1920x1080)
  -> vk_depth_shim (implicit Vulkan layer, HKLM) : barrier + copy image->buffer
  -> Local\DLSS5DepthShim (named shared memory, R32F, 2 slots)
  -> depth_bridge.addon64 : update_texture_region + update_texture_bindings("DEPTH")
  -> ReShade / DLSS5-Feeder -> NGX (DLAA) -> composed frame
```

## Results

| Milestone | Result |
|---|---|
| Gate 0 – ReShade injection as `dxgi.dll` | PASS |
| Gate 1 – depth from the D3D11 layer | FAIL (render device ≠ present device) |
| M0 – implicit Vulkan layer loaded via HKLM | PASS |
| M1 – scene depth captured & verified | PASS (`D24_UNORM_S8_UINT 1632x920`, reversed-Z) |
| M2 – shared-memory bridge + `DEPTH` override | PASS (Feeder depth probe becomes non-zero) |
| M3 – bridge cost back to baseline | PASS (47–48 fps; bridge 0.75–0.82 ms/frame) |
| M5 – quality tuning (S0) | partial (see docs/06) |
| Bonus – game config `resolutionScale 1.0→1.18` | 3D render 1632x920 → **1920x1080** (+38% pixels) |

Key findings: the gfxstream image→host-visible-buffer readback was the real cost (19 ms/frame), fixed by copying to a device-local linear buffer first; Feeder's FX has a ~16 ms floor at 1080p dominated by full-resolution passes, not by its MV estimator; ReShade's overlay is unusable in this process, so parameters are changed through marker files polled by the add-on.

## Documentation

Start with [docs/01-overview.md](docs/01-overview.md), then [02-architecture.md](docs/02-architecture.md) and [03-timeline-results.md](docs/03-timeline-results.md). Session histories: [docs/sessions/](docs/sessions/README.md).

## License

Original code and docs: MIT. Third-party components are referenced, not redistributed; see [NOTICE.md](NOTICE.md). This is a personal research record, not affiliated with NVIDIA, NetEase/MuMu, Hypergryph, ReShade or DLSS5-Feeder.
