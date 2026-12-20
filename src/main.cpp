#include <Geode/Geode.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/PauseLayer.hpp>
#include <Geode/ui/GeodeUI.hpp>
#include <Geode/binding/CheckpointObject.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <chrono>
#include <string>
#include <utility>

#include "replay.hpp"

using namespace geode::prelude;

namespace {
    // Keep an explicit pointer instead of calling PlayLayer::get(); this avoids
    // relying on the unsafe play-layer GameManager binding on some GD 2.2091 builds.
    PlayLayer* g_activePlayLayer = nullptr;

    struct SessionStats {
        int clicks = 0;
        int lastClickFrame = -1;
        int lastGap = -1;
    } g_stats;

    framehud::ReplayData g_replay;
    bool g_replayLoaded = false;
    bool g_playingReplay = false;
    bool g_finishPending = false;
    bool g_injectingReplayInput = false;
    bool g_startingReplay = false;
    size_t g_replayIndex = 0;
    // Replay-local frame zero mapped onto the level's absolute time line.
    // Replay frame timestamp corresponding to the selected spawn point:
    // zero for StartPos-local recordings, StartPos offset for full-level recordings.
    uint64_t g_replayStartOffset = 0;
    // Raw GD tick value at the moment the level was reset to the selected spawn.
    int g_replayStartTickBase = 0;
    // For full-level recordings, ignore inputs that occurred before the selected StartPos.
    uint64_t g_replaySkipBeforeFrame = 0;
    std::array<std::array<bool, 4>, 2> g_heldButtons{};

    constexpr int FRAME_WINDOW_MAX_SCAN_RADIUS = 6;
    constexpr int FRAME_WINDOW_CHECKPOINT_INTERVAL = 30;
    constexpr int FRAME_WINDOW_VALIDATION_TAIL = 2;

    int configuredWindowScanRadius() {
        const auto value = Mod::get()->getSettingValue<int64_t>("window-scan-radius");
        return static_cast<int>(std::clamp<int64_t>(value, 1, FRAME_WINDOW_MAX_SCAN_RADIUS));
    }

    struct FrameWindowResult {
        size_t eventIndex = 0;
        uint64_t recordedFrame = 0;
        bool down = true;
        int width = 0;                 // total valid timing positions
        int earlyFrames = 0;
        int lateFrames = 0;
        bool baselineValid = false;
        bool cappedEarly = false;
        bool cappedLate = false;
    };

    struct WindowSample {
        float x1 = 0.f;
        float y1 = 0.f;
        double yVelocity1 = 0.0;
        float x2 = 0.f;
        float y2 = 0.f;
        double yVelocity2 = 0.0;
        bool dual = false;
        bool valid = false;
    };

    struct WindowCheckpoint {
        CheckpointObject* object = nullptr;
        uint64_t frame = 0;
        WindowSample sample;
        bool valid = true;
    };

    enum class WindowScanPhase { Idle, Reference, Candidate };

    std::vector<framehud::ReplayEvent> g_playbackInputs;
    std::vector<framehud::ReplayEvent> g_windowInputs;
    std::vector<WindowCheckpoint> g_windowCheckpoints;
    std::vector<WindowSample> g_windowReferenceSamples;
    std::array<std::array<bool, 4>, 2> g_windowInitialHeld{};

    bool g_analyzingWindows = false;
    bool g_windowRestartPending = false;
    bool g_windowBatchTick = false;
    bool g_windowReferencePass = false;
    bool g_windowCandidateFromCheckpoint = false;
    bool g_windowCandidateFallbackUsed = false;
    bool g_windowCandidateReachedShift = false;
    bool g_windowCandidateSuccess = false;
    bool g_windowReferenceComplete = false;
    WindowScanPhase g_windowScanPhase = WindowScanPhase::Idle;

    size_t g_windowTargetCursor = 0;
    size_t g_windowChosenCheckpoint = 0;
    bool g_windowHasChosenCheckpoint = false;
    std::vector<size_t> g_windowTargets;
    std::vector<FrameWindowResult> g_windowResults;

    int g_windowCandidateOffset = 0;
    int g_windowSearchSide = 0;        // -1 early, +1 late, 0 baseline
    int g_windowSearchMax = 0;
    int g_windowLastGood = 0;
    int g_windowFirstBad = -1;
    int g_windowProbe = 0;
    int g_windowEarlyMax = 0;
    int g_windowLateMax = 0;

    uint64_t g_windowCandidateEndFrame = 0;
    uint64_t g_windowShiftedFrame = 0;
    uint64_t g_windowReferenceEndFrame = 0;
    uint64_t g_windowNextCheckpointFrame = 0;
    uint64_t g_windowLastProcessedFrame = 0;
    double g_windowCurrentFrameFloat = 0.0;
    int g_windowCandidateStartTick = 0;
    uint64_t g_windowCandidateStartFrame = 0;
    int g_windowCheckpointFailures = 0;
    std::string g_windowFailureReason;

