# Headchii v1.5 for Windows x64

Headchii 1.5 removes repeated work on the graphics threads in *The Legend of Zelda: Ocarina of Time*, corrects the performance overlay and fixes sound, graphics and controller faults.

## The first start

**The first start of 1.5 prepares the shaders once more**, even if 1.4 had already finished. 1.5 changes some of them. Let it finish before you play. Later starts skip it. You do not have to delete anything. On our test PC (Intel Core i9-14900K and NVIDIA RTX 5090) it took 76 seconds for 11,280 shaders. The first picture of the game came after 105 seconds, and after about 9 seconds in the next three starts. We measured the preparation once. Other PCs can take longer.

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

## New in 1.5

The numbers below come from test versions on the same PC, with only that one change off and on. They cannot be added up. The tables above compare the finished releases.

- **Graphics programs find their data faster.** Many programs in *Ocarina of Time* searched a list of buffers at every read, although the right buffer was already known. Now one check replaces the search. If the check fails, the old search runs. Measured: In a fight, the graphics card needed 8.5 ms per frame instead of 10.3 ms. In a separate fight test, the average fps did not change.
- **Compute programs start with fewer checks.** Headchii walked through up to 16 MiB of memory several times before each compute program. Now it remembers what it found and checks only what may have changed. Measured: 2.4% and 3.2% more fps in two fight tests.
- **Fewer interruptions between small GPU copies.** A copy that overwrote an earlier one ended the batch of copies. Now the outdated copy is dropped and the batch stays open. Measured: 85.6 to 89.7 fps in a fight, 4.7% more.
- **Two busy threads get in each other’s way less.** The graphics engine thread and the render thread kept their data side by side in memory, so the CPU cores kept passing it back and forth. Now each has its own space. Measured: 2.4% more fps in Castle Town and 2.9% more in a 180 degree turn.
- **Cheaper bookkeeping.** Headchii used slow locked instructions to count the game’s constant data for a line in the log. Now it counts without them. 1.4 had this switch, but it was off. Measured: 1.0% more fps in Castle Town, on top of the change above.
- **Shorter slow frames when turning.** A single thread converted large images that go back to the game’s memory. Now up to eight threads share the work. Measured: In a 180 degree turn, the slowest frame was shorter in 11 of 14 turns, by 1.9 ms on average over all 14. The average fps did not change.
- **Less waiting at the first quick turn.** When many new textures come into view at once, each one has to be set up for the graphics card, and one thread did all of that. Now a second thread does most of one step, creating the views of the textures. Measured: The slowest frame of the first 180 degree turn after loading was shorter in all seven pairs of runs, by a few milliseconds on average. The drop itself is still there. The average fps did not change.
- **More room for translated game code on Windows.** Preparing known game code stopped early because space ran short. There are now 1,024 MiB instead of 512 MiB. Only the part in use takes up RAM. Measured: In a fight test, about 16,000 pieces of code were still translated while the game loaded, instead of about 55,000.

