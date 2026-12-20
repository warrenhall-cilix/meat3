// AFR frame-start gate (Stage 2b, lane latency-gate; research background/pacing-and-prior-art.md 9.4, "anti-lag" in
// spirit; integration: docs/stage2b/P8-latency.integration.md). Pure and clock-injected, like the pacer (afr_pace.h): it
// reads no clock, calls no Vulkan, takes no lock, allocates nothing after construction and uses no libm. Every call is
// made with the caller's leaf lock held; GateStats is relaxed atomics read lock-free. Unit-tested on synthetic traces:
// tests/unit/test_afr_gate.cpp.
//
// The problem. A GPU-bound game runs ahead of its GPUs: it starts frame N+1 (and samples input for it) while the card
// that will render N+1 is still busy with an earlier frame, so the frame's work waits in that card's queue and the
// picture is older than it needs to be. The layer cannot make a frame render faster. It can delay the moment the game is
// allowed to start its next frame, so that the frame's first work reaches its card just as the card becomes free.
//
// What the gate decides. Once per application frame, at the call whose return lets the game start its next frame (the
// "gated call": the return of the application's vkQueuePresentKHR for games that present from their frame loop, opt-in,
// see Site below; the frame-latency token for vkd3d-proton, see the integration note), the time at which that call may
// return. Nothing else.
// Hard rules, each unit-tested:
//   - delay only: start_at >= now. The gate never makes anything happen earlier and never signals a fence, a semaphore
//     or a frame-latency token: the caller only ever sleeps before returning a result it already has;
//   - a delay is at most one target interval I (= max(S_A, S_B) / 2, the pair's period) and at most Params::cap_ns;
//   - no delay while: mode off; AFR off on the device (set_off, for good); the ownership pattern is not a strict
//     alternation; warm-up (the first warmup_frames frames after a swapchain is created, and until both the service
//     time of B and the game's start-to-first-submit time have min_samples samples); cooloff_frames after a late frame;
//     the game is CPU-bound, or otherwise would not queue work (the queue it would have had without the gate, averaged,
//     is not positive: why=no_queue); no queue is predicted for the next frame's card (no_slack).
//
// How the delay is computed (decide). With o = the owner of the next frame, S_o its service time, c_k the game's time
// from the gated return to its first submit, F the predicted moment card o is free (its frames already presented,
// chained from the latest completion seen):
//     q        = S_o * q_pm / 1000 + min_margin + extra          (q_pm per mode, extra adapts, below)
//     D_queue  = (F - q - c_k) - now                              the first submit lands with q of work still queued
//     D_space  = min(last_start + I * alpha_pm / 1000 - now,      frame starts spaced by 0.9 I (research 9.4's rule),
//                    D_queue + q)                                 but never a first submit after the card is free
//     D        = min(max(D_queue, D_space), I, cap)   when D_queue > 0, else no delay (no_slack)
// The spacing term evens the game's frame starts (its animation clock): vkd3d-proton's token and a frame loop both let
// the game start frames in pairs. It only spends the queue target's slack: a spacing delay allowed to idle the card
// repeats every frame in the pacing lane's model and cost 3-5 % of frame rate there (P8 integration note, section 9).
//
// What keeps it from oscillating or starving a card. The measurement is the queue each frame actually met:
// q_obs = (owner's previous frame complete) - (this frame's first submit), from exact completion times only. A naive
// gate that delays the next start by the last q_obs it saw oscillates (the effect of a delay shows up two frames later,
// on the same card), and one that aims at zero queue starves a card on every bit of jitter (tests: "naive gates").
// This gate is a feed-forward prediction (state, not an integrator: no wind-up) plus two feedbacks:
//   - extra: when a queue-bound delay was followed by the card idling (q_obs < -tolerance), extra += min(idle, I/2);
//     otherwise it decays by 1/16 per observed frame. Bounded by I/2;
//   - no_queue (CPU-bound): qn = q_obs + delay applied before that frame, EMA weight 1/8; qn <= 0 means the game would
//     not have queued anything without the gate, so the gate stays off until it does.
// c_k is measured from the gated return, so any wait the game makes on its own (a fence, a latency semaphore) is
// included at first: the estimate errs long, the delay short, and it converges as the gate absorbs those waits.
// Effective delay. A delay only moved the frame's start if the game did not then wait on something of its own anyway.
// With t_b the gated call's natural return, the delay lost to an own wait is the larger of two estimates: C - t_b, with
// C the game's present call of the previous frame (a single game thread cannot start frame n before it has presented
// n-1: exact for vkd3d-proton's token, never binding at site `present`, where the gated call is that present), and
// w = (kick - t_start) - ck_floor beyond idle_tolerance_ns, ck_floor a slowly rising floor of (first submit - gated
// return), which catches a new wait but learns a lasting one as CPU time. eff = delay - min(delay, lost) is right frame
// by frame but is not the counterfactual: the own constraint (the previous present) was often pushed by the gate's
// earlier delays, so the whole chain moved. In the lane's model saved computed from eff under-reads the true age
// reduction by up to 4x (vkd3d-shaped, c = 8 ms) where the raw delay is within 20 %, while qn from the raw delay
// over-reads the queue the game would have had by about 2 ms and qn from eff under-reads it by about 3 ms. So: qn
// uses eff (an under-read only switches the gate off sooner), saved and idle use the raw delay, and the absorbed part
// is reported beside them (absorbed, absorbed_us_total) so a reader can bound saved from below. Both stay estimates
// where the game's own wait is invisible to the layer (a render-thread engine's hand-off from its game thread).
//
// Blind spot. The queue and the idle are measured at the frame's FIRST submit. A frame whose first submit is small (an
// upload) and whose bulk arrives later can leave its card idle between the two, which neither q_obs nor cost_pm sees:
// they under-count the frame-rate cost for such games. The two-card run compares the real release rate, off against
// ultra, with cost_pm (integration note, section 10).
//
// Where the gated call is (Site). Only where the thread whose call is delayed is the thread that starts the next frame
// and samples its input. That is not decidable from the layer for an unknown engine (a render or RHI thread also
// presents and submits everything), so site `present` is opt-in (WDB_AFR_LATENCY_SITE=present) and is still refused
// while SiteProbe sees a contradiction. Site `token` delays the application's wait on the frame-end timeline the recon
// found (dep_track.h FrameEnd); `auto` chooses it only when that detection is confident (token_refusal) and `none`
// otherwise, never `present`. See choose_site.
//
// Modes (WDB_AFR_LATENCY, off by default): how much of the card's work the next frame's first submit should find still
// queued ahead of it, in frames of that card's service time:
//   off   : no gate; the game's own limit decides. In the model, vkd3d-proton's default latency of 3 under AFR gives
//           about 0.45 frame queued at the first submit and 2.3 frames presented-not-released at each present call;
//   low   : 1/4 frame plus 0.5 ms (model: 0.22 frame, 2.0 ahead);
//   ultra : 1/16 frame plus 0.5 ms (model: 0.07 - 0.2 frame, 1.2 - 1.7 ahead; the interval and the cap bound the rest).
// The integration note has the table these figures come from; they are a model's, not a measurement's. In P1's pipeline
// as specified, most of what `low` saves at the release is lost again behind A's work before the image is complete
// (integration note 9.3): judge a mode by afr_latency.h's k2img, not by the release.
#pragma once

