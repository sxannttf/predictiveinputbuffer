#include <Geode/Geode.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/PlayerObject.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/LevelEditorLayer.hpp>
#include <Geode/modify/GameObject.hpp>
#include <Geode/modify/EffectGameObject.hpp>
#include <Geode/modify/HardStreak.hpp>
#ifdef GEODE_IS_WINDOWS
#include <Windows.h>
#endif
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

#include "planner.hpp"

using namespace geode::prelude;

// ============================================================================
//  CONFIG (cached from mod settings; refreshed by listenForSettingChanges)
// ============================================================================

namespace {
constexpr auto DebugLabelID = "ai.predictivebuffer/debug-log";

enum class ApMode { Off = 0, Rescue = 1, Full = 2 };

struct Config {
    ApMode apMode = ApMode::Off;
    int apHorizon = 48;        // ticks of lookahead for the planner
    int apReplan = 2;          // ticks between replans
    int apBudgetUs = 2000;     // wall-clock budget per planner search (microseconds)
    int apRescueHorizon = 12;  // Rescue mode: ticks your own input must survive
    int spamInterval = 8;      // Wave spam guard: max ticks between "rapid" inputs
    int spamStreak = 3;        // Wave spam guard: rapid inputs in a row to bypass the buffer
    bool blockSubmit = true;   // don't submit completions of assisted attempts
    bool smartLookahead = true; // buffer: only delay when it turns a hopeless input into one with a way out
    bool deadEndCheck = false;  // autopilot (experimental): reject plans that end in a dead end
    int apSwitches = 6;        // toggles allowed per autopilot plan
    int deepSwitches = 10;     // toggles allowed in the continuation search
    int deepPct = 75;          // continuation must survive this % of the window (narrow bands need many toggles)
};
Config s_cfg;

int clampInt(int64_t v, int lo, int hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return static_cast<int>(v);
}

ApMode parseApMode(std::string const& v) {
    if (v == "Rescue") return ApMode::Rescue;
    if (v == "Full") return ApMode::Full;
    return ApMode::Off;
}

char const* apModeName(ApMode m) {
    switch (m) {
        case ApMode::Rescue: return "Rescue";
        case ApMode::Full: return "Full";
        default: return "Off";
    }
}

void refreshConfig() {
    auto mod = Mod::get();
    s_cfg.apMode = parseApMode(mod->getSettingValue<std::string>("autopilot-mode"));
    s_cfg.apHorizon = clampInt(mod->getSettingValue<int64_t>("autopilot-horizon"), 16, 120);
    s_cfg.apReplan = clampInt(mod->getSettingValue<int64_t>("autopilot-replan"), 1, 30);
    s_cfg.apBudgetUs = clampInt(mod->getSettingValue<int64_t>("autopilot-budget-us"), 200, 8000);
    s_cfg.apRescueHorizon = clampInt(mod->getSettingValue<int64_t>("autopilot-rescue-horizon"), 4, 40);
    s_cfg.spamInterval = clampInt(mod->getSettingValue<int64_t>("spam-interval"), 1, 30);
    s_cfg.spamStreak = clampInt(mod->getSettingValue<int64_t>("spam-streak"), 2, 10);
    s_cfg.blockSubmit = mod->getSettingValue<bool>("block-submit");
    s_cfg.smartLookahead = mod->getSettingValue<bool>("smart-lookahead");
    s_cfg.deadEndCheck = mod->getSettingValue<bool>("autopilot-deadend-check");
}

// ---- SDK-tolerant helpers -------------------------------------------------
// These touch members whose exact names can differ between Geode SDK versions.
// If a member does not exist, the helper compiles to a safe fallback instead of
// breaking the build.

template <class L>
bool levelIsPlatformer(L* layer) {
    if (!layer) return false;
    if constexpr (requires { layer->m_level->isPlatformer(); }) {
        if (layer->m_level && layer->m_level->isPlatformer()) return true;
    }
    if constexpr (requires { layer->m_levelSettings->m_platformerMode; }) {
        if (layer->m_levelSettings && layer->m_levelSettings->m_platformerMode) return true;
    }
    return false;
}

template <class L>
bool isPracticeMode(L* layer) {
    if constexpr (requires { layer->m_isPracticeMode; }) {
        return layer && layer->m_isPracticeMode;
    } else {
        (void)layer;
        return false;
    }
}

// Forces PlayLayer's test-mode flag while the level-complete code runs, which
// is what stops the completion from being saved/submitted. Returns false if the
// member doesn't exist in this SDK version.
template <class L>
bool setTestMode(L* layer, bool value, bool* previous) {
    if constexpr (requires { layer->m_isTestMode = value; }) {
        if (previous) *previous = layer->m_isTestMode;
        layer->m_isTestMode = value;
        return true;
    } else {
        (void)layer; (void)value; (void)previous;
        return false;
    }
}

int64_t usSince(std::chrono::steady_clock::time_point t) {
    return std::chrono::duration_cast<std::chrono::microseconds>(
               std::chrono::steady_clock::now() - t).count();
}

// Orbs, pads and portals change the player's state, and the simulation does not
// reproduce them. When one shows up near a simulated path the prediction cannot
// be trusted. Enumerator names differ between SDK versions, so each one is
// checked with `requires`: a missing name is simply skipped (never a build error).
template <class E>
bool isSpecialObjectType(E t) {
    bool r = false;
#define IPB_SPECIAL(name) if constexpr (requires { E::name; }) { if (t == E::name) r = true; }
    IPB_SPECIAL(YellowJumpPad) IPB_SPECIAL(PinkJumpPad) IPB_SPECIAL(GravityPad)
    IPB_SPECIAL(RedJumpPad) IPB_SPECIAL(SpiderPad) IPB_SPECIAL(DropPad)
    IPB_SPECIAL(YellowJumpRing) IPB_SPECIAL(PinkJumpRing) IPB_SPECIAL(GravityRing)
    IPB_SPECIAL(RedJumpRing) IPB_SPECIAL(GreenRing) IPB_SPECIAL(DashRing)
    IPB_SPECIAL(GravityDashRing) IPB_SPECIAL(CustomRing) IPB_SPECIAL(DropRing)
    IPB_SPECIAL(SpiderRing) IPB_SPECIAL(TeleportOrb)
    IPB_SPECIAL(CubePortal) IPB_SPECIAL(ShipPortal) IPB_SPECIAL(BallPortal)
    IPB_SPECIAL(UfoPortal) IPB_SPECIAL(WavePortal) IPB_SPECIAL(RobotPortal)
    IPB_SPECIAL(SpiderPortal) IPB_SPECIAL(SwingPortal) IPB_SPECIAL(GravityPortal)
    IPB_SPECIAL(NormalGravityPortal) IPB_SPECIAL(InverseGravityPortal)
    IPB_SPECIAL(DualPortal) IPB_SPECIAL(SoloPortal) IPB_SPECIAL(MiniPortal)
    IPB_SPECIAL(BigPortal) IPB_SPECIAL(SpeedPortal) IPB_SPECIAL(TeleportPortal)
    IPB_SPECIAL(MirrorPortal) IPB_SPECIAL(Portal)
#undef IPB_SPECIAL
    return r;
}

bool overlayVisible(PlayLayer* layer) {
    if (!layer || !layer->m_uiLayer) return false;
    auto node = layer->m_uiLayer->getChildByID(DebugLabelID);
    return node && node->isVisible();
}

void setOverlayText(PlayLayer* layer, std::string const& message) {
    if (!layer || !layer->m_uiLayer) return;
    auto node = layer->m_uiLayer->getChildByID(DebugLabelID);
    if (node && node->isVisible()) {
        static_cast<CCLabelBMFont*>(node)->setString(message.c_str());
    }
}

void configureDebugOverlay(PlayLayer* layer, bool enabled) {
    if (!layer || !layer->m_uiLayer) return;
    auto ui = layer->m_uiLayer;
    auto existing = ui->getChildByID(DebugLabelID);
    if (existing) {
        existing->setVisible(enabled);
        return;
    }
    if (!enabled) return;

    auto label = CCLabelBMFont::create("Input Buffer Debug\nWaiting for a delayed input...", "bigFont.fnt");
    label->setID(DebugLabelID);
    label->setAnchorPoint({0.f, 1.f});
    auto size = CCDirector::sharedDirector()->getWinSize();
    label->setPosition({12.f, size.height - 44.f});
    label->setScale(0.38f);
    ui->addChild(label, 1000);
}
}  // namespace

