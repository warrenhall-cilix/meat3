// Discrete-event model of the AFR present pipeline, for the pacing study (docs/stage2b/background/pacing-study.md).
// A test tool, not layer code: it uses the standard library (and libm) freely. Every number it produces is a model
// output, never a measurement.
//
// What is modelled, per frame n (owner n % 2 under pattern ab, frame 0 on A; or every frame on A for the one-card
// baseline):
// - The game thread: starts frame n, spends cpu(n), issues its command lists in `chunks` pieces spread over the CPU
//   frame, calls Present, and blocks until present n-(L-1) is complete (vkd3d-proton's frame latency L, default 3;
//   background/vkd3d-frame-structure.md 4.3).
// - vkd3d-proton's queue worker: one thread that forwards every submit and every present callback in order. A present
//   callback acquires a swapchain image (blocks while every image is held), submits the backbuffer blit on the owner,
//   calls the layer's vkQueuePresentKHR (that is t_boundary), then submits the empty "complete" signal.
// - The layer (ARCH D2, P1): an A frame with nothing queued is presented inline; every other frame becomes a record
//   (B: copy-out submitted on B; A: the forward submit on A, whose fence is its ready time), after waiting for headroom
//   (records < depth). The application's "complete" signal goes to both devices, so the game sees frame n complete when
//   all work submitted before it is done on both cards (optionally also not before the frame's release: research 9.4).
// - The present thread: one thread, records in FIFO order. Waits for the record's fence (sample_ok when it actually
//   waited), optional host copy (memcpy rung), asks the policy for a release time, holds (re-deciding whenever a record
//   is pushed), then at release submits the copy-in on A and the real present, tells the policy, and pops the record.
// - The GPUs: in-order queues. A job submitted at t starts at max(t, the end of the queue's previous job). Vulkan
//   semaphore signal semantics (a signal covers every command earlier in submission order) mean the present's own
//   signal on A's graphics queue completes only after every A job submitted before the present: a frame presented late
//   from the present thread is shown only after the later frames' A work already queued. `present_queue_own` models
//   an A queue the layer owns (copy-in and present on it), which waits for nothing but the frame's own fence.
// - The display: in-order presentation. FIFO at a fixed refresh (one flip per vblank, no drops), MAILBOX (newest
//   eligible frame per vblank, older ones dropped), or variable refresh within [vrr_min_hz, hz] (flip as soon as the
//   frame is eligible and one minimum frame time after the previous scan; low-framerate repeats below vrr_min_hz).
//   A swapchain image is held from the acquire until a later frame is shown (or it is dropped).
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <queue>
#include <random>
#include <string>
#include <vector>

#include "layer/mirror/afr_pace.h"