    std::string g_replayStatus = "NO REPLAY";

    void finishFrameWindowCandidate(PlayLayer* layer, bool success);
    void beginFrameWindowCandidate(PlayLayer* layer);
    void advanceFrameWindowAnalysis(PlayLayer* layer);
    void startFrameWindowAnalysis();
    void cancelFrameWindowAnalysis();

    int configuredTPS() {
        auto value = Mod::get()->getSettingValue<int64_t>("ticks-per-second");
        return static_cast<int>(std::clamp<int64_t>(value, 1, 1000));
    }

    int frameAt(GJBaseGameLayer* layer) {
        if (!layer) return 1;
        return static_cast<int>(layer->m_gameState.m_levelTime * configuredTPS()) + 1;
    }

    std::string gapText() {
        if (g_stats.lastGap < 0) return "--";
        return std::to_string(g_stats.lastGap) + "F";
    }

    void showAlert(std::string const& title, std::string const& message) {
        FLAlertLayer::create(title.c_str(), message.c_str(), "OK")->show();
    }

    void releaseHeldButtons(PlayLayer* layer) {
        if (!layer) {
            g_heldButtons = {};
            return;
        }

        g_injectingReplayInput = true;
        for (size_t player = 0; player < g_heldButtons.size(); ++player) {
            for (int button = 1; button <= 3; ++button) {
                if (!g_heldButtons[player][button]) continue;
                layer->handleButton(false, button, player == 0);
                g_heldButtons[player][button] = false;
            }
        }
        g_injectingReplayInput = false;
    }

    void stopReplayPlayback(bool showMessage = false) {
        releaseHeldButtons(g_activePlayLayer);
        g_playingReplay = false;
        g_finishPending = false;
        g_analyzingWindows = false;
        g_windowRestartPending = false;
        g_replayIndex = 0;
        g_playbackInputs.clear();
        g_replayStatus = g_replayLoaded ? "REPLAY READY" : "NO REPLAY";
        if (showMessage) showAlert("FrameHUD", "Replay playback stopped.");
    }

    void importReplayFile() {
        file::FilePickOptions options;
        options.filters.push_back({
            "Geometry Dash replays",
            {"*.gdr", "*.gdr2", "*.json"}
        });

        async::spawn(file::pick(file::PickMode::OpenFile, std::move(options)), [](file::PickResult result) {
            if (result.isErr()) {
                showAlert("FrameHUD Import", "The file picker could not open the selected file.");
                return;
            }

            auto selected = std::move(result).unwrap();
            if (!selected) return;

            auto bytesResult = file::readBinary(*selected);
            if (!bytesResult) {
                showAlert("FrameHUD Import", "Could not read the selected replay file.");
                return;
            }

            auto const& bytes = bytesResult.unwrap();
            framehud::ReplayData loaded;
            std::string error;
            const auto view = std::span<uint8_t const>(bytes.data(), bytes.size());
            if (!framehud::parseReplay(view, loaded, error)) {
                showAlert("FrameHUD Import Failed", error);
                return;
            }

            stopReplayPlayback();
            g_replay = std::move(loaded);
            g_replayLoaded = true;
            g_replayStatus = "REPLAY READY";
            showAlert(
                "Replay Imported",
                fmt::format(
                    "Format: {}\nInputs: {}\nRecording TPS: {:.2f}\nReplay duration: {:.2f}s\nLast input frame: {}\nLevel: {}\n\nPress PLAY to start playback.",
                    g_replay.format,
                    g_replay.inputs.size(),
                    g_replay.framerate,
                    static_cast<double>(g_replay.durationFrames) / g_replay.framerate,
                    g_replay.lastFrame,
                    g_replay.levelName.empty() ? "Unknown" : g_replay.levelName
                )
            );
        });
    }