#include "afr_latency.h"  // lat::Hist, lat::LineBuf

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <string_view>

namespace wdb::mirror::afr::gate {

// ---- WDB_AFR_LATENCY ------------------------------------------------------------------------------------------------
enum class Mode : uint8_t { Off, Low, Ultra };
inline std::optional<Mode> parse_mode(std::string_view s) {
    if (s == "off") return Mode::Off;
    if (s == "low") return Mode::Low;
    if (s == "ultra") return Mode::Ultra;
    return std::nullopt;
}
inline const char* to_string(Mode m) { return m == Mode::Low ? "low" : (m == Mode::Ultra ? "ultra" : "off"); }

// ---- WDB_AFR_LATENCY_SITE and the site probe -------------------------------------------------------------------------
// Where the integration applies the gate. none: nowhere (the gate object exists and decides nothing). present: the
// return of the application's vkQueuePresentKHR. token: the return of the application's vkWaitSemaphores on the frame-end
// timeline (vkd3d-proton's frame-latency wait; the recon's frame-end detection names the semaphore and its waiter).
enum class Site : uint8_t { None, Present, Token };
inline const char* to_string(Site s) { return s == Site::Present ? "present" : (s == Site::Token ? "token" : "none"); }
enum class SiteKnob : uint8_t { Auto, Present, None, Token };
inline std::optional<SiteKnob> parse_site_knob(std::string_view s) {
    if (s == "auto") return SiteKnob::Auto;
    if (s == "present") return SiteKnob::Present;
    if (s == "none") return SiteKnob::None;
    if (s == "token") return SiteKnob::Token;
    return std::nullopt;
}
inline const char* to_string(SiteKnob k) {
    return k == SiteKnob::Present ? "present" : (k == SiteKnob::None ? "none" : (k == SiteKnob::Token ? "token" : "auto"));
}
// From VkApplicationInfo::pEngineName (nullptr = not given). The names are the ones Mesa's drirc keys on; confirm both
// from a Stage 0 log.
enum class Engine : uint8_t { Unknown, Vkd3d, Dxvk, Other };
inline Engine classify_engine(const char* name) {
    if (!name) return Engine::Unknown;
    const std::string_view n(name);
    if (n.substr(0, 5) == "vkd3d") return Engine::Vkd3d;
    if (n == "DXVK") return Engine::Dxvk;
    return n.empty() ? Engine::Unknown : Engine::Other;
}

// Necessary, not sufficient, conditions for site `present`, watched for the device's whole life: the same thread makes
// every application present and the first forwarded submit after each present, and no other thread submits to the
// queue the application presents on (the application's own VkQueue lock is held across the gate's sleep: a thread that
// submits to that queue would be blocked by it). A render thread that presents and submits everything also passes;
// that is why the site is opt-in. One contradiction refuses the site for good (the thread structure does not change
// with a swapchain). Thread ids and queues are opaque 64-bit values.
class SiteProbe {
public:
    static constexpr uint32_t kFrames = 64;
    enum class State : uint8_t { Probing, Ok, Refused };
    void on_present(uint64_t tid, uint64_t queue) {
        if (state_ == State::Refused) return;
        if (!have_) {
            have_ = true;
            tid_ = tid;
            queue_ = queue;
        } else if (tid != tid_) {
            return refuse("present_thread");
        } else if (queue != queue_) {
            return refuse("present_queue");
        }
        want_first_ = true;
        if (++presents_ >= kFrames && state_ == State::Probing) state_ = State::Ok;
    }
    // Every forwarded vkQueueSubmit / vkQueueSubmit2 of the application (before or after the present thread exists).
    void on_submit(uint64_t tid, uint64_t queue) {
        if (state_ == State::Refused || !have_) return;  // before the first present: loading, not frames
        if (queue == queue_ && tid != tid_) return refuse("other_thread_on_present_queue");
        if (want_first_) {
            want_first_ = false;
            if (tid != tid_) return refuse("first_submit_thread");
        }
    }
    State state() const { return state_; }
    const char* why() const { return why_; }

private:
    void refuse(const char* w) {
        state_ = State::Refused;
        why_ = w;
    }
    State state_ = State::Probing;
    const char* why_ = "probing";
    bool have_ = false, want_first_ = false;
    uint64_t tid_ = 0, queue_ = 0;
    uint32_t presents_ = 0;
};

struct SiteChoice {
    Site site = Site::None;
    const char* why = "";  // for AFR_GATE site_why=
};

// ---- the token site (integration note 4.4) ----------------------------------------------------------------------------
// The recon's frame-end detection (dep_track.h FrameEnd, Tracker::frame_end()), copied by the layer so this header does not
// depend on the tracker. sem is the semaphore's wrapper, compared by identity only.
struct TokenFacts {
    bool found = false;
    const void* sem = nullptr;
    uint32_t candidates = 0;  // semaphores that meet the frame-end rule now
    uint64_t sig_tid = 0;     // the present thread, which signals it
    uint64_t waiter_tid = 0;  // the thread that waits on it with successive values (0: none seen)
    uint64_t waits_seq = 0;   // successful single-semaphore waits by waiter_tid with a rising value
};
inline constexpr uint64_t kTokenMinWaits = 8;  // auto: the waiter has waited with rising values at least this often
// Why the token site may not act now, or nullptr when it may. explicit_knob (WDB_AFR_LATENCY_SITE=token): only a detected
// frame end and a known waiter are needed. auto adds confidence: one candidate only, kTokenMinWaits rising waits, and a waiter
// that is not the thread that presents (a dedicated wait thread, vkd3d-proton's vkd3d-swapchain-sync shape). A wait on the
// presenting thread is either a frame loop (the token is its frame start: right) or a render or submission thread (vkd3d-proton
// under some versions, a render-thread engine: the delay then holds work built from input already sampled); the layer cannot
// tell them apart, for the same reason site `present` is opt-in (DECISIONS 25), so only the knob reaches it.
inline const char* token_refusal(const TokenFacts& t, bool explicit_knob) {
    if (!t.found) return "no_frame_end";
    if (!t.waiter_tid) return "no_waiter";
    if (explicit_knob) return nullptr;
    if (t.candidates != 1) return "frame_end_ambiguous";
    if (t.waits_seq < kTokenMinWaits) return "token_waits";
    if (t.waiter_tid == t.sig_tid) return "waiter_presents";
    return nullptr;
}
// Is this successful wait the token (the only call the token site delays)? One semaphore, the frame-end one, waited on by
// the detected waiter with a value above the last token's (a drain that waits for an older or equal value is not a frame start).
inline bool is_token_wait(const TokenFacts& t, uint32_t count, const void* sem, uint64_t tid, uint64_t value, uint64_t last_value) {
    return t.found && count == 1 && sem && sem == t.sem && tid && tid == t.waiter_tid && value > last_value;
}
// Maps a token's value v to the application frame it lets start: L = (frame number of the next present call) - v, learnt as
// the mode of the last kSamples tokens (warm-up until then; a tie goes to the newer value). Pure; the caller holds its lock.
class TokenMap {
public:
    static constexpr uint32_t kSamples = 8;
    void on_token(uint64_t v) {
        pending_ = true;
        v_ = v;
    }
    // The application's present call for `frame`: closes the pending token's sample.
    void on_call(uint64_t frame) {
        if (!pending_) return;
        pending_ = false;
        d_[n_++ % kSamples] = static_cast<int64_t>(frame) - static_cast<int64_t>(v_);
    }
    // The next frame a token of value v starts; false during warm-up or when it would be negative.
    bool next_frame(uint64_t v, uint64_t* out) const {
        if (n_ < kSamples) return false;
        int64_t best = 0;
        uint32_t best_c = 0;
        for (uint32_t i = 0; i < kSamples; ++i) {
            const uint32_t j = (n_ - 1 - i) % kSamples;  // newest first: a tie keeps the newer value
            uint32_t c = 0;
            for (uint32_t m = 0; m < kSamples; ++m) c += d_[m] == d_[j];
            if (c > best_c) best_c = c, best = d_[j];
        }
        const int64_t f = static_cast<int64_t>(v) + best;
        if (f < 0) return false;
        *out = static_cast<uint64_t>(f);
        return true;
    }
    bool lead(int64_t* l) const {
        uint64_t f;
        if (!next_frame(1u << 30, &f)) return false;
        *l = static_cast<int64_t>(f) - (1 << 30);
        return true;
    }
    void reset() {
        n_ = 0;
        pending_ = false;
    }

private:
    int64_t d_[kSamples] = {};
    uint32_t n_ = 0;
    bool pending_ = false;
    uint64_t v_ = 0;
};

// The site in effect now. vkd3d-proton and DXVK present from their own submission thread: never `present` there, even
// when asked. `auto` never chooses `present` (no evidence that an unknown engine starts frames on its presenting thread);
// it chooses `token` when the frame-end detection is confident (token_refusal) and `none` otherwise. DXVK: never (it has no
// frame-latency timeline the gate may delay; its present thread is its submission thread). The explicit `token` knob takes
// any engine but DXVK once a frame end and its waiter are known.
inline SiteChoice choose_site(SiteKnob k, Engine e, const SiteProbe& probe, const TokenFacts& tk) {
    if (k == SiteKnob::None) return {Site::None, "knob"};
    if (e == Engine::Dxvk) return {Site::None, "dxvk"};
    if (k == SiteKnob::Auto || k == SiteKnob::Token) {
        if (const char* r = token_refusal(tk, k == SiteKnob::Token)) return {Site::None, r};
        return {Site::Token, k == SiteKnob::Token ? "token_knob" : "token_confident"};
    }
    if (e == Engine::Vkd3d) return {Site::None, "vkd3d"};
    switch (probe.state()) {
        case SiteProbe::State::Ok: return {Site::Present, "probe_ok"};
        case SiteProbe::State::Probing: return {Site::None, "probing"};
        default: return {Site::None, probe.why()};
    }
}
inline SiteChoice choose_site(SiteKnob k, Engine e, const SiteProbe& probe) { return choose_site(k, e, probe, TokenFacts{}); }

// The gate's sleep, sliced like every other layer wait (research 9.4): sleep until the returned time, then call again.
// Returns 0 when the sleep is over: the delay is reached, or the device's gate epoch moved since the decision (device
// loss, swapchain destroyed or replaced, vkDeviceWaitIdle / vkQueueWaitIdle, AFR turned off), which opens the gate at
// once. Never later than start_at.
inline uint64_t sleep_until_slice(uint64_t now, uint64_t start_at, uint64_t slice_ns, uint64_t epoch_at_decision,
                                  uint64_t epoch_now) {
    if (epoch_now != epoch_at_decision || now >= start_at) return 0;
    const uint64_t end = slice_ns && start_at - now > slice_ns ? now + slice_ns : start_at;
    return end;
}

// Why a decision delayed or not (the first rule that applied).
// no_queue: the game would not have queued work on its cards without the gate: it is CPU-bound, or its own limit
// already starts frames just in time (a game that waits for its previous frame on the same card).
enum class Why : uint8_t { Gated, Off, AfrOff, Pattern, Warmup, NoQueue, Late, NoSlack, kCount };
inline const char* to_string(Why w) {
    static const char* const k[] = {"gated", "off", "afr_off", "pattern", "warmup", "no_queue", "late", "no_slack"};
    return static_cast<size_t>(w) < sizeof(k) / sizeof(k[0]) ? k[static_cast<size_t>(w)] : "?";
}
// Which term set a gated delay.
enum class Bound : uint8_t { None, Queue, Spacing, Interval, Cap, kCount };
inline const char* to_string(Bound b) {
    static const char* const k[] = {"none", "queue", "spacing", "interval", "cap"};
    return static_cast<size_t>(b) < sizeof(k) / sizeof(k[0]) ? k[static_cast<size_t>(b)] : "?";
}

enum class Reset : uint8_t { Soft, Hard };

// Compile-time defaults, not knobs (the pacer's reasoning, P7 A3.7): the two-card day measures them through AFR_GATE.
struct Params {
    uint32_t low_q_pm = 250, ultra_q_pm = 62;
    uint64_t min_margin_ns = 500'000;
    uint64_t cap_ns = 20'000'000;         // absolute cap on one delay
    uint32_t alpha_pm = 900;              // frame-start spacing, as the pacer's release rule
    bool spacing = true;
    uint32_t ema_shift = 3, outlier_mult = 3;
    uint32_t warmup_frames = 16, min_samples = 4;
    uint32_t late_mult = 2, cooloff_frames = 8;
    uint64_t idle_tolerance_ns = 250'000; // q_obs below -this after a queue-bound delay counts as starving the card
    uint64_t max_interval_ns = 100'000'000;
};

struct Decision {
    uint64_t start_at = 0;     // the gated call may return at max(now, start_at); start_at >= now always
    uint64_t delay_ns = 0;     // start_at - now
    uint64_t interval_ns = 0;  // I at decision time (0 before any sample)
    uint64_t free_at = 0;      // predicted moment the next frame's card is free (0 when not computed)
    Why why = Why::Off;
    Bound bound = Bound::None;
};

// Everything AFR_GATE prints; written under the caller's lock, read lock-free.
struct GateStats {
    std::atomic<uint64_t> decisions{0}, gated{0}, starved{0}, late{0}, ck_skipped{0}, resets_soft{0}, resets_hard{0};
    std::atomic<uint64_t> by_why[static_cast<size_t>(Why::kCount)] = {};
    std::atomic<uint64_t> by_bound[static_cast<size_t>(Bound::kCount)] = {};
    lat::Hist delay;                      // gated decisions only
    // from frames whose queue was observed (q_obs): GPU idle the gate caused, the age it removed (estimate), the GPU
    // service those frames took
    std::atomic<uint64_t> observed{0}, observed_gated{0}, idle_ns{0}, saved_ns{0}, busy_ns{0};
    // gated frames whose delay was (partly) spent waiting on the game's own constraint anyway, and the delay lost so
    std::atomic<uint64_t> absorbed{0}, absorbed_ns{0};
    // gauges
    std::atomic<uint64_t> g_svc_ns[2] = {}, g_ck_ns{0}, g_interval_ns{0}, g_extra_ns{0}, g_q_target_ns{0};
    std::atomic<int64_t> g_qn_ns{0};
    std::atomic<uint8_t> g_no_queue{0};
};

class Gate {
public:
    static constexpr uint32_t kFlight = 8;  // frames per card the gate tracks (presented, completion not yet superseded)
    static constexpr uint32_t kPending = 4; // decisions waiting for their frame's present call (the token runs <= 2 ahead)

