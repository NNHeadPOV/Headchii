# Shader precompile recipes

Notes and measured results for Headchii v1's independent clean-room shader precompile recipe for *The Legend of Zelda: Ocarina of Time* (title ID `0400486024DEC000`, version `v131072`, Vulkan pipeline cache version `54`).

A recipe only moves shader building to the first start; it does not change fps in play.

## Headchii v1 recipe options

| Option | Availability | Prepared pipelines | Recipe file size | SHA-256 | Public-exe prep time (warm driver cache) | Public-exe shader folder on disk | Summary |
|---|---|---:|---:|---|---|---|---|
| **Standard** | Included in release zip (`dist/recipes/0400486024dec000.nx2recipe`) | `11,266` (`8,870` g + `2,396` c; `0` failed) | `656,500` B | `ae3e1d3c7f6dab1c97908d4885d1f7ccbb80b7c4842d11aa668765acd62df066` | `7.3 s` assemble + `21.7 s` prep | `708.5 MiB` total (`663.1 MiB` across 4 prep files + `45.4 MiB` across 2 gameplay cache files) | Default shipped clean-room recipe; copied to `recipes\0400486024dec000.nx2recipe` beside `headchii.exe` at build time |
| **None** | Delete `recipes\0400486024dec000.nx2recipe` | `0` | — | — | None | — | How regular Lichii plays (no recipe; shaders compile on first sight) |

- **Public-exe measurement note**: Measured on the public `headchii.exe` build with a warm GPU driver cache (`7.3 s` assembly + `21.7 s` preparation, `11,266` kept, `0` failed; shader folder `742,919,913` B / `708.5 MiB` after 3 gameplay runs, of which `695,294,060` B / `663.1 MiB` are the 4 preparation files and `47,625,853` B / `45.4 MiB` are the 2 gameplay cache files). Cold GPU driver-cache preparation takes longer (measured at `143.8 s` on an earlier dev build below).
- **Planned larger recipes**: Larger clean-room recipes (**Wide** and **Full**) are planned as optional downloads later.
- **Fritchii's recipe is NOT included**: Fritchii 6.5's own shader precompile recipe is larger (about 120,000 prepared) and is **not included** (all rights reserved under [LICENSES/Fritchii-Recipe.txt](../LICENSES/Fritchii-Recipe.txt)).

## How to switch between Standard and None

1. **Use Standard (default)**: Already placed at `recipes\0400486024dec000.nx2recipe` beside `headchii.exe` in the release zip.
2. **Use None**: Delete `recipes\0400486024dec000.nx2recipe`.
3. **Switching**: Adding, replacing, or deleting `recipes\0400486024dec000.nx2recipe` prepares once again on the next start (or compiles on first sight for **None**).

## Clean-room provenance and verification

- **Clean-room provenance**: Built with `nx2-precompile` strictly from recorded Vulkan shader caches and the game's own ROM without ever opening, reading, copying, or converting Frizti's recipe files or any file prepared from them.
- **Verification**: Passes `nx2-precompile audit` with **0 pieces of game code** across all `68,755` programs, and passes `nx2-precompile check` with **0 replay failures** and **0 mismatched keys** both before packaging and after round-trip assembly.
- **No game code**: The emulator assembles shader code locally from the user's own game files on first run.

## Earlier dev-build measurement (Standard)

Measured earlier on an internal dev build from a fresh, empty shader directory (`Total Pipeline Count: 0`) and cold GPU driver cache namespace at the Castle Town fountain scene (Intel Core i9-14900K + NVIDIA RTX 5090, 1440p DLAA, 40 s measured run after arrival):

| Option | Recipe size | Prepared / failed | Assemble + prep time | Runtime compute recompiles | Worst load-in frame / max present hitch | Measured 40 s (`fps` / 1% / 0.1% / `>33 ms` / max) | Fast-path hits (`g` / `c` / new) | Notes |
|---|---:|---:|---:|---:|---|---|---|---|
| **Standard** (shipped) | `656,500` B (`641 KiB`) | `11,266` / **`0`** | `7.3 s` + **`143.8 s`** (`2,396` c in `63.2 s`) | **`0 ms`** | `985.5 ms` (`0.0 ms` GPU-thread pipeline builds) / `933.9 ms` hitch | `100.6` / `72.1` / `51.1` / **`0`** / `28.8 ms` | `869` g / `109` c / `2` new | `409 MB` assembled, `253 MiB` kept infos, `1.3 MB` RAM index, `~232 MB` driver cache |
| **None** | — | `0` | none | multi-second foliage stalls | multi-second stalls | — | — | How regular Lichii plays; everything compiles on first sight |

## Why Standard is shipped in the release zip

- **Eliminates both compute and graphics load-in freezes in tested scenes**: Covers all `2,312` recorded compute keys across `2,396` pointer states (including all 8 multi-state foliage-culling compute shaders and the fresh-folder Castle Town pointer state) plus all `8,870` deduplicated graphics pipelines drawn in recorded gameplay (including `345` mesh pipelines).
- **Small driver-cache footprint**: Keeps a `1.3 MB` RAM index and stays well below even a 1 GiB GPU driver cache cap so prepared pipelines are not evicted.
- **Unvisited-area tradeoff**: Because **Standard** emits `0` speculative predicted graphics states, entering a brand-new area not present in recorded gameplay compiles new graphics pipelines on first draw (mitigated by async translation and GPL), while compute foliage stalls remain covered.
- **Driver cache note**: Replacing the emulator executable does not force re-preparation when the shader stamp is unchanged, though GPU drivers generally key their own shader cache by executable filename.
