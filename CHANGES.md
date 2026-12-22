# Headchii changes

<!-- Before each release, check each linked PR on zortos293/Lichii, including older open PRs.
Update the date and status in this log and the README. Link each new submission.
Only mark a PR merged when GitHub confirms the merge. Distinguish related implementations. -->

## v1.4

### Texture decoding

- With the game stopped, open **Settings > Graphics > Advanced > ASTC Decoding Method**. Choose **CPU**, **GPU**, **CPU Asynchronous** or **CPU Asynchronous V2**. GPU remains the default. Existing settings keep their meaning.
- **CPU Asynchronous V2** finishes each new texture before displaying it to prevent characters appearing black while textures load. The worker count scales with your CPU. Try **BC3** under **ASTC Recompression Method**.
- V2 speeds up solid-colour blocks and 5x5 ASTC textures on supported CPUs. The workers share one queue and process textures in the order the graphics thread needs them.
- See [Choosing an ASTC texture decoder](README.md#choosing-an-astc-texture-decoder) for a starting point on your PC.

### Graphics programs and picture fixes

- For *Ocarina of Time*, Headchii prepares selected graphics and compute programs during startup. A later request reuses a prepared program when the live request matches. A listed compute program can keep up to three prepared versions. A missing or mismatched program still builds in the usual way.
- When Headchii converts a 3D texture with more than one mip level, each mip keeps every depth slice. This applies when ASTC is converted with recompression off, and when a compressed texture is converted on the CPU.

### Shutdown and OpenGL

- When Headchii closes, the texture decode thread stops before its work data is freed.
- OpenGL texture uploads flush the bytes that were written.

On December 22, 2026, Lichii merged four changes that Headchii already included.

- [#3695](https://github.com/zortos293/Lichii/pull/3695) and [#3698](https://github.com/zortos293/Lichii/pull/3698) speed up reciprocal and reciprocal square root estimates in the CPU recompiler.
- [#3656](https://github.com/zortos293/Lichii/pull/3656) avoids waking the host timer when a callback reschedules itself.
- [#3655](https://github.com/zortos293/Lichii/pull/3655) skips address lookups when compute diagnostics are off.

Later that day, Lichii also merged our changes to [CPU ASTC decoding](https://github.com/zortos293/Lichii/pull/3722) and [BC1 and BC3 recompression](https://github.com/zortos293/Lichii/pull/3723).

Lichii also merged five related CPU recompiler changes on December 22. [#3675](https://github.com/zortos293/Lichii/pull/3675), [#3679](https://github.com/zortos293/Lichii/pull/3679) and [#3682](https://github.com/zortos293/Lichii/pull/3682) reuse floating-point comparisons for branches and selections. [#3687](https://github.com/zortos293/Lichii/pull/3687) and [#3688](https://github.com/zortos293/Lichii/pull/3688) cover vector comparisons and how vector minimum and maximum operations handle NaNs on x64. Headchii has its own implementations.

## v1.3

The Windows x64 build uses a new profile trained on loading, Castle Town, the fountain, Hyrule Field and combat. The shader recipe and cache version are unchanged from 1.2.

### Graphics processing

- **Testing in Headchii.** GPUBack validates a batch of constant-buffer writes and sends it directly to the graphics engine. When optional tracking is off, GPUBack chooses a shorter replay loop once per batch.
- **Adapted from Lichii.** Desktop Vulkan stops checking a disabled vertex stream after dropping its binding. The scan still picks up later slots marked during the same pass. This combines [DuskDarf1’s merged PR #2215](https://github.com/zortos293/Lichii/pull/2215) with [Zortos’s stream scan](https://github.com/zortos293/Lichii/commit/c96f32983a01f2b0f8b29eacec6200fc61e6a54f).

### CPU recompiler

All nine changes below are included in Headchii 1.3. We checked the Lichii pull requests on December 22, 2026. “Merged” means the change reached Lichii’s `nx2` branch. It may take longer to appear in a release.

| Change in Headchii | Lichii PR |
| --- | --- |
| Encode signed 32-bit constants directly in 64-bit additions and subtractions. | [Open #3680](https://github.com/zortos293/Lichii/pull/3680) |
| Reuse arithmetic flags when setting a register to zero or one with `CSET`. | [Open #3681](https://github.com/zortos293/Lichii/pull/3681) |
| Skip redundant clearing of upper vector lanes in default-NaN mode. | [Open #3683](https://github.com/zortos293/Lichii/pull/3683) |
| Use shorter instructions for bit masks that fit in the low 32 bits. | [Open #3699](https://github.com/zortos293/Lichii/pull/3699) |
| Prevent unused lanes from reporting an invalid operation during two-lane division. | [Open #3693](https://github.com/zortos293/Lichii/pull/3693) |
| Keep skipped conditional comparisons from raising floating-point exceptions. | [Open #3694](https://github.com/zortos293/Lichii/pull/3694) |
| Prevent unused lanes from reporting division by zero during reciprocal and reciprocal square root estimates. | [Open #3697](https://github.com/zortos293/Lichii/pull/3697) |
| Use the reciprocal table directly when the input and estimate are normal numbers. | [Merged #3695](https://github.com/zortos293/Lichii/pull/3695) |
| Use the reciprocal square root table directly for positive normal inputs. | [Merged #3698](https://github.com/zortos293/Lichii/pull/3698) |

## v1.2

- Rebalanced the shared x64 A64 JIT cache for compact links at 512 MiB and above. The default cache now reserves 384 MiB for far code and 128 MiB for near code. This leaves more room for recovery code and exit stubs before every core has to recompile. The total reservation stays the same, though keeping more translated code can increase physical memory use. Lichii took a different approach in [#3658](https://github.com/zortos293/Lichii/pull/3658), merged on 2026-12-20. When only the far region fills, it keeps existing blocks and places new recovery code in the near region.
- Emit a single x64 comparison when its 64-bit constant fits a signed 32-bit immediate. Wider constants still use a temporary register. [Lichii PR #3659](https://github.com/zortos293/Lichii/pull/3659) remains open as of December 22, 2026.
- Expanded the Ocarina of Time shader recipe from 13,514 to 14,124 records. Replace the recipe when updating. Existing caches remain usable.

## v1.1

- Added a searchable library, refreshed loading and shader preparation screens, and kept the performance strip and classic home option. The layout takes inspiration from Lichii Spotlight. Tools & help includes the Headchii Discord link.
- Added optional Vulkan HDR10 and scRGB output with monitor detection, calibration and SDR fallback. HDR defaults to Off. Based on Lichii [Merged #1326](https://github.com/zortos293/Lichii/pull/1326), [Merged #2176](https://github.com/zortos293/Lichii/pull/2176), [Merged #2533](https://github.com/zortos293/Lichii/pull/2533) and [Merged #2679](https://github.com/zortos293/Lichii/pull/2679). Thanks to Zortos, Carlos Lopez, Julius Bairaktaris, Amir Tarbiyat, ForgottenNomad31, Takoroka, duck912 and the upstream contributors for the presentation, conversion and display service work.
- Updated DLSS Super Resolution installation and restart handling based on Lichii [Merged #1753](https://github.com/zortos293/Lichii/pull/1753) by Zortos and contributors, reported by marcochiusso-lgtm. Frame generation remains outside this installer.
- Expanded the [OoT recipe](docs/RECIPES.md) for static vertex input. Vulkan can now prepare compatible mesh records on these devices and restores vertex strides after emulated mesh draws.
- Fixed rescaling data ownership when copying Vulkan descriptors, guarded texture-cache budgets on small heaps, and improved compatibility with devices missing last-vertex or color-write controls.
- Reuse up to 2,048 graphics pipeline libraries during precompilation on supported devices. Set `HEADCHI_PRECOMPILE_GPL_LRU=0` to disable this reuse.
- New configurations use Headchii for fallback names. Saved custom names are preserved.
- Fixed an asynchronous CPU texture decoding bug present in Fritchii 6.5 that could let an older texture overwrite a newer one. Recoverable memory failures now trigger retries, including when a decoded texture is waiting to upload. Thanks to the Lichii contributors for [the merged decoder allocation fix #2744](https://github.com/zortos293/Lichii/pull/2744).
- Fixed the first upload of partially populated Vulkan images, preserved pending texture layers across failed uploads, and kept temporary GPU resources alive until submitted work finishes.
- Corrected stale buffer mappings when a GPU address is reused and improved synchronization for texture uploads and clears.

### Compatibility notes

The [missing scenery reported on Radeon RX 570](https://github.com/NNHeadPOV/Headchii/issues/1) improved in tests on an RTX 5090 configured to reproduce several RX 570 limits. Confirmation on physical RX 570 hardware is still pending.

White flashes can appear on moss and grass in Hyrule Field when mesh shaders run through the compute fallback. We reproduced this in both Fritchii 6.5 and Headchii. Leave **Mesh Shaders** on **Automatic** so Headchii can use native support where available.

## v1 changes against Fritchii v6.5

Public release **Headchii v1**.

Base: Fritchii tag `fritchii-v6.5`, commit `61fa4fdda878f80337f538ead46ec6289e751a9c` (2026-11-21). License: `GPL-3.0-or-later` (with Fritchii's GPLv3 section 7 additional terms intact in [LICENSES/Fritchii-Additional-Terms.txt](LICENSES/Fritchii-Additional-Terms.txt)).

All upstream attributions are kept intact: **"Shader precompile system by Frizti (Fritchii)"**, **"Dynamic FPS by Dark"** (thank you to Dark, Eglantine developer, for Dynamic FPS and for allowing forks to use it with credit), and Lichii pull request numbers and authors for every ported change.

## Foundation changes

| Change | What it does | Origin / Credit | Notes |
|---|---|---|---|
| Windows SegmentHeap manifest & build fixes | Embeds `dist/yuzu.manifest` as `RT_MANIFEST` ID 1 with `/MANIFEST:NO`, inline DPI/longPathAware settings, and `SegmentHeap` (Windows 10 2004+); adds `_USE_STD_VECTOR_ALGORITHMS=0` for `storage_buffer_addr` under MSVC 14.51+ STL + clang-cl; disables Steam's Fossilize Vulkan layer in `dist/nx2_switches.txt`; adds `frame_history` debug endpoint and unit-test compile fixes | Headchii | Manifest verified single `RT_MANIFEST` ID 1 with `SegmentHeap`; `frame_history` unit test passed |
| Fencing thread teardown ordering | Synchronizes fencing thread stop under wait guard and stops fencing thread before derived Vulkan `FenceManager` teardown | Lichii `92b5580bea` (Daniel Jesús Martín Flores, *video_core: stop the fencing thread before a fence manager's derived part is gone (#2619)*) & `2f54434916` (Zortos, *video_core: synchronize fence thread stop with its wait (#2609)*) | Prevents close hangs and pure-virtual teardown crashes |
| Query cache `StableSlots` safety | Replaces `std::deque` with `StableSlots` in query cache (`slot_queries`, `bank_pool`) for concurrent fencing-thread safety | Lichii `cf3f547d8a` (Daniel Jesús Martín Flores, *query_cache: keep queries and banks in place for the fencing thread (#2627)*) | Fixes occlusion query race |
| Ocarina BGM on sound-gate skipped frames | Runs Ocarina BGM objects on high-refresh sound gate skipped frames (with updated `builtin_patches` unit test) | Lichii `00764b489c` (win, *patch_manager: run Ocarina's BGM objects on the sound gate's skipped frames*, merged in `80f0c401db` by Zortos); Dynamic FPS by Dark | Fixes stuck battle music above 60 fps |
| TAS & shutdown/boot crash fixes | Narrows TAS close race in `bootmanager.cpp`, adds Vulkan scheduler null-chunk guard, GPU split composite race/wake/stop fixes, uniform stream ring slack fix, and main-window close-order fix | Headchii | Eliminates startup and exit crashes |
| Host zstd (modes 1–2) | Adds host-side zstd decompression routines and piece-commit support behind `FRITCHII_HOST_ZSTD` | Headchii | Off by default (`0`) |
| PGO shutdown profile dump | Adds `Common::ShutdownWatch::DumpPgoProfileAtStop()` guarded by `#ifdef HEADCHI_PGO_GEN` | Headchii | Compiled out unless `HEADCHI_PGO_MODE=GENERATE` |
| Favored-cores pinning | Adds opt-in hybrid-CPU thread pinning (`FRITCHII_PIN_FAVORED`) | Headchii | Off by default (`0`) |
| Constant-buffer counting reduction | Cuts redundant constant-buffer counting work on the GPU engine thread | Headchii | Always on |
| Blue UI theme & PNG icons | Blue Qt theme stylesheet and PNG toolbar/sidebar icons so static Qt builds render without QtSvg | Headchii | Always on |

## Translator, kernel, and graphics changes

### Branding & UI
- Full user-facing rename to **Headchii** while keeping all Frizti/Fritchii and Dark credits intact; isolated `%APPDATA%\headchii` / `$XDG_*_HOME/headchii` profile directory; native switch parser verified across 143 checks (16 cases).

### ARM64-to-x86-64 translator (Dynarmic)
- **8 core translator optimizations** (enabled by default in `dist/nx2_switches.txt`):
  - `HEADCHI_JIT_REGALLOC_NOSPILL=1`: keep working values in free GPRs/scratch instead of spilling to stack.
  - `HEADCHI_JIT_ZEXT=1`: elide redundant 32-bit zero-extensions.
  - `HEADCHI_JIT_FLAGS=1`: reuse live host x86-64 condition flags across guest NZCV ops.
  - `HEADCHI_JIT_LDP_OFFSET=1`: emit independent base+offset IR for `LDP`/`STP` pairs.
  - `HEADCHI_JIT_NATIVE_LSE=1`: lower ARM64 LSE atomics to native x86-64 atomic instructions.
  - `HEADCHI_JIT_FOLD_DISP=1`: fold constant address displacements into memory operands.
  - `HEADCHI_JIT_SCALAR_FP_XMM=1`: keep scalar floating-point operations in XMM registers.
  - `HEADCHI_JIT_VEC_FP_AVX2=1`: accelerate vector floating-point operations with AVX (SSE fallback when unavailable).
- **2 additional translator optimizations** (enabled by default in `dist/nx2_switches.txt`):
  - `HEADCHI_JIT_VEC_GETSET=1`: optimize vector element get/set operations.
  - `HEADCHI_JIT_FCMP_FUSE=1`: fuse XMM `FCMP`/`FCMPE` with `FCSEL` and branches using AVX `vcmpss`/`vcmpsd` + `vblendvps`/`vblendvpd` (SSE2 fallback when unavailable).
- **3 Lichii translator ports** (enabled by default in `dist/nx2_switches.txt`):
  - `HEADCHI_JIT_DISPATCH_4WAY=1`: 4-way set-associative 1 MiB fast dispatch table — port of Lichii `aab5393019` (Zortos, *dynarmic: x86-64 code generation from #831 (host call/ret, live flags, address folding, cold code) (#1531)*) and `8ff6f22848` (Zortos, *perf(common,core,dynarmic,shader_recompiler): port PR #3166 common/core, shared x64 JIT, LSE atomics & HMMA K=8*). Verified across 160,000 differential block cases (0 mismatches).
  - `HEADCHI_JIT_LOCKFREE_CLREX=1`: lock-free `ExclusiveMonitor::ClearProcessor` — port of Lichii `8ff6f22848` (Zortos, *perf(common,core,dynarmic,shader_recompiler): port PR #3166 common/core, shared x64 JIT, LSE atomics & HMMA K=8*) and `d6b380ff1b` (Zortos, *fix: address all 6 CodeRabbit review findings from #3514*, merged in `07bdba2888` after `e789e0a010`). Verified across 4.8M+ concurrency/atomic stress ops (0 mismatches).
  - `HEADCHI_JIT_HOST_CALL_RETURN=1`: native host `call`/`ret` with 32-entry RSB and runtime FPCR verification — port of Lichii `aab5393019` (Zortos, *dynarmic: x86-64 code generation from #831 (host call/ret, live flags, address folding, cold code) (#1531)*) and `115ab2b87b` (Zortos, *dynarmic arm64: share fastmem fault records across cores, fix stale RSB returns after a cache clear (#1861)*). Verified across 12/12 matrix configs and adversarial differential oracle checks (0 mismatches).
- **Opt-in translator switches (off by default)**:
  - `HEADCHI_JIT_HOT_FIRST=0`: tied in 3-pair fountain test (`91.2` vs `90.9` fps).
  - `HEADCHI_JIT_SDK_NATIVE=0`: native fast paths for common guest SDK routines; live fps not measured.

### Scheduler, timing, kernel, and memory
- **3 verified scheduler/timing switches** (enabled by default in `dist/nx2_switches.txt`):
  - `HEADCHI_FAST_CORE_WAKE=1`: faster idle emulated CPU core wake.
  - `HEADCHI_FAST_SWITCH=1`: lighter guest thread context switching.
  - `HEADCHI_TIMER_FIX=1`: fixes a `CoreTiming` bug where short sleeps could wake up to ~0.58 ms late.
- **Always-on Lichii stability and correctness ports**:
  - Syncpoint slot reuse race fix — Lichii `eec4e96443` by RomainROCH (*nx2_gsv: join an old syncpoint action before reusing its slot (#2746)*).
  - Read-download fencing thread deadlock fix — Lichii `9701b9ca2d` by Liam McFadden (*video_core: don't wait for unfinished reads while popping fences (#2536)*).
  - Memory, dirty-tracking, range-map, and GPU VA fixes — Lichii `5e428570d2` (*#1586*), `26bf0e1131` (*#1591*), `58e418db65` (*#1783*), `ae4ea4d430` (*#1896/#1911*), `4e9c4cb4a1` (*#435*) by Zortos; `5c77177805` (*#1794*) by RomainROCH; `555e326e2a` (*#1568*) by cerroverb; `bd8f2faa9d` by Agent Studio (*common/range_map: ignore empty and inverted ranges in Map*, merged in `68e035b450` by Zortos); `aec4f97c12` (*#333*) by Brett Tegart.
  - Kernel, IPC, and ThreadWorker fixes — Lichii `117ed0285f` (*#1105*) by Hutch; `fe9004db79` (*kernel: close each core's main and idle thread at shutdown*) & `01bb6bac30` (*kernel: leave the cores' main and idle threads to Shutdown when initialization fails*) by danieljesus (merged in `bedfed238a` by Zortos); `57f54fbc6a` (*#1802*) and `eadb9c5714` (*#1574*) by Zortos.
- **Opt-in kernel/memory switches (off by default)**:
  - `HEADCHI_MEM_FAST=0` (adapted from Lichii `8ff6f22848` *port PR #3166 common/core, shared x64 JIT, LSE atomics & HMMA K=8*, `0f13dd08c9` *#3206*, and `c8aa9e0a82` *#3300* by Zortos): verification mode passed 21.0M checks with 0 mismatches; standalone fps not measured.
  - `HEADCHI_SVC_RETURN=0`, `HEADCHI_SVC_TRACE_GUARD=0`, `HEADCHI_HARDWARE_CANCEL=0`, `HEADCHI_TIMER_ARM=0`, `HEADCHI_TIMER_SELF_WAKE=0`, `HEADCHI_TIMER_WAITPKG=0`: passed verification checks with 0 mismatches; bundled 5-round fountain test tied (`96.45` vs `96.74` fps).
  - Diagnostic-only switches (off by default): `HEADCHI_TIMER_STATS`, `HEADCHI_SLEEP_REQUESTS`, `HEADCHI_SLEEP_CALLER`, `HEADCHI_SCHED_TRACE`, `HEADCHI_IPC_PATH`.

### Graphics, Vulkan, and GPU split
- **5 verified graphics switches** (enabled by default in `dist/nx2_switches.txt`):
  - `HEADCHI_CARD_COPIES=2`, `HEADCHI_CARD_DISPATCH=2`: batched GPU buffer copies and grouped compute dispatch barriers (card busy `9.01 -> 8.08 ms`, barriers `2,536 -> 1,467` per frame, 0 hazards).
  - `HEADCHI_R_LEAN_CMD=1`, `HEADCHI_R_LEAN_VIEWS=1`: leaner render-thread command and descriptor/view handling.
  - `HEADCHI_SUBMIT_LEAN=2`: leaner Vulkan queue submissions (`5,416 -> 3,266` submits/s in check).
- **Always-on GPU split hardening**: channel bind, restart, and shutdown final flush hardening.
- **Opt-in graphics/diagnostic switches (off by default)**:
  - `HEADCHI_R_LEAN_STATE=0`: audit passed 10.75M draws with 0 mismatches and clean visuals, but 5-round fountain test showed `-2.2 fps` (`94.52` vs `96.74` fps); kept off.
  - `HEADCHI_CARD_PASS_END=0`: `8.93` vs `9.01 ms` card busy (negligible; kept off).
  - `HEADCHI_PAR_DRAW=0`, `HEADCHI_ESPLIT_SLOTS=0`, `HEADCHI_ESPLIT_PACK=0`, `HEADCHI_GEOM_SAME=0`, `HEADCHI_COMPUTE_PUSH=0`, `HEADCHI_COMPUTE_VIEW=0`, `HEADCHI_SYNCPT_FAST=0`, `HEADCHI_GATHER_SCRATCH=0`, `HEADCHI_QMD_SIGNAL=0`, `HEADCHI_FRONT_TRACE=0`: kept off by default.
  - Diagnostics: `HEADCHI_GPU_PASSES`, `HEADCHI_COMPUTE_PARTS`, `HEADCHI_R_DRY`, `HEADCHI_SUBMITS`, `HEADCHI_F3_EVENTS`, `HEADCHI_F3_CONTROL`, `HEADCHI_FRONT_PILOT110`.

## Shipped defaults & portable build options
- Enabled the 21 verified switches in `dist/nx2_switches.txt` with one-line descriptions.
- Made `EDEN_NX2_TC_CEILING_MIB=0` commented-out opt-in so GPUs with 16 GB or less VRAM retain the safe 7680 MiB cap.
- Added portable Windows x64 runtime/build safeguards (adaptive core placement, copy-batch hazard fallback, generic x64 CPU target with optional native tuning, and direct `clang-cl` profiling runtime linking).
- Added path-cleaned `headchii-oot.profdata` (19,903 functions, zero local paths or usernames) + `localize-profile.py`, plus `BUILDING.md` and `PGO-TRAINING.md`.
- Removed upstream Fritchii/Lichii GitHub Actions workflows so pushes or issues on a public fork do not trigger upstream automation.

## Measured progression (single PC: i9-14900K + RTX 5090, 1440p DLAA, Castle Town fountain)

*All figures below are from one machine running Ocarina of Time; not tested on other hardware or games.*

- **Headchii v1 vs Fritchii v6.5 (Max Resolution on in both builds, 5 paired rounds)**: Headchii v1: **`101.4 fps` / `75.5` 1% low**; Fritchii v6.5: `88.9 fps` / `65.6` 1% low (**`+14.0%` fps, `+15.1%` 1% low**; exact averages `101.37` / `75.51` vs `88.94` / `65.61`).

## Tested and dropped (not enabled)

- Hard per-thread guest core pinning (`HEADCHI_GUEST_PIN=2/3`, `ONEF_PIN=3`, `GPU_SIBLINGS_FREE=2`): `-2.2` to `-10 fps` regression.
- `HEADCHI_SYNC_LEAN=3`, `HEADCHI_TEX_TICK=1`: no gain (`99.6` vs `100.4 fps`).
- `FRITCHII_JIT_UNSAFE_EXTRA=2` / `EDEN_NX2_EXP98=1`: no gain (`90.7` / `90.6` vs `91.5 fps`).
- `FRITCHII_OCCLUSION_VISIBLE`: breaks rendering; never enabled.