    Gate(Mode m, bool alternating, Params p = {}) : p_(p), mode_(m), alternating_(alternating) {}

    // The application's present call for `frame` (inline or deferred), owner and its resolved first submit (P7
    // critique 5: the frame's kick, else the previous present's call time).
    void on_call(uint64_t frame, uint8_t owner, uint64_t t_kick, uint64_t t_call) {
        const uint8_t o = owner ? 1 : 0;
        Flight e;
        e.frame = frame;
        e.kick = t_kick ? t_kick : t_call;
        for (Pending& pd : pending_) {
            if (!pd.valid || pd.frame != frame) continue;
            e.delay = pd.delay;
            e.bound = pd.bound;
            e.eff = pd.delay;
            // the game's time from the gated return to its first submit
            if (pd.has_start) {
                if (e.kick >= pd.start) {
                    const uint64_t s = e.kick - pd.start;
                    // the part of the delay the game would have spent waiting anyway (see the top): its previous
                    // present came after the natural return, or s exceeds its usual CPU time
                    if (pd.delay) {
                        const uint64_t tb = pd.start >= pd.delay ? pd.start - pd.delay : 0;
                        uint64_t w = have_prev_call_ && prev_call_frame_ + 1 == frame && prev_call_ > tb ? prev_call_ - tb : 0;
                        const uint64_t wk = ck_n_ && s > ck_floor_ ? s - ck_floor_ : 0;
                        if (wk > p_.idle_tolerance_ns && wk > w) w = wk;
                        const uint64_t lost = w < pd.delay ? w : pd.delay;
                        e.eff = pd.delay - lost;
                        if (lost) {
                            st_.absorbed.fetch_add(1, std::memory_order_relaxed);
                            st_.absorbed_ns.fetch_add(lost, std::memory_order_relaxed);
                        }
                    }
                    if (ck_n_ == 0 || s < ck_floor_) ck_floor_ = s;
                    else ck_floor_ += (s - ck_floor_) >> 6;  // rises slowly: a lasting change of the game's CPU time
                    ema_clamped(ck_, ck_n_, s);
                } else {
                    st_.ck_skipped.fetch_add(1, std::memory_order_relaxed);
                }
            }
            pd.valid = false;
        }
        push(o, e);
        have_prev_call_ = true;
        prev_call_ = t_call;
        prev_call_frame_ = frame;
        if (frames_ < 0xFFFFFFFFu) ++frames_;
        Flight* prev = prev_of(o, n_[o] - 1);
        if (prev && prev->has_done && prev->exact) observe_queue(o, *prev, at(o, n_[o] - 1));
        gauges();
    }

