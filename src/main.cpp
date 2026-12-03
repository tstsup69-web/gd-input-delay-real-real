#include <Geode/Geode.hpp>
#include <Geode/loader/GameEvent.hpp>
#include <Geode/loader/SettingV3.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/ui/GeodeUI.hpp>

#include <algorithm>
#include <cstdint>

using namespace geode::prelude;

namespace {

constexpr int64_t kMinFrames = 0;
constexpr int64_t kMaxFrames = 60;

struct AssistConfig {
    bool enabled = true;
    int64_t forgivenessFrames = 12;
    bool smartBuffer = true;
    bool coyoteGrace = true;
};

AssistConfig g_config;

struct PlayerAssistState {
    // Early-click & early-release buffer
    bool hasBufferedJump = false;
    bool orbOnlyBuffer = false;
    bool releasedEarly = false;
    int bufferedButton = 1;
    uint64_t pressHalfTick = 0;
    uint64_t savedHoldHalfTicks = 2;
    uint64_t bufferExpiresAtHalfTick = 0;

    // Pending auto-release for a synthetic jump fired after an early release
    bool hasPendingAutoRelease = false;
    uint64_t autoReleaseAtHalfTick = 0;

    // Coyote-time tracking (late clicks right after sliding off a ledge)
    bool wasOnGround = false;
    bool jumpedSinceGround = false;
    uint64_t lastGroundedHalfTick = 0;
};

void refreshConfigFromSettings() {
    auto* mod = Mod::get();
    g_config.enabled = mod->getSettingValue<bool>("enabled");
    g_config.forgivenessFrames = std::clamp<int64_t>(
        mod->getSettingValue<int64_t>("forgiveness-frames"),
        kMinFrames,
        kMaxFrames
    );
    g_config.smartBuffer = mod->getSettingValue<bool>("smart-buffer");
    g_config.coyoteGrace = mod->getSettingValue<bool>("coyote-grace");
}

void adjustFramesBy(int64_t delta) {
    auto* mod = Mod::get();
    const int64_t current = mod->getSettingValue<int64_t>("forgiveness-frames");
    const int64_t next = std::clamp<int64_t>(current + delta, kMinFrames, kMaxFrames);
    if (next != current) {
        mod->setSettingValue<int64_t>("forgiveness-frames", next);
    }
}

bool isTouchingAnyOrb(PlayerObject* player) {
    return player && player->m_touchingRings && player->m_touchingRings->count() > 0;
}

bool isGroundBasedMode(PlayerObject* player) {
    if (!player) return false;
    // Cube, Robot, Ball, and Spider jump/flip on ground or orb contact.
    // Ship, UFO (Bird), Wave (Dart), and Swing respond directly in mid-air.
    return !player->m_isShip && !player->m_isBird && !player->m_isDart && !player->m_isSwing;
}

} // namespace

class $modify(TimingAssistBaseLayer, GJBaseGameLayer) {
    struct Fields {
        uint64_t m_halfTicks = 0;
        PlayerAssistState m_p1;
        PlayerAssistState m_p2;
        bool m_internalInput = false;
    };

    PlayerAssistState& stateFor(bool isPlayer1) {
        return isPlayer1 ? m_fields->m_p1 : m_fields->m_p2;
    }

    PlayerObject* playerFor(bool isPlayer1) {
        return isPlayer1 ? m_player1 : m_player2;
    }

    void resetAssistState() {
        auto* f = m_fields.self();
        f->m_halfTicks = 0;
        f->m_p1 = PlayerAssistState{};
        f->m_p2 = PlayerAssistState{};
        f->m_internalInput = false;
    }

    void handleButton(bool down, int button, bool isPlayer1) {
        auto* f = m_fields.self();

        if (f->m_internalInput || !g_config.enabled || g_config.forgivenessFrames <= 0) {
            GJBaseGameLayer::handleButton(down, button, isPlayer1);
            return;
        }

        if (!typeinfo_cast<PlayLayer*>(this)) {
            GJBaseGameLayer::handleButton(down, button, isPlayer1);
            return;
        }

        PlayerObject* player = this->playerFor(isPlayer1);
        auto& st = this->stateFor(isPlayer1);

        if (button == 1 && player && !player->m_isDead) {
            const uint64_t windowHalfTicks = static_cast<uint64_t>(g_config.forgivenessFrames) * 2ULL;

            if (down) {
                // Cancel any leftover auto-release from a previous tap.
                st.hasPendingAutoRelease = false;

                const bool onGround = player->m_isOnGround;
                const bool touchingOrb = isTouchingAnyOrb(player);
                const bool groundMode = isGroundBasedMode(player);

                // Coyote Time: clicked slightly late right after sliding off a platform edge.
                if (g_config.coyoteGrace && groundMode && !onGround && !touchingOrb && !st.jumpedSinceGround) {
                    if (f->m_halfTicks <= st.lastGroundedHalfTick + windowHalfTicks) {
                        player->m_isOnGround = true;
                        st.jumpedSinceGround = true;
                        st.hasBufferedJump = false;
                        st.releasedEarly = false;
                        GJBaseGameLayer::handleButton(true, button, isPlayer1);
                        return;
                    }
                }

                // Smart Early-Click Buffer: clicked before touching ground or an orb.
                if (g_config.smartBuffer && !touchingOrb && (!groundMode || !onGround)) {
                    st.hasBufferedJump = true;
                    st.orbOnlyBuffer = !groundMode;
                    st.releasedEarly = false;
                    st.bufferedButton = button;
                    st.pressHalfTick = f->m_halfTicks;
                    st.savedHoldHalfTicks = 2ULL;
                    st.bufferExpiresAtHalfTick = f->m_halfTicks + windowHalfTicks;
                } else {
                    st.hasBufferedJump = false;
                    st.releasedEarly = false;
                    st.jumpedSinceGround = true;
                }
            } else {
                // Player let go early while a buffered jump is waiting:
                // keep the buffered jump alive and remember how long they held the click!
                if (st.hasBufferedJump && f->m_halfTicks <= st.bufferExpiresAtHalfTick) {
                    st.releasedEarly = true;
                    const uint64_t held = (f->m_halfTicks > st.pressHalfTick)
                        ? (f->m_halfTicks - st.pressHalfTick)
                        : 2ULL;
                    st.savedHoldHalfTicks = std::max<uint64_t>(2ULL, held);
                }
            }
        }

        // Forward real input immediately (zero artificial delay, zero noclip).
        GJBaseGameLayer::handleButton(down, button, isPlayer1);
    }

