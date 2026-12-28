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
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <string>
#include <unordered_map>
#include <vector>

#include "planner.hpp"
#include "scan.hpp"

using namespace geode::prelude;

// ============================================================================
//  CONFIG (cached from mod settings; refreshed by listenForSettingChanges)
// ============================================================================

namespace {
constexpr auto DebugLabelID = "ai.predictivebuffer/debug-log";

enum class ApMode { Off = 0, Rescue = 1, Full = 2 };

enum class ScanMode { Off = 0, Listed = 1, All = 2 };

struct Config {
    ApMode apMode = ApMode::Off;
    int apHorizon = 48;        // ticks of lookahead for the planner
    int apReplan = 2;          // ticks between replans
    int apBudgetUs = 2000;     // wall-clock budget per planner search (microseconds)
    int apRescueHorizon = 12;  // Rescue mode: ticks your own input must survive
    int spamInterval = 8;      // Wave spam guard: max ticks between "rapid" inputs
    int spamStreak = 3;        // Wave spam guard: rapid inputs in a row to bypass the buffer
    bool blockSubmit = true;   // don't submit completions of assisted attempts
    bool simulatePortals = true; // apply speed/gravity/size/mode portals to the hidden sim player
    bool skipOnSpecial = true; // leave input untouched if simulated path hits an orb/pad/portal
    bool fastResponse = false; // experimental: tighter budget & early-fail for lower click latency
    bool smartLookahead = false; // buffer (experimental): veto Wave delays that lead to a dead end
    bool deadEndCheck = false;  // autopilot (experimental): reject plans that end in a dead end
    int apSwitches = 6;        // toggles allowed per autopilot plan
    int deepSwitches = 10;     // toggles allowed in the continuation search
    ScanMode scanMode = ScanMode::Listed;  // level route scan: Off / only listed levels / all levels
    std::string scanLevels;    // comma separated level IDs (setting "scan-levels", F8 edits it)
    int scanTimeLimitS = 10;   // wall-clock limit of one scan
    int scanWidth = 48;        // states kept per tick by the scan
    int routeTol = 6;          // how far (units) the player may be from the route and still follow it
    bool routeAssistBuffer = true;  // buffer aligns clicks to the route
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

ScanMode parseScanMode(std::string const& v) {
    if (v == "Off") return ScanMode::Off;
    if (v == "All levels") return ScanMode::All;
    return ScanMode::Listed;
}

std::vector<int64_t> parseLevelList(std::string const& text) {
    std::vector<int64_t> out;
    std::string cur;
    auto flush = [&] {
        if (!cur.empty()) {
            char* end = nullptr;
            long long v = std::strtoll(cur.c_str(), &end, 10);
            if (end && *end == '\0' && v > 0) out.push_back(static_cast<int64_t>(v));
            cur.clear();
        }
    };
    for (char c : text) {
        if (c >= '0' && c <= '9') cur.push_back(c);
        else if (c == ',' || c == ';' || c == ' ' || c == '\t' || c == '\n') flush();
        else cur.push_back('x');  // makes the whole token invalid
    }
    flush();
    return out;
}

std::string formatLevelList(std::vector<int64_t> const& ids) {
    std::string out;
    for (size_t i = 0; i < ids.size(); i++) {
        if (i) out += ",";
        out += std::to_string(ids[i]);
    }
    return out;
}

// Level ID: the field type differs between SDK versions (plain int or a wrapper with value()).
template <class L>
int64_t levelIdOf(L* layer) {
    if (!layer || !layer->m_level) return 0;
    if constexpr (requires { layer->m_level->m_levelID.value(); }) {
        return static_cast<int64_t>(layer->m_level->m_levelID.value());
    } else if constexpr (requires { static_cast<int64_t>(layer->m_level->m_levelID); }) {
        return static_cast<int64_t>(layer->m_level->m_levelID);
    } else {
        return 0;
    }
}

template <class L>
float levelLengthOf(L* layer) {
    if constexpr (requires { static_cast<float>(layer->m_levelLength); }) {
        return layer ? static_cast<float>(layer->m_levelLength) : 0.f;
    } else {
        (void)layer;
        return 0.f;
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
    s_cfg.simulatePortals = mod->getSettingValue<bool>("simulate-portals");
    s_cfg.skipOnSpecial = mod->getSettingValue<bool>("skip-on-special");
    s_cfg.fastResponse = mod->getSettingValue<bool>("fast-response");
    s_cfg.smartLookahead = mod->getSettingValue<bool>("smart-lookahead");
    s_cfg.deadEndCheck = mod->getSettingValue<bool>("autopilot-deadend-check");
    s_cfg.scanMode = parseScanMode(mod->getSettingValue<std::string>("level-scan"));
    s_cfg.scanLevels = mod->getSettingValue<std::string>("scan-levels");
    s_cfg.scanTimeLimitS = clampInt(mod->getSettingValue<int64_t>("scan-time-limit"), 1, 60);
    s_cfg.scanWidth = clampInt(mod->getSettingValue<int64_t>("scan-width"), 8, 200);
    s_cfg.routeTol = clampInt(mod->getSettingValue<int64_t>("route-tolerance"), 1, 30);
    s_cfg.routeAssistBuffer = mod->getSettingValue<bool>("route-assist-buffer");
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
    IPB_SPECIAL(YellowPad) IPB_SPECIAL(PinkPad) IPB_SPECIAL(RedPad)
    IPB_SPECIAL(YellowJumpRing) IPB_SPECIAL(PinkJumpRing) IPB_SPECIAL(GravityRing)
    IPB_SPECIAL(RedJumpRing) IPB_SPECIAL(GreenRing) IPB_SPECIAL(DashRing)
    IPB_SPECIAL(GravityDashRing) IPB_SPECIAL(CustomRing) IPB_SPECIAL(DropRing)
    IPB_SPECIAL(SpiderRing) IPB_SPECIAL(TeleportOrb)
    IPB_SPECIAL(SpiderOrb) IPB_SPECIAL(PinkOrb) IPB_SPECIAL(RedOrb)
    IPB_SPECIAL(GreenOrb) IPB_SPECIAL(DashOrb) IPB_SPECIAL(GravityDashOrb)
    IPB_SPECIAL(DropOrb) IPB_SPECIAL(CustomOrb)
    IPB_SPECIAL(CubePortal) IPB_SPECIAL(ShipPortal) IPB_SPECIAL(BallPortal)
    IPB_SPECIAL(UfoPortal) IPB_SPECIAL(WavePortal) IPB_SPECIAL(DartPortal)
    IPB_SPECIAL(RobotPortal) IPB_SPECIAL(SpiderPortal) IPB_SPECIAL(SwingPortal)
    IPB_SPECIAL(GravityPortal) IPB_SPECIAL(NormalGravityPortal) IPB_SPECIAL(InverseGravityPortal)
    IPB_SPECIAL(DualPortal) IPB_SPECIAL(SoloPortal)
    IPB_SPECIAL(MiniPortal) IPB_SPECIAL(MiniSizePortal)
    IPB_SPECIAL(BigPortal) IPB_SPECIAL(RegularSizePortal)
    IPB_SPECIAL(SpeedPortal) IPB_SPECIAL(TeleportPortal)
    IPB_SPECIAL(MirrorPortal) IPB_SPECIAL(Portal)
#undef IPB_SPECIAL
    return r;
}

template <class O>
bool isObjectDisabled(O* obj) {
    if (!obj) return true;
    if constexpr (requires { obj->m_isGroupDisabled; }) {
        if (obj->m_isGroupDisabled) return true;
    }
    return false;
}

template <class P, class O>
bool objectsNear(P* p, O* o, float pad) {
    if (!p || !o) return false;
    float const dx = p->getPositionX() - o->getPositionX();
    float const dy = p->getPositionY() - o->getPositionY();
    return (dx >= -pad && dx <= pad && dy >= -pad && dy <= pad);
}

// Live AABB overlap check between the simulated player and a GameObject.
// Computes the player rect directly from position/size fields instead of calling
// p->getObjectRect(), because PlayerObject hides GameObject::getObjectRect()
// with a 2-arg overload in Geode/GD 2.2 bindings (which previously made `requires`
// fail and fall through to `return true;`).
template <class P, class O>
bool objectsOverlap(P* p, O* o, float extraPad = 0.f) {
    if (!p || !o) return false;
    float const px = p->getPositionX();
    float const py = p->getPositionY();
    float const scale = p->m_vehicleSize > 0.1f ? p->m_vehicleSize : 1.f;
    float const halfW = (p->m_width > 1.f ? p->m_width : 30.f * scale) * 0.5f;
    float const halfH = (p->m_height > 1.f ? p->m_height : 30.f * scale) * 0.5f;
    if constexpr (requires { o->getObjectRect().origin.x; o->getObjectRect().size.width; }) {
        auto const r = o->getObjectRect();
        if (r.size.width > 0.f && r.size.height > 0.f) {
            float const rMinX = r.origin.x - extraPad;
            float const rMaxX = r.origin.x + r.size.width + extraPad;
            float const rMinY = r.origin.y - extraPad;
            float const rMaxY = r.origin.y + r.size.height + extraPad;
            return (px + halfW >= rMinX && px - halfW <= rMaxX &&
                    py + halfH >= rMinY && py - halfH <= rMaxY);
        }
    }
    return objectsNear(p, o, 18.f + extraPad);
}

bool isCollidableObjectType(GameObjectType t) {
    return t == GameObjectType::Solid ||
           t == GameObjectType::Hazard ||
           t == GameObjectType::AnimatedHazard ||
           t == GameObjectType::CollisionObject ||
           t == GameObjectType::Slope;
}

template <class O>
float speedPortalValue(O* obj) {
    if (!obj) return 0.f;
    if constexpr (requires { obj->m_objectID; }) {
        switch (obj->m_objectID) {
            case 200: return 0.7f;   // 0.5x slow
            case 201: return 0.9f;   // 1x normal
            case 202: return 1.1f;   // 2x fast
            case 203: return 1.3f;   // 3x faster
            case 1334: return 1.6f;  // 4x fastest
            default: break;
        }
    }
    return 0.f;
}

enum class SimPortalKind {
    None = 0,
    NormalGravity,
    InverseGravity,
    FlipGravity,
    MiniSize,
    NormalSize,
    ModeCube,
    ModeShip,
    ModeBall,
    ModeUfo,
    ModeWave,
    ModeRobot,
    ModeSpider,
    ModeSwing,
    Speed,
};

template <class E>
SimPortalKind portalKindOfType(E t) {
#define IPB_PK(name, kind) if constexpr (requires { E::name; }) { if (t == E::name) return SimPortalKind::kind; }
    IPB_PK(NormalGravityPortal, NormalGravity)
    IPB_PK(InverseGravityPortal, InverseGravity)
    IPB_PK(GravityPortal, FlipGravity)
    IPB_PK(MiniPortal, MiniSize)
    IPB_PK(MiniSizePortal, MiniSize)
    IPB_PK(BigPortal, NormalSize)
    IPB_PK(RegularSizePortal, NormalSize)
    IPB_PK(CubePortal, ModeCube)
    IPB_PK(ShipPortal, ModeShip)
    IPB_PK(BallPortal, ModeBall)
    IPB_PK(UfoPortal, ModeUfo)
    IPB_PK(WavePortal, ModeWave)
    IPB_PK(DartPortal, ModeWave)
    IPB_PK(RobotPortal, ModeRobot)
    IPB_PK(SpiderPortal, ModeSpider)
    IPB_PK(SwingPortal, ModeSwing)
    IPB_PK(SpeedPortal, Speed)
#undef IPB_PK
    return SimPortalKind::None;
}

template <class O>
SimPortalKind classifyPortal(O* obj, float& outSpeed) {
    outSpeed = speedPortalValue(obj);
    if (outSpeed > 0.f) return SimPortalKind::Speed;
    if (!obj) return SimPortalKind::None;
    return portalKindOfType(obj->m_objectType);
}

template <class P>
void setSimGamemode(P* sim, SimPortalKind kind) {
    sim->m_isShip = false;
    if constexpr (requires { sim->m_isBall; }) sim->m_isBall = false;
    sim->m_isBird = false;
    sim->m_isDart = false;
    sim->m_isRobot = false;
    if constexpr (requires { sim->m_isSpider; }) sim->m_isSpider = false;
    sim->m_isSwing = false;

    switch (kind) {
        case SimPortalKind::ModeShip:   sim->m_isShip = true; break;
        case SimPortalKind::ModeBall:   if constexpr (requires { sim->m_isBall; }) sim->m_isBall = true; break;
        case SimPortalKind::ModeUfo:    sim->m_isBird = true; break;
        case SimPortalKind::ModeWave:   sim->m_isDart = true; break;
        case SimPortalKind::ModeRobot:  sim->m_isRobot = true; break;
        case SimPortalKind::ModeSpider: if constexpr (requires { sim->m_isSpider; }) sim->m_isSpider = true; break;
        case SimPortalKind::ModeSwing:  sim->m_isSwing = true; break;
        case SimPortalKind::ModeCube:
        default: break;
    }
}

template <class P>
void simSetGravity(P* sim, bool upsideDown) {
    if constexpr (requires { sim->flipGravity(upsideDown, true); }) {
        sim->flipGravity(upsideDown, true);
    } else {
        sim->m_isUpsideDown = upsideDown;
    }
}

template <class P>
void simSetMini(P* sim, bool mini) {
    float const sz = mini ? 0.6f : 1.0f;
    sim->m_vehicleSize = sz;
    sim->setScale(sz);
    sim->m_width = mini ? 18.f : 30.f;
    sim->m_height = mini ? 18.f : 30.f;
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

    // Buffer state: FIFO of scheduled inputs preserving hold durations & rapid double-taps
    struct PendingInput {
        bool push = false;
        int64_t fireTick = 0;
        int64_t arrivedTick = 0;
    };
    std::deque<PendingInput> m_queue;
    int64_t m_tick = 0;
    float m_frameDt = 0.25f;        // GD 240 TPS normalized dt is 0.25f

    // Streak-based Spam Guard state
    int  m_ticksSinceLastInput = 999;
    int  m_rapidInputStreak = 0;
    int64_t m_spamCooldownUntil = -1;  // short cooldown after flushing queued spam so it doesn't re-buffer immediately

    // Active moving-object tracker (SDK-independent: detects position deltas across real ticks)
    struct TrackedObj {
        float x = 0.f;
        float y = 0.f;
        int64_t lastSeenTick = -1000;
        int64_t lastMovedTick = -1000;
    };
    std::unordered_map<GameObject*, TrackedObj> m_objTrack;
    int64_t m_lastAnyMovedTick = -1000;  // fast guard: skips hash lookups in static sections
    int m_hotkeyDiv = 0;                 // throttle Win32 hotkey polling to ~30 Hz

    // Portals already applied on the current simulated path (prevents green flip portals from double-flipping)
    struct VisitedPortal {
        PlayerObject* player = nullptr;
        GameObject* obj = nullptr;
    };
    std::vector<VisitedPortal> m_simVisitedPortals;
    std::vector<VisitedPortal> m_prefixVisitedPortals;
    bool m_simAllowTogglePortal = true;  // false inside BeamScan (no per-slot history)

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
    int  m_simUntrustedTick = -1;  // first simulated tick where m_simUntrusted became true

    // Level route (scan)
    ipb::Route m_route;
    int64_t m_routeLevelId = 0;
    int m_scanFailures = 0;
    int m_scanObjSeen = 0;         // solid/hazard sightings during a scan (0 = collisions not ready)
    int m_layerObjSeen = 0;
    float m_scanEndX = 0.f;        // known level end (0 = unknown; also used by tests)
    bool m_scanning = false;
    bool m_scanSkipLogged = false;
    bool m_routeOnPrev = false;
    bool m_f8Down = false;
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
        if (!self) return;
        if (self->m_collisionLogTop) self->m_collisionLogTop->removeAllObjects();
        if (self->m_collisionLogBottom) self->m_collisionLogBottom->removeAllObjects();
        if (self->m_collisionLogLeft) self->m_collisionLogLeft->removeAllObjects();
        if (self->m_collisionLogRight) self->m_collisionLogRight->removeAllObjects();
    }

    // Matches Show Trajectory's exact attribute + hitbox size synchronization
    void syncSimPlayer(PlayerObject* sim, PlayerObject* real) {
        sim->setVisible(false);
        sim->copyAttributes(real);
        if constexpr (requires { sim->setPosition(real->getPosition()); }) {
            sim->setPosition(real->getPosition());
        }
        sim->setScale(real->getScale());
        sim->setContentSize(real->getContentSize());
        sim->m_width = real->m_width;
        sim->m_height = real->m_height;
        sim->m_gravityMod = real->m_gravityMod;
        sim->m_isOnGround = real->m_isOnGround;
        sim->m_isUpsideDown = real->m_isUpsideDown;
        sim->m_vehicleSize = real->m_vehicleSize;
        sim->m_playerSpeed = real->m_playerSpeed;
        sim->m_isShip = real->m_isShip;
        if constexpr (requires { sim->m_isBall; }) sim->m_isBall = real->m_isBall;
        sim->m_isBird = real->m_isBird;
        sim->m_isDart = real->m_isDart;
        sim->m_isRobot = real->m_isRobot;
        if constexpr (requires { sim->m_isSpider; }) sim->m_isSpider = real->m_isSpider;
        sim->m_isSwing = real->m_isSwing;
        if constexpr (requires { sim->m_yVelocity; }) sim->m_yVelocity = real->m_yVelocity;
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

        quit(false);  // release anything left over from a previous PlayLayer
        m_simPlayer1 = createTrajectoryPlayer();
        m_simPlayer2 = createTrajectoryPlayer();
        m_snap1 = createTrajectoryPlayer();
        m_snap2 = createTrajectoryPlayer();
        m_simulating = false;
        m_firingBuffered = false;
        m_assisted = false;
        m_objTrack.reserve(256);
        m_simVisitedPortals.reserve(16);
        m_prefixVisitedPortals.reserve(16);
        clearRoute();
        resetInput();
    }

    void resetInput() {
        m_queue.clear();
        m_tick = 0;
        m_physicalHolding = false;
        m_gameHolding = false;
        m_ticksSinceLastInput = 999;
        m_rapidInputStreak = 0;
        m_spamCooldownUntil = -1;
        m_objTrack.clear();
        m_lastAnyMovedTick = -1000;
        m_simVisitedPortals.clear();
        m_prefixVisitedPortals.clear();
        m_havePlan = false;
        m_planAge = 0;
        m_apActive = false;
        m_apOverriding = false;
    }

    void clearAssist() { m_assisted = false; }
    void markUntrusted() { m_simUntrusted = true; }
    void markObjectsSeen(int n) { m_scanObjSeen += n; m_layerObjSeen += n; }
    bool hasRoute() const { return m_route.ready; }
    bool wasAssisted() const { return m_assisted; }
    bool isEnabled() const { return m_enabled; }

    // Records real-tick positions of nearby collidable objects so moving blocks/spikes/saws
    // can be detected without guessing internal GameObject field names.
    void trackRealObjects(std::vector<GameObject*>* vec, int objectsCount) {
        if (!m_enabled || !vec || objectsCount <= 0) return;
        size_t n = static_cast<size_t>(objectsCount);
        if (n > vec->size()) n = vec->size();
        for (size_t i = 0; i < n; i++) {
            GameObject* obj = (*vec)[i];
            if (!obj || !isCollidableObjectType(obj->m_objectType)) continue;
            float const x = obj->getPositionX();
            float const y = obj->getPositionY();
            auto it = m_objTrack.find(obj);
            if (it == m_objTrack.end()) {
                m_objTrack.emplace(obj, TrackedObj{x, y, m_tick, -1000});
                continue;
            }
            TrackedObj& t = it->second;
            if (t.lastSeenTick == m_tick) continue;
            int64_t const dtTicks = m_tick - t.lastSeenTick;
            if (dtTicks > 0 && dtTicks <= 6) {
                float const dx = std::fabs(x - t.x);
                float const dy = std::fabs(y - t.y);
                if (dx > 0.02f || dy > 0.02f) {
                    t.lastMovedTick = m_tick;
                    m_lastAnyMovedTick = m_tick;
                }
            }
            t.x = x;
            t.y = y;
            t.lastSeenTick = m_tick;
        }
        if (m_objTrack.size() > 1024) {
            for (auto it = m_objTrack.begin(); it != m_objTrack.end(); ) {
                if (m_tick - it->second.lastSeenTick > 60) it = m_objTrack.erase(it);
                else ++it;
            }
        }
    }

    bool isObjMoving(GameObject* obj) const {
        int64_t const anyAge = m_tick - m_lastAnyMovedTick;
        if (anyAge < 0 || anyAge > 12) return false;
        if (!obj || m_objTrack.empty()) return false;
        auto it = m_objTrack.find(obj);
        if (it == m_objTrack.end()) return false;
        int64_t const age = m_tick - it->second.lastMovedTick;
        return age >= 0 && age <= 12;
    }

    bool hasVisitedPortal(PlayerObject* sim, GameObject* obj) const {
        for (auto const& vp : m_simVisitedPortals) {
            if (vp.player == sim && vp.obj == obj) return true;
        }
        return false;
    }

    // Safely applies speed, gravity, size, and gamemode portals to the hidden sim player ONLY.
    // Returns true if the portal was handled (so collisionCheckObjects won't mark untrusted).
    bool tryApplySimPortal(PlayerObject* sim, GameObject* obj, SimPortalKind kind, float speedVal) {
        if (!m_simulating || !obj || (sim != m_simPlayer1 && sim != m_simPlayer2)) return false;

        switch (kind) {
            case SimPortalKind::Speed:
                if (speedVal <= 0.f) return false;  // unknown speed portal ID
                if (std::fabs(sim->m_playerSpeed - speedVal) > 0.001f) {
                    sim->m_playerSpeed = speedVal;
                }
                return true;

            case SimPortalKind::NormalGravity:
                if (sim->m_isUpsideDown) simSetGravity(sim, false);
                return true;

            case SimPortalKind::InverseGravity:
                if (!sim->m_isUpsideDown) simSetGravity(sim, true);
                return true;

            case SimPortalKind::FlipGravity:
                if (!m_simAllowTogglePortal) return false;
                if (!hasVisitedPortal(sim, obj)) {
                    m_simVisitedPortals.push_back({sim, obj});
                    simSetGravity(sim, !sim->m_isUpsideDown);
                }
                return true;

            case SimPortalKind::MiniSize:
                if (sim->m_vehicleSize >= 0.9f) simSetMini(sim, true);
                return true;

            case SimPortalKind::NormalSize:
                if (sim->m_vehicleSize < 0.9f) simSetMini(sim, false);
                return true;

            case SimPortalKind::ModeCube:
                if (m_scanning) return false;
                if (!hasVisitedPortal(sim, obj)) {
                    m_simVisitedPortals.push_back({sim, obj});
                    setSimGamemode(sim, SimPortalKind::ModeCube);
                }
                return true;

            case SimPortalKind::ModeWave:
                if (!sim->m_isDart) {
                    setSimGamemode(sim, SimPortalKind::ModeWave);
                }
                return true;

            case SimPortalKind::ModeShip:
                if (m_scanning) return false;
                if (!sim->m_isShip) {
                    setSimGamemode(sim, SimPortalKind::ModeShip);
                }
                return true;

            case SimPortalKind::ModeBall:
                if (m_scanning) return false;
                if constexpr (requires { sim->m_isBall; }) {
                    if (!hasVisitedPortal(sim, obj)) {
                        m_simVisitedPortals.push_back({sim, obj});
                        setSimGamemode(sim, SimPortalKind::ModeBall);
                    }
                    return true;
                } else {
                    return false;
                }

            case SimPortalKind::ModeUfo:
                if (m_scanning) return false;
                if (!sim->m_isBird) {
                    setSimGamemode(sim, SimPortalKind::ModeUfo);
                }
                return true;

            case SimPortalKind::ModeRobot:
                if (m_scanning) return false;
                if (!sim->m_isRobot) {
                    setSimGamemode(sim, SimPortalKind::ModeRobot);
                }
                return true;

            case SimPortalKind::ModeSpider:
                if (m_scanning) return false;
                if constexpr (requires { sim->m_isSpider; }) {
                    if (!hasVisitedPortal(sim, obj)) {
                        m_simVisitedPortals.push_back({sim, obj});
                        setSimGamemode(sim, SimPortalKind::ModeSpider);
                    }
                    return true;
                } else {
                    return false;
                }

            case SimPortalKind::ModeSwing:
                if (m_scanning) return false;
                if (!sim->m_isSwing) {
                    setSimGamemode(sim, SimPortalKind::ModeSwing);
                }
                return true;

            default:
                return false;
        }
    }

    void quit(bool detachFromParent = true) {
        auto dropPlayer = [detachFromParent](PlayerObject*& p) {
            if (!p) return;
            if (detachFromParent) p->removeFromParentAndCleanup(true);
            p->release();
            p = nullptr;
        };
        dropPlayer(m_simPlayer1);
        dropPlayer(m_simPlayer2);
        dropPlayer(m_snap1);
        dropPlayer(m_snap2);
        m_simulating = false;
        m_firingBuffered = false;
        m_queue.clear();
        m_rapidInputStreak = 0;
        m_spamCooldownUntil = -1;
        m_objTrack.clear();
        m_lastAnyMovedTick = -1000;
        m_simVisitedPortals.clear();
        m_prefixVisitedPortals.clear();
        m_havePlan = false;
        m_apActive = false;
        m_apOverriding = false;
        clearRoute();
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
        m_queue.clear();
        m_spamCooldownUntil = -1;
        m_objTrack.clear();
        m_lastAnyMovedTick = -1000;
        m_simVisitedPortals.clear();
        m_prefixVisitedPortals.clear();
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

    // Advances snapshot state (m_snap1/2) one tick holding `hold`.
    // Returns false if the player died during that pre-action tick.
    bool stepSnapshotOneTick(PlayLayer* pl, bool dual2, bool hold) {
        if (!pl || !m_simPlayer1 || !m_snap1) return false;
        float const dt = getValidDt();
        m_simulating = true;
        m_simulationDead = false;
        m_simUntrusted = false;
        m_simUntrustedTick = -1;
        m_simAllowTogglePortal = true;
        m_simVisitedPortals = m_prefixVisitedPortals;

        syncSimPlayer(m_simPlayer1, m_snap1);
        if (dual2 && m_simPlayer2 && m_snap2) {
            syncSimPlayer(m_simPlayer2, m_snap2);
        }

        if (hold) {
            m_simPlayer1->pushButton(PlayerButton::Jump);
            if (dual2 && m_simPlayer2) m_simPlayer2->pushButton(PlayerButton::Jump);
        } else {
            m_simPlayer1->releaseButton(PlayerButton::Jump);
            if (dual2 && m_simPlayer2) m_simPlayer2->releaseButton(PlayerButton::Jump);
        }

        m_simPlayer1->update(dt);
        m_simPlayer1->updateRotation(dt);
        if (dual2 && m_simPlayer2) {
            m_simPlayer2->update(dt);
            m_simPlayer2->updateRotation(dt);
        }

        if (!m_simulationDead) {
            resetCollisionLog(m_simPlayer1);
            pl->checkCollisions(m_simPlayer1, dt, false);
        }
        if (!m_simulationDead && dual2 && m_simPlayer2) {
            resetCollisionLog(m_simPlayer2);
            pl->checkCollisions(m_simPlayer2, dt, false);
        }

        bool const alive = !m_simulationDead;
        if (alive) {
            m_prefixVisitedPortals = m_simVisitedPortals;
            syncSimPlayer(m_snap1, m_simPlayer1);
            if (dual2 && m_simPlayer2 && m_snap2) syncSimPlayer(m_snap2, m_simPlayer2);
        }
        m_simulating = false;
        return alive;
    }

    // Simulates `maxTicks` starting from `startP1/startP2` with `actionPush` applied at tick 0.
    // For Cube/Ball/Spider, releases the simulated Jump once the player lands after being airborne
    // so a phantom 2nd/3rd auto-jump doesn't invalidate a clean single jump.
    int simulateFrom(PlayLayer* pl, PlayerObject* startP1, PlayerObject* startP2, bool isDual,
                     bool actionPush, int maxTicks, bool stopOnUntrusted = false,
                     bool usePrefixPortals = false) {
        if (!pl || !m_simPlayer1 || !startP1) return maxTicks;

        bool const dual2 = isDual && m_simPlayer2 && startP2;
        m_simulating = true;
        m_simulationDead = false;
        m_simUntrusted = false;
        m_simUntrustedTick = -1;
        m_simAllowTogglePortal = true;
        if (usePrefixPortals) {
            m_simVisitedPortals = m_prefixVisitedPortals;
        } else {
            m_simVisitedPortals.clear();
        }

        syncSimPlayer(m_simPlayer1, startP1);
        if (dual2) syncSimPlayer(m_simPlayer2, startP2);

        if (actionPush) {
            m_simPlayer1->pushButton(PlayerButton::Jump);
            if (dual2) m_simPlayer2->pushButton(PlayerButton::Jump);
        } else {
            m_simPlayer1->releaseButton(PlayerButton::Jump);
            if (dual2) m_simPlayer2->releaseButton(PlayerButton::Jump);
        }

        float const dt = getValidDt();
        bool const isContinuousMode = startP1->m_isDart || startP1->m_isBird || startP1->m_isSwing ||
                                      (dual2 && (startP2->m_isDart || startP2->m_isBird || startP2->m_isSwing));
        bool const isRobot = startP1->m_isRobot || (dual2 && startP2->m_isRobot);
        bool const releaseOnLand = actionPush && !isContinuousMode && !isRobot;
        bool releasedOnLand = false;

        int survived = 0;
        int airborneTicks = 0;
        int safeLandedTicks = 0;

        for (int i = 0; i < maxTicks; i++) {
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
            if (m_simUntrusted && m_simUntrustedTick < 0) {
                m_simUntrustedTick = survived;
            }
            if (stopOnUntrusted && m_simUntrusted) break;

            survived++;
            if (!isContinuousMode) {
                bool const p1Grounded = m_simPlayer1->m_isOnGround;
                bool const p2Grounded = (!dual2) ? true : m_simPlayer2->m_isOnGround;
                if (!p1Grounded || !p2Grounded) {
                    airborneTicks++;
                    safeLandedTicks = 0;
                } else if (airborneTicks >= 15) {
                    if (releaseOnLand && !releasedOnLand) {
                        releasedOnLand = true;
                        m_simPlayer1->releaseButton(PlayerButton::Jump);
                        if (dual2) m_simPlayer2->releaseButton(PlayerButton::Jump);
                    }
                    safeLandedTicks++;
                    if (safeLandedTicks >= 10) {
                        survived = maxTicks;
                        break;
                    }
                }
            }
        }

        m_simulating = false;
        return survived;
    }

    int getSurvivalTicks(PlayLayer* pl, PlayerObject* realP1, PlayerObject* realP2, bool isDual, int delayFrames, bool actionPush, int maxTicks) {
        if (!pl || !m_simPlayer1 || !realP1) return maxTicks;
        if (delayFrames <= 0) {
            return simulateFrom(pl, realP1, realP2, isDual, actionPush, maxTicks);
        }

        bool const dual2 = isDual && m_simPlayer2 && realP2;
        if (m_snap1 && (!dual2 || m_snap2)) {
            m_prefixVisitedPortals.clear();
            syncSimPlayer(m_snap1, realP1);
            if (dual2) syncSimPlayer(m_snap2, realP2);
            for (int d = 0; d < delayFrames; d++) {
                if (!stepSnapshotOneTick(pl, dual2, !actionPush)) return 0;
            }
            return simulateFrom(pl, m_snap1, dual2 ? m_snap2 : nullptr, isDual, actionPush, maxTicks, false, true);
        }

        m_simulating = true;
        m_simulationDead = false;
        m_simUntrustedTick = -1;
        m_simAllowTogglePortal = true;
        m_simVisitedPortals.clear();
        syncSimPlayer(m_simPlayer1, realP1);
        if (dual2) syncSimPlayer(m_simPlayer2, realP2);
        if (!actionPush) {
            m_simPlayer1->pushButton(PlayerButton::Jump);
            if (dual2) m_simPlayer2->pushButton(PlayerButton::Jump);
        } else {
            m_simPlayer1->releaseButton(PlayerButton::Jump);
            if (dual2) m_simPlayer2->releaseButton(PlayerButton::Jump);
        }
        float const dt = getValidDt();
        for (int i = 0; i < delayFrames; i++) {
            m_simPlayer1->update(dt);
            m_simPlayer1->updateRotation(dt);
            if (dual2) { m_simPlayer2->update(dt); m_simPlayer2->updateRotation(dt); }
            if (m_simulationDead) { m_simulating = false; return 0; }
            resetCollisionLog(m_simPlayer1);
            pl->checkCollisions(m_simPlayer1, dt, false);
            if (m_simulationDead) { m_simulating = false; return 0; }
            if (dual2) {
                resetCollisionLog(m_simPlayer2);
                pl->checkCollisions(m_simPlayer2, dt, false);
                if (m_simulationDead) { m_simulating = false; return 0; }
            }
        }
        m_prefixVisitedPortals = m_simVisitedPortals;
        m_simulating = false;
        return simulateFrom(pl, m_simPlayer1, dual2 ? m_simPlayer2 : nullptr, isDual, actionPush, maxTicks, false, true);
    }

    // ------------------------------------------------------------------------
    //  Level route scan
    //  An optional, per-level pre-computation: a tick-by-tick search for a path
    //  through the whole level, assuming the player stays in Wave. It is only
    //  trusted where the simulation is: it stops at orbs/pads/portals, and the
    //  autopilot/buffer fall back to live planning whenever the player is not
    //  on the route.
    // ------------------------------------------------------------------------

    void clearRoute() {
        m_route = ipb::Route{};
        m_routeLevelId = 0;
        m_scanFailures = 0;
        m_scanSkipLogged = false;
        m_routeOnPrev = false;
    }

    // World adaptor for ipb::BeamScan: snapshots live in hidden PlayerObjects, all the
    // physics runs on m_simPlayer1 (so the death hook keeps working).
    struct ScanWorld {
        TrajectoryBufferSim* s;
        PlayLayer* pl;
        float dt;
        float endX;
        std::vector<PlayerObject*> slots;
        std::vector<int> freeIds;
        int emptyLayers = 0;

        int allocSlot() {
            if (!freeIds.empty()) {
                int i = freeIds.back();
                freeIds.pop_back();
                return i;
            }
            slots.push_back(s->createTrajectoryPlayer());
            return static_cast<int>(slots.size()) - 1;
        }
        void freeSlot(int i) { freeIds.push_back(i); }

        void dispose() {
            for (PlayerObject* p : slots) {
                if (!p) continue;
                p->removeFromParentAndCleanup(true);
                p->release();
            }
            slots.clear();
            freeIds.clear();
        }

        ipb::StepResult step(int src, bool hold, int dst) {
            PlayerObject* sim = s->m_simPlayer1;
            s->m_simulating = true;
            s->m_simulationDead = false;
            s->m_simUntrusted = false;
            s->m_simUntrustedTick = -1;
            s->m_simAllowTogglePortal = false;
            s->m_simVisitedPortals.clear();
            s->syncSimPlayer(sim, slots[src]);
            // Applied every tick on purpose: the state is reloaded from a snapshot each time,
            // so this guarantees the simulated hold state is the one being searched.
            if (hold) sim->pushButton(PlayerButton::Jump);
            else sim->releaseButton(PlayerButton::Jump);
            sim->update(dt);
            sim->updateRotation(dt);

            ipb::StepResult r;
            r.alive = !s->m_simulationDead;
            if (r.alive) {
                s->resetCollisionLog(sim);
                pl->checkCollisions(sim, dt, false);
                r.alive = !s->m_simulationDead;
            }
            if (r.alive) {
                r.x = sim->getPositionX();
                r.y = sim->getPositionY();
                r.finished = endX > 0.f && r.x >= endX;
                r.boundary = s->m_simUntrusted;
                s->syncSimPlayer(slots[dst], sim);
            }
            s->m_simulating = false;
            return r;
        }

        // Called once per tick: true when nothing solid has been seen for a long time
        // (we are past the end of the level).
        bool layerDone(int) {
            bool const empty = s->m_layerObjSeen == 0;
            s->m_layerObjSeen = 0;
            emptyLayers = empty ? emptyLayers + 1 : 0;
            return emptyLayers >= 480;
        }
    };

    bool scanEnabledFor(PlayLayer* pl) const {
        if (s_cfg.scanMode == ScanMode::Off) return false;
        if (s_cfg.scanMode == ScanMode::All) return true;
        int64_t const id = levelIdOf(pl);
        if (id <= 0) return false;
        for (int64_t v : parseLevelList(s_cfg.scanLevels)) {
            if (v == id) return true;
        }
        return false;
    }

    // F8: add/remove the current level from the scan list.
    void toggleScanLevel() {
        PlayLayer* pl = PlayLayer::get();
        int64_t const id = levelIdOf(pl);
        if (id <= 0) {
            log::info("[InputBuffer] Level scan: this level has no ID (local/unsaved level); use \"All levels\" mode.");
            return;
        }
        auto ids = parseLevelList(s_cfg.scanLevels);
        bool removed = false;
        for (size_t i = 0; i < ids.size(); i++) {
            if (ids[i] == id) {
                ids.erase(ids.begin() + static_cast<long>(i));
                removed = true;
                break;
            }
        }
        if (!removed) ids.push_back(id);
        s_cfg.scanLevels = formatLevelList(ids);
        Mod::get()->setSettingValue<std::string>("scan-levels", s_cfg.scanLevels);
        if (removed) {
            clearRoute();
            log::info("[InputBuffer] Level scan OFF for level {}", id);
            setOverlayText(pl, fmt::format("Level scan OFF for level {}", id));
        } else {
            m_scanFailures = 0;
            log::info("[InputBuffer] Level scan ON for level {}: it will scan at the next restart (the level must start in Wave)", id);
            setOverlayText(pl, fmt::format("Level scan ON for level {}\nScans at the next restart", id));
        }
    }

    // Called after PlayLayer::resetLevel(). Scans once per level, only if enabled for it.
    void maybeScan(PlayLayer* pl) {
        if (!pl || !m_simPlayer1 || m_scanning) return;
        if (!scanEnabledFor(pl)) return;
        int64_t const id = levelIdOf(pl);
        if (m_route.ready && m_routeLevelId == id) return;
        if (m_scanFailures >= 2) return;

        PlayerObject* p1 = pl->m_player1;
        bool const eligible = p1 && !p1->m_isDead && p1->m_isDart && !pl->m_gameState.m_isDualMode &&
                              !levelIsPlatformer(pl) && !isPracticeMode(pl);
        if (!eligible) {
            if (!m_scanSkipLogged) {
                m_scanSkipLogged = true;
                log::info("[InputBuffer] Level scan skipped: it needs a level that starts in Wave (no Dual, no platformer, not Practice).");
            }
            return;
        }
        runScan(pl, id);
    }

    void runScan(PlayLayer* pl, int64_t levelId) {
        PlayerObject* p1 = pl->m_player1;
        m_scanning = true;
        m_scanObjSeen = 0;
        m_layerObjSeen = 0;

        float endX = m_scanEndX > 0.f ? m_scanEndX : levelLengthOf(pl);
        ScanWorld world{this, pl, getValidDt(), endX, {}, {}, 0};
        int const startSlot = world.allocSlot();
        syncSimPlayer(world.slots[startSlot], p1);

        ipb::ScanConfig cfg;
        cfg.width = s_cfg.scanWidth;
        ipb::BeamScan<ScanWorld> scan(world, cfg);
        scan.start(startSlot, p1->getPositionX(), p1->getPositionY());

        log::info("[InputBuffer] Level scan started (level {}, width {}, limit {} s)...", levelId, cfg.width, s_cfg.scanTimeLimitS);
        auto const t0 = std::chrono::steady_clock::now();
        int64_t const limitUs = static_cast<int64_t>(s_cfg.scanTimeLimitS) * 1000000;
        int64_t nextLogUs = 2000000;
        ipb::ScanStatus st = ipb::ScanStatus::Running;
        while (st == ipb::ScanStatus::Running && usSince(t0) < limitUs) {
            st = scan.run(100000);
            if (usSince(t0) >= nextLogUs) {
                nextLogUs += 2000000;
                log::info("[InputBuffer] Level scan: tick {} ({} states)...", scan.tick(), scan.states());
            }
        }

        ipb::Route route;
        char const* outcome = "";
        if (st == ipb::ScanStatus::Done) {
            route = scan.route();
            outcome = route.truncated ? "cut at an orb/pad/portal or at the tick limit" : "reached the end";
        } else if (st == ipb::ScanStatus::Running) {
            route = scan.partialRoute();
            outcome = "time limit hit (partial route)";
        } else {
            outcome = "NO WAY FOUND";
            log::info("[InputBuffer] Level scan: every path dies by tick {}. This structure looks impossible (or the simulation cannot reproduce it).", scan.failedAtTick());
        }
        scan.releaseAll();
        world.dispose();
        m_scanning = false;
        m_simulating = false;

        bool valid = route.ready && route.act.size() >= 20 && route.rx.back() > route.rx.front() + 1.f;
        if (valid && m_scanObjSeen <= 0) {
            valid = false;
            log::warn("[InputBuffer] Level scan: no solid objects were seen, so collisions were not ready. It will retry later.");
        } else if (route.ready && !valid) {
            log::warn("[InputBuffer] Level scan: the result is unusable (the player position did not advance in the simulation).");
        }
        if (!valid) {
            m_scanFailures++;
            return;
        }
        m_route = std::move(route);
        m_routeLevelId = levelId;
        m_routeOnPrev = false;
        int switches = 0;
        int microTaps = 0;
        int runLen = 1;
        for (size_t i = 1; i < m_route.act.size(); ++i) {
            if (m_route.act[i] != m_route.act[i - 1]) {
                switches++;
                if (runLen < 6) microTaps++;
                runLen = 1;
            } else {
                runLen++;
            }
        }
        log::info("[InputBuffer] Level scan done in {:.1f} s: {} ticks, {} toggles, {} micro-taps ({}). Route active.",
                  usSince(t0) / 1e6, m_route.act.size(), switches, microTaps, outcome);
        setOverlayText(pl, fmt::format("Level scan done: {} ticks | {} toggles ({})",
                                       m_route.act.size(), switches, outcome));
    }

    // Is the real player on the route? If so, which tick of it?
    bool routeLookup(PlayerObject* p1, int& idx) const {
        if (!m_route.ready || m_route.act.empty() || !p1) return false;
        auto const& rx = m_route.rx;
        float const x = p1->getPositionX();
        float const y = p1->getPositionY();
        if (x < rx.front() - 2.f || x > rx.back() + 2.f) return false;
        size_t i = static_cast<size_t>(std::lower_bound(rx.begin(), rx.end(), x) - rx.begin());
        if (i >= rx.size()) i = rx.size() - 1;
        if (i > 0 && std::fabs(rx[i - 1] - x) < std::fabs(rx[i] - x)) i--;
        if (std::fabs(m_route.ry[i] - y) > static_cast<float>(s_cfg.routeTol)) return false;
        idx = static_cast<int>(i);
        return true;
    }

    void routeNote(PlayLayer* pl, bool on) {
        if (!m_route.ready || on == m_routeOnPrev) return;
        m_routeOnPrev = on;
        log::info("[InputBuffer] Route: {}", on ? "following the scanned route" : "off route -> live planner");
        if (overlayVisible(pl)) {
            setOverlayText(pl, on ? "Route: following the scanned route" : "Route: off route -> live planner");
        }
    }

    // For the buffer. -1 = no route information (use the normal logic),
    // 0 = this input already matches the route (let it through), d > 0 = delay by d ticks
    // so it lands where the route toggles.
    int routeDelayFor(PlayerObject* p1, bool push, int maxDelay) const {
        int i = 0;
        if (!routeLookup(p1, i)) return -1;
        bool const want = push;
        if ((m_route.act[static_cast<size_t>(i)] != 0) == want) return 0;
        for (int d = 1; d <= maxDelay; d++) {
            size_t const j = static_cast<size_t>(i + d);
            if (j >= m_route.act.size()) break;
            if ((m_route.act[j] != 0) == want) return d;
        }
        return -1;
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
        m_simUntrustedTick = -1;
        m_simAllowTogglePortal = true;
        m_simVisitedPortals.clear();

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
            } else if (int ri = 0; routeLookup(p1, ri)) {
                // Your input would crash and the scanned route knows the way: use it.
                routeNote(pl, true);
                m_apOverriding = true;
                m_havePlan = false;
                desired = m_route.act[static_cast<size_t>(ri)] != 0;
            } else {
                routeNote(pl, false);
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
            m_assisted = true;
            int ri = 0;
            if (routeLookup(p1, ri)) {
                routeNote(pl, true);
                m_havePlan = false;
                desired = m_route.act[static_cast<size_t>(ri)] != 0;
            } else {
                routeNote(pl, false);
                ensurePlan(pl, p1, p2, isDual);
                desired = m_plan.actionAt(m_planAge);
            }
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
        if ((m_hotkeyDiv++ & 7) != 0) return;  // ~30 Hz instead of 240 Hz (8x fewer Win32 syscalls)
        bool focused = false;
        if (HWND fg = GetForegroundWindow()) {
            DWORD pid = 0;
            GetWindowThreadProcessId(fg, &pid);
            focused = pid == GetCurrentProcessId();
        }
        bool const f6 = focused && (GetAsyncKeyState(VK_F6) & 0x8000) != 0;
        bool const f7 = focused && (GetAsyncKeyState(VK_F7) & 0x8000) != 0;
        bool const f8 = focused && (GetAsyncKeyState(VK_F8) & 0x8000) != 0;
        if (f6 && !m_f6Down) cycleBuffer();
        if (f7 && !m_f7Down) cycleAutopilot();
        if (f8 && !m_f8Down) toggleScanLevel();
        m_f6Down = f6;
        m_f7Down = f7;
        m_f8Down = f8;
#endif
    }

    // ------------------------------------------------------------------------
    //  Buffer decision
    // ------------------------------------------------------------------------

    // Returns how many ticks to delay this input (0 = let it through untouched).
    //
    // Uses snapshot stepping (m_snap1/2) so testing delays 1..32 never re-simulates
    // the pre-action prefix 32 times, and stops early if holding the pre-action state
    // itself dies before the click fires.
    int decideDelay(PlayLayer* pl, PlayerObject* p1, PlayerObject* p2, bool isDual, bool push,
                    bool isWave, bool isMiniWave, int maxDelay, int& ticksFrame0, std::string& note) {
        if (maxDelay <= 0) return 0;
        bool const isFlyTap = !isWave && (p1->m_isBird || p1->m_isSwing ||
                                          (isDual && p2 && (p2->m_isBird || p2->m_isSwing)));
        int const baseHorizon = isMiniWave ? 50 : (isWave ? 65 : (isFlyTap ? 85 : 130));

        // 1. Immediate input, simulated over the base horizon.
        ticksFrame0 = simulateFrom(pl, p1, p2, isDual, push, baseHorizon, false);
        if (ticksFrame0 >= baseHorizon) return 0;
        if (s_cfg.skipOnSpecial && m_simUntrustedTick >= 0 && m_simUntrustedTick <= ticksFrame0) {
            note = "orb/pad/moving hit: input untouched";
            return 0;
        }

        // 2. Advance pre-action state one tick at a time and test the action from each tick.
        bool const dual2 = isDual && m_simPlayer2 && m_snap2 && p2;
        bool const useSnap = m_snap1 && (!isDual || dual2);
        if (useSnap) {
            m_prefixVisitedPortals.clear();
            syncSimPlayer(m_snap1, p1);
            if (dual2) syncSimPlayer(m_snap2, p2);
        }

        int found = 0;
        int bestTicks = ticksFrame0;
        bool prefixUntrusted = false;
        auto const scanStart = std::chrono::steady_clock::now();
        int64_t const scanBudgetUs = s_cfg.fastResponse ? 1500 : (maxDelay >= 16 ? 8000 : 4000);
        int scanLimit = maxDelay;
        if (s_cfg.fastResponse) {
            if (isWave && ticksFrame0 >= 30 && scanLimit > 12) scanLimit = 12;
            else if (!isWave && ticksFrame0 >= (isFlyTap ? 50 : 70) && scanLimit > 8) scanLimit = 8;
        }

        for (int d = 1; d <= scanLimit; d++) {
            if (d > 1 && usSince(scanStart) > scanBudgetUs) break;

            // In Wave, ensure enough post-delay horizon to prove a real clear for large delays (16-32).
            int evalHz = baseHorizon;
            if (isWave) {
                int const need = ticksFrame0 + d + 8;
                int const cap = baseHorizon + 32;
                if (need > evalHz) evalHz = need;
                if (evalHz > cap) evalHz = cap;
            }

            int ticks = 0;
            bool candUntrusted = false;
            if (useSnap) {
                bool const prefixAlive = stepSnapshotOneTick(pl, dual2, !push);
                if (m_simUntrusted) prefixUntrusted = true;
                if (!prefixAlive) break;  // pre-action already dies by tick d: larger delays also die
                if (s_cfg.skipOnSpecial && prefixUntrusted) {
                    if (!found) note = "orb/pad/moving hit: input untouched";
                    break;
                }
                ticks = simulateFrom(pl, m_snap1, dual2 ? m_snap2 : nullptr, isDual, push, evalHz, s_cfg.skipOnSpecial, true);
                candUntrusted = m_simUntrusted;
            } else {
                ticks = getSurvivalTicks(pl, p1, p2, isDual, d, push, evalHz);
                candUntrusted = m_simUntrusted;
            }

            if (s_cfg.skipOnSpecial && candUntrusted) {
                int const minAdvance = isWave ? (d + 8) : 14;
                if (ticks <= ticksFrame0 + minAdvance) continue;
            }

            if (isWave) {
                // getSurvivalTicks/simulateFrom counts POST-delay ticks only.
                // Delaying a turn inside a flat corridor naturally adds ~(1 * delay) post-delay ticks;
                // require clearly more than that. Allow safe corridor partial clears for all delays
                // (including 16 and 32) when the path clearly outlasts the immediate hit.
                if (ticks >= evalHz && (ticks - ticksFrame0) >= d + 8) {
                    found = d;
                    bestTicks = ticks;
                    break;
                }
                if (ticks >= 28 && ticks >= ticksFrame0 + d + 12 && ticks > bestTicks + 2) {
                    found = d;
                    bestTicks = ticks;
                }
            } else if (ticks >= evalHz) {
                found = d;
                bestTicks = ticks;
                break;
            } else if (ticks >= 45 && ticks >= ticksFrame0 + 20 && ticks > bestTicks + 8) {
                found = d;
                bestTicks = ticks;
            }
        }
        if (!found) return 0;

        // 3. Optional experimental Wave dead-end check (off by default).
        if (s_cfg.smartLookahead && isWave) {
            auto plan = planFrom(pl, p1, p2, isDual, !push, {found}, baseHorizon);
            if (!hasWayOut(plan, baseHorizon)) {
                note = "no way out after the delay: input untouched";
                return 0;
            }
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
                if (!m_queue.empty()) return false;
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
            m_queue.clear();
            if (s_cfg.apMode == ApMode::Full || m_apOverriding) return false;  // swallowed
            m_gameHolding = push;  // Rescue, not overriding: zero-latency pass-through
            return true;
        }

        if (!m_enabled) {
            m_gameHolding = push;
            return true;
        }

        // On a scanned route the buffer knows where the path toggles, so the spam guard
        // (which exists because the buffer is blind) must not push it aside.
        int routeIdxNow = 0;
        bool const routeOn = !isDual && s_cfg.routeAssistBuffer && m_route.ready && p1->m_isDart &&
                             routeLookup(p1, routeIdxNow);

        // 1. NEVER touch Ship mode (or Dual with Ship)
        if (p1->m_isShip || (isDual && p2 && p2->m_isShip)) {
            m_queue.clear();
            m_gameHolding = push;
            return true;
        }

        // 2. If inputs are already waiting in the buffer, queue ONE matching follow-up edge
        // to preserve hold duration in Wave/Robot. If a 3rd edge arrives before the first
        // delayed input fires (or spam streak hits), flush straight to raw input with a short
        // cooldown so rapid/uneven spam can NEVER stay permanently stuck behind the mouse.
        if (!m_queue.empty()) {
            int const sinceLast = m_ticksSinceLastInput;
            bool const rapid = sinceLast < s_cfg.spamInterval;
            m_rapidInputStreak = rapid ? m_rapidInputStreak + 1 : 0;
            m_ticksSinceLastInput = 0;
            bool const waveNow = p1->m_isDart || (isDual && p2 && p2->m_isDart);
            bool const spamMode = waveNow || p1->m_isBird || p1->m_isSwing ||
                                  (isDual && p2 && (p2->m_isBird || p2->m_isSwing));
            bool const holdMatters = waveNow || p1->m_isRobot || (isDual && p2 && p2->m_isRobot);
            bool const spamTriggered = spamMode && !routeOn && m_rapidInputStreak >= s_cfg.spamStreak;
            if (spamTriggered || m_queue.size() >= 4 ||
                (m_queue.size() >= 2 && sinceLast < s_cfg.spamInterval + 4)) {
                m_queue.clear();
                m_spamCooldownUntil = m_tick + 10;
                m_gameHolding = push;
                return true;
            }
            PendingInput const& prev = m_queue.back();
            if (prev.push != push) {
                int64_t gap = 1;
                if (holdMatters) {
                    gap = m_tick - prev.arrivedTick;
                    if (gap < 1) gap = 1;
                }
                int64_t fire = prev.fireTick + gap;
                int64_t const maxCap = m_tick + (waveNow ? m_maxTicksWave : m_maxTicksNormal) + 16;
                if (fire > maxCap) fire = maxCap;
                if (fire <= prev.fireTick) fire = prev.fireTick + 1;
                m_queue.push_back({push, fire, m_tick});
            }
            return false;
        }

        // Ignore redundant same-state inputs (e.g. pressing Mouse + Space/Up at the same time)
        if (push == m_gameHolding && m_ticksSinceLastInput < 4) {
            return true;
        }

        bool isWave = p1->m_isDart || (isDual && p2 && p2->m_isDart);
        bool isMiniWave = (p1->m_isDart && p1->m_vehicleSize < 1.0f) ||
                          (isDual && p2 && p2->m_isDart && p2->m_vehicleSize < 1.0f);
        bool isSpamMode = isWave || p1->m_isBird || p1->m_isSwing ||
                          (isDual && p2 && (p2->m_isBird || p2->m_isSwing));

        // 3. STREAK-BASED SPAM GUARD (Wave, UFO, Swing) + post-flush cooldown:
        if (m_ticksSinceLastInput < s_cfg.spamInterval) {
            m_rapidInputStreak++;
        } else {
            m_rapidInputStreak = 0;
        }
        m_ticksSinceLastInput = 0;

        if (!routeOn && ((isSpamMode && m_rapidInputStreak >= s_cfg.spamStreak) || m_tick < m_spamCooldownUntil)) {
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

        char const* act = push ? "PRESS" : "RELEASE";
        int const maxDelay = isWave ? m_maxTicksWave : m_maxTicksNormal;

        // With a scanned route the buffer knows where the path toggles: line the click up with it.
        if (isWave && !isDual && s_cfg.routeAssistBuffer && m_route.ready) {
            int const rd = routeDelayFor(p1, push, maxDelay);
            if (rd == 0) {
                m_gameHolding = push;
                return true;
            }
            if (rd > 0) {
                m_assisted = true;
                log::info("[InputBuffer] ROUTE +{} ticks ({:.2f} frames @ 60fps) {} [Limit: {}]", rd, rd / 4.0f, act, maxDelay);
                setOverlayText(pl, fmt::format("Input Buffer Debug\nROUTE +{} ticks | {}", rd, act));
                m_queue.push_back({push, m_tick + rd, m_tick});
                return false;
            }
        }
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
            m_queue.push_back({push, m_tick + bestDelay, m_tick});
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
            m_queue.clear();
            if (m_gameHolding != m_physicalHolding) {
                m_SimFireButton(pl, m_physicalHolding);
            }
            m_tick++;
            return;
        }

        if (!m_queue.empty()) {
            if (m_queue.front().fireTick <= m_tick) {
                bool const nextPush = m_queue.front().push;
                m_queue.pop_front();
                m_SimFireButton(pl, nextPush);
            }
        } else {
            // FAILSAFE: When no buffer is active, guarantee the game's hold state
            // matches your actual physical mouse button so Wave/Mini Wave can NEVER stay stuck holding!
            if (m_gameHolding != m_physicalHolding) {
                m_SimFireButton(pl, m_physicalHolding);
            }
        }
        m_tick++;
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
    log::info(" [InputBuffer] Windows: F6 buffer stage, F7 autopilot (Off/Rescue/Full), F8 toggle level scan for the current level");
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
    watchSetting<bool>("simulate-portals");
    watchSetting<bool>("skip-on-special");
    watchSetting<bool>("fast-response");
    watchSetting<bool>("smart-lookahead");
    watchSetting<bool>("autopilot-deadend-check");
    watchSetting<std::string>("level-scan");
    watchSetting<std::string>("scan-levels");
    watchSetting<int64_t>("scan-time-limit");
    watchSetting<int64_t>("scan-width");
    watchSetting<int64_t>("route-tolerance");
    watchSetting<bool>("route-assist-buffer");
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
        s_sim.maybeScan(this);  // only does anything for levels enabled for scanning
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
        s_sim.quit(true);
        PlayLayer::onQuit();
    }
};

class $modify(BufEditorLayer, LevelEditorLayer) {
    bool init(GJGameLevel* level, bool unk) {
        bool res = LevelEditorLayer::init(level, unk);
        s_sim.quit(false);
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
                    if (!obj || isObjectDisabled(obj)) continue;
                    if (s_cfg.simulatePortals) {
                        float speedVal = 0.f;
                        SimPortalKind const pk = classifyPortal(obj, speedVal);
                        if (pk != SimPortalKind::None) {
                            if (objectsOverlap(player, obj, 0.f)) {
                                if (!s_sim.tryApplySimPortal(player, obj, pk, speedVal)) {
                                    s_sim.markUntrusted();
                                }
                            }
                            continue;
                        }
                    }
                    if (isSpecialObjectType(obj->m_objectType) &&
                        objectsOverlap(player, obj, 4.f)) {
                        s_sim.markUntrusted();
                    }
                    if (isCollidableObjectType(obj->m_objectType)) {
                        if (s_sim.isObjMoving(obj) && objectsOverlap(player, obj, 16.f)) {
                            s_sim.markUntrusted();
                        }
                        extra.push_back(obj);
                    }
                }
            }
            s_sim.markObjectsSeen(static_cast<int>(extra.size()));
            GJBaseGameLayer::collisionCheckObjects(player, &extra, static_cast<int>(extra.size()), dt);
            return;
        }
        if (PlayLayer::get() && s_sim.isEnabled()) {
            s_sim.trackRealObjects(vec, objectsCount);
        }
        GJBaseGameLayer::collisionCheckObjects(player, vec, objectsCount, dt);
    }

    void playerTouchedRing(PlayerObject* player, RingObject* ring) {
        if (s_sim.isSimulating()) return;
        GJBaseGameLayer::playerTouchedRing(player, ring);
    }
};