    // The owner's work for `frame` was seen complete at t_done; `exact` as pace::FrameIn::sample_ok (the caller blocked
    // or first found the fence unsignalled). An inexact time only bounds the completion from above.
    void on_done(uint64_t frame, uint8_t owner, uint64_t t_done, bool exact) {
        const uint8_t o = owner ? 1 : 0;
        for (uint32_t i = 0; i < n_[o]; ++i) {
            Flight& e = at(o, i);
            if (e.frame != frame) continue;
            e.has_done = true;
            e.done = t_done;
            e.exact = exact;
            // service sample: from max(kick, previous completion) to this completion
            Flight* prev = prev_of(o, i);
            if (prev && prev->has_done && prev->exact) {
                const uint64_t from = e.kick > prev->done ? e.kick : prev->done;
                if (t_done > from) {
                    const uint64_t svc = t_done - from;
                    if (exact) {
                        ema_clamped(S_[o], s_n_[o], svc);
                    } else if (s_n_[o] && static_cast<int64_t>(svc) < S_[o]) {
                        // a late observation is an upper bound: it may only lower the estimate (the pacer's lesson)
                        S_[o] -= (S_[o] - static_cast<int64_t>(svc)) >> p_.ema_shift;
                    }
                }
            }
            if (exact && i + 1 < n_[o]) observe_queue(o, e, at(o, i + 1));
            // older completions are no longer needed: this one is the base of the chain
            drop_before(o, i);
            break;
        }
        gauges();
    }

