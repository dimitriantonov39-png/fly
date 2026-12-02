// Fly Brain Bridge - lets an external fly-connectome simulation (fly_dash.py live) play levels.
//
// Per frame:   mod --"F dt_ms pct f0..f12"--> server --"A 0|1"--> mod presses / releases jump
// Per attempt: mod --"HELLO id stars name"--> server --"BEST n"--> (fly's best % on this level)
//              mod --"E dead|won pct reward"--> server --"OK"
//
// Reward  : +reward-per-percent * (1 + stars)^difficulty-power for every NEW percent above the fly's best
// Punish  : -death-penalty * (1 - pct/100) on death (early deaths hurt more)

#include <Geode/Geode.hpp>
#include <Geode/modify/CCScheduler.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <initializer_list>
#include <limits>
#include <string>
#include <vector>

#include "net.hpp"

using namespace geode::prelude;

namespace {

constexpr float kUnitsPerBlock = 30.f;
constexpr float kLookAheadSeconds = 0.67f;  // same "horizon" the simulator in fly_dash.py uses
constexpr int kReplyTimeoutMs = 15000;      // the brain can be slow on big connectomes

struct Box {
    float l, r, b, t;  // left, right, bottom, top in GD units
};

struct Fly {
    FlyNet net;
    std::vector<Box> hazards;  // spikes, saws, animated hazards, ... sorted by l
    std::vector<Box> solids;   // solid blocks                         sorted by l
    std::vector<Box> pads;     // jump / gravity / spider pads         sorted by l
    std::vector<Box> orbs;     // jump / gravity / dash orbs            sorted by l
    std::vector<Box> portals;  // mode / gravity / size portals         sorted by l
    std::vector<Box> slopes;   // sloped surfaces                       sorted by l

