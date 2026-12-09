#pragma once
// Level route scan: a tick-by-tick beam search over the player's actions.
//
// At every tick it keeps the set of states that are still alive (one per
// quantized height, so it behaves like a reachability DP over height). Dead
// ends die out by themselves, because a branch that cannot continue simply
// stops producing children. When a state reaches the end, the route is read
// back through the parent links. No Geode dependency: the game side supplies a
// `World` with snapshot slots.
//
// World API:
//   int  allocSlot();  void freeSlot(int);
//   StepResult step(int src, bool hold, int dst);  // advance a COPY of src one tick
//   bool layerDone(int tick);                      // true: scan is past the end
//
// A StepResult carries `boundary` = "the simulation cannot be trusted from here
// on" (for example an orb/pad/portal appeared). The route is cut there.

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <unordered_map>
#include <vector>

namespace ipb {

struct StepResult {
    bool alive = false;
    bool finished = false;   // reached the end of the level
    bool boundary = false;   // simulation no longer trustworthy ahead
    float x = 0.f, y = 0.f;  // state after the step
};

struct Route {
    bool ready = false;
    bool truncated = false;             // ended at a boundary / time limit / tick cap
    std::vector<uint8_t> act;           // act[i]: 1 = hold during tick i
    std::vector<float> rx, ry;          // state BEFORE tick i
};

struct ScanConfig {
    int width = 48;                 // max states kept per tick
    int maxTicks = 240 * 180;       // hard cap (3 minutes of level)
    float yQuant = 0.1f;            // states closer than this in height are duplicates
    int boundaryGraceTicks = 240;   // boundaries in the first ticks are ignored (start portals)
};

enum class ScanStatus { Running, Done, Failed };

template <class World>
class BeamScan {
public:
    BeamScan(World& world, ScanConfig cfg) : w_(world), cfg_(cfg) {}

    void start(int startSlot, float x0, float y0) {
        cur_.clear();
        layers_.clear();
        cur_.push_back({startSlot, -1, 0, x0, y0});
        layers_.push_back({{-1, 0, x0, y0}});
        tick_ = 0;
        status_ = ScanStatus::Running;
        route_ = Route{};
    }

    // Advances until the budget is used up (checked once per tick).
    ScanStatus run(int64_t budgetUs) {
        using Clock = std::chrono::steady_clock;
        auto const t0 = Clock::now();
        while (status_ == ScanStatus::Running) {
            stepLayer();
            if (status_ != ScanStatus::Running) break;
            if (std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - t0).count() >=
                budgetUs)
                break;
        }
        return status_;
    }

    // Builds a route from the current frontier (used when the time limit hits).
    // Valid up to the current tick; the last state is NOT guaranteed to continue.
    Route partialRoute() {
        Route r;
        if (cur_.empty() || tick_ < 1) return r;
        buildRoute(tick_, static_cast<int>(cur_.size() / 2), -1, r);
        r.truncated = true;
        return r;
    }

    void releaseAll() {
        for (auto& n : cur_) w_.freeSlot(n.slot);
        cur_.clear();
    }

    ScanStatus status() const { return status_; }
    int tick() const { return tick_; }
    int failedAtTick() const { return failedAt_; }
    Route const& route() const { return route_; }
    size_t states() const { return cur_.size(); }

private:
    struct Node { int slot; int parent; uint8_t act; float x, y; };
    struct Meta { int parent; uint8_t act; float x, y; };