    void showReplayStats() {
        if (!g_replayLoaded) {
            showAlert("FrameHUD Replay", "Import a GDR, GDR2, or JSON replay first.");
            return;
        }

        std::vector<uint64_t> pressFrames;
        pressFrames.reserve(g_replay.inputs.size());
        for (auto const& input : g_replay.inputs) {
            if (input.down) pressFrames.push_back(input.frame);
        }

        uint64_t minGap = 0;
        uint64_t maxGap = 0;
        double averageGap = 0.0;
        if (pressFrames.size() > 1) {
            minGap = UINT64_MAX;
            uint64_t totalGap = 0;
            for (size_t i = 1; i < pressFrames.size(); ++i) {
                const auto gap = pressFrames[i] >= pressFrames[i - 1]
                    ? pressFrames[i] - pressFrames[i - 1]
                    : 0;
                minGap = std::min(minGap, gap);
                maxGap = std::max(maxGap, gap);
                totalGap += gap;
            }
            averageGap = static_cast<double>(totalGap) / static_cast<double>(pressFrames.size() - 1);
        }

        const std::string gaps = pressFrames.size() > 1
            ? fmt::format("Press spacing: min {}F / avg {:.2f}F / max {}F", minGap, averageGap, maxGap)
            : "Press spacing: not enough press events";

        showAlert(
            "Replay Analysis",
            fmt::format(
                "Format: {}\nTotal input events: {}\nPress events: {}\nRecording TPS: {:.2f}\nReplay duration: {:.2f}s\nLast input frame: {}\n{}\n\nThe WINDOWS control performs adaptive survivability tests: it checks the original timing first, then expands earlier and later until the first failed attempt on each side. It validates through the next three input events at 240 TPS.",
                g_replay.format,
                g_replay.inputs.size(),
                pressFrames.size(),
                g_replay.framerate,
                static_cast<double>(g_replay.durationFrames) / g_replay.framerate,
                g_replay.lastFrame,
                gaps
            )
        );
    }

    uint64_t calculateReplayStartOffset(PlayLayer* layer) {
        if (!layer || !layer->m_startPosObject || g_replay.platformer) return 0;

        const auto startPos = layer->m_startPosObject->getPosition();
        const float startTime = layer->timeForPos(startPos, 0, 0, false, 0);
        if (!std::isfinite(startTime) || startTime <= 0.f) return 0;

        const auto offset = static_cast<uint64_t>(std::llround(
            static_cast<double>(startTime) * g_replay.framerate
        ));

        // This is the StartPos's location on the level's absolute timeline.
        // The caller decides whether imported frames are absolute or local.
        return offset;
    }

    void startReplayPlayback() {
        if (!g_replayLoaded || g_replay.inputs.empty()) {
            showAlert("FrameHUD Replay", "Import a replay file before pressing PLAY.");
            return;
        }
        if (!g_activePlayLayer) {
            showAlert("FrameHUD Replay", "Enter a level before starting replay playback.");
            return;
        }

        auto layer = g_activePlayLayer;
        releaseHeldButtons(layer);

        // Read the selected StartPos before resetting. The reset prepares the
        // player at that spawn, and may update internal StartPos state.
        const bool hasSelectedStartPos = layer->m_startPosObject && !g_replay.platformer;
        const uint64_t selectedStartOffset = calculateReplayStartOffset(layer);
        const uint64_t replayDurationFrames = std::max(
            g_replay.durationFrames, g_replay.lastFrame
        );
        const uint64_t startPosTolerance = std::max<uint64_t>(
            1, static_cast<uint64_t>(std::llround(g_replay.framerate * 0.25))
        );

        // A short recording compared with the StartPos's absolute level time
        // was likely recorded directly from that StartPos, so its frame zero
        // must be aligned to the StartPos. Otherwise it is a full-level replay
        // and earlier events should be skipped.
        const bool replayUsesLocalTimeline =
            hasSelectedStartPos &&
            selectedStartOffset > replayDurationFrames &&
            selectedStartOffset - replayDurationFrames > startPosTolerance;

        // PlayLayer::resetLevel uses its selected m_startPosObject when
        // positioning the player, so this resets to the editor StartPos rather
        // than forcing the level's beginning.
        g_startingReplay = true;
        layer->resetLevel();
        g_startingReplay = false;

        // GD's tick counter can restart at the StartPos rather than keeping
        // the full-level tick value. Anchor the replay clock to the actual
        // counter value after reset, then advance from this spawn-relative base.
        g_replayStartTickBase = layer->m_tickIndex;
        g_replayStartOffset = replayUsesLocalTimeline ? 0 : selectedStartOffset;
        g_replaySkipBeforeFrame =
            hasSelectedStartPos && !replayUsesLocalTimeline ? selectedStartOffset : 0;
        g_playbackInputs = g_replay.inputs;
        g_replayIndex = 0;
        g_heldButtons = {};

        // Seek past events before the StartPos and restore any button that
        // was already held at the spawn point (important for ship/wave holds).
        const bool twoPlayerLevel =
            layer->m_levelSettings && layer->m_levelSettings->m_twoPlayerMode;
        while (g_replayIndex < g_playbackInputs.size() &&
               g_playbackInputs[g_replayIndex].frame < g_replaySkipBeforeFrame) {
            auto const& event = g_playbackInputs[g_replayIndex];
            const bool isPlayer2 = event.player2 && twoPlayerLevel;
            const size_t player = isPlayer2 ? 1 : 0;
            const int button = std::clamp<int>(event.button, 1, 3);
            g_heldButtons[player][button] = event.down;
            ++g_replayIndex;
        }

        g_injectingReplayInput = true;
        for (size_t player = 0; player < g_heldButtons.size(); ++player) {
            for (int button = 1; button <= 3; ++button) {
                if (g_heldButtons[player][button]) {
                    layer->handleButton(true, button, player == 0);
                }
            }
        }
        g_injectingReplayInput = false;

        g_finishPending = false;
        g_playingReplay = true;
        if (hasSelectedStartPos && replayUsesLocalTimeline) {
            g_replayStatus = "PLAYING (LOCAL STARTPOS CLOCK)";
        } else if (hasSelectedStartPos) {
            g_replayStatus = fmt::format(
                "PLAYING (LEVEL CLOCK, SKIP {}F)", g_replaySkipBeforeFrame
            );
        } else {
            g_replayStatus = "PLAYING";
        }
    }

