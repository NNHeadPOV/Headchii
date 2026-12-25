# Headchii changes

<!-- Before each release, check each linked PR on zortos293/Lichii, including older open PRs.
Update the date and status in this log and the README. Link each new submission.
Only mark a PR merged when GitHub confirms the merge. Distinguish related implementations. -->

## v1.6

Headchii 1.6 makes quick turns in *The Legend of Zelda: Ocarina of Time* smoother, raises the fps in fights and in Hyrule Field, adds controller vibration and fixes faults with saves, controllers, sound and closing.

### New in 1.6

The numbers in this section come from test versions on one PC (Intel Core i9-14900K and NVIDIA RTX 5090, 1440p DLAA), with the change off and on in the same program. These test versions were built without the training a finished release gets, so the finished 1.6 can differ. The numbers cannot be added up.

#### Smoother quick turns

All six are on by default, and you can turn each one off. The switch behind a point stands in brackets: set it to `0` in `nx2_switches.txt` beside `headchii.exe` and restart. **Places you just saw** has a setting instead: **Keep freed buffers** in Settings > Graphics, with Automatic, On and Off. Automatic turns it on for cards with 16 GB or more. The other five are on for every card and have no setting in 1.6. Settings for the first two come with the next update.

- **Textures for a quick turn are loaded before you turn.** Headchii remembers which textures arrived together in a place and loads those early the next time you play there. They take up to 1 GB of graphics memory. This is on for every card, but we only measured it on one with 32 GB. Measured: The longest frame of the first 180 degree turn after loading went from 35.7 to 29.3 ms. (`HEADCHI_TEXTURE_LEARN=1024`)
- **Images and shader programs for that turn are ready too.** Headchii also remembers the large images and the shader programs the turn needed. This works from the second or third time you play, and holds up to 256 MiB of graphics memory. Measured: On top of the change above, the longest frame went from 23.6 to 19.8 ms, on average over four runs each. (`HEADCHI_TARGET_LEARN=256`, `HEADCHI_PROGRAM_LEARN=1`)
- **One hitch in the middle of a turn is gone.** Protecting a piece of memory had to wait while another processor core looked at the same memory. Now it does not wait. Measured: The longest frame in that part of the turn went from 16.7 and 24.5 ms to 12.2 and 12.1 ms. (`HEADCHI_RESERVED_FAST_FAULT=1`)
- **Less work for the graphics driver when textures are used again.** Setting up a texture takes one driver call instead of two, and a texture that is used again keeps its setup. Measured: The longest frame of the first turn went from 40.6 and 32.9 ms to 30.8 and 25.9 ms. The new option to make textures ahead was on in this test. (`HEADCHI_VIEW_ONCE=2`)
- **The game’s memory is ready before the first turn.** Headchii prepares its view of the game’s memory early, not at the first use. Measured: In two pairs of runs the longest frame of the first turn went from 58.8 and 52.6 ms to 40.3 and 47.7 ms. In a later single pair it was longer, 52.8 instead of 43.8 ms. So we cannot say how much this change does alone. (`EDEN_NX2_WARM_VIEW=1`)
- **Places you just saw stay on the graphics card.** Their geometry was thrown away after two seconds and loaded again when you turned back. This is on for cards with 16 GB or more. It can take up to 1 GB while there is room. Measured: In a 180 degree turn, 1.7 instead of 3.3 frames per run took longer than 16.7 ms. It took about 0.2 GB more graphics memory. A fight showed no clear difference. (`HEADCHI_BUFFER_GC_RETAIN=1536`)

#### More fps and shorter slow frames

All four are on by default for every card and have no setting. To turn one off, set the switch in brackets to `0`. The faster number handling only acts on NVIDIA cards.

- **Faster number handling in compute programs.** Some programs add decimal numbers in shared memory. The graphics card now does this with one instruction, not with a loop that tries again. This works on NVIDIA cards only. Measured: 106.7 to 109.8 fps in Hyrule Field, 2.9% more. A fight showed no clear difference. (`HEADCHI_FLOAT_ATOMICS=1`)
- **Two large images no longer hold up Hyrule Field.** The game reads back two screen-sized images in one frame. Headchii now gets the memory for them ready ahead of time and writes them straight into it. Measured: The longest frame in Hyrule Field went from 23.3 to 18.5 ms. The average fps did not clearly change. (`HEADCHI_LAND_DIRECT=1`, `HEADCHI_LAND_TOUCH=1`)
- **Groups of draws are prepared earlier.** Some draws take their size from the graphics card. Headchii now copies those sizes ahead of the drawing, so the drawing is interrupted less. Measured: 106.0 to 106.7 fps in Hyrule Field, 0.6% more. (`HEADCHI_LIST_AHEAD=2`, `HEADCHI_LIST_AHEAD_KNOWN=2`, `HEADCHI_LIST_AHEAD_CUT=1`)
- **A shorter loading screen.** Large copies to the graphics card are shared among up to eight idle processor threads. Measured: The longest frame while the world loads, behind the black screen, went from 406 to 351 ms on average over two runs each. (`HEADCHI_COPY_SHARE=8`)

