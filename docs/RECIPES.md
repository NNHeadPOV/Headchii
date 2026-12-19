# Shader precompile recipes

Notes and measured results for Headchii v1's independent clean-room shader precompile recipe for *The Legend of Zelda: Ocarina of Time* (title ID `0400486024DEC000`, version `v131072`, Vulkan pipeline cache version `54`).

The recipe moves shader building earlier to reduce first-visit stalls. We found no clear change in FPS during the three measured fountain rounds.

## Headchii v1 recipe options

| Option | Availability | Pipelines prepared | Recipe file size | SHA-256 | Public-exe prep time (driver cache left as-is) | Public-exe shader folder on disk | Summary |
|---|---|---:|---:|---|---|---|---|
| **Standard** | Included in release zip (`dist/recipes/0400486024dec000.nx2recipe`) | `11,266` (`8,870` g + `2,396` c; `0` failed) | `656,500` B | `ae3e1d3c7f6dab1c97908d4885d1f7ccbb80b7c4842d11aa668765acd62df066` | `7.3 s` assembly + `21.7 s` preparation (`29.0 s` total); subsequent launches reuse prepared shaders | `708.5 MiB` total (`663.1 MiB` across 4 prep files + `45.4 MiB` across 2 gameplay cache files) | Default shipped clean-room recipe; copied to `recipes\0400486024dec000.nx2recipe` beside `headchii.exe` at build time |
| **None** | Delete `recipes\0400486024dec000.nx2recipe` | `0` | — | — | No recipe preparation. | Gameplay shader cache populated during play | How regular Lichii plays (no recipe; shaders compile on first sight) |

- **Public-exe measurement note**: Measured on the public `headchii.exe` build with the driver cache left as-is (`7.3 s` assembly + `21.7 s` preparation = `29.0 s` total; actual arrival `68.6 s` with Standard vs `39.0 s` without; `11,266` kept, `0` failed; shader folder `742,919,913` B / `708.5 MiB` after 3 gameplay runs, of which `695,294,060` B / `663.1 MiB` are the 4 preparation files and `47,625,853` B / `45.4 MiB` are the 2 gameplay cache files). Cold empty-driver-cache preparation takes longer (see the cold empty-driver-cache measurements below).
- **Planned larger recipes**: Larger clean-room recipes (**Wide**, `39,294` pipelines prepared, and **Full**, `59,616` pipelines prepared) are planned as optional downloads later.
- **Fritchii's recipe is NOT included**: Fritchii 6.5's own shader precompile recipe is larger (about 120,000 prepared) and is **not included** (all rights reserved under [LICENSES/Fritchii-Recipe.txt](../LICENSES/Fritchii-Recipe.txt)).

## Checking shader preparation

Wait for the preparation window to close on its own. **Play now** continues preparation in the background. Pressing Escape or closing the window has the same effect. The first visit to an area can then pause for several seconds or longer.

In the log for that launch, search for `Precompiled pipelines:` and the line containing `prepared`, `failed` and `skipped`. Progress counts the entries checked. A completed pass can still leave graphics pipelines to build during play.

- **In the disk cache** means Headchii already knows that key.
- **For another device** means the recorded graphics state differs from what this device can use. Keep the entire `Precompiled pipelines for another device` line, including the feature names in parentheses. A single record can have several differences.
- **Not reached** counts entries the pass did not get to.

