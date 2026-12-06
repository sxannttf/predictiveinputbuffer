#pragma once
// Pure C++ lookahead planner for the Wave autopilot.
// No Geode dependency on purpose: it only needs a "rollout" callable, so the
// search logic can be unit-tested outside the game.
//
// A schedule is: the action for tick 0 (hold / release) plus a strictly
// increasing list of ticks (>= 1) at which the action toggles.
// rollout(hold0, switches, horizon) returns how many ticks the player survives
// (0..horizon). A return value of `horizon` means "survived the whole window".

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <utility>
#include <vector>

namespace ipb {

struct PlanConfig {
    int horizon = 48;           // ticks to look ahead
    int maxSwitches = 6;        // max toggles inside one plan
    int beamWidth = 3;          // partial plans kept per depth
    int64_t budgetUs = 2000;    // wall-clock budget for one search
};

struct Plan {
    bool hold0 = false;
    std::vector<int> switches;
    int survival = 0;
    bool reachedHorizon = false;
    bool timedOut = false;
    int rollouts = 0;

    // Action to apply at `tick` (0 = the tick the plan was made for).
    bool actionAt(int tick) const {
        bool h = hold0;
        for (int s : switches) {
            if (s <= tick) h = !h;
            else break;
        }
        return h;
    }
};

template <class Rollout>
Plan findPlan(Rollout&& rollout, bool currentHold, PlanConfig const& cfg) {
    using Clock = std::chrono::steady_clock;
    auto const start = Clock::now();
    auto expired = [&] {
        return std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count() >=
               cfg.budgetUs;
    };

    struct Node {
        bool hold0;
        std::vector<int> sw;
        int T;
    };

    Plan best;
    bool haveBest = false;
    int count = 0;

    // Evaluates one schedule and keeps the best seen. On equal survival the
    // schedule with fewer switches wins; the first one evaluated wins ties
    // (so "keep the current action" is preferred over flipping).
    auto consider = [&](bool h0, std::vector<int> const& sw) -> int {
        int T = rollout(h0, sw, cfg.horizon);
        ++count;
        if (!haveBest || T > best.survival ||
            (T == best.survival && sw.size() < best.switches.size())) {
            best.hold0 = h0;
            best.switches = sw;
            best.survival = T;
            haveBest = true;
        }
        return T;
    };

    auto finish = [&](bool timedOut) -> Plan {
        best.reachedHorizon = best.survival >= cfg.horizon;
        best.timedOut = timedOut;
        best.rollouts = count;
        return best;
    };

    std::vector<Node> frontier;
    for (bool h : {currentHold, !currentHold}) {
        std::vector<int> none;
        int T = consider(h, none);
        if (T >= cfg.horizon) return finish(false);
        frontier.push_back({h, std::move(none), T});
    }

    // Candidate toggle times are counted back from the predicted death tick:
    // toggling as late as possible keeps the path closest to the straight run.
    static constexpr int kOffsets[] = {0, 1, 2, 3, 4, 6, 8, 12, 16, 24};

    for (int depth = 1; depth <= cfg.maxSwitches; ++depth) {
        std::vector<Node> next;
        for (auto& n : frontier) {
            int const last = n.sw.empty() ? 0 : n.sw.back();
            for (int off : kOffsets) {
                int const s = n.T - off;
                if (s <= last || s < 1) break;  // offsets grow, so s only shrinks
                auto sw = n.sw;
                sw.push_back(s);
                int const T = consider(n.hold0, sw);
                if (T >= cfg.horizon) return finish(false);
                next.push_back({n.hold0, std::move(sw), T});
                if (expired()) return finish(true);
            }
        }
        if (next.empty()) break;
        std::stable_sort(next.begin(), next.end(), [](Node const& a, Node const& b) {
            if (a.T != b.T) return a.T > b.T;
            return a.sw.size() < b.sw.size();
        });
        if (static_cast<int>(next.size()) > cfg.beamWidth) next.resize(cfg.beamWidth);
        frontier = std::move(next);
    }
    return finish(false);
}

}  // namespace ipb