namespace wdb::pacesim {

namespace pace = wdb::mirror::afr::pace;
using ns_t = int64_t;

inline constexpr ns_t kMs = 1'000'000;
inline constexpr ns_t kT0 = 1'000'000'000;  // the run starts at 1 s: 0 means "unknown" to the pacer
inline ns_t ms(double v) { return static_cast<ns_t>(std::llround(v * 1e6)); }
inline double to_ms(ns_t v) { return static_cast<double>(v) / 1e6; }

enum class Display : uint8_t { Fifo, Mailbox, Vrr };
enum class Transport : uint8_t { Dmabuf, Memcpy };

// The pipeline and the workload. Defaults: equal cards, GPU-bound at about 144 frames per second together, 1440p RGBA8
// over PCIe 5.0 x8 in two passes, variable refresh 48-165 Hz.
struct Model {
    // application
    double cpu_ms = 3.0;          // CPU time per frame (game + vkd3d-proton + the layer's record/replay)
    double cpu_jitter = 0.10;     // relative standard deviation of cpu_ms
    double kick_frac = 0.25;      // first command list at this fraction of the CPU frame; the rest spread to its end
    int chunks = 4;               // command-list submits per frame
    int latency = 3;              // vkd3d-proton frame latency L (render-ahead): Present(n) returns when n-(L-1) completes
    double cpu_hitch_ms = 0;      // CPU hitch (a shader compile) every cpu_hitch_every frames
    int cpu_hitch_every = 0;
    // GPUs (index 0 = A, 1 = B)
    double gpu_ms[2] = {13.9, 13.9};
    double gpu_jitter = 0.05;     // relative standard deviation of the per-frame GPU time
    double long_p = 0;            // probability of a long frame, which takes long_mult x
    double long_mult = 2.0;
    int heavy_period = 0;         // frame n is heavy when n % heavy_period == heavy_period - 1
    double heavy_mult = 1.0;
    double gpu_hitch_ms = 0;      // extra GPU time every gpu_hitch_every frames
    int gpu_hitch_every = 0;
    int step_at = 0;              // from this frame on, GPU times are multiplied by step_mult (a scene change)
    double step_mult = 1.0;
    double xvar_ms = 0.1;         // the xfer variant (barriers, uploads) the non-owner runs per frame (ARCH D4)
    double blit_ms = 0.1;         // vkd3d-proton's backbuffer blit, on the owner
    double comp_ms = 0;           // compositor work on A per scan-out (in A's graphics queue)
    // transfer of a B frame to A
    double xfer_out_ms = 0.59;    // B: copy-out into the shared buffer (one crossing of B's link)
    double xfer_in_ms = 0.59;     // A: copy-in from the shared buffer (a second crossing, or a local copy)
    Transport transport = Transport::Dmabuf;
    double memcpy_ms = 0;         // host copy on the present thread (memcpy rung), after B's fence
    // layer
    bool afr = true;              // false: one card, every frame on A, presented inline (the baseline)
    int depth = 2;                // WDB_AFR_DEPTH: records per swapchain
    int base_images = 3;          // vkd3d-proton asks max(3, minImageCount); the layer adds `depth`
    bool inline_a = true;         // D2: A frames with nothing queued are presented inline (false: every frame is a record)
    bool present_queue_own = false;  // copy-in and present on a layer-owned A queue (not behind A's frame work)
    double own_contention = 0;    // sensitivity: this fraction of each own-queue copy-in is also charged to A's graphics
                                  // queue (shared memory bandwidth and compute units; 0 = the own queue is free)
    bool copyin_first = false;    // research 9.1 order: copy-in, wait for it, then pace (P1 as written: pace, then copy-in)
    bool gate = false;            // research 9.4: "complete" for present n is not reported before release(n)
    bool no_next_ready = false;   // the present thread never reports next_ready (bypass study)
    double present_ms = 0.05;     // CPU cost of a real vkQueuePresentKHR
    double submit_ms = 0.02;      // CPU cost of forwarding a submit
    // display
    Display display = Display::Vrr;
    double hz = 165;
    double vrr_min_hz = 48;
    // run
    int frames = 3000;
    int warm = 300;               // frames excluded from the statistics at the start
    uint64_t seed = 1;
};

// One frame's life. Times are absolute ns; 0 = not reached.
struct Frame {
    int owner = 0;
    ns_t start = 0, cpu = 0, game_present = 0;
    ns_t gpu = 0;                 // drawn GPU time of the frame on its owner
    ns_t kick = 0;                // first forwarded submit
    ns_t acquire_wait = 0, headroom_wait = 0;
    ns_t boundary = 0;            // the layer's vkQueuePresentKHR entry (t_boundary)
    ns_t owner_done = 0;          // render + blit (+ copy-out on B) complete: the record's fence
    bool is_inline = false;
    ns_t pt_seen = 0;             // present thread first looks at the record
    ns_t t_ready = 0;             // as the policy was told
    bool sample_ok = false;
    ns_t first_release_at = 0, release_at = 0, t_release = 0;
    ns_t raw_first = 0, raw_max = 0;  // the policy's own release_at at its first decision, and the latest it ever returned
    int decisions = 0;            // decide() calls for this frame (re-decisions after a push included)
    pace::Why why = pace::Why::Off;
    uint64_t interval_ns = 0;     // the policy's I at the final decision
    ns_t copyin_done = 0;         // copy-in complete on A (copyin_first)
    ns_t eligible = 0;            // the image may be scanned out (copy-in and present signal complete on A)
    ns_t flip = 0;                // scan-out start
    bool dropped = false;
    ns_t token = 0;               // "complete" reported to the application
    int depth_after_push = 0;     // records queued after this frame's push (records only)
};

// What a policy may ask the simulator (the oracle's future knowledge).
struct Peek {
    virtual ~Peek() = default;
    // When frame n's image would become eligible if released at r (queue state as of now).
    virtual ns_t eligible_if_released(int n, ns_t r) const = 0;
    virtual ns_t last_eligible() const = 0;  // eligibility of the previously released frame
    virtual ns_t eligible_of(int n) const = 0;
};

// The present thread's release decision, behind one interface.
struct Policy {
    virtual ~Policy() = default;
    virtual std::string name() const = 0;
    virtual void on_boundary(ns_t) {}
    virtual pace::Decision decide(const pace::FrameIn& f, bool next_ready, ns_t now, const Peek& peek) = 0;
    virtual void on_release(const pace::FrameIn&, ns_t, pace::Why) {}
    virtual void on_inline(const pace::FrameIn&, ns_t) {}
    virtual void on_inline_peek(const pace::FrameIn& f, ns_t t, const Peek&) { on_inline(f, t); }
    virtual uint64_t interval() const { return 0; }
};

// ---- policies ---------------------------------------------------------------------------------------------------

// Release as soon as ready.
struct NonePolicy : Policy {
    std::string name() const override { return "none"; }
    pace::Decision decide(const pace::FrameIn& f, bool, ns_t, const Peek&) override { return {f.t_ready, 0, pace::Why::Off}; }
};

// The bound: knows the true long-run rendered period P (the mean release interval of a no-pacing run of the same
// workload and structure: the rate the pipeline renders, not the rate MAILBOX happens to show) and, through Peek,
// exactly when a release would reach the display with the queues as they stand. Keeps a grid of eligibility targets one
// P apart and releases each frame at the earliest time that reaches its target, never before it is ready, with no hold
// cap and no bypass. A frame that cannot reach its target moves the grid to itself (the anchor is the target, not the
// achieved time, so prediction errors do not accumulate into lost throughput).
struct OraclePolicy : Policy {
    ns_t P, tgt = 0, pending_tgt = 0;
    explicit OraclePolicy(ns_t period) : P(period) {}
    std::string name() const override { return "oracle"; }
    pace::Decision decide(const pace::FrameIn& f, bool, ns_t, const Peek& peek) override {
        const ns_t ready = static_cast<ns_t>(f.t_ready);
        const int n = static_cast<int>(f.frame);
        const ns_t e0 = peek.eligible_if_released(n, ready);
        if (tgt == 0 || e0 >= tgt + P) {
            pending_tgt = e0;
            return {f.t_ready, static_cast<uint64_t>(P), tgt == 0 ? pace::Why::Warmup : pace::Why::Late};
        }
        const ns_t target = tgt + P;
        ns_t lo = ready, hi = ready + 4 * P;  // eligible(r) is non-decreasing in r: the earliest r that reaches target
        while (hi - lo > 1000) {
            const ns_t mid = lo + (hi - lo) / 2;
            if (peek.eligible_if_released(n, mid) >= target) hi = mid;
            else lo = mid;
        }
        pending_tgt = target;
        return {static_cast<uint64_t>(hi), static_cast<uint64_t>(P), pace::Why::Metered};
    }
    void on_release(const pace::FrameIn&, ns_t, pace::Why) override { tgt = pending_tgt; }
    void on_inline_peek(const pace::FrameIn& f, ns_t, const Peek& peek) override { tgt = std::max(tgt + P, peek.eligible_of(static_cast<int>(f.frame))); }
    uint64_t interval() const override { return static_cast<uint64_t>(P); }
};

// The research report's rule, section 9.2 / 9.3, as written (floating point; the tool may): service from the observed
// ready time, EMA 1/8 with a 3x clamp, I = max(S_A, S_B) / 2, release at max(ready, min(prev + alpha I, ready + I)),
// bypassed when not GPU-bound, when the next frame is ready, after a frame more than 2 I late, and with fewer than 8
// samples. Labelled "research" in every table: it is not the layer's code.
struct ResearchPolicy : Policy {
    double alpha = 0.9, hold_mult = 1.0;
    double S[2] = {0, 0};
    int n[2] = {0, 0};
    ns_t last_ready[2] = {0, 0};
    double c_app = 0;
    int c_n = 0;
    ns_t prev_b = 0, prev_rel = 0;
    std::string name() const override { return "research"; }
    double I() const {
        if (n[0] && n[1]) return std::max(S[0], S[1]) / 2;
        return (n[1] ? S[1] : S[0]) / 2;
    }
    void on_boundary(ns_t t) override {
        if (prev_b) {
            const double dt = static_cast<double>(t - prev_b);
            c_app = c_n ? c_app + (dt - c_app) / 8 : dt;
            ++c_n;
        }
        prev_b = t;
    }
    pace::Decision decide(const pace::FrameIn& f, bool next_ready, ns_t, const Peek&) override {
        const double i = I();
        const auto iu = static_cast<uint64_t>(i);
        pace::Decision d{f.t_ready, iu, pace::Why::Metered};
        const double ready = static_cast<double>(f.t_ready);
        if (prev_rel == 0 || n[0] + n[1] < 8 || n[1] == 0) d.why = pace::Why::Warmup;
        else if (ready > static_cast<double>(prev_rel) + 2 * i) d.why = pace::Why::Late;
        else if (!(c_n >= 8 && c_app < 1.1 * i)) d.why = pace::Why::CpuBound;
        else if (next_ready) d.why = pace::Why::NextReady;
        else {
            const double at = std::max(ready, std::min(static_cast<double>(prev_rel) + alpha * i, ready + hold_mult * i));
            d.release_at = static_cast<uint64_t>(at);
        }
        return d;
    }
    void sample(const pace::FrameIn& f) {
        const int d = f.owner ? 1 : 0;
        const ns_t ready = static_cast<ns_t>(f.t_ready);
        const ns_t start = std::max(static_cast<ns_t>(f.t_kick), last_ready[d]);
        if (ready > start) {
            double svc = static_cast<double>(ready - start);
            if (n[d] == 0) S[d] = svc;
            else {
                svc = std::min(svc, 3 * S[d]);
                S[d] += (svc - S[d]) / 8;
            }
            ++n[d];
        }
        last_ready[d] = ready;
    }
    void on_release(const pace::FrameIn& f, ns_t t, pace::Why) override {
        if (f.ready_known) sample(f);
        prev_rel = t;
    }
    void on_inline(const pace::FrameIn&, ns_t t) override { prev_rel = t; }
    uint64_t interval() const override { return static_cast<uint64_t>(I()); }
};

// THE REAL PACER: src/layer/mirror/afr_pace.h, driven exactly through its interface with the simulator's clock.
struct RealPolicy : Policy {
    std::unique_ptr<pace::Pacer> p;
    std::string label;
    explicit RealPolicy(pace::Params prm = {}, std::string lbl = "real") : p(std::make_unique<pace::Pacer>(pace::Mode::Auto, true, prm)), label(std::move(lbl)) {}
    std::string name() const override { return label; }
    void on_boundary(ns_t t) override { p->on_boundary(static_cast<uint64_t>(t)); }
    pace::Decision decide(const pace::FrameIn& f, bool next_ready, ns_t, const Peek&) override { return p->decide(f, next_ready); }
    void on_release(const pace::FrameIn& f, ns_t t, pace::Why why) override { p->on_release(f, static_cast<uint64_t>(t), why); }
    void on_inline(const pace::FrameIn& f, ns_t t) override { p->on_inline(f, static_cast<uint64_t>(t)); }
    uint64_t interval() const override { return p->interval_ns(); }
};

// ---- the simulator ----------------------------------------------------------------------------------------------

// Optional frame-start hook (lane latency-gate, afr_gate.h): sees what the layer would see, may delay the moment the
// application's frame-latency token is reported (delay only), and may exempt a frame from the pacer's hold. Absent by
// default: the model is then exactly the pacing study's.
struct StartHook {
    virtual ~StartHook() = default;
    virtual void on_call(int, int, ns_t, ns_t) {}           // frame, owner, kick, boundary
    virtual void on_done(int, int, ns_t, bool) {}           // frame, owner, fence seen, exact
    virtual void on_release(int, ns_t, ns_t) {}             // frame, t_ready, t_release
    virtual ns_t token_at(int, ns_t now) { return now; }    // next frame the token starts; >= now
    virtual bool exempt(int) const { return false; }        // the pacer releases this frame when ready
};

class Sim : public Peek {
public:
    Sim(const Model& m, Policy& pol, StartHook* hook = nullptr) : m_(m), pol_(pol), hook_(hook) {
        const int N = m_.frames;
        fr_.resize(static_cast<size_t>(N));
        tok_known_.assign(static_cast<size_t>(N), false);
        tok_marks_.assign(static_cast<size_t>(N), 0);
        // Common random numbers: every policy sees the same workload for a seed.
        std::mt19937_64 g_cpu(m_.seed * 7919 + 1), g_gpu(m_.seed * 104729 + 2), g_long(m_.seed * 1299709 + 3);
        std::normal_distribution<double> nd(0.0, 1.0);
        std::uniform_real_distribution<double> ud(0.0, 1.0);
        for (int n = 0; n < N; ++n) {
            Frame& f = fr_[static_cast<size_t>(n)];
            f.owner = m_.afr ? (n & 1) : 0;
            double c = m_.cpu_ms * std::max(0.3, 1.0 + m_.cpu_jitter * nd(g_cpu));
            if (m_.cpu_hitch_every > 0 && n % m_.cpu_hitch_every == m_.cpu_hitch_every - 1) c += m_.cpu_hitch_ms;
            f.cpu = ms(c);
            double gm = m_.gpu_ms[f.owner];
            if (m_.step_at > 0 && n >= m_.step_at) gm *= m_.step_mult;
            if (m_.heavy_period > 0 && n % m_.heavy_period == m_.heavy_period - 1) gm *= m_.heavy_mult;
            double gt = gm * std::max(0.3, 1.0 + m_.gpu_jitter * nd(g_gpu));
            if (m_.long_p > 0 && ud(g_long) < m_.long_p) gt *= m_.long_mult;
            if (m_.gpu_hitch_every > 0 && n % m_.gpu_hitch_every == m_.gpu_hitch_every - 1) gt += m_.gpu_hitch_ms;
            f.gpu = ms(gt);
        }
        images_ = m_.base_images + (m_.afr ? m_.depth : 0);
    }

