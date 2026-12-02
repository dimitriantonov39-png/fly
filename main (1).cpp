// Fly Brain Bridge - lets an external fly-connectome simulation (fly_dash.py live) play levels.
//
// Per frame:   mod --"F dt_ms pct f0..f4"--> server --"A 0|1"--> mod presses / releases jump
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
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <limits>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "net.hpp"

using namespace geode::prelude;

namespace {

constexpr float kUnitsPerBlock = 30.f;
constexpr float kLookAheadSeconds = 0.67f;  // same "horizon" the simulator in fly_dash.py uses
constexpr int kReplyTimeoutMs = 15000;      // the brain can be slow on big connectomes
constexpr int kChannels = 13;               // number of senses sent to the brain (must match CHAN_NAMES in fly_dash.py)

struct Box {
    float l, r, b, t;  // left, right, bottom, top in GD units
};

struct Fly {
    FlyNet net;
    std::vector<Box> hazards;  // spikes, saws, animated hazards  sorted by l
    std::vector<Box> solids;   // blocks
    std::vector<Box> slopes;   // ramps
    std::vector<Box> pads;     // jump / gravity / red / spider pads
    std::vector<Box> rings;    // orbs of every kind
    std::vector<Box> portals;  // mode, gravity, size, mirror, dual ... portals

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

// Connecting happens on a background thread: on Windows a refused connection can take ~2 seconds, which
// would freeze the game every few seconds whenever the fly server isn't running.
struct ConnState {
    std::atomic<bool> connecting{false};
    std::mutex mtx;
    FlyNet pending;  // filled by the background thread, then taken by the game thread
    bool ready = false;
    std::chrono::steady_clock::time_point lastTry{};
};

ConnState& conn() {
    static ConnState* s = new ConnState();  // intentionally never destroyed (a detached thread may still use it)
    return *s;
}

bool connectIfNeeded() {
    if (g.net.connected()) return true;
    ConnState& c = conn();
    {
        std::lock_guard<std::mutex> lk(c.mtx);
        if (c.ready) {
            g.net.takeFrom(c.pending);
            c.ready = false;
            if (g.net.connected()) {
                log::info("Connected to the fly server");
                Notification::create("Fly connected", NotificationIcon::Success, 1.f)->show();
                return true;
            }
        }
    }
    auto now = std::chrono::steady_clock::now();
    if (c.connecting.load() || now - c.lastTry < std::chrono::seconds(5)) return false;
    c.lastTry = now;
    c.connecting = true;
    std::string host = setting<std::string>("host");
    int port = static_cast<int>(setting<int64_t>("port"));
    std::thread([host, port, &c] {
        FlyNet n;
        if (n.connect(host, port)) {
            std::lock_guard<std::mutex> lk(c.mtx);
            c.pending.takeFrom(n);
            c.ready = true;
        }
        c.connecting = false;
    }).detach();
    return false;
}

// Lockstep forces every frame to advance exactly 1/fps seconds of game time. If the game draws frames faster
// than that, the level plays too fast, so wait until the frame's real-time slot is over (slower is fine).
void paceFrame(int fps) {
    using clk = std::chrono::steady_clock;
    static clk::time_point next = clk::now();
    auto step = std::chrono::duration_cast<clk::duration>(std::chrono::duration<double>(1.0 / fps));
    auto now = clk::now();
    if (now > next + std::chrono::milliseconds(250)) next = now;  // fell far behind (loading, pause): don't catch up
    next += step;
    if (now < next) {
        auto coarse = next - std::chrono::milliseconds(2);
        if (now < coarse) std::this_thread::sleep_for(coarse - now);
        while (clk::now() < next) {}  // spin the last ~2 ms for accuracy
    }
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

bool isPad(GameObjectType t) {
    switch (t) {
        case GameObjectType::YellowJumpPad:
        case GameObjectType::PinkJumpPad:
        case GameObjectType::GravityPad:
        case GameObjectType::RedJumpPad:
        case GameObjectType::SpiderPad:
            return true;
        default:
            return false;
    }
}

bool isRing(GameObjectType t) {
    switch (t) {
        case GameObjectType::YellowJumpRing:
        case GameObjectType::PinkJumpRing:
        case GameObjectType::GravityRing:
        case GameObjectType::GreenRing:
        case GameObjectType::DropRing:
        case GameObjectType::RedJumpRing:
        case GameObjectType::CustomRing:
        case GameObjectType::DashRing:
        case GameObjectType::GravityDashRing:
        case GameObjectType::SpiderOrb:
        case GameObjectType::TeleportOrb:
            return true;
        default:
            return false;
    }
}

bool isPortal(GameObjectType t) {
    switch (t) {
        case GameObjectType::InverseGravityPortal:
        case GameObjectType::NormalGravityPortal:
        case GameObjectType::ShipPortal:
        case GameObjectType::CubePortal:
        case GameObjectType::InverseMirrorPortal:
        case GameObjectType::NormalMirrorPortal:
        case GameObjectType::BallPortal:
        case GameObjectType::RegularSizePortal:
        case GameObjectType::MiniSizePortal:
        case GameObjectType::UfoPortal:
        case GameObjectType::DualPortal:
        case GameObjectType::SoloPortal:
        case GameObjectType::WavePortal:
        case GameObjectType::RobotPortal:
        case GameObjectType::TeleportPortal:
        case GameObjectType::SpiderPortal:
        case GameObjectType::SwingPortal:
        case GameObjectType::GravityTogglePortal:
            return true;
        default:
            return false;
    }
}

void buildCache(PlayLayer* pl) {
    g.hazards.clear();
    g.solids.clear();
    g.slopes.clear();
    g.pads.clear();
    g.rings.clear();
    g.portals.clear();
    if (!pl->m_objects) return;
    for (auto obj : CCArrayExt<GameObject*>(pl->m_objects)) {
        if (!obj) continue;
        auto type = obj->m_objectType;
        std::vector<Box>* dst = nullptr;
        if (type == GameObjectType::Hazard || type == GameObjectType::AnimatedHazard) dst = &g.hazards;
        else if (type == GameObjectType::Solid) dst = &g.solids;
        else if (type == GameObjectType::Slope) dst = &g.slopes;
        else if (isPad(type)) dst = &g.pads;
        else if (isRing(type)) dst = &g.rings;
        else if (isPortal(type)) dst = &g.portals;
        if (!dst) continue;
        CCRect r = obj->getObjectRect();
        dst->push_back(Box{r.getMinX(), r.getMaxX(), r.getMinY(), r.getMaxY()});
    }
    auto byLeft = [](Box const& a, Box const& b) { return a.l < b.l; };
    for (auto* v : {&g.hazards, &g.solids, &g.slopes, &g.pads, &g.rings, &g.portals}) {
        std::sort(v->begin(), v->end(), byLeft);
    }
    log::info("Fly cache: {} hazards, {} solids, {} slopes, {} pads, {} orbs, {} portals", g.hazards.size(),
              g.solids.size(), g.slopes.size(), g.pads.size(), g.rings.size(), g.portals.size());
}

// ---- what the fly "sees" -------------------------------------------------------------------------------
// Channel order (must match CHAN_NAMES in fly_dash.py):
//  0 spike-loom  1 block-loom  2 on-ground  3 rising  4 falling
//  5 pad-loom    6 orb-loom    7 portal-loom  8 slope-loom
//  9 mode-ball  10 mode-flying (ship / ufo / wave)  11 gravity-flipped  12 mode-other (robot / spider / swing)
// "Loom" grows as the time until the next object of that kind shrinks. When gravity is flipped the world is
// mirrored vertically, so "below me" always means "the way gravity pulls".

std::array<float, kChannels> sense(PlayerObject* p) {
    CCRect pr = p->getObjectRect();
    float pLeft = pr.getMinX(), pRight = pr.getMaxX(), pBottom = pr.getMinY(), pTop = pr.getMaxY();
    bool flipped = p->m_isUpsideDown;
    if (flipped) {
        float oldBottom = pBottom;
        pBottom = -pTop;
        pTop = -oldBottom;
    }
    auto lo = [&](Box const& b) { return flipped ? -b.t : b.b; };  // bottom edge as seen with gravity pointing down
    auto hi = [&](Box const& b) { return flipped ? -b.b : b.t; };  // top edge

    float speedUnits = std::max(1.f, g.speedBps) * kUnitsPerBlock;
    float reach = speedUnits * kLookAheadSeconds + 60.f;
    constexpr float kInf = std::numeric_limits<float>::infinity();

    auto first = [&](std::vector<Box> const& v) {
        return std::lower_bound(v.begin(), v.end(), pLeft - 150.f, [](Box const& b, float x) { return b.l < x; });
    };

    float dSpike = kInf, dBlock = kInf;
    for (auto it = first(g.hazards); it != g.hazards.end() && it->l < pRight + reach; ++it) {
        if (it->r < pLeft) continue;                              // already behind us
        if (hi(*it) <= pBottom) continue;                         // we are above it
        if (lo(*it) >= pTop + 2.f * kUnitsPerBlock) continue;     // way above our head
        dSpike = std::min(dSpike, std::max(0.f, it->l - pRight));
    }
    for (auto it = first(g.solids); it != g.solids.end() && it->l < pRight + reach; ++it) {
        if (it->r < pLeft) continue;
        if (hi(*it) <= pBottom + 2.f) continue;  // floor under our feet, not an obstacle
        if (lo(*it) >= pTop) continue;           // ceiling above us
        dBlock = std::min(dBlock, std::max(0.f, it->l - pRight));
    }

    // pads, orbs, portals, ramps: anything of that kind ahead within a generous vertical band
    auto scanAhead = [&](std::vector<Box> const& v, float below, float above) {
        float best = kInf;
        for (auto it = first(v); it != v.end() && it->l < pRight + reach; ++it) {
            if (it->r < pLeft) continue;
            if (hi(*it) <= pBottom - below) continue;
            if (lo(*it) >= pTop + above) continue;
            best = std::min(best, std::max(0.f, it->l - pRight));
        }
        return best;
    };
    float dPad = scanAhead(g.pads, 2.f * kUnitsPerBlock, 4.f * kUnitsPerBlock);
    float dRing = scanAhead(g.rings, 0.3f * kUnitsPerBlock, 0.3f * kUnitsPerBlock);  // only orbs at the cube's own height
    float dPortal = scanAhead(g.portals, 3.f * kUnitsPerBlock, 5.f * kUnitsPerBlock);
    float dSlope = scanAhead(g.slopes, -2.f, 0.f);

    auto loom = [&](float dist) {
        float ttc = dist / speedUnits;
        return ttc >= kLookAheadSeconds ? 0.f : std::pow(1.f - ttc / kLookAheadSeconds, 2.f);
    };

    float vy = static_cast<float>(p->m_yVelocity);
    if (flipped) vy = -vy;
    bool grounded = p->m_isOnGround;
    auto flag = [](bool b) { return b ? 1.f : 0.f; };
    return {loom(dSpike),
            loom(dBlock),
            flag(grounded),
            flag(vy > 0.f),
            flag(!grounded && vy < 0.f),
            loom(dPad),
            loom(dRing),
            loom(dPortal),
            loom(dSlope),
            flag(p->m_isBall),
            flag(p->m_isShip || p->m_isBird || p->m_isDart),
            flag(flipped),
            flag(p->m_isRobot || p->m_isSpider || p->m_isSwing)};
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
        std::string msg;
        char tmp[64];
        std::snprintf(tmp, sizeof tmp, "F %.3f %.3f", dt * 1000.f, pct);
        msg = tmp;
        for (float v : f) {
            std::snprintf(tmp, sizeof tmp, " %.4f", v);
            msg += tmp;
        }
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
        if (g.net.connected() && PlayLayer::get() && enabled()) {
            int fps = static_cast<int>(setting<int64_t>("fixed-fps"));
            if (fps > 0) {
                dt = 1.f / static_cast<float>(fps);
                if (setting<bool>("realtime-pacing")) paceFrame(fps);
            }
        }
        CCScheduler::update(dt);
    }
};
