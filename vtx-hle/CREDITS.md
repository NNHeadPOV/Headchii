# VTX-HLE credits and licenses

VTX-HLE by Vortex727 (https://github.com/Vortex727/FUKKO)

FUKKO by Vortex727 (https://github.com/Vortex727/FUKKO)

Copyright (C) 2026 Vortex727 (https://github.com/Vortex727) and the FUKKO contributors.

The Lichii port adapts the NVN bridge, command recorder, Vulkan replay and their dependencies from [Eglantine `ac249ccfedcb33022eb8c3a49289e7696c9ef9ce`](https://github.com/Eglantine-Community/Eglantine/tree/ac249ccfedcb33022eb8c3a49289e7696c9ef9ce) for [Lichii `41a81a5edb`](https://github.com/zortos293/lichii/commit/41a81a5edbc0961693f99157d4e970538b51f620). Lichii began adapting the code on 2026-12-26. This is a modified version, not an upstream release. The source is the pinned `nx2-experimental` tree, not the tip of either branch.

## Attribution and redistribution

The FUKKO code is GPL-3.0-or-later with the attribution term in [NOTICE](NOTICE). Keep that file unchanged with every copy of the work. Include both Vortex727 credit lines above in each commit message that brings in FUKKO or VTX-HLE work, including a squash commit, and in the release notes or documentation of every release containing it. This applies to adapted support code as well as the renderer. Git co-author trailers do not replace the two lines.

Keep the original file notices, license identifiers and disclaimers. Identify modifications and their dates. Distribute the GPL text with the work and provide the matching Corresponding Source under GPLv3 section 6 when distributing binaries. Carry the third-party notices below with source and binary packages. An SPDX expression with `AND` requires all the named licenses.

## Source history

The [original notice](https://github.com/Eglantine-Community/Eglantine/blob/ac249ccfedcb33022eb8c3a49289e7696c9ef9ce/vtx-hle/NOTICE) and [upstream credits](https://github.com/Eglantine-Community/Eglantine/blob/ac249ccfedcb33022eb8c3a49289e7696c9ef9ce/vtx-hle/README.md#credits) cover the original work. These are selected Eglantine changes behind the port:

| Contributor | Work and source |
|---|---|
| Vortex727, Duck912 | Vortex727 developed VTX-HLE in FUKKO. Duck912 ported it through ShiftX2 and contributed uniform snapshots, texture coherency, overlap handling and presentation fixes. [Bridge, recorder and replay](https://github.com/Eglantine-Community/Eglantine/commit/9099c3c686c89ca8c12cae1087ab8a16c976dc7a), [shader support](https://github.com/Eglantine-Community/Eglantine/commit/c4efa16f10), [Vulkan support](https://github.com/Eglantine-Community/Eglantine/commit/2769464a68), [dispatch](https://github.com/Eglantine-Community/Eglantine/commit/5057c13a27), [page tracker](https://github.com/Eglantine-Community/Eglantine/commit/e9a2a64736), [per-game setting](https://github.com/Eglantine-Community/Eglantine/commit/6ad28c1214). |
| Vortex727, Duck912, PastaLaPate, Mcm190 | On 2026-12-27 Lichii adapted the pinned [spatial NDSR replacement](https://github.com/Eglantine-Community/Eglantine/blob/ac249ccfedcb33022eb8c3a49289e7696c9ef9ce/src/video_core/renderer_vulkan/nvn/nvn_upscale.cpp#L903-L956) and [FSR1 recorder](https://github.com/Eglantine-Community/Eglantine/commit/2769464a68) to use Lichii's FSR shaders and replay output pass. See [sRGB decode](https://github.com/Eglantine-Community/Eglantine/commit/407094352c) and [already upscaled inputs](https://github.com/Eglantine-Community/Eglantine/commit/a0a72b96d4). |
| rdenno | Eglantine integration [Eglantine#913](https://github.com/Eglantine-Community/Eglantine/pull/913), replay and VRAM [Eglantine#948](https://github.com/Eglantine-Community/Eglantine/pull/948), presentation [Eglantine#1201](https://github.com/Eglantine-Community/Eglantine/pull/1201) and process memory [Eglantine#1203](https://github.com/Eglantine-Community/Eglantine/pull/1203). Later fixes include storage texel buffers, layered targets, dispatch ordering, paired handles, vertex limits, shader-code pools, split views, partial levels and stencil reads. See [Eglantine#1310](https://github.com/Eglantine-Community/Eglantine/pull/1310), [1311](https://github.com/Eglantine-Community/Eglantine/pull/1311), [1312](https://github.com/Eglantine-Community/Eglantine/pull/1312), [1313](https://github.com/Eglantine-Community/Eglantine/pull/1313), [1324](https://github.com/Eglantine-Community/Eglantine/pull/1324), [1332](https://github.com/Eglantine-Community/Eglantine/pull/1332), [1333](https://github.com/Eglantine-Community/Eglantine/pull/1333), [1334](https://github.com/Eglantine-Community/Eglantine/pull/1334), [1335](https://github.com/Eglantine-Community/Eglantine/pull/1335) and [1339](https://github.com/Eglantine-Community/Eglantine/pull/1339). |
| snowstormxd | [Pacing and recorder batching](https://github.com/Eglantine-Community/Eglantine/commit/437a13e7332c3963e2fa007415e91664011d15b2), [page tracking](https://github.com/Eglantine-Community/Eglantine/commit/04e13052), [ASTC uploads](https://github.com/Eglantine-Community/Eglantine/commit/a943ffde) and [replay scheduling](https://github.com/Eglantine-Community/Eglantine/commit/ba37fbf8). |
| nowhere02, kraibse | [Replay, memory and shader work](https://github.com/Eglantine-Community/Eglantine/pull/958), [dispatch and mesh arguments](https://github.com/Eglantine-Community/Eglantine/commit/253d52be), [texture overlap handling](https://github.com/Eglantine-Community/Eglantine/commit/feb1a5c5). |
| AManWithAPlan (A-Man-With-A-Plan-dev), PastaLaPate | [Split pool imports](https://github.com/Eglantine-Community/Eglantine/commit/b577f00307ffe8ca234b0da6227716b8c65ecf13), [direct binds](https://github.com/Eglantine-Community/Eglantine/commit/e686790a) and [uniform updates](https://github.com/Eglantine-Community/Eglantine/commit/04c93081). |
| Hinkiii, Mcm190, lucfkann | [Bindless textures](https://github.com/Eglantine-Community/Eglantine/commit/359335ad), [tessellation, handles and barriers](https://github.com/Eglantine-Community/Eglantine/pull/1081), [lower-left window winding](https://github.com/Eglantine-Community/Eglantine/pull/1052). |
| Djihads80, Noble-Delta, Reiixan | [Linux fixes](https://github.com/Eglantine-Community/Eglantine/commit/8b3c0640), [mesh dispatch](https://github.com/Eglantine-Community/Eglantine/commit/7ef61ac3), [ASTC scratch pooling with PastaLaPate](https://github.com/Eglantine-Community/Eglantine/commit/9ae0a9fa859c2add696574c9a33d865c495e609d). |

Eglantine also records Codex as author of [presenter and mirror changes](https://github.com/Eglantine-Community/Eglantine/commit/45995654) and [descriptor template updates](https://github.com/Eglantine-Community/Eglantine/commit/e70a39af). Its history records AI assistance, including Claude and Codex. The port credits the original projects and contributors, not unrelated features bundled in upstream merges.

## Embedded components

* [nxnative by seedds](https://github.com/seedds/nxnative) supplies MIT-licensed code and data for the bridge, recorder, layouts, shader mappings, counters and uploads. The NVN generator uses `names.txt`, `nvn_protos.h` and [h1k421's `nvn.h`](https://github.com/seedds/nxnative/blob/67b5e6d21c2100f9362bf4fde9692e05b6276059/dm/gfx/nvn/include/nvn.h). Credit these sources in the generated tables as well as the generator. The nxnative links identify the notices checked, not a claim that this version generated Eglantine's tables.
* The [submit-time uniform snapshots](https://github.com/Eglantine-Community/Eglantine/blob/9099c3c686c89ca8c12cae1087ab8a16c976dc7a/src/video_core/nvn/uniform_snapshot.h#L21-L23) adapt `d2r_gfx` by jhaizhou and the MacNativeGames contributors, via MacNativeGames `9fe3fdc1d0`. The [d2r-mobile](https://github.com/seedds/nxnative/blob/67b5e6d21c2100f9362bf4fde9692e05b6276059/dm/third_party/d2r-mobile/LICENSE) and [MacNativeGames](https://github.com/seedds/nxnative/blob/67b5e6d21c2100f9362bf4fde9692e05b6276059/dm/third_party/macnativegames/LICENSE) terms are MIT.
* `nvn_texture_layout.cpp` and `nvn_texture_layout.h` are **altered versions**, not original deko3d source. They adapt fincs's deko3d `source/dk_image.cpp` algorithm through [nxnative `nvn_tex.c`](https://github.com/seedds/nxnative/blob/67b5e6d21c2100f9362bf4fde9692e05b6276059/dm/gfx/nvn/nvn_tex.c). The [original port](https://github.com/Eglantine-Community/Eglantine/blob/9099c3c686c89ca8c12cae1087ab8a16c976dc7a/src/video_core/renderer_vulkan/nvn/nvn_texture_layout.cpp#L7-L11) credits digitalhivehub's findings in [nxnative#11](https://github.com/seedds/nxnative/pull/11) and MacNativeGames `3c482a7`. Keep `GPL-3.0-or-later AND MIT AND Zlib`, the altered-source marking and the full zlib notice.
* `bc7_encoder.comp` is Duck912's [GLSL port](https://github.com/Eglantine-Community/Eglantine/commit/16af3a5eb00f5fbeedb7707c97ef204067992de3) of Microsoft's [DirectXTex `BC7Encode.hlsl`](https://github.com/microsoft/DirectXTex/blob/95231b6eec2af31d74ef71454059efcac9402849/DirectXTex/Shaders/BC7Encode.hlsl). The complete MIT text below covers this shader too.
* Shared files retain their own notices. These include Eden, Eglantine, yuzu, Vortex727 (FUKKO and memulator) and Duck912. Where used, the fused ASTC path credits [Octelly and ScarletNX](https://github.com/Eglantine-Community/Eglantine/commit/eb459b41) and the [decoder optimization by SmileyTatsu](https://github.com/Eglantine-Community/Eglantine/commit/62d9fc78). The CPU ASTC decoder retains the University of North Carolina at Chapel Hill notice and Apache-2.0 terms. AMD FidelityFX retains `externals/FidelityFX-SDK/LICENSE.txt`. [Hookshot lowering fixes](https://github.com/Eglantine-Community/Eglantine/commit/e4736fc1284abe0983127324b32faa648ec81085) credit Joey Magnus under GPL-3.0-or-later where those fixes are used.

## MIT license

The following notice covers the MIT portions identified above.

```text
Copyright (c) 2026 seedds (nxnative)
Copyright (c) 2026 nxnative contributors
Copyright (c) 2020 h1k421
Copyright (c) 2026 jhaizhou (d2r_gfx)
Copyright (c) 2026 MacNativeGames contributors
Copyright (c) Microsoft Corporation.

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```

## deko3d zlib license

[Original license](https://github.com/devkitPro/deko3d/blob/373bfd43d8b2d805fa2eb7d406dbb823032df958/LICENSE):

```text
Copyright (C) 2018-2020 fincs

This software is provided 'as-is', without any express or implied
warranty.  In no event will the authors be held liable for any
damages arising from the use of this software.

Permission is granted to anyone to use this software for any
purpose, including commercial applications, and to alter it and
redistribute it freely, subject to the following restrictions:

1. The origin of this software must not be misrepresented; you
   must not claim that you wrote the original software. If you use
   this software in a product, an acknowledgment in the product
   documentation would be appreciated but is not required.
2. Altered source versions must be plainly marked as such, and
   must not be misrepresented as being the original software.
3. This notice may not be removed or altered from any source
   distribution.
```