    // The frame was released (its real present issued); t_ready as given to the pacer. A frame ready more than
    // late_mult * I after the previous release turns the gate off for cooloff_frames decisions.
    void on_release(uint64_t /*frame*/, uint64_t t_ready, uint64_t t_release) {
        const uint64_t I = interval();
        // only meaningful while the game queues work (a CPU-bound game's frames are all "late" against I)
        if (have_release_ && I && gpu_bound() && t_ready > prev_release_ + uint64_t{p_.late_mult} * I) {
            cooloff_ = p_.cooloff_frames;
            st_.late.fetch_add(1, std::memory_order_relaxed);
        }
        have_release_ = true;
        prev_release_ = t_release;
    }

    // At the gated call, before it returns: when may the game start `next_frame` (owned by `next_owner`)?
    Decision decide(uint64_t now, uint64_t next_frame, uint8_t next_owner) {
        Decision d;
        d.start_at = now;
        d.interval_ns = interval();
        d.why = rule(next_owner, now, d);
        st_.decisions.fetch_add(1, std::memory_order_relaxed);
        st_.by_why[static_cast<size_t>(d.why)].fetch_add(1, std::memory_order_relaxed);
        st_.by_bound[static_cast<size_t>(d.bound)].fetch_add(1, std::memory_order_relaxed);
        if (d.why == Why::Gated) {
            st_.gated.fetch_add(1, std::memory_order_relaxed);
            st_.delay.record(d.delay_ns);
        }
        // the game may be asked about frame n+1 before its present call for frame n (vkd3d-proton's token runs ahead of
        // the game thread), so decisions wait in a small ring until their frame's present call arrives
        pending_[pending_next_++ % kPending] = {true, next_frame, d.delay_ns, d.bound, 0, false};
        return d;
    }

    // The gated call returned at t_start (after any sleep): `frame` may start now.
    void on_start(uint64_t frame, uint64_t t_start) {
        have_start_ = true;
        start_t_ = t_start;
        for (Pending& pd : pending_) {
            if (pd.valid && pd.frame == frame) {
                pd.start = t_start;
                pd.has_start = true;
                return;
            }
        }
        pending_[pending_next_++ % kPending] = {true, frame, 0, Bound::None, t_start, true};
    }