    void run() {
        at(kT0, [this] { game_start(0); });
        if (m_.display != Display::Vrr) at(kT0, [this] { vblank(); });
        while (!ev_.empty()) {
            Ev e = ev_.top();
            ev_.pop();
            now_ = e.t;
            e.fn();
            if (done_frames_ == m_.frames) break;
            if (now_ > kT0 + 3600 * 1000 * kMs) break;  // an hour of model time: a deadlock in the model
        }
        end_ = now_;
    }
    ns_t end_time() const { return end_; }

    const std::vector<Frame>& frames() const { return fr_; }
    const Model& model() const { return m_; }
    int done_frames() const { return done_frames_; }
    int max_images_held() const { return max_images_held_; }
    int max_records() const { return max_records_; }
    ns_t busy(int q) const { return q == 0 ? qa_.busy : q == 1 ? qb_.busy : qo_.busy; }
    int lfc_repeats() const { return lfc_repeats_; }
    bool order_violation() const { return order_violation_; }

    // Peek
    ns_t eligible_if_released(int n, ns_t r) const override { return predict_eligible(n, r); }
    ns_t last_eligible() const override { return last_eligible_; }
    ns_t eligible_of(int n) const override { return F(n).eligible; }

private:
    struct Ev {
        ns_t t;
        uint64_t seq;
        std::function<void()> fn;
        bool operator<(const Ev& o) const { return t != o.t ? t > o.t : seq > o.seq; }
    };
    struct Queue {
        ns_t free = 0, busy = 0;
        ns_t submit(ns_t t, ns_t dur) {
            const ns_t s = std::max(t, free);
            free = s + dur;
            busy += dur;
            return free;
        }
    };
    struct Task {
        int kind;  // 0 submit chunk, 1 present
        int n;
        int i;
        int stage = 0;
    };

