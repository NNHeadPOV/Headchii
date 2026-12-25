# Headchii v1.6 for Windows x64

Headchii 1.6 makes quick turns in *The Legend of Zelda: Ocarina of Time* smoother, raises the fps in fights and in Hyrule Field, adds controller vibration and fixes faults with saves, controllers, sound and closing.

## New in 1.6

The numbers in this section come from test versions on one PC (Intel Core i9-14900K and NVIDIA RTX 5090, 1440p DLAA), with the change off and on in the same program. These test versions were built without the training a finished release gets, so the finished 1.6 can differ. The numbers cannot be added up.

### Smoother quick turns

All six are on by default, and you can turn each one off. **Places you just saw** has a setting: **Keep freed buffers** in Settings > Graphics, with Automatic, On and Off. Automatic turns it on for cards with 16 GB or more. The other five are on for every card and have no setting in 1.6. To turn one off, add its line to `nx2_switches.txt` beside `headchii.exe` and restart: `HEADCHI_TEXTURE_LEARN=0` (textures), `HEADCHI_TARGET_LEARN=0` and `HEADCHI_PROGRAM_LEARN=0` (images and shader programs), `HEADCHI_RESERVED_FAST_FAULT=0` (the hitch in the middle of a turn), `HEADCHI_VIEW_ONCE=0` (driver calls), `EDEN_NX2_WARM_VIEW=0` (the game’s memory). Settings for the first two come with the next update.

- **Textures for a quick turn are loaded before you turn.** Headchii remembers which textures arrived together in a place and loads those early the next time you play there. They take up to 1 GB of graphics memory. This is on for every card, but we only measured it on one with 32 GB. Measured: The longest frame of the first 180 degree turn after loading went from 35.7 to 29.3 ms.
- **Images and shader programs for that turn are ready too.** Headchii also remembers the large images and the shader programs the turn needed. This works from the second or third time you play, and holds up to 256 MiB of graphics memory. Measured: On top of the change above, the longest frame went from 23.6 to 19.8 ms, on average over four runs each.
- **One hitch in the middle of a turn is gone.** Protecting a piece of memory had to wait while another processor core looked at the same memory. Now it does not wait. Measured: The longest frame in that part of the turn went from 16.7 and 24.5 ms to 12.2 and 12.1 ms.
- **Less work for the graphics driver when textures are used again.** Setting up a texture takes one driver call instead of two, and a texture that is used again keeps its setup. Measured: The longest frame of the first turn went from 40.6 and 32.9 ms to 30.8 and 25.9 ms. The new option to make textures ahead was on in this test.
- **The game’s memory is ready before the first turn.** Headchii prepares its view of the game’s memory early, not at the first use. Measured: In two pairs of runs the longest frame of the first turn went from 58.8 and 52.6 ms to 40.3 and 47.7 ms. In a later single pair it was longer, 52.8 instead of 43.8 ms. So we cannot say how much this change does alone.
- **Places you just saw stay on the graphics card.** Their geometry was thrown away after two seconds and loaded again when you turned back. This is on for cards with 16 GB or more. It can take up to 1 GB while there is room. Measured: In a 180 degree turn, 1.7 instead of 3.3 frames per run took longer than 16.7 ms. It took about 0.2 GB more graphics memory. A fight showed no clear difference.

### More fps and shorter slow frames

All four are on by default for every card and have no setting. The faster number handling only acts on NVIDIA cards. To turn one off, add its line to `nx2_switches.txt` and restart: `HEADCHI_FLOAT_ATOMICS=0` (number handling; the shaders are then prepared once more), `HEADCHI_LAND_DIRECT=0` and `HEADCHI_LAND_TOUCH=0` (the two large images), `HEADCHI_LIST_AHEAD=0` (groups of draws), `HEADCHI_COPY_SHARE=0` (loading screen).