    bool started = false;  // HELLO sent for this attempt
    bool ended = false;    // death / completion already reported
    bool pressed = false;  // is the fly currently holding jump
    int best = 0;          // fly's best % on this level (from the server, frozen per generation)
    double reward = 0.0;   // reward accumulated this attempt
    float mult = 1.f;      // difficulty multiplier
    float lastX = -1.f;
    float speedBps = 10.4f;  // blocks per second, measured
    std::chrono::steady_clock::time_point lastConnectTry{};
} g;

template <class T>
T setting(char const* key) {
    return Mod::get()->getSettingValue<T>(key);
}

bool enabled() { return setting<bool>("enabled"); }

bool connectIfNeeded() {
    if (g.net.connected()) return true;
    auto now = std::chrono::steady_clock::now();
    if (now - g.lastConnectTry < std::chrono::seconds(3)) return false;
    g.lastConnectTry = now;
    if (g.net.connect(setting<std::string>("host"), static_cast<int>(setting<int64_t>("port")))) {
        log::info("Connected to the fly server");
        Notification::create("Fly connected", NotificationIcon::Success, 1.f)->show();
        return true;
    }
    return false;
}

void dropConnection(char const* why) {
    log::warn("Fly server connection lost: {}", why);
    g.net.close();
    g.started = false;
    g.pressed = false;
    Notification::create("Fly disconnected", NotificationIcon::Error, 1.5f)->show();
}

bool exchange(std::string const& msg, std::string& reply, int timeoutMs = kReplyTimeoutMs) {
    if (!g.net.sendLine(msg) || !g.net.recvLine(reply, timeoutMs)) {
        dropConnection("send/receive failed");
        return false;
    }
    return true;
}

bool isPlayable(PlayLayer* pl) {
    return pl && enabled() && pl->m_player1 && pl->m_level && !pl->m_isPracticeMode && !pl->m_level->isPlatformer();
}

// ---- level geometry cache (built once per level load) ------------------------------------------------

template <class... Types>
bool objectIs(GameObject* obj, Types... types) {
    const auto type = obj->m_objectType;
    return ((type == types) || ...);
}

void buildCache(PlayLayer* pl) {
    g.hazards.clear();
    g.solids.clear();
    g.pads.clear();
    g.orbs.clear();
    g.portals.clear();
    g.slopes.clear();
    if (!pl->m_objects) return;

    for (auto obj : CCArrayExt<GameObject*>(pl->m_objects)) {
        if (!obj) continue;
        const auto type = obj->m_objectType;
        CCRect r = obj->getObjectRect();
        Box box{r.getMinX(), r.getMaxX(), r.getMinY(), r.getMaxY()};

        if (objectIs(obj, GameObjectType::Hazard, GameObjectType::AnimatedHazard,
                     GameObjectType::CollisionObject)) {
            g.hazards.push_back(box);
        }
        if (type == GameObjectType::Solid) g.solids.push_back(box);
        if (objectIs(obj, GameObjectType::YellowJumpPad, GameObjectType::PinkJumpPad,
                     GameObjectType::RedJumpPad, GameObjectType::GravityPad,
                     GameObjectType::SpiderPad)) {
            g.pads.push_back(box);
        }
        if (objectIs(obj, GameObjectType::YellowJumpRing, GameObjectType::PinkJumpRing,
                     GameObjectType::RedJumpRing, GameObjectType::GravityRing,
                     GameObjectType::GreenRing, GameObjectType::DropRing,
                     GameObjectType::CustomRing, GameObjectType::DashRing,
                     GameObjectType::GravityDashRing, GameObjectType::SpiderOrb,
                     GameObjectType::TeleportOrb)) {
            g.orbs.push_back(box);
        }
        if (objectIs(obj, GameObjectType::CubePortal, GameObjectType::ShipPortal,
                     GameObjectType::BallPortal, GameObjectType::UfoPortal,
                     GameObjectType::WavePortal, GameObjectType::RobotPortal,
                     GameObjectType::SpiderPortal, GameObjectType::SwingPortal,
                     GameObjectType::DualPortal, GameObjectType::SoloPortal,
                     GameObjectType::RegularSizePortal, GameObjectType::MiniSizePortal,
                     GameObjectType::InverseMirrorPortal, GameObjectType::NormalMirrorPortal,
                     GameObjectType::TeleportPortal, GameObjectType::InverseGravityPortal,
                     GameObjectType::NormalGravityPortal, GameObjectType::GravityTogglePortal)) {
            g.portals.push_back(box);
        }
        if (type == GameObjectType::Slope) g.slopes.push_back(box);
    }

    auto byLeft = [](Box const& a, Box const& b) { return a.l < b.l; };
    std::sort(g.hazards.begin(), g.hazards.end(), byLeft);
    std::sort(g.solids.begin(), g.solids.end(), byLeft);
    std::sort(g.pads.begin(), g.pads.end(), byLeft);
    std::sort(g.orbs.begin(), g.orbs.end(), byLeft);
    std::sort(g.portals.begin(), g.portals.end(), byLeft);
    std::sort(g.slopes.begin(), g.slopes.end(), byLeft);
    log::info("Fly cache: {} hazards, {} solids, {} pads, {} orbs, {} portals, {} slopes",
              g.hazards.size(), g.solids.size(), g.pads.size(), g.orbs.size(),
              g.portals.size(), g.slopes.size());
}

// ---- what the fly "sees" -------------------------------------------------------------------------------
// 13 channels: spike/block looming, body motion, pads/orbs/portals/slopes looming,
// and the current game mode / gravity. Loom increases as time-to-contact shrinks.

float distanceToNext(std::vector<Box> const& objects, float pLeft, float pRight,
                     float pBottom, float pTop, float reach) {
    float nearest = std::numeric_limits<float>::infinity();
    auto it = std::lower_bound(objects.begin(), objects.end(), pLeft - 150.f,
                               [](Box const& b, float x) { return b.l < x; });
    for (; it != objects.end() && it->l < pRight + reach; ++it) {
        if (it->r < pLeft) continue;
        // Include elevated orbs/portals, but ignore unrelated geometry far above/below the player.
        if (it->t < pBottom - 180.f || it->b > pTop + 300.f) continue;
        nearest = std::min(nearest, std::max(0.f, it->l - pRight));
    }
    return nearest;
}

float loomFromDistance(float dist, float speedUnits) {
    float ttc = dist / speedUnits;
    return ttc >= kLookAheadSeconds ? 0.f : std::pow(1.f - ttc / kLookAheadSeconds, 2.f);
}

std::array<float, 13> sense(PlayerObject* p) {
    CCRect pr = p->getObjectRect();
    float pLeft = pr.getMinX(), pRight = pr.getMaxX();
    float pBottom = pr.getMinY(), pTop = pr.getMaxY();
    float speedUnits = std::max(1.f, g.speedBps) * kUnitsPerBlock;
    float reach = speedUnits * kLookAheadSeconds + 60.f;

    float dSpike = distanceToNext(g.hazards, pLeft, pRight, pBottom, pTop, reach);
    float dBlock = distanceToNext(g.solids, pLeft, pRight, pBottom, pTop, reach);
    float dPad = distanceToNext(g.pads, pLeft, pRight, pBottom, pTop, reach);
    float dOrb = distanceToNext(g.orbs, pLeft, pRight, pBottom, pTop, reach);
    float dPortal = distanceToNext(g.portals, pLeft, pRight, pBottom, pTop, reach);
    float dSlope = distanceToNext(g.slopes, pLeft, pRight, pBottom, pTop, reach);

    float vy = static_cast<float>(p->m_yVelocity);
    if (p->m_isUpsideDown) vy = -vy;
    bool grounded = p->m_isOnGround;
    bool flyingMode = p->m_isShip || p->m_isBird || p->m_isDart;
    bool otherMode = p->m_isRobot || p->m_isSpider || p->m_isSwing;

    return {
        loomFromDistance(dSpike, speedUnits),
        loomFromDistance(dBlock, speedUnits),
        grounded ? 1.f : 0.f,
        vy > 0.f ? 1.f : 0.f,
        (!grounded && vy < 0.f) ? 1.f : 0.f,
        loomFromDistance(dPad, speedUnits),
        loomFromDistance(dOrb, speedUnits),
        loomFromDistance(dPortal, speedUnits),
        loomFromDistance(dSlope, speedUnits),
        p->m_isBall ? 1.f : 0.f,
        flyingMode ? 1.f : 0.f,
        p->m_isUpsideDown ? 1.f : 0.f,
        otherMode ? 1.f : 0.f
    };
}

// ---- reward / punishment -------------------------------------------------------------------------------

void rewardProgress(float pct) {
    int ip = std::min(100, static_cast<int>(std::floor(pct)));
    if (ip > g.best) {
        double gain = (ip - g.best) * setting<double>("reward-per-percent") * g.mult;
        g.reward += gain;
        g.best = ip;
    }
}

bool startAttempt(PlayLayer* pl) {
    if (!connectIfNeeded()) return false;

    GJGameLevel* lvl = pl->m_level;
    int id = lvl->m_levelID.value();
    int stars = lvl->m_stars.value();
    std::string name = lvl->m_levelName;
    std::replace(name.begin(), name.end(), ' ', '_');
    if (name.empty()) name = "unnamed";

    double effStars = stars > 0 ? stars : setting<double>("unrated-stars");
    g.mult = static_cast<float>(std::pow(1.0 + effStars, setting<double>("difficulty-power")));

    char hello[256];
    std::snprintf(hello, sizeof hello, "HELLO %d %d %s", id, stars, name.c_str());
    std::string reply;
    if (!exchange(hello, reply)) return false;
    g.best = 0;
    if (reply.rfind("BEST ", 0) == 0) g.best = std::atoi(reply.c_str() + 5);

    g.reward = 0.0;
    g.started = true;
    g.ended = false;
    g.pressed = false;
    g.lastX = -1.f;
    return true;
}

void endAttempt(PlayLayer* pl, bool won) {
    if (!g.started || g.ended) return;
    g.ended = true;

    float pct = won ? 100.f : pl->getCurrentPercent();
    rewardProgress(pct);  // credit the last frames before the verdict
    if (!won) g.reward -= setting<double>("death-penalty") * (1.0 - pct / 100.0);

    char msg[128];
    std::snprintf(msg, sizeof msg, "E %s %.2f %.3f", won ? "won" : "dead", pct, g.reward);
    std::string reply;
    exchange(msg, reply, 5000);
    log::info("Attempt over: {} at {:.1f}%  reward {:.1f}", won ? "BEAT IT" : "died", pct, g.reward);
}

}  // namespace