    void finishFrameWindowCandidate(PlayLayer* layer, bool success) {
        if (!g_analyzingWindows || g_windowRestartPending) return;

        g_windowLastCandidateSuccess = success;
        if (success) g_windowValidOffsets.push_back(g_windowCandidateOffset);
        g_playingReplay = false;
        releaseHeldButtons(layer);
        g_windowRestartPending = true;

        g_replayStatus = fmt::format(
            "WINDOWS {}/{}  SHIFT {:+}F",
            g_windowTargetCursor + 1, g_windowTargets.size(), g_windowCandidateOffset
        );
    }

    void showFrameWindowResults() {
        std::array<size_t, FRAME_WINDOW_MAX_SCAN_RADIUS * 2 + 2> histogram{};
        size_t noBaseline = 0;
        size_t totalLeeway = 0;
        size_t pressCount = 0;
        size_t releaseCount = 0;

        for (auto const& result : g_windowResults) {
            if (result.down) ++pressCount;
            else ++releaseCount;

            if (!result.baselineValid) ++noBaseline;

            const auto bin = static_cast<size_t>(std::clamp(
                result.width, 0, FRAME_WINDOW_MAX_SCAN_RADIUS * 2 + 1
            ));
            ++histogram[bin];
            totalLeeway += bin;
        }

        const double averageLeeway = !g_windowResults.empty()
            ? static_cast<double>(totalLeeway) / static_cast<double>(g_windowResults.size())
            : 0.0;
        const int radius = configuredWindowScanRadius();
        const int maxWindow = radius * 2 + 1;

        std::string report = fmt::format(
            "Inputs: {} ({} press / {} release)\nOriginal timing failed: {}\n\nVALID TIMING FRAMES\n",
            g_windowResults.size(), pressCount, releaseCount, noBaseline
        );

        // Compact rows keep the entire report visible in the standard popup.
        for (int first = 0; first <= maxWindow; first += 4) {
            std::string row;
            const int last = std::min(first + 3, maxWindow);
            for (int width = first; width <= last; ++width) {
                row += fmt::format("{}F: {}   ", width, histogram[static_cast<size_t>(width)]);
            }
            report += row + "\n";
        }

        report += fmt::format(
            "\nAverage valid frames: {:.2f}\nScan range: +/-{}F at normal speed.\nEach test checks the next {} input events only; this is a local estimate, not a full-macro guarantee.",
            averageLeeway, radius, FRAME_WINDOW_VALIDATION_EVENTS
        );

        showAlert("Frame Window Counter", report);
    }