// ============================================================================

class TrajectoryBufferSim {
private:
    PlayerObject* m_simPlayer1 = nullptr;
    PlayerObject* m_simPlayer2 = nullptr;

    bool m_simulating = false;
    bool m_firingBuffered = false;
    bool m_simulationDead = false;

    // Tracks actual physical mouse state vs what PlayLayer currently has active
    bool m_physicalHolding = false;
    bool m_gameHolding = false;

    // F6 Cycle State (Starts on Stage 0: 2 ticks Normal / 2 ticks Wave)
    int  m_presetIndex = 0;
    bool m_enabled = true;
    int  m_maxTicksNormal = 2;
    int  m_maxTicksWave = 2;

    // Buffer state
    int  m_waitTicks = -1;          // -1 = inactive, >= 0 = countdown ticks, -2 = queued opposite tick
    bool m_bufferedPush = true;     // true = buffered PRESS, false = buffered RELEASE
    bool m_queuedOpposite = false;  // true if user quickly released/re-pressed during wait
    float m_frameDt = 0.25f;        // GD 240 TPS normalized dt is 0.25f

    // Streak-based Spam Guard state
    int  m_ticksSinceLastInput = 999;
    int  m_rapidInputStreak = 0;

    // Wave autopilot state
    ipb::Plan m_plan;
    bool m_havePlan = false;
    int  m_planAge = 0;
    bool m_apActive = false;       // autopilot drove Wave on the previous tick
    bool m_apOverriding = false;   // Rescue: autopilot currently overrides physical input
    bool m_assisted = false;       // buffer delayed an input or autopilot acted this attempt
    bool m_f6Down = false;
    bool m_f7Down = false;
    bool m_simUntrusted = false;   // an orb/pad/portal showed up inside a simulated path
    PlayerObject* m_snap1 = nullptr;  // end-of-plan snapshots (dead-end check)
    PlayerObject* m_snap2 = nullptr;

    PlayerObject* createTrajectoryPlayer() {
        PlayLayer* pl = PlayLayer::get();
        if (!pl) return nullptr;

        PlayerObject* player = PlayerObject::create(1, 1, pl, pl, true);
        player->retain();
        player->setPosition({0, 105});
        player->setVisible(false);
        pl->m_objectLayer->addChild(player);
        return player;
    }

    void resetCollisionLog(PlayerObject* self) {
        self->m_collisionLogTop->removeAllObjects();
        self->m_collisionLogBottom->removeAllObjects();
        self->m_collisionLogLeft->removeAllObjects();
        self->m_collisionLogRight->removeAllObjects();
    }

    // Matches Show Trajectory's exact attribute + hitbox size synchronization
    void syncSimPlayer(PlayerObject* sim, PlayerObject* real) {
        sim->setVisible(false);
        sim->copyAttributes(real);
        sim->setScale(real->getScale());
        sim->setContentSize(real->getContentSize());
        sim->m_width = real->m_width;
        sim->m_height = real->m_height;
        sim->m_gravityMod = real->m_gravityMod;
        sim->m_isOnGround = real->m_isOnGround;
        sim->m_isUpsideDown = real->m_isUpsideDown;
        sim->m_vehicleSize = real->m_vehicleSize;
        sim->m_playerSpeed = real->m_playerSpeed;
    }

    float getValidDt() const {
        if (m_frameDt > 0.001f && m_frameDt < 2.0f) {
            return m_frameDt;
        }
        return 0.25f;
    }

public:
    void init() {
        PlayLayer* pl = PlayLayer::get();
        if (!pl) return;

        quit();  // release anything left over from a previous PlayLayer
        m_simPlayer1 = createTrajectoryPlayer();
        m_simPlayer2 = createTrajectoryPlayer();
        m_snap1 = createTrajectoryPlayer();
        m_snap2 = createTrajectoryPlayer();
        m_simulating = false;
        m_firingBuffered = false;
        m_assisted = false;
        resetInput();
    }

    void resetInput() {
        m_waitTicks = -1;
        m_bufferedPush = true;
        m_queuedOpposite = false;
        m_physicalHolding = false;
        m_gameHolding = false;
        m_ticksSinceLastInput = 999;
        m_rapidInputStreak = 0;
        m_havePlan = false;
        m_planAge = 0;
        m_apActive = false;
        m_apOverriding = false;
    }

    void clearAssist() { m_assisted = false; }
    void markUntrusted() { m_simUntrusted = true; }
    bool wasAssisted() const { return m_assisted; }

