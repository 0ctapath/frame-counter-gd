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
#include <cstdint>
#include <limits>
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

    constexpr int FRAME_WINDOW_MAX_SCAN_RADIUS = 12;
    constexpr int FRAME_WINDOW_VALIDATION_TAIL = 16;
    constexpr int FRAME_WINDOW_FINAL_TAIL = 16;

    int configuredWindowScanRadius() {
        const auto value = Mod::get()->getSettingValue<int64_t>("window-scan-radius-v2");
        return static_cast<int>(std::clamp<int64_t>(value, 1, FRAME_WINDOW_MAX_SCAN_RADIUS));
    }

    std::string configuredWindowScanProfile() {
        const auto value = Mod::get()->getSettingValue<std::string>("window-scan-profile-v2");
        if (value == "Accurate" || value == "Fast") return value;
        return "Balanced";
    }

    int configuredWindowValidationEvents() {
        const auto value = Mod::get()->getSettingValue<int64_t>("window-validation-events");
        return static_cast<int>(std::clamp<int64_t>(value, 0, 20));
    }

    int configuredWindowValidationFrames() {
        const auto value = Mod::get()->getSettingValue<int64_t>("window-validation-frames");
        return static_cast<int>(std::clamp<int64_t>(value, 1, 720));
    }

    bool configuredFastWindowRestore() {
        // Accurate mode deliberately replays every candidate from the selected
        // StartPos. Player-only checkpoint verification cannot prove all hidden
        // object/trigger state is identical.
        return configuredWindowScanProfile() != "Accurate" &&
            Mod::get()->getSettingValue<bool>("window-fast-restore");
    }

    struct FrameWindowResult {
        size_t eventIndex = 0;
        uint64_t recordedFrame = 0;
        bool down = true;
        int width = 0;                 // contiguous primary window containing the recorded timing
        int earlyFrames = 0;
        int lateFrames = 0;
        bool baselineValid = false;
        bool cappedEarly = false;
        bool cappedLate = false;
        bool estimated = false;
    };

    struct WindowSample {
        float x1 = 0.f;
        float y1 = 0.f;
        double yVelocity1 = 0.0;
        float x2 = 0.f;
        float y2 = 0.f;
        double yVelocity2 = 0.0;
        double xVelocity1 = 0.0;
        double xVelocity2 = 0.0;
        float rotation1 = 0.f;
        float rotation2 = 0.f;
        uint32_t state1 = 0;
        uint32_t state2 = 0;
        bool dual = false;
        bool valid = false;
    };

    struct WindowCheckpoint {
        CheckpointObject* object = nullptr;
        uint64_t frame = 0;
        WindowSample sample;
        bool valid = true;
    };

    enum class WindowScanPhase { Idle, Reference, Candidate, Failed, Done };

    std::vector<framehud::ReplayEvent> g_playbackInputs;
    std::vector<framehud::ReplayEvent> g_windowInputs;
    std::vector<WindowCheckpoint> g_windowCheckpoints;
    std::vector<WindowSample> g_windowReferenceSamples;
    std::array<std::array<bool, 4>, 2> g_windowInitialHeld{};

    bool g_analyzingWindows = false;
    bool g_windowRestartPending = false;
    bool g_windowBatchTick = false;
    // Real-time accumulator: analysis advances only for elapsed wall-clock time.
    double g_windowScanAccumulator = 0.0;
    size_t g_windowSkippedBeforeStartPos = 0;
    bool g_windowReferencePass = false;
    bool g_windowCandidateFromCheckpoint = false;
    bool g_windowCandidateFallbackUsed = false;
    bool g_windowCandidateReachedShift = false;
    bool g_windowCandidateSuccess = false;
    bool g_windowReferenceComplete = false;
    WindowScanPhase g_windowScanPhase = WindowScanPhase::Idle;

    size_t g_windowTargetCursor = 0;
    size_t g_windowCandidatePlaybackIndex = std::numeric_limits<size_t>::max();
    std::vector<bool> g_windowAccurateOffsetResults;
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
    std::vector<int> g_windowLinearOffsets;
    size_t g_windowLinearCursor = 0;

    uint64_t g_windowCandidateEndFrame = 0;
    uint64_t g_windowShiftedFrame = 0;
    uint64_t g_windowReferenceEndFrame = 0;
    uint64_t g_windowReferenceCompletionFrame = 0;
    bool g_windowReferenceCompleted = false;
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
    void clearWindowCheckpoints(PlayLayer* layer);
    void afterWindowTick(PlayLayer* layer);
    void abortFrameWindowAnalysis(PlayLayer* layer, std::string const& reason);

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
        clearWindowCheckpoints(g_activePlayLayer);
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
                "Format: {}\nTotal input events: {}\nPress events: {}\nRecording TPS: {:.2f}\nReplay duration: {:.2f}s\nLast input frame: {}\n{}\n\nThe WINDOWS control replays the macro once, then tests each input from a verified checkpoint. It measures survival until the next input for that player.",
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

    uint32_t windowPlayerStateFlags(PlayerObject* player) {
        if (!player) return 0;
        uint32_t flags = 0;
        flags |= static_cast<uint32_t>(player->m_isBall) << 0;
        flags |= static_cast<uint32_t>(player->m_isShip) << 1;
        flags |= static_cast<uint32_t>(player->m_isBird) << 2;
        flags |= static_cast<uint32_t>(player->m_isDart) << 3;
        flags |= static_cast<uint32_t>(player->m_isRobot) << 4;
        flags |= static_cast<uint32_t>(player->m_isSpider) << 5;
        flags |= static_cast<uint32_t>(player->m_isSwing) << 6;
        flags |= static_cast<uint32_t>(player->m_isUpsideDown) << 7;
        flags |= static_cast<uint32_t>(player->m_isSideways) << 8;
        flags |= static_cast<uint32_t>(player->m_isDashing) << 9;
        flags |= static_cast<uint32_t>(player->m_isOnGround) << 10;
        flags |= static_cast<uint32_t>(player->m_isOnSlope) << 11;
        flags |= static_cast<uint32_t>(player->m_jumpBuffered) << 12;
        flags |= static_cast<uint32_t>(player->m_wasJumpBuffered) << 13;
        flags |= static_cast<uint32_t>(player->m_statePreJump) << 14;
        flags |= static_cast<uint32_t>(player->m_ringJumpedSincePress) << 15;
        flags |= static_cast<uint32_t>(player->m_usedRingThisStep) << 16;
        flags |= static_cast<uint32_t>(player->m_touchedRing) << 17;
        flags |= static_cast<uint32_t>(player->m_touchedCustomRing) << 18;
        flags |= static_cast<uint32_t>(player->m_touchedGravityPortal) << 19;
        flags |= static_cast<uint32_t>(player->m_isCollidingWithSlope) << 20;
        return flags;
    }

    WindowSample captureWindowSample(PlayLayer* layer) {
        WindowSample sample;
        if (!layer || !layer->m_player1 || layer->m_player1->m_isDead) return sample;

        auto p1 = layer->m_player1;
        sample.x1 = p1->m_position.x;
        sample.y1 = p1->m_position.y;
        sample.yVelocity1 = p1->m_yVelocity;
        sample.xVelocity1 = p1->getCurrentXVelocity();
        sample.rotation1 = p1->getRotation();
        sample.state1 = windowPlayerStateFlags(p1);
        sample.dual = layer->m_gameState.m_isDualMode;
        if (sample.dual && !layer->m_player2) return WindowSample{};

        if (sample.dual && layer->m_player2) {
            auto p2 = layer->m_player2;
            sample.x2 = p2->m_position.x;
            sample.y2 = p2->m_position.y;
            sample.yVelocity2 = p2->m_yVelocity;
            sample.xVelocity2 = p2->getCurrentXVelocity();
            sample.rotation2 = p2->getRotation();
            sample.state2 = windowPlayerStateFlags(p2);
        }
        sample.valid = true;
        return sample;
    }

    bool windowSamplesMatch(WindowSample const& a, WindowSample const& b) {
        if (!a.valid || !b.valid || a.dual != b.dual) return false;
        // A checkpoint is accepted only when the restored player sample is
        // bit-for-bit equal to the reference replay sample. A near match is
        // not enough for a frame-window measurement.
        if (a.x1 != b.x1 || a.y1 != b.y1 || a.yVelocity1 != b.yVelocity1 ||
            a.xVelocity1 != b.xVelocity1 || a.rotation1 != b.rotation1 || a.state1 != b.state1) return false;
        if (a.dual &&
            (a.x2 != b.x2 || a.y2 != b.y2 || a.yVelocity2 != b.yVelocity2 ||
             a.xVelocity2 != b.xVelocity2 || a.rotation2 != b.rotation2 || a.state2 != b.state2)) return false;
        return true;
    }

    double windowReplayFrameNow(PlayLayer* layer) {
        if (!layer) return 0.0;
        const int64_t ticksSinceBase = std::max<int64_t>(
            0,
            static_cast<int64_t>(layer->m_tickIndex) -
                static_cast<int64_t>(g_replayStartTickBase)
        );
        return static_cast<double>(g_replayStartOffset) +
            static_cast<double>(ticksSinceBase) * (g_replay.framerate / 480.0);
    }

    void clearWindowCheckpoints(PlayLayer* layer) {
        for (auto& checkpoint : g_windowCheckpoints) {
            if (!checkpoint.object) continue;
            if (layer && layer->m_lastSavedCheckpoint == checkpoint.object) {
                layer->m_lastSavedCheckpoint = nullptr;
            }
            checkpoint.object->release();
            checkpoint.object = nullptr;
        }
        g_windowCheckpoints.clear();
    }

    void saveWindowCheckpoint(PlayLayer* layer, uint64_t frame) {
        if (!layer) return;
        auto sample = captureWindowSample(layer);
        if (!sample.valid) return;

        const auto interval = Mod::get()->getSettingValue<int64_t>("window-checkpoint-interval");
        const auto step = static_cast<uint64_t>(std::clamp<int64_t>(interval, 10, 120));
        auto checkpoint = layer->createCheckpoint();
        if (!checkpoint) {
            ++g_windowCheckpointFailures;
            g_windowNextCheckpointFrame = frame + step;
            return;
        }

        checkpoint->retain();
        g_windowCheckpoints.push_back({checkpoint, frame, sample, true});
        g_windowNextCheckpointFrame = frame + step;
    }

    std::array<std::array<bool, 4>, 2> windowHeldStateAt(uint64_t frame) {
        auto held = g_windowInitialHeld;
        const bool twoPlayer = g_activePlayLayer &&
            g_activePlayLayer->m_levelSettings &&
            g_activePlayLayer->m_levelSettings->m_twoPlayerMode;

        for (auto const& event : g_windowInputs) {
            if (event.frame > frame) break;
            const size_t player = event.player2 && twoPlayer ? 1 : 0;
            const int button = std::clamp<int>(event.button, 1, 3);
            held[player][button] = event.down;
        }
        return held;
    }

    size_t windowInputCursorAfter(uint64_t frame) {
        const auto it = std::upper_bound(
            g_playbackInputs.begin(), g_playbackInputs.end(), frame,
            [](uint64_t value, framehud::ReplayEvent const& event) {
                return value < event.frame;
            }
        );
        return static_cast<size_t>(it - g_playbackInputs.begin());
    }

    void applyWindowHeldState(PlayLayer* layer, uint64_t frame) {
        if (!layer) return;

        releaseHeldButtons(layer);
        if (layer->m_player1) layer->m_player1->releaseAllButtons();
        if (layer->m_player2) layer->m_player2->releaseAllButtons();
        g_heldButtons = windowHeldStateAt(frame);
        g_injectingReplayInput = true;
        for (size_t player = 0; player < g_heldButtons.size(); ++player) {
            for (int button = 1; button <= 3; ++button) {
                if (g_heldButtons[player][button]) {
                    layer->handleButton(true, button, player == 0);
                }
            }
        }
        g_injectingReplayInput = false;
    }

    bool restoreWindowCheckpoint(PlayLayer* layer, size_t checkpointIndex) {
        if (!layer || checkpointIndex >= g_windowCheckpoints.size()) return false;
        auto& checkpoint = g_windowCheckpoints[checkpointIndex];
        if (!checkpoint.valid || !checkpoint.object) return false;
        if (!layer->m_checkpointArray) {
            checkpoint.valid = false;
            ++g_windowCheckpointFailures;
            return false;
        }

        releaseHeldButtons(layer);
        layer->m_checkpointArray->addObject(checkpoint.object);
        g_startingReplay = true;
        layer->m_isPracticeMode = true;
        layer->resetLevel();
        layer->m_isPracticeMode = false;
        g_startingReplay = false;
        layer->m_checkpointArray->removeObject(checkpoint.object, true);
        if (layer->m_lastSavedCheckpoint == checkpoint.object) {
            layer->m_lastSavedCheckpoint = nullptr;
        }
        layer->m_levelEndAnimationStarted = false;

        auto restoredSample = captureWindowSample(layer);
        if (!windowSamplesMatch(checkpoint.sample, restoredSample)) {
            checkpoint.valid = false;
            ++g_windowCheckpointFailures;
            return false;
        }
        return true;
    }

    void resetWindowReplayToSpawn(PlayLayer* layer) {
        if (!layer) return;
        g_windowScanAccumulator = 0.0;
        releaseHeldButtons(layer);
        g_startingReplay = true;
        layer->resetLevel();
        g_startingReplay = false;

        g_replayStartTickBase = layer->m_tickIndex;
        g_replayStartOffset = 0;
        g_replaySkipBeforeFrame = 0;
        g_replayIndex = 0;
        if (layer->m_player1) layer->m_player1->releaseAllButtons();
        if (layer->m_player2) layer->m_player2->releaseAllButtons();
        g_heldButtons = g_windowInitialHeld;

        g_injectingReplayInput = true;
        for (size_t player = 0; player < g_heldButtons.size(); ++player) {
            for (int button = 1; button <= 3; ++button) {
                if (g_heldButtons[player][button]) {
                    layer->handleButton(true, button, player == 0);
                }
            }
        }
        g_injectingReplayInput = false;
        g_windowCandidateStartTick = layer->m_tickIndex;
        g_windowCandidateStartFrame = 0;
    }

    void setWindowPlaybackFromCheckpoint(PlayLayer* layer, WindowCheckpoint const& checkpoint) {
        g_replayStartTickBase = layer->m_tickIndex;
        g_replayStartOffset = checkpoint.frame;
        g_replaySkipBeforeFrame = 0;
        g_replayIndex = windowInputCursorAfter(checkpoint.frame);
        applyWindowHeldState(layer, checkpoint.frame);
        g_windowCandidateStartTick = layer->m_tickIndex;
        g_windowCandidateStartFrame = checkpoint.frame;
    }

    int windowSameButtonEarlyLimit(size_t targetIndex) {
        auto const& target = g_windowInputs[targetIndex];
        int limit = std::min<int>(
            configuredWindowScanRadius(),
            static_cast<int>(std::min<uint64_t>(target.frame, static_cast<uint64_t>(std::numeric_limits<int>::max())))
        );

        for (size_t i = targetIndex; i-- > 0;) {
            auto const& previous = g_windowInputs[i];
            if (previous.button == target.button && previous.player2 == target.player2) {
                const int64_t available = static_cast<int64_t>(target.frame) -
                    static_cast<int64_t>(previous.frame) - 1;
                limit = std::min(limit, static_cast<int>(std::max<int64_t>(0, available)));
                break;
            }
        }
        return limit;
    }

    int windowSameButtonLateLimit(size_t targetIndex) {
        auto const& target = g_windowInputs[targetIndex];
        int limit = configuredWindowScanRadius();

        for (size_t i = targetIndex + 1; i < g_windowInputs.size(); ++i) {
            auto const& next = g_windowInputs[i];
            if (next.button == target.button && next.player2 == target.player2) {
                const int64_t available = static_cast<int64_t>(next.frame) -
                    static_cast<int64_t>(target.frame) - 1;
                limit = std::min(limit, static_cast<int>(std::max<int64_t>(0, available)));
                break;
            }
        }

        const int64_t remaining = static_cast<int64_t>(g_windowReferenceEndFrame) -
            static_cast<int64_t>(target.frame) - 1;
        limit = std::min(limit, static_cast<int>(std::max<int64_t>(0, remaining)));
        return limit;
    }

    uint64_t windowCandidateEndFrame(size_t targetIndex, uint64_t shiftedFrame) {
        if (Mod::get()->getSettingValue<bool>("window-validate-until-end")) {
            if (g_windowReferenceCompleted) {
                return std::min(
                    g_windowReferenceEndFrame,
                    g_windowReferenceCompletionFrame + FRAME_WINDOW_VALIDATION_TAIL
                );
            }
            return g_windowReferenceEndFrame;
        }

        const int requestedEvents = configuredWindowValidationEvents();
        const size_t remainingEvents = g_windowInputs.size() - targetIndex - 1;
        const size_t eventsToValidate = std::min(
            static_cast<size_t>(requestedEvents), remainingEvents
        );

        uint64_t endFrame = 0;
        if (eventsToValidate > 0) {
            // Validate the changed input through several subsequent original
            // macro events, not merely through the next release. Then allow a
            // short physics tail so delayed collisions can occur.
            const size_t lastRequired = targetIndex + eventsToValidate;
            endFrame = std::max(
                shiftedFrame + FRAME_WINDOW_VALIDATION_TAIL,
                g_windowInputs[lastRequired].frame + FRAME_WINDOW_VALIDATION_TAIL
            );
        } else {
            // When no later input is requested (or the selected event is the
            // final macro event), use a fixed tick horizon after the candidate.
            endFrame = shiftedFrame + static_cast<uint64_t>(configuredWindowValidationFrames());
        }

        return std::min(endFrame, g_windowReferenceEndFrame);
    }

    void finishFrameWindowCandidate(PlayLayer* layer, bool success) {
        if (!g_analyzingWindows || g_windowRestartPending) return;

        g_windowCandidateSuccess = success;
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
        size_t pressCount = 0;
        size_t releaseCount = 0;
        size_t cappedCount = 0;
        size_t estimatedCount = 0;
        size_t totalWindow = 0;
        const size_t importedPressCount = static_cast<size_t>(std::count_if(
            g_replay.inputs.begin(), g_replay.inputs.end(),
            [](framehud::ReplayEvent const& input) { return input.down; }
        ));
        const size_t importedReleaseCount = g_replay.inputs.size() - importedPressCount;
        std::string eventPreview;
        const size_t previewCount = std::min<size_t>(g_windowTargets.size(), 10);
        for (size_t i = 0; i < previewCount; ++i) {
            const auto& event = g_windowInputs[g_windowTargets[i]];
            if (!eventPreview.empty()) eventPreview += ", ";
            eventPreview += fmt::format("{}@{}F", event.down ? "P" : "R", event.frame);
        }
        if (g_windowTargets.size() > previewCount) {
            eventPreview += fmt::format(", +{} more", g_windowTargets.size() - previewCount);
        }
        if (eventPreview.empty()) eventPreview = "none";

        for (auto const& result : g_windowResults) {
            if (result.down) ++pressCount;
            else ++releaseCount;
            if (!result.baselineValid) ++noBaseline;
            if (result.cappedEarly || result.cappedLate) ++cappedCount;

            const auto bin = static_cast<size_t>(std::clamp(
                result.width, 0, FRAME_WINDOW_MAX_SCAN_RADIUS * 2 + 1
            ));
            ++histogram[bin];
            totalWindow += bin;
        }

        const double averageWindow = !g_windowResults.empty()
            ? static_cast<double>(totalWindow) / static_cast<double>(g_windowResults.size())
            : 0.0;
        const int maxWindow = configuredWindowScanRadius() * 2 + 1;
        const auto profile = configuredWindowScanProfile();
        const bool validateUntilEnd = Mod::get()->getSettingValue<bool>("window-validate-until-end");
        const auto validationEvents = configuredWindowValidationEvents();
        const auto validationLabel = validateUntilEnd
            ? std::string("level completion / death")
            : (validationEvents > 0
                ? fmt::format("{} next events", validationEvents)
                : fmt::format("{} frames", configuredWindowValidationFrames()));
        for (auto const& result : g_windowResults) if (result.estimated) ++estimatedCount;

        std::string report = fmt::format(
            "Profile: {}{}\nValidation: {} | Range: +/-{} at 240 TPS\nImported: {} events ({}P/{}R); before StartPos: {}\nAt StartPos: {} events; targets: {} | completed: {} ({}P/{}R); baseline failed {}\nTargets: {}\nVALID TIMING POSITIONS\n",
            profile,
            profile == "Accurate" ? " (all offsets tested)" : (profile == "Fast" ? " (coarse estimate)" : " (edge estimate)"),
            validationLabel, configuredWindowScanRadius(),
            g_replay.inputs.size(), importedPressCount, importedReleaseCount, g_windowSkippedBeforeStartPos,
            g_windowInputs.size(), g_windowTargets.size(), g_windowResults.size(),
            pressCount, releaseCount, noBaseline, eventPreview
        );

        // Four compact bins per row keep the OK button inside the popup.
        for (int first = 0; first <= maxWindow; first += 4) {
            std::string row;
            const int last = std::min(first + 3, maxWindow);
            for (int width = first; width <= last; ++width) {
                row += fmt::format("{}F:{}  ", width, histogram[static_cast<size_t>(width)]);
            }
            report += row + "\n";
        }

        report += fmt::format(
            "Average {:.2f}F | search bounds reached {} | approximate inputs {}",
            averageWindow, cappedCount, estimatedCount
        );
        showAlert("Frame Window Counter", report);
    }

    void abortFrameWindowAnalysis(PlayLayer* layer, std::string const& reason) {
        g_analyzingWindows = false;
        g_windowReferencePass = false;
        g_windowRestartPending = false;
        g_windowScanPhase = WindowScanPhase::Failed;
        g_playingReplay = false;
        g_windowFailureReason = reason;
        releaseHeldButtons(layer);
        clearWindowCheckpoints(layer);
        if (layer) {
            g_startingReplay = true;
            layer->resetLevel();
            g_startingReplay = false;
        }
        g_replayStatus = "WINDOW ANALYSIS FAILED";
        showAlert("Frame Window Counter", reason);
    }

    void completeFrameWindowAnalysis(PlayLayer* layer) {
        g_analyzingWindows = false;
        g_windowReferencePass = false;
        g_windowRestartPending = false;
        g_windowScanPhase = WindowScanPhase::Done;
        g_playingReplay = false;
        releaseHeldButtons(layer);
        clearWindowCheckpoints(layer);

        if (layer) {
            g_startingReplay = true;
            layer->resetLevel();
            g_startingReplay = false;
        }

        g_replayStatus = "WINDOW ANALYSIS COMPLETE";
        showFrameWindowResults();
    }

    void beginFrameWindowCandidate(PlayLayer* layer) {
        if (!g_analyzingWindows || !layer ||
            g_windowTargetCursor >= g_windowTargets.size()) return;
        g_windowScanAccumulator = 0.0;

        const size_t targetIndex = g_windowTargets[g_windowTargetCursor];
        if (targetIndex >= g_windowInputs.size()) {
            abortFrameWindowAnalysis(layer, "The replay input index became invalid.");
            return;
        }

        auto const& originalTarget = g_windowInputs[targetIndex];
        const int64_t shiftedFrameSigned =
            static_cast<int64_t>(originalTarget.frame) + g_windowCandidateOffset;
        if (shiftedFrameSigned < 0) {
            finishFrameWindowCandidate(layer, false);
            return;
        }
        const uint64_t shiftedFrame = static_cast<uint64_t>(shiftedFrameSigned);
        g_windowShiftedFrame = shiftedFrame;
        g_windowCandidateEndFrame = windowCandidateEndFrame(targetIndex, shiftedFrame);

        // Sort an index schedule so we retain the exact playback slot of the
        // shifted target. "Reached shift" is set only when that target event is
        // actually injected, never merely because the clock passed its frame.
        std::vector<size_t> playbackOrder(g_windowInputs.size());
        for (size_t i = 0; i < playbackOrder.size(); ++i) playbackOrder[i] = i;
        std::stable_sort(playbackOrder.begin(), playbackOrder.end(), [&](size_t a, size_t b) {
            const uint64_t frameA = a == targetIndex ? shiftedFrame : g_windowInputs[a].frame;
            const uint64_t frameB = b == targetIndex ? shiftedFrame : g_windowInputs[b].frame;
            return frameA < frameB;
        });
        g_playbackInputs.clear();
        g_playbackInputs.reserve(playbackOrder.size());
        g_windowCandidatePlaybackIndex = std::numeric_limits<size_t>::max();
        for (size_t sourceIndex : playbackOrder) {
            auto event = g_windowInputs[sourceIndex];
            if (sourceIndex == targetIndex) {
                event.frame = shiftedFrame;
                g_windowCandidatePlaybackIndex = g_playbackInputs.size();
            }
            g_playbackInputs.push_back(event);
        }

        bool restoredCheckpoint = false;
        const bool fastRestore = configuredFastWindowRestore();
        if (fastRestore && g_windowHasChosenCheckpoint &&
            g_windowChosenCheckpoint < g_windowCheckpoints.size()) {
            auto const& checkpoint = g_windowCheckpoints[g_windowChosenCheckpoint];
            if (checkpoint.valid &&
                checkpoint.frame <= shiftedFrame) {
                restoredCheckpoint = restoreWindowCheckpoint(layer, g_windowChosenCheckpoint);
                if (restoredCheckpoint) {
                    setWindowPlaybackFromCheckpoint(layer, checkpoint);
                }
            }
        }

        if (!restoredCheckpoint) {
            if (g_windowHasChosenCheckpoint) {
                g_windowHasChosenCheckpoint = false;
            }
            resetWindowReplayToSpawn(layer);
            g_windowCandidateFallbackUsed = true;
        } else {
            g_windowCandidateFallbackUsed = false;
        }

        g_windowCandidateFromCheckpoint = restoredCheckpoint;
        g_windowCandidateReachedShift = false;
        g_windowCandidateSuccess = false;
        g_finishPending = false;
        g_playingReplay = true;
        g_windowScanPhase = WindowScanPhase::Candidate;

        g_replayStatus = fmt::format(
            "WINDOWS {}/{}  SHIFT {:+}F{}",
            g_windowTargetCursor + 1, g_windowTargets.size(),
            g_windowCandidateOffset,
            restoredCheckpoint ? " CP" : " START"
        );
    }

    void startWindowTarget(PlayLayer* layer) {
        if (!g_analyzingWindows || !layer) return;
        if (g_windowTargetCursor >= g_windowTargets.size()) {
            completeFrameWindowAnalysis(layer);
            return;
        }

        const bool anyValidCheckpoint = std::any_of(
            g_windowCheckpoints.begin(), g_windowCheckpoints.end(),
            [](WindowCheckpoint const& checkpoint) {
                return checkpoint.valid && checkpoint.object;
            }
        );
        const bool fastRestore = configuredFastWindowRestore();
        if (fastRestore && !anyValidCheckpoint && g_windowTargetCursor > 0) {
            abortFrameWindowAnalysis(
                layer,
                "All saved checkpoints failed reference verification. The analyzer stopped rather than falling back to repeated full replays and producing a very slow scan."
            );
            return;
        }

        const size_t targetIndex = g_windowTargets[g_windowTargetCursor];
        const auto& target = g_windowInputs[targetIndex];
        g_windowEarlyMax = windowSameButtonEarlyLimit(targetIndex);
        g_windowLateMax = windowSameButtonLateLimit(targetIndex);
        g_windowSearchSide = 0;
        g_windowSearchMax = 0;
        g_windowLinearOffsets.clear();
        g_windowLinearCursor = 0;
        g_windowAccurateOffsetResults.clear();
        g_windowLastGood = 0;
        g_windowFirstBad = -1;
        g_windowProbe = 0;
        g_windowCandidateOffset = 0;

        const uint64_t earliestTestFrame = target.frame > static_cast<uint64_t>(g_windowEarlyMax + 2)
            ? target.frame - static_cast<uint64_t>(g_windowEarlyMax + 2)
            : 0;
        g_windowHasChosenCheckpoint = false;
        g_windowChosenCheckpoint = 0;
        for (size_t i = 0; i < g_windowCheckpoints.size(); ++i) {
            auto const& checkpoint = g_windowCheckpoints[i];
            if (checkpoint.valid && checkpoint.object &&
                checkpoint.frame <= earliestTestFrame) {
                g_windowHasChosenCheckpoint = true;
                g_windowChosenCheckpoint = i;
            }
        }

        // Inputs are processed in chronological order. Once a later checkpoint
        // is selected, older ones can no longer be used by future targets.
        if (g_windowHasChosenCheckpoint && g_windowChosenCheckpoint > 0) {
            for (size_t i = 0; i < g_windowChosenCheckpoint; ++i) {
                auto& old = g_windowCheckpoints[i];
                if (!old.object) continue;
                if (layer->m_lastSavedCheckpoint == old.object) layer->m_lastSavedCheckpoint = nullptr;
                old.object->release();
                old.object = nullptr;
            }
            g_windowCheckpoints.erase(
                g_windowCheckpoints.begin(),
                g_windowCheckpoints.begin() + static_cast<std::ptrdiff_t>(g_windowChosenCheckpoint)
            );
            g_windowChosenCheckpoint = 0;
        }

        beginFrameWindowCandidate(layer);
    }

    void finishWindowSide(PlayLayer* layer) {
        if (g_windowSearchSide < 0) {
            auto& result = g_windowResults.back();
            result.earlyFrames = g_windowLastGood;
            result.cappedEarly = g_windowLastGood >= g_windowEarlyMax &&
                g_windowEarlyMax > 0;

            if (g_windowLateMax <= 0) {
                result.lateFrames = 0;
                result.cappedLate = false;
                result.width = result.earlyFrames + result.lateFrames + 1;
                ++g_windowTargetCursor;
                startWindowTarget(layer);
                return;
            }

            g_windowSearchSide = 1;
            g_windowSearchMax = g_windowLateMax;
            g_windowLastGood = 0;
            g_windowFirstBad = -1;
            g_windowProbe = 1;
            g_windowCandidateOffset = g_windowProbe;
            beginFrameWindowCandidate(layer);
            return;
        }

        auto& result = g_windowResults.back();
        result.lateFrames = g_windowLastGood;
        result.cappedLate = g_windowLastGood >= g_windowLateMax &&
            g_windowLateMax > 0;
        result.width = result.earlyFrames + result.lateFrames + 1;

        ++g_windowTargetCursor;
        startWindowTarget(layer);
    }

    void startWindowSide(PlayLayer* layer, int side) {
        g_windowSearchSide = side;
        g_windowSearchMax = side < 0 ? g_windowEarlyMax : g_windowLateMax;
        g_windowLastGood = 0;
        g_windowFirstBad = -1;
        g_windowProbe = 1;
        if (g_windowSearchMax <= 0) {
            finishWindowSide(layer);
            return;
        }
        g_windowCandidateOffset = side * g_windowProbe;
        beginFrameWindowCandidate(layer);
    }

    void advanceFrameWindowAnalysis(PlayLayer* layer) {
        if (!g_analyzingWindows || !layer || !g_windowRestartPending) return;
        g_windowRestartPending = false;

        const size_t targetIndex = g_windowTargets[g_windowTargetCursor];
        const bool success = g_windowCandidateSuccess;

        // The recorded timing is the reference point. If it cannot survive
        // the validation horizon, the imported replay is not a trustworthy
        // baseline and we stop rather than inventing a window around a failure.
        if (g_windowSearchSide == 2) {
            if (success && configuredWindowScanProfile() == "Accurate") {
                const int index = g_windowCandidateOffset + g_windowEarlyMax;
                if (index >= 0 && static_cast<size_t>(index) < g_windowAccurateOffsetResults.size()) {
                    g_windowAccurateOffsetResults[static_cast<size_t>(index)] = true;
                }
            }
            ++g_windowLinearCursor;
            if (g_windowLinearCursor < g_windowLinearOffsets.size()) {
                g_windowCandidateOffset = g_windowLinearOffsets[g_windowLinearCursor];
                beginFrameWindowCandidate(layer);
                return;
            }

            if (configuredWindowScanProfile() == "Accurate" && !g_windowResults.empty()) {
                auto& result = g_windowResults.back();
                result.earlyFrames = 0;
                result.lateFrames = 0;
                // Report the contiguous valid window containing the recorded
                // timing. Isolated valid offsets beyond a failed tick do not
                // inflate the primary frame-window count.
                for (int offset = 1; offset <= g_windowEarlyMax; ++offset) {
                    const size_t index = static_cast<size_t>(g_windowEarlyMax - offset);
                    if (index >= g_windowAccurateOffsetResults.size() || !g_windowAccurateOffsetResults[index]) break;
                    ++result.earlyFrames;
                }
                for (int offset = 1; offset <= g_windowLateMax; ++offset) {
                    const size_t index = static_cast<size_t>(g_windowEarlyMax + offset);
                    if (index >= g_windowAccurateOffsetResults.size() || !g_windowAccurateOffsetResults[index]) break;
                    ++result.lateFrames;
                }
                result.width = result.earlyFrames + result.lateFrames + 1;
                result.cappedEarly = g_windowEarlyMax > 0 && result.earlyFrames == g_windowEarlyMax &&
                    g_windowAccurateOffsetResults.front();
                result.cappedLate = g_windowLateMax > 0 && result.lateFrames == g_windowLateMax &&
                    g_windowAccurateOffsetResults.back();
            }

            ++g_windowTargetCursor;
            startWindowTarget(layer);
            return;
        }

        // The unshifted timing is the reference timing. If a checkpoint trial
        // does not reproduce it, retry that event from the selected spawn.
        if (g_windowSearchSide == 0) {
            if (!success && g_windowCandidateFromCheckpoint) {
                g_windowCandidateFromCheckpoint = false;
                resetWindowReplayToSpawn(layer);
                g_windowCandidateFallbackUsed = true;
                g_windowCandidateReachedShift = false;
                g_playingReplay = true;
                g_windowScanPhase = WindowScanPhase::Candidate;
                g_replayStatus = fmt::format(
                    "WINDOWS {}/{}  VERIFY FROM START",
                    g_windowTargetCursor + 1, g_windowTargets.size()
                );
                return;
            }

            FrameWindowResult result;
            result.eventIndex = targetIndex;
            result.recordedFrame = g_windowInputs[targetIndex].frame;
            result.down = g_windowInputs[targetIndex].down;
            result.baselineValid = success;

            g_windowResults.push_back(result);
            if (!success) {
                abortFrameWindowAnalysis(
                    layer,
                    fmt::format(
                        "The original timing for input {} did not survive its validation horizon. The imported replay or level state is not reproducing reliably, so FrameHUD stopped instead of counting shifted timings as a valid window.",
                        targetIndex + 1
                    )
                );
                return;
            }

            if (configuredWindowScanProfile() == "Accurate") {
                // Accurate mode does not assume that survivable timings form one
                // continuous interval. Test every offset independently.
                auto& exactResult = g_windowResults.back();
                exactResult.width = 1; // the recorded timing survived
                exactResult.estimated = false;
                g_windowAccurateOffsetResults.assign(
                    static_cast<size_t>(g_windowEarlyMax + g_windowLateMax + 1), false
                );
                g_windowAccurateOffsetResults[static_cast<size_t>(g_windowEarlyMax)] = true;
                g_windowLinearOffsets.clear();
                g_windowLinearCursor = 0;
                for (int offset = -g_windowEarlyMax; offset < 0; ++offset) {
                    g_windowLinearOffsets.push_back(offset);
                }
                for (int offset = 1; offset <= g_windowLateMax; ++offset) {
                    g_windowLinearOffsets.push_back(offset);
                }
                if (g_windowLinearOffsets.empty()) {
                    ++g_windowTargetCursor;
                    startWindowTarget(layer);
                    return;
                }
                g_windowSearchSide = 2;
                g_windowCandidateOffset = g_windowLinearOffsets.front();
                beginFrameWindowCandidate(layer);
                return;
            }

            auto& estimatedResult = g_windowResults.back();
            estimatedResult.estimated = true;
            startWindowSide(layer, -1);
            return;
        }

        if (success) {
            g_windowLastGood = g_windowProbe;
            if (g_windowFirstBad >= 0) {
                if (g_windowFirstBad - g_windowLastGood <= 1) {
                    finishWindowSide(layer);
                    return;
                }
                g_windowProbe = g_windowLastGood +
                    (g_windowFirstBad - g_windowLastGood) / 2;
            } else {
                if (g_windowLastGood >= g_windowSearchMax) {
                    finishWindowSide(layer);
                    return;
                }
                const int multiplier = configuredWindowScanProfile() == "Fast" ? 4 : 2;
                g_windowProbe = std::min(
                    g_windowSearchMax,
                    std::max(g_windowLastGood + 1, g_windowLastGood * multiplier)
                );
            }
        } else {
            g_windowFirstBad = g_windowProbe;
            if (g_windowFirstBad - g_windowLastGood <= 1) {
                finishWindowSide(layer);
                return;
            }
            g_windowProbe = g_windowLastGood +
                (g_windowFirstBad - g_windowLastGood) / 2;
        }

        g_windowCandidateOffset = g_windowSearchSide * g_windowProbe;
        beginFrameWindowCandidate(layer);
    }

    void finishWindowReferencePass(PlayLayer* layer) {
        if (!g_analyzingWindows || !layer ||
            g_windowScanPhase != WindowScanPhase::Reference) return;

        g_windowReferenceCompleted = layer->m_levelEndAnimationStarted;
        g_windowReferenceCompletionFrame = static_cast<uint64_t>(std::max<long long>(
            0, std::llround(g_windowCurrentFrameFloat)
        ));
        if (g_windowReferenceCompleted) {
            g_windowReferenceEndFrame = std::max(
                g_windowReferenceEndFrame,
                g_windowReferenceCompletionFrame + FRAME_WINDOW_VALIDATION_TAIL
            );
        }

        const bool fastRestore = configuredFastWindowRestore();
        if (fastRestore && g_windowCheckpoints.empty()) {
            abortFrameWindowAnalysis(
                layer,
                "Geometry Dash did not create any reusable checkpoints during the reference replay. The fast scanner stopped instead of replaying the full StartPos for every input."
            );
            return;
        }

        g_windowReferencePass = false;
        g_playingReplay = false;
        releaseHeldButtons(layer);
        g_windowScanPhase = WindowScanPhase::Candidate;
        g_windowTargetCursor = 0;
        g_windowResults.clear();
        g_windowRestartPending = false;

        g_replayStatus = fmt::format(
            "WINDOW REFERENCE READY  {} CHECKPOINTS",
            g_windowCheckpoints.size()
        );
        startWindowTarget(layer);
    }

    void beginFrameWindowReferencePass(PlayLayer* layer) {
        if (!layer) return;
        g_windowScanAccumulator = 0.0;
        g_startingReplay = true;
        layer->resetLevel();
        g_startingReplay = false;

        g_windowCurrentFrameFloat = 0.0;
        g_windowLastProcessedFrame = 0;
        g_replayStartTickBase = layer->m_tickIndex;
        g_replayStartOffset = 0;
        g_replaySkipBeforeFrame = 0;
        g_playbackInputs = g_windowInputs;
        g_replayIndex = 0;
        if (layer->m_player1) layer->m_player1->releaseAllButtons();
        if (layer->m_player2) layer->m_player2->releaseAllButtons();
        g_heldButtons = g_windowInitialHeld;

        g_injectingReplayInput = true;
        for (size_t player = 0; player < g_heldButtons.size(); ++player) {
            for (int button = 1; button <= 3; ++button) {
                if (g_heldButtons[player][button]) {
                    layer->handleButton(true, button, player == 0);
                }
            }
        }
        g_injectingReplayInput = false;

        g_windowReferenceSamples.clear();
        g_windowReferenceCompleted = false;
        g_windowReferenceCompletionFrame = 0;
        const auto checkpointInterval = Mod::get()->getSettingValue<int64_t>("window-checkpoint-interval");
        g_windowNextCheckpointFrame = static_cast<uint64_t>(std::clamp<int64_t>(checkpointInterval, 10, 120));
        g_windowLastProcessedFrame = 0;
        g_windowReferencePass = true;
        g_windowReferenceComplete = false;
        g_windowScanPhase = WindowScanPhase::Reference;
        g_windowCandidateOffset = 0;
        g_windowCandidateEndFrame = g_windowReferenceEndFrame;
        g_finishPending = false;
        g_playingReplay = true;
        g_replayStatus = "WINDOW REFERENCE PASS";
    }

    void afterWindowTick(PlayLayer* layer) {
        if (!g_analyzingWindows || !layer || !g_playingReplay) return;

        const double frameNow = g_windowCurrentFrameFloat;
        const auto roundedFrame = static_cast<uint64_t>(std::max<long long>(0, std::llround(frameNow)));
        const bool onWholeFrame = std::fabs(frameNow - static_cast<double>(roundedFrame)) < 0.001;

        if (g_windowScanPhase == WindowScanPhase::Reference) {
            if (layer->m_levelEndAnimationStarted) {
                finishWindowReferencePass(layer);
                return;
            }
            if (!layer->m_player1 || layer->m_player1->m_isDead) {
                abortFrameWindowAnalysis(
                    layer,
                    "The original replay died during the reference pass. The level or macro is not reproducing consistently, so no frame windows were measured."
                );
                return;
            }

            if (onWholeFrame) {
                if (roundedFrame > 1'000'000) {
                    abortFrameWindowAnalysis(
                        layer,
                        "This replay exceeds the 1,000,000-frame reference limit. A trustworthy checkpoint scan cannot fit its reference path safely."
                    );
                    return;
                }
                if (roundedFrame >= g_windowReferenceSamples.size()) {
                    g_windowReferenceSamples.resize(static_cast<size_t>(roundedFrame + 1));
                }
                auto sample = captureWindowSample(layer);
                if (sample.valid) g_windowReferenceSamples[static_cast<size_t>(roundedFrame)] = sample;

                if (configuredFastWindowRestore() &&
                    roundedFrame >= g_windowNextCheckpointFrame) {
                    saveWindowCheckpoint(layer, roundedFrame);
                    g_replayStatus = fmt::format(
                        "WINDOW PREP  {} / {}F  {} CHECKPOINTS",
                        roundedFrame, g_windowReferenceEndFrame, g_windowCheckpoints.size()
                    );
                }
            }

            const bool reachedEnd = frameNow >= static_cast<double>(g_windowReferenceEndFrame);
            if (reachedEnd) finishWindowReferencePass(layer);
            return;
        }

        if (g_windowScanPhase != WindowScanPhase::Candidate) return;

        if (layer->m_levelEndAnimationStarted) {
            finishFrameWindowCandidate(layer, g_windowCandidateReachedShift);
            return;
        }

        if (!layer->m_player1 || layer->m_player1->m_isDead) {
            if (!g_windowCandidateReachedShift && g_windowCandidateFromCheckpoint) {
                // A death before the shifted input means the restored path did
                // not match the reference. Retry from the selected spawn.
                auto& checkpoint = g_windowCheckpoints[g_windowChosenCheckpoint];
                checkpoint.valid = false;
                ++g_windowCheckpointFailures;
                g_windowHasChosenCheckpoint = false;
                resetWindowReplayToSpawn(layer);
                g_windowCandidateFromCheckpoint = false;
                g_windowCandidateFallbackUsed = true;
                g_windowCandidateReachedShift = false;
                g_playingReplay = true;
                return;
            }
            if (!g_windowCandidateReachedShift && g_windowCandidateFallbackUsed) {
                abortFrameWindowAnalysis(
                    layer,
                    "The replay diverged before the tested input, even when replayed from the selected StartPos. This level is not deterministic enough for a trustworthy scan."
                );
                return;
            }
            finishFrameWindowCandidate(layer, false);
            return;
        }

        const bool compareReferenceFrame =
            frameNow < static_cast<double>(g_windowShiftedFrame) ||
            (g_windowSearchSide == 0 &&
             frameNow <= static_cast<double>(g_windowShiftedFrame));
        if (onWholeFrame && compareReferenceFrame &&
            roundedFrame < g_windowReferenceSamples.size()) {
            auto const& reference = g_windowReferenceSamples[static_cast<size_t>(roundedFrame)];
            auto current = captureWindowSample(layer);
            if (reference.valid && !windowSamplesMatch(reference, current)) {
                if (g_windowCandidateFromCheckpoint) {
                    auto& checkpoint = g_windowCheckpoints[g_windowChosenCheckpoint];
                    checkpoint.valid = false;
                    ++g_windowCheckpointFailures;
                    g_windowHasChosenCheckpoint = false;
                    resetWindowReplayToSpawn(layer);
                    g_windowCandidateFromCheckpoint = false;
                    g_windowCandidateFallbackUsed = true;
                    g_windowCandidateReachedShift = false;
                    g_playingReplay = true;
                    return;
                }
                abortFrameWindowAnalysis(
                    layer,
                    "The replay did not match the reference before the tested input. The level likely has random or stateful triggers; the scan was stopped instead of reporting misleading frame counts."
                );
                return;
            }
        }

        if (frameNow >= static_cast<double>(g_windowCandidateEndFrame)) {
            finishFrameWindowCandidate(layer, g_windowCandidateReachedShift);
        }
    }

    void cancelFrameWindowAnalysis() {
        if (!g_analyzingWindows) return;
        auto layer = g_activePlayLayer;
        g_analyzingWindows = false;
        g_windowReferencePass = false;
        g_windowRestartPending = false;
        g_playingReplay = false;
        g_windowScanPhase = WindowScanPhase::Idle;
        releaseHeldButtons(layer);
        clearWindowCheckpoints(layer);
        if (layer) {
            g_startingReplay = true;
            layer->resetLevel();
            g_startingReplay = false;
        }
        g_replayStatus = "WINDOW ANALYSIS CANCELLED";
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
        if (g_activePlayLayer->m_isPracticeMode) {
            showAlert(
                "Frame Window Counter",
                "Switch to normal mode before running the frame-window analysis. The analyzer uses temporary game checkpoints internally."
            );
            return;
        }
        if (std::abs(g_replay.framerate - 240.0) > 0.01) {
            showAlert(
                "Frame Window Counter",
                fmt::format(
                    "This analyzer currently requires a 240 TPS replay. The selected file is {:.2f} TPS.",
                    g_replay.framerate
                )
            );
            return;
        }

        auto layer = g_activePlayLayer;
        stopReplayPlayback();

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
        const bool fullLevelTimeline = hasSelectedStartPos && !replayUsesLocalTimeline;

        g_windowInputs.clear();
        g_windowInitialHeld = {};
        g_windowSkippedBeforeStartPos = 0;
        const bool twoPlayerLevel =
            layer->m_levelSettings && layer->m_levelSettings->m_twoPlayerMode;

        for (auto const& input : g_replay.inputs) {
            if (fullLevelTimeline && input.frame < selectedStartOffset) {
                ++g_windowSkippedBeforeStartPos;
                const size_t player = input.player2 && twoPlayerLevel ? 1 : 0;
                const int button = std::clamp<int>(input.button, 1, 3);
                g_windowInitialHeld[player][button] = input.down;
                continue;
            }

            auto local = input;
            if (fullLevelTimeline) local.frame -= selectedStartOffset;
            if (!twoPlayerLevel) local.player2 = false;
            g_windowInputs.push_back(local);
        }
        std::stable_sort(g_windowInputs.begin(), g_windowInputs.end(),
            [](auto const& a, auto const& b) { return a.frame < b.frame; });

        if (g_windowInputs.empty()) {
            showAlert(
                "Frame Window Counter",
                "There are no macro inputs at or after the selected StartPos."
            );
            return;
        }

        const uint64_t localDuration = fullLevelTimeline
            ? (replayDurationFrames > selectedStartOffset
                ? replayDurationFrames - selectedStartOffset
                : 0)
            : replayDurationFrames;
        g_windowReferenceEndFrame = std::max(
            localDuration, g_windowInputs.back().frame
        ) + static_cast<uint64_t>(configuredWindowValidationFrames()) +
            FRAME_WINDOW_VALIDATION_TAIL + FRAME_WINDOW_FINAL_TAIL;

        g_windowTargets.clear();
        g_windowTargets.reserve(g_windowInputs.size());
        const bool countReleases = Mod::get()->getSettingValue<bool>("window-include-releases");
        for (size_t i = 0; i < g_windowInputs.size(); ++i) {
            if (!countReleases && !g_windowInputs[i].down) continue;
            g_windowTargets.push_back(i);
        }
        if (g_windowTargets.empty()) {
            showAlert("Frame Window Counter", "There are no inputs selected for counting. Enable release counting or use a macro with press events.");
            return;
        }

        // Practice mode builds the game's dynamic-object save lists. The scan
        // then runs in normal mode while retaining access to checkpoint saves.
        const bool fastRestore = configuredFastWindowRestore();
        if (fastRestore && layer->m_dynamicSaveObjects.empty() &&
            layer->m_activeSaveObjects1.empty() &&
            layer->m_activeSaveObjects2.empty()) {
            g_startingReplay = true;
            layer->togglePracticeMode(true);
            g_startingReplay = false;
        }
        layer->m_isPracticeMode = false;

        clearWindowCheckpoints(layer);
        g_windowReferenceSamples.clear();
        g_windowReferenceCompleted = false;
        g_windowReferenceCompletionFrame = 0;
        g_windowResults.clear();
        g_windowTargetCursor = 0;
        g_windowCheckpointFailures = 0;
        g_windowFailureReason.clear();
        g_windowHasChosenCheckpoint = false;
        g_windowRestartPending = false;
        g_windowCandidateOffset = 0;
        g_windowSearchSide = 0;
        g_windowReferencePass = true;
        g_windowCandidateFallbackUsed = false;
        g_analyzingWindows = true;
        g_windowScanPhase = WindowScanPhase::Reference;

        beginFrameWindowReferencePass(layer);
    }

    void processReplayFrame(PlayLayer* layer) {
        if (!g_playingReplay || !layer) return;

        if (g_finishPending) {
            releaseHeldButtons(layer);
            g_finishPending = false;
            g_playingReplay = false;
            g_replayStatus = "PLAYBACK COMPLETE";
            return;
        }

        if (!g_analyzingWindows &&
            (!layer->m_player1 || layer->m_player1->m_isDead ||
             layer->m_levelEndAnimationStarted)) {
            stopReplayPlayback();
            return;
        }

        // Input injection uses the already-tested pre-processCommands hook.
        // During analysis the exact same 240 TPS schedule is replayed by the
        // fixed-tick batch driver below.
        const double replayFrameNow = windowReplayFrameNow(layer);
        if (g_analyzingWindows) {
            g_windowCurrentFrameFloat = replayFrameNow;
            g_windowLastProcessedFrame = static_cast<uint64_t>(
                std::max<long long>(0, std::llround(replayFrameNow))
            );
        }

        while (g_replayIndex < g_playbackInputs.size()) {
            const size_t currentPlaybackIndex = g_replayIndex;
            auto const& event = g_playbackInputs[g_replayIndex];
            if (static_cast<double>(event.frame) > replayFrameNow) break;

            const bool twoPlayerLevel =
                layer->m_levelSettings && layer->m_levelSettings->m_twoPlayerMode;
            const bool isPlayer2 = event.player2 && twoPlayerLevel;
            const size_t player = isPlayer2 ? 1 : 0;
            const int button = std::clamp<int>(event.button, 1, 3);

            g_injectingReplayInput = true;
            layer->handleButton(event.down, button, !isPlayer2);
            g_injectingReplayInput = false;
            if (g_analyzingWindows && g_windowScanPhase == WindowScanPhase::Candidate &&
                currentPlaybackIndex == g_windowCandidatePlaybackIndex) {
                g_windowCandidateReachedShift = true;
            }

            g_heldButtons[player][button] = event.down;
            ++g_replayIndex;
        }

        if (g_analyzingWindows) return;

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

    void updateVisibility(float dt) {
        if (g_windowBatchTick &&
            Mod::get()->getSettingValue<bool>("window-fast-scan")) {
            return;
        }
        PlayLayer::updateVisibility(dt);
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
                if (g_analyzingWindows) {
                    abortFrameWindowAnalysis(this, "The level was reset externally during analysis. The scan was cancelled.");
                } else {
                    stopReplayPlayback();
                }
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
            g_analyzingWindows ? "CANCEL" : "ANALYZE",
            "goldFont.fnt",
            g_analyzingWindows ? "GJ_button_06.png" : "GJ_button_01.png",
            0.48f
        );
        auto statsSprite = ButtonSprite::create("RESULTS", "goldFont.fnt", "GJ_button_01.png", 0.50f);
        auto settingsSprite = ButtonSprite::create("SETTINGS", "goldFont.fnt", "GJ_button_01.png", 0.46f);

        if (importSprite) importSprite->setScale(0.46f);
        if (playSprite) playSprite->setScale(0.46f);
        if (windowsSprite) windowsSprite->setScale(0.46f);
        if (statsSprite) statsSprite->setScale(0.46f);
        if (settingsSprite) settingsSprite->setScale(0.46f);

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
            statsSprite, [](CCMenuItemSpriteExtra*) {
                if (!g_windowResults.empty()) showFrameWindowResults();
                else showReplayStats();
            }
        ) : nullptr;
        auto settingsItem = settingsSprite ? CCMenuItemExt::createSpriteExtra(
            settingsSprite, [](CCMenuItemSpriteExtra*) {
                geode::openSettingsPopup(Mod::get(), true);
            }
        ) : nullptr;

        if (importItem) {
            importItem->setPosition({-190.f, 0.f});
            menu->addChild(importItem);
        }
        if (playItem) {
            playItem->setPosition({-95.f, 0.f});
            menu->addChild(playItem);
        }
        if (windowsItem) {
            windowsItem->setPosition({0.f, 0.f});
            menu->addChild(windowsItem);
        }
        if (statsItem) {
            statsItem->setPosition({95.f, 0.f});
            menu->addChild(statsItem);
        }
        if (settingsItem) {
            settingsItem->setPosition({190.f, 0.f});
            menu->addChild(settingsItem);
        }

        this->addChild(menu, 1002);
    }
};

