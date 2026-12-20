// The ON / OFF switch for running games (WDB_LIVE, docs/MEAT3.md "The switch"): pure decisions, unit-tested
// (tests/unit/test_live.cpp). The watcher (live.cpp) re-reads the WDB_CONFIG file and feeds next_live(); the mirror
// front applies the result at the application's next present (sync.cpp live_apply).
#pragma once

#include <cctype>
#include <cstdint>
#include <optional>
#include <string>

namespace wdb::live {

// What the statistics lines report as live=.
//  On                the layer runs as configured (two devices).
//  Off               WDB_LIVE=off: the running game was (or will be, at its next present) dropped to device A alone.
//  OffRestartNeeded  WDB_LIVE went back to on after an off: the layer does not turn two devices back on in a running
//                    game (see turn_on_sound() below); meat3 shows "restart the game to turn it back on".
enum class Live : uint8_t { On, Off, OffRestartNeeded };

inline const char* to_string(Live l) {
    switch (l) {
        case Live::On: return "on";
        case Live::Off: return "off";
        case Live::OffRestartNeeded: return "off_restart_needed";
    }
    return "?";
}

// WDB_LIVE: on | off (also the boolean spellings). "" -> on (the default). Anything else -> nullopt (kept as it was).
inline std::optional<bool> parse_live(const std::string& s) {
    std::string t;
    for (char c : s) {
        if (!std::isspace(static_cast<unsigned char>(c))) t += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    if (t.empty() || t == "on" || t == "1" || t == "true" || t == "yes") return true;
    if (t == "off" || t == "0" || t == "false" || t == "no") return false;
    return std::nullopt;
}

// Turning two devices back on in a running game is not done (DECISIONS: WDB_LIVE addendum). After AFR's turn-off the
// pacer and the frame-start gate are off for good (F7) and the present thread's state is single-owner; after a mirror
// degrade every object created since exists on A only (UnwrapCtx in_mask) and B has missed submits, memory writes and
// layout transitions. Neither can be re-armed without rebuilding B from A's state, which the layer cannot observe.
inline constexpr bool turn_on_sound() { return false; }

// What a re-read of the file decides. `want_on` is the file's WDB_LIVE (nullopt: unparsable, nothing changes).
struct LiveStep {
    Live next = Live::On;
    bool log_off = false;      // LIVE_OFF requested: one INFO line (the watcher)
    bool log_restart = false;  // LIVE_ON_RESTART_NEEDED: one INFO line, once per process
};
inline LiveStep next_live(Live cur, std::optional<bool> want_on, bool restart_told) {
    LiveStep s;
    s.next = cur;
    if (!want_on) return s;
    if (!*want_on) {
        // Off from On, or back to plain off from OffRestartNeeded (the owner turned it off again: nothing to restart for).
        s.next = Live::Off;
        s.log_off = cur == Live::On;
        return s;
    }
    if (cur == Live::On) return s;
    // On after an off: the running game stays on A (turn_on_sound() is false).
    s.next = turn_on_sound() ? Live::On : Live::OffRestartNeeded;
    s.log_restart = s.next == Live::OffRestartNeeded && !restart_told;
    return s;
}

// Whether a device must be dropped to A at the application's present: any state but On.
inline bool must_drop(Live l) { return l != Live::On; }

// ---- "off" means the second GPU is idle (afr) -------------------------------------------------------------------------
// After WDB_LIVE=off has turned AFR off (AFR_OFF reason=live_off) device B would keep executing the mirrored work, as after
// every other AFR turn-off. For live_off only, B is put to rest through the D1 degrade (MIRROR_B_DEGRADED reason=live_off,
// the path mirror mode takes at once) at the first application present at which nothing B owes is outstanding. Every other
// turn-off reason keeps B executing (docs/MEAT3.md section 9). Applied in sync.cpp live_apply, after the application's
// present (a frame boundary), each present until it has happened.
struct RestIn {
    bool switch_off = false;    // must_drop(state()): the owner's switch is off
    bool afr_off_live = false;  // AFR is off on the device with reason live_off (any other reason: B keeps running)
    bool b_healthy = false;     // B is still in use (Healthy): not yet degraded nor lost
    uint32_t presents_queued = 0;   // records in the deferred present queue (afr::records_queued): a frame B rendered may be
                                    // among them, its handover (B's copy-out, the transport's slot) still to come
    uint32_t results_owed = 0;      // results records not yet delivered from B (queries / readback, ResCore undelivered)
    int64_t queries_on_b = 0;       // queries whose result exists on B only (afr::queries_on_b)
    uint32_t copies_in_flight = 0;  // overlapped dependency copies not yet resolved (WDB_AFR_DEPSYNC_WAIT=gpu, afr::dsync::
                                    // jobs_in_flight): B's copy-out or copy-in of a job may still be queued behind B's work
};
enum class RestWhy : uint8_t { Rest, SwitchOn, OtherReason, NotHealthy, PresentsQueued, ResultsOwed, QueriesOnB, CopiesInFlight };
inline const char* to_string(RestWhy w) {
    switch (w) {
        case RestWhy::Rest: return "rest";
        case RestWhy::SwitchOn: return "switch_on";
        case RestWhy::OtherReason: return "other_reason";
        case RestWhy::NotHealthy: return "not_healthy";
        case RestWhy::PresentsQueued: return "presents_queued";
        case RestWhy::ResultsOwed: return "results_owed";
        case RestWhy::QueriesOnB: return "queries_on_b";
        case RestWhy::CopiesInFlight: return "copies_in_flight";
    }
    return "?";
}
// The first condition that holds back the rest, in this order; Rest when B may be degraded now.
inline RestWhy b_rest_after_live_off(const RestIn& in) {
    if (!in.switch_off) return RestWhy::SwitchOn;
    if (!in.afr_off_live) return RestWhy::OtherReason;
    if (!in.b_healthy) return RestWhy::NotHealthy;
    if (in.presents_queued) return RestWhy::PresentsQueued;
    if (in.results_owed) return RestWhy::ResultsOwed;
    if (in.queries_on_b > 0) return RestWhy::QueriesOnB;
    if (in.copies_in_flight) return RestWhy::CopiesInFlight;
    return RestWhy::Rest;
}

// Milliseconds from the file's modification (CLOCK_REALTIME ns) to `now_ns` (same clock); 0 when the clock went back.
inline uint64_t age_ms(uint64_t mtime_ns, uint64_t now_ns) { return now_ns > mtime_ns ? (now_ns - mtime_ns) / 1000000ull : 0; }

}  // namespace wdb::live
