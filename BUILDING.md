# Building Headchii on Windows x64

The default public build uses the supplied **Ocarina of Time profile** and a **generic x64 CPU target**. The profile was trained with Ocarina of Time on one PC. Performance depends on your hardware and workload. You can also [build without a profile](#build-without-a-profile) or [train your own](PGO-TRAINING.md).

## Prerequisites

| Component | What to install |
|---|---|
| Windows development tools | Visual Studio 2022 or newer, or its Build Tools, with Desktop development with C++, the x64 MSVC tools and a Windows SDK. Use an **x64** developer shell. |
| LLVM for Windows x64 | Use LLVM **22** with matching `clang-cl`, `lld-link`, `llvm-lib` and `llvm-profdata`. Put its `bin` directory first on `PATH`. The supplied profile requires `llvm-profdata` 22. |
| Build tools | CMake 3.31 or newer, Ninja and Git on `PATH`. Install Python 3 for profile localization. Keep network access available for dependency downloads on first configure. |
| Graphics | The Vulkan SDK, including `glslangValidator`, and a working Vulkan graphics driver for running the application. |
| Qt and other libraries | These commands fetch the bundled Qt 6, SDL3, FFmpeg and OpenSSL packages. A separate Qt installation is optional. |

The reference toolchain used LLVM **22.1.8**, MSVC tools **14.52.37025**, Windows SDK **10.0.26100.0**, CMake **4.5.1**, Vulkan SDK **1.4.363.1** and bundled Qt **6.11.1**. These are reproduction details. The project sets its CMake minimum separately.

The Windows x64 clang-cl build enables SSE4.1 and CMPXCHG16B even with CPU tuning disabled. Verify those features on older CPUs and virtual machines. Individual rendering and emulation features can have additional requirements.

## Configure and build

Clone the repository (`headchii` branch) if you do not already have a checkout:

```powershell
git clone -b headchii https://github.com/nnheadpov/Headchii.git
cd Headchii
```

Open **Developer PowerShell for Visual Studio** with the x64 target selected. Change to the directory containing the top-level `CMakeLists.txt`. Start with a fresh build directory. Remove any local compiler flag or toolchain overrides from the shell before configuring.

Run both setup blocks once per shell. The same `$options` array is used for [optional profile training](PGO-TRAINING.md).

```powershell
$ErrorActionPreference = 'Stop'
Get-Command cmake, ninja, git, rc.exe, ml64.exe, clang-cl.exe, lld-link.exe, llvm-lib.exe, glslangValidator

$cc = (Get-Command clang-cl.exe -CommandType Application | Select-Object -First 1).Source
$linker = (Get-Command lld-link.exe -CommandType Application | Select-Object -First 1).Source
$archiver = (Get-Command llvm-lib.exe -CommandType Application | Select-Object -First 1).Source
$llvm = Split-Path -Parent $cc
$source = (Get-Item -LiteralPath .).FullName
$options = @(
    '-G', 'Ninja', '-DCMAKE_BUILD_TYPE=Release',
    "-DCMAKE_C_COMPILER:FILEPATH=$cc", "-DCMAKE_CXX_COMPILER:FILEPATH=$cc",
    "-DCMAKE_LINKER:FILEPATH=$linker", "-DCMAKE_AR:FILEPATH=$archiver",
    '-DENABLE_QT=ON', '-DYUZU_USE_BUNDLED_QT=ON', '-DYUZU_USE_BUNDLED_SDL3=ON',
    '-DYUZU_USE_BUNDLED_FFMPEG=ON', '-DYUZU_USE_BUNDLED_OPENSSL=ON',
    '-DENABLE_UPDATE_CHECKER=OFF', '-DUSE_DISCORD_PRESENCE=OFF',
    '-DBUILD_TESTING=OFF', '-DYUZU_TESTS=ON', '-DYUZU_CMD=OFF',
    '-DYUZU_ROOM=OFF', '-DYUZU_ROOM_STANDALONE=OFF', '-DENABLE_WERROR=ON',
    '-DCMAKE_DISABLE_PRECOMPILE_HEADERS=ON', '-DUSE_CCACHE=OFF', '-DENABLE_LTO=OFF'
)
```

Check the printed tool locations. If the SDK tools are missing, reopen an x64 developer shell after installing them.

Check the printed paths. Configure the tests to match the release configuration, then build only the GUI target. Keep the compiler diagnostics enabled. The next block selects ThinLTO explicitly for the clang-cl release build. The general CMake LTO option stays off so it cannot add a second LTO mode. The reference release uses /GS- across the build. This disables stack cookie checks. Review this tradeoff for your own distribution.

```powershell
function Get-HeadchiReleaseOptions([string]$OutputDirectory) {
    $src = $source.Replace('\','/')
    $out = $OutputDirectory.Replace('\','/')
    $diag = '/clang:-mllvm /clang:-pgo-warn-missing-function /clang:-mllvm /clang:-no-pgo-warn-mismatch-comdat-weak=false -Wno-error=profile-instr-out-of-date -Wno-error=profile-instr-unprofiled -Wno-error=backend-plugin'
    $base = "/GS- -DWIN32 -D_WINDOWS -DNOMINMAX -fmacro-prefix-map=$src/= $diag"
    $release = '/O2 /Ob2 /DNDEBUG -flto=thin'
    @(
        "-DCMAKE_C_FLAGS=$base", "-DCMAKE_CXX_FLAGS=-EHsc $base",
        "-DCMAKE_C_FLAGS_RELEASE=$release", "-DCMAKE_CXX_FLAGS_RELEASE=$release",
        "-DCMAKE_EXE_LINKER_FLAGS=/OPT:REF /OPT:ICF /OPT:lldlto=3 /mllvm:-enable-ext-tsp-block-placement /lldltocache:$out/.lto-cache",
        '-DCMAKE_JOB_POOLS:STRING=link=1', '-DCMAKE_JOB_POOL_LINK=link',
        '-DCMAKE_EXPORT_COMPILE_COMMANDS=ON'
    )
}
```

Use short paths without spaces for the release flag strings. LLVM 22 clang-cl can ignore the macro prefix map. The localizer uses the actual compilation paths. Inspect binaries for embedded build paths before sharing. Sparse training profiles omit functions that training never executed. Check for control-flow mismatches separately from absent functions.

### Default build

The supplied `headchii-oot.profdata` uses repository-relative names. The localization step maps them to your checkout and build directory. Keep the generated profile local, since it contains absolute paths. Repeat localization if you move the source or build directory or update the supplied profile. Pass `USE` explicitly to CMake.

A short checkout path avoids an extra dependency. If the localizer requests `xxhash`, shorten the path or install `xxhash` in a Python virtual environment and run the commands with that environment active. The isolated Python invocation skips user-site packages.

```powershell
Get-Command python
$build = Join-Path $source 'build'
New-Item -ItemType Directory -Path $build -Force | Out-Null
$profileFile = Join-Path $build 'local-only.profdata'
python -I -B localize-profile.py --profile headchii-oot.profdata `
    --source $source --build $build --output $profileFile --llvm $llvm
if ($LASTEXITCODE) { throw 'Profile localization failed' }

$releaseFlags = Get-HeadchiReleaseOptions $build
cmake -S . -B $build @options @releaseFlags -DHEADCHI_PGO_MODE=USE "-DHEADCHI_PGO_PROFILE=$profileFile"
if ($LASTEXITCODE) { throw 'Configure failed' }
cmake --build $build --target yuzu
if ($LASTEXITCODE) { throw 'Build failed' }
```

The target is `yuzu`. The Windows executable is **`build/bin/headchii.exe`**. Keep the generated `nx2_switches.txt` beside it. CMake copies this file from `dist` after linking. A user switch file or environment variable may override these defaults. The build does not include game data or optional NVIDIA runtime plugins.

For later source edits, rerun the build command. If memory runs low, add `--parallel 4` or a smaller value to that command. When changing the compiler, target CPU or profile mode, choose a new build directory to avoid reusing stale settings.

## Build without a profile

If you do not have the supplied profile or want a baseline for comparison, use the setup blocks above and a separate directory. This build skips localization and training.

```powershell
cmake -S . -B build-plain @options -DHEADCHI_PGO_MODE=OFF
if ($LASTEXITCODE) { throw 'Configure failed' }
cmake --build build-plain --target yuzu
if ($LASTEXITCODE) { throw 'Build failed' }
```

## Optional local CPU tuning

Use the same setup blocks and configure a separate directory. This selects the CPU visible to the compiler. The resulting executable can require instructions missing from another machine. The following example keeps the supplied profile and localizes it for the new build directory.

```powershell
$native = @('-DYUZU_BUILD_PRESET=custom', '-DHEADCHI_MARCH=native', '-DHEADCHI_MTUNE=native')
$build = Join-Path $source 'build-native'
New-Item -ItemType Directory -Path $build -Force | Out-Null
$profileFile = Join-Path $build 'local-only.profdata'
python -I -B localize-profile.py --profile headchii-oot.profdata `
    --source $source --build $build --output $profileFile --llvm $llvm
if ($LASTEXITCODE) { throw 'Profile localization failed' }
$releaseFlags = Get-HeadchiReleaseOptions $build
cmake -S . -B $build @options @releaseFlags @native -DHEADCHI_PGO_MODE=USE "-DHEADCHI_PGO_PROFILE=$profileFile"
if ($LASTEXITCODE) { throw 'Native configure failed' }
cmake --build $build --target yuzu
if ($LASTEXITCODE) { throw 'Native build failed' }
```

For a binary intended for others, use the generic CPU target. If selecting a named `YUZU_BUILD_PRESET` instead, leave both `HEADCHI_MARCH` and `HEADCHI_MTUNE` unset.

## Using an installed Qt

For this alternative, replace `-DYUZU_USE_BUNDLED_QT=ON` with `-DYUZU_USE_BUNDLED_QT=OFF` in the setup block. Add `"-DCMAKE_PREFIX_PATH=$env:QTDIR"` to the array after setting `QTDIR` to the root of your MSVC x64 Qt 6 installation. Include Core, Gui, Widgets, Charts, Concurrent and Network from the same Qt version. Make `windeployqt` available for runtime DLL and plugin deployment. Configure in a fresh directory.
