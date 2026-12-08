# EdgeScale: Technical White Paper

**In-Process Vulkan Resolution Decoupling, Spatial Reconstruction, and Dual-GPU Presentation**

| | |
|---|---|
| **Product** | EdgeScale (`edgerun`) |
| **Document type** | Technical disclosure / white paper |
| **Version described** | 0.16.x |
| **Scope** | System architecture, methods, and algorithms as implemented |
| **Audience** | Patent counsel, examiners, technical due diligence |

> This document describes technical methods embodied in EdgeScale. It is a factual engineering disclosure, not legal claim language. Formal patent claims should be drafted separately by counsel from the inventive concepts summarized in §11.

---

## 1. Abstract

EdgeScale is an **in-process Vulkan API layer** that decouples a graphics application’s **render resolution** from the **display presentation resolution**. It intercepts surface-capability queries and swapchain/present paths so that the application allocates and renders into low-resolution images, while the layer owns (or co-owns) a native-resolution Window System Integration (WSI) swapchain. At present time, the layer performs **GPU compute spatial reconstruction** (Edge, NIS-style, FSR1-wrapped EASU/RCAS, or blit/nearest) and submits the reconstructed frame for display.

On multi-adapter systems, EdgeScale further orchestrates **cross-device frame transfer** so that a discrete GPU (dGPU) can render at reduced resolution while an integrated GPU (iGPU) performs upscaling and optionally owns presentation (**hybrid one-way**), avoiding a full-resolution PCIe back-haul. Complementary subsystems include closed-loop **adaptive scale / Edge-mode control**, **VRAM capacity spoofing with host-memory spill**, and a **VRAM-pressure policy** that suspends oversubscription when thrashing is detected.

Unlike out-of-process desktop-capture upscalers, EdgeScale operates inside the application’s Vulkan command stream, preserves exclusive-fullscreen / direct-scanout semantics where the platform allows, and reduces fillrate from the first geometry pass rather than after a finished full-resolution frame is captured.

---

## 2. Field of the Invention and Background

### 2.1 Field

Real-time computer graphics; graphics API interception layers; resolution scaling; spatial image reconstruction; multi-GPU scheduling and presentation; memory virtualization for graphics heaps.

### 2.2 Background and limitations of prior approaches

**Internal resolution scaling** in games typically requires engine support (dynamic resolution, vendor upscalers with motion vectors). Many titles expose only discrete quality presets or none.

**Desktop-capture upscalers** (e.g. DXGI Desktop Duplication / Windows Graphics Capture pipelines) operate *outside* the game process: they capture a finished frame after presentation into the compositor, upscale in a separate process, and re-present through the desktop window manager. Consequences include:

1. Extra frame latency (capture + DWM buffering).
2. Forced borderless/windowed presentation paths that break exclusive fullscreen, VRR, and hardware cursor semantics.
3. No reduction of the game’s internal render cost (the game still shades every display pixel).
4. No ability to present from a secondary GPU without compositor involvement.

**Vendor temporal upscalers** (FSR2/3, DLSS, XeSS) require motion vectors, depth, and engine integration; a generic Vulkan layer that only sees swapchain color cannot implement true temporal reconstruction for arbitrary titles.

EdgeScale addresses the gap: **generic, engine-agnostic spatial upscaling with true render-cost reduction**, optionally combined with **dual-GPU present offload**, implemented as a Vulkan loader layer.

---

## 3. System Overview

### 3.1 Placement in the stack

```
Application / Engine (native Vulkan, DXVK, vkd3d-proton, Zink)
        │
        ▼
Vulkan Loader
        │
        ▼
┌───────────────────────────────────────────┐
│           EdgeScale Vulkan Layer          │
│  • Caps-shrink / force-scale              │
│  • Proxy swapchain                        │
│  • Present-time spatial reconstruction    │
│  • Dual-GPU transfer + WSI ownership      │
│  • Adaptive / VRAM policies               │
│  • Low-latency API trampolines            │
└───────────────────────────────────────────┘
        │
        ▼
ICD (NVIDIA / RADV / ANV / NVK / …)
        │
        ▼
Display plane / compositor / direct scanout
```