If scenery is still missing after preparation finishes, please [report the problem](https://github.com/NNHeadPOV/Headchii/issues) with the build, GPU and driver, game version, location, resolution and a screenshot. Attach the log from that launch with personal paths redacted. Include any `VRAM budget control`, `Lost contents` and GPU breadcrumb messages. Keep your caches for comparison. You do not need to upload them, a save file or game data.

## How to switch between Standard and None

1. **Use Standard (default)**: Already placed at `recipes\0400486024dec000.nx2recipe` beside `headchii.exe` in the release zip.
2. **Use None**: Delete `recipes\0400486024dec000.nx2recipe`.
3. **Switching**: Adding, replacing, or deleting `recipes\0400486024dec000.nx2recipe` prepares once again on the next start (or compiles on first sight for **None**).

## Clean-room provenance and verification

- **Clean-room provenance**: Built with `nx2-precompile` strictly from recorded Vulkan shader caches and the game's own ROM without ever opening, reading, copying, or converting Frizti's recipe files or any file prepared from them.
- **Verification**: Passes `nx2-precompile audit` with **0 pieces of game code** across all `68,755` programs, and passes `nx2-precompile check` with **0 replay failures** and **0 mismatched keys** both before packaging and after round-trip assembly.
- **No game code**: The emulator assembles shader code locally from the user's own game files on first run.

## Cold empty-driver-cache measurements

The cold empty-driver-cache preparation times below were measured from fresh, empty shader directories (`Total Pipeline Count: 0`) and empty GPU driver-cache namespaces on one PC (Intel Core i9-14900K + NVIDIA RTX 5090, 1440p DLAA, Castle Town fountain scene).

| Option | Availability | Pipelines prepared / failed | Cold prep time (empty driver cache) | Runtime compute recompiles | Coverage & notes |
|---|---|---:|---:|---:|---|
| **Standard** | **Included in release zip** | `11,266` / **`0`** | `7.3 s` assembly + **`143.8 s`** preparation (`151.1 s` total) | **`0 ms`** *(timed gameplay)* | Recorded gameplay graphics pipelines and recorded compute states (`8,870` graphics, including `345` mesh, + `2,396` compute); `985.5 ms` worst load-in frame (`933.9 ms` hitch), `100.6` fps / `72.1` 1% / `51.1` 0.1% / `0` >33 ms over 40 s (`869` g / `109` c / `2` new); `409 MB` assembled, `253 MiB` kept infos, `1.3 MB` RAM index, about `0.23 GB` estimated driver-cache use |
| **Wide** | Planned optional download | `39,294` / **`0`** | `8.5 s` assembly + **`337.8 s`** preparation (`346.3 s` total) | **`0 ms`** *(timed gameplay)* | More recorded pipelines plus up to one predicted graphics variant per eligible pipeline |
| **Full** | Planned optional download | `59,616` / **`0`** *(finished work)* | `17.7 s` assembly + **about `343 s`** preparation across two attempts (crash and resume at `33,056`) | **`0 ms`** *(timed gameplay)* | More recorded pipelines plus up to two predicted graphics variants per eligible non-mesh pipeline and up to one for mesh (about half of Fritchii 6.5's ~120,000 prepared pipelines) |
| **None** | Delete `recipes\0400486024dec000.nx2recipe` | `0` | No recipe preparation. | multi-second foliage stalls | How regular Lichii plays; gameplay shader cache populated during play |

## Why Standard is shipped in the release zip

- **Reduces load-in stalls in tested scenes**: In one Castle Town fountain first-launch comparison on Headchii v1, the worst load-in GPU frame was `1.4 s` with Standard and `3.4 s` without. The recipe run avoided the `2.75 s` foliage compute wait seen in the bare run. Standard covers all `2,312` recorded compute keys across `2,396` pointer states (including all eight foliage-culling compute keys, seven multi-state and one single-state, and the fresh-folder Castle Town pointer state) plus all `8,870` deduplicated graphics pipelines drawn in recorded gameplay (including `345` mesh pipelines).
- **Small cache footprint**: Measured `1.3 MB` RAM index. Estimated driver-cache use is about `0.23 GB`. The driver cache is shared across apps.
- **Unvisited-area tradeoff**: Because **Standard** emits `0` speculative predicted graphics states, entering a brand-new area not present in recorded gameplay compiles new graphics pipelines on first draw (mitigated by async translation and GPL), while compute foliage stalls remain covered.
- **Driver cache note**: Replacing the emulator executable does not force re-preparation when the shader stamp is unchanged, though GPU drivers generally key their own shader cache by executable filename.