    void quit() {
        if (m_simPlayer1) {
            m_simPlayer1->release();
            m_simPlayer1 = nullptr;
        }
        if (m_simPlayer2) {
            m_simPlayer2->release();
            m_simPlayer2 = nullptr;
        }
        if (m_snap1) {
            m_snap1->release();
            m_snap1 = nullptr;
        }
        if (m_snap2) {
            m_snap2->release();
            m_snap2 = nullptr;
        }
        m_simulating = false;
        m_firingBuffered = false;
        m_waitTicks = -1;
        m_queuedOpposite = false;
        m_rapidInputStreak = 0;
        m_havePlan = false;
        m_apActive = false;
        m_apOverriding = false;
    }

    // Called when the autopilot mode changes (setting or F7).
    void onApModeChanged() {
        m_havePlan = false;
        m_planAge = 0;
        log::info("[InputBuffer] Wave autopilot -> {}", apModeName(s_cfg.apMode));
    }

    // Cycles through the 5 F6 stages:
    // 0: 2 All / 2 Wave -> 1: 4 All / 4 Wave -> 2: 8 All / 8 Wave -> 3: 16 All / 8 Wave -> 4: OFF
    void setPresetFromSetting(std::string const& value) {
        if (value == "4 / 4") setPreset(1);
        else if (value == "8 / 8") setPreset(2);
        else if (value == "16 / 8") setPreset(3);
        else if (value == "16 / 16") setPreset(4);
        else if (value == "32 / 8") setPreset(5);
        else if (value == "32 / 32") setPreset(6);
        else if (value == "Off") setPreset(7);
        else setPreset(0);
    }

    void setPreset(int preset) {
        if (m_presetIndex == preset) return;
        m_presetIndex = preset;

        // Deliver the pending physical state once before changing stages.
        m_waitTicks = -1;
        m_queuedOpposite = false;
        if (auto layer = PlayLayer::get();
            layer && layer->m_player1 && !layer->m_player1->m_isDead &&
            m_gameHolding != m_physicalHolding) {
            m_SimFireButton(layer, m_physicalHolding);
        }

        switch (m_presetIndex) {
            case 0:
                m_enabled = true;
                m_maxTicksNormal = 2;
                m_maxTicksWave = 2;
                log::info("[InputBuffer] Buffer -> STAGE 1: 2 Ticks All | 2 Ticks Wave (0.5f @ 60fps)");
                break;
            case 1:
                m_enabled = true;
                m_maxTicksNormal = 4;
                m_maxTicksWave = 4;
                log::info("[InputBuffer] Buffer -> STAGE 2: 4 Ticks All | 4 Ticks Wave (1.0f @ 60fps)");
                break;
            case 2:
                m_enabled = true;
                m_maxTicksNormal = 8;
                m_maxTicksWave = 8;
                log::info("[InputBuffer] Buffer -> STAGE 3: 8 Ticks All | 8 Ticks Wave (2.0f @ 60fps)");
                break;
            case 3:
                m_enabled = true;
                m_maxTicksNormal = 16;
                m_maxTicksWave = 8;
                log::info("[InputBuffer] Buffer -> STAGE 4: 16 Ticks All | 8 Ticks Wave (4.0f / 2.0f @ 60fps)");
                break;
            case 4:
                m_enabled = true;
                m_maxTicksNormal = 16;
                m_maxTicksWave = 16;
                log::info("[InputBuffer] Buffer -> STAGE 5: 16 Ticks All | 16 Ticks Wave (4.0f @ 60fps)");
                break;
            case 5:
                m_enabled = true;
                m_maxTicksNormal = 32;
                m_maxTicksWave = 8;
                log::info("[InputBuffer] Buffer -> STAGE 6: 32 Ticks All | 8 Ticks Wave (8.0f / 2.0f @ 60fps)");
                break;
            case 6:
                m_enabled = true;
                m_maxTicksNormal = 32;
                m_maxTicksWave = 32;
                log::info("[InputBuffer] Buffer -> STAGE 7: 32 Ticks All | 32 Ticks Wave (8.0f @ 60fps)");
                break;
            case 7:
                m_enabled = false;
                m_maxTicksNormal = 0;
                m_maxTicksWave = 0;
                log::info("[InputBuffer] Buffer -> STAGE 8: OFF (100% Raw Input)");
                break;
        }
    }

    bool isSimulating() const { return m_simulating; }
    bool isFiringBuffered() const { return m_firingBuffered; }

    bool checkSimulationDeath(PlayerObject* player) {
        if (m_simulating && (player == m_simPlayer1 || player == m_simPlayer2)) {
            m_simulationDead = true;
            return true;
        }
        // A kill attempt can be blocked by NoClip. The caller resets input after an actual death.
        return false;
    }

    void setFrameDelta(float dt) {
        PlayLayer* pl = PlayLayer::get();
        if (pl && pl->m_gameState.m_timeWarp > 0.f) {
            m_frameDt = dt / pl->m_gameState.m_timeWarp;
        } else {
            m_frameDt = dt;
        }
    }

