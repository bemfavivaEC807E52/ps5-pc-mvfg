<div align="center">

# ps5-pc-mvfg

**Stream the PS5's own motion vectors and reversed-Z depth over wired Ethernet to a PC GPU, then use them to drive DLSS Frame Generation and DLSSNR neural rendering on a clean HDMI capture.**

[English](README.md) | [简体中文](README.zh-CN.md)

[![License: GPL-3.0-or-later](https://img.shields.io/badge/License-GPL--3.0--or--later-blue.svg)](LICENSE)
![Console: PS5 (jailbroken)](https://img.shields.io/badge/Console-PS5%20%28jailbroken%29-lightgrey)
![PC: Windows 11 · D3D12 · RTX](https://img.shields.io/badge/PC-Windows%2011%20%C2%B7%20D3D12%20%C2%B7%20RTX-76b900)
![Status: experimental](https://img.shields.io/badge/Status-experimental-orange)

</div>

---

## 4K Live Real vs. DLSS-G 3× Generated Frame Comparisons (`v2.1.0` / `VGA5.8`)

All strips below are consecutive distinct **4K (`3840 × 2160`)** frames captured live from PS5 (`vga58`, 40 FPS native) + RTX 4090 (**4K SR + DLSSNR + DLSS-G 3×**, `edgeAegis` off, 0 pure-NVOF fallbacks during the 1-minute recording). Because DLSS-G 3× outputs a repeating 3-frame cycle (`Real → Gen1 → Gen2`), every 3- or 4-frame window below spans both real and intermediate generated frames (exact phase noted where identifiable from frame-level edges).

### Sky-Boundary Canopy Truncation (`vga58` non-sky-first sparse budget)
Under dense palm-tree sweeps (`sparse_raw_max = 37,148`, `sky = 21,869`), **250 / 250 (100%)** truncated frames hit `sky_trunc` with **zero non-sky truncation**.

![VGA5.8 4K fast-sweep building and palm canopy 4-frame comparison](docs/images/vga58-4k-canopy-building-sweep.jpg)
*Fast horizontal camera sweep (`diffs ≈ 10`, `f_02` previous DLSS-G Gen2 → `f_03` real frame → `f_04` DLSS-G Gen1 → `f_05` DLSS-G Gen2) across high-rise balconies, shutter slats, and palm fronds — non-sky building geometry stays solid across all four frames with no truncation speck clouds (only faint `1 px` shimmer on hanging frond tips crossing the bright wall at 200% zoom).*

![VGA5.8 4K palm fronds and tree canopy tips against blue sky 3-frame comparison](docs/images/vga58-4k-palm-sky-tips.jpg)
*Dense tree canopy and palm-frond tips against bright blue sky (3 consecutive distinct frames `f_02–f_04`: 1 real + 2 DLSS-G generated frames) — fine foliage silhouettes remain clean across the full 3× cycle.*

### High-Speed Pan Character Silhouettes (`AuxClean` FG AA-Rim Protection)
Color-gated `1–2 px` FG-only AA-rim dilation (`+0.081–0.082 ms` at 4K on RTX 4090, NR/HUD/sharp edges untouched; disable with `VEYRA_AUX_RIM_DILATE=0` for A/B checks):

![VGA5.8 4K fast plaza pan character silhouette 4-frame comparison](docs/images/vga58-4k-character-plaza-pan.jpg)
*Fast plaza pan (`diffs ≈ 10.6`, `f_04` real N → `f_05` DLSS-G Gen1 → `f_06` DLSS-G Gen2 → `f_07` real N+1) with bright shirt and hair against dark buildings and palm trees — `f_05` closely matches the real frames, with only a faint hairline arc above the hair and minor `1 px` sleeve speckles visible on `f_06` at 200% zoom.*

![VGA5.8 4K dark trousers on bright sidewalk 4-frame comparison](docs/images/vga58-4k-character-sidewalk-pan.jpg)
*High-contrast dark trousers against textured concrete sidewalk (`f_02` previous DLSS-G Gen2 → `f_03` real frame → `f_04` DLSS-G Gen1 → `f_05` DLSS-G Gen2) — trousers and sidewalk grain stay sharp without bloating, while a continuous `1 px` dark contour line (`~5–15 px` offset) remains visible on generated frames at 200% zoom where pavement grain exceeds `dilateRim`'s conservative 10% flatness guard.*

![VGA5.8 4K extreme pan character silhouette 4-frame comparison](docs/images/vga58-4k-character-extreme-pan.jpg)
*Extreme-speed whip pan (`diffs ≈ 14.0`, `f_02` previous DLSS-G Gen2 → `f_03` real frame → `f_04` DLSS-G Gen1 → `f_05` DLSS-G Gen2) — overall character, weapon, and building geometry stay intact, while 200% freeze-frame zoom on generated frames (`f_04`/`f_05`) shows a `1–2 px` dark rim clinging to the bright shirt edge against the dark building and a faint `1 px` vertical line beside the trousers.*

---

## Acknowledgments & Upstream Credits

This project is a small layer on top of other people's work. Credit comes first.

### Upstream projects

- **[@Swordpdf](https://github.com/Swordpdf)** and all contributors of **[ps5-mvfg](https://github.com/Swordpdf/ps5-mvfg)** (`GPL-3.0-or-later`) found the PS5 motion vectors and depth, and built the game and firmware hook patterns, the PS5 payload build infrastructure and the Vulkan driver integration that `ps5-mvexport/` adapts.
  Special thanks to **Mihawk-99** for the GPL-3.0 PS5 Vulkan driver (`ps5vk`, `driver/` in ps5-mvfg). The exporter links against that driver.
  Many community members contributed ideas and research to ps5-mvfg. They are listed by name in [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md).
- **[@Likely7](https://github.com/Likely7)** wrote **[Veyra-NRVideo](https://github.com/Likely7/Veyra-NRVideo)** (`GPL-3.0`), the PC engine for real-time capture, super-resolution, optical flow, DLSS Frame Generation and DLSSNR neural rendering. `veyra-patch/` is a patch series against it.

  > **Security:** Download official Veyra releases only from <https://github.com/Likely7/Veyra-NRVideo/releases>, and check every file against the published `SHA256SUMS.txt`. Do not run Veyra builds from re-uploads or mirrors.

- **[@Lilpez](https://github.com/Lilpez)** wrote [LPZ-Framegen](https://github.com/Lilpez/LPZ-Framegen) (`GPL-3.0`). **[@ZiZc3](https://github.com/ZiZc3)** wrote [VI-Patch](https://github.com/ZiZc3/VI-Patch), which provides the 40 FPS / 120 Hz game mode this pipeline is built around.
- **Yann Collet** wrote [LZ4](https://github.com/lz4/lz4) (`BSD-2-Clause`). It is bundled as `ps5-mvexport/lz4.c` and `lz4.h`, and is used by both the PS5 encoder and the PC decoder.
- The **`ps5-payload-sdk` / `elfldr`** ecosystem provides the SDK that builds the loader and launcher payloads, and the ELF loader that runs them on the console.

### What comes from upstream and what this repository adds

| Area | Upstream origin | This repository (`ps5-pc-mvfg`) |
|---|---|---|
| Finding MVs and depth, hook sites, payload tooling | ps5-mvfg (Swordpdf and contributors) | Adapts the hooks into an **export-only** module, `ps5-mvexport/` |
| PS5 Vulkan driver (`ps5vk`) | ps5-mvfg `driver/` (Mihawk-99) | Linked as-is. No driver changes |
| Frame generation | ps5-mvfg (through v0.9) generates frames **on the PS5 GPU** | Generation moves to a **PC GPU**. The PS5 only exports guidance data |
| Transport | none | `VGA5` (`vga58` **v2.1.0 default** for VGA5.8 peers, `vga56` for pre-VGA5.8 PCs) / `VGA4` / `VGA3` / `VGA2`: `480 × 270` primary grid + `4 × 4` hardware depth masks (`mask16`), per-frame TAA jitter, non-sky-first sky-only truncation (`vga58`), FG AA-rim silhouette protection (`AuxClean`), `960 × 540` exact UI masks, `16 × 9` luma FP, ZigZag-delta + LZ4 strips & 800 Mbps paced UDP; **embedded C++ UDP receiver** inside Veyra v2.2.5 (`43`-patch series `0001–0043`) |
| Capture, SR, optical flow, DLSS-FG, DLSSNR | Veyra-NRVideo (Likely7) | Patch series (v2.2.5 primary, v2.2.4 / v2.2.3 retained) adding embedded UDP ingestion, Rank-ZNCC visual + clean-HDMI temporal sync, lazy NVOF, sparse-background & analytic camera-motion fusion, and routing to both consumers |

Upstream `ps5-mvfg` runs frame generation on the PS5's own GPU. **`ps5-pc-mvfg` does no frame generation on the console.** The PS5 streams its native motion vectors, reversed-Z depth, `16 × 9` luma fingerprint and sparse background-edge layer over wired Ethernet (`VGA3`, backward-compatible with `VGA2`). The PC receives a separate **clean HDMI** video feed, with no optical barcode or marker drawn into the picture. Veyra v2.2.5 ingests UDP directly in C++, aligns the two streams in time, skips redundant optical flow whenever fresh native guidance covers the frame (**Lazy NVOF**), and feeds the same native guidance to **DLSS Frame Generation and DLSSNR Neural Rendering at the same time**.

---

## Contents

- [4K live real vs. DLSS-G 3× generated frame comparisons (`v2.1.0` / `VGA5.8`)](#4k-live-real-vs-dlss-g-3-generated-frame-comparisons-v210--vga58)
- [Native PS5 motion vector and depth visualizations](#native-ps5-motion-vector--depth-visualizations)
- [System architecture and technical design](#system-architecture--technical-design)
- [Wired Ethernet transport (`VGA3` / `VGA2`) and NIC tuning](#wired-ethernet-transport-vga3--vga2--nic-tuning)
- [End-to-end latency and live benchmarks](#end-to-end-latency--live-benchmarks)
- [Configuration guide](#configuration-guide)
- [Repository layout, build and installation](#repository-layout-build--installation)
- [Development tools, verification and tests](#development-tools-verification--test-suite)
- [Known limitations and caveats](#known-limitations--honest-caveats)
- [License](#license)

---

## Native PS5 Motion Vector & Depth Visualizations

All three images come straight from the PS5's native render buffers, read inside the running game by `ps5-mvexport`. Each image has four quadrants. Each quadrant is 320 × 180: one pixel per exporter grid cell.

<p align="center">
  <img src="docs/images/ps5-native-mv-depth-01.png" alt="PS5 native buffers, foliage scene: luma, reversed-Z depth, motion-vector direction (HSV) and signed motion-vector velocity (RG)" width="100%">
</p>

<table>
  <tr>
    <td width="50%"><img src="docs/images/ps5-native-mv-depth-02.png" alt="PS5 native luma, depth and motion vectors, second capture" width="100%"></td>
    <td width="50%"><img src="docs/images/ps5-native-mv-depth-03.png" alt="PS5 native luma, depth and motion vectors, third capture" width="100%"></td>
  </tr>
</table>

| Quadrant | Buffer | How to read it |
|---|---|---|
| **Top-left** | **Luma thumbnail**: scene colour before upscaling, as grayscale | Reference picture. Rec. 709 luma of the game's linear pre-upscale colour, tone-mapped with `L/(1+L)` |
| **Top-right** | **Reversed-Z depth** (`R32F`, 0 = infinity) | Warm colours are **near**, cool colours are **far**, and dark is **sky / infinity**. Each leaf and branch has its own depth |
| **Bottom-left** | **Native motion vectors, HSV wheel** | Hue is the motion **direction**. Brightness and saturation show the **magnitude**. Black means no motion |
| **Bottom-right** | **Native motion vectors, signed RG** | Red is signed X velocity and green is signed Y velocity. Neutral grey means zero motion |

### Why native depth and per-leaf MVs beat optical flow from the capture alone

- **The game knows the real geometry.** The motion vectors are the game engine's own reprojection data. Optical flow can only guess motion from pixels, and it fails on thin foliage, repeated textures, low-texture sky, specular highlights, disocclusions and HDR noise.
- **Depth gives the correct front-to-back order.** When a near leaf crosses a far billboard, reversed-Z depth says which surface wins. The exporter keeps the **closest-depth** sample in every cell, so thin foreground detail survives the 320 × 180 downsample.
- **Sub-pixel precision.** Vectors travel as Q12.4 fixed point (render pixels × 16). Depth travels as UNORM16.
- **Camera metadata comes for free.** Each frame carries a camera-cut flag, the vertical FOV and the near plane. DLSS-G uses these to build its camera parameters, and the sync logic uses the cut flag to reset history at scene changes.
- **The cost on the console is tiny.** One small compute dispatch per flip. No extra 4K buffers and no frame generation on the PS5.

Native MVs have no record of the **HUD** or post-process overlays, because those are drawn after the vectors are produced. That is why the PC side combines native MVs with NVIDIA Optical Flow at edges, HUD elements and wherever the two disagree (see [Hybrid motion fusion](#4-hybrid-motion-fusion-auxfuseh)).

---

## System Architecture & Technical Design

```mermaid
flowchart LR
  subgraph PS5["PS5 · GTA VI · 40 FPS · 1984×1116 internal"]
    G["Game renderer<br/>MV RG16F · depth R32F · colour"]
    H["ps5-mvexport<br/>upscaler vtable slot 13 hook<br/>(captures descriptors)"]
    C["mvexport.comp<br/>inline at sceAgcDcbSetFlip<br/>320×180 closest-depth + farthest-bg + bad-vector scan"]
    E["VGA3 / VGA2 encoder<br/>ZigZag-delta · LZ4 strips · 16×9 luma FP · sparse BG · CRC32"]
    VO["VideoOut<br/>120 Hz HDR"]
    G --> H --> C --> E
    G --> VO
  end

  VO -- "HDMI · clean feed" --> CAP["Elgato 4K Pro<br/>2560×1440 @ 120 Hz<br/>P010 HDR10 PQ"]
  E -- "UDP :45941 · wired Ethernet" --> UDP

  subgraph PC["Windows PC · RTX 4090 · Veyra v2.2.5"]
    UDP["Embedded AuxUdpReceiver<br/>lock-free C++ reassembly · CRC · VGA3/VGA2 decode"]
    CS["CaptureCardSource<br/>160×90 row-order SIMD luma thumbnail"]
    SY["AuxGuidance + AuxLumaFingerprint<br/>Rank-ZNCC visual + clean-HDMI temporal sync"]
    OF["Lazy NVIDIA Optical Flow<br/>skipped when native guidance covers frame"]
    FU["AuxFuse<br/>analytic 6-DOF BG + sparse BG + HUD guard"]
    EG["Veyra EnhanceGraph<br/>RTX Video SR"]
    NR["DLSSNR<br/>neural rendering"]
    FG["DLSS Frame Generation<br/>3× · 40 → 120 FPS"]
    OUT["3840×2160 @ 240 Hz<br/>VRR · HDR10"]
    UDP --> SY
    CAP --> CS --> SY --> FU
    OF --> FU
    CS --> EG --> NR --> FG --> OUT
    FU -- "MV + reversed-Z depth" --> NR
    FU -- "MV + normal-Z depth + FOV + 6-DOF matrices" --> FG
  end
```

### 1. PS5 exporter (`ps5-mvexport/`)

`mvexport_mod.cpp` is an in-game module, loaded by `mvexport_loader.c` or by the resident `ps5-mvexport-auto.c` launcher. It **does no frame generation on the console, allocates no extra 4K display buffers and does not change the flip rate.** It installs two hooks (base `0x400000`):

1. **Upscaler apply hook.** Vtable slot 13 of the active upscaler object. Both the PSSR and the fallback upscaler vtables are recognized. The hook copies the 32-byte GPU descriptors for the motion, depth and colour inputs, plus the camera-cut flag and vertical FOV, using a lock-free sequence counter.
2. **`sceAgcDcbSetFlip` GOT hook** (`0xa3eb6c0`). Flushes L2, inlines **one compute dispatch** into the flip's command buffer, then calls the original `sceAgcDcbSetFlip` unchanged.

`mvexport.comp` is a Vulkan compute shader (8 × 8 workgroups, compiled to SPIR-V at build time). It reads the game's compressed render targets through raw descriptors and produces a **320 × 180 grid**:

| Step | Behaviour |
|---|---|
| Sampling | Each cell covers about 6 × 6 render pixels. Cells of 4 or more pixels per side are sampled at stride 2, which keeps the pass well under 0.3 ms |
| Closest-depth winner | Reversed-Z, so a larger value is closer. The vector and luma of the **closest valid tap** represent the cell |
| Sentinel | The game writes exactly `(-10000, -10000)` in sky and letterbox areas. These cells keep their depth and are marked as sentinel |
| Bad-vector scan | A tap is **bad** if it is NaN/Inf or has `\|mv\| > 512 px`. A cell is **incoherent** if its vectors spread by more than 256 px. Bad and incoherent cells have their MV set to zero and keep the closest-tap depth |
| Output | 16 bytes per cell in `VGA3` mode (`vga3_codec.h`): primary `int16 mvx_q4`, `int16 mvy_q4`, `uint16 depth_u16`, 2-bit flag + 14-bit luma, plus a **sparse second layer** recording the farthest background sample (`mvx`, `mvy`, `depth`, and validity mask) on depth-discontinuity silhouette cells (up to 4,096 cells per frame) |

A build worker records the PM4 command stream for the next flip into an 8-slot ring. A send worker polls the GPU completion marker, flushes the CPU cache for that ring slot, counts bad cells and sets the per-frame flags:

| Flag | Value | Condition |
|---|---|---|
| `FLAG_CUT` | `0x01` | The game's upscaler reported a camera cut / history reset |
| `FLAG_MV_INVALID` | `0x02` | **16 or more bad cells** in the frame. Applies to motion only: depth is still valid |
| *(burst)* | n/a | **576 or more bad cells** (1 % of 57,600). Counts toward burst-run statistics and arms 5 automatic diagnostic snapshots |

The exporter writes telemetry every 120 frames to `/data/ps5-framegen-logs/ps5-mvexport.txt`: game and export FPS, bad-cell buckets `1–15 / 16–575 / ≥576`, longest burst run, cuts, UDP throughput, and encode and send time.

### 2. PC receiver (`AuxUdpReceiver.cpp` & optional `pc-bridge/`)

In **Veyra v2.2.5**, UDP reassembly, CRC32 verification and `VGA3` / `VGA2` / `VGA1` decoding are **embedded directly inside Veyra** (`src/pipeline/AuxUdpReceiver.cpp` + `src/pipeline/aux_codec/Vga2Decoder.cpp`, linking bundled LZ4). When `VEYRA_AUX_UDP_BIND` is set, no external Python process or shared-memory mailbox is needed; the worker thread publishes decoded frames into an in-process lock-free ring directly consumed by `AuxGuidance`.

For legacy **v2.2.4 / v2.2.3** builds or standalone debugging (`-LegacyBridge`), `pc-bridge/bridge.py receive` remains supported: it binds UDP `45941` (`SO_RCVBUF = 4 MiB`), validates the peer IP and whole-frame CRC32, decodes strips via native C17 `vga2_decode.dll` (or pure-Python fallback, including `VGA3`), and publishes into `Local\VeyraAuxV1`. It uses only the Python standard library.

### 3. Clean-HDMI temporal sync (`AuxGuidance.cpp`)

The HDMI feed carries **no frame ID**, so each captured picture has to be matched to the right PS5 frame by content.

**Capture side.** The patch extends `CaptureCardSource.cpp` and `CaptureUploadFrame.h`. For every P010 or NV12 capture frame, Veyra computes a **160 × 90 luma thumbnail on the CPU** using row-order streaming SIMD accumulation (`_mm_sad_epu8` **16 × 16 box filter** at `2560 × 1440`, about **0.14 ms median, 0.19 ms P95**) directly from the cached capture buffer. If an optional optical frame marker (a 192 × 8 patch with CRC-16) is present, it is used for exact pairing. A PS5 clean feed has no marker, so Veyra combines **Rank-ZNCC visual fingerprint matching** (`AuxLumaFingerprint.h`, matching the PS5's `16 × 9` luma fingerprint carried in `VGA3` packets while requiring competing candidate scores and preserving still-scene timing) with **motion-warp residual scoring** below.

**Matching.** `AuxGuidance` keeps private copies of the 16 mailbox slots, covering 400 ms, and scores each candidate PS5 frame:

```text
R0 = mean |Y_cur − Y_prev|                              (central window of the thumbnail)
ρ  = mean |Y_cur − warp(Y_prev, candidate MV)| / max(R0, 1e-4)
```

A low ρ means the candidate's own motion vectors explain how the capture changed between frames.

| Mechanism | Behaviour (from source) |
|---|---|
| **SEARCH → LOCKED** | Needs 3 consecutive matched pairs from a cold start, or 2 when a lead has already been learned. Threshold is `ρ ≤ 0.75` with a 0.08 margin over the runner-up. A warm re-lock uses `ρ ≤ 0.80` with a 0.05 margin, plus a `±12 ms` tight-prior tie-breaker around `learnedLeadMs` when steady motion scores multiple adjacent frames identically (`VGA5.7.2`) |
| **Learned lead (QPC µs)** | Both the bridge and Veyra stamp frames with `QueryPerformanceCounter` microseconds (`captureUs`, `receivedUs` in `VGM2`), avoiding 15.6 ms OS timer quantization. Per-stream `learnedLeadMs` EMA (α = 0.10, clamped to 0–350 ms) settles at about **30–35 ms** on the reference rig |
| **Warm ±65 ms re-lock** | Once a lead is learned, re-acquisition only considers candidates within ±65 ms of `learnedLeadMs` |
| **Static & post-cut lead-prior** | When `learnedLeadMs` is known and the screen is still (`R0 < 0.004`) or right after a cut, Veyra anchors to the closest-lead valid candidate within the window without updating `learnedLeadMs` — rejecting the candidate if the capture is still while the candidate's median MV magnitude is ≥ 2.0 render px |
| **LOCKED tracking & `lag` hysteresis** | Follows the expected next frame within the lead window. Shifting phase by ±1/±2 frames requires **3 consecutive clear wins** (margin ≥ 0.15, same direction, active motion `R0 ≥ 0.015`). When motion has high residual without a clear better offset, Veyra refreshes depth from the closest-lead candidate with MV fallback instead of freezing stale depth |
| **COAST & low-motion hold** | Holds cleanly when still (`R0 < 0.004`) or during low-motion noise (`R0 < 0.015`) unless another candidate clearly contradicts it |
| **Absent-frame tolerance & UDP arrival wait** | Separate **8-frame `absentMisses`** budget when the stream pauses or drops packets, holding previous depth (`depthHoldCount`, `seed=0`) before returning to `SEARCH`. While UDP is live (`≤ 80 ms` idle) in `LOCKED` or `COAST`, Veyra waits briefly for the expected frame (`3.5 ms` default, auto-extended to `7.5 ms` when current or learned `leadMs < 12 ms`, overridable via `VEYRA_AUX_WAIT_MS`) and allows bounded retries only when UDP actually advances (`VGA5.7.1`/`VGA5.7.2`) |
| **Scene cuts** | `FLAG_CUT` resets FG history (`seed=1`) on the cut frame itself, then re-acquires via lead-prior within 1–2 frames |

Once per second, Veyra logs an `aux-sync` line with sub-millisecond `leadMs`, `learnedLeadMs`, active-motion `leadJitterMs`, `R0`, `rhoE`, `rhoBest`, `slips`, `matched`, `mvFallback`, `depthHoldCount`, `mode`, and `lag`-verification counters (`checked`, `clear`, `own`, `minus1`, `minus2`, `plus1`, `plus2`).

### 4. Hybrid motion fusion (`AuxFuse.h`) & Lazy NVOF

An HLSL compute pass turns the 320 × 180 grid into full working-resolution motion (`RG16F`) and depth (`R32F`). For each output pixel:

- **Interior** (the 4 surrounding cells agree within 0.75 px of motion and 8 % of depth): edge-aware **bilinear** interpolation.
- **Edges, silhouettes, sparse background (`VGA3`) & 3 × 3 despeckle (`AuxClean`):** start from the nearest cell, then score the 3 × 3 neighbouring native cells alongside **analytic 6-DOF rigid-background motion** (`VEYRA_AUX_CAMERA_FUSE`) and **VGA3's sparse second-layer background candidates** (`VEYRA_AUX_SPARSE_BG`) using a **9-tap RGB temporal cost** plus **5-tap cross-averaged joint-bilateral colour matching** (strictly bounded within the target background quadrant for sparse cells) and reduced centre-cell bias on newly disoccluded rims. On the FG path, a lightweight second compute pass (`AuxClean`; combined patch `0029` synthetic 4K delta `+0.086 ms` median / `+0.21 ms` P95) removes isolated 1–2 px speckles and 1-px frayed silhouette teeth while **strictly copying discrete `(MV, depth)` pairs** (zero cross-boundary blending) and preserving sharp block corners. In `hybrid` mode when NVOF ran on the frame, NVIDIA Optical Flow overrides motion only when it clears a strict improvement threshold over native candidates, while **depth always comes from the selected native cell**.
- **Lazy NVOF (`VEYRA_AUX_LAZY_NVOF=1`, default in v2.2.5):** when fresh native guidance covers the frame cleanly (locked/valid MVs without burst fallback and no downstream pass requiring raw optical flow), Veyra **skips executing NVIDIA Optical Flow** for that frame while keeping live HUD and border protection active — saving **~1.5–3.2 ms** of GPU time per frame (73.5–84.6 % overall skip rate, up to 88–89 % during steady gameplay). NVOF wakes up immediately on MV bursts, scene resets, or sync drops, preserving upstream NVOF calibration.
- **Dual-warp HUD contradiction guard & `HudLock` fix:** a per-pixel HUD history accumulator rises (+0.125 per contradiction) only when **both** the selected motion and the nearest coarse-cell geometric motion move > 1.5 px and contradict a stationary pixel, decaying (−0.016/frame) whenever either motion moves ≥ 0.25 px without dual contradiction. Above 0.5 the pixel is treated as an overlay (**zero motion and nearest depth**), preventing stationary third-person character limbs from falsely latching `depth = 0` while preserving true static HUD protection. In v2.2.5, `EnhanceGraph` also disables `HudLock` pre-FG inpainting whenever `hudAllEffects` disables `HudLockCompose` so foreground characters/held items are never smeared on generated frames.
- **MV burst fallback:** when a frame is `FLAG_MV_INVALID`, or fails the PC sanity check (8 or more cells clamped at ±32767, or 1 % of cells beyond 512 px), Veyra keeps the external **depth and FOV**, uses NVOF motion, and keeps NVOF for 10 clean pairs before switching back to native MVs (`mv-fallback … seed=0`). On the NR path, depth in interior areas stays **bilinearly continuous** during the fallback.

**Two consumers.** `AuxGuidance::Input` keeps a separate output set for each consumer:

| Consumer | Motion | Depth convention | Extras |
|---|---|---|---|
| **DLSS Frame Generation** | Native and fused, current-to-previous (`+(prev − curr)`), in working pixels (`mvecScale = +1.0, +1.0`) | Converted to **normal-Z** (`saturate((1000/999.9)·(1 − 0.1·z/near))`, 0.1–1000 m), `minRelativeLinearDepthObjectSeparation = 40.0f` | External FOV feeds `cameraFOV` and projection; CPU 6-DOF rigid background solver (`AuxCameraMotion`, ~0.16 ms median) feeds exact inverse row-major `ClipToPrevClip` / `PrevClipToClip` (safe identity fallback on cuts/resets/heavy occlusion). `motionVectorsDilated` is set only in `raw` mode |
| **DLSSNR Neural Rendering** | Native and NVOF-adapted, colorless fusion path | **Reversed-Z kept as is: `1.0 = near`, `0.0 = far`**, matching Veyra's `DLSSNR.DepthInverted = 1` | HUD → static motion with nearest depth (`1.0`) |

Both consumers share two upload buffers, `upload[parity]`, each with its own fence value (`readThrough[parity]`) and its own descriptor tables. The CPU never overwrites a buffer the GPU is still reading. The render thread only *tries* the mailbox mutex, with a zero timeout, and **never waits on the network**. If a slot is busy, Veyra falls back to its configured optical flow for that frame.

---

## Wired Ethernet Transport (`VGA3` / `VGA2`) & NIC Tuning

### Packet format

Every datagram has a **60-byte header**: the 52-byte `META` block (`!4sBBHIIIQ6HffI`) followed by the 8-byte `PART` block (`!IHH`). All fields are big-endian.

| Offset | Size | Field | Notes |
|---:|---:|---|---|
| 0 | 4 | magic | `VGA3` (default compressed + luma FP + sparse BG), `VGA2` (legacy compressed), `VGA1` (legacy raw) |
| 4 | 1 | version | `3` for `VGA3`, `2` for `VGA2`, `1` for `VGA1` |
| 5 | 1 | flags | `FLAG_CUT = 0x01`, `FLAG_MV_INVALID = 0x02`, `FLAG_HAS_LUMA_FP = 0x04` (`VGA3`), `FLAG_HAS_SPARSE_BG = 0x08` (`VGA3`) |
| 6 | 2 | header length | always `60` |
| 8 | 4 | stream ID | randomized per boot from the TSC |
| 12 | 4 | frame B | current frame number |
| 16 | 4 | frame A | previous frame number (`B − 1`) |
| 20 | 8 | source time | µs on the exporter's monotonic TSC clock, taken at flip |
| 28 | 4 | render W, H | e.g. `1984 × 1116` |
| 32 | 4 | display W, H | **must equal the PC capture size**. Default `2560 × 1440` |
| 36 | 4 | grid W, H | `320 × 180` |
| 40 | 4 | near plane | `float32` metres (`0.05`) |
| 44 | 4 | vertical FOV | `float32` radians, from the game. Falls back to `1.05` |
| 48 | 4 | payload length | total bytes of the encoded payload |
| 52 | 4 | **CRC32** | covers header bytes 0–51 plus the **whole** payload |
| 56 | 2 | chunk index | |
| 58 | 2 | chunk count | |

The payload is split into **1,140-byte chunks**, so a datagram is at most **1,200 bytes**. That is well under a 1,500-byte MTU, so packets are never IP-fragmented.

### `VGA3` & `VGA2` payload encoding

```text
VGA3 payload := be16 section_mask · be16 sparse_count · be32 primary_bytes
                · luma_fp[144]           ; 16×9 uint8 quantized pre-upscale luma fingerprint
                · primary_strips[0..5]   ; 32-row strips, ZigZag-delta per row + LZ4
                · [sparse_bg_block]      ; optional LZ4 block (9 × sparse_count bytes, up to 4,096 cells):
                                         ;   delta-encoded cell index (u16) + bg mvx/mvy/depth + mask

VGA2 payload := strip[0] … strip[5]      ; 180 rows / 32 rows per strip = 5 full strips + one 20-row strip
strip        := be32 raw_len · be32 comp_len · data
                comp_len == 0  → data is raw_len stored bytes
                comp_len  > 0  → data is an LZ4 block that decompresses to raw_len bytes
raw          := six byte planes [mx_lo | mx_hi | my_lo | my_hi | d_lo | d_hi], each rows×320 bytes
                VGA3 uses ZigZag-delta against the previous cell in the row; VGA2 uses XOR-delta
```

The decoded primary cell is 6 bytes, `struct.Struct("<hhH")`:

| Field | Type | Meaning |
|---|---|---|
| `mvx` | `int16` | Motion from B to A in **render pixels × 16** (Q12.4). +X is right |
| `mvy` | `int16` | Same units. +Y is down |
| `depth` | `uint16` | Reversed-Z × 65535. `0` = infinity |

Both `Vga2Decoder.cpp` (embedded in Veyra v2.2.5) and `vga2_decode.c` validate each LZ4 block structurally before calling `LZ4_decompress_safe`, reject zero or out-of-range match offsets, and require that the strips consume the payload exactly.

| Mode (`ps5-mv-udp.txt`) | Wire bytes per frame | At 40 FPS |
|---|---|---|
| `vga3` (**recommended**) | **~57–82 KB** live average (includes `16×9` luma FP & sparse BG) | **~18–26 Mbit/s** |
| `vga2` | **~45–157 KB**, depending on the scene | **~14–50 Mbit/s** |
| `vga1` / `raw320` | 345,600 B (320 × 180 × 6) | ~110.6 Mbit/s |
| `raw160` | 86,400 B (160 × 90 × 6) | ~27.6 Mbit/s |

Sending the full-resolution native `RG16F` + `R32F` buffers would need about 9.4 Gbit/s. Downsampling on the console is what makes gigabit wired Ethernet enough.

### Reassembly and the shared-memory mailbox

| Parameter | Value |
|---|---|
| Socket | UDP `45941`, `SO_RCVBUF = 4 MiB`, exact peer-IP filter |
| Reassembly | Up to 4 frames in flight, **50 ms** deadline. Out-of-order and duplicate chunks are tolerated. Chunks that disagree with each other, or a bad CRC, cause the frame to be rejected |
| Mailbox | `Local\VeyraAuxV1.Frames` (file mapping) and `Local\VeyraAuxV1.Lock` (mutex) |
| Slots | **16** slots, indexed by `frame % 16`. Each slot is a 64-byte `VGM2` entry (with QPC microsecond `receivedUs`) plus 345,600 payload bytes (345,664 B per slot). Legacy `VGM1` entries are rejected |
| Retention | Veyra ignores entries older than **400 ms** (`400,000 µs`), measured from PC publication (`receivedUs`) |
| Producer | Writes the payload, then the entry, under the mutex (5 ms wait) |
| Consumer | Zero-timeout try-lock. Copies only entries that changed, then releases the lock immediately |

### Direct PC ↔ PS5 wiring

Connect the PS5's Ethernet port **directly** to a dedicated NIC on the PC. Wi-Fi and shared switches add jitter and packet loss.

**Option A: Windows Internet Connection Sharing (ICS).** Share the PC's internet adapter *to* the NIC that is cabled to the PS5. Windows gives that NIC `192.168.137.1/24`. On the PS5, set a manual IP address so the address does not change:

| Device | IP | Mask | Gateway / DNS |
|---|---|---|---|
| PC (ICS NIC) | `192.168.137.1` | `255.255.255.0` | n/a |
| PS5 | `192.168.137.220` | `255.255.255.0` | `192.168.137.1` |

**Option B: an isolated static subnet.** Give both ends static addresses on the same `/24` with no gateway. The addresses above are examples. Any private subnet works if `ps5-mv-udp.txt`, `-PeerIp` and the firewall rule all agree.

Allow the stream through Windows Firewall:

```powershell
New-NetFirewallRule -DisplayName 'ps5-pc-mvfg VGA2' -Direction Inbound -Protocol UDP `
  -LocalPort 45941 -RemoteAddress 192.168.137.220 -Action Allow
```

Point the exporter at the PC. The file is read again every second, so changes apply live, and deleting the file stops the stream:

```text
# /data/ps5-mv-udp.txt  —  <pc-ipv4> <port> [vga58|vga56|vga5|vga4|vga3|vga2|vga1|raw160] [display_w display_h]
192.168.137.1 45941 vga58
```

For a VGA5.8 build on **both ends**, change the mode to `vga58`. This keeps the 16,384-cell limit and 800 Mbps pacing. When all non-sky mixed cells fit, the exporter reserves their slots and ranks sky-backed cells for the remainder. The UDP startup log shows `vga58=1` when this mode is active. The cumulative `sky_trunc` counter reports such truncations. The difference `sparse_trunc - sky_trunc` counts frames that required the original combined ranking.

Keep `vga56` for older PCs. It keeps VGA5.7 combined ranking and byte-identical output even when truncated. FrameExt byte 5 stays zero. Older receivers reject the sky-only flag on truncated `vga58` frames. On the new PC build, FG silhouette protection defaults to on in either mode. Set `VEYRA_AUX_RIM_DILATE=0` before launching Veyra to disable it for comparison.

`display_w display_h` defaults to `2560 1440`. It **must equal the capture resolution Veyra sees**. If it does not, Veyra logs `mailbox capture extent mismatch` and ignores the guidance.

### Verified NIC pitfall: Realtek EEE and Green Ethernet

On the reference PC, a **Realtek PCIe 2.5GbE/5GbE** controller with power saving at driver defaults produced about **1.8 % hardware `ReceivedPacketErrors`** and showed up as `expired` (incomplete) UDP frames in the bridge. The OS reported **zero** UDP socket errors, so the loss was invisible above the NIC. The cause was **Energy-Efficient Ethernet (`*EEE`) and Green Ethernet** dropping packets during link power-state transitions under the bursty 40 Hz traffic.

Fix (elevated PowerShell; replace the adapter name with your PS5-facing NIC):

```powershell
$nic = 'Ethernet 2'
Get-NetAdapterAdvancedProperty -Name $nic | Format-Table DisplayName, RegistryKeyword, RegistryValue
Set-NetAdapterAdvancedProperty -Name $nic -RegistryKeyword '*EEE'                -RegistryValue 0
Set-NetAdapterAdvancedProperty -Name $nic -RegistryKeyword 'EnableGreenEthernet' -RegistryValue 0
Set-NetAdapterAdvancedProperty -Name $nic -RegistryKeyword '*ReceiveBuffers'     -RegistryValue 4096

# Verify: hardware error counters should stay at 0 during play
Get-NetAdapterStatistics -Name $nic | Format-List ReceivedUnicastPackets, ReceivedPacketErrors, ReceivedDiscardedPackets
```

**Result:** hardware receive errors dropped to **0 across 3.16 M+ packets**. Delivery reached **99.99 %+**, with **0–1 expired frames over 20+ minutes**. Keyword names differ between driver versions, so check the `Get-NetAdapterAdvancedProperty` listing first.

---

## End-to-End Latency & Live Benchmarks

### Reference testbed

| Segment | Configuration |
|---|---|
| Console | **PS5 Slim**. GTA VI at **40 FPS** (VI-Patch), native **1984 × 1116** internal resolution, **120 Hz HDR** output |
| Capture | **Elgato 4K Pro** at **2560 × 1440 @ 120 Hz**, native **P010 HDR10 PQ**, `hardwareTonemap=0` |
| Guidance link | Direct wired Ethernet, `VGA3` (or `VGA2`) on UDP `45941` |
| PC | **NVIDIA RTX 4090**. Output **3840 × 2160 @ 240 Hz**, VRR, HDR10 |

### Per-stage timing

| Stage | Measured | Notes |
|---|---:|---|
| Capture-to-UDP physical lead (`learnedLeadMs`) | **30–35 ms** | About 1.2–1.5 source frames at 40 FPS. The HDMI path arrives later than the Ethernet path, so the guidance is already waiting in the mailbox. See the note below |
| Capture callback + CPU luma thumbnail | **0.55–0.97 ms** | The luma downsample alone is **0.14 ms median / 0.19 ms P95** |
| Native C17 `vga2_decode.dll` UDP decode | **0.13–0.23 ms** | Per frame, LZ4 plus XOR-delta |
| RTX Video Super Resolution (`1440p → 4K` / `6K → 4K`) | **2.5–3.8 ms** | |
| NVIDIA Optical Flow (hybrid guard) | **1.0–2.0 ms** | |
| DLSSNR Neural Rendering | **3.4–4.0 ms** at 1440p · **6.5–7.2 ms** at 4K | NR internal resolution `2560 × 1440` vs `3840 × 2160` |
| DLSS 3× Frame Generation (`40 → 120 FPS`) | **3.1–3.8 ms** | |
| **Total GPU ready, P95** | **9.7–10.1 ms** (1440p NR) · **13.0–13.6 ms** (6K→4K SR + 4K NR) | Both presets hold 3× within the 40 FPS **25.0 ms** budget on RTX 4090 (`fgReduced=0`) |

> [!NOTE]
> **Why `learnedLeadMs` and not DirectShow's `capture-driver-age`.** DirectShow sample times count from the capture graph's reference-clock start, so `capture-driver-age` includes an arbitrary offset from when the stream started. It is **not** the time from display to capture. `learnedLeadMs` is measured directly: the PC's tick when a captured picture arrives, minus the PC's tick when its matched PS5 frame was published to the mailbox. Both readings use the same clock and the same machine.

### Display scanout: fullscreen vs. windowed

| Presentation | `presentToScanoutP50` |
|---|---:|
| Windowed (DWM-composed) | **9–12 ms** |
| **Fullscreen** (press **`F`**) | **0.4–0.7 ms** |

Always play in fullscreen. Composition by the desktop window manager (DWM) adds a full refresh or more of queueing.

### Live gameplay stability (Veyra v2.2.5 + `VGA3` · 99-minute continuous run, SR + NR + 3× FG)

| Metric | Result |
|---|---|
| Session duration & `[ERROR]` count | **99 minutes** (`21:48` → `23:27`), **`0` errors** |
| PS5 `VGA3` export | **256,920 frames** at 40.0 FPS · **81.7 KB** avg/frame (~57 KB in lighter scenes) · encode **901 µs** / send **755 µs** · `udp_err=0`, `q_drops=0` |
| PC embedded C++ UDP | **12,681,362 packets / 167,150 frames** · `badCrc=0`, `droppedFragments=0`, `decodeErrors=0`, `overflow=0` |
| Visual & temporal sync | `fpHits=20,451` (Rank-ZNCC median **0.927**, peak **0.992**); `aux-sync` verification hit rate **91.9%** (`32,085 / 34,913`) |
| Lazy NVOF skip rate | **140,797 frames skipped** (**73.5%** overall, **88–89%** during steady play) |
| Generated frames presented | **325,471** generated + **181,397** real (`343,089 / 343,114` valid, `invalid=0`); 6-DOF camera fit error **0.0705 px** |
| Fullscreen 40 → 120 pacing (with full-screen 4K experimental dynamic HUD lock disabled) | **`gpuReadyP95Ms = 13.54 ms`**, **`fgReduced = 0`**, **`presentSubmitFps = 120.00`**, DXGI scanout **120.0 FPS** / **1% Low 115–118 FPS** |

*(Earlier 9-minute v2.2.4 + `VGA2` run: 0 errors / 0 capture glitches across 529 s, 76.3% `LOCKED+COAST`, 26,525 generated frames at 116–120 FPS, 99.99%+ UDP delivery.)*

---

## Configuration Guide

### PS5 side

**1. VI-Patch.** Enable the 40 FPS / 120 Hz mode in `vipatch.txt`:

```ini
60 FPS=0
40 FPS=1
120 Hz=1
```

> [!NOTE]
> Setting `No Motion Blur=1` did **not** remove the roughly **2.3 % of frames with PS5 MV bursts**. These frames are flagged `FLAG_MV_INVALID` on the console and handled on the PC by the depth-preserving NVOF fallback (`mvFallback`, `seed=0`). No game setting is needed for them.

**2. Stream target.** Create `/data/ps5-mv-udp.txt` as shown [above](#direct-pc--ps5-wiring).

**3. Payloads.** Build them as described [below](#a-ps5-exporter-against-swordpdfps5-mvfg). Then use one of these:

| Payload | Use |
|---|---|
| `ps5-mvexport.elf` | **Manual.** Send it to your ELF loader. It waits up to 120 s for GTA VI (`PPSA38500`) to launch, waits past VI-Patch's 40 FPS marker, applies its patches (GPU memory −1 GiB across 10 sites, 1984 × 1116 internal resolution), waits for the upscaler to initialize and the world to settle, then injects. If the game is already running, it attaches directly |
| `ps5-mvexport-auto.elf` | **Resident auto-launcher.** Copy `ps5-mvexport.elf` to `/data/ps5-lsfg/ps5-mvexport.elf` and run the launcher once. On every fresh game launch it sends the payload to the local ELF loader (`127.0.0.1:9021`) and watches its health. **v2.1.1:** Rest Mode suspension-safe (`SSTOP`/`P_STOPPED` pause + 5 s resume settle, title-ID liveness check immune to `ki_start` boottime drift after wake) |

**One-shot crash guard (auto-launcher) & rain-particle `MV_INVALID` hardening (`v2.1.1`).** Before each injection the launcher creates `/data/ps5-mvexport-guard` and removes it once the exporter reports healthy progress; if the game exits before that point, the **next launch is skipped once** ("MVExport skipped once"). In `v2.1.1`, `ps5-mvexport.elf` also raises the whole-frame `FLAG_MV_INVALID` threshold (`bad_thresh`) from `0.028%` (`36` cells) to **`0.5%` (`648` cells at `480 × 270`)**, preventing sparse near-camera rain streaks (which are already zeroed per-cell inside `mvexport.comp`) from repeatedly forcing the PC into NVOF fallback (`burst_thresh` remains `1.0%` / `1,296` cells).

| Control file | Effect |
|---|---|
| `/data/ps5-mv-udp.txt` | Turns UDP streaming on or off and selects the mode (`vga58` **recommended in v2.1.0** for VGA5.8 peers / `vga56` for pre-VGA5.8 PCs / `vga5` / `vga4` / `vga3` / `vga2` / `vga1` / `raw160`). Re-read every second |
| `/data/ps5-mv-antilag` | **v1.1.0 (default off):** creates/writes `1` to enable PS5 analytical pre-input pacer (`Anti-Lag v3`, adapted from upstream `Swordpdf/ps5-mvfg@13e23e11`); write `0`/`off` or remove to disable live without restarting the game |
| `/data/ps5-mv-uidesc.txt` | **v1.1.0 (optional):** manual 8-word hex `T#` override for GTA VI's `3840 × 2160 RGBA8` UI layer (automatic built-in profile selects Base PS5 1116p / 1440p or PS5 Pro by direct memory size `13,056 MiB` threshold + render height, with `>50%` non-zero / `>2 s` auto-disarm guard) |
| `/data/ps5-mv-capture` | Saves 5 diagnostic `MVEX` snapshots (`/data/ps5-mvexport-NN-<seq>.bin`) |
| `/data/ps5-mvexport-stop` | Removes all hooks cleanly (SetFlip, upscaler, pad GOT) and exits the exporter |
| `/data/ps5-mvexport-auto-stop` | Stops and disarms the resident launcher |
| `/data/ps5-mvexport-noauto` | Pauses automatic injection |

Logs are written to `/data/ps5-framegen-logs/`: `ps5-mvexport.txt`, `ps5-mvexport-loader.txt` and `ps5-mvexport-auto.txt`.

### Capture card (Elgato 4K Pro)

- Capture at **`2560 × 1440 @ 120 Hz`**, native **`P010` HDR10 PQ**, with **`hardwareTonemap=0`**. The 16 × 16 SSE2 thumbnail fast path expects exactly this size.
- Set the PS5 to output **1440p**, so the card does not scale internally.

> [!WARNING]
> **Known Elgato 4K Pro P010 DMA desync.** Under some input conditions the card's P010 DMA gets out of step with frame boundaries or row stride. **Symptoms:** a green 2 × 2 split image, magenta colour wrapping, and Veyra's `content-dedup` reporting **80 fps instead of 40** (`kept=80 / repeats=40`), because torn frames are counted as new pictures.
> **Verified mitigations (apply all three):**
> 1. Match the **PS5 output resolution to 1440p**, so the card does not scale internally.
> 2. **Turn off VRR on the PS5.**
> 3. In Elgato Studio / 4K Capture Utility, set **`Input EDID Mode = Internal (1440p)`**.

### Veyra (PC)

**Environment variables.** `scripts/Launch-Veyra-PS5-Aux.ps1` sets these for you.

| Variable | Values | Effect |
|---|---|---|
| `VEYRA_AUX_GUIDANCE` | `1` | Master switch. Without it, the patched Veyra behaves exactly like upstream |
| `VEYRA_AUX_UDP_BIND` / `VEYRA_AUX_UDP_PEER` | `<ip>:<port>` / `<ps5-ip>` | **v2.2.5 embedded C++ UDP receiver.** When set (e.g. `0.0.0.0:45941` and `192.168.137.220`), Veyra receives and decodes `VGA5`/`VGA4`/`VGA3`/`VGA2`/`VGA1` directly in-process with no Python bridge |
| `VEYRA_AUX_UI_MASK` | `1` (default) / `0` | **v1.1.0:** enables native PS5 `960 × 540 @ 2 bpp` exact UI masks carried in `VGA4` frames (locks strong/opaque UI `class >= 2` on frame 1 with `hudHistory = 0.625` bridge while preserving v1.0.0 heuristic fallback on scene/translucent/system overlays; `0` forces bypass for A/B comparison) |
| `VEYRA_AUX_MODE` | **`hybrid`** (default), `native`, `raw` | `hybrid`: native, NVOF and static candidates at edges. `native`: native and static candidates only. `raw`: nearest-cell unpack, no fusion. Any unrecognized value defaults to `hybrid` |
| `VEYRA_AUX_NR` | `1` (default) / `0` | Routes guidance to DLSSNR. `0` keeps it for FG only (`-DisableNrGuidance`) |
| `VEYRA_AUX_LAZY_NVOF` | `1` (default) / `0` | **v2.2.5:** skips NVIDIA Optical Flow on frames cleanly covered by native guidance (`0` forces NVOF every frame) |
| `VEYRA_AUX_LUMA_SYNC` | `1` (default) / `0` | **v2.2.5:** enables `VGA3` `16 × 9` Rank-ZNCC visual fingerprint sync (`0` uses motion-warp sync only) |
| `VEYRA_AUX_CAMERA_FUSE` / `VEYRA_AUX_SPARSE_BG` | `1` (default) / `0` | **v2.2.5:** toggles analytic 6-DOF rigid-background edge fusion and `VGA3` sparse second-layer background fusion |
| `VEYRA_AUX_DUMP` | *(unset by default)* / `<path>` | Optional diagnostic paired dump (capture QPC timestamps, `160 × 90` thumbnails, and mailbox snapshots; capped at 2,400 frames / 768 MiB; zero overhead when unset). Replay offline via `veyra_guidance_tests.exe --replay <path>` |
| `VEYRA_DLSSG_CAMERA_MATRICES` | `1` (default) / `0` | Optional A/B toggle for CPU 6-DOF `ClipToPrevClip` / `PrevClipToClip` matrices (`0` forces identity matrices). Additional debug overrides: `VEYRA_DLSSG_MVEC_LEGACY=1`, `VEYRA_DLSSG_DEPTH_SEP=<float>`, `VEYRA_DISABLE_CAPTURE_CORRUPTION_GATE=1` |

**In the Veyra UI:** select the Elgato capture source in **P010**, turn on **automatic content dedup**, set the frame-generation motion source to **Optical Flow** (or **Auto** where it applies), choose **DLSS FG 3×**, and turn on **DLSSNR**. External guidance only attaches when FG and NR are using flow-based motion. When it attaches, Veyra logs `aux-guidance ready for P010/NV12 capture pairs fg=… nr=…`.

> [!TIP]
> **Veyra v2.2.5 HUD protection settings for lowest GPU cost:** Keep manual boxed HUD protection (e.g. for the minimap) if desired, and leave **Auto HUD Lock**, **Dynamic HUD Protection**, **Subtitle Anti-Smear**, and **Exclude All Effects** turned **off**. Enabling the full-screen 4K dynamic HUD detector adds ~3–5 ms of hidden GPU time on top of SR + NR + 3× FG and can trigger protective `3× → 2×` step-downs on busy scenes.

**Recommended `qml-preferences.v1.json` tweaks** (in Veyra's data directory; edit while Veyra is closed):

```json
{
  "edgeAegis": false,
  "fgBorderGuard": false,
  "presentation": { "vrr": true }
}
```

> [!TIP]
> **v2.0.0 (`VGA5`) Edge Aegis & BorderGuard tuning:** With native PS5 motion vectors + 4×4 hardware depth masks locked, turning **`edgeAegis` off** saves ~165 MiB VRAM and cuts fallback `gpuFlowP95Ms` from ~1.14 ms to ~0.03 ms (`gpuReadyP95Ms` drops ~1.3 ms) with no visible silhouette loss. Keep `fgBorderGuard` off for the cleanest normal play, or turn it on if you frequently do extreme >200 px/frame whip-pans (v2.0.0 extends `BorderGuard` fast-pan reach to **384 px** horizontally / **240 px** vertically).

Then press **`F`** for fullscreen (see [scanout latency](#display-scanout-fullscreen-vs-windowed)).

**Verified RTX 4090 presets**

| | **A: 1440p NR sweet spot** | **B: 6K → 4K SR + 4K NR (high quality)** |
|---|---|---|
| Super resolution | RTX VSR `1440p → 4K` | RTX VSR `6K → 4K` |
| DLSSNR internal resolution | `2560 × 1440` (3.4–4.0 ms) | `3840 × 2160` (6.5–7.2 ms) |
| Frame generation | DLSS 3× (`40 → 120`) | DLSS 3× (`40 → 120`), `fgReduced=0` |
| GPU ready, P95 | **9.7–10.1 ms** | **13.0–13.6 ms** |
| Headroom vs 25.0 ms budget | Large. No step-down observed | Comfortable on RTX 4090 |
| Choose when | You want the most headroom and the lowest GPU time | You want maximum image quality on an RTX 4090 |

---

## Repository Layout, Build & Installation

```text
ps5-pc-mvfg/
├── LICENSE                           GPL-3.0 text (project licensed GPL-3.0-or-later)
├── THIRD_PARTY_NOTICES.md            upstream attribution and bundled components
├── README.md · README.zh-CN.md
├── docs/images/                      native PS5 buffer visualizations (01–03)
├── ps5-mvexport/                     ── PS5 side ──
│   ├── mvexport_mod.cpp              in-game module: hooks, ring, Anti-Lag v3, VGA4/VGA3/VGA2 encoder, telemetry
│   ├── antilag_mv.h                  analytical pre-input pacer (Anti-Lag v3, VideoOut flip grid, dual-branch guard)
│   ├── mvexport.comp                 Vulkan compute: 320×180 closest-depth + farthest-bg + bad-vector scan
│   ├── mvexport_ui.comp              Vulkan compute: 3840×2160 UI layer → 960×540 @ 2 bpp exact UI mask
│   ├── mvexport_ui.h                 console/profile UI target selector, GPU-read protection walk & auto-disarm
│   ├── vga3_codec.h                  VGA4/VGA3 ZigZag-delta + 16×9 luma FP + sparse BG + LZ4 UI mask encoder
│   ├── test_vga3_codec.cpp           host unit test for VGA4/VGA3 codec
│   ├── test_antilag_mv.cpp           host simulation & UBSan test for Anti-Lag v3 pacer
│   ├── mvexport_loader.c             cold-boot / hot-attach loader and game patches
│   ├── ps5-mvexport-auto.c           resident auto-launcher with one-shot crash guard
│   ├── build_mvexport.sh             → ps5-mvexport.elf (built against Swordpdf/ps5-mvfg)
│   ├── build_mvexport_auto.sh        → ps5-mvexport-auto.elf
│   └── lz4.c · lz4.h                 LZ4 (BSD-2-Clause, Yann Collet)
├── pc-bridge/                        ── Standalone PC transport (legacy/debug) & probes ──
│   ├── bridge.py                     UDP receive → reassemble → VGA3/VGA2 decode → mailbox
│   ├── vga2_decode.c                 native C17 VGA2 strip decoder/encoder
│   ├── build_vga2_dll.ps1            → vga2_decode.dll
│   ├── test_bridge.py                Python unittest suite
│   ├── bench.py · demo.py            loopback benchmark and owned-scene WARP demo
│   ├── owned_capture.cpp             owned D3D11 test renderer
│   ├── pc_check.cpp · fsr_check.h    D3D12 guidance probe and optional FSR midpoint test
│   └── Build-Probes.ps1 · Fetch-Fsr.ps1
├── veyra-patch/                      ── Veyra-NRVideo patches (v2.2.5 primary + v2.2.4 / v2.2.3) ──
│   ├── veyra-v2.2.5-aux-guidance.patch   combined diff against Likely7/Veyra-NRVideo v2.2.5 (4be50a1)
│   ├── patches-v225/0001…0043-*.patch    the v2.2.5 change as a 43-commit `git am` series (recommended)
│   ├── veyra-v2.2.4-aux-guidance.patch   previous combined diff against v2.2.4 (d4f731f)
│   ├── patches-v224/0001…0015-*.patch    previous v2.2.4 `git am` series
│   ├── veyra-v2.2.3-aux-guidance.patch   legacy combined diff against v2.2.3 (a5934c8)
│   ├── patches/0001…0010-*.patch         legacy v2.2.3 `git am` series
│   ├── build-aux.ps1                      MSVC + CMake + Ninja build and v2.2.5 runtime staging
│   ├── include/veyra/pipeline/AuxGuidance.h       ┐
│   ├── include/veyra/pipeline/AuxCameraMotion.h   │
│   ├── include/veyra/pipeline/AuxUdpReceiver.h    │
│   ├── include/veyra/source/CaptureCorruptionGuard.h │
│   ├── src/pipeline/AuxGuidance.cpp               │ reference copies of the key v2.2.5 sources
│   ├── src/pipeline/AuxCameraMotion.cpp           │ (identical to the patched tree)
│   ├── src/pipeline/AuxFuse.h                     │
│   ├── src/pipeline/AuxLumaFingerprint.h          │
│   ├── src/pipeline/AuxUdpReceiver.cpp            │
│   ├── src/pipeline/aux_codec/Vga2Decoder.{h,cpp} │
│   ├── tests/integration/GuidanceProviderTests.cpp│
│   ├── tests/integration/AuxUdpTests.cpp          │
│   ├── tests/integration/Aux*.h                   │
│   ├── tests/unit/CaptureCorruptionTests.cpp      │
│   └── tests/unit/DlssgCameraMotionTests.cpp      ┘
└── scripts/
    └── Launch-Veyra-PS5-Aux.ps1      launches patched Veyra with embedded UDP (or `-LegacyBridge`)
```

### (a) PS5 exporter, against `Swordpdf/ps5-mvfg`

The exporter's C sources include `../ps5-mvfg/native/...`, so check out ps5-mvfg **inside this repository's root**. Prepare its toolchain as described in the upstream `BUILD.md` (`toolchain/setup.sh` and the `PS5SX2` checkout that `toolchain/env.sh` requires). The scripts run under Linux or an MSYS2 **CLANG64** shell, and need `glslangValidator` and `python3`.

```bash
cd ps5-pc-mvfg
git clone https://github.com/Swordpdf/ps5-mvfg.git ps5-mvfg
(cd ps5-mvfg && ./toolchain/setup.sh)            # then follow ps5-mvfg/BUILD.md for PS5SX2

bash ps5-mvexport/build_mvexport.sh              # → ps5-mvexport/ps5-mvexport.elf
bash ps5-mvexport/build_mvexport_auto.sh         # → ps5-mvexport/ps5-mvexport-auto.elf (+ sha256)
```

`build_mvexport.sh` does the following:

1. Compiles `mvexport.comp` to SPIR-V (`glslangValidator -V --target-env vulkan1.1`) and embeds it as `mvexport_spv.h`.
2. Compiles the module, `lz4.c` and the ps5-mvfg runtime with the `prospero-clang18` wrapper (`-march=znver2`).
3. Links against the prebuilt `ps5vk` archives (`ps5-native-tool link`).
4. Embeds the result into the loader, built with `prospero-clang` from `ps5-payload-sdk`.

Set `PS5_MVFG_DIR` to use the toolchain from a different checkout. Validated against ps5-mvfg `ef0ed74` (v0.9 TEST, built from main `fe64b09`).

### (b) PC bridge and the native decoder

Requires Python 3.10+ (standard library only) and a **MinGW-target clang**, such as LLVM-MinGW or MSYS2 CLANG64. The script uses `-static` and `-Wl,--exclude-all-symbols`.

```powershell
cd pc-bridge
.\build_vga2_dll.ps1                                   # or: -ClangPath C:\llvm-mingw\bin\clang.exe
python -m unittest -v test_bridge                       # protocol, reassembly, mailbox (and VGA2 parity)
python -B .\bridge.py receive --bind 0.0.0.0 --peer 192.168.137.220 --port 45941
```

`bridge.py` loads `vga2_decode.dll` from its own folder. If the DLL is not there, it uses the pure-Python decoder, which is correct but slower. The periodic stats line shows `decoder=native-dll` when the DLL is in use.

### (c) Patching and building Veyra-NRVideo

**Recommended: Veyra v2.2.5 (`4be50a1`, adds embedded lock-free C++ UDP receiver + `VGA3`/`VGA2` codec, Rank-ZNCC `16 × 9` visual fingerprint sync, Lazy NVOF with HUD/border protection, analytic rigid-background & sparse-background dual-layer edge fusion with `AuxClean` 3 × 3 discrete-pair despeckling and dual-warp HUD guard, streaming row-order SIMD luma thumbnails, DXGI scanout telemetry logging, and a fix for upstream `HudLock` pre-FG inpainting when `hudAllEffects` is enabled):**

```bash
git clone https://github.com/Likely7/Veyra-NRVideo.git
cd Veyra-NRVideo
git checkout -b ps5-aux-v225 v2.2.5

# Either: the 29-commit series (Git Bash)
git am ../ps5-pc-mvfg/veyra-patch/patches-v225/*.patch
# or: the single combined diff
git apply ../ps5-pc-mvfg/veyra-patch/veyra-v2.2.5-aux-guidance.patch
```

*(Previous patch series for v2.2.4 `d4f731f` under `veyra-patch/patches-v224/` and legacy v2.2.3 `a5934c8` under `veyra-patch/patches/` are also retained.)*

The patch adds `build-aux.ps1` to the Veyra root. It builds with **MSVC 2022 (toolset 14.44) + Windows SDK 10.0.26100 + CMake + Ninja**, from Visual Studio 2022 Build Tools. It enables DLSS SR/FG, DLSSNR and NVOF, and turns off unrelated streaming sources.

```powershell
# From the patched Veyra-NRVideo root (v2.2.5 portable uses root Veyra.exe + app\veyra_qml_ui.exe)
.\build-aux.ps1 -DepsRoot ..\veyra-deps -OfficialRoot ..\veyra-official-v2.2.5 -RuntimeDir ..\veyra-aux-runtime-v225 -Stage
```

<details>
<summary><b>Build inputs expected under <code>-DepsRoot</code></b></summary>

The script checks that each of these exists before it configures: Qt `6.8.3\msvc2022_64`, an FFmpeg dev prefix with `avfilter`, OpenSSL, the NVIDIA DLSS SDK (`nvsdk_ngx_s.lib`), NVIDIA Optical Flow SDK `5.0.7`, FidelityFX SDK `2.4.0`, `nv-codec-headers-13.0`, CUDA driver headers, XeSS `3.0.2`, AMF SDK `1.5.3`, vcpkg `libass` (`x64-windows-static`) and ONNX Runtime with DirectML. These are **not** in this repository.

`-Stage` copies the runtime from an **official** `Veyra-2.2.5-NVIDIA-win64-portable` release (or `v2.2.4` / `v2.2.3` on older patches) that you extract under `-OfficialRoot` (from the official releases page, checked against `SHA256SUMS.txt`). Staging verifies the bundled FFmpeg and vendor runtime manifests against the release's own SHA-256 manifest. Key targets built include `veyra_qml_ui`, `veyra_guidance_tests`, `veyra_aux_udp_tests`, `veyra_dlssg_camera_tests`, `veyra_capture_corruption_tests`, `veyra_live_timing_tests`, `veyra_repair_fg_tests`, `veyra_runtime_probe`, `veyra_dlssg_unlock_probe`, `veyra_fg_harness`, `veyra_fsr_upscale_probe`, and `veyra_frame_analyzer`.

</details>

### (d) Launch

```powershell
.\scripts\Launch-Veyra-PS5-Aux.ps1 -RuntimeDir ..\veyra-aux-runtime-v225 -PeerIp 192.168.137.220
```

| Parameter | Default | Meaning |
|---|---|---|
| `-RuntimeDir` | `$env:VEYRA_RUNTIME_DIR` | Portable runtime folder containing `Veyra.exe` (v2.2.5 / v2.2.4) or `veyra_qml_ui.exe` (v2.2.3) |
| `-BindIp` / `-Port` | `0.0.0.0` / `45941` | UDP listen endpoint (`VEYRA_AUX_UDP_BIND` in v2.2.5, or `bridge.py` bind with `-LegacyBridge`) |
| `-PeerIp` | `192.168.137.220` | The PS5's exact address (`VEYRA_AUX_UDP_PEER`). Datagrams from any other address are dropped |
| `-AuxMode` | `hybrid` | Sets `VEYRA_AUX_MODE`. See the [values table](#veyra-pc) |
| `-DisableNrGuidance` | off | Sets `VEYRA_AUX_NR=0` |
| `-LegacyBridge` | off | Uses the external Python `pc-bridge/bridge.py` + shared-memory mailbox instead of v2.2.5's embedded C++ UDP receiver (also used for v2.2.4 / v2.2.3 runtimes) |
| `-BridgeDir` / `-LogDir` | `pc-bridge/` / `logs/` | Only used with `-LegacyBridge` (`bridge.py`, optional `vga2_decode.dll`, and bridge logs) |

By default on **v2.2.5**, the launcher stops any stale `bridge.py receive` process occupying the same UDP port and launches Veyra with `VEYRA_AUX_UDP_BIND` / `VEYRA_AUX_UDP_PEER` so UDP ingestion runs entirely inside Veyra. With `-LegacyBridge` (or `VEYRA_AUX_LEGACY_BRIDGE=1`), it restarts stale `bridge.py` receivers and reuses current ones. **Start order does not matter** in either mode.

<details>
<summary><b>Troubleshooting from logs</b></summary>

| Log line | Meaning and fix |
|---|---|
| bridge: `expired=` keeps rising | Datagrams are being lost on the wire. Apply the [NIC fix](#verified-nic-pitfall-realtek-eee-and-green-ethernet) and check `Get-NetAdapterStatistics` |
| bridge: `rejected=` rising | The peer IP is wrong, the CRC failed, or the stream is from an incompatible build |
| bridge: `decoder=python` | `vga2_decode.dll` is not next to `bridge.py` |
| Veyra: `mailbox capture extent mismatch … wire=WxH capture=WxH` | The `display_w display_h` in `ps5-mv-udp.txt` does not match the capture size |
| Veyra: `mailbox map failed … requiredSlots=16` | An old bridge still holds a smaller mapping. Restart the bridge and Veyra |
| Veyra: `auxiliary textures unavailable; using configured optical flow` | Guidance could not initialize. Veyra continues with NVOF only |
| Veyra: `aux-sync state=SEARCH` on a static screen | Expected behaviour. It re-locks on camera motion (see [limitations](#known-limitations--honest-caveats)) |

</details>

---

## Development Tools, Verification & Test Suite

**Tools used to build and verify this project:**

| Tool | Used for |
|---|---|
| `glslangValidator` | `mvexport.comp` → SPIR-V (Vulkan 1.1) |
| `prospero-clang` (ps5-payload-sdk) and the `prospero-clang18` wrapper, `ld.lld`, `llvm-objcopy`, `ps5-native-tool` | PS5 loader, auto-launcher and in-game module (ps5-mvfg toolchain) |
| Clang, MinGW target, `-std=c17` | `vga2_decode.dll` |
| MSVC 2022 + Windows SDK + CMake + Ninja | Patched Veyra-NRVideo and `veyra_guidance_tests` |
| Python 3 `unittest` | `test_bridge.py`, plus SPIR-V header generation |
| PowerShell | Build, staging, NIC tuning and launch scripts |

**Verification results**

| Suite | Scope | Result |
|---|---|---|
| `GuidanceProviderTests` (`veyra_guidance_tests`) | Marker decoding, luma thumbnail (row-order SIMD fast and generic paths, NV12/P010, flipped strides), `VGM2` QPC timing & `VGM1` rejection, sync state machine (Rank-ZNCC visual fingerprint sync + competing-score / still-scene guards, lock, coast, static/post-cut lead-prior, `±12 ms` warm-`SEARCH` tie-break, tight-phase 7.5 ms UDP arrival wait, 3-win `lag` hysteresis, learned lead, absent-frame tolerance), paired dump + `--replay`, raw/native/hybrid/sparse-BG/analytic-camera fusion, `VGA4` UI mask, `VGA5` 4×4 depth mask + `VGA5.4` TAA jitter alignment + `VGA5.5–5.7` sparse colour-hint & fast-pan regressions, `AuxClean` 3×3 discrete-pair despeckle, camera-fit lifecycle, NR reversed-Z vs FG normal-Z, HUD latch, MV-burst depth preservation | **340 / 340** on RTX 4090 (v2.2.5 / VGA5.7.2) |
| `AuxUdpTests` (`veyra_aux_udp_tests`) | Embedded C++ UDP receiver (`AuxUdpReceiver`) and `Vga2Decoder` (`VGA3`/`VGA2`/`VGA1` strip decoding, ZigZag/XOR deltas, `16×9` luma fingerprint, sparse background unpacking, peer filtering, CRC/fragment corruption, reorder, lock-free ring handoff) | **8 / 8 PASS** on RTX 4090 (v2.2.5) |
| `RepairFgTests` (`sr3-aux-protected-vga3`) | Simultaneous SR (`1080p→4K`) + DLSSNR + DLSS-G 3× end-to-end RTX 4090 live-GPU readback with VGA3 auxiliary guidance and frame-pool lease protection | **PASS** (`sr=12 nr=12 generated=20/20`) |
| `test_vga3_codec.cpp` | Host unit tests for PS5 `VGA3` ZigZag-delta encoding, `16×9` luma fingerprint quantization, sparse background selection & capacity bounds | **PASS** |
| `DlssgCameraMotionTests` (`veyra_dlssg_camera_tests`) | 6-DOF rigid background camera solver, multi-hypothesis consensus & strict >50% majority gate, PTX row-major `ClipToPrevClip` / `PrevClipToClip` reprojection parity, 216-case mixed-depth / occlusion / noise stress matrix (0 false accepts), cut/reset/degenerate fallback | **272 / 272** |
| `CaptureCorruptionTests` (`veyra_capture_corruption_tests`) | P010 wrap-seam, odd-byte-shift chroma noise, out-of-gamut neon-green zeroed/dark-luma UV planes, static-phase baseline tracking, pause-on-reconfigure & BT.709/BT.2020 false-positive guards | **87 / 87** |
| `pc_check.cpp` | Same `Input`, marker decoder, shaders and textures as the Veyra patch, over real loopback UDP and D3D12 WARP | **15 / 15** capture decisions (first frame, reorder, duplicate, loss, bad CRC, corrupt marker, expiry, session, size, GPU slot busy, cut and recovery) and **3** GPU readback pairs, each checked at 4 pixel positions |
| `fsr_check.h` | Real FSR 3.1.6 provider fed with guidance received over UDP, RGB10/PQ input | **11** dispatches, **9 / 9** PQ midpoint comparisons hit the midpoint between neighbouring frames |
| `test_bridge.py` | 60-byte framing, CRC, reorder, duplicate and conflicting fragments, 50 ms / 4-frame reassembly budget, 16-slot wraparound, 400 ms retention, VGA2 native vs Python parity | Python `unittest` |

> [!NOTE]
> The probe tools (`pc_check.cpp`, `fsr_check.h`, `owned_capture.cpp`, `Build-Probes.ps1`, `Fetch-Fsr.ps1`) are also added by the patch under `tools/aux_guidance/` in the Veyra tree. `Build-Probes.ps1` finds the Veyra sources relative to its own location, so run it from there.

---

## Known Limitations & Honest Caveats

- **Requires a jailbroken PS5** and **hook offsets specific to the game and firmware.** The addresses in `mvexport_mod.cpp`, `mvexport_loader.c` and `ps5-mvexport-auto.c` are currently validated **only on GTA VI (`PPSA38500`) at 40 FPS / 120 Hz HDR.** Other titles or builds need new offsets.
- **Clean-HDMI sync depends on motion.** On fully static screens and menus, nothing in the picture tells the frames apart, so sync drops to `SEARCH` (or `COAST`s). It re-locks within a few frames of camera motion. Veyra falls back to its configured optical flow in the meantime.
- **About 2.3 % of PS5 frames have MV bursts.** They fall back to depth-preserving NVOF motion (`mvFallback`, `seed=0`). Depth and FOV stay native, and FG history is kept.
- **Historical stability note.** One NVIDIA TDR (GPU driver timeout) happened during early Phase 2.0 testing. **No TDRs** happened in the later Phase 2.5 and Phase 2.6 live sessions.
- **Latency figures are from one reference rig.** They are GPU and pipeline timings plus scanout. No input-to-photon (click-to-screen) latency has been measured.
- **Source-only Git tree; optional prebuilt packages in GitHub Releases.** The Git repository itself contains **no** proprietary Sony or NVIDIA SDK files, no DLLs, and no checked-in `.elf` or `.exe` binaries (see `.gitignore`). Prebuilt GitHub Release archives provide PS5 exporter ELFs (`GPL-3.0-or-later`), a drop-in Windows overlay (`veyra_qml_ui.exe` under `GPL-3.0-only` statically linking the NVIDIA NGX SDK stub under upstream `NOTICE.md`'s Section 7 permission, plus Apache-2.0 OpenSSL 3 runtime DLLs and notices), and the full patch bundle with `SHA256SUMS.txt` — **no** NVIDIA DLLs/models, official Qt/FFmpeg donor files, or Sony SDK binaries are redistributed. Note that `build-aux.ps1` and the prebuilt overlay disable Dolby Vision (`VEYRA_ENABLE_LIBDOVI`), PS Remote Play (`REMOTEPLAY`), Moonlight, and Xbox streaming sources; `Apply-Overlay.ps1 -Rollback` restores the official binary cleanly.
- Not affiliated with or endorsed by Sony Interactive Entertainment, Rockstar Games, NVIDIA, Elgato, or the upstream authors. All trademarks belong to their owners. Use only on hardware and software you own.

---

## License

`ps5-pc-mvfg` is free software, released under the **GNU General Public License v3.0 or later (`GPL-3.0-or-later`)**. See [`LICENSE`](LICENSE).

Upstream attribution and bundled third-party components (LZ4, `BSD-2-Clause`) are listed in [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md). Each upstream project remains under its own license: [ps5-mvfg](https://github.com/Swordpdf/ps5-mvfg) under `GPL-3.0-or-later` and [Veyra-NRVideo](https://github.com/Likely7/Veyra-NRVideo) under `GPL-3.0`.