    void beginFrameWindowCandidate(PlayLayer* layer) {
        if (!g_analyzingWindows || !layer ||
            g_windowTargetCursor >= g_windowTargets.size()) return;

        const size_t targetIndex = g_windowTargets[g_windowTargetCursor];
        auto const& originalTarget = g_replay.inputs[targetIndex];
        const int64_t shiftedFrame =
            static_cast<int64_t>(originalTarget.frame) + g_windowCandidateOffset;

        // A candidate before the recording or selected spawn cannot be tested.
        if (shiftedFrame < 0 ||
            static_cast<uint64_t>(shiftedFrame) < g_replaySkipBeforeFrame) {
            finishFrameWindowCandidate(layer, false);
            return;
        }

        g_playbackInputs = g_replay.inputs;
        g_playbackInputs[targetIndex].frame = static_cast<uint64_t>(shiftedFrame);
        std::stable_sort(
            g_playbackInputs.begin(), g_playbackInputs.end(),
            [](auto const& a, auto const& b) { return a.frame < b.frame; }
        );

        // Validate through the next three input events. For the last events,
        // validate through the recorded end of the macro instead.
        const size_t validationIndex = targetIndex + FRAME_WINDOW_VALIDATION_EVENTS;
        uint64_t validationFrame = 0;
        if (validationIndex < g_replay.inputs.size()) {
            validationFrame = g_replay.inputs[validationIndex].frame;
        } else {
            validationFrame = std::max(g_replay.durationFrames, g_replay.lastFrame);
        }
        validationFrame = std::max(
            validationFrame, static_cast<uint64_t>(shiftedFrame)
        );
        g_windowCandidateEndFrame = validationFrame + FRAME_WINDOW_VALIDATION_TAIL;

        releaseHeldButtons(layer);
        g_startingReplay = true;
        layer->resetLevel();
        g_startingReplay = false;

        // Anchor this test run to the tick counter at the selected spawn.
        g_replayStartTickBase = layer->m_tickIndex;
        g_replayIndex = 0;
        g_heldButtons = {};
        g_windowDeathIgnoreUntilTick = layer->m_tickIndex + RESET_SETTLE_TICKS;

        // Restore button state carried into the StartPos by earlier events.
        const bool twoPlayerLevel =
            layer->m_levelSettings && layer->m_levelSettings->m_twoPlayerMode;
        while (g_replayIndex < g_playbackInputs.size() &&
               g_playbackInputs[g_replayIndex].frame < g_replaySkipBeforeFrame) {
            auto const& event = g_playbackInputs[g_replayIndex];
            const bool isPlayer2 = event.player2 && twoPlayerLevel;
            const size_t player = isPlayer2 ? 1 : 0;
            const int button = std::clamp<int>(event.button, 1, 3);
            g_heldButtons[player][button] = event.down;
            ++g_replayIndex;
        }

        g_injectingReplayInput = true;
        for (size_t player = 0; player < g_heldButtons.size(); ++player) {
            for (int button = 1; button <= 3; ++button) {
                if (g_heldButtons[player][button]) {
                    layer->handleButton(true, button, player == 0);
                }
            }
        }
        g_injectingReplayInput = false;

        g_finishPending = false;
        g_playingReplay = true;
        g_replayStatus = fmt::format(
            "WINDOWS {}/{}  SHIFT {:+}F",
            g_windowTargetCursor + 1, g_windowTargets.size(), g_windowCandidateOffset
        );
    }

    void advanceFrameWindowAnalysis(PlayLayer* layer) {
        if (!g_analyzingWindows || !layer) return;

        // Only measure the continuous window around the original timing.
        // Test the original event first, then expand one frame at a time in
        // both directions. Once one side fails, farther offsets on that side
        // cannot widen the contiguous window and are skipped.
        auto completeTarget = [&]() {
            const size_t targetIndex = g_windowTargets[g_windowTargetCursor];
            auto const& target = g_replay.inputs[targetIndex];
            const auto containsOffset = [](std::vector<int> const& values, int offset) {
                return std::find(values.begin(), values.end(), offset) != values.end();
            };

            FrameWindowResult result;
            result.eventIndex = targetIndex;
            result.recordedFrame = target.frame;
            result.down = target.down;
            result.baselineValid = containsOffset(g_windowValidOffsets, 0);

            for (int offset = -1; offset >= -configuredWindowScanRadius(); --offset) {
                if (!containsOffset(g_windowValidOffsets, offset)) break;
                ++result.earlyFrames;
            }
            for (int offset = 1; offset <= configuredWindowScanRadius(); ++offset) {
                if (!containsOffset(g_windowValidOffsets, offset)) break;
                ++result.lateFrames;
            }
            result.width = result.earlyFrames + result.lateFrames +
                (result.baselineValid ? 1 : 0);
            g_windowResults.push_back(result);

            ++g_windowTargetCursor;
            if (g_windowTargetCursor >= g_windowTargets.size()) {
                g_analyzingWindows = false;
                g_windowRestartPending = false;
                g_playingReplay = false;
                releaseHeldButtons(layer);
                g_replayStatus = "WINDOW ANALYSIS COMPLETE";
                showFrameWindowResults();
                return;
            }

            g_windowValidOffsets.clear();
            g_windowCandidateOffset = 0;
            g_windowLastCandidateSuccess = false;
            g_windowNegativeActive = true;
            g_windowPositiveActive = true;
            g_windowNextDistance = 1;
            g_windowTryNegativeNext = true;
            beginFrameWindowCandidate(layer);
        };

        if (g_windowCandidateOffset < 0 && !g_windowLastCandidateSuccess) {
            g_windowNegativeActive = false;
        } else if (g_windowCandidateOffset > 0 && !g_windowLastCandidateSuccess) {
            g_windowPositiveActive = false;
        }

        // Alternate earlier/later tests at each distance from the baseline.
        // A failed side is skipped while the other side continues expanding.
        while (g_windowNextDistance <= configuredWindowScanRadius()) {
            if (g_windowTryNegativeNext) {
                g_windowTryNegativeNext = false;
                if (g_windowNegativeActive) {
                    g_windowCandidateOffset = -g_windowNextDistance;
                    beginFrameWindowCandidate(layer);
                    return;
                }
            } else {
                g_windowTryNegativeNext = true;
                const int distance = g_windowNextDistance++;
                if (g_windowPositiveActive) {
                    g_windowCandidateOffset = distance;
                    beginFrameWindowCandidate(layer);
                    return;
                }
            }
        }

        completeTarget();
    }

