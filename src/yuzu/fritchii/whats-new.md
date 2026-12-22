## Headchii v1.4

- New ASTC decoding method: CPU Asynchronous V2. It finishes a texture before showing it, to prevent characters appearing black while their textures load, and it spreads the work over your CPU's threads. GPU stays the default and your current choice is kept
- To try it: with the game closed, open Settings > Graphics > Advanced > ASTC Decoding Method
- Zelda Ocarina of Time: more pipelines are prepared before they are needed, including one behind a long freeze in combat
- Fixes for 3D textures, OpenGL texture uploads and closing the emulator
- Your shader cache stays valid

Based on Fritchii v6.5 by Frizti. Shader precompile system by Frizti (Fritchii). Dynamic FPS by Dark.

Thank you to Zortos and the Lichii contributors, whose fixes and translator work are ported here, and to the projects Lichii and Fritchii build on: Eglantine (original developer Camille LaVey), Eden, yuzu and Sudachi, and all their contributors.