- **Faster number handling in compute programs.** Some programs add decimal numbers in shared memory. The graphics card now does this with one instruction, not with a loop that tries again. This works on NVIDIA cards only. Measured: 106.7 to 109.8 fps in Hyrule Field, 2.9% more. A fight showed no clear difference.
- **Two large images no longer hold up Hyrule Field.** The game reads back two screen-sized images in one frame. Headchii now gets the memory for them ready ahead of time and writes them straight into it. Measured: The longest frame in Hyrule Field went from 23.3 to 18.5 ms. The average fps did not clearly change.
- **Groups of draws are prepared earlier.** Some draws take their size from the graphics card. Headchii now copies those sizes ahead of the drawing, so the drawing is interrupted less. Measured: 106.0 to 106.7 fps in Hyrule Field, 0.6% more.
- **A shorter loading screen.** Large copies to the graphics card are shared among up to eight idle processor threads. Measured: The longest frame while the world loads, behind the black screen, went from 406 to 351 ms on average over two runs each.

Six of these changes were also measured together, off against on: the driver calls, the game’s memory, places you just saw, number handling, groups of draws and the shared copies.

| Scene, test version | Off | On | Change |
|---|---:|---:|---:|
| First 180 degree turn after loading | 103.6 fps | 110.3 fps | +6.4% |
| Hyrule Field, turning | 103.7 fps | 108.4 fps | +4.5% |
| Castle Town, turning | 90.4 fps | 93.9 fps | +3.9% |
| Enemy fight | 89.7 fps | 90.6 fps | +1.0%, not a clear gain |

The longest frame of the first turn went from 55.6 to 39.3 ms. Each scene had two runs off and two runs on. In Castle Town and in the fight, other programs kept the PC busier during runs with the changes off, so part of those two gains may come from that. The first pair of runs in Castle Town alone gave 1.5%.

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

