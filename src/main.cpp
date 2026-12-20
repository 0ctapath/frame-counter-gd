#include <Geode/Geode.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>

#include <algorithm>
#include <string>

using namespace geode::prelude;

namespace {
    // Do not use PlayLayer::get() here. On some 2.2091 Windows builds, the
    // GameManager play-layer binding can be unsafe. We retain the layer that
    // entered setupHasCompleted and clear it when that layer quits/dies.
    PlayLayer* g_activePlayLayer = nullptr;

    struct SessionStats {
        int clicks = 0;
        int lastClickFrame = -1;
        int lastGap = -1;
    } g_stats;

    int configuredTPS() {
        auto value = Mod::get()->getSettingValue<int64_t>("ticks-per-second");
        return static_cast<int>(std::clamp<int64_t>(value, 1, 1000));
    }

    int frameAt(GJBaseGameLayer* layer) {
        if (!layer) return 1;
        // Same frame-number convention used by macro/frame-window tooling:
        // frame = int(levelTime * TPS) + 1.
        return static_cast<int>(layer->m_gameState.m_levelTime * configuredTPS()) + 1;
    }

    std::string gapText() {
        if (g_stats.lastGap < 0) return "--";
        return std::to_string(g_stats.lastGap) + "F";
    }
}

class $modify(FrameHUDPlayLayer, PlayLayer) {
    struct Fields {
        CCLabelBMFont* hud = nullptr;
        PlayLayer* owner = nullptr;

        ~Fields() {
            if (owner && g_activePlayLayer == owner) {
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

        if (!Mod::get()->getSettingValue<bool>("show-hud")) {
            return;
        }

        auto label = CCLabelBMFont::create("FRAME 1\nCLICKS 0   LAST GAP --", "bigFont.fnt");
        if (!label) {
            log::warn("FrameHUD: could not create HUD label");
            return;
        }

        label->setScale(0.35f);
        label->setAnchorPoint({ 0.f, 1.f });
        auto winSize = CCDirector::sharedDirector()->getWinSize();
        label->setPosition({ 8.f, winSize.height - 8.f });
        label->setZOrder(1000);
        label->setID("framehud-live-overlay");

        if (m_uiLayer) {
            m_uiLayer->addChild(label);
        } else {
            this->addChild(label, 1000);
        }

        m_fields->hud = label;
    }

    void postUpdate(float dt) {
        PlayLayer::postUpdate(dt);

        if (g_activePlayLayer != this) return;
        auto hud = m_fields->hud;
        if (!hud) return;

        const int frame = frameAt(this);
        const auto text = fmt::format(
            "FRAME {:06d}\nCLICKS {}   LAST GAP {}",
            frame,
            g_stats.clicks,
            gapText()
        );
        hud->setString(text.c_str());
    }

    void resetLevel() {
        if (g_activePlayLayer == this) {
            g_stats = {};
        }
        PlayLayer::resetLevel();
    }

    void onQuit() {
        if (g_activePlayLayer == this) {
            g_activePlayLayer = nullptr;
            g_stats = {};
        }
        PlayLayer::onQuit();
    }
};

class $modify(FrameHUDBaseLayer, GJBaseGameLayer) {
    void handleButton(bool down, int button, bool isPlayer1) {
        // Let Geometry Dash process the input first, then sample the game time.
        GJBaseGameLayer::handleButton(down, button, isPlayer1);

        auto playLayer = g_activePlayLayer;
        if (!playLayer) return;
        if (static_cast<GJBaseGameLayer*>(playLayer) != this) return;
        if (!down) return; // count press edges, not releases
        if (!m_player1 || m_player1->m_isDead || m_levelEndAnimationStarted) return;

        const int frame = frameAt(this);
        if (g_stats.lastClickFrame >= 0) {
            g_stats.lastGap = std::max(0, frame - g_stats.lastClickFrame);
        }
        g_stats.lastClickFrame = frame;
        ++g_stats.clicks;
    }
};
