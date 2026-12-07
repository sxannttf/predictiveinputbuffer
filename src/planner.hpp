#pragma once
// Pure C++ lookahead planner (no Geode dependency, unit-testable).
//
// A schedule is: the action for tick 0 (hold / release) plus a strictly
// increasing list of ticks (>= 1) at which the action toggles.
// rollout(hold0, switches, horizon) returns how many ticks the player survives
// (0..horizon). `horizon` means "survived the whole window".
//
// findPlanEx() additionally takes an `accept` callback. A schedule that survives
// the whole window is only returned if accept() says yes. The game side uses it
// to reject plans that survive the window but end in a dead end (it simulates
// a second window starting from the end state). Rejected full-window schedules
// are kept as search nodes, so variants that end somewhere else get tried.

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <utility>
#include <vector>

namespace ipb {

struct PlanConfig {
    int horizon = 48;           // ticks to look ahead
    int maxSwitches = 6;        // max toggles inside one plan (including the prefix)
    int beamWidth = 3;          // partial plans kept per depth
    int64_t budgetUs = 2000;    // wall-clock budget for one search
};

struct Plan {
    bool hold0 = false;
    std::vector<int> switches;
    int survival = 0;
    bool reachedHorizon = false;   // a schedule survived the window AND was accepted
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

// Starting point of a search: initial action plus toggles that are already fixed.
struct Root {
    bool hold0;
    std::vector<int> prefix;
};

template <class Rollout, class Accept>
Plan findPlanEx(Rollout&& rollout, Accept&& accept, std::vector<Root> const& roots,
                PlanConfig const& cfg) {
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
    bool accepted = false;
    int count = 0;

    // Evaluates one schedule. Returns survival; sets `ok` if it survived the
    // whole window and was accepted (then it becomes the result).
    auto consider = [&](bool h0, std::vector<int> const& sw, bool& ok) -> int {
        int const T = rollout(h0, sw, cfg.horizon);
        ++count;
        ok = false;
        if (T >= cfg.horizon && accept(h0, sw)) ok = true;
        // On equal survival the schedule with fewer switches wins; the first one
        // evaluated wins ties (so "keep the current action" beats flipping).
        if (ok || !haveBest || T > best.survival ||
            (T == best.survival && sw.size() < best.switches.size())) {
            best.hold0 = h0;
            best.switches = sw;
            best.survival = T;
            haveBest = true;
        }
        return T;
    };

    auto finish = [&](bool timedOut) -> Plan {
        best.reachedHorizon = accepted;
        best.timedOut = timedOut;
        best.rollouts = count;
        return best;
    };

    std::vector<Node> frontier;
    for (auto const& r : roots) {
        bool ok = false;
        int const T = consider(r.hold0, r.prefix, ok);
        if (ok) { accepted = true; return finish(false); }
        frontier.push_back({r.hold0, r.prefix, T});
        if (expired()) return finish(true);
    }

    // Candidate toggle times are counted back from the predicted death tick (or
    // from the end of the window for rejected full-window schedules): toggling
    // as late as possible keeps the path closest to the straight run.
    static constexpr int kOffsets[] = {0, 1, 2, 3, 4, 6, 8, 12, 16, 24};

    for (int depth = 1; depth <= cfg.maxSwitches; ++depth) {
        std::vector<Node> next;
        for (auto& n : frontier) {
            if (static_cast<int>(n.sw.size()) >= cfg.maxSwitches) continue;
            int const last = n.sw.empty() ? 0 : n.sw.back();
            for (int off : kOffsets) {
                int const s = n.T - off;
                if (s <= last || s < 1) break;  // offsets grow, so s only shrinks
                auto sw = n.sw;
                sw.push_back(s);
                bool ok = false;
                int const T = consider(n.hold0, sw, ok);
                if (ok) { accepted = true; return finish(false); }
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

// Same as before: two roots (keep current action / flip it), everything accepted.
template <class Rollout>
Plan findPlan(Rollout&& rollout, bool currentHold, PlanConfig const& cfg) {
    std::vector<Root> roots{{currentHold, {}}, {!currentHold, {}}};
    return findPlanEx(std::forward<Rollout>(rollout),
                      [](bool, std::vector<int> const&) { return true; }, roots, cfg);
}

}  // namespace ipb