    void at(ns_t t, std::function<void()> fn) { ev_.push(Ev{t, seq_++, std::move(fn)}); }
    Frame& F(int n) { return fr_[static_cast<size_t>(n)]; }
    const Frame& F(int n) const { return fr_[static_cast<size_t>(n)]; }

    // ---- game thread
    void game_start(int n) {
        Frame& f = F(n);
        f.start = now_;
        const ns_t c = f.cpu;
        const int k = std::max(1, m_.chunks);
        for (int i = 0; i < k; ++i) {
            const double frac = m_.kick_frac + (1.0 - m_.kick_frac) * static_cast<double>(i) / static_cast<double>(k);
            const ns_t t = now_ + static_cast<ns_t>(static_cast<double>(c) * frac);
            at(t, [this, n, i] { push_task({0, n, i}); });
        }
        at(now_ + c, [this, n] { game_present(n); });
    }
    void game_present(int n) {
        F(n).game_present = now_;
        push_task({1, n, 0});
        if (n + 1 >= m_.frames) return;
        const int k = n - (m_.latency - 1);
        if (k < 0) at(now_, [this, n] { game_start(n + 1); });
        else if (tok_known_[static_cast<size_t>(k)]) at(std::max(now_, F(k).token), [this, n] { game_start(n + 1); });
        else game_wait_ = k;
    }
    // The empty "complete" submit of present n reached both devices at time t (marks), and frame n was released (gate).
    void token_mark(int n, ns_t done_both) {
        tok_marks_[static_cast<size_t>(n)] = done_both;
        maybe_token(n);
    }
    void maybe_token(int n) {
        if (hook_ && tok_known_[static_cast<size_t>(n)]) return;  // reported once (the hook decides once per token)
        Frame& f = F(n);
        const ns_t marks = tok_marks_[static_cast<size_t>(n)];
        if (marks == 0) return;
        if (m_.gate && f.t_release == 0) return;
        f.token = std::max(marks, m_.gate ? f.t_release : 0);
        if (hook_ && n + m_.latency < m_.frames) f.token = std::max(f.token, hook_->token_at(n + m_.latency, std::max(now_, f.token)));
        tok_known_[static_cast<size_t>(n)] = true;
        if (game_wait_ == n) {
            game_wait_ = -1;
            const int next = n + m_.latency;  // the game presented n + L - 1 and waits to start n + L
            at(std::max(now_, f.token), [this, next] { game_start(next); });
        }
    }

