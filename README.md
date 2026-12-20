# THIS IS AN AI PROJECT, THIS IS NOT A MOD THAT SHOULD BE TAKEN SERIOUSLY(building process of the geode file)
# FrameHUD (Geode / Windows / GD 2.2091)

FrameHUD is an early development prototype for a combined Geometry Dash frame counter and frame-window tool.

## What this prototype currently does

- Displays the current gameplay frame using `int(levelTime * TPS) + 1`.
- Counts press events during the current attempt.
- Displays the frame gap between the last two press events.
- Has settings for hiding the HUD and changing TPS (default: 240).

**Important:** `LAST GAP` is the distance between two consecutive press events. It is not the actual early/late frame window of an input. The automatic frame-window solver is not implemented in this first prototype. That solver needs deterministic replay and controlled input shifts (earlier/later) to measure each input's survivable range.

## Requirements (Windows)

1. Geometry Dash **2.2091** (Windows x64).
2. A working Geode installation compatible with 2.2091 (Geode 6.1.0 was used as the target SDK binary version for this project).
3. Geode CLI.
4. CMake **3.29 or newer**.
5. LLVM/Clang and Ninja.
6. Visual Studio 2022 or newer **Build Tools**, with **Desktop development with C++**, MSVC Build Tools, and a Windows SDK. LLVM does not include the Windows SDK or C runtime libraries, so the Visual Studio build tools are still needed.
7. Git for Windows.

The current Geode Windows setup guide recommends LLVM/Clang and Ninja. If you use Scoop, install them with:

```powershell
scoop install llvm ninja
```

Install Visual Studio Build Tools from: https://visualstudio.microsoft.com/downloads/
(Scroll to **Tools for Visual Studio**.)

Install CMake from: https://cmake.org/download/
Install Git from: https://git-scm.com/download/win

After installing tools, close all terminals and open a fresh one so PATH updates are loaded. Confirm these commands work:

```powershell
cmake --version
clang --version
ninja --version
git --version
geode --version
```

## Build (Windows)

1. Run `geode sdk install` once if `GEODE_SDK` is not set. Close and reopen your terminal afterwards.
2. Open the project folder.
3. Run `build.bat`.

The build script checks for the required tools, clears the previous `build` folder (which may contain the old incompatible NMake CMake cache), and runs `geode build --ninja`. This avoids the `NMake Makefiles` plus `x64` generator/platform mismatch shown by some Windows setups.

You can also build manually from PowerShell in this project folder:

```powershell
# Remove a previous CMake cache configured with another generator
Remove-Item -Recurse -Force .\build -ErrorAction SilentlyContinue

# Build using the Ninja generator
geode build --ninja
```

A successful build should produce a `.geode` package in the build output folder. If you created a Geode CLI profile, the CLI may install it to the game automatically. Otherwise, install the `.geode` file through Geode or copy it to your Geometry Dash Geode mods folder.

## Current limitations / next milestone

- This prototype has not been compiled against your local Geode SDK or tested inside your Geometry Dash installation.
- Frame-window analysis is the next major feature: record button down/up events, replay a completed run, shift one event earlier and later, and measure the first failing shift on both sides.
- Levels with random/non-deterministic triggers can make replay analysis inconclusive; the finished tool should detect and report that rather than inventing a window value.
- The first prototype only supports classic-level frame timing; platformer mode will need separate handling.

## Useful references

- Geode required C++ tools (Windows): https://github.com/geode-sdk/docs/blob/main/getting-started/cpp-stuff.md
- Geode create/build guide: https://github.com/geode-sdk/docs/blob/main/getting-started/create-mod.md
- Geode SDK setup: https://github.com/geode-sdk/docs/blob/main/getting-started/sdk.md
- Geode releases: https://github.com/geode-sdk/geode/releases
