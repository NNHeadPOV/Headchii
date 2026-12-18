# Optional profile-guided optimization

The [default build](BUILDING.md#default-build) uses a profile trained with Ocarina of Time on one PC. Follow this guide if you want to replace it with a profile of your own play. Training is optional. Gains vary by system and workload.

Profile-guided optimization (PGO) records which parts of the emulator run most often. A second build uses those counts to optimize the program. Training changes the host executable. You still need your own copy of the game and your own system files.

## 1. Prepare a fresh training build

Use **both setup blocks** from [BUILDING.md](BUILDING.md#configure-and-build) in an x64 developer PowerShell session at the source root. Keep that session open. Use one fixed checkout, compiler version and CPU target for the entire procedure. Use fresh output directories for each training cycle. If you chose the local CPU tuning option, run `$options += $native` once before **both** builds.

Install `llvm-profdata` and the x64 profiling runtime from the same LLVM installation as `clang-cl`. The commands below keep the data in a new directory outside the checkout. Raw and merged profiles can contain local source paths, function names, counters and call targets. Keep them private.

```powershell
$llvm = Split-Path -Parent $cc
$profdata = Join-Path $llvm 'llvm-profdata.exe'
$resource = & $cc /clang:-print-resource-dir
if ($LASTEXITCODE) { throw 'Cannot find the LLVM resource directory' }
$runtime = Join-Path $resource 'lib/windows/clang_rt.profile-x86_64.lib'
if (!(Test-Path -LiteralPath $profdata -PathType Leaf) -or
    !(Test-Path -LiteralPath $runtime -PathType Leaf)) {
    throw 'Install the matching LLVM profile tools and runtime'
}
if ((Test-Path build-pgo-gen) -or (Test-Path build-pgo-use)) {
    throw 'Choose fresh build directories for this training cycle'
}
$work = Join-Path (Split-Path -Parent $PWD.Path) ('headchii-training-' + [guid]::NewGuid().ToString('N'))
$raw = Join-Path $work 'raw'
$merged = Join-Path $work 'local.profdata'
New-Item -ItemType Directory -Path $raw -Force | Out-Null
$work
```

Configure **one** instrumented build. The main branch below uses CMake's profiling option when the project links the Windows profiling runtime directly. Older checkouts need the explicit library path and instrumentation flags in the fallback branch. Both branches enable the shutdown profile dump.

```powershell
$gen = @('-DHEADCHI_PGO_MODE=GENERATE', "-DHEADCHI_PGO_PROFILE_DIR=$raw")
$oldLib = $env:LIB
try {
    if (!(Select-String -LiteralPath CMakeLists.txt -SimpleMatch 'clang_rt.profile-' -Quiet)) {
        $env:LIB = (Split-Path -Parent $runtime) + ';' + $oldLib
        $gen = @(
            '-DHEADCHI_PGO_MODE=OFF',
            '-DCMAKE_C_FLAGS=-fprofile-generate',
            '-DCMAKE_CXX_FLAGS=/EHsc -fprofile-generate -DHEADCHI_PGO_GEN',
            '-DCMAKE_EXE_LINKER_FLAGS=clang_rt.profile-x86_64.lib'
        )
    }
    $genFlags = Get-HeadchiReleaseOptions (Join-Path $source 'build-pgo-gen')
    cmake -S . -B build-pgo-gen @options @genFlags @gen
    if ($LASTEXITCODE) { throw 'Instrumented configure failed' }
    cmake --build build-pgo-gen --target yuzu
    if ($LASTEXITCODE) { throw 'Instrumented build failed' }
} finally {
    $env:LIB = $oldLib
}
```

## 2. Play a representative session

Set the same resolution, graphics options and switches you plan to use later. The first launch can spend substantial time preparing shaders. Run the block below with `$destination = $warm` for a throwaway warm-up. Let preparation finish and exit the application normally. Then rerun the block with **`$destination = $raw`** for the training session. Only the second directory will be merged.

```powershell
$warm = Join-Path $work 'warmup'
$destination = $warm
New-Item -ItemType Directory -Path $destination -Force | Out-Null
$exe = (Resolve-Path 'build-pgo-gen/bin/headchii.exe').Path
$previous = $env:LLVM_PROFILE_FILE
try {
    $env:LLVM_PROFILE_FILE = Join-Path $destination '%p-%m.profraw'
    $session = Start-Process -FilePath $exe -WorkingDirectory (Split-Path $exe) -PassThru
    $null = $session.Handle  # Keep the exit code available in Windows PowerShell.
} finally {
    $env:LLVM_PROFILE_FILE = $previous
}
```

Use a single game session per launch. For a first profile, try **12 minutes of active play**. This is a suggested mix, which you can adapt to your normal gameplay.

| Minutes | Activity |
|---:|---|
| 1 | Start the game, load a save and enter the world. |
| 4 | Walk through a busy area, turn the camera and cross a crowded viewpoint. |
| 4 | Travel through open terrain, including transitions into new areas. |
| 3 | Fight enemies, use effects and move the camera during combat. |

Avoid long pauses and menus. Stop the game and close the application normally before checking the output. The instrumented build dumps its profile on the first shutdown request. If a session crashes, is forcibly closed or spends most of its time preparing shaders, start again with a fresh raw directory. Keep the warm-up files separate.

## 3. Merge and inspect the training data

Run these commands after the training process has exited. This merge produces a local profile for the same checkout. Skip the bundled profile localization step for this file. PowerShell enumerates the raw files explicitly so LLVM receives individual filenames.

```powershell
if ($destination -ne $raw) { throw 'Run the training launch with $destination = $raw first' }
if (!$session.HasExited) { throw 'Close the instrumented application first' }
if ($session.ExitCode -ne 0) { throw 'Training process failed' }
$files = @(Get-ChildItem -LiteralPath $raw -Filter '*.profraw' -File)
if (!$files.Count -or ($files | Where-Object Length -eq 0)) {
    throw 'Missing or empty profile data'
}
$inputs = @($files.FullName)
& $profdata merge -o $merged @inputs
if ($LASTEXITCODE) { throw 'Profile merge failed' }
& $profdata show $merged
if ($LASTEXITCODE) { throw 'Profile inspection failed' }
```

Look for `Instrumentation level: IR`, a positive function count and nonzero execution counts. Stop if LLVM reports malformed inputs, mismatched formats or missing data. Check that the instrumented executable was the one you launched and that logging shows a successful profile dump.

## 4. Rebuild using the profile

```powershell
$releaseFlags = Get-HeadchiReleaseOptions (Join-Path $source 'build-pgo-use')
cmake -S . -B build-pgo-use @options @releaseFlags -DHEADCHI_PGO_MODE=USE "-DHEADCHI_PGO_PROFILE=$merged"
if ($LASTEXITCODE) { throw 'Profile-use configure failed' }
cmake --build build-pgo-use --target yuzu
if ($LASTEXITCODE) { throw 'Profile-use build failed' }
```

Use **`build-pgo-use/bin/headchii.exe`** for play. Check for stale-profile or missing-function warnings. Widespread control-flow mismatches are a reason to retrain from the current source. Compare the default build and your locally trained build with the same game, settings and warm-up state. Rebuild and retrain when changing the checkout location, revision, compiler or target architecture.