    void stepLayer() {
        if (tick_ >= cfg_.maxTicks) {
            buildRoute(tick_, static_cast<int>(cur_.size() / 2), -1, route_);
            route_.truncated = true;
            finishOk();
            return;
        }

        std::vector<Node> next;
        std::unordered_map<int64_t, int> seen;
        seen.reserve(cur_.size() * 2 + 2);

        for (size_t i = 0; i < cur_.size(); ++i) {
            // Try first the same action as the parent (keeps routes smooth).
            uint8_t const first = cur_[i].act;
            for (int k = 0; k < 2; ++k) {
                bool const hold = (k == 0) ? first != 0 : first == 0;
                int const slot = w_.allocSlot();
                StepResult const r = w_.step(cur_[i].slot, hold, slot);
                if (!r.alive) {
                    w_.freeSlot(slot);
                    continue;
                }
                bool const cut = r.finished || (r.boundary && tick_ >= cfg_.boundaryGraceTicks);
                if (cut) {
                    // Route ends here: it includes the action just taken.
                    buildRoute(tick_, static_cast<int>(i), hold ? 1 : 0, route_);
                    route_.truncated = !r.finished;
                    w_.freeSlot(slot);
                    for (size_t j = i; j < cur_.size(); ++j) w_.freeSlot(cur_[j].slot);
                    for (auto& n : next) w_.freeSlot(n.slot);
                    cur_.clear();
                    finishOk();
                    return;
                }
                int64_t const key = static_cast<int64_t>(std::llround(r.y / cfg_.yQuant));
                if (seen.find(key) != seen.end()) {
                    w_.freeSlot(slot);
                    continue;
                }
                seen[key] = static_cast<int>(next.size());
                next.push_back({slot, static_cast<int>(i), static_cast<uint8_t>(hold ? 1 : 0), r.x, r.y});
            }
            w_.freeSlot(cur_[i].slot);
        }
        cur_.clear();

        if (next.empty()) {
            status_ = ScanStatus::Failed;
            failedAt_ = tick_;
            return;
        }

        // Too many states: keep an evenly spread subset by height, so every
        // region of free space stays represented.
        if (static_cast<int>(next.size()) > cfg_.width) {
            std::stable_sort(next.begin(), next.end(),
                             [](Node const& a, Node const& b) { return a.y < b.y; });
            std::vector<Node> kept;
            kept.reserve(cfg_.width);
            int last = -1;
            for (int k = 0; k < cfg_.width; ++k) {
                int idx = static_cast<int>(std::llround(
                    static_cast<double>(k) * (next.size() - 1) / (cfg_.width - 1)));
                if (idx == last) continue;
                last = idx;
                kept.push_back(next[idx]);
            }
            // free the rest
            size_t kp = 0;
            for (size_t n = 0; n < next.size(); ++n) {
                if (kp < kept.size() && kept[kp].slot == next[n].slot) ++kp;
                else w_.freeSlot(next[n].slot);
            }
            next = std::move(kept);
        }

        std::vector<Meta> metas;
        metas.reserve(next.size());
        for (auto const& n : next) metas.push_back({n.parent, n.act, n.x, n.y});
        layers_.push_back(std::move(metas));
        cur_ = std::move(next);
        ++tick_;

        if (w_.layerDone(tick_)) {
            // Past the end of the level: any surviving state will do.
            buildRoute(tick_, static_cast<int>(cur_.size() / 2), -1, route_);
            route_.truncated = false;
            releaseAll();
            finishOk();
        }
    }

    void finishOk() { status_ = ScanStatus::Done; route_.ready = !route_.act.empty(); }

    // layer = tick index of the node, node = index inside that layer,
    // finalAct >= 0 adds one more action (the step that finished the scan).
    void buildRoute(int layer, int node, int finalAct, Route& out) {
        int const len = layer + (finalAct >= 0 ? 1 : 0);
        out.act.assign(len, 0);
        out.rx.assign(len, 0.f);
        out.ry.assign(len, 0.f);
        int idx = node;
        if (finalAct >= 0) {
            out.act[layer] = static_cast<uint8_t>(finalAct);
            out.rx[layer] = layers_[layer][idx].x;
            out.ry[layer] = layers_[layer][idx].y;
        }
        for (int t = layer; t >= 1; --t) {
            Meta const& m = layers_[t][idx];
            out.act[t - 1] = m.act;
            idx = m.parent;
            out.rx[t - 1] = layers_[t - 1][idx].x;
            out.ry[t - 1] = layers_[t - 1][idx].y;
        }
        out.ready = !out.act.empty();
    }

    World& w_;
    ScanConfig cfg_;
    std::vector<Node> cur_;
    std::vector<std::vector<Meta>> layers_;
    int tick_ = 0;
    int failedAt_ = -1;
    ScanStatus status_ = ScanStatus::Running;
    Route route_;
};

}  // namespace ipb