    // ---- vkd3d-proton's queue worker
    void push_task(Task t) {
        wq_.push_back(t);
        worker_pump();
    }
    void worker_pump() {
        while (!w_busy_ && !wq_.empty() && w_wait_ == 0) {
            Task& t = wq_.front();
            if (t.kind == 0) {
                Frame& f = F(t.n);
                if (t.i == 0) f.kick = now_;
                const int k = std::max(1, m_.chunks);
                qdev(f.owner).submit(now_, f.gpu / k);
                if (m_.afr) qdev(1 - f.owner).submit(now_, ms(m_.xvar_ms) / k);
                wq_.pop_front();
                busy_for(ms(m_.submit_ms));
            } else {
                if (!worker_present(t)) return;  // blocked: resumed by an image or headroom event
                wq_.pop_front();
                busy_for(ms(m_.present_ms));
            }
        }
    }
    void busy_for(ns_t d) {
        w_busy_ = true;
        at(now_ + d, [this] {
            w_busy_ = false;
            worker_pump();
        });
    }
    Queue& qdev(int d) { return d ? qb_ : qa_; }

    // Returns false while blocked (w_wait_ set).
    bool worker_present(Task& t) {
        const int n = t.n;
        Frame& f = F(n);
        if (t.stage == 0) {
            if (images_held_ >= images_) {
                if (!w_block_since_) w_block_since_ = now_;
                w_wait_ = 1;
                return false;
            }
            if (w_block_since_) f.acquire_wait = now_ - w_block_since_, w_block_since_ = 0;
            ++images_held_;
            max_images_held_ = std::max(max_images_held_, images_held_);
            f.owner_done = qdev(f.owner).submit(now_, ms(m_.blit_ms));
            f.boundary = now_;
            pol_.on_boundary(now_);
            if (hook_) hook_->on_call(n, f.owner, f.kick ? f.kick : f.boundary, now_);
            t.stage = 1;
            if (!m_.afr || (f.owner == 0 && m_.inline_a && recs_.empty() && !pt_busy_)) {
                // Inline (Stage 2a path / one card): the real present now, from this thread
                f.is_inline = true;
                f.t_release = now_;
                f.why = pace::Why::Inline;
                pace::FrameIn in = frame_in(n);
                in.t_ready = static_cast<uint64_t>(now_);
                in.ready_known = false;
                in.sample_ok = false;
                f.eligible = present_signal(n, now_);
                pol_.on_inline_peek(in, now_, *this);
                if (hook_) hook_->on_release(n, now_, now_);
                f.interval_ns = pol_.interval();
                display_push(n);
                send_token(n);
                return true;
            }
        }
        if (t.stage == 1) {
            if (static_cast<int>(recs_.size()) >= m_.depth) {
                if (!w_block_since_) w_block_since_ = now_;
                w_wait_ = 2;
                return false;
            }
            if (w_block_since_) f.headroom_wait = now_ - w_block_since_, w_block_since_ = 0;
            if (f.owner == 1) f.owner_done = qb_.submit(now_, ms(m_.xfer_out_ms));  // copy-out after the blit
            else f.owner_done = qa_.submit(now_, 0);                                 // the forward submit's fence
            recs_.push_back(n);
            f.depth_after_push = static_cast<int>(recs_.size());
            max_records_ = std::max(max_records_, f.depth_after_push);
            send_token(n);
            pt_pushed();
            return true;
        }
        return true;
    }
    void send_token(int n) {
        const ns_t a = qa_.submit(now_, 0), b = m_.afr ? qb_.submit(now_, 0) : 0;
        const ns_t both = std::max(a, b);
        at(both, [this, n, both] { token_mark(n, both); });
    }
    void worker_unblock(int why) {
        if (w_wait_ != why) return;
        w_wait_ = 0;
        worker_pump();
    }