Layer identity:

- Primary: `VK_LAYER_EDGESCALE` (enable via `ENABLE_EDGESCALE`)
- Legacy compatibility: `VK_LAYER_XFSR` (same implementation library)

Activation is **implicit** (environment + installed layer manifest) or **explicit** (`VK_INSTANCE_LAYERS`). The `edgerun` launcher configures ICD/layer search paths, environment, profiles, and process wrapping (including Proton/Wine and AppImages).

### 3.2 Core inventive combination

EdgeScale’s architecture combines, in one in-process layer:

1. **Resolution decoupling** via surface-capability rewriting and a proxy swapchain.
2. **Present-time GPU spatial reconstruction** with multiple algorithm classes.
3. **Multi-adapter orchestration** (same-GPU, one-way hybrid, fused round-trip).
4. **Closed-loop runtime control** (adaptive scale, adaptive Edge mode, VRAM pressure).
5. **Graphics-memory oversubscription** (spoofed heap capacity + host-visible spill) with thrash suspension.

---

## 4. Resolution Decoupling Method (“Caps Shrink”)

### 4.1 Problem

Applications query `vkGetPhysicalDeviceSurfaceCapabilitiesKHR` (and v2) to choose swapchain and often render-target extents. Reporting the true panel size causes full-resolution allocation across G-buffers, shadows, and post-processing.

### 4.2 Method

1. Intercept surface-capability queries.
2. Record the **true display extent** (`currentExtent` / surface query / launcher display hints).
3. Compute a **render extent** = `display / scale` (or absolute `RENDER_W/H`), using presets such as quality ≈ 1.5×, balanced ≈ 1.7×, performance = 2.0×, ultra = 2.5×; or invert for DSR when scale &lt; 1 (render &gt; display).
4. Rewrite reported `currentExtent` / min / max extents so the application creates a low-resolution swapchain (and typically matching internal targets).
5. Create the **real WSI swapchain** at the true display extent for presentation.

Optional absolute render dimensions and Wayland “shrink-kick” (`OUT_OF_DATE` once) force engines that ignore first-create caps to recreate at the shrunk size.

### 4.3 Force-scale

When an application ignores capability lies and still requests near-fullscreen extents, the layer may still establish a proxy: application images remain sized to the requested `imageExtent` (framebuffer correctness), while display remains the true window/surface size and upscaling still occurs at present. Caps-shrink can be disabled per title (`CAPS_SHRINK=0`) when engines implement their own dynamic resolution or resize-storm when lied to.

### 4.4 Effect

Fragment shading, bandwidth, and many post-effects scale with pixel count. Fillrate reduction begins at the first draw, not after capture—distinct from desktop-capture upscalers.

### 4.5 Ancillary: sampler LOD bias

On `vkCreateSampler`, the layer may inject a negative mip LOD bias approximately `-log2(scale)` so texture filtering remains appropriately sharp when the engine samples as if at display resolution.

---

## 5. Proxy Swapchain and Present Pipeline

### 5.1 Dual swapchain model

| Object | Resolution | Owner / consumer |
|---|---|---|
| Application / proxy images | Render extent | Application renders into these |
| Real WSI images | Display extent | Layer presents these to the display |

**Same-GPU / round-trip:** the application’s swapchain handle may equal the real dGPU WSI handle, with the layer substituting image contents at present.

**One-way hybrid:** the application receives an **opaque proxy handle** (not a raw iGPU ICD swapchain handle). The real WSI lives on the iGPU. This avoids feeding foreign device handles into the wrong ICD (a source of hard faults on hybrid NVIDIA+AMD systems).

