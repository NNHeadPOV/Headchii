<!--
# SPDX-FileCopyrightText: Copyright 2025 Eden Emulator Project
# SPDX-License-Identifier: GPL-3.0-or-later

# SPDX-License-Identifier: GPL-2.0-or-later
-->

<p align="center">
  <img src="dist/headchii.png" alt="Headchii" width="256">
</p>

# Headchii v1.6

**Headchii** is a modified build based on **Fritchii v6.5** (`61fa4fdda878f80337f538ead46ec6289e751a9c`) by Frizti, focused on *The Legend of Zelda: Ocarina of Time* on PC.

Headchii is an independent fork and is **not affiliated with or endorsed by Fritchii/Frizti, Lichii, or Nintendo**, and is not presented as Frizti's original work.

**Shader precompile system by Frizti (Fritchii)** (see [LICENSES/Fritchii-Additional-Terms.txt](LICENSES/Fritchii-Additional-Terms.txt)). **Fritchii's shader precompile recipe files (`*.nx2recipe`) are not included** (see [LICENSES/Fritchii-Recipe.txt](LICENSES/Fritchii-Recipe.txt)). Only use games and system files you have legally obtained; games, keys, firmware, and shader caches are not included.

## New in 1.6

**On NVIDIA cards, the first start of 1.6 prepares the shaders once more**, even if 1.5 had already finished. The faster number handling needs it, and it only works with NVIDIA’s driver. Let the preparation finish before you play. Later starts skip it. You do not have to delete anything.

### Smoother quick turns

All six are on by default, and you can turn each one off. **Places you just saw** has a setting: **Keep freed buffers** in Settings > Graphics, with Automatic, On and Off. Automatic turns it on for cards with 16 GB or more. The other five are on for every card and have no setting in 1.6. To turn one off, add its line to `nx2_switches.txt` beside `headchii.exe` and restart: `HEADCHI_TEXTURE_LEARN=0` (textures), `HEADCHI_TARGET_LEARN=0` and `HEADCHI_PROGRAM_LEARN=0` (images and shader programs), `HEADCHI_RESERVED_FAST_FAULT=0` (the hitch in the middle of a turn), `HEADCHI_VIEW_ONCE=0` (driver calls), `EDEN_NX2_WARM_VIEW=0` (the game’s memory). Settings for the first two come with the next update.

- **Textures for a quick turn are loaded before you turn.** Headchii remembers which textures arrived together in a place and loads those early the next time you play there. They take up to 1 GB of graphics memory. This is on for every card, but we only measured it on one with 32 GB.
- **Images and shader programs for that turn are ready too.** Headchii also remembers the large images and the shader programs the turn needed. This works from the second or third time you play, and holds up to 256 MiB of graphics memory.
- **One hitch in the middle of a turn is gone.** Protecting a piece of memory had to wait while another processor core looked at the same memory. Now it does not wait.
- **Less work for the graphics driver when textures are used again.** Setting up a texture takes one driver call instead of two, and a texture that is used again keeps its setup.
- **The game’s memory is ready before the first turn.** Headchii prepares its view of the game’s memory early, not at the first use.
- **Places you just saw stay on the graphics card.** Their geometry was thrown away after two seconds and loaded again when you turned back. This is on for cards with 16 GB or more. It can take up to 1 GB while there is room.

### More fps and shorter slow frames

All four are on by default for every card and have no setting. The faster number handling only acts on NVIDIA cards. To turn one off, add its line to `nx2_switches.txt` and restart: `HEADCHI_FLOAT_ATOMICS=0` (number handling; the shaders are then prepared once more), `HEADCHI_LAND_DIRECT=0` and `HEADCHI_LAND_TOUCH=0` (the two large images), `HEADCHI_LIST_AHEAD=0` (groups of draws), `HEADCHI_COPY_SHARE=0` (loading screen).

- **Faster number handling in compute programs.** Some programs add decimal numbers in shared memory. The graphics card now does this with one instruction, not with a loop that tries again. This works on NVIDIA cards only.
- **Two large images no longer hold up Hyrule Field.** The game reads back two screen-sized images in one frame. Headchii now gets the memory for them ready ahead of time and writes them straight into it.
- **Groups of draws are prepared earlier.** Some draws take their size from the graphics card. Headchii now copies those sizes ahead of the drawing, so the drawing is interrupted less.
- **A shorter loading screen.** Large copies to the graphics card are shared among up to eight idle processor threads.

### Picture

