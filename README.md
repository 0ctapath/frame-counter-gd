# THIS IS AN AI PROJECT, PLEASE DO NOT TAKE IT SERIOUSLY(building process of the geode file)
# FrameHUD (Geode / Windows / GD 2.2091)

FrameHUD is a Geometry Dash HUD and replay utility prototype for Windows.

## Features

- Displays the current gameplay frame using `int(levelTime * TPS) + 1`.
- Counts live press events and displays the gap between the latest two press events.
- Adds `IMPORT`, `PLAY`/`STOP`, `WINDOWS`, and `STATS` controls to the level pause menu (not over live gameplay).
- Imports modern binary GDR/GDR2 replay files and JSON replay files.
- Replays imported input events, including press/release state and player 1/player 2 events.
- Schedules replay events using GD's integer simulation tick counter at the recording TPS (the HUD TPS setting does not affect playback).
- Supports classic-mode editor StartPos playback by calculating the StartPos time offset, anchoring to the spawn tick, seeking past earlier events, and restoring buttons held at the spawn point.
- Measures per-input frame windows at 240 TPS using an adaptive scan: it tests the original timing first, then expands earlier and later one frame at a time, stopping in a direction after its first failed attempt. Each attempt replays the imported click pattern and checks survival through the next three input events.
- Runs the replay at normal game speed to keep the 240 TPS replay clock aligned with the game simulation. The scan radius is configurable from 1 to 6 frames per direction; it defaults to ±2 for a faster first pass.
- Displays a compact histogram for all tested presses and releases, counting the total number of valid timing positions. `0F` means no tested position survived, `1F` means exactly one position survived, and so on.

**Important:** `STATS` reports press-event spacing; use `WINDOWS` for survivability-based timing-window estimates. Each result tests one event at a time, keeps every other event unchanged, and validates survival through the next three input events only. The reported window is the number of tested timing positions that survived: `0F` means none, `1F` means exactly one, and `2F` means two. When the original timing fails, the counter also probes nearby earlier/later positions before reporting zero. This is a local estimate, not a guarantee that the altered macro survives to the end of the level.

## Supported replay data

### Binary GDR / GDR2

The parser supports the modern GDR binary layout (the file starts with the ASCII `GDR` magic header and contains the versioned metadata/input sections), commonly saved with `.gdr` or `.gdr2` extensions. It reads replay frame rate, platformer mode, player identity, button, press/release state, and frame deltas.

Very old pre-standard GDR files that do not use the modern `GDR` header/layout are not supported by this parser. Replays containing bot-specific extension data are skipped safely when importing; FrameHUD does not interpret custom extension fields.

### JSON

JSON files may use an object containing an `inputs`, `events`, `macro`, or `clicks` array, or a root-level array of events.

Supported object event fields:
- Frame: `frame`, `frameNumber`, `tick`, or `f`.
- Button: `button`, `btn`, or `key`. Values may be 1/2/3 or `jump`/`left`/`right`.
- Player: `player2`/`isPlayer2`, or `player: 1|2`.
- State: `down`, `pressed`, or `isDown`; `action: "press"|"release"` is also recognized.
- Recording rate: `framerate`, `fps`, or `tps` (defaults to 240).

Compact array events may be `[frame, button, down]` or `[frame, button, player2, down]`.

## In-game use

1. Enter the level you want to play back.
2. Pause the level to open the pause menu.
3. Select **IMPORT** and choose a replay file.
4. Check that the selected replay belongs to the level currently open.
5. Select **PLAY**. FrameHUD closes the pause menu, restarts at the currently selected editor StartPos (if any), aligns the replay to that position, and begins injecting the remaining inputs.
6. Pause again and select **STOP** to stop playback, or **STATS** to see event counts and press spacing.
7. Select **WINDOWS** to run the frame-window counter. It tests each recorded press and release at the original timing first, then checks earlier and later offsets up to the configured scan radius. The default radius is ±2 frames; increase **Window Scan Radius** to ±6 for a wider but slower scan. It stops checking a direction after the first failed attempt. Each attempt restarts the level and runs at normal speed to keep replay timing reliable; select **CANCEL** from the pause menu to stop the analysis.

Use playback only with a replay made for the same level and compatible game conditions. FrameHUD does not currently validate the level ID/name against the open level, reproduce random seeds, or correct physics differences. Nondeterministic triggers, physics bypass differences, and version mismatches can make playback diverge.

The pause-menu replay and frame-window controls can be hidden with the `show-replay-controls` setting. The live overlay can be hidden separately with `show-hud`.

## Requirements (Windows)

1. Geometry Dash **2.2091** (Windows x64).
2. Geode SDK **6.1.0** compatible with GD 2.2091.
3. Geode CLI.
4. CMake **3.29 or newer**.
5. LLVM/Clang and Ninja.
6. Visual Studio 2022 or newer **Build Tools**, with **Desktop development with C++**, MSVC Build Tools, and a Windows SDK.
7. Git for Windows.

Install LLVM/Clang and Ninja (Scoop example):

```powershell
scoop install llvm ninja
```

Install Visual Studio Build Tools from: https://visualstudio.microsoft.com/downloads/
Install CMake from: https://cmake.org/download/
Install Git from: https://git-scm.com/download/win

After installing tools, close all terminals and open a fresh one. Confirm these commands work:

```powershell
cmake --version
clang --version
ninja --version
git --version
geode --version
```

## Build (Windows)

1. Run `geode sdk install` once if `GEODE_SDK` is not set.
2. Open the project folder.
3. Run `build.bat`.

The build script clears the previous CMake cache and builds with Ninja:

```powershell
Remove-Item -Recurse -Force .\build -ErrorAction SilentlyContinue
geode build --ninja
```

A successful build should produce a `.geode` package in the build output folder. The v0.4.3 build corrects total-window counting but still needs a fresh local Windows build and in-game validation.

## Current limitations / next milestone

- **Not yet build-verified:** the feature branch needs a Windows build with Geode SDK 6.1.0 and in-game validation before it should replace the working v0.1.3 build.
- **Window estimates are local and empirical:** the counter changes one input at a time and checks survival through the next three events only. It does not prove that the rest of the full macro still survives. A checkpoint-based restore engine with reference-state validation is still needed to make long scans substantially faster without sacrificing accuracy.
- Replay playback and frame-window input injection still need in-game testing, especially with pause, death, dual mode, and platformer mode. Classic-mode StartPos alignment uses the replay frame rate and the game's time-for-position calculation; platformer StartPos offsets are not implemented.
- Level name/ID and RNG seed are parsed but are not yet checked/restored against the current level.
- Bot-specific extension fields are skipped, not interpreted.
- The parser rejects unsupported or malformed files rather than attempting to guess their event layout.

## Useful references

- Geode Windows C++ setup: https://github.com/geode-sdk/docs/blob/main/getting-started/cpp-stuff.md
- Geode create/build guide: https://github.com/geode-sdk/docs/blob/main/getting-started/create-mod.md
- Geode SDK setup: https://github.com/geode-sdk/docs/blob/main/getting-started/sdk.md
- GDR format reference: https://github.com/maxnut/GDReplayFormat
- Geode releases: https://github.com/geode-sdk/geode/releases