### 5.2 Present interception (logical steps)

```mermaid
sequenceDiagram
    participant App as Application
    participant Layer as EdgeScale Layer
    participant Xfer as FrameTransfer
    participant Upscale as Spatial Reconstruct
    participant WSI as Real WSI

    App->>Layer: vkQueuePresentKHR(proxy image)
    alt One-way or round-trip offload
        Layer->>Xfer: Export low-res frame (dGPU→iGPU)
        Xfer->>Upscale: Import + bind as sampled source
    else Same-GPU
        Layer->>Upscale: Bind proxy image as source
    end
    Layer->>WSI: Acquire display image
    Upscale->>WSI: Compute write or blit to display image
    Note over Upscale,WSI: Optional STORAGE direct write
    Layer->>WSI: vkQueuePresentKHR(real)
```

A small present ring (typically two frames) overlaps GPU work: wait for application semaphores → transfer and/or compute → signal present. Application acquire returns proxy images at render size.

### 5.3 Low-latency API trampolines

Modern titles call vendor low-latency extensions (e.g. `VK_NV_low_latency` / `VK_NV_low_latency2`). Opaque proxy swapchain handles must **not** be forwarded into the discrete ICD. The layer remaps or stubs these entry points so latency pacing continues without device-lost or SIGSEGV on hybrid topologies.

---

## 6. Spatial Reconstruction Algorithms

At present, the layer selects one of several reconstructors. All operate on **color only** (no motion vectors)—hence spatial, not temporal.

### 6.1 EdgePass (primary first-party upscaler)

Two SPIR-V pipelines share a uniform layout and descriptor set:

#### A. Zero-LDS family (default) — `edge_pass.comp.glsl`

Workgroup 16×16; **no shared memory; no barriers** → high occupancy on weak discrete GPUs and integrated GPUs.

| Mode | Method summary |
|---|---|
| **quality** | Luma Catmull-Rom 4×4 + chroma bilinear; diagonal edge confidence blend; sub-pixel **tangent** reconstruction (sample along edge, perpendicular to gradient); local min/max anti-ring clamp; contrast-adaptive sharpen (CAS); optional beautify grade |
| **perf** | Four-texel neighborhood; diagonal gradient choice; light contrast sharpen |
| **nearest** | `texelFetch` point sampling for pixel-art / integer look |
| **competitive** | Four-tap bilinear + local contrast sharpen (minimal taps / latency) |

Optional compile variants: **FP16 arithmetic** and **`textureGather`** for 2×2 fetches (auto on capable AMD devices), reducing bandwidth especially when Edge runs on an iGPU in hybrid mode.

**DSR / supersample path:** when render extent exceeds display extent, a **ratio-scaled area filter** (4-tap or 3×3 by ratio) downsamples with optional CAS; nearest mode uses point sampling.

**Native 1:1 path:** when extents match, a light CAS pass (or nearest fetch) avoids full upscale math.

#### B. Quality-HQ (opt-in) — `edge_pass_hq.comp.glsl`

Selected by mode `quality-hq`. Uses **shared-memory source tiles**, a **Di Zenzo RGB structure tensor** (per-channel gradient outer products, box-smoothed), anisotropy-weighted **edge-stopping cubic** (Mitchell–Netravali weights) with chroma bilinear, edge-tangent flow (ETF) mixing, linear anti-ring, and **padded display-space CAS** to avoid workgroup seam artifacts. Higher quality; higher LDS/barrier cost—kept opt-in so default latency/FPS goals remain zero-LDS.

### 6.2 NIS-style pass

Single-pass Catmull-Rom bicubic with directional edge blending and light sharpen—NVIDIA Image Scaling–*inspired*, not a full proprietary SDK port.

### 6.3 FSR1-wrapped pass

EASU (+ optional RCAS) using AMD FidelityFX FSR1 mathematical headers hosted in-tree; separate compute pipelines; optional FP16 on AMD. Direct-to-swapchain for FSR is currently gated off; Edge is the preferred direct-write path.