    // Soft (wait-idle drains): forget the frames in flight and the last start/release; keep the estimators.
    // Hard (a swapchain created, destroyed or replaced): everything, warm-up again.
    void reset(Reset r) {
        n_[0] = n_[1] = 0;
        have_start_ = have_release_ = have_prev_call_ = false;
        for (Pending& pd : pending_) pd.valid = false;
        cooloff_ = 0;
        if (r == Reset::Hard) {
            S_[0] = S_[1] = 0;
            s_n_[0] = s_n_[1] = 0;
            ck_ = 0;
            ck_n_ = 0;
            ck_floor_ = 0;
            qn_ = 0;
            qn_n_ = 0;
            extra_ = 0;
            frames_ = 0;
            st_.resets_hard.fetch_add(1, std::memory_order_relaxed);
        } else {
            st_.resets_soft.fetch_add(1, std::memory_order_relaxed);
        }
        gauges();
    }
    // AFR turned off on the device (any reason): no gate, for good (F7).
    void set_off() {
        reset(Reset::Hard);
        off_ = true;
    }

    Mode mode() const { return off_ ? Mode::Off : mode_; }
    uint64_t interval() const {
        const int64_t s = (s_n_[0] >= p_.min_samples && S_[0] > S_[1]) ? S_[0] : S_[1];
        const uint64_t I = s > 0 ? static_cast<uint64_t>(s) / 2 : 0;
        return I < p_.max_interval_ns ? I : p_.max_interval_ns;
    }
    GateStats& stats() { return st_; }
    const GateStats& stats() const { return st_; }

private:
    struct Flight {
        uint64_t frame = 0, kick = 0, done = 0, delay = 0, eff = 0;  // eff: the part of delay that moved the start
        Bound bound = Bound::None;
        bool has_done = false, exact = false, q_seen = false;
    };
    struct Pending {  // a decision (and the start it led to) waiting for its frame's present call
        bool valid = false;
        uint64_t frame = 0, delay = 0;
        Bound bound = Bound::None;
        uint64_t start = 0;
        bool has_start = false;
    };

    Flight& at(uint8_t o, uint32_t i) { return fl_[o][(h_[o] + i) % kFlight]; }
    Flight* prev_of(uint8_t o, uint32_t i) { return i ? &at(o, i - 1) : (has_base_[o] ? &base_[o] : nullptr); }
    void push(uint8_t o, const Flight& e) {
        if (n_[o] == kFlight) drop_before(o, 1);
        fl_[o][(h_[o] + n_[o]) % kFlight] = e;
        ++n_[o];
    }
    // Remove entries [0, i): the last removed one that completed becomes the base the next entry chains from.
    void drop_before(uint8_t o, uint32_t i) {
        for (uint32_t k = 0; k < i && n_[o]; ++k) {
            const Flight& e = at(o, 0);
            base_[o] = e;
            has_base_[o] = e.has_done;
            h_[o] = (h_[o] + 1) % kFlight;
            --n_[o];
        }
    }

    void ema(int64_t& v, uint32_t& n, uint64_t sample) {
        const int64_t s = static_cast<int64_t>(sample);
        v = n == 0 ? s : v + ((s - v) >> p_.ema_shift);
        if (n < 0xFFFF) ++n;
    }
    void ema_clamped(int64_t& v, uint32_t& n, uint64_t sample) {
        if (n && v > 0) {
            const uint64_t lim = static_cast<uint64_t>(v) * p_.outlier_mult;
            if (sample > lim) sample = lim;
        }
        ema(v, n, sample);
    }

    // The queue frame `e` met on its card: its predecessor's completion minus its first submit.
    void observe_queue(uint8_t o, const Flight& prev, Flight& e) {
        if (e.q_seen) return;
        e.q_seen = true;
        const int64_t q = static_cast<int64_t>(prev.done) - static_cast<int64_t>(e.kick);
        const int64_t qn = q + static_cast<int64_t>(e.eff);
        if (qn_n_ == 0) qn_ = qn;
        else qn_ += (qn - qn_) >> p_.ema_shift;
        if (qn_n_ < 0xFFFF) ++qn_n_;
        st_.observed.fetch_add(1, std::memory_order_relaxed);
        if (S_[o] > 0) st_.busy_ns.fetch_add(static_cast<uint64_t>(S_[o]), std::memory_order_relaxed);
        if (e.delay > 0) {
            const uint64_t idle_raw = q < 0 ? static_cast<uint64_t>(-q) : 0;
            const uint64_t idle = idle_raw < e.delay ? idle_raw : e.delay;
            st_.observed_gated.fetch_add(1, std::memory_order_relaxed);
            st_.idle_ns.fetch_add(idle, std::memory_order_relaxed);
            st_.saved_ns.fetch_add(e.delay - idle, std::memory_order_relaxed);  // raw delay: see "Effective delay"
            if (e.bound == Bound::Queue && idle_raw > p_.idle_tolerance_ns) {
                st_.starved.fetch_add(1, std::memory_order_relaxed);
                const uint64_t half = interval() / 2;
                extra_ += idle_raw < half ? idle_raw : half;
                if (extra_ > half) extra_ = half;
                return;
            }
        }
        if (q >= 0) extra_ -= extra_ >> 4;
    }