// ============================================================================================
// Hooks
// ============================================================================================

class $modify(FlyBase, GJBaseGameLayer) {
    void update(float dt) {
        auto pl = PlayLayer::get();
        if (!pl || static_cast<GJBaseGameLayer*>(pl) != static_cast<GJBaseGameLayer*>(this) || !isPlayable(pl) ||
            g.ended ||
            pl->m_player1->m_isDead) {
            GJBaseGameLayer::update(dt);
            return;
        }
        if (!g.started && !startAttempt(pl)) {
            GJBaseGameLayer::update(dt);
            return;
        }

        PlayerObject* p = pl->m_player1;
        float x = p->getPositionX();
        if (g.lastX >= 0.f && dt > 0.f) {
            g.speedBps = std::clamp((x - g.lastX) / dt / kUnitsPerBlock, 2.f, 30.f);
        }
        g.lastX = x;

        float pct = pl->getCurrentPercent();
        rewardProgress(pct);

        auto f = sense(p);
        char msg[512];
        std::snprintf(msg, sizeof msg,
                      "F %.3f %.3f %.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f",
                      dt * 1000.f, pct,
                      f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7],
                      f[8], f[9], f[10], f[11], f[12]);
        std::string reply;
        if (exchange(msg, reply) && reply.rfind("A ", 0) == 0) {
            bool press = reply.size() > 2 && reply[2] == '1';
            if (press != g.pressed) {
                this->handleButton(press, 1, true);  // button 1 = jump, player 1
                g.pressed = press;
            }
        }
        GJBaseGameLayer::update(dt);
    }
};

class $modify(FlyPlay, PlayLayer) {
    void setupHasCompleted() {
        PlayLayer::setupHasCompleted();
        buildCache(this);
    }

    void resetLevel() {
        PlayLayer::resetLevel();
        g.started = false;  // next update() starts a fresh attempt (HELLO / BEST)
        g.ended = false;
        g.pressed = false;
        g.lastX = -1.f;
    }

    void destroyPlayer(PlayerObject* player, GameObject* object) {
        bool wasDead = m_player1 && m_player1->m_isDead;
        PlayLayer::destroyPlayer(player, object);
        if (isPlayable(this) && !wasDead && m_player1 && m_player1->m_isDead) endAttempt(this, false);
    }

    void levelComplete() {
        if (isPlayable(this)) endAttempt(this, true);
        PlayLayer::levelComplete();
    }
};

// Lockstep: while the fly is connected, give the game a fixed time step so every frame waits for the brain
// and the simulation is the same no matter how slow the server is.
class $modify(FlyScheduler, CCScheduler) {
    void update(float dt) {
        int fps = static_cast<int>(setting<int64_t>("fixed-fps"));
        if (fps > 0 && g.net.connected() && enabled() && PlayLayer::get()) dt = 1.f / static_cast<float>(fps);
        CCScheduler::update(dt);
    }
};
