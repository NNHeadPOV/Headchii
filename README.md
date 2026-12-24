<!--
# SPDX-FileCopyrightText: Copyright 2025 Eden Emulator Project
# SPDX-License-Identifier: GPL-3.0-or-later

# SPDX-License-Identifier: GPL-2.0-or-later
-->

<p align="center">
  <img src="dist/headchii.png" alt="Headchii" width="256">
</p>

# Headchii v1.5

**Headchii** is a modified build based on **Fritchii v6.5** (`61fa4fdda878f80337f538ead46ec6289e751a9c`) by Frizti, focused on *The Legend of Zelda: Ocarina of Time* on PC.

Headchii is an independent fork and is **not affiliated with or endorsed by Fritchii/Frizti, Lichii, or Nintendo**, and is not presented as Frizti's original work.

**Shader precompile system by Frizti (Fritchii)** (see [LICENSES/Fritchii-Additional-Terms.txt](LICENSES/Fritchii-Additional-Terms.txt)). **Fritchii's shader precompile recipe files (`*.nx2recipe`) are not included** (see [LICENSES/Fritchii-Recipe.txt](LICENSES/Fritchii-Recipe.txt)). Only use games and system files you have legally obtained; games, keys, firmware, and shader caches are not included.

## Download

Prebuilt Windows x64 releases are available on the [Headchii Releases](https://github.com/nnheadpov/Headchii/releases) page. Unzip the entire archive into a folder and run `headchii.exe` (keep `nx2_switches.txt` and `recipes/` beside it). Games, keys, firmware, and shader caches are not included.

Report Headchii bugs or issues on the [Headchii Issue Tracker](https://github.com/nnheadpov/Headchii/issues) (please do not report Headchii issues to Fritchii or Lichii).

Support: https://buymeacoffee.com/nnheadpov

## Measured gains

Each cell shows average fps / 1% low. The 1% low is the average of the slowest 1% of frames.

| Scene | 1.5 | 1.4 | Lichii 2026.12.3 | Fritchii 6.5 |
|---|---:|---:|---:|---:|
| Castle Town, turning | 106.5 / 69.8 | 102.9 / 67.9 | 83.5 / 54.6 | 93.8 / 66.7 |
| Castle Town fountain | 104.2 / 71.2 | 102.0 / 71.6 | 85.8 / 56.8 | 92.0 / 66.4 |
| Hyrule Field, turning | 111.0 / 58.0 | 101.7 / 53.9 | 101.0 / 63.1 | 92.8 / 52.2 |
| Enemy fight | 103.0 / 75.5 | 92.1 / 62.4 | 86.0 / 60.0 | 81.1 / 47.6 \* |

The difference of 1.5 to each of the others, again average fps / 1% low:

| Scene | against 1.4 | against Lichii 2026.12.3 | against Fritchii 6.5 |
|---|---:|---:|---:|
| Castle Town, turning | +3.5% / +2.7% | +27.5% / +27.9% | +13.5% / +4.7% |
| Castle Town fountain | +2.2% / −0.5% | +21.5% / +25.3% | +13.4% / +7.1% |
| Hyrule Field, turning | +9.1% / +7.6% | +10.0% / −8.1% | +19.7% / +11.2% |
| Enemy fight | +11.8% / +21.0% | +19.8% / +25.9% | +27.0% / +58.6% \* |

\* This run of Fritchii 6.5 had one pause of 0.19 seconds. The pause pulls its 1% low far down and its average down by about 1%. So the 1% low gap in the fight is not a fair comparison.

Lichii 2026.12.3 is the [official release](https://github.com/zortos293/Lichii/releases/tag/build-753) of December 23. We used its Windows download with trained optimizations (`lichii-windows-x86_64-pgo.zip`). Fritchii 6.5 is the version Headchii is based on. We used its released Windows build.

We ran each release twice per scene on one PC (Intel Core i9-14900K and NVIDIA RTX 5090, 1440p DLAA), with the same save, inputs and settings. Before that, each program ran every scene without counting, so that its shaders were built. In the fight, the numbers for 1.4 and Fritchii 6.5 come from one run each, because the PC was busy with other work during the other one. An add-on kept Link alive in the other programs. It does not work with Lichii 2026.12.3, so Link lost hearts there, but no fight ended early. The 1.5 build was trained on the same four places. We have not tested other hardware or games.

### Settings used

These were the same in all four programs, in every counted run. We read them from the logs of the runs.

| Setting | Value |
|---|---|
| Output resolution | 2560x1440, **Max Resolution** on |
| Upscaler | NVIDIA DLSS 310.9.16 |
| DLSS quality | Native (DLAA), 2560x1440 to 2560x1440 |
| DLSS preset (DLAA model) | M |
| ASTC recompression | Uncompressed (best quality) |
| ASTC decoder | GPU |
| Anisotropic filtering | 16x |
| Extra anti-aliasing filter | None |
| Graphics API | Vulkan |
| GPU mode | Fast |
| GPU fence behavior | Immediate |
| VRAM usage mode | Aggressive |
| DMA accuracy | Default |
| Mesh shaders | Automatic |
| Asynchronous shader compilation | On |
| Frame rate | High frame rate patch on, no frame rate limit |
| Frame generation | Off |
| VSync | Off (Immediate) |
| HDR | Off |
| Console mode | Docked |
| Memory layout | 8 GB |
| CPU accuracy | Auto, multicore on |
| Sound volume | 0% |
| Window | In a window, not full screen |

These differed, because the programs do not have the same options:

| | Headchii 1.5 and 1.4 | Lichii 2026.12.3 | Fritchii 6.5 |
|---|---|---|---|
| Texture sharpness | Sharper | no such setting | Sharper |
| Occlusion speed-up | Standard | no such setting | Standard |
| Texture memory limit | Off | left at its default | Off |
| Shaders before the counted runs | prepared by Headchii, then the uncounted runs | prepared by Lichii, then the uncounted runs | only the uncounted runs, its own preparation was off |
| Extra logging | none | about 1,000 lines per run on memory use | none |

Test PC: Intel Core i9-14900K, 96 GB DDR5-6200, NVIDIA GeForce RTX 5090 with 32 GB, driver 621.40, Windows 11.

## DLSS presets

A DLSS preset is the NVIDIA model that builds the picture. The default (Automatic) uses preset K. The first time DLSS starts with preset K, the game can stand still once for several seconds (about 8 seconds on our test PC) while NVIDIA’s driver prepares the model, and the next start did not repeat it.

Two presets showed a fault in our test pictures:

- **Preset M: small square blocks** in the bright light of a shield parry. 1.4 shows them too. We are still working on it.
- **Preset K: faint square patches** in the red glow around the fairy. They are hard to see at normal brightness, so the picture shows them brightened as well.

![The same fight with DLSS presets M, L and K](dist/dlss-presets.png)

| | Preset M | Preset L | Preset K (default) |
|---|---:|---:|---:|
| Pictures with square blocks | 8 of 27 | 0 of 27 | 0 of 36 |
| Pictures with faint square patches in the red glow | 0 of 27 | 0 of 27 | 5 of 36 |
| Sharpness, standing still | sharp | about the same as M | softer |
| Graphics card time per frame, standing still | 7.7 to 7.8 ms | 8.0 to 8.4 ms | 6.6 to 6.8 ms |

We tested with an NVIDIA RTX 5090 at 2560x1440 with DLSS at native size. Each preset ran once, in the same fight, and we judged the pictures with bright light by eye. So this does not prove that a preset never shows a fault. Preset L cost the graphics card the most time and preset K the least. We did not compare the fps.

## Known issues and what we are working on

These numbers come from our test PC and mostly from test versions, not from the finished 1.5.

- **A short hitch at the first quick turn.** When you turn 180 degrees for the first time after loading, for example with lock-on, the picture stutters for a moment. The longest frame took 43 to 66 ms in our last tests, while about 10 ms is normal. The game brings in many new textures at once, and Headchii has to load and set them up within a few frames. Later turns are much smoother. 1.5 makes the slowest frame a few milliseconds shorter, but the hitch is not gone. We are working on it.
- **A dip when an enemy dies.** The fps can drop for about a second, for example from 88 to 55 in one test and from 80 to 71 in another. The game then draws and calculates 10 to 25% more, and the processor prepares it too slowly for the graphics card. In two tests, one of the changes in 1.5 raised the slowest second in such fights from 62 to 70 fps on average. We are working on the rest.
- **Lower fps when you look at the distant houses in Castle Town.** At the fountain, 1.4 ran at about 80 fps in that direction and at about 90 in the others. About 40% more objects are drawn there, and the processor is the limit. We are reducing the work for each object.
- **A freeze when a shader was not prepared.** The game can stop until the missing shader is built. The longest such freeze we recorded took 227 ms. It is rare on our PC after shader preparation. We keep looking for shaders that the preparation misses.
- **A freeze while the game starts.** This happened twice in about 1,000 starts of our test versions, in two different places. We never saw it in the released 1.4. If it happens, close Headchii and start again. We do not know the cause yet. Our newer test versions record more, so that we can find it.
- **Black figures for a moment with CPU Asynchronous.** With this ASTC decoder, characters can be black for a moment when you arrive in a place. 1.4 does the same. CPU Asynchronous V2 did not show it in our test, and GPU is the default.
- **Cut-off text in the status bar.** When the window is small, some of the text at the bottom does not fit and is cut off.
- **Graphics cards with 4 GB, reported by a player.** [Issue #1](https://github.com/NNHeadPOV/Headchii/issues/1) describes missing terrain and about 6.5 fps on an AMD Radeon RX 570 with 4 GB in version 1. We could reproduce missing terrain with similar limits on our own card, and 1.1 fixed it there, so that part is most likely solved. The low fps is not explained. The card’s memory was full in that report. We do not have such a card, so new reports with a log help.

## New in 1.5

**The first start of 1.5 prepares the shaders once more**, even if 1.4 had already finished. 1.5 changes some of them. Let it finish before you play. Later starts skip it. You do not have to delete anything.

- **Graphics programs find their data faster.** Many programs in *Ocarina of Time* searched a list of buffers at every read, although the right buffer was already known. Now one check replaces the search. If the check fails, the old search runs.
- **Compute programs start with fewer checks.** Headchii walked through up to 16 MiB of memory several times before each compute program. Now it remembers what it found and checks only what may have changed.
- **Fewer interruptions between small GPU copies.** A copy that overwrote an earlier one ended the batch of copies. Now the outdated copy is dropped and the batch stays open.
- **Two busy threads get in each other’s way less.** The graphics engine thread and the render thread kept their data side by side in memory, so the CPU cores kept passing it back and forth. Now each has its own space.
- **Cheaper bookkeeping.** Headchii used slow locked instructions to count the game’s constant data for a line in the log. Now it counts without them. 1.4 had this switch, but it was off.
- **Shorter slow frames when turning.** A single thread converted large images that go back to the game’s memory. Now up to eight threads share the work.
- **Less waiting at the first quick turn.** When many new textures come into view at once, each one has to be set up for the graphics card, and one thread did all of that. Now a second thread does most of one step, creating the views of the textures.
- **More room for translated game code on Windows.** Preparing known game code stopped early because space ran short. There are now 1,024 MiB instead of 512 MiB. Only the part in use takes up RAM.
- The performance overlay (**View > Performance Overlay**) shows real working time per thread, has a new **Worker** row and names what really limits the frame rate.
- Sounds that the game plays at normal quality went through the wrong one of two filters. Now they use the right one. In Castle Town, where we measured it, this affected every sound. About 85% of the sound data was 0.8 to 1.0 dB too quiet above 6 kHz. The rest, played slightly faster than normal, was about 0.7 dB too loud there. The difference is small. The same port corrects the mode of the volume limiter and lets the game’s sound recording output start. Ported from Lichii [#2766](https://github.com/zortos293/Lichii/pull/2766) by Zortos, based on a change by kraibse.
- Sound mixing and its timing records could write outside their memory when a game asked for more than fits. Now they stop at the end. A sound with a negative speed plays nothing. Ported from Lichii [#3290](https://github.com/zortos293/Lichii/pull/3290), [#3291](https://github.com/zortos293/Lichii/pull/3291) and [#3292](https://github.com/zortos293/Lichii/pull/3292) by Luke (GoatTech-42).
- We added more checks of our own. A sound with speed zero could close Headchii, sound recording could write past the game’s buffer, and a wrong channel number could read outside the mixing memory. None of these can happen now.
- Headchii had too little memory for macros, the small programs a game loads for the graphics chip. According to Lichii, *Ocarina of Time* uses some that did not fit, and what they draw was missing. Now there is room for them. The fault could cause flicker, reported in Kokiri Forest. We have not seen it ourselves. Ported from Lichii [#439](https://github.com/zortos293/Lichii/pull/439) by Zortos, based on a change by Brandon Bunnelle.
- Headchii could crash on Windows when two threads first touched the same unused 64 KiB of game memory at the same moment. The second thread now tries again. We caused this crash in a test program and have not seen it in play.
- Headchii could crash when a controller sent input while it was being set up, or when controller settings were reloaded during a game. Now these steps wait for each other. Ported from Lichii [#2995](https://github.com/zortos293/Lichii/pull/2995) and [#2996](https://github.com/zortos293/Lichii/pull/2996) by Daniel Jesús Martín Flores.
- Closing a game while its shaders loaded could leave threads waiting forever. Now they stop. Ported from Lichii [#1417](https://github.com/zortos293/Lichii/pull/1417) by Jay (PantACRO4life) and [#2250](https://github.com/zortos293/Lichii/pull/2250) by Zortos.
- Waits for graphics events had three faults. A wrong event number was used before it was checked, a cleared event could be signalled again, and a wait could outlive its owner. All three are fixed. Ported from Lichii [#2621](https://github.com/zortos293/Lichii/pull/2621), [#2623](https://github.com/zortos293/Lichii/pull/2623) and [#2624](https://github.com/zortos293/Lichii/pull/2624) by Daniel Jesús Martín Flores.
- 1.5 changes some shaders. If a graphics driver refuses a changed one, Headchii builds the original instead. We know of no such refusal on our own PC.
- If the disk was full or a read failed, saving could destroy the graphics driver’s shader cache. Now the old file stays and the log has a warning. Ported from Lichii [#3025](https://github.com/zortos293/Lichii/pull/3025) by Daniel Jesús Martín Flores and [#2725](https://github.com/zortos293/Lichii/pull/2725) by Zortos.
- A texture address that matched no part of its image closed the game. Now that texture stays empty. Ported from Lichii [#2608](https://github.com/zortos293/Lichii/pull/2608) by Zortos, based on a change by Mason (MasonAlexandre).
- After a freeze, the last lines of the log were missing. Now the log file is written out once a second. Ported from Lichii [#1771](https://github.com/zortos293/Lichii/pull/1771) by Zortos.
- A signed 32-bit division by zero returned the wrong number. Now it returns 0, as on the console. Ported in part from Lichii [#2767](https://github.com/zortos293/Lichii/pull/2767) by Zortos.

See [the change log](CHANGES.md#v15) for the measurements and the switch behind each change.

### Pull requests to Lichii

As of December 24, 2026, Lichii has merged 12 of our 36 pull requests. The other 24 are open. The newest are these.

- [#3755](https://github.com/zortos293/Lichii/pull/3755) adds CPU Asynchronous V2.
- [#3757](https://github.com/zortos293/Lichii/pull/3757) avoids page faults when new textures come into view on Windows.
- [#3758](https://github.com/zortos293/Lichii/pull/3758) uses shaders rebuilt at startup in the same session.
- [#3818](https://github.com/zortos293/Lichii/pull/3818) and [#3819](https://github.com/zortos293/Lichii/pull/3819) add optional counters for memory protection calls and for waits on the render thread.
- [#3824](https://github.com/zortos293/Lichii/pull/3824) corrects the distance check for direct calls from generated code.

Of the nine [CPU recompiler pull requests](CHANGES.md#cpu-recompiler), two have merged and seven remain open. Headchii is an independent fork where we test changes in *Ocarina of Time* and submit selected fixes to Lichii.

## Changes in 1.4

- **CPU Asynchronous V2** is a fourth ASTC decoding method. It finishes each new texture before displaying it to prevent characters appearing black while textures load. It decodes solid-colour blocks and 5x5 textures faster on supported CPUs. GPU remains the default. See [Choosing an ASTC texture decoder](#choosing-an-astc-texture-decoder) for a starting point on your PC.
- For *Ocarina of Time*, Headchii prepares selected graphics and compute programs during startup. A missing or mismatched program still builds in the usual way.
- The texture decode thread stops before its work data is freed when Headchii closes. OpenGL texture uploads flush the bytes that were written. Converted 3D textures keep every depth slice in each mip.
- On December 22, 2026, Lichii merged eleven of our changes: [#3655](https://github.com/zortos293/Lichii/pull/3655), [#3656](https://github.com/zortos293/Lichii/pull/3656), [#3675](https://github.com/zortos293/Lichii/pull/3675), [#3679](https://github.com/zortos293/Lichii/pull/3679), [#3682](https://github.com/zortos293/Lichii/pull/3682), [#3687](https://github.com/zortos293/Lichii/pull/3687), [#3688](https://github.com/zortos293/Lichii/pull/3688), [#3695](https://github.com/zortos293/Lichii/pull/3695), [#3698](https://github.com/zortos293/Lichii/pull/3698), [#3722](https://github.com/zortos293/Lichii/pull/3722) and [#3723](https://github.com/zortos293/Lichii/pull/3723). [The change log](CHANGES.md#v14) describes them.

## Changes in 1.3

- The x64 CPU recompiler uses shorter instructions for common arithmetic and bit masks. It also avoids floating-point exceptions from operations the game skipped or vector lanes it did not use.
- GPUBack processes groups of constant-buffer writes in one pass and skips repeated checks when optional tracking is off. Desktop Vulkan avoids checking disabled vertex streams again until their bindings change.
- The Windows release uses a profile trained on startup, Castle Town, the fountain, Hyrule Field and combat with GPU decoding.
- The shader recipe still contains 14,124 records. Keep your existing shader cache.

## Changes in 1.2

- Rebalanced the shared CPU code cache to reduce the risk of long pauses during combat in Hyrule Field. Lichii merged a [related fix in #3658](https://github.com/zortos293/Lichii/pull/3658) that keeps compiled code when only the far region fills.
- The x64 JIT uses shorter instructions for some comparisons. [Lichii PR #3659](https://github.com/zortos293/Lichii/pull/3659) remains open as of December 24, 2026.
- Added 610 shader preparation records for Ocarina of Time. Update the whole folder, including `recipes/`, and keep your existing shader cache.

## Changes in 1.1

- The library now puts the selected game, Play, search and sorting together. Saves and Settings stay one click away. Set `HEADCHII_CLASSIC_HOME=1` before starting Headchii to use the previous home and loading screens.
- Vulkan HDR is optional and starts **Off**. Before launching a game, choose **HDR output** in Graphics. **Auto** follows Windows HDR on the current display. **On** requests HDR on a supported surface. You can choose HDR10 or scRGB and adjust reference white and peak brightness.
- The NVIDIA installer supports DLSS Super Resolution. Follow its prompts and restart Headchii after installation. NVIDIA components are downloaded separately.
- For missing scenery on GPUs without dynamic vertex input, update the **whole folder**, including `recipes/`, then let preparation finish. The updated recipe covers more of Castle Town and Hyrule Field. Keep your existing cache. See [preparation and troubleshooting](docs/RECIPES.md#checking-shader-preparation).

## Changes in 1.0

Headchii 1.0 added these to Fritchii v6.5:

- **ARM64-to-x86-64 translator (Dynarmic)**
  - Register-allocator spill avoidance (`HEADCHI_JIT_REGALLOC_NOSPILL`), redundant 32-bit zero-extension elision (`HEADCHI_JIT_ZEXT`), host EFLAGS reuse (`HEADCHI_JIT_FLAGS`), constant address displacement folding (`HEADCHI_JIT_FOLD_DISP`), and independent `LDP`/`STP` pair offsets (`HEADCHI_JIT_LDP_OFFSET`).
  - Native x86-64 atomic instructions for ARM64 LSE operations (`HEADCHI_JIT_NATIVE_LSE`), scalar XMM floating-point paths (`HEADCHI_JIT_SCALAR_FP_XMM`), AVX vector floating-point paths (`HEADCHI_JIT_VEC_FP_AVX2`), vector element get/set optimizations (`HEADCHI_JIT_VEC_GETSET`), and fused `FCMP`/`FCSEL` lowering (`HEADCHI_JIT_FCMP_FUSE`).
  - Ports from Lichii: 4-way set-associative 1 MiB fast dispatch table (`HEADCHI_JIT_DISPATCH_4WAY`), lock-free `ExclusiveMonitor::ClearProcessor` (`HEADCHI_JIT_LOCKFREE_CLREX`), and native host `call`/`ret` with a 32-entry RSB (`HEADCHI_JIT_HOST_CALL_RETURN`).
- **Scheduler, kernel, and stability**
  - Faster idle emulated CPU core wake (`HEADCHI_FAST_CORE_WAKE`), lighter guest thread context switches (`HEADCHI_FAST_SWITCH`), and a `CoreTiming` fix for short sleeps waking up to ~0.58 ms late (`HEADCHI_TIMER_FIX`).
  - Stability, shutdown, memory, IPC, query-cache, syncpoint, and BGM gate fixes ported from Lichii and developed for Headchii (see [CHANGES.md](CHANGES.md)).
- **Graphics and Vulkan**
  - Batched GPU buffer copies (`HEADCHI_CARD_COPIES=2`), grouped compute dispatch barriers (`HEADCHI_CARD_DISPATCH=2`), leaner render-thread command and view handling (`HEADCHI_R_LEAN_CMD=1`, `HEADCHI_R_LEAN_VIEWS=1`), leaner queue submissions (`HEADCHI_SUBMIT_LEAN=2`), and reduced constant-buffer counting overhead on the engine thread.
  - Windows `SegmentHeap` enabled via process manifest (`dist/yuzu.manifest` embedded as `RT_MANIFEST` ID 1) to eliminate shader-compiler heap-lock contention, and Steam's Fossilize Vulkan layer disabled by default in `dist/nx2_switches.txt`.
- **Defaults and UI**
  - Headchii branding and isolated user data directory (`%APPDATA%\headchii` on Windows, `$XDG_*_HOME/headchii` on Linux/macOS; portable `user/` still takes priority).
  - Blue UI theme, PNG toolbar icons for static Qt builds without QtSvg, and 21 performance switches enabled in `dist/nx2_switches.txt`.

See [the change log](CHANGES.md) for rendering fixes and credits.

## Choosing an ASTC texture decoder

Start with **GPU** under **ASTC Decoding Method** in the advanced graphics settings. If turning the camera or entering a new area causes stutter, try **CPU Asynchronous V2** with **BC3** under **ASTC Recompression Method**.

| Your PC | Try first | What to watch for |
| --- | --- | --- |
| Older CPU and a capable graphics card | **GPU** | Leaves more CPU time for running the game. |
| Newer CPU and an older graphics card that struggles with rendering | **CPU Asynchronous V2** | Can shift texture work to spare CPU threads. Switch back if movement becomes less smooth. |
| Older CPU and older graphics card | **GPU** | Compare V2 on the same route if new scenery causes pauses. |
| Integrated graphics | **GPU**, then compare V2 | The CPU and GPU share resources. Try both at the same resolution. |
| Limited video memory | **BC3** with either decoder | Recompression reduces texture memory use and can affect image quality. |

These are starting points. They have not been measured on each kind of PC.

**CPU Asynchronous** is the original background decoder. If characters appear black or textures arrive late with it, try **CPU Asynchronous V2** or **GPU**. V2 uses CPU workers and can wait for a new texture to finish before drawing it.

### Compare on your PC

1. Keep the resolution, recompression and other graphics settings the same. Change only **ASTC Decoding Method**.
2. Restart the game for each method. Load the same save, turn toward the same scenery, then repeat the turn.
3. Compare the first turn and the repeat separately. Watch for pauses, uneven movement and missing textures, even when the average frame rate looks good.

## Measured performance

The [change log](CHANGES.md#v15) has the results for 1.5 against 1.4 and Lichii.

About +14% fps over Fritchii v6.5 at the Castle Town fountain on one PC (Intel Core i9-14900K + NVIDIA RTX 5090, 1440p DLAA, Max Resolution on in both builds): Headchii v1: 101.4 fps / 75.5 1% low; Fritchii v6.5: 88.9 fps / 65.6 1% low, 5 paired rounds. Not tested on other hardware or games.

## Switches

Headchii reads `nx2_switches.txt` beside the executable at startup (and lets a user copy in `%APPDATA%\headchii\nx2_switches.txt` or process environment variables override it).

### Enabled by default (28 switches in `dist/nx2_switches.txt`)

The seven switches new in this list since 1.4 are `HEADCHI_ROUTE_DIRECT`, `HEADCHI_BIND_WALK`, `HEADCHI_COPY_REPLACE`, `HEADCHI_BACK_LINES`, `HEADCHI_CB_COUNT_LEAN`, `HEADCHI_LAND_PARALLEL` and `HEADCHI_ASTC_VIEW_OVERLAP`. They are also built into 1.5, so they are on even if you keep an older file. Set one to `0` to turn it off.

| Switch | Default | What it does |
|---|---:|---|
| `HEADCHI_JIT_REGALLOC_NOSPILL` | `1` | Keeps working values in CPU registers to avoid temporary memory writes. |
| `HEADCHI_JIT_ZEXT` | `1` | Fills the upper bits with zeros when widening an integer. |
| `HEADCHI_JIT_FLAGS` | `1` | Reduces work tracking CPU condition flags in translated code. |
| `HEADCHI_JIT_LDP_OFFSET` | `1` | Handles the address offset when loading a pair of values. |
| `HEADCHI_JIT_NATIVE_LSE` | `1` | Uses native CPU instructions for ARM atomic operations. |
| `HEADCHI_JIT_FOLD_DISP` | `1` | Folds fixed offsets into memory addresses. |
| `HEADCHI_JIT_SCALAR_FP_XMM` | `1` | Uses XMM registers for individual floating-point values. |
| `HEADCHI_JIT_VEC_FP_AVX2` | `1` | Uses AVX for groups of floating-point values (falls back to SSE when unavailable). |
| `HEADCHI_FAST_CORE_WAKE` | `1` | Speeds up waking an idle emulated CPU core. |
| `HEADCHI_FAST_SWITCH` | `1` | Reduces the work of switching between game threads. |
| `HEADCHI_TIMER_FIX` | `1` | Fixes a timer bug that could end short sleeps up to 0.58 ms late. |
| `HEADCHI_CARD_COPIES` | `2` | Groups GPU copies into batches. |
| `HEADCHI_CARD_DISPATCH` | `2` | Groups synchronization barriers for GPU compute dispatches. |
| `HEADCHI_R_LEAN_CMD` | `1` | Reduces command handling work on the render thread. |
| `HEADCHI_R_LEAN_VIEWS` | `1` | Reduces the work of setting views on the render thread. |
| `HEADCHI_SUBMIT_LEAN` | `2` | Reduces the number of calls that submit work to the GPU. |
| `HEADCHI_JIT_DISPATCH_4WAY` | `1` | Uses four-way dispatch to find the next translated code block. |
| `HEADCHI_JIT_LOCKFREE_CLREX` | `1` | Clears an ARM exclusive reservation without taking a lock. |
| `HEADCHI_JIT_HOST_CALL_RETURN` | `1` | Uses the host CPU's call and return instructions for translated code. |
| `HEADCHI_JIT_VEC_GETSET` | `1` | Reduces work reading and writing vector values. |
| `HEADCHI_JIT_FCMP_FUSE` | `1` | Combines floating-point comparisons with related operations. |
| `HEADCHI_ROUTE_DIRECT` | `1` | Lets graphics and compute programs read from a known buffer without searching for it. |
| `HEADCHI_BIND_WALK` | `1` | Reduces memory checks before each compute program. |
| `HEADCHI_COPY_REPLACE` | `2` | Drops a GPU copy that a later copy in the same batch overwrites. |
| `HEADCHI_BACK_LINES` | `1` | Keeps data of the engine and render threads apart in memory. |
| `HEADCHI_CB_COUNT_LEAN` | `1` | Makes the log’s constant-buffer counters cheaper. |
| `HEADCHI_LAND_PARALLEL` | `8` | Converts large images that go back to the game’s memory on up to eight threads. |
| `HEADCHI_ASTC_VIEW_OVERLAP` | `1` | Creates texture views on a worker thread while ASTC textures load, reducing pauses during quick turns. |

`dist/nx2_switches.txt` also keeps `EDEN_NX2_SPLIT=2`, `EDEN_NX2_FENCE_BATCH=1`, and `DISABLE_VK_LAYER_VALVE_steam_fossilize_1=1`.

### Notable opt-in switches (off by default)

- `EDEN_NX2_TC_CEILING_MIB=0`: disables the built-in 7680 MiB texture-cache ceiling (commented out by default; only appropriate on GPUs with more than 16 GB VRAM).
- `HEADCHI_ACQUIRE_TIMEOUT_MS=2000`: limits the wait for a window image, for example when a display disappears. Accepts 250 to 60000 milliseconds. Not tested with a real lost display.
- `HEADCHI_MEM_FAST=1` (or `2` for verification): cache-line-aligned per-core memory read-area storage.
- `HEADCHI_R_LEAN_STATE=1`: lean Vulkan render-state tracking (off by default; did not improve fps in testing).
- `HEADCHI_JIT_SDK_NATIVE=1`: native fast paths for selected guest SDK routines.
- `HEADCHI_SVC_RETURN=1`, `HEADCHI_SVC_TRACE_GUARD=1`, `HEADCHI_HARDWARE_CANCEL=1`, `HEADCHI_TIMER_ARM=1`, `HEADCHI_TIMER_SELF_WAKE=1`, `HEADCHI_TIMER_WAITPKG=1`: experimental kernel/timer optimizations (tied in testing; off by default).
- `FRITCHII_HOST_ZSTD=2`: host zstd piece-commit path (off by default).
- `FRITCHII_PIN_FAVORED=1`: hybrid CPU favored-core thread pinning (off by default).

## Building from source

See **[BUILDING.md](BUILDING.md)** for full Windows x64 build instructions (prerequisites, default PGO build using the supplied path-cleaned `headchii-oot.profdata` and `localize-profile.py`, building without a profile, and optional local CPU tuning) and **[PGO-TRAINING.md](PGO-TRAINING.md)** if you want to train your own PGO profile. See [docs/Build.md](docs/Build.md) for general platform prerequisites.

The default public Windows x64 build targets a **generic x64 CPU** (SSE4.1 + CMPXCHG16B floor from the `clang-cl` x64 toolchain) and uses the supplied path-cleaned **Ocarina of Time IR profile** (`headchii-oot.profdata`, localized to your checkout with `localize-profile.py`). All PC-specific CPU tuning flags (`HEADCHI_MARCH`, `HEADCHI_MTUNE`) default to empty, and `HEADCHI_PGO_MODE` defaults to `OFF` in CMake so plain builds configure cleanly without extra steps.

## Shader precompile recipes

A recipe lets Headchii prepare compatible graphics and compute pipelines before you play. Coverage depends on the GPU, driver and settings. On our test PC, preparation reduced first-visit stalls. We found no clear change in FPS during the three measured fountain rounds.

**Let shader preparation finish before playing.** Choosing **Play now** can cause long freezes while the game waits for shaders. The progress bar counts skipped entries too. If the game still stalls or scenery is missing, [check the preparation summary](docs/RECIPES.md#checking-shader-preparation) before clearing any caches.

**Standard in v1.5** contains 14,124 records. Some describe different GPU capabilities, so a successful preparation normally skips part of the file. [Recipe details](docs/RECIPES.md) explain the counts.

### Earlier v1 measurements

| Recipe | Prepared on our test PC | First start on our test PC | What it covers | Status |
|---|---:|---|---|---|
| **Standard** | 11,266 | Driver cache left as-is: 7.3 s assembly + 21.7 s prep; cold empty driver cache: 7.3 s + 143.8 s; subsequent launches reuse prepared shaders | Original recorded play | Included in v1 |
| Wide | 39,294 | Cold empty driver cache: 8.5 s assembly + 337.8 s prep | More recorded pipelines plus up to one predicted graphics variant per eligible pipeline | Planned as an optional download |
| Full | 59,616 | Cold empty driver cache: 17.7 s assembly + about 343 s prep across two attempts (crash and resume at 33,056) | More recorded pipelines plus up to two predicted graphics variants per eligible non-mesh pipeline and up to one for mesh (about half of Fritchii 6.5's ~120,000 prepared pipelines) | Planned as an optional download |
| None | 0 | No recipe preparation. | Shaders build while you play, like regular Lichii. Expect stutter and freezes the first time through each area | Delete the file in `recipes` |

**Why we chose Standard.** In one Castle Town fountain first-launch comparison on Headchii v1, the worst load-in GPU frame was 1.4 s with Standard and 3.4 s without. The recipe run avoided the 2.75 s foliage compute wait seen in the bare run, and Standard prepares in a fraction of the time of the larger ones.

To use none: delete `recipes\0400486024dec000.nx2recipe` next to `headchii.exe`. Changing or removing the recipe prepares shaders again once.

These recipes are Headchii's own, made from shaders recorded in play. They contain no game code and nothing from Fritchii's recipe files, which are not included (see [LICENSES/Fritchii-Recipe.txt](LICENSES/Fritchii-Recipe.txt)). Details and measurements: [docs/RECIPES.md](docs/RECIPES.md).

## Credits

- **Frizti (Fritchii)**: base emulator (**Fritchii v6.5**) and **Shader precompile system by Frizti (Fritchii)** (`src/video_core/nx2_precompile.*`, `src/yuzu/fritchii/precompile_gate.h`).
- **Zortos (Lichii)**: thank you to Zortos for creating and running the [Lichii project](https://github.com/zortos293/Lichii), which Fritchii and Headchii are built on, and for taking our pull requests.
- **Dark** (Eglantine developer): **Dynamic FPS by Dark**. Thank you to Dark for Dynamic FPS and for allowing forks to use it with credit.
- **Lichii project and contributors** for ported fixes and JIT optimizations (cited by commit hash, title, and author on Lichii `nx2`):
  - `92b5580bea` by Daniel Jesús Martín Flores — *video_core: stop the fencing thread before a fence manager's derived part is gone (#2619)* (with `2f54434916` by Zortos — *video_core: synchronize fence thread stop with its wait (#2609)*)
  - `cf3f547d8a` by Daniel Jesús Martín Flores — *query_cache: keep queries and banks in place for the fencing thread (#2627)*
  - `00764b489c` by win — *patch_manager: run Ocarina's BGM objects on the sound gate's skipped frames* (merged in `80f0c401db` by Zortos — *Merge PR #2385: patch_manager: run Ocarina's BGM objects on the sound gate's skipped frames (stuck battle music above 60 fps)*)
  - `aab5393019` by Zortos — *dynarmic: x86-64 code generation from #831 (host call/ret, live flags, address folding, cold code) (#1531)* (and `115ab2b87b` by Zortos — *dynarmic arm64: share fastmem fault records across cores, fix stale RSB returns after a cache clear (#1861)*)
  - `8ff6f22848` by Zortos — *perf(common,core,dynarmic,shader_recompiler): port PR #3166 common/core, shared x64 JIT, LSE atomics & HMMA K=8* (and `d6b380ff1b` by Zortos — *fix: address all 6 CodeRabbit review findings from #3514*, merged in `07bdba2888` after `e789e0a010`)
  - Additional bug-fix and memory ports: `9701b9ca2d` by Liam McFadden (*#2536*), `eec4e96443` (*#2746*) & `5c77177805` (*#1794*) by RomainROCH, `5e428570d2` (*#1586*), `26bf0e1131` (*#1591*), `58e418db65` (*#1783*), `57f54fbc6a` (*#1802*), `ae4ea4d430` (*#1896/#1911*), `0f13dd08c9` (*#3206*), `c8aa9e0a82` (*#3300*), `4e9c4cb4a1` (*#435*), `eadb9c5714` (*#1574*) by Zortos, `555e326e2a` by cerroverb (*#1568*), `bd8f2faa9d` by Agent Studio (merged in `68e035b450` by Zortos), `aec4f97c12` by Brett Tegart (*#333*), `117ed0285f` by Hutch (*#1105*), and `fe9004db79` (*kernel: close each core's main and idle thread at shutdown*) & `01bb6bac30` (*kernel: leave the cores' main and idle threads to Shutdown when initialization fails*) by danieljesus (merged in `bedfed238a` by Zortos).
  - Added in 1.5, by Zortos: `0379f4b14b` (*#2766*, based on a change by kraibse), `7969a392c2` (*#439*, based on a change by Brandon Bunnelle), `686317dac1` (*#1771*), `fd5437067d` (*#2250*), `c6ae335b6a` (*#2725*), `bce7acdb27` (*#2608*, based on a change by Mason) and parts of `3b9dd83337` (*#2634*) and `25622da506` (*#2767*).
  - Added in 1.5, by Daniel Jesús Martín Flores: `303ca32249` (*#2995*), `960bc90046` (*#2996*), `527625167f` (*#2621*), `3ceb12fec5` (*#2623*), `cdffafcc2f` (*#2624*) and `9be47e5824` (*#3025*). By Jay (PantACRO4life): `f3c341f6cd` (*#1417*). By Luke (GoatTech-42): `85476f3100` (*#3290*), `aeba751ffc` (*#3291*) and `a00a656ccc` (*#3292*).
- Upstream emulator projects **Eglantine** (original developer **Camille LaVey**), **Eden**, **Lichii**, **yuzu**, and **Sudachi** and all their contributors (original copyright notices preserved in source files).

## License

Headchii is licensed under the **GNU General Public License v3.0 or later (`GPL-3.0-or-later`)**; see [LICENSE.txt](LICENSE.txt) and the `LICENSES/` directory.

Code written by Frizti for Fritchii—in particular the shader precompile system (`src/video_core/nx2_precompile.cpp`, `src/video_core/nx2_precompile.h`, and `src/yuzu/fritchii/precompile_gate.h`)—carries additional terms under GNU GPL v3 section 7. Those terms remain intact in [LICENSES/Fritchii-Additional-Terms.txt](LICENSES/Fritchii-Additional-Terms.txt): modified versions must be marked as changed, must retain the attribution `"Shader precompile system by Frizti (Fritchii)"`, and must not use the name `"Fritchii"` as the fork's product name.

Frizti's shader precompile recipe files (`*.nx2recipe`) are all rights reserved (see [LICENSES/Fritchii-Recipe.txt](LICENSES/Fritchii-Recipe.txt)) and are **not included** in this repository.