    void startFrameWindowAnalysis() {
        if (!g_replayLoaded || g_replay.inputs.empty()) {
            showAlert("Frame Window Counter", "Import a GDR, GDR2, or JSON replay first.");
            return;
        }
        if (!g_activePlayLayer) {
            showAlert("Frame Window Counter", "Enter a level before starting frame-window analysis.");
            return;
        }
        if (std::abs(g_replay.framerate - 240.0) > 0.01) {
            showAlert(
                "Frame Window Counter",
                fmt::format(
                    "This first version measures windows at 240 TPS. Your replay is recorded at {:.2f} TPS. Import a 240 TPS replay for this analysis.",
                    g_replay.framerate
                )
            );
            return;
        }

        auto layer = g_activePlayLayer;
        stopReplayPlayback();

        // Use the same StartPos-versus-full-level detection as playback.
        const bool hasSelectedStartPos = layer->m_startPosObject && !g_replay.platformer;
        const uint64_t selectedStartOffset = calculateReplayStartOffset(layer);
        const uint64_t replayDurationFrames = std::max(
            g_replay.durationFrames, g_replay.lastFrame
        );
        const uint64_t tolerance = std::max<uint64_t>(
            1, static_cast<uint64_t>(std::llround(g_replay.framerate * 0.25))
        );
        const bool replayUsesLocalTimeline =
            hasSelectedStartPos &&
            selectedStartOffset > replayDurationFrames &&
            selectedStartOffset - replayDurationFrames > tolerance;

        g_replayStartOffset = replayUsesLocalTimeline ? 0 : selectedStartOffset;
        g_replaySkipBeforeFrame =
            hasSelectedStartPos && !replayUsesLocalTimeline ? selectedStartOffset : 0;

        g_windowTargets.clear();
        for (size_t i = 0; i < g_replay.inputs.size(); ++i) {
            if (g_replay.inputs[i].frame >= g_replaySkipBeforeFrame) {
                g_windowTargets.push_back(i);
            }
        }

        if (g_windowTargets.empty()) {
            showAlert(
                "Frame Window Counter",
                "There are no replay inputs at or after the selected StartPos."
            );
            return;
        }

        g_windowResults.clear();
        g_windowValidOffsets.clear();
        g_windowTargetCursor = 0;
        g_windowCandidateOffset = 0;
        g_windowLastCandidateSuccess = false;
        g_windowNegativeActive = true;
        g_windowPositiveActive = true;
        g_windowNextDistance = 1;
        g_windowTryNegativeNext = true;
        g_windowRestartPending = false;
        g_analyzingWindows = true;
        beginFrameWindowCandidate(layer);
    }

    void cancelFrameWindowAnalysis() {
        if (!g_analyzingWindows) return;
        auto layer = g_activePlayLayer;
        g_analyzingWindows = false;
        g_windowRestartPending = false;
        g_playingReplay = false;
        releaseHeldButtons(layer);
        g_replayStatus = "WINDOW ANALYSIS CANCELLED";
    }

