# Shader precompile recipes: pipeline count notes

Notes on how many pipelines different clean-room shader precompile recipes prepare for *The Legend of Zelda: Ocarina of Time* (title ID `0400486024DEC000`, version `v131072`, cache version `54`).

**No `*.nx2recipe` files are shipped in this repository.**
- Frizti's recipe is all rights reserved under [LICENSES/Fritchii-Recipe.txt](../LICENSES/Fritchii-Recipe.txt) and requires Frizti's direct permission; it is **not included**.
- Clean-room recipes built with `nx2-precompile` are currently pending full end-to-end verification and are not included in this source release.

Counts below are reported by `nx2-precompile`. Preparation speedups and cache sizes marked `(est.)` are estimates and have not yet been measured in a full end-to-end test.

| Recipe | Prepares (records) | Graphics | Compute | Recipe file | Preparing vs baseline (est.) | Disk + infos (est.) | Driver cache (est.) | Purpose |
|---|---:|---:|---:|---:|---|---|---|---|
| `none` ("raw") | 0 | 0 | 0 | — | none | — | — | No prebuild time; everything compiles on first sight |
| `core` | 2,395 | 0 | 2,395 (2,337 recorded + 58 rebuild states, 2,312 keys) | 63,544 B | ~52x faster | ~42 MiB | ~49 MB | Targets multi-second compute stalls with minimal prebuild time |
| `core + used` | 11,265 | 8,870 (drawn in play sessions, incl. 345 mesh) | 2,395 | 647,195 B | ~11x faster | ~481 MiB | ~232 MB | Everything drawn in recorded play, nothing predicted |
| `min` | 39,293 | 35,152 | 4,141 | 1,471,391 B | ~3.2x faster | ~1.08–1.32 GiB | ~0.79 GB | All recorded + 1 predicted state per shader pair |
| `lean` | 59,615 | 55,474 | 4,141 | 1,498,589 B | ~2.1x faster | ~1.10–1.47 GiB | ~1.20 GB | All recorded + up to 2 predicted states per shader pair |
| unpruned baseline | 124,105 | 119,964 | 4,141 (incl. 58 rebuild states) | 2,266,232 B | 1x | ~2.6 GiB | — | Reference only |
| Frizti's recipe | not included | not included | not included | not included | not included | not included | not included | Not included (requires Frizti's direct permission; see `LICENSES/Fritchii-Recipe.txt`) |

## Key observations

- Across recorded clean-room caches: 13,870 distinct graphics pipelines, 2,312 compute keys (2,337 with pointer states), and 18,993 shader programs. `lean`, `min`, and the unpruned baseline each cover 13,866 of 13,870 graphics pipelines (99.97%; the 4 missing are a mesh variant skipped by the stock tool) and 2,312 of 2,312 compute keys.
- Only 13.06% of the unpruned baseline's 124,105 prepared records were drawn in recorded gameplay, and 97.33% of drawn shader pairs use a single render state—explaining why pruning loses very little coverage.
- On a held-out cache (excluded from recipe construction): `lean` covered 97.68% of all pipelines (79.31% of brand-new pipelines); `min` covered 95.33% (58.33% of brand-new pipelines).
- The 8 foliage-culling compute keys responsible for multi-second gameplay stalls are targeted across recorded and rebuild states by every recipe above except `none`, with fresh-folder state coverage verification ongoing. Without a recipe, `shader_warm` covers 0 of 8.
- Replacing the emulator executable does not force re-preparation when the shader stamp is unchanged; however, the GPU driver's own cache is keyed by executable name.
- All clean-room recipes audited with 0 pieces of game code and built without reading Frizti's recipe or any cache prepared from it.

## Open measurements

Measured preparation time, startup read time, served/missed pipeline counts, and fresh-folder gameplay stalls per clean-room recipe are not yet finalized.
