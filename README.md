# FrameHUD v0.8.1 (Geode / Windows / GD 2.2091)

FrameHUD is a Geometry Dash HUD and replay utility prototype for Windows.

## Features

- Displays the current gameplay frame using `int(levelTime * TPS) + 1`.
- Counts live press events and displays the gap between the latest two press events.
- Adds `IMPORT`, `PLAY`/`STOP`, `ANALYZE`/`CANCEL`, `RESULTS`, and `SETTINGS` controls to the level pause menu (not over live gameplay).
- Imports modern binary GDR/GDR2 replay files and JSON replay files.
- Replays imported input events, including press/release state and player 1/player 2 events.
- Schedules replay events using GD's integer simulation tick counter at the recording TPS (the HUD TPS setting does not affect playback).
- Supports classic-mode editor StartPos playback by calculating the StartPos time offset, anchoring to the spawn tick, seeking past earlier events, and restoring buttons held at the spawn point.
- Replays the macro once to establish a reference path, then tests timing shifts for each selected input using fixed 240 TPS simulation batches.
- Provides three scan profiles: **Accurate** replays every candidate from the selected StartPos and tests every offset; **Balanced** uses verified checkpoints with exponential/binary edge search; **Fast** uses wider probe strides and can miss isolated valid positions. Accurate does not trust player-only checkpoint matching.
- The timing search radius is configurable from ±1 to ±12 positions (default ±6). The recorded timing is included when it survives.
- Counts press/click events by default; release events are optional. By default, Accurate validates a shifted event through level completion (or until death). This is much slower than a short local trial but prevents a click from being counted as safe merely because the next few inputs passed. A configurable next-event or fixed-frame horizon is available when full-level validation is disabled.
- Balanced/Fast can use checkpoints with restored-player-state verification when Fast Checkpoint Restore is enabled. Accurate always replays each candidate from the selected StartPos and compares player position, both velocity components, rotation, game mode, gravity, grounding, slope, dash, and buffered-input state against the reference before the shifted event. A reference-path mismatch or failed original timing aborts rather than silently reporting an unreliable result.
- Simulates fixed 240 TPS game updates in step with elapsed real time. At 60 FPS it normally runs about four physics steps per rendered frame, so the scan no longer races ahead according to CPU speed. A maximum-steps cap limits catch-up work, and visibility updates remain enabled by default to keep the scene current.
- Displays a histogram using the total number of valid timing positions: `0F` = none, `1F` = one, `2F` = two, and so on. Balanced/Fast results are explicitly marked as edge estimates; Accurate reports the contiguous valid window containing the original timing after exhaustive testing of the selected search radius.

**Current UI scope:** this milestone has a compact results histogram and pause-menu settings entry. It does not yet draw per-input circles or world markers, provide editable per-input rows/timeline, or play tightness-based sounds; those are separate UI features to add after the scan results are validated.

**Important:** `RESULTS` opens the latest frame-window histogram (or replay spacing statistics before a scan); use `ANALYZE` to run a scan. Each result moves one press (or release, when enabled) while all other macro events retain their recorded timing. The scan respects the neighboring event for the same button and player. By default, each Accurate trial runs until the level completes or the player dies. Set **Validate Until Level End** off to use the configurable next-event or fixed-frame horizon instead. `0F` means the original timing has no valid tested position; `1F` means one contiguous position; `2F` means two contiguous positions. Accurate is exhaustive only within the configured search radius and reports the contiguous window containing the original timing. Balanced and Fast are edge estimates. These are local survivability measurements, not a mathematical proof of all possible timings.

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
7. Select **ANALYZE** to run the frame-window analyzer. Use normal mode (not practice mode) and the same selected StartPos used for playback. In Geode settings, choose **Accurate**, **Balanced**, or **Fast**, set the search radius (default ±6), and decide whether to count releases. Accurate is the recommended correctness profile: it replays every candidate from the selected StartPos and, by default, continues until level completion or death. This is slower but tests the actual later outcome. Turn **Validate Until Level End** off to use the configurable following-event or fixed-frame horizon instead. Balanced/Fast may use verified checkpoints; Fast uses wider strides. The fixed 240 TPS scan uses **Scan Time Budget** to control work per rendered frame. Select **CANCEL** from the pause menu to stop analysis.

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

A successful build should produce a `.geode` package in the build output folder. The v0.8.0 checkpoint and batched-simulation engine needs a fresh local Windows build and in-game validation.

## Current limitations / next milestone

- **Not yet build-verified:** the feature branch needs a Windows build with Geode SDK 6.1.0 and in-game validation before it should replace the working v0.1.3 build.
- **Window estimates are local and empirical:** only the segment from a saved checkpoint through the next same-player input is simulated for each candidate. The restored player state is compared exactly with the reference replay before accepting a checkpoint. If no checkpoints can be created or all saved checkpoints fail verification, analysis stops rather than silently reverting to repeated full replays. Randomized triggers or world-state differences that are not visible in the sampled player position/velocity can still make a result unreliable. The checkpoint approach needs testing on GD 2.2091.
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