    // ---- the layer's present thread
    pace::FrameIn frame_in(int n) const {
        const Frame& f = F(n);
        pace::FrameIn in;
        in.frame = static_cast<uint64_t>(n);
        in.owner = static_cast<uint8_t>(f.owner);
        in.t_boundary = static_cast<uint64_t>(f.boundary);
        // critique 5: resolved by the caller; every modelled frame has a forwarded submit
        in.t_kick = static_cast<uint64_t>(f.kick ? f.kick : (n ? F(n - 1).boundary : 0));
        in.t_ready = static_cast<uint64_t>(f.t_ready);
        in.ready_known = true;
        in.sample_ok = f.sample_ok;
        in.app_blocked = f.acquire_wait > 0 || f.headroom_wait > 0;  // D3: the worker waited for an image or for headroom
        return in;
    }
    void pt_pump() {
        if (pt_busy_ || recs_.empty()) return;
        const int n = recs_.front();
        Frame& f = F(n);
        pt_busy_ = true;
        f.pt_seen = now_;
        if (f.owner_done > now_) {
            f.sample_ok = true;  // the thread blocks in the fence wait: t_ready is the completion
            at(f.owner_done, [this, n] { pt_ready(n); });
        } else {
            f.sample_ok = false;  // signalled at the first look: t_ready is only an upper bound
            pt_ready(n);
        }
    }
    void pt_ready(int n) {
        Frame& f = F(n);
        if (hook_ && f.copyin_done == 0 && f.t_ready == 0) hook_->on_done(n, f.owner, now_, f.sample_ok);
        if (m_.copyin_first && f.owner == 1 && f.copyin_done == 0) {
            f.copyin_done = copy_in(now_);
            if (f.copyin_done > now_) {
                at(f.copyin_done, [this, n] { pt_ready(n); });
                return;
            }
        }
        const ns_t host = (f.owner == 1 && m_.transport == Transport::Memcpy) ? ms(m_.memcpy_ms) : 0;
        if (host > 0) {
            at(now_ + host, [this, n] {
                F(n).t_ready = now_;
                pt_decide(n);
            });
            return;
        }
        f.t_ready = now_;
        pt_decide(n);
    }
    bool next_ready() const {
        if (m_.no_next_ready || recs_.size() < 2) return false;
        return F(recs_[1]).owner_done <= now_;
    }
    void pt_decide(int n) {
        Frame& f = F(n);
        pace::Decision d = pol_.decide(frame_in(n), next_ready(), now_, *this);
        // what the policy itself said, before a start hook's exemption and before the simulator applies spec A3.2 below
        const ns_t raw = static_cast<ns_t>(d.release_at);
        if (f.decisions++ == 0) f.raw_first = f.raw_max = raw;
        else f.raw_max = std::max(f.raw_max, raw);
        if (hook_ && hook_->exempt(n)) d.release_at = static_cast<uint64_t>(f.t_ready);  // the gate already held its start
        ns_t at_t = static_cast<ns_t>(d.release_at);
        if (pt_hold_frame_ != n) {
            f.first_release_at = at_t;
            f.release_at = at_t;
            f.why = d.why;
        } else if (at_t < f.release_at) {  // a re-decision may only move the release earlier (spec A3.2)
            f.release_at = at_t;
            f.why = d.why;
        } else {
            at_t = f.release_at;
        }
        f.interval_ns = d.interval_ns;
        pt_hold_frame_ = n;
        if (at_t > now_) {
            const uint64_t tok = ++pt_hold_tok_;
            pt_holding_ = true;
            at(at_t, [this, n, tok] {
                if (tok == pt_hold_tok_) pt_release(n);
            });
        } else {
            pt_release(n);
        }
    }
    void pt_pushed() {
        if (pt_holding_) pt_decide(pt_hold_frame_);  // re-decide: can only move the release earlier
        else pt_pump();
    }
    void pt_release(int n) {
        Frame& f = F(n);
        pt_holding_ = false;
        ++pt_hold_tok_;
        f.t_release = now_;
        f.eligible = present_signal(n, now_);
        pol_.on_release(frame_in(n), now_, f.why);
        if (hook_) hook_->on_release(n, f.t_ready, now_);
        display_push(n);
        maybe_token(n);
        at(now_ + ms(m_.present_ms), [this, n] {
            (void)n;
            recs_.pop_front();
            pt_busy_ = false;
            pt_hold_frame_ = -1;
            worker_unblock(2);
            pt_pump();
        });
    }

    // The copy-in (B frames) and the present's own signal, submitted at r. Returns when the image is eligible.
    ns_t present_signal(int n, ns_t r) {
        const Frame& f = F(n);
        Queue& q = m_.present_queue_own ? qo_ : qa_;
        ns_t e = std::max({r, f.owner_done, f.copyin_done});  // the present waits for the frame's own fence
        if (f.owner == 1 && !m_.copyin_first) e = copy_in(e);
        else e = q.submit(e, 0);
        return e;
    }
    // The copy-in of a B frame submitted at t, on the present queue. On an own queue, `own_contention` charges part of it
    // to A's graphics queue as well: a crude, serialised stand-in for the bandwidth and compute units the two share.
    ns_t copy_in(ns_t t) {
        const ns_t x = ms(m_.xfer_in_ms);
        if (!m_.present_queue_own) return qa_.submit(t, x);
        if (m_.own_contention > 0) qa_.submit(t, static_cast<ns_t>(static_cast<double>(x) * m_.own_contention));
        return qo_.submit(t, x);
    }
    ns_t predict_eligible(int n, ns_t r) const {
        const Frame& f = F(n);
        const Queue& q = m_.present_queue_own ? qo_ : qa_;
        const ns_t s = std::max({r, f.owner_done, f.copyin_done, q.free});
        return s + (f.owner == 1 && !m_.copyin_first ? ms(m_.xfer_in_ms) : 0);
    }