    int getSurvivalTicks(PlayLayer* pl, PlayerObject* realP1, PlayerObject* realP2, bool isDual, int delayFrames, bool actionPush, int maxTicks) {
        if (!pl || !m_simPlayer1 || !realP1) return maxTicks;

        m_simulating = true;
        m_simulationDead = false;

        syncSimPlayer(m_simPlayer1, realP1);
        if (isDual && m_simPlayer2 && realP2) {
            syncSimPlayer(m_simPlayer2, realP2);
        }

        // Before delayFrames, maintain the pre-input button state
        if (delayFrames > 0) {
            if (!actionPush) {
                m_simPlayer1->pushButton(PlayerButton::Jump);
                if (isDual && m_simPlayer2) {
                    m_simPlayer2->pushButton(PlayerButton::Jump);
                }
            } else {
                m_simPlayer1->releaseButton(PlayerButton::Jump);
                if (isDual && m_simPlayer2) {
                    m_simPlayer2->releaseButton(PlayerButton::Jump);
                }
            }
        }

        float dt = getValidDt();
        int survived = 0;
        bool isContinuousMode = realP1->m_isDart || realP1->m_isBird || realP1->m_isSwing ||
                                (isDual && realP2 && (realP2->m_isDart || realP2->m_isBird || realP2->m_isSwing));
        int airborneTicks = 0;
        int safeLandedTicks = 0;

        for (int i = 0; i < delayFrames + maxTicks; i++) {
            if (i == delayFrames) {
                if (actionPush) {
                    m_simPlayer1->pushButton(PlayerButton::Jump);
                    if (isDual && m_simPlayer2) {
                        m_simPlayer2->pushButton(PlayerButton::Jump);
                    }
                } else {
                    m_simPlayer1->releaseButton(PlayerButton::Jump);
                    if (isDual && m_simPlayer2) {
                        m_simPlayer2->releaseButton(PlayerButton::Jump);
                    }
                }
            }

            m_simPlayer1->update(dt);
            m_simPlayer1->updateRotation(dt);
            if (isDual && m_simPlayer2) {
                m_simPlayer2->update(dt);
                m_simPlayer2->updateRotation(dt);
            }
            if (m_simulationDead) break;

            resetCollisionLog(m_simPlayer1);
            pl->checkCollisions(m_simPlayer1, dt, false);
            if (m_simulationDead) break;

            if (isDual && m_simPlayer2 && realP2) {
                resetCollisionLog(m_simPlayer2);
                pl->checkCollisions(m_simPlayer2, dt, false);
                if (m_simulationDead) break;
            }

            if (i >= delayFrames) {
                survived++;
                if (!isContinuousMode) {
                    bool p1Grounded = m_simPlayer1->m_isOnGround;
                    bool p2Grounded = (!isDual || !m_simPlayer2) ? true : m_simPlayer2->m_isOnGround;
                    if (!p1Grounded || !p2Grounded) {
                        airborneTicks++;
                        safeLandedTicks = 0;
                    } else if (airborneTicks >= 15) {
                        safeLandedTicks++;
                        if (safeLandedTicks >= 10) {
                            survived = maxTicks;
                            break;
                        }
                    }
                }
            }
        }

        m_simulating = false;
        return survived;
    }

    // ------------------------------------------------------------------------
    //  Wave autopilot
    // ------------------------------------------------------------------------

    // Autopilot only owns Wave. Everything else keeps using the buffer.
    bool apApplicable(PlayLayer* pl) const {
        if (s_cfg.apMode == ApMode::Off || !pl || !m_simPlayer1) return false;
        PlayerObject* p1 = pl->m_player1;
        if (!p1 || p1->m_isDead || !p1->m_isDart) return false;
        if (levelIsPlatformer(pl)) return false;  // simulation assumes constant forward movement
        if (pl->m_gameState.m_isDualMode && pl->m_player2) {
            PlayerObject* p2 = pl->m_player2;
            if (p2->m_isDead || !p2->m_isDart) return false;      // both must be Wave
            if (pl->m_level && pl->m_level->m_twoPlayerMode) return false;  // separate controls
        }
        return true;
    }

    // Simulates one schedule (initial action + toggle ticks) and returns the
    // number of ticks survived, up to `horizon`.
    int rollout(PlayLayer* pl, PlayerObject* realP1, PlayerObject* realP2, bool isDual,
                bool hold0, std::vector<int> const& switches, int horizon) {
        if (!pl || !m_simPlayer1 || !realP1 || horizon <= 0) return horizon;

        m_simulating = true;
        m_simulationDead = false;

        bool const dual2 = isDual && m_simPlayer2 && realP2;
        syncSimPlayer(m_simPlayer1, realP1);
        if (dual2) syncSimPlayer(m_simPlayer2, realP2);

        auto apply = [&](bool hold) {
            if (hold) {
                m_simPlayer1->pushButton(PlayerButton::Jump);
                if (dual2) m_simPlayer2->pushButton(PlayerButton::Jump);
            } else {
                m_simPlayer1->releaseButton(PlayerButton::Jump);
                if (dual2) m_simPlayer2->releaseButton(PlayerButton::Jump);
            }
        };

        float const dt = getValidDt();
        bool hold = hold0;
        apply(hold);
        size_t si = 0;
        int survived = 0;

        for (int i = 0; i < horizon; i++) {
            while (si < switches.size() && switches[si] <= i) {
                hold = !hold;
                apply(hold);
                ++si;
            }

            m_simPlayer1->update(dt);
            m_simPlayer1->updateRotation(dt);
            if (dual2) {
                m_simPlayer2->update(dt);
                m_simPlayer2->updateRotation(dt);
            }
            if (m_simulationDead) break;

            resetCollisionLog(m_simPlayer1);
            pl->checkCollisions(m_simPlayer1, dt, false);
            if (m_simulationDead) break;

            if (dual2) {
                resetCollisionLog(m_simPlayer2);
                pl->checkCollisions(m_simPlayer2, dt, false);
                if (m_simulationDead) break;
            }
            survived++;
        }

        m_simulating = false;
        return survived;
    }

    // Is there a survivable continuation after the schedule that was simulated last?
    // The simulated players still hold that schedule's end state.
    bool continuationExists(PlayLayer* pl, bool isDual, bool h0, std::vector<int> const& sw, int horizon) {
        if (!m_snap1 || !m_simPlayer1) return true;  // cannot check: do not reject
        bool endHold = h0;
        for (int s : sw) {
            if (s <= horizon - 1) endHold = !endHold;
        }
        bool const dual2 = isDual && m_simPlayer2 && m_snap2;
        syncSimPlayer(m_snap1, m_simPlayer1);
        if (dual2) syncSimPlayer(m_snap2, m_simPlayer2);

        ipb::PlanConfig cfg;
        cfg.horizon = s_cfg.apHorizon;
        cfg.budgetUs = s_cfg.apBudgetUs / 2 > 200 ? s_cfg.apBudgetUs / 2 : 200;  // (no std::max: Windows.h macro)
        cfg.maxSwitches = s_cfg.deepSwitches;
        auto roll = [&](bool h, std::vector<int> const& s, int hz) {
            return rollout(pl, m_snap1, dual2 ? m_snap2 : nullptr, isDual, h, s, hz);
        };
        std::vector<ipb::Root> roots{{endHold, {}}, {!endHold, {}}};
        auto plan = ipb::findPlanEx(roll, [](bool, std::vector<int> const&) { return true; }, roots, cfg);
        return hasWayOut(plan, cfg.horizon);
    }

    // A plan counts as "a way out" if it survives the window, or most of it: in narrow
    // bands the toggle cap makes it impossible to reach the very end even when the path is fine.
    static bool hasWayOut(ipb::Plan const& plan, int horizon) {
        return plan.reachedHorizon || plan.survival * 100 >= horizon * s_cfg.deepPct;
    }