    // Predicted moment card o has finished every frame presented to it so far (0 = nothing tracked). The chain starts at
    // the latest completion seen; a card none of whose tracked frames was seen completing (inline A frames carry no
    // completion) is predicted from its latest frame alone, as if the card had been idle when that frame arrived: a
    // chain of predictions with nothing to correct it drifts late, and a late F starves the card.
    uint64_t free_at(uint8_t o) {
        const uint64_t S = static_cast<uint64_t>(svc(o));
        uint64_t t = has_base_[o] ? base_[o].done : 0;
        bool anchored = has_base_[o];
        for (uint32_t i = 0; i < n_[o] && !anchored; ++i) anchored = at(o, i).has_done;
        if (!anchored) return n_[o] ? at(o, n_[o] - 1).kick + S : 0;
        for (uint32_t i = 0; i < n_[o]; ++i) {
            const Flight& e = at(o, i);
            const uint64_t pred = (t > e.kick ? t : e.kick) + S;
            if (e.has_done) t = e.exact ? e.done : (e.done < pred ? e.done : pred);
            else t = pred;
        }
        return t;
    }
    int64_t svc(uint8_t o) const { return s_n_[o] >= p_.min_samples ? S_[o] : S_[1]; }
    // The game would have queued work on its cards without the gate (qn > 0 on average). Until enough queues were
    // observed this reads true and the other rules (warm-up, no_slack) decide.
    bool gpu_bound() const { return qn_n_ < p_.min_samples || qn_ > 0; }

    Why rule(uint8_t o, uint64_t now, Decision& d) {
        if (off_) return Why::AfrOff;
        if (mode_ == Mode::Off) return Why::Off;
        if (!alternating_) return Why::Pattern;
        if (frames_ < p_.warmup_frames || s_n_[1] < p_.min_samples || ck_n_ < p_.min_samples) return Why::Warmup;
        if (!gpu_bound()) return Why::NoQueue;
        if (cooloff_) {
            --cooloff_;
            return Why::Late;
        }
        const uint64_t I = d.interval_ns;
        const int64_t S = svc(o);
        if (I == 0 || S <= 0) return Why::Warmup;
        const uint64_t F = free_at(o);
        d.free_at = F;
        const uint64_t q_pm = mode_ == Mode::Ultra ? p_.ultra_q_pm : p_.low_q_pm;
        const uint64_t q = static_cast<uint64_t>(S) * q_pm / 1000 + p_.min_margin_ns + extra_;
        st_.g_q_target_ns.store(q, std::memory_order_relaxed);
        const int64_t d_queue = static_cast<int64_t>(F) - static_cast<int64_t>(q) - ck_ - static_cast<int64_t>(now);
        if (F == 0 || d_queue <= 0) return Why::NoSlack;
        int64_t D = d_queue;
        Bound b = Bound::Queue;
        if (p_.spacing && have_start_) {
            int64_t d_space = static_cast<int64_t>(start_t_ + I * p_.alpha_pm / 1000) - static_cast<int64_t>(now);
            // spacing may use the queue target's slack but never push the first submit past the moment the card is
            // free: a spacing delay that idles the card repeats every frame and costs frame rate for good
            const int64_t space_lim = d_queue + static_cast<int64_t>(q);
            if (d_space > space_lim) d_space = space_lim;
            if (d_space > D) {
                D = d_space;
                b = Bound::Spacing;
            }
        }
        const uint64_t lim = I < p_.cap_ns ? I : p_.cap_ns;
        if (static_cast<uint64_t>(D) > lim) {
            D = static_cast<int64_t>(lim);
            b = I < p_.cap_ns ? Bound::Interval : Bound::Cap;
        }
        d.delay_ns = static_cast<uint64_t>(D);
        d.start_at = now + d.delay_ns;
        d.bound = b;
        return Why::Gated;
    }

    void gauges() {
        st_.g_svc_ns[0].store(S_[0] > 0 ? static_cast<uint64_t>(S_[0]) : 0, std::memory_order_relaxed);
        st_.g_svc_ns[1].store(S_[1] > 0 ? static_cast<uint64_t>(S_[1]) : 0, std::memory_order_relaxed);
        st_.g_ck_ns.store(ck_ > 0 ? static_cast<uint64_t>(ck_) : 0, std::memory_order_relaxed);
        st_.g_interval_ns.store(interval(), std::memory_order_relaxed);
        st_.g_extra_ns.store(extra_, std::memory_order_relaxed);
        st_.g_qn_ns.store(qn_, std::memory_order_relaxed);
        st_.g_no_queue.store(gpu_bound() ? 0 : 1, std::memory_order_relaxed);
    }