    void processReplayFrame(PlayLayer* layer) {
        if (!g_playingReplay || !layer) return;

        // Keep the final button state active through the replay's recorded
        // duration. Only release held buttons after that tail has elapsed.
        if (g_finishPending) {
            releaseHeldButtons(layer);
            g_finishPending = false;
            g_playingReplay = false;
            g_replayStatus = "PLAYBACK COMPLETE";
            return;
        }

        if (g_analyzingWindows) {
            // During reset cleanup, keep scheduling inputs but ignore stale
            // player/death state until the new attempt has settled.
            if (layer->m_tickIndex >= g_windowDeathIgnoreUntilTick) {
                if (!layer->m_player1 || layer->m_player1->m_isDead) {
                    finishFrameWindowCandidate(layer, false);
                    return;
                }
                if (layer->m_levelEndAnimationStarted) {
                    finishFrameWindowCandidate(layer, true);
                    return;
                }
            }
        } else if (!layer->m_player1 || layer->m_player1->m_isDead || layer->m_levelEndAnimationStarted) {
            stopReplayPlayback();
            return;
        }

        // Use GD's integer simulation tick counter, not elapsed floating-point
        // level time. In GD 2.2091, m_tickIndex advances by 2 raw units per
        // normal 240 TPS physics frame (and by 1 for a half-step). Convert
        // those raw ticks into the replay's own TPS frame units.
        //
        // This function is called BEFORE the original processCommands, so the
        // injected input is present when GD consumes the current command step.
        const int64_t ticksSinceSpawn = std::max<int64_t>(
            0,
            static_cast<int64_t>(layer->m_tickIndex) -
                static_cast<int64_t>(g_replayStartTickBase)
        );
        const double elapsedReplayFrames =
            static_cast<double>(ticksSinceSpawn) * (g_replay.framerate / 480.0);
        const double replayFrameNow =
            static_cast<double>(g_replayStartOffset) + elapsedReplayFrames;

        while (g_replayIndex < g_playbackInputs.size()) {
            auto const& event = g_playbackInputs[g_replayIndex];
            if (static_cast<double>(event.frame) > replayFrameNow) break;

            // Some levels report a false P2 flag even in solo play. Only
            // route player-2 events to P2 when the level is configured for 2P.
            const bool twoPlayerLevel =
                layer->m_levelSettings && layer->m_levelSettings->m_twoPlayerMode;
            const bool isPlayer2 = event.player2 && twoPlayerLevel;
            const size_t player = isPlayer2 ? 1 : 0;
            const int button = std::clamp<int>(event.button, 1, 3);

            g_injectingReplayInput = true;
            layer->handleButton(event.down, button, !isPlayer2);
            g_injectingReplayInput = false;

            g_heldButtons[player][button] = event.down;
            ++g_replayIndex;
        }

        if (g_analyzingWindows) {
            if (replayFrameNow >= static_cast<double>(g_windowCandidateEndFrame)) {
                finishFrameWindowCandidate(layer, true);
            }
            return;
        }

        const uint64_t replayDurationFrames = std::max(
            g_replay.durationFrames, g_replay.lastFrame
        );
        if (g_replayIndex >= g_playbackInputs.size() &&
            replayFrameNow >= static_cast<double>(replayDurationFrames)) {
            g_finishPending = true;
            g_replayStatus = "FINISHING";
        }
    }
}

class $modify(FrameHUDPlayLayer, PlayLayer) {
    struct Fields {
        CCLabelBMFont* hud = nullptr;
        PlayLayer* owner = nullptr;

        ~Fields() {
            if (owner && g_activePlayLayer == owner) {
                stopReplayPlayback();
                g_activePlayLayer = nullptr;
                g_stats = {};
            }
        }
    };

    void setupHasCompleted() {
        PlayLayer::setupHasCompleted();

        g_activePlayLayer = this;
        g_stats = {};
        m_fields->owner = this;

        if (Mod::get()->getSettingValue<bool>("show-hud")) {
            auto label = CCLabelBMFont::create("FRAME 1\nCLICKS 0   LAST GAP --", "bigFont.fnt");
            if (label) {
                label->setScale(0.35f);
                label->setAnchorPoint({0.f, 1.f});
                auto winSize = CCDirector::sharedDirector()->getWinSize();
                label->setPosition({8.f, winSize.height - 8.f});
                label->setZOrder(1000);
                label->setID("framehud-live-overlay");

                if (m_uiLayer) m_uiLayer->addChild(label);
                else this->addChild(label, 1000);
                m_fields->hud = label;
            }
        }

    }

    void postUpdate(float dt) {
        PlayLayer::postUpdate(dt);

        if (g_activePlayLayer != this) return;

        if (g_windowRestartPending) {
            g_windowRestartPending = false;
            advanceFrameWindowAnalysis(this);
        }

        auto hud = m_fields->hud;
        if (!hud) return;

        const auto text = fmt::format(
            "FRAME {:06d}\nCLICKS {}   LAST GAP {}\n{}",
            frameAt(this),
            g_stats.clicks,
            gapText(),
            g_replayStatus
        );
        hud->setString(text.c_str());
    }

    void resetLevel() {
        if (g_activePlayLayer == this) {
            g_stats = {};
            if (!g_startingReplay) {
                if (g_analyzingWindows) finishFrameWindowCandidate(this, false);
                else stopReplayPlayback();
            }
        }
        PlayLayer::resetLevel();
    }

    void onQuit() {
        if (g_activePlayLayer == this) {
            stopReplayPlayback();
            g_activePlayLayer = nullptr;
            g_stats = {};
        }
        PlayLayer::onQuit();
    }
};