    // Search that starts from a fixed initial action and fixed toggles (used by the buffer).
    ipb::Plan planFrom(PlayLayer* pl, PlayerObject* p1, PlayerObject* p2, bool isDual,
                       bool hold0, std::vector<int> prefix, int horizon) {
        ipb::PlanConfig cfg;
        cfg.horizon = horizon;
        cfg.budgetUs = s_cfg.apBudgetUs;
        auto roll = [&](bool h, std::vector<int> const& sw, int hz) {
            return rollout(pl, p1, p2, isDual, h, sw, hz);
        };
        std::vector<ipb::Root> roots{{hold0, std::move(prefix)}};
        return ipb::findPlanEx(roll, [](bool, std::vector<int> const&) { return true; }, roots, cfg);
    }

    void ensurePlan(PlayLayer* pl, PlayerObject* p1, PlayerObject* p2, bool isDual) {
        if (m_havePlan && m_planAge < s_cfg.apReplan) return;

        ipb::PlanConfig cfg;
        cfg.horizon = s_cfg.apHorizon;
        cfg.budgetUs = s_cfg.apBudgetUs;
        cfg.maxSwitches = s_cfg.apSwitches;

        auto roll = [&](bool h0, std::vector<int> const& sw, int horizon) {
            return rollout(pl, p1, p2, isDual, h0, sw, horizon);
        };
        // A plan that survives the window is only accepted if, from where it ends,
        // another window can also be survived (rejects dead ends beyond the horizon).
        auto accept = [&](bool h0, std::vector<int> const& sw) {
            return !s_cfg.deadEndCheck || continuationExists(pl, isDual, h0, sw, cfg.horizon);
        };
        std::vector<ipb::Root> roots{{m_gameHolding, {}}, {!m_gameHolding, {}}};
        m_plan = ipb::findPlanEx(roll, accept, roots, cfg);
        m_planAge = 0;
        m_havePlan = true;

        if (overlayVisible(pl)) {  // only build the string when someone can see it
            auto msg = fmt::format("Wave Autopilot: {}\nPlan: {}/{} ticks, {} switches\n{} rollouts{}{}",
                apModeName(s_cfg.apMode), m_plan.survival, cfg.horizon, m_plan.switches.size(),
                m_plan.rollouts, m_plan.timedOut ? " (time budget hit)" : "",
                m_plan.reachedHorizon ? "" : " | NO SAFE PATH FOUND");
            setOverlayText(pl, msg);
        }
    }

    // Returns true if the autopilot handled this tick (buffer logic is skipped).
    bool runAutopilot(PlayLayer* pl) {
        if (!apApplicable(pl)) {
            if (m_apActive) {
                // Hand control back: make the game match the real mouse state.
                m_apActive = false;
                m_apOverriding = false;
                m_havePlan = false;
                if (m_gameHolding != m_physicalHolding) m_SimFireButton(pl, m_physicalHolding);
            }
            return false;
        }

        PlayerObject* p1 = pl->m_player1;
        bool const isDual = pl->m_gameState.m_isDualMode && pl->m_player2;
        PlayerObject* p2 = isDual ? pl->m_player2 : nullptr;
        m_apActive = true;

        bool desired = m_gameHolding;
        if (s_cfg.apMode == ApMode::Rescue) {
            // Follow the player's own input while it is safe for a short window.
            int const rh = s_cfg.apRescueHorizon;
            std::vector<int> none;
            m_simUntrusted = false;
            int const surv = rollout(pl, p1, p2, isDual, m_physicalHolding, none, rh);
            if (surv >= rh) {
                m_apOverriding = false;
                m_havePlan = false;
                desired = m_physicalHolding;
            } else {
                ensurePlan(pl, p1, p2, isDual);
                if (m_plan.survival > surv && !m_simUntrusted) {
                    m_apOverriding = true;
                    desired = m_plan.actionAt(m_planAge);
                } else {
                    m_apOverriding = false;  // no better option (or orb/pad/portal near): leave it to the player
                    desired = m_physicalHolding;
                }
            }
            if (m_apOverriding && desired != m_physicalHolding) m_assisted = true;
        } else {  // Full
            m_apOverriding = true;
            ensurePlan(pl, p1, p2, isDual);
            desired = m_plan.actionAt(m_planAge);
            m_assisted = true;
        }
        m_planAge++;

        if (desired != m_gameHolding) m_SimFireButton(pl, desired);
        return true;
    }

    void cycleAutopilot() {
        int const next = (static_cast<int>(s_cfg.apMode) + 1) % 3;
        static constexpr char const* names[] = {"Off", "Rescue", "Full"};
        s_cfg.apMode = static_cast<ApMode>(next);
        onApModeChanged();
        Mod::get()->setSettingValue<std::string>("autopilot-mode", names[next]);
    }

    void cycleBuffer() {
        static constexpr char const* presets[] = {"2 / 2", "4 / 4", "8 / 8", "16 / 8", "16 / 16", "32 / 8", "32 / 32", "Off"};
        int const nextPreset = (m_presetIndex + 1) % 8;
        setPreset(nextPreset);
        Mod::get()->setSettingValue<std::string>("buffer-stage", presets[nextPreset]);
    }

    // F6 = buffer stage, F7 = autopilot mode. Only reacts while the game window
    // has focus, and fires once per key press (edge detection on the down state).
    void pollHotkeys() {
#ifdef GEODE_IS_WINDOWS
        bool focused = false;
        if (HWND fg = GetForegroundWindow()) {
            DWORD pid = 0;
            GetWindowThreadProcessId(fg, &pid);
            focused = pid == GetCurrentProcessId();
        }
        bool const f6 = focused && (GetAsyncKeyState(VK_F6) & 0x8000) != 0;
        bool const f7 = focused && (GetAsyncKeyState(VK_F7) & 0x8000) != 0;
        if (f6 && !m_f6Down) cycleBuffer();
        if (f7 && !m_f7Down) cycleAutopilot();
        m_f6Down = f6;
        m_f7Down = f7;
#endif
    }

    // ------------------------------------------------------------------------
    //  Buffer decision
    // ------------------------------------------------------------------------