    void updatePlayerAssist(bool isPlayer1) {
        auto* f = m_fields.self();
        PlayerObject* player = this->playerFor(isPlayer1);
        if (!player || player->m_isDead) return;

        auto& st = this->stateFor(isPlayer1);

        // Track ground contact for coyote time.
        if (player->m_isOnGround) {
            st.lastGroundedHalfTick = f->m_halfTicks;
            if (!st.wasOnGround) {
                st.jumpedSinceGround = false;
            }
        }
        st.wasOnGround = player->m_isOnGround;

        // Release synthetic jump once its preserved hold duration finishes.
        if (st.hasPendingAutoRelease && f->m_halfTicks >= st.autoReleaseAtHalfTick) {
            st.hasPendingAutoRelease = false;
            f->m_internalInput = true;
            GJBaseGameLayer::handleButton(false, st.bufferedButton, isPlayer1);
            f->m_internalInput = false;
        }

        // Fire buffered early click on the exact 240 FPS frame the player lands or enters an orb.
        if (st.hasBufferedJump) {
            if (f->m_halfTicks > st.bufferExpiresAtHalfTick) {
                st.hasBufferedJump = false;
                st.releasedEarly = false;
            } else {
                const bool touchingOrb = isTouchingAnyOrb(player);
                const bool canTrigger = st.orbOnlyBuffer
                    ? touchingOrb
                    : (player->m_isOnGround || touchingOrb);

                if (canTrigger) {
                    const bool shouldAutoRelease = st.releasedEarly;
                    const uint64_t holdDuration = st.savedHoldHalfTicks;
                    const int btn = st.bufferedButton;

                    st.hasBufferedJump = false;
                    st.releasedEarly = false;
                    st.jumpedSinceGround = true;

                    f->m_internalInput = true;
                    GJBaseGameLayer::handleButton(true, btn, isPlayer1);
                    f->m_internalInput = false;

                    if (shouldAutoRelease) {
                        st.hasPendingAutoRelease = true;
                        st.autoReleaseAtHalfTick = f->m_halfTicks + holdDuration;
                    }
                }
            }
        }
    }

    void processCommands(float dt, bool isHalfTick, bool isLastTick) {
        auto* f = m_fields.self();

        if (dt > 0.f) {
            f->m_halfTicks += isHalfTick ? 1ULL : 2ULL;
        }

        if (g_config.enabled && g_config.forgivenessFrames > 0 && typeinfo_cast<PlayLayer*>(this)) {
            this->updatePlayerAssist(true);
            if (m_player2) {
                this->updatePlayerAssist(false);
            }
        }

        GJBaseGameLayer::processCommands(dt, isHalfTick, isLastTick);
    }

    void resetLevelVariables() {
        this->resetAssistState();
        GJBaseGameLayer::resetLevelVariables();
    }
};

class $modify(TimingAssistPlayLayer, PlayLayer) {
    void resetLevel() {
        if (auto* base = static_cast<TimingAssistBaseLayer*>(static_cast<GJBaseGameLayer*>(this))) {
            base->resetAssistState();
        }
        PlayLayer::resetLevel();
    }
};

$on_mod(Loaded) {
    refreshConfigFromSettings();

    listenForSettingChanges<bool>("enabled", [](bool value) {
        g_config.enabled = value;
    });

    listenForSettingChanges<int64_t>("forgiveness-frames", [](int64_t value) {
        g_config.forgivenessFrames = std::clamp<int64_t>(value, kMinFrames, kMaxFrames);
    });

    listenForSettingChanges<bool>("smart-buffer", [](bool value) {
        g_config.smartBuffer = value;
    });

    listenForSettingChanges<bool>("coyote-grace", [](bool value) {
        g_config.coyoteGrace = value;
    });
}

$on_game(Loaded) {
    listenForKeybindSettingPresses("keybind-open-menu", [](Keybind const&, bool down, bool repeat, double) {
        if (down && !repeat) {
            geode::openSettingsPopup(Mod::get());
        }
    });

    listenForKeybindSettingPresses("keybind-toggle", [](Keybind const&, bool down, bool repeat, double) {
        if (down && !repeat) {
            auto* mod = Mod::get();
            mod->setSettingValue<bool>("enabled", !mod->getSettingValue<bool>("enabled"));
        }
    });

    listenForKeybindSettingPresses("keybind-increase", [](Keybind const&, bool down, bool repeat, double) {
        if (down && !repeat) {
            adjustFramesBy(1);
        }
    });

    listenForKeybindSettingPresses("keybind-decrease", [](Keybind const&, bool down, bool repeat, double) {
        if (down && !repeat) {
            adjustFramesBy(-1);
        }
    });
}