class $modify(FrameHUDBaseLayer, GJBaseGameLayer) {
    // During analysis, drive the original game simulation with exact fixed
    // 240 TPS updates. This is not a global scheduler speedhack: every extra
    // tick is a real game update with its own physics and command processing.
    void update(float dt) {
        auto layer = g_activePlayLayer;
        if (layer && static_cast<GJBaseGameLayer*>(layer) == this &&
            g_analyzingWindows && !layer->m_isPaused && !g_windowBatchTick) {
            // Run only the number of 240 TPS physics steps represented by this
            // rendered frame's elapsed time. The old CPU-time budget could run
            // hundreds of simulation frames between draws on a fast computer.
            constexpr double stepSeconds = 1.0 / 240.0;
            const double elapsedSeconds = std::clamp(static_cast<double>(dt), 0.0, 0.1);
            g_windowScanAccumulator = std::min(
                g_windowScanAccumulator + elapsedSeconds, 0.25
            );
            const auto maxStepsSetting =
                Mod::get()->getSettingValue<int64_t>("window-scan-steps-per-frame");
            const int maxSteps = static_cast<int>(
                std::clamp<int64_t>(maxStepsSetting, 1, 16)
            );

            int steps = 0;
            while (g_windowScanAccumulator + 1e-9 >= stepSeconds && steps < maxSteps) {
                g_windowBatchTick = true;
                GJBaseGameLayer::update(static_cast<float>(stepSeconds));
                g_windowBatchTick = false;
                g_windowScanAccumulator = std::max(
                    0.0, g_windowScanAccumulator - stepSeconds
                );

                afterWindowTick(layer);
                if (g_windowRestartPending) {
                    advanceFrameWindowAnalysis(layer);
                }

                ++steps;
                if (!g_analyzingWindows || layer->m_isPaused) break;
            }
            return;
        }

        GJBaseGameLayer::update(dt);
    }

    // The scan's fixed-step driver asks for exactly one 240 TPS physics step
    // per call, regardless of the rendered frame rate.
    double getModifiedDelta(float dt) {
        const double original = GJBaseGameLayer::getModifiedDelta(dt);
        if (g_windowBatchTick) return 1.0 / 240.0;
        return original;
    }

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
        // Ignore physical inputs while the analyzer is driving the level.
        // Macro inputs are explicitly marked and still pass through.
        auto activeLayer = g_activePlayLayer;
        if (g_analyzingWindows && !g_injectingReplayInput && activeLayer &&
            static_cast<GJBaseGameLayer*>(activeLayer) == this) {
            return;
        }

        // Always let Geometry Dash process normal and injected replay inputs.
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