### 6.4 Blit / nearest

Hardware `vkCmdBlitImage` with `LINEAR` or `NEAREST` filters—cheapest baselines and pixel-art path.

### 6.5 Direct STORAGE → swapchain

When the real WSI image usage includes `STORAGE` and the format supports storage image stores, Edge may **write the reconstructed pixels directly into the swapchain image**, skipping a fullscreen copy.

**Vendor guard:** NVIDIA ICDs have been observed to reject STORAGE on WSI or to **device-lost after first present** if STORAGE write is attempted unsafely. Default policy (`EDGE_DIRECT=auto`) enables direct write on non-NVIDIA present devices (including hybrid AMD iGPU present) and requires explicit opt-in on NVIDIA when STORAGE was actually granted.

---

## 7. Dual-GPU Orchestration

### 7.1 Motivation

Laptop hybrids pair a thermally limited dGPU with an iGPU wired to the internal panel. Forcing the dGPU to upscale and present at full resolution:

- competes with the game for dGPU time and VRAM;
- may traverse inefficient display paths;
- can back-haul full-resolution frames across PCIe if the compositor/iGPU owns the panel.

### 7.2 Operating modes

| Mode | Render | Upscale | Present WSI | Transfer |
|---|---|---|---|---|
| **Same-GPU** | dGPU (or sole GPU) | Same | Same | None |
| **One-way / hybrid** | dGPU @ render res | iGPU | **iGPU** | Low-res only, dGPU→iGPU |
| **Round-trip** | dGPU | iGPU | **dGPU** | Low-res forward + **display-res** back-haul |

**Hybrid** is the preferred multi-adapter product mode: dGPU renders cheaply; iGPU runs Edge and owns WSI; no full-res return trip.

### 7.3 Transfer backends

`FrameTransfer` selects among:

1. **DMA-BUF** FD export/import (`VK_EXT_external_memory_dma_buf`) when safe (often disabled by default across NVIDIA boundaries).
2. **Shared host import** — single page-aligned host allocation imported on both devices (`VK_EXT_external_memory_host`).
3. **Memcpy fallback** — host-cached linear images + CPU copy.

An asynchronous multi-slot pipeline overlaps download, upload, and consume. Round-trip uses a **fused** submit helper to bound added latency versus a fully synchronous host-wait chain.

### 7.4 Companion device creation

The iGPU logical device is created via the loader’s layer `CreateDevice` callback with bypass flags so the layer does not recursively proxy the companion’s own WSI/caps in a way that deadlocks hybrid setup.

### 7.5 Failure policy

One-way WSI creation failure demotes to round-trip, or (under hybrid preference) to same-GPU Edge, rather than aborting the application.

---

## 8. Closed-Loop Runtime Control

### 8.1 Adaptive scale

Present-to-present frame time is exponentially smoothed. Relative to a target FPS:

1. Prefer dropping Edge **quality / quality-hq → perf** (no swapchain recreate).
2. Then adjust continuous scale (asymmetric step sizes; cooldowns), requesting swapchain recreation when caps-shrink is active so the engine reallocates cheaper targets.
3. Restore preferred Edge mode when headroom returns.

Nearest and competitive modes are excluded from automatic mode flipping (user intent).

### 8.2 VRAM pressure policy

Telemetry samples dGPU memory used/total (NVML or sysfs) and GPU util.

**Thrash signature:** heap nearly full (e.g. ≤128 MB free or ≥94% used) **and** util ≤ ~55%, sustained across consecutive samples.

**Response (session one-shot + toast):**

1. Suspend VRAM spoof and host spill (unless force flag).
2. Drop Edge quality/hq → perf.
3. Live-disable round-trip offload; for hybrid/one-way, instruct restart with same-GPU (`--no-offload`) because live WSI migration is unsafe.
4. If adaptive is enabled, increase scale (lower render cost).