    // Returns how many ticks to delay this input (0 = let it through untouched).
    // The input is only delayed when that turns a situation with NO way out into
    // one that has one. If nothing helps (impossible structure) or the simulation
    // cannot be trusted (orb/pad/portal near), the input is left alone.
    int decideDelay(PlayLayer* pl, PlayerObject* p1, PlayerObject* p2, bool isDual, bool push,
                    bool isWave, bool isMiniWave, int maxDelay, int& ticksFrame0, std::string& note) {
        int const horizon = isMiniWave ? 50 : (isWave ? 65 : 160);
        m_simUntrusted = false;

        // 1. The input as it is, held until the end of the window.
        ticksFrame0 = getSurvivalTicks(pl, p1, p2, isDual, 0, push, horizon);
        if (ticksFrame0 >= horizon) return 0;

        // 2. The input as it is, but the player keeps playing afterwards. If some
        //    sequence of later inputs survives, the situation is not lost: don't touch it.
        if (s_cfg.smartLookahead) {
            auto plan = planFrom(pl, p1, p2, isDual, push, {}, horizon);
            if (hasWayOut(plan, horizon)) return 0;
        }

        // 3. Delayed input, held until the end of the window (cheap).
        int found = 0;
        auto const scanStart = std::chrono::steady_clock::now();
        constexpr int64_t kScanBudgetUs = 4000;
        for (int d = 1; d <= maxDelay; d++) {
            if (d > 1 && usSince(scanStart) > kScanBudgetUs) break;
            if (getSurvivalTicks(pl, p1, p2, isDual, d, push, horizon) >= horizon) {
                found = d;
                break;
            }
        }

        // 4. Delayed input, with later inputs allowed (coarse set of delays).
        if (!found && s_cfg.smartLookahead) {
            static constexpr int kDelays[] = {1, 2, 3, 4, 6, 8, 12, 16, 24, 32};
            for (int d : kDelays) {
                if (d > maxDelay) break;
                auto plan = planFrom(pl, p1, p2, isDual, !push, {d}, horizon);
                if (hasWayOut(plan, horizon)) {
                    found = d;
                    break;
                }
            }
        }

        if (m_simUntrusted) {
            note = "orb/pad/portal near: input untouched";
            return 0;
        }
        if (!found) {
            note = "no way out found: input untouched";
            return 0;
        }
        return found;
    }

    // ------------------------------------------------------------------------
    //  Input interception (buffer)
    // ------------------------------------------------------------------------

    bool interceptInput(GJBaseGameLayer* layer, bool push, bool isPlayer1) {
        PlayLayer* pl = PlayLayer::get();
        if (!pl) return true;

        bool isDual = pl->m_gameState.m_isDualMode && pl->m_player2 != nullptr;
        bool isTwoPlayerControl = pl->m_level && pl->m_level->m_twoPlayerMode;

        // Keep Player 2 synced with Player 1 in 1-player Dual mode
        if (!isPlayer1) {
            if (isDual && !isTwoPlayerControl) {
                if (m_waitTicks >= 0 || m_waitTicks == -2) return false;
                if (apApplicable(pl) && (s_cfg.apMode == ApMode::Full || m_apOverriding)) return false;
            }
            return true;
        }

        PlayerObject* p1 = layer->m_player1;
        PlayerObject* p2 = isDual ? pl->m_player2 : nullptr;
        if (!p1 || p1->m_isDead || (p2 && p2->m_isDead)) return true;

        m_physicalHolding = push;

        // Wave autopilot owns the input while it is active.
        if (apApplicable(pl)) {
            m_waitTicks = -1;
            m_queuedOpposite = false;
            if (s_cfg.apMode == ApMode::Full || m_apOverriding) return false;  // swallowed
            m_gameHolding = push;  // Rescue, not overriding: zero-latency pass-through
            return true;
        }

        if (!m_enabled) {
            m_gameHolding = push;
            return true;
        }


        // 1. NEVER touch Ship mode (or Dual with Ship)
        if (p1->m_isShip || (isDual && p2 && p2->m_isShip)) {
            m_waitTicks = -1;
            m_queuedOpposite = false;
            m_gameHolding = push;
            return true;
        }

        // 2. If an input is currently waiting in the buffer and the user quickly releases
        // (or re-presses) 1-2 ticks later, queue it for the next tick so fast taps are never eaten
        if (m_waitTicks >= 0) {
            // Inputs that arrive while one is being held back still count for the
            // spam guard. Otherwise a long buffer (16/32 ticks) swallows a whole
            // burst of taps and never steps aside.
            bool const rapid = m_ticksSinceLastInput < s_cfg.spamInterval;
            m_rapidInputStreak = rapid ? m_rapidInputStreak + 1 : 0;
            m_ticksSinceLastInput = 0;
            bool const waveNow = p1->m_isDart || (isDual && p2 && p2->m_isDart);
            if (waveNow && m_rapidInputStreak >= s_cfg.spamStreak) {
                // Spam: stop holding input back. This input carries the real mouse
                // state, which supersedes the one that was waiting.
                m_waitTicks = -1;
                m_queuedOpposite = false;
                m_gameHolding = push;
                return true;
            }
            m_queuedOpposite = (push != m_bufferedPush);
            return false;
        }

        // If a queued opposite action is due to fire on the next tick (m_waitTicks == -2)
        // and the user clicks again, fire the pending opposite action first
        if (m_waitTicks == -2) {
            m_waitTicks = -1;
            m_queuedOpposite = false;
            if (m_gameHolding != !m_bufferedPush) {
                m_SimFireButton(pl, !m_bufferedPush);
            }
        }

        bool isWave = p1->m_isDart || (isDual && p2 && p2->m_isDart);
        bool isMiniWave = (p1->m_isDart && p1->m_vehicleSize < 1.0f) ||
                          (isDual && p2 && p2->m_isDart && p2->m_vehicleSize < 1.0f);

        // 3. STREAK-BASED WAVE SPAM GUARD:
        // Only bypasses if you perform 3+ rapid inputs in a row (< 8 ticks apart).
        // Single micro-clicks and normal Wave turns around spikes/sawblades stay 100% active!
        if (m_ticksSinceLastInput < s_cfg.spamInterval) {
            m_rapidInputStreak++;
        } else {
            m_rapidInputStreak = 0;
        }
        m_ticksSinceLastInput = 0;

        if (isWave && m_rapidInputStreak >= s_cfg.spamStreak) {
            m_gameHolding = push;
            return true;
        }

        // Only Wave (m_isDart) and Robot (m_isRobot) change trajectory on RELEASE
        bool releaseAffectsPhysics = p1->m_isDart || p1->m_isRobot ||
                                     (isDual && p2 && (p2->m_isDart || p2->m_isRobot));
        if (!push && !releaseAffectsPhysics) {
            m_gameHolding = false;
            return true;
        }

        m_queuedOpposite = false;
        char const* act = push ? "PRESS" : "RELEASE";

        int const maxDelay = isWave ? m_maxTicksWave : m_maxTicksNormal;
        int ticksFrame0 = 0;
        std::string note;
        int const bestDelay = decideDelay(pl, p1, p2, isDual, push, isWave, isMiniWave, maxDelay,
                                          ticksFrame0, note);

        if (bestDelay > 0) {
            m_assisted = true;
            log::info("[InputBuffer] SAVED +{} ticks ({:.2f} frames @ 60fps) {} (immediate input survived {} ticks) [Limit: {}]",
                bestDelay, bestDelay / 4.0f, act, ticksFrame0, maxDelay);
            auto message = fmt::format("Input Buffer Debug\nSAVED +{} ticks | {}\nImmediate input survived {} ticks | Limit: {}",
                bestDelay, act, ticksFrame0, maxDelay);
            setOverlayText(pl, message);
            m_bufferedPush = push;
            m_waitTicks = bestDelay;
            return false;
        }

        if (!note.empty() && overlayVisible(pl)) {
            setOverlayText(pl, fmt::format("Input Buffer Debug\n{} | {}", note, act));
        }
        m_gameHolding = push;
        return true;
    }

