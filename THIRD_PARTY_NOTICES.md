# Third-Party Notices & Upstream Attribution

This repository (`ps5-pc-mvfg`) is released under the **GNU General Public License v3.0 or later (`GPL-3.0-or-later`)**, in full compliance with the upstream GPL-3.0 projects on which it builds.

## Primary Upstream Projects

1. **[Swordpdf / ps5-mvfg](https://github.com/Swordpdf/ps5-mvfg)** (`GPL-3.0-or-later`)
   - Upstream PS5 motion-vector and depth discovery, firmware/game hook patterns, PS5 payload build infrastructure, and Vulkan driver integration.
   - Links the GPL-3.0 PS5 Vulkan driver (`driver/`, `Copyright (C) 2026 Mihawk-99`).
   - Incorporates community research and ideas from `@Lilpez` ([LPZ-Framegen](https://github.com/Lilpez/LPZ-Framegen), `GPL-3.0`), `@ZiZc3` ([VI-Patch](https://github.com/ZiZc3/VI-Patch)), `@arctco`, `@hadobedo`, `@bsk193`, `@dr00tb`, `@thenayr`, `@artjsalina5`, `@holdmysocks`, `@idarius`, `@ljk1291`, `@newHeath`, `@XarquiZ`, `@emrankha97`, `@Dreh42`, `@Aznracer`, `@unsuns06`, `@iliyanpetevpetrov`, `@emoose`, `@dilalej`, `@illusionyy`, and other `ps5-mvfg` contributors.
   - `ps5-mvexport/` in this repository adapts the hook and Vulkan compute dispatch pipeline into a lightweight **export-only** module (zero on-console frame generation, zero extra 4K display buffers) that streams downsampled motion vectors, reversed-Z depth, and luma over UDP (`VGA2`) to a PC.

2. **[Likely7 / Veyra-NRVideo](https://github.com/Likely7/Veyra-NRVideo)** (`GPL-3.0`)
   - Upstream PC real-time capture, super-resolution, optical-flow, DLSS Frame Generation, and DLSSNR neural rendering engine.
   - `veyra-patch/` in this repository provides a clean patch series against upstream commit `a5934c8` adding external PS5 guidance ingestion, clean-HDMI temporal synchronization, hybrid edge/HUD-safe motion fusion (`AuxFuse.h`), and dual-consumer guidance routing for both DLSS Frame Generation and DLSSNR Neural Rendering.
   - Please download official Veyra releases strictly from `https://github.com/Likely7/Veyra-NRVideo/releases` and verify `SHA256SUMS.txt`.

## Bundled Third-Party Components

3. **LZ4 (`ps5-mvexport/lz4.c`, `ps5-mvexport/lz4.h`)**
   - Copyright (c) Yann Collet
   - License: BSD-2-Clause (compatible with GPL-3.0).
   - Used for fast strip-level compression on the PS5 exporter and native C17 decompression in `pc-bridge/vga2_decode.c`.