The first seven are switches. They are built into 1.5 and on by default, also if you keep your `nx2_switches.txt` from 1.4. To turn one off, set it to `0` in that file and restart. [The change log](https://github.com/NNHeadPOV/Headchii/blob/headchii-v1.5/CHANGES.md#v15) names the switches.

The Windows x64 build was trained on startup and loading, Castle Town, the fountain, Hyrule Field and a fight. Each route ran with three ASTC decoders: GPU, CPU Asynchronous V2 and CPU. We ran 1.5 on our test PC: with all four ASTC decoders in Castle Town, with only six processor threads, in a fight and through the menus. We also updated a 1.4 folder, and no setting was lost. After these checks and the comparison above, we only removed a few menu entries and started the final program once more.

## Performance overlay

- The times for **Front**, **Back**, **Render** and **Game** no longer include time a thread spends spinning while it waits. In 1.4 a waiting thread could look fully busy.
- A new **Worker** row shows the thread that records commands for the graphics driver.
- **Limited by** now names the part the others are waiting for, or two parts when they are close. **Capped** only appears when a frame rate cap is really holding the game back.

## Sound

- Sounds that the game plays at normal quality went through the wrong one of two filters. Now they use the right one. In Castle Town, where we measured it, this affected every sound. About 85% of the sound data was 0.8 to 1.0 dB too quiet above 6 kHz. The rest, played slightly faster than normal, was about 0.7 dB too loud there. The difference is small. The same port corrects the mode of the volume limiter and lets the game’s sound recording output start. Ported from Lichii [#2766](https://github.com/zortos293/Lichii/pull/2766) by Zortos, based on a change by kraibse.
- Sound mixing and its timing records could write outside their memory when a game asked for more than fits. Now they stop at the end. A sound with a negative speed plays nothing. Ported from Lichii [#3290](https://github.com/zortos293/Lichii/pull/3290), [#3291](https://github.com/zortos293/Lichii/pull/3291) and [#3292](https://github.com/zortos293/Lichii/pull/3292) by Luke (GoatTech-42).
- We added more checks of our own. A sound with speed zero could close Headchii, sound recording could write past the game’s buffer, and a wrong channel number could read outside the mixing memory. None of these can happen now.

## Fixes

We have not measured how often these faults happen in play.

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
- The distance check for direct calls from generated code was wrong for very long distances. Now such calls take another way. We submitted the same fix to Lichii as [#3824](https://github.com/zortos293/Lichii/pull/3824).
- Headchii could wait forever for Windows to hand back a window image, for example after a display is removed. `HEADCHI_ACQUIRE_TIMEOUT_MS=2000` limits the wait and sets up the window output again. It is off by default and not tested with a real lost display. Ported in part from Lichii [#2634](https://github.com/zortos293/Lichii/pull/2634) by Zortos.

## Updating on Windows x64

Close Headchii and back up your portable `user/` folder if you have one. Extract **Headchii-v1.5-Windows-x64.zip** and copy the entire contents of the extracted folder into your installation. Keep `nx2_switches.txt` and the `recipes/` folder beside `headchii.exe`. You can keep your own `nx2_switches.txt`. The new switches work with it. Keep your saves, settings and shader cache. Let the one new shader preparation finish before playing.

SHA-256 of Headchii-v1.5-Windows-x64.zip
4bfe89fc3e58f4c69cc98af3200d5a814be98028e2a0253e079d6f34de55fd1b

### Pull requests to Lichii

As of December 24, 2026, Lichii has merged 12 of our 36 pull requests. The other 24 are open. The newest are these.

- [#3755](https://github.com/zortos293/Lichii/pull/3755) adds CPU Asynchronous V2.
- [#3757](https://github.com/zortos293/Lichii/pull/3757) avoids page faults when new textures come into view on Windows.
- [#3758](https://github.com/zortos293/Lichii/pull/3758) uses shaders rebuilt at startup in the same session.
- [#3818](https://github.com/zortos293/Lichii/pull/3818) and [#3819](https://github.com/zortos293/Lichii/pull/3819) add optional counters for memory protection calls and for waits on the render thread.
- [#3824](https://github.com/zortos293/Lichii/pull/3824) corrects the distance check for direct calls from generated code.

Of the nine [CPU recompiler pull requests](https://github.com/NNHeadPOV/Headchii/blob/headchii-v1.5/CHANGES.md#cpu-recompiler) from 1.3, two have merged and seven remain open. The 1.2 comparison optimization [#3659](https://github.com/zortos293/Lichii/pull/3659) also remains open.

Headchii is an independent fork where we test changes in *Ocarina of Time* and submit selected fixes to Lichii.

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

### DLSS presets

A DLSS preset is the NVIDIA model that builds the picture. The default (Automatic) uses preset K. The first time DLSS starts with preset K, the game can stand still once for several seconds (about 8 seconds on our test PC) while NVIDIA’s driver prepares the model, and the next start did not repeat it.

Two presets showed a fault in our test pictures:

- **Preset M: small square blocks** in the bright light of a shield parry. 1.4 shows them too. We are still working on it.
- **Preset K: faint square patches** in the red glow around the fairy. They are hard to see at normal brightness, so the picture shows them brightened as well.

![The same fight with DLSS presets M, L and K](https://raw.githubusercontent.com/NNHeadPOV/Headchii/headchii-v1.5/dist/dlss-presets.png)

| | Preset M | Preset L | Preset K (default) |
|---|---:|---:|---:|
| Pictures with square blocks | 8 of 27 | 0 of 27 | 0 of 36 |
| Pictures with faint square patches in the red glow | 0 of 27 | 0 of 27 | 5 of 36 |
| Sharpness, standing still | sharp | about the same as M | softer |
| Graphics card time per frame, standing still | 7.7 to 7.8 ms | 8.0 to 8.4 ms | 6.6 to 6.8 ms |

We tested with an NVIDIA RTX 5090 at 2560x1440 with DLSS at native size. Each preset ran once, in the same fight, and we judged the pictures with bright light by eye. So this does not prove that a preset never shows a fault. Preset L cost the graphics card the most time and preset K the least. We did not compare the fps.

Thanks to Frizti for Fritchii and the shader precompile system, Dark for Dynamic FPS, and the Lichii contributors.

Thank you to Zortos for creating and running the Lichii project, which Fritchii and Headchii are built on, and for taking our pull requests.
