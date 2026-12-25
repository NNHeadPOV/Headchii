## Headchii v1.6

- On NVIDIA cards the first start after this update prepares the shaders once. Let it finish before you play
- Zelda Ocarina of Time: smoother quick turns, shorter slow frames in Hyrule Field and a shorter loading screen. Headchii learns a place while you play, so later visits are smoother than the first
- Real HDR with DLSS: with HDR output on, bright highlights are no longer cut off
- Adult Link has his own motion in DLSS
- Enemies, villagers and Epona have their own motion in DLSS
- DLSS preset M: the square blocks in bright lights are repaired
- The first DLSS picture no longer freezes the game. With preset K the loading screen takes 8.4 seconds longer once and says so
- New choice under ASTC Recompression Method: BC7 (High quality). It looks better than BC3 and needs about 1 GB more graphics memory. BC3 stays the default
- New graphics settings: Performance profile, Make textures ahead while loading, and Keep freed buffers
- Vibration for all supported controllers. We have not tried it with a real controller, so please report what works and what does not
- The game keeps its real speed down to 10 fps, and FSR 1 no longer makes the picture grainy in a small window
- Many fixes for saves, controllers, sound and closing. See the release notes

Based on Fritchii v6.5 by Frizti. Shader precompile system by Frizti (Fritchii). Dynamic FPS by Dark. DualSense and Steam Controller haptics adapted from RenHDrum by Three-Dola.

Thank you to Zortos for creating and running the Lichii project, which Fritchii and Headchii are built on, and for taking our pull requests.

Thank you to Zortos and the Lichii contributors, whose fixes and translator work are ported here, and to the projects Lichii and Fritchii build on: Eglantine (original developer Camille LaVey), Eden, yuzu and Sudachi, and all their contributors.

## Headchii v1.5

- The first start after this update prepares the shaders once. Let it finish before you play
- Zelda Ocarina of Time does less repeated work and has shorter slow frames in 180 degree turns. See the release notes for what we measured
- The performance overlay shows real working time, has a new Worker row and names what really limits your frame rate
- Sound fixes: sound used the wrong filter, which made most of it slightly dull, and sound memory is now protected
- Graphics and stability fixes: draws that could be missing (flicker reported in Kokiri Forest), possible crashes with controllers and game memory, and log lines lost after a freeze

Based on Fritchii v6.5 by Frizti. Shader precompile system by Frizti (Fritchii). Dynamic FPS by Dark.

Thank you to Zortos for creating and running the Lichii project, which Fritchii and Headchii are built on, and for taking our pull requests.

Thank you to Zortos and the Lichii contributors, whose fixes and translator work are ported here, and to the projects Lichii and Fritchii build on: Eglantine (original developer Camille LaVey), Eden, yuzu and Sudachi, and all their contributors.