    void onPlayerUpdate(PlayerObject* player) {
        PlayLayer* pl = PlayLayer::get();
        if (!pl || player != pl->m_player1) return;

        pollHotkeys();

        if (player->m_isDead ||
            (pl->m_gameState.m_isDualMode && pl->m_player2 && pl->m_player2->m_isDead)) {
            m_havePlan = false;
            m_apActive = false;
            m_apOverriding = false;
            return;
        }

        // Wave autopilot (Rescue/Full) takes priority over the buffer while in Wave.
        if (runAutopilot(pl)) return;

        if (!m_enabled) return;

        if (m_ticksSinceLastInput < 999) {
            m_ticksSinceLastInput++;
        }

        if (player->m_isShip || (pl->m_gameState.m_isDualMode && pl->m_player2 && pl->m_player2->m_isShip)) {
            m_waitTicks = -1;
            m_queuedOpposite = false;
            if (m_gameHolding != m_physicalHolding) {
                m_SimFireButton(pl, m_physicalHolding);
            }
            return;
        }

        if (m_waitTicks == 0) {
            m_SimFireButton(pl, m_bufferedPush);
            if (m_queuedOpposite) {
                m_waitTicks = -2;
                m_queuedOpposite = false;
            } else {
                m_waitTicks = -1;
            }
        } else if (m_waitTicks > 0) {
            m_waitTicks--;
        } else if (m_waitTicks == -2) {
            m_SimFireButton(pl, !m_bufferedPush);
            m_queuedOpposite = false;
            m_waitTicks = -1;
        } else if (m_waitTicks == -1) {
            // FAILSAFE: When no buffer is active, guarantee the game's hold state
            // matches your actual physical mouse button so Wave/Mini Wave can NEVER stay stuck holding!
            if (m_gameHolding != m_physicalHolding) {
                m_SimFireButton(pl, m_physicalHolding);
            }
        }
    }

    void m_SimFireButton(PlayLayer* pl, bool push) {
        m_firingBuffered = true;
        m_gameHolding = push;
        pl->handleButton(push, 1, true);
        if (pl->m_gameState.m_isDualMode && (!pl->m_level || !pl->m_level->m_twoPlayerMode)) {
            pl->handleButton(push, 1, false);
        }
        m_firingBuffered = false;
    }
};

static TrajectoryBufferSim s_sim;

template <class T>
static void watchSetting(char const* key) {
    listenForSettingChanges<T>(key, [](T) {
        auto const before = s_cfg.apMode;
        refreshConfig();
        if (before != s_cfg.apMode) s_sim.onApModeChanged();
    });
}

$on_mod(Loaded) {
    log::info("============================================================");
    log::info(" [InputBuffer] Predictive Input Buffer + Wave Autopilot loaded");
    log::info(" [InputBuffer] Windows: F6 cycles the buffer stage, F7 cycles the autopilot (Off/Rescue/Full)");
    log::info(" [InputBuffer] Original mod by lilWC | Geode 6 / 2.2091 port by @n1tr0rmx_");
    log::info("============================================================");

    refreshConfig();
    s_sim.setPresetFromSetting(Mod::get()->getSettingValue<std::string>("buffer-stage"));
    s_sim.onApModeChanged();

    listenForSettingChanges<std::string>("buffer-stage", [](std::string value) {
        s_sim.setPresetFromSetting(value);
    });
    listenForSettingChanges<bool>("debug-overlay", [](bool enabled) {
        configureDebugOverlay(PlayLayer::get(), enabled);
    });
    watchSetting<std::string>("autopilot-mode");
    watchSetting<int64_t>("autopilot-horizon");
    watchSetting<int64_t>("autopilot-replan");
    watchSetting<int64_t>("autopilot-budget-us");
    watchSetting<int64_t>("autopilot-rescue-horizon");
    watchSetting<int64_t>("spam-interval");
    watchSetting<int64_t>("spam-streak");
    watchSetting<bool>("block-submit");
    watchSetting<bool>("smart-lookahead");
    watchSetting<bool>("autopilot-deadend-check");
}

class $modify(BufPlayLayer, PlayLayer) {
    static void onModify(auto& self) {
        (void)self.setHookPriority("PlayLayer::destroyPlayer", -1000000);
        (void)self.setHookPriority("PlayLayer::playEndAnimationToPos", -1000000);
    }

    bool init(GJGameLevel* level, bool dontCreateObjects) {
        if (!PlayLayer::init(level, dontCreateObjects)) return false;
        s_sim.init();
        configureDebugOverlay(this, Mod::get()->getSettingValue<bool>("debug-overlay"));
        return true;
    }

    void destroyPlayer(PlayerObject* player, GameObject* gameObject) {
        if (s_sim.checkSimulationDeath(player)) return;
        // A real death in an assisted attempt must not save a new best percentage
        // either (same technique as the completion block in levelComplete()).
        bool previous = false;
        bool forced = s_cfg.blockSubmit && s_sim.wasAssisted() && setTestMode(this, true, &previous);
        PlayLayer::destroyPlayer(player, gameObject);
        if (forced) setTestMode(this, previous, nullptr);
        if (player && player->m_isDead) s_sim.resetInput();
    }