    Params p_;
    Mode mode_;
    bool alternating_;
    bool off_ = false;
    Flight fl_[2][kFlight];
    uint32_t h_[2] = {}, n_[2] = {};
    Flight base_[2];
    bool has_base_[2] = {};
    int64_t S_[2] = {};
    uint32_t s_n_[2] = {};
    int64_t ck_ = 0;
    uint32_t ck_n_ = 0;
    uint64_t ck_floor_ = 0;
    bool have_prev_call_ = false;
    uint64_t prev_call_ = 0, prev_call_frame_ = 0;  // the latest present call, for the effective delay
    int64_t qn_ = 0;
    uint32_t qn_n_ = 0;
    uint64_t extra_ = 0;
    uint32_t frames_ = 0, cooloff_ = 0;
    bool have_start_ = false, have_release_ = false;
    uint64_t start_t_ = 0, prev_release_ = 0;  // the latest start (spacing), the latest release (late)
    Pending pending_[kPending];
    uint32_t pending_next_ = 0;
    GateStats st_;
};

// ---- log line -------------------------------------------------------------------------------------------------------
// INFO, next to every AFR_STATS line, only when the gate exists. One line; fields are only ever appended.
//   mode, site (where the integration applies it: present | token | none), decisions, gated, w_<why> per Why,
//   b_<bound> per Bound (gated decisions by the term that set the delay),
//   delay_us_p50|p99|max|avg   delays of gated decisions only,
//   starved      queue-bound delays after which the card idled more than the tolerance,
//   late         late frames that started a cool-off,
//   observed, observed_gated   frames whose queue was measured (exact completions), of them gated,
//   saved_us_avg  estimated age removed per observed gated frame, AT THE RELEASE: delay minus the idle it caused. It
//                 cannot see a frame released earlier then waiting longer behind A's work (afr_latency.h post / k2img
//                 show that wait); delay the game's own wait absorbed is counted (absorbed_us_total bounds that part;
//                 see "Effective delay" at the top for why the raw delay is still the better estimate),
//   idle_us_total GPU idle the gate caused, cost_pm = 1000 * idle / (idle + GPU service) over observed frames: the
//                 estimated frame-rate cost in per mille,
//   svc_a_us, svc_b_us, ck_us, I_us, q_target_us, extra_us, qn_us (signed: the queue the game would have had without the
//   gate, EMA), no_queue (1 while the no_queue rule holds),
//   absorbed, absorbed_us_total   gated frames whose delay the game's own wait partly absorbed, and the delay so lost,
//   site_why      why the site is what it is (choose_site; "" when the caller has no choice to report),
//   token_waits   application waits recognised as the token (is_token_wait), token_held of them delayed by more than 0,
//   token_warmup  of them not decided because the token-to-frame map was still learning (TokenMap),
//   token_L       the lead the last token decision used (next present call minus token value; "-" before the first),
//   fend          the frame-end detection: found | none; fend_cand candidates; fend_waiter none | same (the presenting
//                 thread) | other; fend_waits the waiter's rising waits.
// The fields from absorbed on were appended after the first version (P8 review); from token_waits on with the token site.
struct TokenLine {
    uint64_t waits = 0, held = 0, warmup = 0;
    bool have_lead = false;
    int64_t lead = 0;
    TokenFacts facts;
};
inline size_t format_gate_line(char* buf, size_t n, const GateStats& st, Mode m, const char* site, const char* why,
                               uint32_t dev, const char* site_why = "", const TokenLine* tk = nullptr) {
    auto L = [](const std::atomic<uint64_t>& a) { return static_cast<unsigned long long>(a.load(std::memory_order_relaxed)); };
    auto U = [](uint64_t ns) { return static_cast<unsigned long long>(ns / 1000); };
    lat::LineBuf b(buf, n);
    b.add("AFR_GATE why=%s dev=D%u mode=%s site=%s decisions=%llu gated=%llu", why, dev, to_string(m), site,
          L(st.decisions), L(st.gated));
    for (size_t i = 0; i < static_cast<size_t>(Why::kCount); ++i)
        b.add(" w_%s=%llu", to_string(static_cast<Why>(i)), L(st.by_why[i]));
    for (size_t i = 1; i < static_cast<size_t>(Bound::kCount); ++i)
        b.add(" b_%s=%llu", to_string(static_cast<Bound>(i)), L(st.by_bound[i]));
    b.add(" delay_us_p50=%llu delay_us_p99=%llu delay_us_max=%llu delay_us_avg=%llu", U(st.delay.percentile_ns(50)),
          U(st.delay.percentile_ns(99)), U(st.delay.max_ns()), U(st.delay.avg_ns()));
    const uint64_t og = st.observed_gated.load(std::memory_order_relaxed);
    const uint64_t idle = st.idle_ns.load(std::memory_order_relaxed), busy = st.busy_ns.load(std::memory_order_relaxed);
    b.add(" starved=%llu late=%llu observed=%llu observed_gated=%llu saved_us_avg=%llu idle_us_total=%llu cost_pm=%llu",
          L(st.starved), L(st.late), L(st.observed), static_cast<unsigned long long>(og),
          U(og ? st.saved_ns.load(std::memory_order_relaxed) / og : 0), U(idle),
          static_cast<unsigned long long>(idle + busy ? idle * 1000 / (idle + busy) : 0));
    b.add(" svc_a_us=%llu svc_b_us=%llu ck_us=%llu I_us=%llu q_target_us=%llu extra_us=%llu qn_us=%lld no_queue=%u",
          U(st.g_svc_ns[0].load(std::memory_order_relaxed)), U(st.g_svc_ns[1].load(std::memory_order_relaxed)),
          U(st.g_ck_ns.load(std::memory_order_relaxed)), U(st.g_interval_ns.load(std::memory_order_relaxed)),
          U(st.g_q_target_ns.load(std::memory_order_relaxed)), U(st.g_extra_ns.load(std::memory_order_relaxed)),
          static_cast<long long>(st.g_qn_ns.load(std::memory_order_relaxed) / 1000),
          static_cast<unsigned>(st.g_no_queue.load(std::memory_order_relaxed)));
    b.add(" absorbed=%llu absorbed_us_total=%llu site_why=%s", L(st.absorbed), U(st.absorbed_ns.load(std::memory_order_relaxed)),
          site_why && *site_why ? site_why : "-");
    const TokenLine t0;
    const TokenLine& t = tk ? *tk : t0;
    if (t.have_lead) b.add(" token_waits=%llu token_held=%llu token_warmup=%llu token_L=%lld", static_cast<unsigned long long>(t.waits),
                           static_cast<unsigned long long>(t.held), static_cast<unsigned long long>(t.warmup), static_cast<long long>(t.lead));
    else b.add(" token_waits=%llu token_held=%llu token_warmup=%llu token_L=-", static_cast<unsigned long long>(t.waits),
               static_cast<unsigned long long>(t.held), static_cast<unsigned long long>(t.warmup));
    const TokenFacts& f = t.facts;
    b.add(" fend=%s fend_cand=%u fend_waiter=%s fend_waits=%llu", f.found ? "found" : "none", f.candidates,
          !f.waiter_tid ? "none" : (f.waiter_tid == f.sig_tid ? "same" : "other"), static_cast<unsigned long long>(f.waits_seq));
    return b.len;
}

}  // namespace wdb::mirror::afr::gate