This closes the loop between oversubscription (§9) and observed thrashing (full VRAM + low SM util + collapsed FPS).

### 8.3 Operator surface

- Hotkeys (modifier-isolated by default to avoid game binds).
- Control file in the runtime directory.
- Per-title profiles (Steam AppID / exe / substring).
- On-GPU status overlay (mode, upscaler, resolutions, FPS, CPU/GPU load, thermals, VRAM).

---

## 9. Graphics Memory Oversubscription

### 9.1 Capacity spoof

Intercept `vkGetPhysicalDeviceMemoryProperties` / `…2` (and memory budget chain structures) to report an inflated `DEVICE_LOCAL` heap size (e.g. 8 GB on a 4 GB device). Engines that gate texture quality on reported VRAM may unlock higher pools.

### 9.2 Host spill

On `vkAllocateMemory` returning `VK_ERROR_OUT_OF_DEVICE_MEMORY` while spoof is active, retry allocation on a `HOST_VISIBLE` memory type (system RAM / GTT over PCIe) instead of failing the title.

### 9.3 Interaction with pressure policy

Spoof+spill can produce **VRAM thrashing**: CPU/GPU wait on PCIe traffic while device util looks low and FPS collapses. The pressure policy **suspends** spoof/spill at runtime so subsequent property queries and spill attempts stop amplifying the failure mode.

---

## 10. OpenGL via Zink Coherence

OpenGL titles can be routed through Mesa **Zink** (GL→Vulkan). EdgeScale’s Vulkan layer then applies caps-shrink/proxy as usual. An optional **LD_PRELOAD GL shim** remaps viewport/scissor/blit and, on Wayland, lies about `wl_egl_window` sizes so Zink’s swapchain requests remain coherent with shrunk Vulkan images. Without this, GL state assumes drawable size ≠ Vulkan image size and presents incorrectly.

---

## 11. Distinguishing Technical Concepts (Claim Seeds)

The following concepts are suitable seeds for formal claim drafting. They describe **technical effects** achieved by the system as built.

1. **In-process Vulkan layer resolution decoupling** that rewrites surface capabilities and maintains a proxy/render swapchain distinct from a native-resolution WSI swapchain, performing GPU spatial reconstruction at present.
2. **Opaque proxy swapchain handles** for one-way multi-adapter presentation so application WSI handles never alias a foreign ICD’s swapchain objects.
3. **Hybrid one-way pipeline**: discrete low-res render → cross-adapter transfer of *low-res only* → integrated upscale + integrated WSI present, eliminating full-resolution back-haul.
4. **Fused asynchronous round-trip** alternative when one-way WSI is unavailable.
5. **Family of spatial reconstructors** including a **zero-LDS edge-tangent + CAS** path and an opt-in **Di Zenzo structure-tensor / shared-tile HQ** path selectable per frame/mode.
6. **Guarded STORAGE image store into WSI** with vendor-specific enablement to skip fullscreen copies.
7. **Closed-loop adaptation** that preferentially reduces upscaler cost before reducing render resolution under frame-time pressure.
8. **VRAM thrash detection** (full local heap + low util) that suspends memory spoof/spill and adjusts presentation topology / upscaler mode.
9. **VRAM capacity spoof combined with HOST_VISIBLE spill** for graphics allocations under reported-but-not-physical capacity.
10. **GL/Zink coherence shim** coordinating window/drawable lies with Vulkan caps-shrink.

Prior art distinctions (non-exhaustive): desktop-capture upscalers lack (1)/(3)/(6) as an in-process WSI method; engine-integrated temporal upscalers require vectors/depth unavailable to a generic color-only layer; simple blit scalers lack (5)/(7)/(8).

---

## 12. Implementation Map (Reference)

