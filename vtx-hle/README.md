<!--
# SPDX-FileCopyrightText: Copyright 2026 FUKKO contributors
# SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
# SPDX-License-Identifier: GPL-3.0-or-later
-->

# VTX-HLE, the high-level NVN graphics path

VTX-HLE by Vortex727 (https://github.com/Vortex727/FUKKO)

FUKKO by Vortex727 (https://github.com/Vortex727/FUKKO)

Switch 2 games draw through NVN2, the console's graphics library. Lichii offers two graphics
paths on x86-64 Linux and Windows:

- **Emulated GPU** (the default). The game's own NVN2 library runs as it does on the console and
  turns every call into the GPU's hardware command stream, which the emulator decodes and draws.
- **NVN (VTX-HLE)** (experimental). The emulator answers the game's NVN2 calls itself, records the command
  buffers the game builds with them, and replays the recorded commands on Vulkan. The library code
  that writes hardware commands never runs.

## Switching

- Choose **Graphics → Graphics path** globally or in a game's properties. Restart the game
  to apply the change. If graphics are wrong or a game stalls, switch back to **Emulated GPU**.
- With Lichii closed, set `graphics_path=0` under `[Renderer]` in the global or per-game
  INI file for VTX-HLE, or `graphics_path=1` for Emulated GPU. Set `graphics_path\default=false`
  when overriding the default and `graphics_path\use_global=false` for a per-game override.
- VTX-HLE stores its own shader files under `shader/<title ID>/vtx-hle/`. Switching paths
  does not clear the other path's cache. First runs may stutter while shaders compile.
- `EDEN_NX2_NVN_HLE=1` requests VTX-HLE for Switch 2 games. `EDEN_NX2_NVN_HLE=0` disables it.
  Both override the graphics path setting. Empty or unrecognized values leave it unchanged.

VTX-HLE needs the Vulkan renderer and a device with buffer device addresses and 64-bit shader
integers. Switch 1 games, unsupported devices and games without a recognized NVN entry point
use the emulated GPU. The desktop app reports the reason for fallback at startup.
Look for `[nvn] HLE active` followed by `[nvn] present #` in the log to confirm the game
is presenting through VTX-HLE. Selecting it in settings alone does not establish that.

## How it works

- **Bridge** (`src/core/hle/nvn/`): the NVN2 functions the game looks up are answered with the
  emulator's own implementations (memory pools, buffers, textures, samplers, programs, command
  buffers, queues, syncs, events, windows, the game's DLSS calls).
- **Recorder** (`src/video_core/nvn/`): command buffers are recorded into a compact record format.
- **Replay** (`src/video_core/renderer_vulkan/nvn/`): a replay thread turns the records into
  Vulkan command buffers and presents through the renderer's present manager. The game's compiled
  shaders are lowered by Eglantine's Ampere frontend and translated by the shader recompiler, with
  untracked global memory reached through buffer device addresses.
- **Page tracker** (`src/core/memory/page_tracker*`): which guest pages the CPU wrote since the
  replay took their contents, and traps on the next CPU access for the lazy write-back of GPU
  results. VTX-HLE turns it on when it hooks a game; with the emulated GPU it stays off and
  tracks nothing.

See the [upstream design](https://github.com/Eglantine-Community/Eglantine/blob/ac249ccfedcb33022eb8c3a49289e7696c9ef9ce/src/video_core/renderer_vulkan/nvn/DESIGN.md)
for the original replay architecture. Lichii builds the VTX-specific shader frontend separately
from the emulated GPU compiler. See [CREDITS.md](CREDITS.md) for the source revisions and licenses.

## What this port does not include

- VTX-HLE is experimental and is often slower than Emulated GPU. In one Mario Kart World
  test the screen stayed black after the course map even though frames kept arriving.
  Thirty later attempts reached the grid, but the cause is still unknown. Switch back
  to Emulated GPU if this happens.
- Replay uses spatial FSR 1 for NDSR upscaling, with a bilinear fallback. It copies 1:1
  inputs and avoids sharpening a game DLSS output a second time. Explicit DLSS evaluations
  still use a copy or bilinear scaling instead of running the game's network. Replay does not
  apply the emulated GPU's frame generation, HDR, window filters or post-processing passes.
  Saved graphics settings may therefore produce different images on the two paths.
- Above 1×, some depth-only passes stay at the game's resolution. The NDSR replacement
  also uses the original input size if the scaled picture no longer fits the output.
  In Donkey Kong Bananza's mine, two 2048×2048 depth layers stay that size at 3×
  instead of growing to 6144×6144. Comparing FPS at that setting measures different work.
- FUKKO's performance HUD, GPU command capture, native shader registry and MCP server are not
  part of this port. Some emulated GPU debug tools cannot inspect replay frames.

## Credits

- VTX-HLE by Vortex727 (https://github.com/Vortex727/FUKKO). FUKKO by Vortex727
  (https://github.com/Vortex727/FUKKO). See [NOTICE](NOTICE), which has to stay with any copy of
  this code.
- Upstream's separate MCP server from FUKKO by Vortex727 (https://github.com/Vortex727/FUKKO), originally written by
  quixomatic (`src/mcp`, `src/yuzu/mcp_host_qt.*`, `src/yuzu_cmd/mcp_host_cli.*`, `tools/mcp`).
  The same [NOTICE](NOTICE) applies to it.
- ShiftX2 fixes by Duck912: the uniform snapshot at submit that fixes Ocarina of Time's vertex
  explosions, the CPU-written-page uniform snapshot, keeping stale GPU contents off textures the
  CPU rewrote, the overlap source rule, raw global memory helpers kept as calls, and presenting
  suboptimal images on the unpaced acquire path.
- The bridge is informed by [nxnative](https://github.com/seedds/nxnative) by seedds (MIT). Files
  that contain code ported from it carry seedds's copyright notice and the MIT licence next to the
  GPL (`SPDX-License-Identifier: GPL-3.0-or-later AND MIT`).
- The BC7 encoder of the ASTC stand-ins (`src/video_core/host_shaders/bc7_encoder.comp`) is ported
  from `BC7Encode.hlsl` of [DirectXTex](https://github.com/microsoft/DirectXTex), Copyright (c)
  Microsoft Corporation, MIT License. The file carries Microsoft's copyright notice and the MIT
  licence next to the GPL (`SPDX-License-Identifier: GPL-3.0-or-later AND MIT`).