- **Real HDR with DLSS.** With **HDR output** on, everything brighter than your reference white was cut off before DLSS. Now the highlights stay. In our test, with a reference white of 250 nits and a peak of 550 nits, the brightest spots reached 556 nits in Hyrule Field and 550 nits in Castle Town instead of 250 (test version). These are small spots: on average 0.12% and 0.009% of the picture. The highlights also stay in fights and indoors: in a room of the Water Temple they were kept in all 69 frames we measured. There is no new setting: it follows **HDR output** in Settings > Graphics. That is off by default, and then nothing changes. With HDR output on, the line `HEADCHI_ZELDA_HDR=0` in `nx2_switches.txt` cuts the highlights as before. In HDR the picture is 1440p, also when you choose a higher output resolution, and FSR 3.1 or 4 as the upscaler in place of DLSS still cuts the highlights. The window filters FSR 1 and FSR 1 Soft are not used in HDR. We have not measured the fps cost. HDR uses other shaders, which are not prepared, so expect some hitches in the first minutes.
- **Adult Link has his own motion in DLSS.** DLSS needs to know how things in the picture move. Until now only young Link had his own motion there. Now adult Link has it too. This is on by default with NVIDIA DLSS, in Ocarina of Time only. In a fight and in Castle Town we measured no clear fps cost (test version), and in still pictures we saw no difference. `HEADCHI_DLSS_ACTORS=0` in `nx2_switches.txt` turns it off.
- **Enemies have their own motion in DLSS.** This covers enemies, villagers and Epona. When figures of the same kind stand close together, some of them can go without it for a moment, and so can fast limbs in a group. It is on by default together with adult Link’s. `HEADCHI_DLSS_ACTORS=1` keeps the motion for adult Link only, `0` turns both off.
- **DLSS preset M: the square blocks are repaired.** Preset M showed small square blocks in bright lights such as a shield parry. Headchii now marks those lights for DLSS. This is on by default and only acts when **DLSS model** is M. The other presets are unchanged. `HEADCHI_DLSS_GLOW=0` in `nx2_switches.txt` turns it off. We checked pictures from a fight twice, both times without knowing which were repaired. Without the repair, 4 and 3 of 19 big lights and 6 and 7 of 41 small glows had blocks. With it, none of 36 and none of 56 had any (test version). Pictures of the same light count once. DLSS presets has a picture. Edges did not shimmer clearly more. In a fight and in Hyrule Field we measured no clear change of the fps (test version).
- **The first DLSS picture no longer freezes the game.** NVIDIA’s driver prepares the DLSS model once per PC. Before, the game stood still for that, about 9 seconds with preset K. Now it happens in the loading screen: 8.4 seconds with preset K, where a line on the screen says so, and 1.3 seconds with preset M. At the next start it took 0.07 seconds (test version). A new graphics driver may need it again. On by default with NVIDIA DLSS, in Ocarina of Time only. `HEADCHI_DLSS_WARM=0` turns it off.
- **Less repeated work for DLSS.** Three small DLSS changes are on by default. `HEADCHI_DLSS_LINK_KEEP=0`, `HEADCHI_DLSS_WAITS=0` and `HEADCHI_DLSS_GUEST_KEY=0` turn them off one by one. The part that draws young Link’s motion is built once instead of again and again, and the graphics card waits for less (both after Lichii [#3166](https://github.com/zortos293/Lichii/pull/3166) by therealshulgin, still open there). There is also a second way to recognize the upscaling step of the game (Lichii [#1871](https://github.com/zortos293/Lichii/pull/1871) by Zortos). We checked the picture and saw no difference. We have not measured the fps.
- **Cleaner picture in a small window.** When the picture is larger than the window or screen, FSR 1 made it grainy. The window filters **FSR 1** and **FSR 1 Soft** now switch to a plain filter in that case. Nothing changes when the window is as large as the picture. On by default with the **Window filter** FSR 1 or FSR 1 Soft. `HEADCHI_FSR_SHRINK=0` turns it off. After Lichii [#3985](https://github.com/zortos293/Lichii/pull/3985) by Zortos.
- **BC7, a better way to compress textures.** The list **ASTC Recompression Method** has a new choice, **BC7 (High quality)**. The graphics card makes these textures itself. In our test pictures they were closer to the original than BC3. BC7 needs less graphics memory than uncompressed textures and about 0.9 to 1.1 GB more than BC3. Against uncompressed textures, Castle Town went from 90.5 to 95.4 fps. A fight showed no clear difference, 93.6 and 93.3 fps (test version). With the other changes of 1.6 on, two more places showed no clear difference either. Against BC3 the average fps showed no clear difference.
- **BC3 stays the default for every card.** Nothing changes unless you choose BC7 yourself. In our fight test the 1% low was lower with BC7: 64.1 and 61.7 fps against 69.9 and 75.8 with BC3 (test version). In Castle Town we saw no difference.

| Most graphics memory in use, test version | Uncompressed | BC7 | BC3 |
|---|---:|---:|---:|
| Castle Town | 10,042 MiB | 8,024 MiB | 7,156 MiB |
| Enemy fight | 8,568 MiB | 6,476 MiB | 5,335 MiB |

### Playing

- **Vibration for all supported controllers.** This includes the DualSense’s own haptics, which are on by default on Windows, and experimental support for the 2026 Steam Controller through the rumble mode **RenHDrum**, which is off by default. Your own vibration settings stay in control. They are under Settings > Controls > Vibration > Configure: a box for each player, **Enable DualSense HD Haptics** and the list **Rumble mode** with Standard and **HD rumble (RenHDrum)**. **We have not tried any of this with a real controller yet.** Please report what works and what does not. Based on Lichii [#3487](https://github.com/zortos293/Lichii/pull/3487), [#1497](https://github.com/zortos293/Lichii/pull/1497) and [#1499](https://github.com/zortos293/Lichii/pull/1499) by Zortos, [#3162](https://github.com/zortos293/Lichii/pull/3162) by Suxto, [#1583](https://github.com/zortos293/Lichii/pull/1583) by samaBR85 and [#1965](https://github.com/zortos293/Lichii/pull/1965) by Lkubt. The haptics are adapted from [RenHDrum](https://github.com/trzz1214/RenHDrum) by Three-Dola.
- **No slow motion when the fps drop below 20.** The game used to slow down below 20 fps. That limit is now 10 fps. Lichii [#584](https://github.com/zortos293/Lichii/pull/584) by Zortos, original change by ctgl1987. We tested it at 12 fps: the game kept its real speed, and without the change it ran at 60 % of it. We have not measured other rates. Always on: it is part of the built-in frame rate patch and has no switch of its own.
- **Motion controls stop when you stop.** The tilt no longer drifts for seconds after a swing. Aiming can feel different. We have not tried this with a real controller. Always on. Lichii [#1396](https://github.com/zortos293/Lichii/pull/1396) by Lancito01.
- **No black flash when the item menu closes.** The scene behind the menu could flash black for a moment above 60 fps. In our own test the menu opened and closed without a flash, but we did not see the flash without the fix either. The fix is on by default. `HEADCHI_NO_MENU_FLASH_FIX=1` in `nx2_switches.txt` turns it off. Lichii [#3899](https://github.com/zortos293/Lichii/pull/3899) by Zortos.

### New in the graphics settings

Restart Headchii after you change one of the first three.

- **Performance profile:** Automatic, **16 GB or more** or **Under 16 GB**. Automatic goes by the memory of your graphics card. In 1.6 both profiles hold the same settings, so the choice makes no difference yet.
- **Make textures ahead while loading:** off by default. It loads nearby textures a little at a time before you see them. The longest frame of the first turn went from 55.0 to 35.1 ms, and Headchii used about 6 GB more graphics memory (test version, uncompressed textures). Only turn it on with more than 16 GB.
- **Keep freed buffers:** Automatic, On or Off. This is the setting for places you just saw. On Windows, Automatic turns it on from 16 GB up.
- **ASTC Recompression Method:** has the new choice **BC7 (High quality)**. BC3 stays the default.

If you set one of the new switches in your own `nx2_switches.txt`, your value wins over these settings.

### Fixes

- **Saves:** moving the save folder, importing, exporting and linking keep the old saves. A crash or a full disk no longer empties the settings or the list of users.
- **Controllers:** controllers that connect late or while the PC is busy, Cancel in the controller settings, single Joy-Cons, held hotkeys, and Tab and Escape as buttons.
- **Sound:** gaps with devices that ask for large blocks of sound, and the choice of the sound device per game.
- **Starting and closing:** several crashes and hangs, a maximized window that shrank, and cut-off text in the status bar.
- **AMD cards with less than 5 GB:** running out of graphics memory no longer closes Headchii in several places. Not tested on such a card.

See [the change log](CHANGES.md#v16) for every fix with its author, the measurements and the switch behind each change.

## Download

Prebuilt Windows x64 releases are available on the [Headchii Releases](https://github.com/nnheadpov/Headchii/releases) page. Unzip the entire archive into a folder and run `headchii.exe` (keep `nx2_switches.txt`, `renhdrum.dll`, `recipes/` and `profiles/` beside it). Games, keys, firmware, and shader caches are not included.

Report Headchii bugs or issues on the [Headchii Issue Tracker](https://github.com/nnheadpov/Headchii/issues) (please do not report Headchii issues to Fritchii or Lichii).

Support: https://buymeacoffee.com/nnheadpov

## Measured gains

Each cell shows average fps / 1% low / longest frame. The 1% low is the average of the slowest 1% of frames. The longest frame is the worst single hitch in either of the two runs, so less is better.

| Scene | 1.6 | 1.5 | Difference |
|---|---:|---:|---:|
| Castle Town, turning | 113.2 / 75.2 / 15.6 ms | 112.8 / 75.4 / 15.9 ms | +0.4% / −0.3% / −0.3 ms, no clear change |
| Hyrule Field, turning | 112.8 / 74.2 / 23.8 ms | 110.8 / 64.9 / 28.4 ms | +1.8% / +14.3% / −4.6 ms |
| Enemy fight | 106.4 / 71.9 / 20.3 ms | 102.2 / 60.8 / 28.1 ms | +4.0% / +18.3% / −7.8 ms |
| First 180 degree turn after loading | 115.7 / 77.6 / 22.1 ms | 113.0 / 67.5 / 31.0 ms | +2.4% / +15.0% / −8.9 ms |

The finished 1.6 ran against the released 1.5, each two times per scene, on one PC (Intel Core i9-14900K and NVIDIA RTX 5090, 1440p DLAA), with the same save, inputs and settings. Both had finished their shader preparation, and 1.6 had already learned these places from earlier runs, so this is not the first visit. We have not tested other hardware or games.

**Graphics memory in this test:** both versions kept their textures within 7,680 MiB, the built-in limit. That is close to all the memory of an 8 GB card, so the numbers show Headchii with limited texture memory, although our card has 32 GB. Headchii as a whole used more, with uncompressed textures: up to 8,831 MiB in 1.5 and up to 10,089 MiB in 1.6. We have not tested a real 8 GB card.

1.6 used about 1,150 to 1,600 MiB more than 1.5 at the peak. You can turn off the two features that take the most, each up to about 1 GB:

- **Places you just saw:** set **Keep freed buffers** to Off in the graphics settings.
- **Textures for a quick turn:** add the line `HEADCHI_TEXTURE_LEARN=0` to `nx2_switches.txt`.

Restart Headchii after either change. Quick turns can then stutter more. We have not measured how much memory each one saves in the finished 1.6.

The comparison of 1.5 with 1.4, Lichii 2026.12.3 and Fritchii 6.5 is in [the change log](CHANGES.md#v15).

### Settings used

These were the same in both programs, in every counted run. In our 1.5 comparison the texture memory limit was off, so do not compare the numbers of the two tables with each other.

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
| Texture sharpness | Sharper |
| Occlusion speed-up | Standard |
| Texture memory limit | 7,680 MiB, the built-in default |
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

Only 1.6 has these: performance profile **Automatic**, **Make textures ahead while loading** off, **Keep freed buffers** on Automatic.

Test PC: Intel Core i9-14900K, 96 GB DDR5-6200, NVIDIA GeForce RTX 5090 with 32 GB, driver 621.40, Windows 11.

## DLSS presets

A DLSS preset is the NVIDIA model that builds the picture. You choose it with **DLSS model** in the graphics settings. The default (Automatic) uses preset K.

**Preset M: the square blocks are repaired.** Preset M showed small square blocks in bright lights such as a hit flash or a shield parry. 1.6 marks those lights for DLSS. The repair is on by default and only acts with preset M. The line `HEADCHI_DLSS_GLOW=0` in `nx2_switches.txt` turns it off.

![DLSS preset M in a fight: square blocks in a hit flash before, a smooth flash with the repair of 1.6](dist/dlss-m-repair.png)

We counted the blocks in a fight, with the repair off and on in the same test version of 1.6. We counted twice, both times without knowing which pictures were repaired. Pictures of the same light count once.

| Test version of 1.6, preset M | Without the repair | With the repair |
|---|---:|---:|
| Big lights with blocks (hit flash, parry ring, sword beam) | 4 and 3 of 19 | 0 of 36 |
| Small glows with blocks (fairy, target triangles) | 6 and 7 of 41 | 0 of 56 |

Where a cell has two numbers, the two counts differed. With the repair, edges did not shimmer clearly more, and in a fight and in Hyrule Field we measured no clear change of the fps (test version). In the finished 1.6 we saw in the log that the repair works with preset M. We did not count pictures again there.

**Preset K: faint square patches** in the red glow around the fairy. In our test of 1.5 they were in 5 of 36 pictures. They are hard to see at normal brightness. The repair does not act with preset K. We have not checked this again in 1.6.

The first time DLSS starts with preset K, NVIDIA’s driver prepares the model once. 1.6 does this in the loading screen, which took 8.4 seconds longer for it on our test PC and says what it is doing.

Measured on a test version of 1.5, standing still: the graphics card needed 7.7 to 7.8 ms per frame with preset M and 6.6 to 6.8 ms with preset K, and preset K was softer. We did not compare the fps of the presets.

We tested with an NVIDIA RTX 5090 at 2560x1440 with DLSS at native size. This does not prove that a preset never shows a fault.

## Known issues and what we are working on

These numbers come from our test PC. Where a point compares 1.6 with 1.5, it is the finished 1.6 of Measured gains. The other numbers come from test versions.

- **A short hitch at the first quick turn.** When you turn 180 degrees for the first time after loading, for example with lock-on, the picture can stutter for a moment. About 10 ms per frame is normal. In the finished 1.6 the longest frame of that turn took 22.1 ms, in 1.5 it took 31.0 ms. The fps were 115.7 against 113.0, and the 1% low 77.6 against 67.5. 1.6 had already learned the place in these runs. On a first visit the hitch is longer, 39 ms in an earlier test. We keep working on it.
- **A dip when an enemy dies.** The fps can drop for about a second, for example from 88 to 55 in one test of 1.5 and from 80 to 71 in another. Several processor threads have more to do at the same moment. We looked for a single cause and found none, and 1.6 does not remove this dip. Over a whole fight the finished 1.6 ran at 106.4 fps against 102.2 in 1.5, with a 1% low of 71.9 against 60.8 and a longest frame of 20.3 against 28.1 ms. We have not measured the dip itself in the finished 1.6. We keep working on it.
- **Lower fps when you look at the distant houses in Castle Town.** At the fountain, 1.4 ran at about 80 fps in that direction and at about 90 in the others. About 40% more objects are drawn there, and the processor is the limit. Turning in Castle Town, the finished 1.6 ran like 1.5: 113.2 against 112.8 fps, 1% low 75.2 against 75.4, longest frame 15.6 against 15.9 ms. We have not measured the fps by direction in 1.6. We are reducing the work for each object.
- **Hyrule Field: the slowest frames.** In 1.5 the 1% low was behind Lichii 2026.12.3, 58.0 against 63.1 fps. 1.6 shortens one cause of long frames there, two large images that the game reads back in one frame. In the finished 1.6 the 1% low was 74.2 fps against 64.9 in 1.5, and the longest frame 23.8 against 28.4 ms. That test had another texture memory limit than the one with Lichii, so do not compare the two pairs. We have not compared 1.6 with Lichii.
- **Learned textures are not prepared again in the same session.** Textures that Headchii loaded early for a place are let go when nothing has used them for 18,000 frames. That is 5 minutes at 60 fps and less at a higher frame rate. When you come back to that place without a restart, 1.6 does not prepare them again, so they are loaded as in 1.5 and the turn can hitch. The picture stays right. After a restart they are prepared again. We have not measured how often this happens in play. The repair is written and comes with the next update.
- **DLSS: another step is taken for the upscaling step for a moment.** With NVIDIA DLSS, 1.6 sometimes takes another graphics step of the game for the one that DLSS replaces. It refuses that step, which then runs as the game wants, and DLSS takes the right step in the same frame. This happened in about 0.4% of the frames of a fight. We found no effect on the picture. We have not measured what it costs in time. 1.5 does not do this. The repair is written and comes with the next update.
- **BC7: one kind of copy is refused.** With **BC7 (High quality)** chosen, 1.6 refuses a copy between a BC7 picture and an uncompressed one. That could leave old content in a texture. 1.6 counts these copies: there were none in 17 runs with BC7 of our test versions. BC3 is the default.
- **The learned features have no setting yet.** The textures for a quick turn (up to 1 GB of graphics memory) and the learned images (up to 256 MiB) are on for every card. In 1.6 you can only turn them off with the lines `HEADCHI_TEXTURE_LEARN=0` and `HEADCHI_TARGET_LEARN=0` in `nx2_switches.txt`. Settings for them, beside **Keep freed buffers**, come with the next update.
- **Faint square patches with DLSS preset K** in the red glow around the fairy. We saw them in 1.5 and have not checked again in 1.6. See DLSS presets.
- **One texture memory limit for every card.** Textures stop at 7,680 MiB, also on cards with 16, 24 or 32 GB. The limit is from Fritchii. If your card has room, add the line `EDEN_NX2_TC_CEILING_MIB=0` to `nx2_switches.txt`, set **VRAM Usage Mode** to **Aggressive** and restart. The limit then follows the free memory of your card. In an older test we saw no clear change of the fps. For the next update we plan an **Automatic** choice in **VRAM Usage Mode** that follows the size of your card and is the default.
- **A white window before the loading screen.** When you start a game, the window can be white and not answer for some seconds. On our test PC it was about 9 seconds at a first start and about 4 seconds later. 1.5 does this too. Headchii is still working, so wait for the loading screen.
- **A freeze when a shader was not prepared.** The game can stop until the missing shader is built. The longest such freeze we recorded took 227 ms. It is rare on our PC after shader preparation. We keep looking for shaders that the preparation misses.
- **A freeze while the game starts.** In our last count, 1 of 707 starts never got past it, with a test version of 1.4. None of the 164 starts of 1.5 did that. If it happens, close Headchii and start again. We do not know the cause yet.
- **Closing can take long in rare cases.** In our tests on December 24, 2 of 314 closes stalled. We do not know yet what they waited for.
- **A failed install can lose the old mod or firmware.** This can happen when you add a mod under the name of an installed one, or install firmware. Headchii removes the old files before the new ones are complete. Keep your original files. Importing a ZIP in the Data Manager is safe since 1.6.
- **Black figures for a moment with CPU Asynchronous.** With this ASTC decoder, characters can be black for a moment when you arrive in a place. CPU Asynchronous V2 did not show it in our test, and GPU is the default.
- **Graphics cards with 4 GB, reported by a player.** [Issue #1](https://github.com/NNHeadPOV/Headchii/issues/1) describes missing terrain and about 6.5 fps on an AMD Radeon RX 570 with 4 GB in version 1. We could reproduce missing terrain with similar limits on our own card, and 1.1 fixed it there. The low fps is not explained. 1.6 handles full graphics memory better on such AMD cards, but we do not have one to test it. New reports with a log help.

**Not tested with the finished 1.6:**

- **A real controller.** Nobody has tried the vibration, the DualSense haptics, the Steam Controller support or the change to the motion controls with a real controller.
- **The fps cost of HDR.** Not measured. HDR with DLSS ran in Castle Town, Hyrule Field and a fight, and the highlights stayed.
- **A real graphics card with less than 16 GB.** We ran the finished 1.6 once with the memory of our card limited to 8 GB, in a fight with the CPU decoder. It chose the profile **Under 16 GB** by itself and ran through. This was not a speed test.

**In work for the next update:**

- An **Automatic** choice in **VRAM Usage Mode**, see the texture memory limit above.
- Performance profiles for cards with 12 GB and with 8 GB. In 1.6 both profiles hold the same settings.
- An **Uncapped** choice in the frame rate question at the first start.
- A second processor thread for the part of Headchii that hands the drawing to the graphics card.
- The settings and the two repairs named above.

We have only tested on an RTX 5090. We could not test AMD or Intel graphics cards, or real cards with 16 GB or less. We measured the gains with uncompressed textures and other settings than a new player starts with.

## Pull requests to Lichii

As of December 25, 2026, Lichii has merged 30 of our 38 pull requests. The other 8 are open.

- Merged since 1.5: [#3657](https://github.com/zortos293/Lichii/pull/3657), [#3659](https://github.com/zortos293/Lichii/pull/3659), [#3673](https://github.com/zortos293/Lichii/pull/3673), [#3677](https://github.com/zortos293/Lichii/pull/3677), [#3680](https://github.com/zortos293/Lichii/pull/3680), [#3681](https://github.com/zortos293/Lichii/pull/3681), [#3684](https://github.com/zortos293/Lichii/pull/3684), [#3689](https://github.com/zortos293/Lichii/pull/3689), [#3690](https://github.com/zortos293/Lichii/pull/3690), [#3691](https://github.com/zortos293/Lichii/pull/3691), [#3692](https://github.com/zortos293/Lichii/pull/3692), [#3693](https://github.com/zortos293/Lichii/pull/3693), [#3697](https://github.com/zortos293/Lichii/pull/3697), [#3699](https://github.com/zortos293/Lichii/pull/3699), [#3819](https://github.com/zortos293/Lichii/pull/3819), [#3824](https://github.com/zortos293/Lichii/pull/3824), [#3882](https://github.com/zortos293/Lichii/pull/3882) and [#3883](https://github.com/zortos293/Lichii/pull/3883).
- Open: [#3676](https://github.com/zortos293/Lichii/pull/3676), [#3683](https://github.com/zortos293/Lichii/pull/3683), [#3694](https://github.com/zortos293/Lichii/pull/3694), [#3696](https://github.com/zortos293/Lichii/pull/3696), [#3755](https://github.com/zortos293/Lichii/pull/3755), [#3757](https://github.com/zortos293/Lichii/pull/3757), [#3758](https://github.com/zortos293/Lichii/pull/3758) and [#3818](https://github.com/zortos293/Lichii/pull/3818). [#3755](https://github.com/zortos293/Lichii/pull/3755) adds CPU Asynchronous V2.

Of the nine [CPU recompiler pull requests](CHANGES.md#cpu-recompiler) from 1.3, seven have merged and two remain open. Headchii is an independent fork where we test changes in *Ocarina of Time* and submit selected fixes to Lichii.

## Changes in 1.5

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
- The x64 JIT uses shorter instructions for some comparisons. Lichii merged this in [#3659](https://github.com/zortos293/Lichii/pull/3659) on December 25, 2026.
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

The change log has the results for [1.6](CHANGES.md#v16) and for [1.5](CHANGES.md#v15) against 1.4, Lichii and Fritchii.

About +14% fps over Fritchii v6.5 at the Castle Town fountain on one PC (Intel Core i9-14900K + NVIDIA RTX 5090, 1440p DLAA, Max Resolution on in both builds): Headchii v1: 101.4 fps / 75.5 1% low; Fritchii v6.5: 88.9 fps / 65.6 1% low, 5 paired rounds. Not tested on other hardware or games.

## Switches

Headchii reads `nx2_switches.txt` beside the executable at startup (and lets a user copy in `%APPDATA%\headchii\nx2_switches.txt` or process environment variables override it).

### Enabled by default (28 switches in `dist/nx2_switches.txt`)

The seven switches that 1.5 added to this list are `HEADCHI_ROUTE_DIRECT`, `HEADCHI_BIND_WALK`, `HEADCHI_COPY_REPLACE`, `HEADCHI_BACK_LINES`, `HEADCHI_CB_COUNT_LEAN`, `HEADCHI_LAND_PARALLEL` and `HEADCHI_ASTC_VIEW_OVERLAP`. They are also built into Headchii, so they are on even if you keep an older file. Set one to `0` to turn it off.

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

### Built into 1.6 (on without a line in the file)

To turn one off, set it to `0` in `nx2_switches.txt`.

| Switch | Default | What it does |
|---|---:|---|
| `EDEN_NX2_WARM_VIEW` | `1` | Prepares the view of the game’s memory early. |
| `HEADCHI_COPY_SHARE` | `8` | Shares large copies to the graphics card among up to eight idle processor threads. |
| `HEADCHI_LIST_AHEAD` | `2` | Prepares groups of draws earlier (with `HEADCHI_LIST_AHEAD_KNOWN=2` and `HEADCHI_LIST_AHEAD_CUT=1`). |
| `HEADCHI_FLOAT_ATOMICS` | `1` | Lets an NVIDIA card add decimal numbers with one instruction. A change prepares the shaders once more. |
| `HEADCHI_VIEW_ONCE` | `2` | Keeps the setup of textures that are used again. |
| `HEADCHI_LAND_DIRECT` | `1` | Writes two large images straight into the game’s memory. |
| `HEADCHI_LAND_TOUCH` | `1` | Gets the memory for those images ready ahead of time. |
| `HEADCHI_RESERVED_FAST_FAULT` | `1` | Protects memory without waiting for another processor core. |
| `HEADCHI_TEXTURE_LEARN` | `1024` | Remembers the textures of a place and loads them early, up to this many MiB. |
| `HEADCHI_TARGET_LEARN` | `256` | Remembers the images of a quick turn, up to this many MiB. |
| `HEADCHI_PROGRAM_LEARN` | `1` | Remembers the shader programs of a quick turn. |
| `HEADCHI_BUFFER_GC_RETAIN` | `1536` | Keeps geometry you just saw. On from 16 GB of graphics memory (**Keep freed buffers**). |
| `HEADCHI_FSR_SHRINK` | `1` | Uses a plain window filter when the picture is larger than the window. |
| `HEADCHI_BC7` | `1` | Makes the choice **BC7 (High quality)** work. With `0` that choice acts as BC3. |
| `HEADCHI_DLSS_WARM` | `1` | Prepares the DLSS model in the loading screen. |
| `HEADCHI_DLSS_LINK_KEEP` | `1` | Builds the part that draws young Link’s motion for DLSS once. |
| `HEADCHI_DLSS_WAITS` | `1` | Makes the graphics card wait for less around DLSS. |
| `HEADCHI_DLSS_GUEST_KEY` | `1` | Second way to recognize the upscaling step of the game. |
| `HEADCHI_DLSS_GLOW` | `3` | Repairs the square blocks of DLSS preset M. On with that preset only. |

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

**Standard in v1.6** contains 14,124 records. Some describe different GPU capabilities, so a successful preparation normally skips part of the file. [Recipe details](docs/RECIPES.md) explain the counts.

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
  - Added in 1.6, by Zortos: [#584](https://github.com/zortos293/Lichii/pull/584), [#1687](https://github.com/zortos293/Lichii/pull/1687), [#1728](https://github.com/zortos293/Lichii/pull/1728), [#1871](https://github.com/zortos293/Lichii/pull/1871), [#1904](https://github.com/zortos293/Lichii/pull/1904), [#2245](https://github.com/zortos293/Lichii/pull/2245), [#2292](https://github.com/zortos293/Lichii/pull/2292), [#2502](https://github.com/zortos293/Lichii/pull/2502), [#2662](https://github.com/zortos293/Lichii/pull/2662), [#2756](https://github.com/zortos293/Lichii/pull/2756), [#2931](https://github.com/zortos293/Lichii/pull/2931), [#3167](https://github.com/zortos293/Lichii/pull/3167), [#3213](https://github.com/zortos293/Lichii/pull/3213), [#3830](https://github.com/zortos293/Lichii/pull/3830), [#3846](https://github.com/zortos293/Lichii/pull/3846), [#3851](https://github.com/zortos293/Lichii/pull/3851), [#3852](https://github.com/zortos293/Lichii/pull/3852), [#3853](https://github.com/zortos293/Lichii/pull/3853), [#3859](https://github.com/zortos293/Lichii/pull/3859), [#3864](https://github.com/zortos293/Lichii/pull/3864), [#3867](https://github.com/zortos293/Lichii/pull/3867), [#3873](https://github.com/zortos293/Lichii/pull/3873), [#3877](https://github.com/zortos293/Lichii/pull/3877), [#3886](https://github.com/zortos293/Lichii/pull/3886), [#3889](https://github.com/zortos293/Lichii/pull/3889), [#3899](https://github.com/zortos293/Lichii/pull/3899), [#3901](https://github.com/zortos293/Lichii/pull/3901), [#3902](https://github.com/zortos293/Lichii/pull/3902), [#3903](https://github.com/zortos293/Lichii/pull/3903), [#3907](https://github.com/zortos293/Lichii/pull/3907), [#3914](https://github.com/zortos293/Lichii/pull/3914), [#3920](https://github.com/zortos293/Lichii/pull/3920), [#3948](https://github.com/zortos293/Lichii/pull/3948), [#3973](https://github.com/zortos293/Lichii/pull/3973), [#3974](https://github.com/zortos293/Lichii/pull/3974), [#3980](https://github.com/zortos293/Lichii/pull/3980), [#3985](https://github.com/zortos293/Lichii/pull/3985), [#3987](https://github.com/zortos293/Lichii/pull/3987), [#3989](https://github.com/zortos293/Lichii/pull/3989); by Daniel Jesús Martín Flores: [#891](https://github.com/zortos293/Lichii/pull/891), [#2392](https://github.com/zortos293/Lichii/pull/2392), [#2988](https://github.com/zortos293/Lichii/pull/2988); by Luke (GoatTech-42): [#2599](https://github.com/zortos293/Lichii/pull/2599), [#2638](https://github.com/zortos293/Lichii/pull/2638), [#2700](https://github.com/zortos293/Lichii/pull/2700), [#3074](https://github.com/zortos293/Lichii/pull/3074); by burgmarcos: [#3203](https://github.com/zortos293/Lichii/pull/3203); by cerroverb: [#850](https://github.com/zortos293/Lichii/pull/850); by myshadowww: [#1298](https://github.com/zortos293/Lichii/pull/1298); by Fandry96: [#3488](https://github.com/zortos293/Lichii/pull/3488); by AC-Storm-YT: [#2610](https://github.com/zortos293/Lichii/pull/2610); by Mendeln00: [#3733](https://github.com/zortos293/Lichii/pull/3733); by PockPock9: [#2956](https://github.com/zortos293/Lichii/pull/2956); by Wangdage666: [#484](https://github.com/zortos293/Lichii/pull/484); by Snyderen: [#2641](https://github.com/zortos293/Lichii/pull/2641); by Lancito01: [#1396](https://github.com/zortos293/Lichii/pull/1396); by therealshulgin: [#3166](https://github.com/zortos293/Lichii/pull/3166).
  - Original authors behind changes in 1.6: ctgl1987 (#584), pabCMX (#1728), BrunoSilvestre00 (#1687), ashadrian96 (#2292) and Luke (GoatTech-42) (#3948, #3974).
  - Graphics fixes added in 1.6: [#3828](https://github.com/zortos293/Lichii/pull/3828), [#3921](https://github.com/zortos293/Lichii/pull/3921) and [#3946](https://github.com/zortos293/Lichii/pull/3946) by Zortos (#3946 is based on a change by vibecodekun) and [#3783](https://github.com/zortos293/Lichii/pull/3783) by Daniel Jesús Martín Flores.
  - Controller vibration in 1.6: [#3487](https://github.com/zortos293/Lichii/pull/3487), [#1497](https://github.com/zortos293/Lichii/pull/1497) and [#1499](https://github.com/zortos293/Lichii/pull/1499) by Zortos, [#3162](https://github.com/zortos293/Lichii/pull/3162) by Suxto, [#1583](https://github.com/zortos293/Lichii/pull/1583) by samaBR85 and [#1965](https://github.com/zortos293/Lichii/pull/1965) by Lkubt. #3487 adapts Eglantine’s RenHDrum integration by Octelly, samaBR85 and hermes and names kraibse for follow-up work. #1497 ports a change by pentalex (Eglantine).
- **RenHDrum** by Three-Dola: the DualSense and Steam Controller haptics are adapted from [RenHDrum](https://github.com/trzz1214/RenHDrum). RenHDrum credits iafx and LiveHaptics for the Steam Controller grip protocol.
- **Arizona-dev**: the fix for the endless “Closing software...” window (Fritchii [#57](https://github.com/Frizti/Fritchii/pull/57)).
- Upstream emulator projects **Eglantine** (original developer **Camille LaVey**), **Eden**, **Lichii**, **yuzu**, and **Sudachi** and all their contributors (original copyright notices preserved in source files).

## License

Headchii is licensed under the **GNU General Public License v3.0 or later (`GPL-3.0-or-later`)**; see [LICENSE.txt](LICENSE.txt) and the `LICENSES/` directory.

Code written by Frizti for Fritchii—in particular the shader precompile system (`src/video_core/nx2_precompile.cpp`, `src/video_core/nx2_precompile.h`, and `src/yuzu/fritchii/precompile_gate.h`)—carries additional terms under GNU GPL v3 section 7. Those terms remain intact in [LICENSES/Fritchii-Additional-Terms.txt](LICENSES/Fritchii-Additional-Terms.txt): modified versions must be marked as changed, must retain the attribution `"Shader precompile system by Frizti (Fritchii)"`, and must not use the name `"Fritchii"` as the fork's product name.

Frizti's shader precompile recipe files (`*.nx2recipe`) are all rights reserved (see [LICENSES/Fritchii-Recipe.txt](LICENSES/Fritchii-Recipe.txt)) and are **not included** in this repository.