| Subsystem | Primary loci |
|---|---|
| Layer hooks / proxy / present | `layer/xfsr_layer.cpp`, `layer/xfsr_layer_entry.c` |
| Runtime controls / adaptive / VRAM policy / overlay | `layer/xfsr_controls.cpp`, `layer/xfsr_controls.hpp` |
| Dual devices | `src/dual_devices.cpp` |
| Cross-adapter transfer | `src/frame_transfer.cpp` |
| Round-trip fusion | `src/offload_roundtrip.cpp` |
| Edge / NIS / FSR1 / images | `src/edge_pass.cpp`, `nis_pass.cpp`, `fsr_pass.cpp`, `gpu_image.cpp` |
| Shaders | `shaders/edge_pass.comp.glsl`, `edge_pass_hq.comp.glsl`, `nis_pass.comp.glsl`, `fsr_pass.comp.glsl` |
| Launcher / profiles | `scripts/edgerun`, `share/xfsr/profiles.example.conf` |
| GL shim | `gl/xfsr_gl_shim.c` |
| Layer manifests | `layer/VkLayer_EdgeScale.json.in` |

---

## 13. Latency and Performance Model (Qualitative)

| Path | Extra display round-trips | Typical added GPU work | Notes |
|---|---|---|---|
| Same-GPU Edge direct STORAGE | 0 capture hops | One compute dispatch | Lowest layer overhead when STORAGE allowed |
| Same-GPU Edge + blit | 0 | Compute + copy | NVIDIA default-safe path |
| Hybrid one-way | 0 full-res PCIe return | Low-res transfer + iGPU compute | Frees dGPU from present/upscale |
| Round-trip | + display-sized return | Forward + back + compute | Fallback when iGPU cannot own WSI |
| Desktop capture upscaler (prior) | 1–2 frames via DWM | External upscale | No internal fillrate win |

Competitive / low-latency mode prefers immediate/mailbox present modes, minimal Edge taps, and DXVK pacing env where applicable—without suppressing diagnostic overlay unless HUD is explicitly disabled.

---

## 14. Security and Stability Constraints

- Foreign swapchain/device handles must not cross ICD boundaries.
- Companion device creation must bypass recursive layer proxying.
- STORAGE on WSI is capability- and vendor-gated.
- Live migration of WSI between adapters is restricted; some topology changes require process restart.
- Memory spill is a *degraded* mode; pressure policy exists specifically because unbounded spill is unsafe for real-time frame time.

---

## 15. Conclusion

EdgeScale implements a coherent method for **engine-agnostic, in-process render/display resolution decoupling** with **present-time spatial reconstruction** and optional **dual-GPU one-way presentation**. Supporting control loops adapt upscaler cost and memory oversubscription to measured frame time and VRAM thrash signatures. The architecture is distinct from both desktop-capture upscalers and engine-integrated temporal upscalers, and is embodied as a Vulkan loader layer with accompanying launcher, shaders, and cross-adapter transfer machinery.

---

## Appendix A — Glossary

| Term | Meaning |
|---|---|
| **WSI** | Window System Integration (swapchain presentation) |
| **ICD** | Installable Client Driver |
| **Caps shrink** | Lying about surface extents to force low-res allocation |
| **Proxy swapchain** | App-visible images/handles distinct from real display swapchain |
| **One-way / hybrid** | dGPU render → iGPU upscale/present; no full-res return |
| **Round-trip** | Upscale on iGPU, present on dGPU; full-res return transfer |
| **LDS** | GPU local data share (workgroup shared memory) |
| **CAS** | Contrast-adaptive sharpening |
| **DSR** | Render above display, then downsample (supersampling) |
| **Zink** | Mesa OpenGL-on-Vulkan |

## Appendix B — Document control

| Item | Value |
|---|---|
| Product name | EdgeScale |
| CLI | `edgerun` |
| Described release line | 0.16 |
| Companion architecture note | `docs/ARCHITECTURE_AND_COMPARISON.md` |