All these defaults also hold if you keep your own `nx2_switches.txt`. A line in that file wins over the built-in value and over the settings. [The change log](https://github.com/NNHeadPOV/Headchii/blob/headchii-v1.6/CHANGES.md#v16) names every switch.

## The first start

**On NVIDIA cards, the first start of 1.6 prepares the shaders once more**, even if 1.5 had already finished. The faster number handling needs it, and it only works with NVIDIA’s driver. Let the preparation finish before you play. Later starts skip it. You do not have to delete anything. On our test PC it took 46 seconds for 11,280 shaders with a test version, and the graphics driver already knew some of them. In 1.5 it was 76 seconds. Other PCs can take longer.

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

The Windows x64 build was trained on starting and loading, Castle Town, the fountain, Hyrule Field, an enemy fight and a 180 degree turn, each with the GPU, CPU Asynchronous V2 and CPU texture decoders. We ran the finished 1.6 on our test PC: the unit tests, a first start and the four scenes above.

The comparison of 1.5 with 1.4, Lichii 2026.12.3 and Fritchii 6.5 is in [the change log](https://github.com/NNHeadPOV/Headchii/blob/headchii-v1.6/CHANGES.md#v15).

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

## New graphics settings

Restart Headchii after you change one of the first three.

- **Performance profile:** Automatic, **16 GB or more** or **Under 16 GB**. Automatic goes by the memory of your graphics card. In 1.6 both profiles hold the same settings, so the choice makes no difference yet.
- **Make textures ahead while loading:** off by default. It loads nearby textures a little at a time before you see them. The longest frame of the first turn went from 55.0 to 35.1 ms, and Headchii used about 6 GB more graphics memory (test version, uncompressed textures). Only turn it on with more than 16 GB.
- **Keep freed buffers:** Automatic, On or Off. This is the setting for places you just saw. On Windows, Automatic turns it on from 16 GB up.
- **ASTC Recompression Method:** has the new choice **BC7 (High quality)**. BC3 stays the default.

If you set one of the new switches in your own `nx2_switches.txt`, your value wins over these settings.

## DLSS presets

A DLSS preset is the NVIDIA model that builds the picture. You choose it with **DLSS model** in the graphics settings. The default (Automatic) uses preset K.

**Preset M: the square blocks are repaired.** Preset M showed small square blocks in bright lights such as a hit flash or a shield parry. 1.6 marks those lights for DLSS. The repair is on by default and only acts with preset M. The line `HEADCHI_DLSS_GLOW=0` in `nx2_switches.txt` turns it off.

![DLSS preset M in a fight: square blocks in a hit flash before, a smooth flash with the repair of 1.6](https://raw.githubusercontent.com/NNHeadPOV/Headchii/headchii/dist/dlss-m-repair.png)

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

## Fixes

We have not measured how often these faults happen in play. Most of these fixes are covered by automatic tests, not by a try in the game.

### Saves and files

- **Moving the save folder is safe now.** Headchii copies the saves, compares them and keeps the old ones. The last message says where they are and has an **Open Old Folder** button. If both places have saves, you can combine them in a new folder or use the new ones.
- The list of users is written completely before the old one goes. Before, a crash or a full disk at the wrong moment could make all saves look gone. If the list is damaged, Headchii brings back the users that have saves. It also no longer tells you to delete save folders without a user. After Lichii [#3901](https://github.com/zortos293/Lichii/pull/3901), [#3902](https://github.com/zortos293/Lichii/pull/3902) and [#3903](https://github.com/zortos293/Lichii/pull/3903) by Zortos.
- A crash or power loss while settings are saved no longer empties the settings file or your play times. Lichii [#1728](https://github.com/zortos293/Lichii/pull/1728) by Zortos, original changes by pabCMX.
- Restoring settings no longer deletes the oldest backup when that is the one you chose. A reset stops if the backup before it fails.
- Importing saves or mods in the Data Manager keeps the old ones until the ZIP was read. Lichii [#3488](https://github.com/zortos293/Lichii/pull/3488) by Fandry96.
- Exporting to a ZIP keeps the old file until the new one is complete.
- The Saves window works on the right folder when you set a separate save folder.
- Linking saves with Ryujinx can no longer lose both sides. Replaced saves are kept as backups. Lichii [#2245](https://github.com/zortos293/Lichii/pull/2245) by Zortos.
- Updates and DLC from .xci and .xcz files install. Lichii [#3167](https://github.com/zortos293/Lichii/pull/3167) by Zortos.
- Starting an .nsz or .xcz game with an update from the updates folder no longer crashes. Lichii [#3920](https://github.com/zortos293/Lichii/pull/3920) by Zortos.
- Mods and unpacked games with special characters in their file names are read completely. Lichii [#3873](https://github.com/zortos293/Lichii/pull/3873) by Zortos.
- Amiibo files, captures and desktop shortcuts work when the folder name has letters that the PC’s language setting does not know.
- The Data Manager no longer crashes when a file disappears or a folder cannot be made. Lichii [#2700](https://github.com/zortos293/Lichii/pull/2700) by Luke (GoatTech-42) and [#3948](https://github.com/zortos293/Lichii/pull/3948) by Zortos, based on a change by Luke.
- Installing keys from the keys folder itself no longer crashes. Lichii [#891](https://github.com/zortos293/Lichii/pull/891) by Daniel Jesús Martín Flores.
- A cut-off record in the list of shaders from play costs only that record, not the whole list.

### Controllers

- A controller you switch on while the game loads is found. Lichii [#3203](https://github.com/zortos293/Lichii/pull/3203) by burgmarcos.
- **Cancel** in the controller settings really undoes your changes. Lichii [#1904](https://github.com/zortos293/Lichii/pull/1904) by Zortos.
- A vibration strength you change during a game is kept. Lichii [#2988](https://github.com/zortos293/Lichii/pull/2988) by Daniel Jesús Martín Flores. The boxes for players 5 to 8 change the right player.
- A Joy-Con or Pro Controller that connects while the PC is busy no longer closes Headchii. We could cause this crash in a small test program. Lichii [#3987](https://github.com/zortos293/Lichii/pull/3987) by Zortos.
- A single Joy-Con no longer stays “connection lost”. Lichii [#2292](https://github.com/zortos293/Lichii/pull/2292) by Zortos, fix by ashadrian96.
- The game notices when a controller disconnects while a system screen is open. Lichii [#2931](https://github.com/zortos293/Lichii/pull/2931) by Zortos.
- Tab and Escape can be mapped to a button. For Escape, right-click the button and choose **Set to Escape**. Lichii [#2610](https://github.com/zortos293/Lichii/pull/2610) by AC-Storm-YT and [#3914](https://github.com/zortos293/Lichii/pull/3914) by Zortos.
- Controller profile names keep letters such as ä. Lichii [#2662](https://github.com/zortos293/Lichii/pull/2662) by Zortos.
- A controller hotkey that you hold fires once, not again and again. Lichii [#3907](https://github.com/zortos293/Lichii/pull/3907) by Zortos.
- Controllers on a motion server (DSU) can vibrate if the server supports it, and a server that goes silent no longer leaves a button pressed. Lichii [#3733](https://github.com/zortos293/Lichii/pull/3733) by Mendeln00 and [#2756](https://github.com/zortos293/Lichii/pull/2756) by Zortos.
- The on-screen keyboard reacts properly to a controller, and the game has the focus back afterwards. Lichii [#2956](https://github.com/zortos293/Lichii/pull/2956) by PockPock9.

### Sound

- Devices that ask for large blocks of sound, such as some Bluetooth headsets, should no longer have gaps. We have not tested a headset. Lichii [#850](https://github.com/zortos293/Lichii/pull/850) by cerroverb, [#1298](https://github.com/zortos293/Lichii/pull/1298) by myshadowww and [#3213](https://github.com/zortos293/Lichii/pull/3213) by Zortos.
- **OK** in a game’s Properties no longer ties the game to one sound device, and **Use the global value** stays set. Lichii [#2599](https://github.com/zortos293/Lichii/pull/2599) by Luke (GoatTech-42) and [#3974](https://github.com/zortos293/Lichii/pull/3974) by Zortos, continuing work by Luke.
- More limits for sound memory: a channel that does not exist counts as silence, and a sound with negative pitch stays silent. We know of no game that needs this.

### Starting, closing and the window

- “Closing software...” no longer hangs for good after a slow close. Fritchii [#57](https://github.com/Frizti/Fritchii/pull/57) by Arizona-dev.
- Closing no longer waits forever for a sound device that went silent. Lichii [#2392](https://github.com/zortos293/Lichii/pull/2392) by Daniel Jesús Martín Flores.
- A game you stop right after its start no longer hangs or crashes the next start. Lichii [#3877](https://github.com/zortos293/Lichii/pull/3877) by Zortos.
- A second close from the taskbar no longer skips the question whether you want to close. Lichii [#3973](https://github.com/zortos293/Lichii/pull/3973) by Zortos.
- Possible crashes while closing are fixed. Lichii [#3867](https://github.com/zortos293/Lichii/pull/3867), [#3852](https://github.com/zortos293/Lichii/pull/3852), [#3980](https://github.com/zortos293/Lichii/pull/3980) and [#2502](https://github.com/zortos293/Lichii/pull/2502) by Zortos.
- These no longer crash Headchii: closing the install window ([#3859](https://github.com/zortos293/Lichii/pull/3859)) or the motion test window ([#3853](https://github.com/zortos293/Lichii/pull/3853)), a system screen that ended ([#3851](https://github.com/zortos293/Lichii/pull/3851)), a settings file in use by another program ([#3846](https://github.com/zortos293/Lichii/pull/3846)) and an error at start-up ([#3864](https://github.com/zortos293/Lichii/pull/3864)), all by Zortos, and a failed screenshot ([#2638](https://github.com/zortos293/Lichii/pull/2638)) or a damaged profile picture ([#3074](https://github.com/zortos293/Lichii/pull/3074)), both by Luke (GoatTech-42).
- A maximized window stays maximized when a game starts. Lichii [#484](https://github.com/zortos293/Lichii/pull/484) by Wangdage666. Closing in full screen no longer jumps to the window first. Lichii [#2641](https://github.com/zortos293/Lichii/pull/2641) by Snyderen.
- **Limit Speed Percent** stays as you set it. Lichii [#1687](https://github.com/zortos293/Lichii/pull/1687) by Zortos, original change by BrunoSilvestre00.
- The texts in the status bar are no longer cut off in a small window.

### Graphics and processor

- AMD cards with less than 5 GB: running out of graphics memory no longer closes Headchii in several places. We do not have such a card. After Lichii [#3886](https://github.com/zortos293/Lichii/pull/3886), [#3889](https://github.com/zortos293/Lichii/pull/3889) and [#3989](https://github.com/zortos293/Lichii/pull/3989) by Zortos.
- AMD RDNA4 cards with **Mesh Shaders** on Native and an old driver: a crash is avoided. Not tested on such a card. Ported in part from Lichii [#3830](https://github.com/zortos293/Lichii/pull/3830) by Zortos.
- The setup of an image is removed before the image itself is used again. We have not seen a fault from this in play.
- An unsigned division of two fixed numbers could return the wrong result. We do not know of a game that uses it.
- Four more fixes for graphics faults that we have not seen in *Ocarina of Time*: images joined with a wrong layout ([#3828](https://github.com/zortos293/Lichii/pull/3828) by Zortos), the order of image changes ([#3783](https://github.com/zortos293/Lichii/pull/3783) by Daniel Jesús Martín Flores), a driver that lists its graphics cards incompletely ([#3921](https://github.com/zortos293/Lichii/pull/3921) by Zortos) and copies of depth images with several layers ([#3946](https://github.com/zortos293/Lichii/pull/3946) by Zortos, based on a change by vibecodekun).
- The GPU texture decoder read some values before they were set. They now start at zero. This can change colours in rare texture blocks.

## Updating on Windows x64

Close Headchii and back up your portable `user/` folder if you have one. Extract **Headchii-v1.6-Windows-x64.zip** and copy the entire contents of the extracted folder into your installation. Keep `nx2_switches.txt`, `renhdrum.dll` and the `recipes/` and `profiles/` folders beside `headchii.exe`. You can keep your own `nx2_switches.txt`. The new changes work with it. Keep your saves, settings and shader cache. On NVIDIA cards, let the one new shader preparation finish before you play.

SHA-256 of Headchii-v1.6-Windows-x64.zip
dfefe8cc6bf601947bc0363ba0b1bcbd22a2acf5f08eaf13c448b8b00191d1a6

### Pull requests to Lichii

As of December 25, 2026, Lichii has merged 30 of our 38 pull requests. The other 8 are open.

- Merged since 1.5: [#3657](https://github.com/zortos293/Lichii/pull/3657), [#3659](https://github.com/zortos293/Lichii/pull/3659), [#3673](https://github.com/zortos293/Lichii/pull/3673), [#3677](https://github.com/zortos293/Lichii/pull/3677), [#3680](https://github.com/zortos293/Lichii/pull/3680), [#3681](https://github.com/zortos293/Lichii/pull/3681), [#3684](https://github.com/zortos293/Lichii/pull/3684), [#3689](https://github.com/zortos293/Lichii/pull/3689), [#3690](https://github.com/zortos293/Lichii/pull/3690), [#3691](https://github.com/zortos293/Lichii/pull/3691), [#3692](https://github.com/zortos293/Lichii/pull/3692), [#3693](https://github.com/zortos293/Lichii/pull/3693), [#3697](https://github.com/zortos293/Lichii/pull/3697), [#3699](https://github.com/zortos293/Lichii/pull/3699), [#3819](https://github.com/zortos293/Lichii/pull/3819), [#3824](https://github.com/zortos293/Lichii/pull/3824), [#3882](https://github.com/zortos293/Lichii/pull/3882) and [#3883](https://github.com/zortos293/Lichii/pull/3883).
- Open: [#3676](https://github.com/zortos293/Lichii/pull/3676), [#3683](https://github.com/zortos293/Lichii/pull/3683), [#3694](https://github.com/zortos293/Lichii/pull/3694), [#3696](https://github.com/zortos293/Lichii/pull/3696), [#3755](https://github.com/zortos293/Lichii/pull/3755), [#3757](https://github.com/zortos293/Lichii/pull/3757), [#3758](https://github.com/zortos293/Lichii/pull/3758) and [#3818](https://github.com/zortos293/Lichii/pull/3818). [#3755](https://github.com/zortos293/Lichii/pull/3755) adds CPU Asynchronous V2.

Headchii is an independent fork where we test changes in *Ocarina of Time* and submit selected fixes to Lichii.

---

Thanks to Frizti for Fritchii and the shader precompile system, Dark for Dynamic FPS, Three-Dola for RenHDrum, and the Lichii contributors.

Thank you to Zortos for creating and running the Lichii project, which Fritchii and Headchii are built on, and for taking our pull requests.
