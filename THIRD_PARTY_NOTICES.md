# Third-Party Notices & Upstream Attribution

This repository (`ps5-pc-mvfg`) is released under the **GNU General Public License v3.0 or later (`GPL-3.0-or-later`)**, in full compliance with the upstream GPL-3.0 projects on which it builds.

## Primary Upstream Projects

1. **[Swordpdf / ps5-mvfg](https://github.com/Swordpdf/ps5-mvfg)** (`GPL-3.0-or-later`)
   - Upstream PS5 motion-vector and depth discovery, firmware/game hook patterns, PS5 payload build infrastructure, and Vulkan driver integration.
   - Links the GPL-3.0 PS5 Vulkan driver (`driver/`, `Copyright (C) 2026 Mihawk-99`).
   - Incorporates community research and ideas from `@Lilpez` ([LPZ-Framegen](https://github.com/Lilpez/LPZ-Framegen), `GPL-3.0`), `@ZiZc3` ([VI-Patch](https://github.com/ZiZc3/VI-Patch)), `@arctco`, `@hadobedo`, `@bsk193`, `@dr00tb`, `@thenayr`, `@artjsalina5`, `@holdmysocks`, `@idarius`, `@ljk1291`, `@newHeath`, `@XarquiZ`, `@emrankha97`, `@Dreh42`, `@Aznracer`, `@unsuns06`, `@iliyanpetevpetrov`, `@emoose`, `@dilalej`, `@illusionyy`, and other `ps5-mvfg` contributors.
   - `ps5-mvexport/` in this repository adapts the hook and Vulkan compute dispatch pipeline into a lightweight **export-only** module (zero on-console frame generation, zero extra 4K display buffers) that streams downsampled motion vectors, reversed-Z depth, luma fingerprint, and sparse background edges over UDP (`VGA3`/`VGA2`) to a PC.

2. **[Likely7 / Veyra-NRVideo](https://github.com/Likely7/Veyra-NRVideo)** (`GPL-3.0-only`, with GPL-3.0 Section 7 additional permissions in upstream `NOTICE.md`)
   - Upstream PC real-time capture, super-resolution, optical-flow, DLSS Frame Generation, and DLSSNR neural rendering engine.
   - `veyra-patch/` in this repository provides clean patch series against upstream `v2.2.5` (`4be50a1`, primary), `v2.2.4` (`d4f731f`), and `v2.2.3` (`a5934c8`) adding embedded C++ UDP guidance ingestion (`VGA3`/`VGA2`/`VGA1`), clean-HDMI temporal and visual-fingerprint synchronization, lazy NVOF, hybrid edge/sparse-background/HUD-safe motion fusion (`AuxFuse.h` + `AuxClean`), and dual-consumer guidance routing for both DLSS Frame Generation and DLSSNR Neural Rendering.
   - Prebuilt Windows overlay binaries (`veyra_qml_ui.exe`) in GitHub Releases are licensed under **`GPL-3.0-only`** and statically link the NVIDIA NGX SDK stub (`nvsdk_ngx_s.lib`) under upstream `NOTICE.md`'s Section 7 additional permission; see `app/licenses/NVIDIA-DLSS-SDK-310.9.16-LICENSE.txt` and `app/licenses/NVIDIA_RTX_SDK_LICENSE.txt` in the official Veyra package.
   - Please download official Veyra releases strictly from `https://github.com/Likely7/Veyra-NRVideo/releases` and verify `SHA256SUMS.txt`.

## Bundled & Linked Third-Party Components

3. **LZ4 (`ps5-mvexport/lz4.c`, `ps5-mvexport/lz4.h`, and `src/pipeline/aux_codec/lz4.{c,h}` in the v2.2.5 patch)**
   - Copyright (c) Yann Collet
   - License: BSD-2-Clause (compatible with GPL-3.0).
   - Used for fast strip-level compression on the PS5 exporter, native C17 decompression in `pc-bridge/vga2_decode.c`, and embedded C++ decompression in `veyra-patch/src/pipeline/aux_codec/Vga2Decoder.cpp`.

4. **OpenSSL 3 (`libcrypto-3-x64.dll`, `libssl-3-x64.dll`, `legacy.dll` in prebuilt Windows overlay releases)**
   - Copyright (c) The OpenSSL Project Authors
   - License: Apache-2.0 (compatible with GPL-3.0; full notice shipped in `app/licenses/aux-openssl/copyright`).
   - Dynamically linked by the prebuilt `veyra_qml_ui.exe` in GitHub Releases (not checked into Git).

5. **Mesa Vulkan Runtime & Vulkan Memory Allocator (statically linked into prebuilt `ps5-mvexport.elf` via `Swordpdf/ps5-mvfg`)**
   - License: MIT (compatible with GPL-3.0-or-later).
   - Linked from upstream `Swordpdf/ps5-mvfg` (`ef0ed74`) + `PS5SX2` (`6ca7271`) when building `ps5-mvexport.elf`.