    // ---- display
    void display_push(int n) {
        if (last_pushed_ >= 0 && n != last_pushed_ + 1) order_violation_ = true;
        last_pushed_ = n;
        last_eligible_ = F(n).eligible;
        dq_.push_back(n);
        if (m_.display == Display::Vrr) vrr_try();
    }
    void show(int n, ns_t t) {
        Frame& f = F(n);
        if (f.eligible > t || t < f.t_release) order_violation_ = true;
        f.flip = t;
        if (shown_ >= 0) free_image();
        if (shown_ >= 0 && n <= shown_) order_violation_ = true;
        shown_ = n;
        ++done_frames_;
        if (m_.comp_ms > 0) qa_.submit(t, ms(m_.comp_ms));
    }
    void free_image() {
        --images_held_;
        worker_unblock(1);
    }
    void vblank() {
        const ns_t P = static_cast<ns_t>(1e9 / m_.hz);
        if (m_.display == Display::Fifo) {
            if (!dq_.empty() && F(dq_.front()).eligible <= now_) {
                const int n = dq_.front();
                dq_.pop_front();
                show(n, now_);
            }
        } else {  // Mailbox: the newest eligible frame; every older one queued is dropped
            int pick = -1;
            for (size_t i = 0; i < dq_.size(); ++i)
                if (F(dq_[i]).eligible <= now_) pick = static_cast<int>(i);
            if (pick >= 0) {
                for (int i = 0; i < pick; ++i) {
                    const int d = dq_.front();
                    dq_.pop_front();
                    F(d).dropped = true;
                    ++done_frames_;
                    free_image();
                }
                const int n = dq_.front();
                dq_.pop_front();
                show(n, now_);
            }
        }
        if (done_frames_ < m_.frames) at(now_ + P, [this] { vblank(); });
    }
    void vrr_try() {
        if (vrr_pending_ || dq_.empty()) return;
        const int n = dq_.front();
        const ns_t e = F(n).eligible;
        const ns_t pmin = static_cast<ns_t>(1e9 / m_.hz), pmax = static_cast<ns_t>(1e9 / m_.vrr_min_hz);
        ns_t t = std::max(e, last_scan_ ? last_scan_ + pmin : e);
        if (last_scan_) {
            while (t > last_scan_ + pmax) {  // low-framerate compensation: the panel repeats the last frame
                last_scan_ += pmax;
                ++lfc_repeats_;
                t = std::max(e, last_scan_ + pmin);
            }
        }
        vrr_pending_ = true;
        at(t, [this, n] {
            vrr_pending_ = false;
            dq_.pop_front();
            last_scan_ = now_;
            show(n, now_);
            vrr_try();
        });
    }

    Model m_;
    Policy& pol_;
    StartHook* hook_ = nullptr;
    std::vector<Frame> fr_;
    std::priority_queue<Ev> ev_;
    uint64_t seq_ = 0;
    ns_t now_ = 0, end_ = 0;
    Queue qa_, qb_, qo_;
    // game
    int game_wait_ = -1;
    std::vector<bool> tok_known_;
    std::vector<ns_t> tok_marks_;
    // worker
    std::deque<Task> wq_;
    bool w_busy_ = false;
    int w_wait_ = 0;  // 1 image, 2 headroom
    ns_t w_block_since_ = 0;
    int images_ = 0, images_held_ = 0, max_images_held_ = 0;
    // present thread
    std::deque<int> recs_;
    bool pt_busy_ = false, pt_holding_ = false;
    int pt_hold_frame_ = -1;
    uint64_t pt_hold_tok_ = 0;
    int max_records_ = 0;
    // display
    std::deque<int> dq_;
    int last_pushed_ = -1, shown_ = -1, done_frames_ = 0, lfc_repeats_ = 0;
    ns_t last_eligible_ = 0, last_scan_ = 0;
    bool vrr_pending_ = false, order_violation_ = false;
};

// ---- measures (research section 10) -----------------------------------------------------------------------------

struct Result {
    std::string policy;
    int shown = 0, dropped = 0;
    double fps = 0;                       // shown frames per second of model time (measured window)
    double rel_mean = 0;                  // mean release interval, ms (the rendered rate; equals the shown rate unless dropped)
    double ft_mean = 0, ft_p50 = 0, ft_p99 = 0, ft_p999 = 0;   // display intervals, ms
    double low1 = 0, low01 = 0;           // 1000 / p99 and 1000 / p99.9 of display intervals (fps equivalents)
    double ft_a_mean = 0, ft_b_mean = 0;  // display intervals ending in an A / B frame
    double alt_ms = 0, alt_a_ms = 0, alt_b_ms = 0;  // mean |d_n - d_{n-1}|, all and split by the owner of n
    double alt_idx = 0;                   // sum |d_n - d_{n-1}| / sum d_n (the pacer's alt_pm / 1000)
    double rel_alt_idx = 0;               // the same on release times (what the pacer's own statistics see)
    double anim_p50 = 0, anim_p99 = 0;    // |(start_n - start_{n-1}) - (flip_n - flip_{n-1})|, ms
    double age_p50 = 0, age_p99 = 0;      // flip - frame start, ms
    double hold_mean = 0, hold_p99 = 0;   // t_release - t_ready over records, ms
    double held_frac = 0;                 // records released after their ready time by the policy
    double repeats_per_k = 0;             // refreshes that repeated a frame, per 1000 shown (FIFO: intervals > 1 refresh)
    double depth_mean = 0;                // records queued after each push
    int depth_max = 0;
    double inline_frac = 0;
    double sample_bad = 0;                // records whose fence was already signalled at the first look (no exact sample)
    double busy_a = 0, busy_b = 0;        // GPU busy fraction
    double I_ms = 0;                      // the policy's interval at the end
    int why[static_cast<int>(pace::Why::kCount)] = {};
};

inline double pct(std::vector<double> v, double p) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    const double r = p / 100.0 * static_cast<double>(v.size() - 1);
    const size_t i = static_cast<size_t>(r);
    const double fr = r - static_cast<double>(i);
    return i + 1 < v.size() ? v[i] * (1 - fr) + v[i + 1] * fr : v[i];
}

