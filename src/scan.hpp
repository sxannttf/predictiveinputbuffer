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
    float yQuant = 0.5f;            // states closer than this in height are duplicates (reduces float-noise bloat)
    int boundaryGraceTicks = 240;   // boundaries in the first ticks are ignored (start portals)
    int minHoldTicks = 6;           // toggles faster than this get penalized heavily (avoids impossible spam)
};

enum class ScanStatus { Running, Done, Failed };

template <class World>
class BeamScan {
public:
    BeamScan(World& world, ScanConfig cfg) : w_(world), cfg_(cfg) {}

    void start(int startSlot, float x0, float y0) {
        cur_.clear();
        layers_.clear();
        cur_.push_back({startSlot, -1, 0, x0, y0, 0, 1, 0});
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
        buildRoute(tick_, pickBestIndex(cur_), -1, r);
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
    struct Node {
        int slot;
        int parent;
        uint8_t act;
        float x, y;
        int switches;
        int holdLen;
        int cost;
    };
    struct Meta { int parent; uint8_t act; float x, y; };

    int pickBestIndex(std::vector<Node> const& nodes) const {
        if (nodes.empty()) return 0;
        int bestIdx = 0;
        int bestCost = nodes[0].cost;
        float midY = 0.f;
        for (auto const& n : nodes) midY += n.y;
        midY /= static_cast<float>(nodes.size());
        float bestDist = std::fabs(nodes[0].y - midY);
        for (size_t i = 1; i < nodes.size(); ++i) {
            float const d = std::fabs(nodes[i].y - midY);
            if (nodes[i].cost < bestCost || (nodes[i].cost == bestCost && d < bestDist)) {
                bestCost = nodes[i].cost;
                bestDist = d;
                bestIdx = static_cast<int>(i);
            }
        }
        return bestIdx;
    }

    int transitionCost(Node const& parent, bool hold, bool otherAlive) const {
        int c = parent.cost;
        bool const toggled = (tick_ > 0) && ((hold ? 1 : 0) != parent.act);
        if (toggled) {
            c += 3;  // prefer fewer, smoother clicks overall
            if (parent.holdLen < cfg_.minHoldTicks) {
                // Heavily penalize humanly-unrealistic rapid spam (still allowed if forced).
                c += (parent.holdLen < 2) ? 100 : 20;
            }
        }
        if (!otherAlive) {
            c += 1;  // tie-breaker away from walls/spikes without adding extra clicks
        }
        return c;
    }

    void stepLayer() {
        if (tick_ >= cfg_.maxTicks) {
            buildRoute(tick_, pickBestIndex(cur_), -1, route_);
            route_.truncated = true;
            finishOk();
            return;
        }

        std::vector<Node> next;
        std::unordered_map<int64_t, size_t> seen;
        seen.reserve(cur_.size() * 2 + 2);

        bool haveCut = false;
        bool cutFinished = false;
        int cutParent = -1;
        uint8_t cutAct = 0;
        int cutCost = 0;

        for (size_t i = 0; i < cur_.size(); ++i) {
            Node const& parent = cur_[i];
            // Try both actions so we know whether this height has clearance (both alive)
            // or hugs a wall/spike (only one alive).
            uint8_t const first = parent.act;
            int childSlot[2] = {-1, -1};
            StepResult childRes[2];
            bool childHold[2] = {false, false};
            bool childAlive[2] = {false, false};

            for (int k = 0; k < 2; ++k) {
                bool const hold = (k == 0) ? (first != 0) : (first == 0);
                int const slot = w_.allocSlot();
                StepResult const r = w_.step(parent.slot, hold, slot);
                childHold[k] = hold;
                childRes[k] = r;
                if (!r.alive) {
                    w_.freeSlot(slot);
                } else {
                    childSlot[k] = slot;
                    childAlive[k] = true;
                }
            }
            w_.freeSlot(parent.slot);

            for (int k = 0; k < 2; ++k) {
                if (!childAlive[k]) continue;
                bool const hold = childHold[k];
                StepResult const& r = childRes[k];
                int const slot = childSlot[k];
                bool const otherAlive = childAlive[1 - k];
                int const cost = transitionCost(parent, hold, otherAlive);
                bool const toggled = (tick_ > 0) && ((hold ? 1 : 0) != parent.act);
                int const sw = parent.switches + (toggled ? 1 : 0);
                int const hl = (tick_ > 0 && !toggled) ? (parent.holdLen + 1) : 1;

                bool const cut = r.finished || (r.boundary && tick_ >= cfg_.boundaryGraceTicks);
                if (cut) {
                    w_.freeSlot(slot);
                    if (!haveCut || (r.finished && !cutFinished) ||
                        (r.finished == cutFinished && cost < cutCost)) {
                        haveCut = true;
                        cutFinished = r.finished;
                        cutParent = static_cast<int>(i);
                        cutAct = static_cast<uint8_t>(hold ? 1 : 0);
                        cutCost = cost;
                    }
                    continue;
                }

                int64_t const key = static_cast<int64_t>(std::llround(r.y / cfg_.yQuant));
                auto it = seen.find(key);
                if (it != seen.end()) {
                    size_t const existingIdx = it->second;
                    if (cost < next[existingIdx].cost) {
                        // Replace spammy/edge-hugging duplicate with the smoother path.
                        w_.freeSlot(next[existingIdx].slot);
                        next[existingIdx] = {slot, static_cast<int>(i), static_cast<uint8_t>(hold ? 1 : 0),
                                             r.x, r.y, sw, hl, cost};
                    } else {
                        w_.freeSlot(slot);
                    }
                    continue;
                }
                seen[key] = next.size();
                next.push_back({slot, static_cast<int>(i), static_cast<uint8_t>(hold ? 1 : 0),
                                r.x, r.y, sw, hl, cost});
            }
        }
        cur_.clear();

        if (haveCut) {
            for (auto& n : next) w_.freeSlot(n.slot);
            buildRoute(tick_, cutParent, static_cast<int>(cutAct), route_);
            route_.truncated = !cutFinished;
            finishOk();
            return;
        }

        if (next.empty()) {
            status_ = ScanStatus::Failed;
            failedAt_ = tick_;
            return;
        }

        // Too many states: split height into evenly spaced buckets so every region
        // (and fork) stays represented, and inside each bucket keep the LOWEST-COST
        // (smoothest, least-spammy, away-from-walls) state.
        if (static_cast<int>(next.size()) > cfg_.width) {
            std::stable_sort(next.begin(), next.end(),
                             [](Node const& a, Node const& b) { return a.y < b.y; });
            std::vector<Node> kept;
            kept.reserve(cfg_.width);
            std::vector<uint8_t> keepMask(next.size(), 0);
            size_t const total = next.size();
            int const buckets = cfg_.width;
            for (int b = 0; b < buckets; ++b) {
                size_t const lo = (static_cast<size_t>(b) * total) / static_cast<size_t>(buckets);
                size_t hi = (static_cast<size_t>(b + 1) * total) / static_cast<size_t>(buckets);
                if (hi <= lo) continue;
                size_t best = lo;
                for (size_t idx = lo + 1; idx < hi; ++idx) {
                    if (next[idx].cost < next[best].cost) best = idx;
                }
                keepMask[best] = 1;
            }
            for (size_t idx = 0; idx < total; ++idx) {
                if (keepMask[idx]) kept.push_back(next[idx]);
                else w_.freeSlot(next[idx].slot);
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
            // Past the end of the level: pick the smoothest, best-centered surviving path.
            buildRoute(tick_, pickBestIndex(cur_), -1, route_);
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