    void resetLevel() {
        s_sim.resetInput();
        PlayLayer::resetLevel();
        s_sim.resetInput();
        // A fresh normal attempt starts clean. Practice keeps the flag (its
        // completions are never submitted anyway).
        if (!isPracticeMode(this)) s_sim.clearAssist();
    }

    // If the attempt was assisted, complete it in "test mode" so it is not
    // saved/submitted (setting: Don't Submit Assisted Completions).
    void levelComplete() {
        if (!(s_cfg.blockSubmit && s_sim.wasAssisted())) {
            PlayLayer::levelComplete();
            return;
        }
        bool previous = false;
        bool forced = setTestMode(this, true, &previous);
        if (forced) {
            log::info("[InputBuffer] Assisted attempt: completion will not be submitted.");
        } else {
            log::warn("[InputBuffer] Could not block submission (test-mode flag not available in this SDK).");
        }
        PlayLayer::levelComplete();
        if (forced) setTestMode(this, previous, nullptr);
    }

    void playEndAnimationToPos(cocos2d::CCPoint p0) {
        if (s_sim.isSimulating()) return;
        PlayLayer::playEndAnimationToPos(p0);
    }

    void onQuit() {
        PlayLayer::onQuit();
        s_sim.quit();
    }
};

class $modify(BufEditorLayer, LevelEditorLayer) {
    bool init(GJGameLevel* level, bool unk) {
        bool res = LevelEditorLayer::init(level, unk);
        s_sim.quit();
        return res;
    }
};

class $modify(BufHardStreak, HardStreak) {
    static void onModify(auto& self) {
        (void)self.setHookPriority("HardStreak::addPoint", -1000000);
    }

    void addPoint(cocos2d::CCPoint p0) {
        if (s_sim.isSimulating()) return;
        HardStreak::addPoint(p0);
    }
};

class $modify(BufEffectGameObject, EffectGameObject) {
    static void onModify(auto& self) {
        (void)self.setHookPriority("EffectGameObject::triggerObject", -1000000);
    }

    void triggerObject(GJBaseGameLayer* p0, int p1, const std::vector<int>* p2) {
        if (s_sim.isSimulating()) return;
        EffectGameObject::triggerObject(p0, p1, p2);
    }
};

class $modify(BufGameObject, GameObject) {
    static void onModify(auto& self) {
        (void)self.setHookPriority("GameObject::playShineEffect", -1000000);
    }

    void playShineEffect() {
        if (s_sim.isSimulating()) return;
        GameObject::playShineEffect();
    }
};

class $modify(BufPlayerObject, PlayerObject) {
    static void onModify(auto& self) {
        (void)self.setHookPriority("PlayerObject::playSpiderDashEffect", -1000000);
        (void)self.setHookPriority("PlayerObject::incrementJumps", -1000000);
        (void)self.setHookPriority("PlayerObject::ringJump", -1000000);
    }

    void playSpiderDashEffect(cocos2d::CCPoint from, cocos2d::CCPoint to) {
        if (s_sim.isSimulating()) return;
        PlayerObject::playSpiderDashEffect(from, to);
    }

    void incrementJumps() {
        if (s_sim.isSimulating()) return;
        PlayerObject::incrementJumps();
    }

    void update(float dt) {
        if (!s_sim.isSimulating()) {
            s_sim.onPlayerUpdate(this);
        }
        PlayerObject::update(dt);
        if (PlayLayer::get() && !s_sim.isSimulating()) {
            s_sim.setFrameDelta(dt);
        }
    }

    void ringJump(RingObject* p0, bool p1) {
        if (s_sim.isSimulating()) return;
        PlayerObject::ringJump(p0, p1);
    }
};

class $modify(BufBaseGameLayer, GJBaseGameLayer) {
    static void onModify(auto& self) {
        (void)self.setHookPriority("GJBaseGameLayer::canBeActivatedByPlayer", -1000000);
        (void)self.setHookPriority("GJBaseGameLayer::flipGravity", -1000000);
        (void)self.setHookPriority("GJBaseGameLayer::handleButton", -1000000);
        (void)self.setHookPriority("GJBaseGameLayer::collisionCheckObjects", -1000000);
        (void)self.setHookPriority("GJBaseGameLayer::playerTouchedRing", -1000000);
    }

    void flipGravity(PlayerObject* p0, bool p1, bool p2) {
        if (s_sim.isSimulating()) return;
        GJBaseGameLayer::flipGravity(p0, p1, p2);
    }

    bool canBeActivatedByPlayer(PlayerObject* p0, EffectGameObject* p1) {
        if (s_sim.isSimulating()) return false;
        return GJBaseGameLayer::canBeActivatedByPlayer(p0, p1);
    }

    void handleButton(bool down, int button, bool isPlayer1) {
        if (!s_sim.isSimulating() && !s_sim.isFiringBuffered() && button == 1 && PlayLayer::get()) {
            if (!s_sim.interceptInput(this, down, isPlayer1)) {
                return;
            }
        }
        GJBaseGameLayer::handleButton(down, button, isPlayer1);
    }

    void collisionCheckObjects(PlayerObject* player, std::vector<GameObject*>* vec, int objectsCount, float dt) {
        if (s_sim.isSimulating()) {
            // Reused buffer: this runs thousands of times per autopilot plan.
            static thread_local std::vector<GameObject*> extra;
            extra.clear();
            if (vec) {
                size_t n = objectsCount > 0 ? static_cast<size_t>(objectsCount) : 0;
                if (n > vec->size()) n = vec->size();
                for (size_t i = 0; i < n; i++) {
                    GameObject* obj = (*vec)[i];
                    if (!obj) continue;
                    if (isSpecialObjectType(obj->m_objectType)) s_sim.markUntrusted();
                    if (obj->m_objectType == GameObjectType::Solid ||
                        obj->m_objectType == GameObjectType::Hazard ||
                        obj->m_objectType == GameObjectType::AnimatedHazard ||
                        obj->m_objectType == GameObjectType::CollisionObject ||
                        obj->m_objectType == GameObjectType::Slope) {
                        extra.push_back(obj);
                    }
                }
            }
            GJBaseGameLayer::collisionCheckObjects(player, &extra, static_cast<int>(extra.size()), dt);
            return;
        }
        GJBaseGameLayer::collisionCheckObjects(player, vec, objectsCount, dt);
    }

    void playerTouchedRing(PlayerObject* player, RingObject* ring) {
        if (s_sim.isSimulating()) return;
        GJBaseGameLayer::playerTouchedRing(player, ring);
    }
};