class $modify(FrameHUDPauseLayer, PauseLayer) {
    void customSetup() {
        PauseLayer::customSetup();

        if (!Mod::get()->getSettingValue<bool>("show-replay-controls")) return;

        // Replay actions live on the pause screen, not over the active level.
        auto menu = CCMenu::create();
        if (!menu) return;

        auto winSize = CCDirector::sharedDirector()->getWinSize();
        menu->setPosition({winSize.width / 2.f, 34.f});
        menu->setZOrder(1002);
        menu->setID("framehud-replay-controls");

        auto importSprite = ButtonSprite::create("IMPORT", "goldFont.fnt", "GJ_button_01.png", 0.55f);
        auto playSprite = ButtonSprite::create(
            g_playingReplay ? "STOP" : "PLAY",
            "goldFont.fnt",
            g_playingReplay ? "GJ_button_06.png" : "GJ_button_01.png",
            0.55f
        );
        auto windowsSprite = ButtonSprite::create(
            g_analyzingWindows ? "CANCEL" : "WINDOWS",
            "goldFont.fnt",
            g_analyzingWindows ? "GJ_button_06.png" : "GJ_button_01.png",
            0.48f
        );
        auto statsSprite = ButtonSprite::create("STATS", "goldFont.fnt", "GJ_button_01.png", 0.55f);

        if (importSprite) importSprite->setScale(0.46f);
        if (playSprite) playSprite->setScale(0.46f);
        if (windowsSprite) windowsSprite->setScale(0.46f);
        if (statsSprite) statsSprite->setScale(0.46f);

        auto importItem = importSprite ? CCMenuItemExt::createSpriteExtra(
            importSprite, [](CCMenuItemSpriteExtra*) { importReplayFile(); }
        ) : nullptr;
        auto playItem = playSprite ? CCMenuItemExt::createSpriteExtra(
            playSprite, [this](CCMenuItemSpriteExtra*) {
                if (g_analyzingWindows) {
                    cancelFrameWindowAnalysis();
                    return;
                }
                if (g_playingReplay) {
                    stopReplayPlayback(true);
                    return;
                }

                if (!g_replayLoaded || g_replay.inputs.empty()) {
                    startReplayPlayback();
                    return;
                }

                // Close the pause layer first, then restart the level and begin playback.
                this->onResume(nullptr);
                startReplayPlayback();
            }
        ) : nullptr;
        auto windowsItem = windowsSprite ? CCMenuItemExt::createSpriteExtra(
            windowsSprite, [this](CCMenuItemSpriteExtra*) {
                if (g_analyzingWindows) {
                    cancelFrameWindowAnalysis();
                    return;
                }
                this->onResume(nullptr);
                startFrameWindowAnalysis();
            }
        ) : nullptr;
        auto statsItem = statsSprite ? CCMenuItemExt::createSpriteExtra(
            statsSprite, [](CCMenuItemSpriteExtra*) { showReplayStats(); }
        ) : nullptr;

        if (importItem) {
            importItem->setPosition({-165.f, 0.f});
            menu->addChild(importItem);
        }
        if (playItem) {
            playItem->setPosition({-55.f, 0.f});
            menu->addChild(playItem);
        }
        if (windowsItem) {
            windowsItem->setPosition({55.f, 0.f});
            menu->addChild(windowsItem);
        }
        if (statsItem) {
            statsItem->setPosition({165.f, 0.f});
            menu->addChild(statsItem);
        }

        this->addChild(menu, 1002);
    }
};

class $modify(FrameHUDBaseLayer, GJBaseGameLayer) {
    void processCommands(float dt, bool isHalfTick, bool isLastTick) {
        // Inject just before GD consumes this command step. Calling handleButton
        // after the original function applies the input one command too late.
        auto layer = g_activePlayLayer;
        if (layer && static_cast<GJBaseGameLayer*>(layer) == this && g_playingReplay) {
            processReplayFrame(layer);
        }

        GJBaseGameLayer::processCommands(dt, isHalfTick, isLastTick);
    }

    void handleButton(bool down, int button, bool isPlayer1) {
        // Always let Geometry Dash process the input. Injected replay inputs
        // are excluded from the live click counter to avoid double counting.
        GJBaseGameLayer::handleButton(down, button, isPlayer1);

        if (g_injectingReplayInput) return;

        auto playLayer = g_activePlayLayer;
        if (!playLayer) return;
        if (static_cast<GJBaseGameLayer*>(playLayer) != this) return;
        if (!down) return;
        if (!m_player1 || m_player1->m_isDead || m_levelEndAnimationStarted) return;

        const int frame = frameAt(this);
        if (g_stats.lastClickFrame >= 0) {
            g_stats.lastGap = std::max(0, frame - g_stats.lastClickFrame);
        }
        g_stats.lastClickFrame = frame;
        ++g_stats.clicks;
    }
};