// Over frames [lo, hi); by default the run without its warm-up and its last few frames (the drain).
inline Result summarize(const Sim& s, const Policy& pol, int lo_in = -1, int hi_in = -1) {
    const Model& m = s.model();
    const auto& fr = s.frames();
    Result r;
    r.policy = pol.name();
    const int lo = lo_in >= 0 ? lo_in : std::min(m.warm, m.frames - 2);
    const int hi = hi_in >= 0 ? hi_in : m.frames - std::max(2, m.latency + m.depth + 2);
    std::vector<double> d, anim, age, hold;
    double sum_alt = 0, sum_alt_a = 0, sum_alt_b = 0, sum_d = 0, sum_a = 0, sum_b = 0;
    int n_alt = 0, n_alt_a = 0, n_alt_b = 0, n_a = 0, n_b = 0, held = 0, recs = 0, inl = 0, depth_sum = 0;
    double rel_alt = 0, rel_sum = 0, prev_rd = -1;
    int prev = -1;
    double prev_d = -1;
    const double P = 1e9 / m.hz;
    double repeats = 0;
    ns_t t_first = 0, t_last = 0;
    for (int n = lo; n < hi; ++n) {
        const Frame& f = fr[static_cast<size_t>(n)];
        if (f.is_inline) ++inl;
        else {
            ++recs;
            const double h = to_ms(f.t_release - f.t_ready);
            hold.push_back(h);
            if (f.t_release > f.t_ready) ++held;
            depth_sum += f.depth_after_push;
            if (!f.sample_ok) r.sample_bad += 1;
            r.depth_max = std::max(r.depth_max, f.depth_after_push);
            r.why[static_cast<int>(f.why)]++;
        }
        if (f.is_inline) r.why[static_cast<int>(pace::Why::Inline)]++;
        if (n > lo) {
            const double rd = to_ms(f.t_release - fr[static_cast<size_t>(n - 1)].t_release);
            if (prev_rd >= 0) rel_alt += std::abs(rd - prev_rd), rel_sum += rd;
            prev_rd = rd;
        }
        if (f.dropped) {
            ++r.dropped;
            continue;
        }
        ++r.shown;
        age.push_back(to_ms(f.flip - f.start));
        if (!t_first) t_first = f.flip;
        t_last = f.flip;
        if (prev >= 0) {
            const Frame& p = fr[static_cast<size_t>(prev)];
            const double dn = to_ms(f.flip - p.flip);
            d.push_back(dn);
            anim.push_back(std::abs(to_ms(f.start - p.start) - dn));
            sum_d += dn;
            (f.owner ? sum_b : sum_a) += dn;
            ++(f.owner ? n_b : n_a);
            if (m.display == Display::Fifo) repeats += std::max(0.0, std::round(dn * 1e6 / P) - 1);
            if (prev_d >= 0) {
                const double a = std::abs(dn - prev_d);
                sum_alt += a, ++n_alt;
                if (f.owner) sum_alt_b += a, ++n_alt_b;
                else sum_alt_a += a, ++n_alt_a;
            }
            prev_d = dn;
        }
        prev = n;
    }
    if (hi - 1 > lo) r.rel_mean = to_ms(fr[static_cast<size_t>(hi - 1)].t_release - fr[static_cast<size_t>(lo)].t_release) / (hi - 1 - lo);
    r.fps = t_last > t_first ? static_cast<double>(r.shown - 1) * 1e9 / static_cast<double>(t_last - t_first) : 0;
    r.ft_mean = d.empty() ? 0 : sum_d / static_cast<double>(d.size());
    r.ft_p50 = pct(d, 50), r.ft_p99 = pct(d, 99), r.ft_p999 = pct(d, 99.9);
    r.low1 = r.ft_p99 > 0 ? 1000 / r.ft_p99 : 0;
    r.low01 = r.ft_p999 > 0 ? 1000 / r.ft_p999 : 0;
    r.ft_a_mean = n_a ? sum_a / n_a : 0;
    r.ft_b_mean = n_b ? sum_b / n_b : 0;
    r.alt_ms = n_alt ? sum_alt / n_alt : 0;
    r.alt_a_ms = n_alt_a ? sum_alt_a / n_alt_a : 0;
    r.alt_b_ms = n_alt_b ? sum_alt_b / n_alt_b : 0;
    r.alt_idx = sum_d > 0 ? sum_alt / sum_d : 0;
    r.rel_alt_idx = rel_sum > 0 ? rel_alt / rel_sum : 0;
    r.anim_p50 = pct(anim, 50), r.anim_p99 = pct(anim, 99);
    r.age_p50 = pct(age, 50), r.age_p99 = pct(age, 99);
    double hs = 0;
    for (double h : hold) hs += h;
    r.hold_mean = hold.empty() ? 0 : hs / static_cast<double>(hold.size());
    r.hold_p99 = pct(hold, 99);
    r.held_frac = recs ? static_cast<double>(held) / recs : 0;
    r.repeats_per_k = m.display == Display::Fifo ? (r.shown ? repeats * 1000 / r.shown : 0)
                                                 : (r.shown ? static_cast<double>(s.lfc_repeats()) * 1000 / s.done_frames() : 0);
    r.depth_mean = recs ? static_cast<double>(depth_sum) / recs : 0;
    r.sample_bad = recs ? r.sample_bad / recs : 0;
    r.inline_frac = (recs + inl) ? static_cast<double>(inl) / (recs + inl) : 0;
    const ns_t span = std::max<ns_t>(1, s.end_time() - kT0);
    r.busy_a = static_cast<double>(s.busy(0)) / static_cast<double>(span);
    r.busy_b = static_cast<double>(s.busy(1)) / static_cast<double>(span);
    r.I_ms = to_ms(static_cast<ns_t>(pol.interval()));
    return r;
}

}  // namespace wdb::pacesim
