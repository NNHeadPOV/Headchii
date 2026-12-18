# Shader precompile recipes

Notes and measured results for clean-room shader precompile recipes for *The Legend of Zelda: Ocarina of Time* (title ID `0400486024DEC000`, version `v131072`, Vulkan pipeline cache version `54`).

## Included clean-room recipe

One independent clean-room recipe is included in this repository at [`dist/recipes/0400486024dec000.nx2recipe`](../dist/recipes/0400486024dec000.nx2recipe) (`core-used-v3`, `656,500` bytes, `11,266` pipelines: `8,870` graphics + `2,396` compute, SHA-256 `ae3e1d3c7f6dab1c97908d4885d1f7ccbb80b7c4842d11aa668765acd62df066`). The build copies it to `recipes/0400486024dec000.nx2recipe` beside `headchii.exe`, where the precompile system discovers it automatically on startup.

- **Clean-room provenance**: Built with `nx2-precompile` strictly from recorded Vulkan shader caches and the game's own ROM without ever opening, reading, copying, or converting Frizti's recipe files or any file prepared from them.
- **Verification**: Passes `nx2-precompile audit` with **0 pieces of game code** across all `68,755` programs, and passes `nx2-precompile check` with **0 replay failures** and **0 mismatched keys** both before packaging and after round-trip assembly.
- **Frizti's recipes are NOT included**: Frizti's shader precompile recipe files (`*.nx2recipe`) are all rights reserved under [LICENSES/Fritchii-Recipe.txt](../LICENSES/Fritchii-Recipe.txt) and require Frizti's direct permission; they are **not included**.

## Measured clean-room recipe comparison (v3)

Measured from fresh, empty shader directories (`Total Pipeline Count: 0`) and cold per-arm GPU driver cache namespaces at the Castle Town fountain scene (Intel Core i9-14900K + NVIDIA RTX 5090, 1440p DLAA, 40 s measured run after arrival):

| Clean-room recipe (v3) | Recipe size | Prepared / failed | Assemble + prep time | Runtime compute recompiles | Worst load-in frame / max present hitch | Measured 40 s (`fps` / 1% / 0.1% / `>33 ms` / max) | Fast-path hits (`g` / `c` / new) | Notes |
|---|---:|---:|---:|---:|---|---|---|---|
| **`core-used-v3` (shipped)** | `656,500` B (`641 KiB`) | `11,266` / **`0`** | `7.3 s` + **`143.8 s`** (`2,396` c in `63.2 s`) | **`0 ms`** | `985.5 ms` (`0.0 ms` GPU-thread pipeline builds) / `933.9 ms` hitch | `100.6` / `72.1` / `51.1` / **`0`** / `28.8 ms` | `869` g / `109` c / `2` new | **Shipped**: smallest freeze-free recipe (`409 MB` assembled, `253 MiB` kept infos, `1.3 MB` RAM index, `~232 MB` driver cache); `2.35x` faster first-boot prep than `min-v3` with matching Castle Town hit rate |
| `min-v3` | `1,488,601` B (`1.42 MiB`) | `39,294` / **`0`** | `8.5 s` + `337.8 s` (`4,142` c in `91.6 s`) | **`0 ms`** | `925.5 ms` (`0.0 ms` GPU-thread pipeline builds) / `923.9 ms` hitch | `105.4` / `78.9` / `63.9` / **`0`** / `20.0 ms` | `864` g / `109` c / `2` new | Recorded + 1 predicted state per unseen pair (`1,109 MB` assembled, `730 MiB` kept infos, `~0.79 GB` driver cache) |
| `lean-v3` | `1,516,652` B (`1.45 MiB`) | `59,616` / **`0`** | `17.7 s` + `~343 s` *(2 passes)* | **`0 ms`** | `1,083.0 ms` (`8.9 ms` GPU-thread pipeline builds) / `872.2 ms` hitch | `103.5` / `75.8` / `57.5` / **`0`** / `24.0 ms` | `886` g / `109` c / `2` new | Recorded + up to 2 predicted states per pair; first pass hit a driver crash inside `nvoglv64.dll` at ~33.5k/59.6k and resumed cleanly on pass 2 |
| `core-v3` | `65,378` B (`63.8 KiB`) | `2,396` / **`0`** | `5.8 s` + `59.6 s` | **`0 ms`** | `7,813.6 ms` (`220` gfx built, `7,437 ms` held) / **`7,589.8 ms` hitch** | `102.4` / `69.4` / `55.3` / `1` / `52.4 ms` | `0` g / `109` c / `892` new | Compute-only (`0` graphics): eliminates compute stalls, but live compilation of `892` graphics pipelines produces `7.8 s` + `3.8 s` load-in freezes |
| `none` ("raw") | — | `0` | none | multi-second foliage stalls | multi-second stalls | — | — | Everything compiles on first sight |
| Frizti's recipe | not included | not included | not included | not included | not included | not included | not included | Not included (all rights reserved; see `LICENSES/Fritchii-Recipe.txt`) |

## Why `core-used-v3` is shipped

- **Eliminates both compute and graphics load-in freezes**: Covers all `2,312` recorded compute keys across `2,396` pointer states (including all 8 multi-state foliage-culling compute shaders and the fresh-folder Castle Town pointer state) plus all `8,870` deduplicated graphics pipelines drawn in recorded gameplay (including `345` mesh pipelines).
- **Fast first-boot preparation & small driver-cache footprint**: Prepares `11,266` pipelines with **0 failures** in `143.8 s` (`2.35x` faster than `min-v3`), keeps a `1.3 MB` RAM index, and uses `~232 MB` in the GPU driver cache—staying well below even a 1 GiB driver cache cap so prepared pipelines are not evicted.
- **Unvisited-area tradeoff**: Because `core-used-v3` emits `0` speculative predicted graphics states, entering a brand-new area not present in recorded gameplay compiles new graphics pipelines on first draw (mitigated by async translation and GPL), while compute foliage stalls remain covered.
- **No game code**: Audited at `0` pieces of game code (`nx2-precompile audit`); the emulator assembles shader code locally from the user's own game files on first run.
- **Driver cache note**: Replacing the emulator executable does not force re-preparation when the shader stamp is unchanged, though GPU drivers generally key their own shader cache by executable filename.