Six of these changes were also measured together, off against on: the driver calls, the game’s memory, places you just saw, number handling, groups of draws and the shared copies.

| Scene, test version | Off | On | Change |
|---|---:|---:|---:|
| First 180 degree turn after loading | 103.6 fps | 110.3 fps | +6.4% |
| Hyrule Field, turning | 103.7 fps | 108.4 fps | +4.5% |
| Castle Town, turning | 90.4 fps | 93.9 fps | +3.9% |
| Enemy fight | 89.7 fps | 90.6 fps | +1.0%, not a clear gain |

The longest frame of the first turn went from 55.6 to 39.3 ms. Each scene had two runs off and two runs on. In Castle Town and in the fight, other programs kept the PC busier during runs with the changes off, so part of those two gains may come from that. The first pair of runs in Castle Town alone gave 1.5%.

#### Picture

- **Real HDR with DLSS.** With **HDR output** on, everything brighter than your reference white was cut off before DLSS. Now the highlights stay. In our test, with a reference white of 250 nits and a peak of 550 nits, the brightest spots reached 556 nits in Hyrule Field and 550 nits in Castle Town instead of 250 (test version). These are small spots: on average 0.12% and 0.009% of the picture. The highlights also stay in fights and indoors: in a room of the Water Temple they were kept in all 69 frames we measured. There is no new setting. With HDR output off, which is the default, nothing changes. In HDR the picture is 1440p, also when you choose a higher output resolution, and FSR 3.1 or 4 as the upscaler in place of DLSS still cuts the highlights. The window filters FSR 1 and FSR 1 Soft are not used in HDR. We have not measured the fps cost. HDR uses other shaders, which are not prepared, so expect some hitches in the first minutes.
- **Adult Link has his own motion in DLSS.** DLSS needs to know how things in the picture move. Until now only young Link had his own motion there. Now adult Link has it too. This is on by default with NVIDIA DLSS, in Ocarina of Time only. In a fight and in Castle Town we measured no clear fps cost (test version), and in still pictures we saw no difference. `HEADCHI_DLSS_ACTORS=0` in `nx2_switches.txt` turns it off.
- **Enemies have their own motion in DLSS.** This covers enemies, villagers and Epona. When figures of the same kind stand close together, some of them can go without it for a moment, and so can fast limbs in a group.
- **DLSS preset M: the square blocks are repaired.** Preset M showed small square blocks in bright lights such as a shield parry. Headchii now marks those lights for DLSS. This is on by default and only acts with preset M. The other presets are unchanged. We checked pictures from a fight twice, both times without knowing which were repaired. Without the repair, 4 and 3 of 19 big lights and 6 and 7 of 41 small glows had blocks. With it, none of 36 and none of 56 had any (test version). Pictures of the same light count once. DLSS presets has a picture. Edges did not shimmer clearly more. In a fight and in Hyrule Field we measured no clear change of the fps (test version).
- **The first DLSS picture no longer freezes the game.** NVIDIA’s driver prepares the DLSS model once per PC. Before, the game stood still for that, about 9 seconds with preset K. Now it happens in the loading screen: 8.4 seconds with preset K, where a line on the screen says so, and 1.3 seconds with preset M. At the next start it took 0.07 seconds (test version). A new graphics driver may need it again.
- **Less repeated work for DLSS.** Three small DLSS changes are on by default. The part that draws young Link’s motion is built once instead of again and again, and the graphics card waits for less (both after Lichii [#3166](https://github.com/zortos293/Lichii/pull/3166) by therealshulgin, still open there). There is also a second way to recognize the upscaling step of the game (Lichii [#1871](https://github.com/zortos293/Lichii/pull/1871) by Zortos). We checked the picture and saw no difference. We have not measured the fps.
- **Cleaner picture in a small window.** When the picture is larger than the window or screen, FSR 1 made it grainy. The window filters **FSR 1** and **FSR 1 Soft** now switch to a plain filter in that case. Nothing changes when the window is as large as the picture. After Lichii [#3985](https://github.com/zortos293/Lichii/pull/3985) by Zortos.
- **BC7, a better way to compress textures.** The list **ASTC Recompression Method** has a new choice, **BC7 (High quality)**. The graphics card makes these textures itself. In our test pictures they were closer to the original than BC3. BC7 needs less graphics memory than uncompressed textures and about 0.9 to 1.1 GB more than BC3. Against uncompressed textures, Castle Town went from 90.5 to 95.4 fps. A fight showed no clear difference, 93.6 and 93.3 fps (test version). With the other changes of 1.6 on, two more places showed no clear difference either. Against BC3 the average fps showed no clear difference.
- **BC3 stays the default for every card.** Nothing changes unless you choose BC7 yourself. In our fight test the 1% low was lower with BC7: 64.1 and 61.7 fps against 69.9 and 75.8 with BC3 (test version). In Castle Town we saw no difference.

| Most graphics memory in use, test version | Uncompressed | BC7 | BC3 |
|---|---:|---:|---:|
| Castle Town | 10,042 MiB | 8,024 MiB | 7,156 MiB |
| Enemy fight | 8,568 MiB | 6,476 MiB | 5,335 MiB |

#### Playing

- **Vibration for all supported controllers.** This includes the DualSense’s own haptics, which are on by default on Windows, and experimental support for the 2026 Steam Controller through the rumble mode **RenHDrum**, which is off by default. Your own vibration settings stay in control. They are under Settings > Controls > Vibration > Configure: a box for each player, **Enable DualSense HD Haptics** and the list **Rumble mode** with Standard and **HD rumble (RenHDrum)**. **We have not tried any of this with a real controller yet.** Please report what works and what does not. Based on Lichii [#3487](https://github.com/zortos293/Lichii/pull/3487), [#1497](https://github.com/zortos293/Lichii/pull/1497) and [#1499](https://github.com/zortos293/Lichii/pull/1499) by Zortos, [#3162](https://github.com/zortos293/Lichii/pull/3162) by Suxto, [#1583](https://github.com/zortos293/Lichii/pull/1583) by samaBR85 and [#1965](https://github.com/zortos293/Lichii/pull/1965) by Lkubt. The haptics are adapted from [RenHDrum](https://github.com/trzz1214/RenHDrum) by Three-Dola.
- **No slow motion when the fps drop below 20.** The game used to slow down below 20 fps. That limit is now 10 fps. Lichii [#584](https://github.com/zortos293/Lichii/pull/584) by Zortos, original change by ctgl1987. We tested it at 12 fps: the game kept its real speed, and without the change it ran at 60 % of it. We have not measured other rates. Always on: it is part of the built-in frame rate patch and has no switch of its own.
- **Motion controls stop when you stop.** The tilt no longer drifts for seconds after a swing. Aiming can feel different. We have not tried this with a real controller. Always on. Lichii [#1396](https://github.com/zortos293/Lichii/pull/1396) by Lancito01.
- **No black flash when the item menu closes.** The scene behind the menu could flash black for a moment above 60 fps. In our own test the menu opened and closed without a flash, but we did not see the flash without the fix either. Lichii [#3899](https://github.com/zortos293/Lichii/pull/3899) by Zortos.

All these defaults also hold if you keep your own `nx2_switches.txt`. A line in that file wins over the built-in value and over the settings. More switches of 1.6:

- `HEADCHI_FSR_SHRINK=1`: the plain window filter for a picture larger than the window.
- `HEADCHI_BC7=1`: makes the choice **BC7 (High quality)** work. With `0` that choice acts as BC3.
- `HEADCHI_NO_MENU_FLASH_FIX=1`: turns off the fix for the black flash.
- `HEADCHI_ZELDA_HDR`: not set, the highlights follow the setting **HDR output**. `0` cuts them as before.
- `HEADCHI_DLSS_ACTORS`: own motion in DLSS. `1` is for adult Link, `3` for all figures, `0` turns it off.
- `HEADCHI_DLSS_GLOW`: the repair for preset M. Not set, it is on with preset M only. `0` turns it off.
- `HEADCHI_DLSS_WARM=1`: prepares the DLSS model in the loading screen.
- `HEADCHI_DLSS_LINK_KEEP=1`, `HEADCHI_DLSS_WAITS=1`, `HEADCHI_DLSS_GUEST_KEY=1`: the three small DLSS changes. `0` turns one off.

### The first start

**On NVIDIA cards, the first start of 1.6 prepares the shaders once more**, even if 1.5 had already finished. The faster number handling needs it, and it only works with NVIDIA’s driver. Let the preparation finish before you play. Later starts skip it. You do not have to delete anything. On our test PC it took 46 seconds for 11,280 shaders with a test version, and the graphics driver already knew some of them. In 1.5 it was 76 seconds. Other PCs can take longer.

The shader recipe is unchanged from 1.5. On NVIDIA cards, changing `HEADCHI_FLOAT_ATOMICS` starts one more preparation.

### Measured gains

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

#### Settings used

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

### New graphics settings

Restart Headchii after you change one of the first three.

- **Performance profile:** Automatic, **16 GB or more** or **Under 16 GB**. Automatic goes by the memory of your graphics card. In 1.6 both profiles hold the same settings, so the choice makes no difference yet.
- **Make textures ahead while loading:** off by default. It loads nearby textures a little at a time before you see them. The longest frame of the first turn went from 55.0 to 35.1 ms, and Headchii used about 6 GB more graphics memory (test version, uncompressed textures). Only turn it on with more than 16 GB.
- **Keep freed buffers:** Automatic, On or Off. This is the setting for places you just saw. On Windows, Automatic turns it on from 16 GB up.
- **ASTC Recompression Method:** has the new choice **BC7 (High quality)**. BC3 stays the default.

If you set one of the new switches in your own `nx2_switches.txt`, your value wins over these settings.

### Fixes

We have not measured how often these faults happen in play. Most of these fixes are covered by automatic tests, not by a try in the game.

#### Saves and files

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

#### Controllers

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

#### Sound

- Devices that ask for large blocks of sound, such as some Bluetooth headsets, should no longer have gaps. We have not tested a headset. Lichii [#850](https://github.com/zortos293/Lichii/pull/850) by cerroverb, [#1298](https://github.com/zortos293/Lichii/pull/1298) by myshadowww and [#3213](https://github.com/zortos293/Lichii/pull/3213) by Zortos.
- **OK** in a game’s Properties no longer ties the game to one sound device, and **Use the global value** stays set. Lichii [#2599](https://github.com/zortos293/Lichii/pull/2599) by Luke (GoatTech-42) and [#3974](https://github.com/zortos293/Lichii/pull/3974) by Zortos, continuing work by Luke.
- More limits for sound memory: a channel that does not exist counts as silence, and a sound with negative pitch stays silent. We know of no game that needs this.

#### Starting, closing and the window

- “Closing software...” no longer hangs for good after a slow close. Fritchii [#57](https://github.com/Frizti/Fritchii/pull/57) by Arizona-dev.
- Closing no longer waits forever for a sound device that went silent. Lichii [#2392](https://github.com/zortos293/Lichii/pull/2392) by Daniel Jesús Martín Flores.
- A game you stop right after its start no longer hangs or crashes the next start. Lichii [#3877](https://github.com/zortos293/Lichii/pull/3877) by Zortos.
- A second close from the taskbar no longer skips the question whether you want to close. Lichii [#3973](https://github.com/zortos293/Lichii/pull/3973) by Zortos.
- Possible crashes while closing are fixed. Lichii [#3867](https://github.com/zortos293/Lichii/pull/3867), [#3852](https://github.com/zortos293/Lichii/pull/3852), [#3980](https://github.com/zortos293/Lichii/pull/3980) and [#2502](https://github.com/zortos293/Lichii/pull/2502) by Zortos.
- These no longer crash Headchii: closing the install window ([#3859](https://github.com/zortos293/Lichii/pull/3859)) or the motion test window ([#3853](https://github.com/zortos293/Lichii/pull/3853)), a system screen that ended ([#3851](https://github.com/zortos293/Lichii/pull/3851)), a settings file in use by another program ([#3846](https://github.com/zortos293/Lichii/pull/3846)) and an error at start-up ([#3864](https://github.com/zortos293/Lichii/pull/3864)), all by Zortos, and a failed screenshot ([#2638](https://github.com/zortos293/Lichii/pull/2638)) or a damaged profile picture ([#3074](https://github.com/zortos293/Lichii/pull/3074)), both by Luke (GoatTech-42).
- A maximized window stays maximized when a game starts. Lichii [#484](https://github.com/zortos293/Lichii/pull/484) by Wangdage666. Closing in full screen no longer jumps to the window first. Lichii [#2641](https://github.com/zortos293/Lichii/pull/2641) by Snyderen.
- **Limit Speed Percent** stays as you set it. Lichii [#1687](https://github.com/zortos293/Lichii/pull/1687) by Zortos, original change by BrunoSilvestre00.
- The texts in the status bar are no longer cut off in a small window.

#### Graphics and processor

- AMD cards with less than 5 GB: running out of graphics memory no longer closes Headchii in several places. We do not have such a card. After Lichii [#3886](https://github.com/zortos293/Lichii/pull/3886), [#3889](https://github.com/zortos293/Lichii/pull/3889) and [#3989](https://github.com/zortos293/Lichii/pull/3989) by Zortos.
- AMD RDNA4 cards with **Mesh Shaders** on Native and an old driver: a crash is avoided. Not tested on such a card. Ported in part from Lichii [#3830](https://github.com/zortos293/Lichii/pull/3830) by Zortos.
- The setup of an image is removed before the image itself is used again. We have not seen a fault from this in play.
- An unsigned division of two fixed numbers could return the wrong result. We do not know of a game that uses it.
- Four more fixes for graphics faults that we have not seen in *Ocarina of Time*: images joined with a wrong layout ([#3828](https://github.com/zortos293/Lichii/pull/3828) by Zortos), the order of image changes ([#3783](https://github.com/zortos293/Lichii/pull/3783) by Daniel Jesús Martín Flores), a driver that lists its graphics cards incompletely ([#3921](https://github.com/zortos293/Lichii/pull/3921) by Zortos) and copies of depth images with several layers ([#3946](https://github.com/zortos293/Lichii/pull/3946) by Zortos, based on a change by vibecodekun).
- The GPU texture decoder read some values before they were set. They now start at zero. This can change colours in rare texture blocks.

### Known issues and what we are working on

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

#### DLSS presets in 1.6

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

### Pull requests to Lichii in 1.6

As of December 25, 2026, Lichii has merged 30 of our 38 pull requests. The other 8 are open.

- Merged since 1.5: [#3657](https://github.com/zortos293/Lichii/pull/3657), [#3659](https://github.com/zortos293/Lichii/pull/3659), [#3673](https://github.com/zortos293/Lichii/pull/3673), [#3677](https://github.com/zortos293/Lichii/pull/3677), [#3680](https://github.com/zortos293/Lichii/pull/3680), [#3681](https://github.com/zortos293/Lichii/pull/3681), [#3684](https://github.com/zortos293/Lichii/pull/3684), [#3689](https://github.com/zortos293/Lichii/pull/3689), [#3690](https://github.com/zortos293/Lichii/pull/3690), [#3691](https://github.com/zortos293/Lichii/pull/3691), [#3692](https://github.com/zortos293/Lichii/pull/3692), [#3693](https://github.com/zortos293/Lichii/pull/3693), [#3697](https://github.com/zortos293/Lichii/pull/3697), [#3699](https://github.com/zortos293/Lichii/pull/3699), [#3819](https://github.com/zortos293/Lichii/pull/3819), [#3824](https://github.com/zortos293/Lichii/pull/3824), [#3882](https://github.com/zortos293/Lichii/pull/3882) and [#3883](https://github.com/zortos293/Lichii/pull/3883).
- Open: [#3676](https://github.com/zortos293/Lichii/pull/3676), [#3683](https://github.com/zortos293/Lichii/pull/3683), [#3694](https://github.com/zortos293/Lichii/pull/3694), [#3696](https://github.com/zortos293/Lichii/pull/3696), [#3755](https://github.com/zortos293/Lichii/pull/3755), [#3757](https://github.com/zortos293/Lichii/pull/3757), [#3758](https://github.com/zortos293/Lichii/pull/3758) and [#3818](https://github.com/zortos293/Lichii/pull/3818). [#3755](https://github.com/zortos293/Lichii/pull/3755) adds CPU Asynchronous V2.

Thank you to Zortos for creating and running the Lichii project, which Fritchii and Headchii are built on, and for taking our pull requests.

## v1.5

**The first start of 1.5 prepares the shaders once more**, even if 1.4 had already finished. 1.5 changes some of them. Let it finish before you play. Later starts skip it. You do not have to delete anything. On our test PC (Intel Core i9-14900K and NVIDIA RTX 5090) it took 76 seconds for 11,280 shaders. The first picture of the game came after 105 seconds, and after about 9 seconds in the next three starts. We measured the preparation once. Other PCs can take longer.

The shader recipe and cache version are unchanged from 1.4. Changing `HEADCHI_ROUTE_DIRECT` also starts one more preparation. The Windows x64 build was trained on startup and loading, Castle Town, the fountain, Hyrule Field and a fight. Each route ran with three ASTC decoders: GPU, CPU Asynchronous V2 and CPU.

### Measured gains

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

#### Settings used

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

### What we tested

We ran 1.5 on our test PC: with all four ASTC decoders in Castle Town, with only six processor threads, in a fight and through the menus. We also updated a 1.4 folder, and no setting was lost. After these checks and the comparison above, we only removed a few menu entries and started the final program once more.

The longest stop while loading Castle Town, one run each:

| ASTC decoder | 1.5 | 1.4 |
|---|---:|---:|
| GPU | 1.18 s, first start with the shader preparation | 0.63 s |
| CPU Asynchronous V2 | 0.69 s | 0.64 s |
| CPU Asynchronous | 0.68 s | 0.63 s |
| CPU | 2.96 s | 2.95 s |

One run each does not show whether 1.5 loads faster or slower than 1.4.

### Speed

The first seven are switches. They are built into 1.5 and on by default, also if you keep your `nx2_switches.txt` from 1.4. To turn one off, set it to `0` in that file and restart.

The numbers below come from test versions on the same PC, with only that one change off and on. They cannot be added up. The tables above compare the finished releases.

- **Graphics programs find their data faster.** Many programs in *Ocarina of Time* searched a list of buffers at every read, although the right buffer was already known. Now one check replaces the search. If the check fails, the old search runs. Measured: In a fight, the graphics card needed 8.5 ms per frame instead of 10.3 ms. In a separate fight test, the average fps did not change. (`HEADCHI_ROUTE_DIRECT=1`)
- **Compute programs start with fewer checks.** Headchii walked through up to 16 MiB of memory several times before each compute program. Now it remembers what it found and checks only what may have changed. Measured: 2.4% and 3.2% more fps in two fight tests. (`HEADCHI_BIND_WALK=1`)
- **Fewer interruptions between small GPU copies.** A copy that overwrote an earlier one ended the batch of copies. Now the outdated copy is dropped and the batch stays open. Measured: 85.6 to 89.7 fps in a fight, 4.7% more. (`HEADCHI_COPY_REPLACE=2`)
- **Two busy threads get in each other’s way less.** The graphics engine thread and the render thread kept their data side by side in memory, so the CPU cores kept passing it back and forth. Now each has its own space. Measured: 2.4% more fps in Castle Town and 2.9% more in a 180 degree turn. (`HEADCHI_BACK_LINES=1`)
- **Cheaper bookkeeping.** Headchii used slow locked instructions to count the game’s constant data for a line in the log. Now it counts without them. 1.4 had this switch, but it was off. Measured: 1.0% more fps in Castle Town, on top of the change above. (`HEADCHI_CB_COUNT_LEAN=1`)
- **Shorter slow frames when turning.** A single thread converted large images that go back to the game’s memory. Now up to eight threads share the work. Measured: In a 180 degree turn, the slowest frame was shorter in 11 of 14 turns, by 1.9 ms on average over all 14. The average fps did not change. (`HEADCHI_LAND_PARALLEL=8`)
- **Less waiting at the first quick turn.** When many new textures come into view at once, each one has to be set up for the graphics card, and one thread did all of that. Now a second thread does most of one step, creating the views of the textures. Measured: The slowest frame of the first 180 degree turn after loading was shorter in all seven pairs of runs, by a few milliseconds on average. The drop itself is still there. The average fps did not change. (`HEADCHI_ASTC_VIEW_OVERLAP=1`)
- **More room for translated game code on Windows.** Preparing known game code stopped early because space ran short. There are now 1,024 MiB instead of 512 MiB. Only the part in use takes up RAM. Measured: In a fight test, about 16,000 pieces of code were still translated while the game loaded, instead of about 55,000. (`FRITCHII_JIT_CACHE_MIB=1024`)

Set `FRITCHII_JIT_CACHE_MIB=512` to get the old size back.

Lichii has a related change to compute programs in [#2291](https://github.com/zortos293/Lichii/pull/2291) by Zortos, based on work by Tasa (tasarren). Headchii’s version is its own and covers graphics programs too.

### Performance overlay

- The times for **Front**, **Back**, **Render** and **Game** no longer include time a thread spends spinning while it waits. In 1.4 a waiting thread could look fully busy.
- A new **Worker** row shows the thread that records commands for the graphics driver.
- **Limited by** now names the part the others are waiting for, or two parts when they are close. **Capped** only appears when a frame rate cap is really holding the game back.

### Sound

- Sounds that the game plays at normal quality went through the wrong one of two filters. Now they use the right one. In Castle Town, where we measured it, this affected every sound. About 85% of the sound data was 0.8 to 1.0 dB too quiet above 6 kHz. The rest, played slightly faster than normal, was about 0.7 dB too loud there. The difference is small. The same port corrects the mode of the volume limiter and lets the game’s sound recording output start. Ported from Lichii [#2766](https://github.com/zortos293/Lichii/pull/2766) by Zortos, based on a change by kraibse.
- Sound mixing and its timing records could write outside their memory when a game asked for more than fits. Now they stop at the end. A sound with a negative speed plays nothing. Ported from Lichii [#3290](https://github.com/zortos293/Lichii/pull/3290), [#3291](https://github.com/zortos293/Lichii/pull/3291) and [#3292](https://github.com/zortos293/Lichii/pull/3292) by Luke (GoatTech-42).
- We added more checks of our own. A sound with speed zero could close Headchii, sound recording could write past the game’s buffer, and a wrong channel number could read outside the mixing memory. None of these can happen now.

### Fixes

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

The larger macro memory is on by default, also with an older `nx2_switches.txt`. `HEADCHI_MACRO_RAM=0` restores the old size.

### Known issues and what we are working on

These numbers come from our test PC and mostly from test versions, not from the finished 1.5.

- **A short hitch at the first quick turn.** When you turn 180 degrees for the first time after loading, for example with lock-on, the picture stutters for a moment. The longest frame took 43 to 66 ms in our last tests, while about 10 ms is normal. The game brings in many new textures at once, and Headchii has to load and set them up within a few frames. Later turns are much smoother. 1.5 makes the slowest frame a few milliseconds shorter, but the hitch is not gone. We are working on it.
- **A dip when an enemy dies.** The fps can drop for about a second, for example from 88 to 55 in one test and from 80 to 71 in another. The game then draws and calculates 10 to 25% more, and the processor prepares it too slowly for the graphics card. In two tests, one of the changes in 1.5 raised the slowest second in such fights from 62 to 70 fps on average. We are working on the rest.
- **Lower fps when you look at the distant houses in Castle Town.** At the fountain, 1.4 ran at about 80 fps in that direction and at about 90 in the others. About 40% more objects are drawn there, and the processor is the limit. We are reducing the work for each object.
- **A freeze when a shader was not prepared.** The game can stop until the missing shader is built. The longest such freeze we recorded took 227 ms. It is rare on our PC after shader preparation. We keep looking for shaders that the preparation misses.
- **A freeze while the game starts.** This happened twice in about 1,000 starts of our test versions, in two different places. We never saw it in the released 1.4. If it happens, close Headchii and start again. We do not know the cause yet. Our newer test versions record more, so that we can find it.
- **Black figures for a moment with CPU Asynchronous.** With this ASTC decoder, characters can be black for a moment when you arrive in a place. 1.4 does the same. CPU Asynchronous V2 did not show it in our test, and GPU is the default.
- **Cut-off text in the status bar.** When the window is small, some of the text at the bottom does not fit and is cut off.
- **Graphics cards with 4 GB, reported by a player.** [Issue #1](https://github.com/NNHeadPOV/Headchii/issues/1) describes missing terrain and about 6.5 fps on an AMD Radeon RX 570 with 4 GB in version 1. We could reproduce missing terrain with similar limits on our own card, and 1.1 fixed it there, so that part is most likely solved. The low fps is not explained. The card’s memory was full in that report. We do not have such a card, so new reports with a log help.

#### DLSS presets

A DLSS preset is the NVIDIA model that builds the picture. The default (Automatic) uses preset K. The first time DLSS starts with preset K, the game can stand still once for several seconds (about 8 seconds on our test PC) while NVIDIA’s driver prepares the model, and the next start did not repeat it.

Two presets showed a fault in our test pictures:

- **Preset M: small square blocks** in the bright light of a shield parry. 1.4 shows them too. 1.6 repairs them, see DLSS presets in 1.6.
- **Preset K: faint square patches** in the red glow around the fairy. They are hard to see at normal brightness, so the picture shows them brightened as well.

![The same fight with DLSS presets M, L and K](dist/dlss-presets.png)

| | Preset M | Preset L | Preset K (default) |
|---|---:|---:|---:|
| Pictures with square blocks | 8 of 27 | 0 of 27 | 0 of 36 |
| Pictures with faint square patches in the red glow | 0 of 27 | 0 of 27 | 5 of 36 |
| Sharpness, standing still | sharp | about the same as M | softer |
| Graphics card time per frame, standing still | 7.7 to 7.8 ms | 8.0 to 8.4 ms | 6.6 to 6.8 ms |

We tested with an NVIDIA RTX 5090 at 2560x1440 with DLSS at native size. Each preset ran once, in the same fight, and we judged the pictures with bright light by eye. So this does not prove that a preset never shows a fault. Preset L cost the graphics card the most time and preset K the least. We did not compare the fps.

### Pull requests to Lichii

These were the newest submissions when 1.5 was released. Lichii has since merged #3819 and #3824. The other four are open as of December 25, 2026.

- [#3755](https://github.com/zortos293/Lichii/pull/3755) adds CPU Asynchronous V2.
- [#3757](https://github.com/zortos293/Lichii/pull/3757) avoids page faults when new textures come into view on Windows.
- [#3758](https://github.com/zortos293/Lichii/pull/3758) uses shaders rebuilt at startup in the same session.
- [#3818](https://github.com/zortos293/Lichii/pull/3818) and [#3819](https://github.com/zortos293/Lichii/pull/3819) add optional counters for memory protection calls and for waits on the render thread.
- [#3824](https://github.com/zortos293/Lichii/pull/3824) corrects the distance check for direct calls from generated code.

Thank you to Zortos for creating and running the Lichii project, which Fritchii and Headchii are built on, and for taking our pull requests.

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

All nine changes below are included in Headchii 1.3. We checked the Lichii pull requests on December 25, 2026. “Merged” means the change reached Lichii’s `nx2` branch. It may take longer to appear in a release.

| Change in Headchii | Lichii PR |
| --- | --- |
| Encode signed 32-bit constants directly in 64-bit additions and subtractions. | [Merged #3680](https://github.com/zortos293/Lichii/pull/3680) |
| Reuse arithmetic flags when setting a register to zero or one with `CSET`. | [Merged #3681](https://github.com/zortos293/Lichii/pull/3681) |
| Skip redundant clearing of upper vector lanes in default-NaN mode. | [Open #3683](https://github.com/zortos293/Lichii/pull/3683) |
| Use shorter instructions for bit masks that fit in the low 32 bits. | [Merged #3699](https://github.com/zortos293/Lichii/pull/3699) |
| Prevent unused lanes from reporting an invalid operation during two-lane division. | [Merged #3693](https://github.com/zortos293/Lichii/pull/3693) |
| Keep skipped conditional comparisons from raising floating-point exceptions. | [Open #3694](https://github.com/zortos293/Lichii/pull/3694) |
| Prevent unused lanes from reporting division by zero during reciprocal and reciprocal square root estimates. | [Merged #3697](https://github.com/zortos293/Lichii/pull/3697) |
| Use the reciprocal table directly when the input and estimate are normal numbers. | [Merged #3695](https://github.com/zortos293/Lichii/pull/3695) |
| Use the reciprocal square root table directly for positive normal inputs. | [Merged #3698](https://github.com/zortos293/Lichii/pull/3698) |

## v1.2

- Rebalanced the shared x64 A64 JIT cache for compact links at 512 MiB and above. The default cache now reserves 384 MiB for far code and 128 MiB for near code. This leaves more room for recovery code and exit stubs before every core has to recompile. The total reservation stays the same, though keeping more translated code can increase physical memory use. Lichii took a different approach in [#3658](https://github.com/zortos293/Lichii/pull/3658), merged on 2026-12-20. When only the far region fills, it keeps existing blocks and places new recovery code in the near region.
- Emit a single x64 comparison when its 64-bit constant fits a signed 32-bit immediate. Wider constants still use a temporary register. Lichii merged this in [#3659](https://github.com/zortos293/Lichii/pull/3659) on December 25, 2026.
- Expanded the Ocarina of Time shader recipe from 13,514 to 14,124 records. Replace the recipe when updating. Existing caches remain usable.

## v1.1

- Added a searchable library, refreshed loading and shader preparation screens, and kept the performance strip and classic home option. The layout takes inspiration from Lichii Spotlight.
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
