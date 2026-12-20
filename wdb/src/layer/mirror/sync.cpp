// Mirror mode, synchronisation (milestone 7): fences, semaphores, queue submits, swapchain (A only), idle waits. The
// state machines (pending / armed bits, two-phase waits, B failure policy) are in syncstate.h; this file applies them to
// real objects.
//
// Waits (invariant 8): an app wait that only waits on A is never capped (vkd3d-proton waits on timeline values that the
// CPU signals much later, with infinite timeouts). What is bounded is B's lag: once A's side is satisfied, B gets at
// most WDB_B_LAG_MS more, in 50 ms slices; on expiry D1 applies (WDB_B_FAIL=degrade disables B and returns A's result,
// lost returns VK_ERROR_DEVICE_LOST). WDB_WAIT_LIMIT_MS bounds the layer-INTERNAL waits (consume submits, internal
// fences, teardown).
//
// Invariant 9: every queue operation on B happens inside the app call that holds the matching A queue's external
// synchronisation (submit, present, vkQueueWaitIdle, vkDeviceWaitIdle, destroy). A per-queue mutex on B's queue is
// taken as well, so that two app threads that are legitimately inside different calls cannot interleave on one B queue.
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <ctime>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <unordered_map>

#include "common/sigblock.h"
#include "common/sigdefer.h"
#include "generated/enum_strings.h"
#include "generated/mirror_cmds.h"
#include "generated/mirror_unwrap.h"
#include "layer/hud/hud.h"
#include "layer/mirror/afr_audit.h"
#include "layer/mirror/afr_depsync.h"
#include "layer/mirror/afr_depsync_logic.h"
#include "layer/mirror/afr_results.h"
#include "layer/mirror/afr_screen_rt.h"
#include "layer/mirror/afr_truedone_rt.h"
#include "layer/mirror/btrace.h"
#include "layer/mirror/chain.h"
#include "layer/mirror/dep.h"
#include "layer/mirror/memory.h"
#include "layer/mirror/sparse.h"
#include "layer/mirror/state.h"
#include "layer/mirror/vsync.h"
#include "layer/live.h"

namespace wdb::mirror {

namespace sync {
SyncCounters& counters() {
    static SyncCounters* c = new SyncCounters;  // leaked: statistics may be read after static destruction
    return *c;
}
}  // namespace sync

namespace {

using sync::bit;

template <class CI>
const CI* per_device_ci(const CI* ci, uint32_t d, UnwrapCtx& c) {
    CI* out = c.alloc<CI>(1);
    if (!out) return nullptr;
    *out = *ci;
    out->pNext = walk_pnext(ci->pNext, d, c);
    return out;
}

// Chaos exec (IV18): B's copy of a create info without the application's export info (every fd export is A's alone).
template <class CI>
const CI* without_export(const CI* b, VkStructureType export_type, UnwrapCtx& c) {
    if (!b || !find_chain_node(b->pNext, export_type)) return b;
    CI* e = c.alloc<CI>(1);
    if (!e) return b;
    *e = *b;
    VkBaseOutStructure* first = nullptr;
    VkBaseOutStructure* last = nullptr;
    for (auto* n = static_cast<const VkBaseInStructure*>(b->pNext); n; n = n->pNext) {
        if (n->sType == export_type) continue;
        VkBaseOutStructure* cp = copy_chain_node(n, c);
        if (!cp) return b;
        cp->pNext = nullptr;
        if (last) last->pNext = cp;
        else first = cp;
        last = cp;
    }
    e->pNext = first;
    return e;
}

unsigned long long u(uint64_t v) { return static_cast<unsigned long long>(v); }

// ---- test knob WDB_TEST_B_STALL --------------------------------------------------------------------------------------------
// The next B submit with at least one batch gets a command buffer in front that waits for a host event nobody sets, so its
// fence (and everything behind it on that queue) never signals: the B-lag path must notice. The event is set when B is
// declared failed and before teardown drains B, so that the process can still exit.
struct StallGadget {
    MDev* md;
    VkEvent ev;
    VkCommandPool pool;
    VkCommandBuffer cb;
    bool released;
};
struct StallState {
    std::mutex mu;
    std::vector<StallGadget> list;
    std::atomic<bool> fired{false};
};
StallState& stall_state() {
    static StallState* s = new StallState;
    return *s;
}
// Where the stall goes: 1 (a true value) the next B submit of the application, 2 ("handover") the first AFR handover
// copy-out. The second exists for lavapipe, which executes on a host thread: a stall there leaves the signals of every B
// submit behind it unsubmitted, and Mesa's runtime then blocks any later B submit that waits for one of those binary
// semaphores (a present's consume on B) without a bound, before the layer's bounded waits can notice the stall.
// 3 ("after_present:<frame>") the first application B submit once AFR's present thread runs and the frame clock reached <frame>
// (P1 critique 6: a stall the B-submit watchdog alone must resolve).
enum StallAt : int { kStallOff = 0, kStallSubmit = 1, kStallHandover = 2, kStallAfterPresent = 3 };
uint64_t g_stall_frame = 0;
int stall_where() {
    static const int at = [] {
        const Config& cfg = Config::from_process();
        const std::string v = trim(cfg.get_string("WDB_TEST_B_STALL"));
        if (v == "handover") return int(kStallHandover);
        if (v.rfind("after_present:", 0) == 0) {
            g_stall_frame = std::strtoull(v.c_str() + 14, nullptr, 10);
            return int(kStallAfterPresent);
        }
        return cfg.get_bool("WDB_TEST_B_STALL", false) ? int(kStallSubmit) : int(kStallOff);
    }();
    return at;
}

// A gadget on B for a queue of `family`: an event nobody sets and a command buffer that waits for it. Listed (stall_release
// sets the event, stall_destroy frees it once B is idle). Anything else than VK_SUCCESS: nothing was kept.
VkResult stall_make(MDev& md, uint32_t family, StallGadget* out) {
    StallState& st = stall_state();
    const VkuDeviceDispatchTable* t = md.tab[1];
    StallGadget g{&md, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, false};
    VkEventCreateInfo eci{VK_STRUCTURE_TYPE_EVENT_CREATE_INFO, nullptr, 0};
    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, 0, family};
    VkResult r = t->CreateEvent(md.dev[1], &eci, nullptr, &g.ev);
    if (r == VK_SUCCESS) r = t->CreateCommandPool(md.dev[1], &pci, nullptr, &g.pool);
    if (r == VK_SUCCESS) {
        VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, g.pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
        r = t->AllocateCommandBuffers(md.dev[1], &ai, &g.cb);
    }
    if (r == VK_SUCCESS) {
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, 0, nullptr};
        r = t->BeginCommandBuffer(g.cb, &bi);
        if (r == VK_SUCCESS) {
            t->CmdWaitEvents(g.cb, 1, &g.ev, VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, nullptr, 0, nullptr, 0, nullptr);
            r = t->EndCommandBuffer(g.cb);
        }
    }
    if (r != VK_SUCCESS) {
        if (g.pool) t->DestroyCommandPool(md.dev[1], g.pool, nullptr);
        if (g.ev) t->DestroyEvent(md.dev[1], g.ev, nullptr);
        return r;
    }
    {
        std::lock_guard<std::mutex> lk(st.mu);
        st.list.push_back(g);
    }
    *out = g;
    return VK_SUCCESS;
}

// A command buffer to put in front of B's next submit at `at`, or null (knob off or elsewhere, already fired, or it could
// not be made).
VkCommandBuffer stall_claim(MDev& md, const QueueEntry& qe, int at = kStallSubmit) {
    if (stall_where() == kStallAfterPresent && at == kStallSubmit) {
        if (!md.afr || !afr::present_thread_running(md) || md.afr->frame.load(std::memory_order_relaxed) < g_stall_frame) return VK_NULL_HANDLE;
    } else if (stall_where() != at) {
        return VK_NULL_HANDLE;
    }
    StallState& st = stall_state();
    if (st.fired.exchange(true)) return VK_NULL_HANDLE;
    StallGadget g{};
    const VkResult r = stall_make(md, qe.b_family != UINT32_MAX ? qe.b_family : qe.family, &g);  // chaos exec: B's family (III3)
    if (r != VK_SUCCESS) {
        WDB_LOG_WARN("MIRROR_TEST_B_STALL not injected: setup failed vk=%s", gen::enum_name_VkResult(static_cast<int64_t>(r)));
        return VK_NULL_HANDLE;
    }
    WDB_LOG_WARN("MIRROR_TEST_B_STALL injected: the next B submit waits for an event nobody signals (WDB_TEST_B_STALL=1)");
    return g.cb;
}
// ---- test knob WDB_TEST_B_ABANDON --------------------------------------------------------------------------------------------
// Takes the teardown's abandon path on purpose (b_teardown_unusable). 1: the idle wait is skipped, so a B that is out of use
// at vkDestroyDevice is abandoned even when it would have gone idle (its driver finishes on its own afterwards). hold: B never
// goes idle (a hung GPU) for the life of the process: no stall event (WDB_TEST_B_STALL) is ever set, and a B still in use at
// vkDestroyDevice first gets a stall on each of its queues, so the bounded drain times out, B is declared failed and abandoned.
// Lavapipe note: hold with a WDB_TEST_B_STALL that fires during the frames can block an application thread inside lavapipe
// for good under afr (a later B submit that waits for a binary semaphore behind the stall); use hold alone there.
enum AbandonTest : int { kAbandonOff = 0, kAbandonNow = 1, kAbandonHold = 2 };
int abandon_test() {
    static const int v = [] {
        const Config& cfg = Config::from_process();
        const std::string s = trim(cfg.get_string("WDB_TEST_B_ABANDON"));
        if (s == "hold") return int(kAbandonHold);
        return cfg.get_bool("WDB_TEST_B_ABANDON", false) ? int(kAbandonNow) : int(kAbandonOff);
    }();
    return v;
}

// Sets the events so that B's queues can drain.
void stall_release(MDev& md) {
    if (abandon_test() == kAbandonHold) return;  // WDB_TEST_B_ABANDON=hold: B never drains
    StallState& st = stall_state();
    std::lock_guard<std::mutex> lk(st.mu);
    for (StallGadget& g : st.list)
        if (g.md == &md && !g.released) {
            md.tab[1]->SetEvent(md.dev[1], g.ev);
            g.released = true;
        }
}
// After B is idle: frees the gadgets of this device.
void stall_destroy(MDev& md) {
    StallState& st = stall_state();
    std::lock_guard<std::mutex> lk(st.mu);
    for (size_t i = 0; i < st.list.size();) {
        StallGadget& g = st.list[i];
        if (g.md != &md) {
            ++i;
            continue;
        }
        md.tab[1]->DestroyCommandPool(md.dev[1], g.pool, nullptr);
        md.tab[1]->DestroyEvent(md.dev[1], g.ev, nullptr);
        st.list.erase(st.list.begin() + static_cast<long>(i));
    }
}

// ---- per-queue mutex for B ---------------------------------------------------------------------------------------------
// Striped by B's queue handle: a collision only serialises two queues needlessly. Timed (P1.i): in afr mode a thread stuck
// inside a B submit holds one, and every other taker must be able to give up. Leaked: application threads may still
// submit during exit.
constexpr uint32_t kBqStripes = 64;
wdb::UTimedMutex& bq_mutex(VkQueue qb) {
    static wdb::UTimedMutex* m = new wdb::UTimedMutex[kBqStripes];
    return m[(reinterpret_cast<uintptr_t>(qb) >> 4) % kBqStripes];
}

// ---- device loss and D1 ------------------------------------------------------------------------------------------------------

void note_lost(MDev& md, uint32_t side, const char* what) {
    if (side == 0) afr::note_a_lost(md);  // a sleeping frame-start gate opens (AFR.md: cut short by device loss)
    if (side == 0) mem_gw_a_lost(&md);    // review F3: no GPU write of a lost A is merged into the application's mapping
    auto& n = side == 0 ? sync::counters().device_lost_a : sync::counters().device_lost_b;
    if (n.fetch_add(1, std::memory_order_relaxed) < 8) {
        WDB_LOG_ERROR("MIRROR_DEVICE_LOST side=%s in=%s", side == 0 ? "A" : "B", what);
        log::flush();  // the app usually aborts right after: bounded, and it only happens on a loss
    }
}
VkResult a_res(MDev& md, const char* what, VkResult r) {
    if (r == VK_ERROR_DEVICE_LOST) note_lost(md, 0, what);
    return r;
}

// Device B failed doing `what` on `object` for `reason` (D1). Returns what the app call returns: A's result under
// degrade, VK_ERROR_DEVICE_LOST under lost. b_failed() logs the one canonical line (MIRROR_B_DEGRADED / MIRROR_B_LOST).
VkResult b_fail(MDev& md, const char* what, const char* object, const char* reason, VkResult r, VkResult a_result) {
    if (r == VK_ERROR_DEVICE_LOST) note_lost(md, 1, what);
    if (btrace::on() && md.b_usable()) btrace::dump(md, reason, what, nullptr, 0, 0);  // WDB_B_TRACE (once; a no-op after the first)
    const VkResult res = b_failed(md, what, r, a_result, reason, object);
    if (md.b_state() != sync::BState::Healthy) {
        stall_release(md);
        log::flush();  // an app that gets DEVICE_LOST tends to abort at once: keep the evidence
    }
    return res;
}

struct ObjName {
    char s[48];
    ObjName(const char* kind, uint64_t h) { std::snprintf(s, sizeof s, "%s:0x%llx", kind, u(h)); }
};

// B's queue mutex for a layer or application submit (state.h b_queue_lock). Mirror mode: lock() as before (F1).
bool bq_lock(MDev& md, VkQueue qb, std::unique_lock<wdb::UTimedMutex>* lk) {
    wdb::UTimedMutex& m = bq_mutex(qb);
    if (!md.afr) {
        *lk = std::unique_lock<wdb::UTimedMutex>(m);
        return true;
    }
    const uint64_t t0 = mono_ns();
    if (m.try_lock()) {
        *lk = std::unique_lock<wdb::UTimedMutex>(m, std::adopt_lock);
        return true;
    }
    const btrace::WaitMark wm("b_queue_lock", handle_bits(qb));
    for (;;) {
        if (m.try_lock_for(std::chrono::milliseconds(50))) {
            *lk = std::unique_lock<wdb::UTimedMutex>(m, std::adopt_lock);
            return true;
        }
        afr::watchdog_tick(md);  // the holder may be blocked inside B's driver (P1 section 9)
        if (!md.b_usable()) return false;
        if (mono_ns() - t0 >= md.wait_limit_ns) {
            ObjName o("queue", handle_bits(qb));
            (void)b_fail(md, "b queue lock", o.s, "b_queue_lock_timeout", VK_TIMEOUT, VK_SUCCESS);
            return false;
        }
    }
}

// ---- per-object lag timers ------------------------------------------------------------------------------------------------
// A fence / timeline semaphore wrapper keeps the start of its B lag in Wrapped::ext (0 = none): the mono_ns at which A
// was first seen done while B was not. Neither type has other ext data, so wrapped_ext_free ignores it.
uint64_t lag_load(const Wrapped* w) { return __atomic_load_n(&w->ext_pad, __ATOMIC_ACQUIRE); }
uint64_t lag_arm(Wrapped* w, uint64_t t) {  // the start in force
    uint64_t expect = 0;
    if (__atomic_compare_exchange_n(&w->ext_pad, &expect, t, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return t;
    return expect;
}
void lag_clear(Wrapped* w) { __atomic_store_n(&w->ext_pad, uint64_t{0}, __ATOMIC_RELEASE); }

// A timeline semaphore's per-value lag timer (syncstate.h value_lag_poll), in a side table; Wrapped::ext_pad != 0 says its timer
// runs, so a poll that finds B level with A and no timer takes no lock.
struct ValueLagTable {
    std::mutex mu;
    std::unordered_map<const Wrapped*, sync::ValueLag> m;
};
constexpr uint32_t kLagShards = 16;
ValueLagTable& lag_shard(const Wrapped* w) {
    static ValueLagTable* t = new ValueLagTable[kLagShards];  // leaked: application threads may still poll during exit
    return t[(reinterpret_cast<uintptr_t>(w) >> 5) % kLagShards];
}
struct ValuePoll {
    sync::ValueLagStep step = sync::ValueLagStep::Level;
    uint64_t sample_ns = 0;  // B reached the value its timer was on: how long it took
    uint64_t start_ns = 0;   // the timer in force after the poll (0: none)
};
ValuePoll value_lag(Wrapped* w, uint64_t va, uint64_t vb, uint64_t budget_ns, bool per_object) {
    ValuePoll p;
    if (per_object) {  // WDB_TEST_B_LAG_PER_OBJECT: 9dde745's timer (ext_pad holds its start), the negative control
        const uint64_t now = mono_ns();
        if (vb >= va) {
            if (const uint64_t s = lag_load(w)) p.sample_ns = now - s;
            lag_clear(w);
            return p;
        }
        p.start_ns = lag_arm(w, now);
        p.step = sync::lag_verdict(p.start_ns, now, budget_ns) == sync::LagVerdict::Expired ? sync::ValueLagStep::Expired : sync::ValueLagStep::Behind;
        return p;
    }
    if (vb >= va && !lag_load(w)) return p;  // level, no timer: no lock
    ValueLagTable& t = lag_shard(w);
    std::lock_guard<std::mutex> lk(t.mu);
    sync::ValueLag& s = t.m[w];
    p.step = sync::value_lag_poll(s, va, vb, mono_ns(), budget_ns, &p.sample_ns);
    p.start_ns = s.start_ns;
    // The entry stays while the semaphore lives (invariant 10: no heap once warm); ext_pad says whether its timer runs.
    if (!s.start_ns) lag_clear(w);
    else __atomic_store_n(&w->ext_pad, uint64_t{1}, __ATOMIC_RELEASE);
    return p;
}
void value_lag_forget(Wrapped* w) {  // vkDestroySemaphore (and an expired timer)
    ValueLagTable& t = lag_shard(w);
    std::lock_guard<std::mutex> lk(t.mu);
    t.m.erase(w);
    lag_clear(w);
}

void account(const sync::TwoPhase& r) {
    stats().wait_slices.fetch_add(r.a_slices + r.b_slices, std::memory_order_relaxed);
    if (r.end == sync::TwoPhaseEnd::BLagExpired) stats().wait_timeouts.fetch_add(1, std::memory_order_relaxed);
    if (r.end == sync::TwoPhaseEnd::Satisfied && r.b_used) sync::counters().b_lag.record(r.lag_ns);
}

// ---- internal fences on B (idle drains, present consumes) ----------------------------------------------------------------
// Fences of internal submits come from a small pool per device; one that was submitted and is not known to be signalled
// is never recycled or destroyed (a timeout leaves it pending).
struct Pending {
    MDev* md;
    VkFence f;
    uint64_t t_ns;
    uint32_t kind;  // 0 = present consume
};
struct InternalFences {
    std::mutex mu;
    std::vector<Pending> live;                         // submitted, not yet seen signalled
    std::vector<std::pair<MDev*, VkFence>> spare;      // unsignalled, reusable
};
InternalFences& ifences() {
    static InternalFences* f = new InternalFences;
    return *f;
}
constexpr size_t kSpareMax = 8;
constexpr uint64_t kTeardownIdleNs = 2000ull * 1000 * 1000;  // best-effort vkDeviceWaitIdle on a B that is no longer in use

// The internal fence pool reads B's table directly: the idle probe (sanctioned, invariant 22) uses it after B is out of use.
VkResult take_fence(MDev& md, VkFence* out) {
    {
        InternalFences& f = ifences();
        std::lock_guard<std::mutex> lk(f.mu);
        for (size_t i = 0; i < f.spare.size(); ++i)
            if (f.spare[i].first == &md) {
                *out = f.spare[i].second;
                f.spare.erase(f.spare.begin() + static_cast<long>(i));
                return VK_SUCCESS;
            }
    }
    VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, 0};
    return md.tab[1]->CreateFence(md.dev[1], &fci, nullptr, out);
}
// `f` is signalled: reset it and keep it for reuse (or destroy it when the pool is full).
void give_back_fence(MDev& md, VkFence f) {
    if (md.tab[1]->ResetFences(md.dev[1], 1, &f) == VK_SUCCESS) {
        InternalFences& i = ifences();
        std::lock_guard<std::mutex> lk(i.mu);
        size_t n = 0;
        for (auto& s : i.spare) n += s.first == &md;
        if (n < kSpareMax) {
            i.spare.emplace_back(&md, f);
            return;
        }
    }
    md.tab[1]->DestroyFence(md.dev[1], f, nullptr);
}

// Non-blocking: fences of present consume submits that have signalled go back to the pool. One pending longer than
// WDB_WAIT_LIMIT_MS means B's queue is stuck: D1.
void reap_consumes(MDev& md) {
    if (!md.b_usable()) return;  // invariant 22: what is still pending goes with the teardown drain
    InternalFences& f = ifences();
    std::vector<VkFence> done;  // warm after the first call: reserve below
    VkResult fail = VK_SUCCESS;
    uint64_t fail_age = 0;
    VkFence fail_f = VK_NULL_HANDLE;
    {
        std::lock_guard<std::mutex> lk(f.mu);
        if (f.live.empty()) return;
        const uint64_t now = mono_ns();
        for (size_t i = 0; i < f.live.size();) {
            Pending& p = f.live[i];
            if (p.md != &md) {
                ++i;
                continue;
            }
            const BSanctioned bs;  // gated on entry: in flight
            const VkResult r = dtab(&md, 1)->GetFenceStatus(md.dev[1], p.f);
            if (r == VK_SUCCESS) {
                done.push_back(p.f);
            } else if (r == VK_NOT_READY && now - p.t_ns < md.wait_limit_ns) {
                ++i;
                continue;
            } else if (fail == VK_SUCCESS) {
                fail = r == VK_NOT_READY ? VK_TIMEOUT : r;
                fail_age = now - p.t_ns;
                fail_f = p.f;
            }
            f.live.erase(f.live.begin() + static_cast<long>(i));  // a failed one stays pending on B: deliberately not destroyed
        }
    }
    for (VkFence x : done) give_back_fence(md, x);
    if (fail != VK_SUCCESS) {
        if (fail == VK_TIMEOUT) stats().wait_timeouts.fetch_add(1, std::memory_order_relaxed);
        ObjName o("consume_fence", handle_bits(fail_f));
        WDB_LOG_WARN("MIRROR_CONSUME_STUCK age_ms=%llu", u(fail_age / 1000000));
        (void)b_fail(md, "present consume", o.s, fail == VK_TIMEOUT ? "consume_timeout" : "b_error", fail, VK_SUCCESS);
    }
}

// B is idle: every internal fence of this device is signalled and can go.
void release_internal_fences(MDev& md) {
    InternalFences& f = ifences();
    std::lock_guard<std::mutex> lk(f.mu);
    for (size_t i = 0; i < f.live.size();) {
        if (f.live[i].md == &md) {
            md.tab[1]->DestroyFence(md.dev[1], f.live[i].f, nullptr);
            f.live.erase(f.live.begin() + static_cast<long>(i));
        } else {
            ++i;
        }
    }
    for (size_t i = 0; i < f.spare.size();) {
        if (f.spare[i].first == &md) {
            md.tab[1]->DestroyFence(md.dev[1], f.spare[i].second, nullptr);
            f.spare.erase(f.spare.begin() + static_cast<long>(i));
        } else {
            ++i;
        }
    }
}

// What an abandoned B keeps (invariant 22): the handles of every B object the layer gave up on, referenced for the life of
// the process. Nothing ever runs them; they exist so that the leak is deliberate and visible as such (LeakSanitizer sees the
// driver's objects as reachable). Leaked.
struct AbandonedB {
    std::mutex mu;
    std::vector<Deferred> entries;  // deferred destroys that never ran
    std::vector<uint64_t> handles;  // internal fences, stall events and pools
};
AbandonedB& abandoned_b() {
    static AbandonedB* a = new AbandonedB;
    return *a;
}

// B cannot be drained: forget this device's internal fences and stall gadgets WITHOUT calling into B (their handles are
// abandoned together with the device; a stuck driver must not be asked to destroy objects that may still be in use).
// The layer-side records go, so that nothing refers to the MDev that is about to be deleted; the handles are kept.
void forget_internal_objects(MDev& md) {
    std::vector<uint64_t> keep;
    {
        InternalFences& f = ifences();
        std::lock_guard<std::mutex> lk(f.mu);
        for (const Pending& p : f.live)
            if (p.md == &md) keep.push_back(handle_bits(p.f));
        for (const auto& p : f.spare)
            if (p.first == &md) keep.push_back(handle_bits(p.second));
        f.live.erase(std::remove_if(f.live.begin(), f.live.end(), [&](const Pending& p) { return p.md == &md; }), f.live.end());
        f.spare.erase(std::remove_if(f.spare.begin(), f.spare.end(), [&](const std::pair<MDev*, VkFence>& p) { return p.first == &md; }), f.spare.end());
    }
    {
        StallState& st = stall_state();
        std::lock_guard<std::mutex> lk(st.mu);
        for (const StallGadget& g : st.list)
            if (g.md == &md) {
                keep.push_back(handle_bits(g.ev));
                keep.push_back(handle_bits(g.pool));
            }
        st.list.erase(std::remove_if(st.list.begin(), st.list.end(), [&](const StallGadget& g) { return g.md == &md; }), st.list.end());
    }
    std::lock_guard<std::mutex> lk(md.b_probe.mu);
    for (VkFence f : md.b_probe.fences) keep.push_back(handle_bits(f));
    md.b_probe.fences.clear();
    AbandonedB& a = abandoned_b();
    std::lock_guard<std::mutex> ak(a.mu);
    a.handles.insert(a.handles.end(), keep.begin(), keep.end());
    md.deferred.abandon(&a.entries);  // invariant 22: what B may still be using is leaked with B
}

// Drains the B queues `qs` (n of them): an empty submit with a fence each, then one bounded wait for all of them, in 50 ms
// slices up to budget_ns. VK_TIMEOUT: B did not drain (the fences stay pending, not destroyed).
VkResult b_idle(MDev& md, const VkQueue* qs, uint32_t n, uint64_t budget_ns) {
    if (n == 0 || md.icd_b.device == VK_NULL_HANDLE) return VK_SUCCESS;
    const VkuDeviceDispatchTable* t = md.tab[1];
    VkFence fs[64];
    uint32_t k = 0;
    VkResult r = VK_SUCCESS;
    bool lock_timeout = false;
    for (uint32_t i = 0; i < n && k < 64; ++i) {
        VkFence f = VK_NULL_HANDLE;
        r = take_fence(md, &f);
        if (r != VK_SUCCESS) break;
        {
            std::unique_lock<wdb::UTimedMutex> lk(bq_mutex(qs[i]), std::defer_lock);
            // afr: a thread stuck inside B's driver may hold it (P1.i); not getting it is a drain that did not finish.
            if (md.afr) {
                if (!lk.try_lock_for(std::chrono::nanoseconds(budget_ns))) r = VK_TIMEOUT;
            } else {
                lk.lock();
            }
            if (r == VK_SUCCESS) {
                const afr::BWatch watch(md);
                r = t->QueueSubmit(qs[i], 0, nullptr, f);  // signals after everything submitted to the queue before it
            }
        }
        if (r == VK_TIMEOUT) {  // never submitted; the ones before it are, and are waited for below
            t->DestroyFence(md.dev[1], f, nullptr);
            lock_timeout = true;
            r = VK_SUCCESS;
            break;
        }
        if (r != VK_SUCCESS) {
            t->DestroyFence(md.dev[1], f, nullptr);
            break;
        }
        fs[k++] = f;
    }
    if (r == VK_SUCCESS && k) {
        sync::BoundedResult w = sync::bounded_wait(mono_ns, budget_ns, budget_ns, [&](uint64_t slice) { return t->WaitForFences(md.dev[1], k, fs, VK_TRUE, slice); });
        stats().wait_slices.fetch_add(w.slices, std::memory_order_relaxed);
        r = w.result;
        if (r == VK_TIMEOUT) return r;  // pending: deliberately not destroyed
    }
    for (uint32_t i = 0; i < k; ++i) {
        if (r == VK_SUCCESS) give_back_fence(md, fs[i]);
        else t->DestroyFence(md.dev[1], fs[i], nullptr);
    }
    return r == VK_SUCCESS && lock_timeout ? VK_TIMEOUT : r;
}

std::vector<VkQueue> b_queues(MDev& md) {
    std::vector<VkQueue> out;
    std::lock_guard<wdb::UMutex> lk(md.qmu);
    for (const QueueEntry& e : md.queues)  // distinct: two A queues may share one B queue (chaos exec, H6)
        if (e.b && std::find(out.begin(), out.end(), e.b) == out.end()) out.push_back(e.b);
    return out;
}

// ---- B out of use: the idle probe and the deferred destroys (invariant 22) ------------------------------------------------
// Never blocks. The first call puts an empty batch with a fence behind everything on each B queue: B is out of use, so nothing
// follows it there (submit_impl and consume_on_b re-check b_usable() under bq_mutex, which closes the race with a submit that
// was already past its check when B was declared failed). Later calls read the fences. Caller holds md.b_probe.mu.
bool probe_idle_locked(MDev& md) {
    BIdleProbe& p = md.b_probe;
    const VkuDeviceDispatchTable* t = md.tab[1];
    if (p.state == BIdleProbe::NotStarted) {
        stall_release(md);  // a stalled B queue can finish now
        const std::vector<VkQueue> qs = b_queues(md);
        // afr (P1 critique 4): all or nothing. A stripe held by a thread inside B's driver means that submit may still reach
        // B: stay NotStarted (the caller retries), never declare idle with fences for only some of the queues. Mirror mode
        // keeps lock() per queue (F1).
        std::vector<std::unique_lock<wdb::UTimedMutex>> held;
        if (md.afr) {
            std::vector<wdb::UTimedMutex*> stripes;
            for (VkQueue q : qs)
                if (std::find(stripes.begin(), stripes.end(), &bq_mutex(q)) == stripes.end()) stripes.push_back(&bq_mutex(q));
            for (wdb::UTimedMutex* m : stripes) {
                std::unique_lock<wdb::UTimedMutex> lk(*m, std::try_to_lock);
                if (!lk.owns_lock()) return false;  // `held` unlocks what was taken
                held.push_back(std::move(lk));
            }
        }
        p.state = BIdleProbe::Submitted;
        for (VkQueue q : qs) {
            VkFence f = VK_NULL_HANDLE;
            VkResult r = take_fence(md, &f);
            if (r == VK_SUCCESS) {
                std::unique_lock<wdb::UTimedMutex> lk(bq_mutex(q), std::defer_lock);
                if (!md.afr) lk.lock();
                r = t->QueueSubmit(q, 0, nullptr, f);
            }
            if (r != VK_SUCCESS) {
                if (f) t->DestroyFence(md.dev[1], f, nullptr);  // never submitted
                p.state = BIdleProbe::Unknown;
                break;
            }
            p.fences.push_back(f);
        }
    }
    if (p.state == BIdleProbe::Submitted) {
        for (VkFence f : p.fences) {
            const VkResult r = t->GetFenceStatus(md.dev[1], f);
            if (r == VK_NOT_READY) return false;
            if (r != VK_SUCCESS) {
                p.state = BIdleProbe::Unknown;  // the fences stay pending: teardown decides
                return false;
            }
        }
        for (VkFence f : p.fences) give_back_fence(md, f);
        p.fences.clear();
        p.state = BIdleProbe::Idle;
    }
    return p.state == BIdleProbe::Idle;
}

void log_deferred_released(const MDev& md, const char* reason, size_t n) {
    WDB_LOG_INFO("MIRROR_B_DEFERRED_RELEASED reason=%s released=%zu deferred_destroys=%llu (device B is idle: the destroys held back since it went out of use ran)",
                 reason, n, u(md.deferred.pushed()));
}

// Teardown with B idle (or lost): the deferred destroys, oldest first, and the probe's fences.
void release_deferred(MDev& md) {
    {
        std::lock_guard<std::mutex> lk(md.b_probe.mu);
        for (VkFence f : md.b_probe.fences) md.tab[1]->DestroyFence(md.dev[1], f, nullptr);
        md.b_probe.fences.clear();
    }
    const size_t n = md.deferred.release(md.dev[1]);
    if (n) log_deferred_released(md, "teardown", n);
}

}  // namespace

// ---- invariant 22: nothing is destroyed, freed or reset on B until B is proven idle ----------------------------------------

bool b_settled(MDev& md) {
    if (md.b_usable() || md.deferred.settled()) return true;
    if (md.icd_b.device == VK_NULL_HANDLE) return false;
    {
        std::lock_guard<std::mutex> lk(md.b_probe.mu);
        if (!probe_idle_locked(md)) return false;
    }
    size_t ran = 0;
    if (md.deferred.settle(md.dev[1], &ran)) log_deferred_released(md, "b_idle", ran);  // once; the entries run without b_probe.mu
    return md.deferred.settled();  // false: another thread is draining it, queue behind it
}

bool b_defer(MDev& md, const Deferred& e) {
    if (b_settled(md)) return false;
    return md.deferred.push(e);  // false: settled meanwhile
}

bool b_defer_destroy(const MirrorDevice* md, const Deferred& e) {
    return md && b_defer(*static_cast<MDev*>(const_cast<MirrorDevice*>(md)), e);
}

bool b_in_use(const MirrorDevice* md) { return md && static_cast<const MDev*>(md)->b_usable(); }

// ---- Stage 2b P4: the internal fence pool for the results records (afr_results.h) --------------------------------------------
VkResult afr_take_internal_fence(MDev& md, VkFence* out) {
    if (!md.b_usable()) return VK_ERROR_DEVICE_LOST;
    return take_fence(md, out);
}
void afr_give_internal_fence(MDev& md, VkFence f) {
    if (!f) return;
    if (!md.b_usable()) return afr_park_internal_fence(md, f);
    give_back_fence(md, f);
}
// A fence that may never signal: destroyed once B is proven idle (b_defer), or now when B is in use, which the callers only
// let happen after B was drained (device destroy) or declared failed first (afr_results.cpp process).
void afr_park_internal_fence(MDev& md, VkFence f) {
    if (!f) return;
    if (!b_defer(md, deferred_destroy(md.tab[1]->DestroyFence, f, nullptr))) md.tab[1]->DestroyFence(md.dev[1], f, nullptr);
}

void note_b_call(const MirrorDevice* md) {
    if (!md || b_in_use(md)) return;
    if (stats().b_calls_after_degrade.fetch_add(1, std::memory_order_relaxed) == 0)
        WDB_LOG_WARN("MIRROR_B_CALL_AFTER_DEGRADE (a call reached device B after it went out of use; counted in MIRROR_STATS b_calls_after_degrade)");
}

// ---- bounded drain of B (teardown; layer-internal, WDB_WAIT_LIMIT_MS) ----------------------------------------------------

VkResult b_queue_idle(MDev& md, VkQueue b_queue) {
    if (!b_queue || md.icd_b.device == VK_NULL_HANDLE) return VK_SUCCESS;
    stall_release(md);
    VkResult r = b_idle(md, &b_queue, 1, md.wait_limit_ns);
    if (r == VK_TIMEOUT) {
        stats().wait_timeouts.fetch_add(1, std::memory_order_relaxed);
        ObjName o("queue", handle_bits(b_queue));
        (void)b_fail(md, "queue idle", o.s, "idle_timeout", VK_TIMEOUT, VK_SUCCESS);
    }
    return r;
}

size_t b_abandon_deferred(MDev& md) {
    AbandonedB& a = abandoned_b();
    std::lock_guard<std::mutex> lk(a.mu);
    return md.deferred.abandon(&a.entries);
}

// WDB_TEST_B_ABANDON=hold at vkDestroyDevice with B still in use: a stall on each B queue that is never released, before
// anything of the teardown (afr: before the present thread drains its records).
void test_abandon_hold(MDev& md) {
    if (abandon_test() != kAbandonHold || !md.b_usable()) return;
    std::vector<QueueEntry> qs;
    {
        std::lock_guard<wdb::UMutex> lk(md.qmu);
        for (const QueueEntry& e : md.queues)
            if (e.b && std::none_of(qs.begin(), qs.end(), [&](const QueueEntry& o) { return o.b == e.b; })) qs.push_back(e);  // distinct B queues
    }
    uint32_t n = 0;
    for (const QueueEntry& qe : qs) {
        StallGadget g{};
        if (!md.b_usable() || stall_make(md, qe.b_family != UINT32_MAX ? qe.b_family : qe.family, &g) != VK_SUCCESS) continue;
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &g.cb, 0, nullptr};
        std::unique_lock<wdb::UTimedMutex> lk;
        if (!bq_lock(md, qe.b, &lk) || !md.b_usable()) continue;
        const BSanctioned bs;  // gated under the lock
        const afr::BWatch watch(md);
        if (dtab(&md, 1)->QueueSubmit(qe.b, 1, &si, VK_NULL_HANDLE) == VK_SUCCESS) ++n;
    }
    WDB_LOG_WARN("MIRROR_TEST_B_ABANDON hold: %u B queue(s) stalled for good before the teardown drain", n);
}

VkResult b_device_idle(MDev& md) {
    stall_release(md);
    std::vector<VkQueue> qs = b_queues(md);
    VkResult r = b_idle(md, qs.data(), static_cast<uint32_t>(qs.size()), md.wait_limit_ns);
    if (r == VK_TIMEOUT) {
        stats().wait_timeouts.fetch_add(1, std::memory_order_relaxed);
        (void)b_fail(md, "device idle", "device", "idle_timeout", VK_TIMEOUT, VK_SUCCESS);
        return r;
    }
    if (r == VK_SUCCESS) {  // idle: nothing of ours is in flight any more
        release_internal_fences(md);
        stall_destroy(md);
    }
    return r;
}

// Teardown of a B that is no longer in use (degraded or lost, or one whose drain just timed out). Best effort and bounded:
// vkDeviceWaitIdle on B runs on a helper thread that is given kTeardownIdleNs (and never more than WDB_WAIT_LIMIT_MS). Idle,
// or an error such as device lost: B's internal fences and stall objects are destroyed and B can be destroyed. A timeout: the
// layer-side records are dropped, the helper is left to finish on its own, and B is abandoned (returns false: the caller must
// not destroy it). Never hangs.
bool b_teardown_unusable(MDev& md) {
    const VkuDeviceDispatchTable* t = md.tab[1];
    if (md.icd_b.device == VK_NULL_HANDLE || !t || !t->DeviceWaitIdle) {
        forget_internal_objects(md);
        return true;
    }
    stall_release(md);  // a stalled B queue can finish now
    struct Shared {
        std::mutex mu;
        std::condition_variable cv;
        bool done = false;
        VkResult r = VK_SUCCESS;
    };
    auto sh = std::make_shared<Shared>();
    const PFN_vkDeviceWaitIdle fn = t->DeviceWaitIdle;  // by value: the helper may outlive md
    const VkDevice dev = md.icd_b.device;
    bool started = true;
    try {
        BlockAllSignals block;  // the helper is born with process-directed signals blocked (common/sigblock.h)
        std::thread([sh, fn, dev] {
            const VkResult r = fn(dev);
            std::lock_guard<std::mutex> lk(sh->mu);
            sh->r = r;
            sh->done = true;
            sh->cv.notify_all();
        }).detach();
    } catch (...) {
        started = false;
    }
    const bool skip_wait = abandon_test() == kAbandonNow;  // testing: abandoned whatever B does (hold waits: B never goes idle)
    const uint64_t budget = skip_wait ? 0 : std::min<uint64_t>(kTeardownIdleNs, md.wait_limit_ns);
    bool done = false;
    VkResult r = VK_TIMEOUT;
    if (started && !skip_wait) {
        std::unique_lock<std::mutex> lk(sh->mu);
        done = sh->cv.wait_for(lk, std::chrono::nanoseconds(budget), [&] { return sh->done; });
        r = sh->r;
    }
    if (!done) {
        const size_t nd = md.deferred.size();
        forget_internal_objects(md);
        // B's threads (and the helper above) may run for the life of the process: the code and the driver state they use stay.
        const IcdAbandon pin = icd_abandon_device(md.icd_b);
        stats().wait_timeouts.fetch_add(1, std::memory_order_relaxed);
        WDB_LOG_WARN("MIRROR_B_ABANDONED reason=%s budget_ms=%llu deferred_abandoned=%zu (device B did not go idle; its objects are not destroyed) "
                     "pinned=%u pin_failed=%u",
                     !started ? "no_helper_thread" : skip_wait ? "test" : "teardown_idle_timeout", u(budget / 1000000), nd,
                     pin.pinned, pin.pin_failed);
        return false;
    }
    release_deferred(md);         // invariant 22: B is idle now, what the application destroyed meanwhile goes first
    release_internal_fences(md);  // idle, or lost: either way nothing of ours can still be running
    stall_destroy(md);
    if (r != VK_SUCCESS) WDB_LOG_INFO("MIRROR_B_TEARDOWN vkDeviceWaitIdle on B returned %s; B objects destroyed anyway", gen::enum_name_VkResult(static_cast<int64_t>(r)));
    return true;
}

// ---- fences -------------------------------------------------------------------------------------------------------------

VKAPI_ATTR VkResult VKAPI_CALL hw_vkCreateFence(VkDevice device, const VkFenceCreateInfo* ci, const VkAllocationCallbacks* alloc, VkFence* out) {
    return guard_ret<VkResult>("vkCreateFence", VK_ERROR_OUT_OF_HOST_MEMORY, [&]() -> VkResult {
        MDev* md = md_of_device(device);
        if (!md || !ci || !out) return VK_ERROR_UNKNOWN;
        ArenaScope arena;
        UnwrapCtx c[2] = {UnwrapCtx("vkCreateFence", kCmd_vkCreateFence), UnwrapCtx("vkCreateFence", kCmd_vkCreateFence)};
        const VkFenceCreateInfo* a[2];
        for (uint32_t d = 0; d < 2; ++d) {
            a[d] = per_device_ci(ci, d, c[d]);
            if (!c[d].ok()) {
                count_drop(kCmd_vkCreateFence, c[d].err_reason);
                return c[d].err;
            }
        }
        if (md->hetero) a[1] = without_export(a[1], VK_STRUCTURE_TYPE_EXPORT_FENCE_CREATE_INFO, c[1]);  // chaos exec (IV18): fd export is A's
        Wrapped* w = nullptr;
        VkResult r = create_wrapped<VkFence>(
            *md, c[0].in_mask, out, [&](uint32_t d, VkFence* h) { return dtab(md, d)->CreateFence(md->dev[d], a[d], alloc, h); },
            [&](uint32_t d, VkFence h) { dtab(md, d)->DestroyFence(md->dev[d], h, alloc); }, &w);
        if (r >= 0 && w) {
            uint16_t armed = sync::fence_on_create((ci->flags & VK_FENCE_CREATE_SIGNALED_BIT) != 0);
            armed = static_cast<uint16_t>(armed & w->mask);
            wr_store(w, armed);
        }
        return r;
    });
}

VKAPI_ATTR void VKAPI_CALL hw_vkDestroyFence(VkDevice device, VkFence fence, const VkAllocationCallbacks* alloc) {
    guard_void("vkDestroyFence", [&] {
        if (!fence) return;
        MDev* md = md_of_device(device);
        Wrapped* w = checked(fence);
        if (!w) {
            log_bad_magic("vkDestroyFence");
            return;
        }
        if (!md) return;
        // Review F3: a fence may be destroyed only once its submit is done; its record goes (a new fence at the same address must
        // not inherit it). Merges what that submit wrote when nothing observed it yet; one atomic load while nothing is pending.
        mem_gw_fences_done(md, &fence, 1, true);
        if (md->afr) afr::drain_for_destroy(*md, "fence_destroy");  // the application's presents came first (AFR.md 12.1, drains)
        for (int d = 1; d >= 0; --d) {
            if (!((w->mask >> d) & 1)) continue;
            const VkFence h = handle_from<VkFence>(w->real[d]);
            if (d == 1 && b_defer(*md, deferred_destroy(md->tab[1]->DestroyFence, h, alloc))) continue;  // invariant 22
            md->tab[d]->DestroyFence(md->dev[d], h, alloc);
        }
        release_wrapped(w);
    });
}

VKAPI_ATTR VkResult VKAPI_CALL hw_vkResetFences(VkDevice device, uint32_t n, const VkFence* fences) {
    return guard_ret<VkResult>("vkResetFences", VK_ERROR_OUT_OF_HOST_MEMORY, [&]() -> VkResult {
        MDev* md = md_of_device(device);
        if (!md || (n && !fences)) return VK_ERROR_UNKNOWN;
        if (md->lost()) return VK_ERROR_DEVICE_LOST;
        ArenaScope arena;
        VkFence* real[2] = {thread_arena().alloc_array<VkFence>(n ? n : 1), thread_arena().alloc_array<VkFence>(n ? n : 1)};
        if (!real[0] || !real[1]) return VK_ERROR_OUT_OF_HOST_MEMORY;
        uint32_t k[2] = {0, 0};
        for (uint32_t i = 0; i < n; ++i) {
            Wrapped* w = checked(fences[i]);
            if (!w) {
                log_bad_magic("vkResetFences");
                count_drop(kCmd_vkResetFences, DropReason::BadMagic);
                return VK_ERROR_UNKNOWN;
            }
            for (uint32_t d = 0; d < 2; ++d)
                if ((w->mask >> d) & 1) real[d][k[d]++] = handle_from<VkFence>(w->real[d]);
        }
        // Review F3: a fence may be reset only once its submit is done (VUID-vkResetFences-pFences-01123): its record goes, so a later
        // signal that is not a recorded submit's (an acquire's, say) cannot be taken for that submit's completion.
        mem_gw_fences_done(md, fences, n, true);
        VkResult ra = k[0] ? a_res(*md, "vkResetFences", md->tab[0]->ResetFences(md->dev[0], k[0], real[0])) : VK_SUCCESS;
        if (ra < 0) return ra;
        VkResult res = ra;
        if (k[1] && md->b_usable()) {
            const BSanctioned bs;  // gated: in flight
            VkResult rb = dtab(md, 1)->ResetFences(md->dev[1], k[1], real[1]);
            if (rb < 0) res = b_fail(*md, "vkResetFences", "fences", "b_error", rb, ra);
        }
        for (uint32_t i = 0; i < n; ++i) {
            Wrapped* w = checked(fences[i]);
            wr_store(w, sync::fence_on_reset(0));
            lag_clear(w);
        }
        return res;
    });
}

VKAPI_ATTR VkResult VKAPI_CALL hw_vkGetFenceStatus(VkDevice device, VkFence fence) {
    return guard_ret<VkResult>("vkGetFenceStatus", VK_ERROR_OUT_OF_HOST_MEMORY, [&]() -> VkResult {
        MDev* md = md_of_device(device);
        Wrapped* w = checked(fence);
        if (!md || !w) return VK_ERROR_UNKNOWN;
        if (md->lost()) return VK_ERROR_DEVICE_LOST;
        const uint64_t gw_begun = mem_host_sync_begin(md);  // Stage 2b P10
        VkResult ra = a_res(*md, "vkGetFenceStatus", md->tab[0]->GetFenceStatus(md->dev[0], handle_from<VkFence>(w->real[0])));
        if (ra != VK_SUCCESS) return ra;
        mem_host_sync_done(md, gw_begun);
        mem_gw_fences_done(md, &fence, 1, true);  // review F3
        dep::on_fences_done(*md, &fence, 1, true, false);  // Stage 2b P5: frames in flight (A finished it)
        if (!md->b_usable() || !(w->mask & kMaskB) || !sync::fence_waitable(wr_bits(w), 1)) {
            afr::results_fence_done(*md, w, false, afr::Trigger::Status);  // Stage 2b P4: B's bytes before the call returns
            return ra;
        }
        const BSanctioned bs;  // gated: in flight
        VkResult rb = dtab(md, 1)->GetFenceStatus(md->dev[1], handle_from<VkFence>(w->real[1]));
        if (rb == VK_SUCCESS) {
            if (const uint64_t s = lag_load(w)) {  // B caught up: that is a lag sample
                sync::counters().b_lag.record(mono_ns() - s);
                lag_clear(w);
            }
            const Wrapped* wc = w;
            mem_verify_complete(md, false, &wc, 1);  // both devices are done with this fence's work
            afr::results_fence_done(*md, w, true, afr::Trigger::Status);  // Stage 2b P4
            return ra;
        }
        if (rb == VK_NOT_READY) {
            // A is signalled, B is not: not signalled yet, until B follows or its lag budget runs out (D1).
            const uint64_t now = mono_ns();
            const uint64_t start = lag_arm(w, now);
            if (sync::lag_verdict(start, now, md->b_lag_ns) == sync::LagVerdict::Waiting) return VK_NOT_READY;
            stats().wait_timeouts.fetch_add(1, std::memory_order_relaxed);
            ObjName o("fence", handle_bits(fence));
            return b_fail(*md, "vkGetFenceStatus", o.s, "b_lag_timeout", VK_TIMEOUT, ra);
        }
        ObjName o("fence", handle_bits(fence));
        return b_fail(*md, "vkGetFenceStatus", o.s, "b_error", rb, ra);
    });
}

// Wait-all: A waits for all, then B for all the fences it takes part in. Wait-any: A waits for any; then B must finish
// that same fence (one that is done on A), within the lag budget.
VKAPI_ATTR VkResult VKAPI_CALL hw_vkWaitForFences(VkDevice device, uint32_t n, const VkFence* fences, VkBool32 wait_all, uint64_t timeout) {
    return guard_ret<VkResult>("vkWaitForFences", VK_ERROR_OUT_OF_HOST_MEMORY, [&]() -> VkResult {
        MDev* md = md_of_device(device);
        if (!md || (n && !fences)) return VK_ERROR_UNKNOWN;
        if (md->lost()) return VK_ERROR_DEVICE_LOST;
        const btrace::WaitMark wm("vkWaitForFences", n ? handle_bits(fences[0]) : 0);
        ArenaScope arena;
        const uint32_t cap = n ? n : 1;
        Arena& ar = thread_arena();
        VkFence* real_a = ar.alloc_array<VkFence>(cap);
        VkFence* real_b = ar.alloc_array<VkFence>(cap);
        VkFence* sel_b = ar.alloc_array<VkFence>(cap);
        Wrapped** ws = ar.alloc_array<Wrapped*>(cap);
        bool* a_done = ar.alloc_array<bool>(cap);
        bool* part = ar.alloc_array<bool>(cap);
        bool* cand = ar.alloc_array<bool>(cap);
        if (!real_a || !real_b || !sel_b || !ws || !a_done || !part || !cand) return VK_ERROR_OUT_OF_HOST_MEMORY;
        uint32_t k1 = 0;
        uint64_t hint = 0;
        const bool b_ok = md->b_usable();
        for (uint32_t i = 0; i < n; ++i) {
            Wrapped* w = checked(fences[i]);
            if (!w) {
                log_bad_magic("vkWaitForFences");
                count_drop(kCmd_vkWaitForFences, DropReason::BadMagic);
                return VK_ERROR_UNKNOWN;
            }
            ws[i] = w;
            real_a[i] = handle_from<VkFence>(w->real[0]);
            part[i] = b_ok && (w->mask & kMaskB) && sync::fence_waitable(wr_bits(w), 1);
            if (part[i]) {
                real_b[k1++] = handle_from<VkFence>(w->real[1]);
                const uint64_t s = lag_load(w);
                if (s && (hint == 0 || s < hint)) hint = s;
            }
        }
        uint32_t kb = 0;
        const VkFence* bsel = real_b;
        auto between = [&]() -> bool {
            // A is done: a fence armed on B since the call began (its submit was under way) takes part now.
            if (md->b_usable()) {
                k1 = 0;
                for (uint32_t i = 0; i < n; ++i) {
                    part[i] = (ws[i]->mask & kMaskB) && sync::fence_waitable(wr_bits(ws[i]), 1);
                    if (part[i]) real_b[k1++] = handle_from<VkFence>(ws[i]->real[1]);
                }
            }
            if (k1 == 0 || !md->b_usable()) return false;
            if (wait_all) {
                kb = k1;
                bsel = real_b;
                return true;
            }
            for (uint32_t i = 0; i < n; ++i) a_done[i] = md->tab[0]->GetFenceStatus(md->dev[0], real_a[i]) == VK_SUCCESS;
            if (sync::plan_wait_any_b(a_done, part, n, cand)) return false;
            kb = 0;
            for (uint32_t i = 0; i < n; ++i)
                if (cand[i]) sel_b[kb++] = handle_from<VkFence>(ws[i]->real[1]);
            bsel = sel_b;
            return true;
        };
        const uint64_t t_wait = md->dep ? mono_ns() : 0;
        const uint64_t gw_begun = mem_host_sync_begin(md);  // Stage 2b P10: GPU writes submitted before this wait
        sync::TwoPhase r = sync::two_phase_wait(
            mono_ns, timeout, md->b_lag_ns, hint, [&](uint64_t slice) { return sig::blocking(md->tab[0]->WaitForFences, md->dev[0], n, real_a, wait_all, slice); }, between,
            [&](uint64_t slice) {
                const BSanctioned bs;  // a B slice under way (between() gated it): in flight
                return sig::blocking(dtab(md, 1)->WaitForFences, md->dev[1], kb, bsel, wait_all, slice);
            });
        account(r);
        // Stage 2b P5: frames in flight; a wait that did not return at once (100 us) blocked (critique item 6).
        if (md->dep && r.end == sync::TwoPhaseEnd::Satisfied) dep::on_fences_done(*md, fences, n, wait_all, mono_ns() - t_wait > 100000);
        switch (r.end) {
            case sync::TwoPhaseEnd::Satisfied:
                if (wait_all || n == 1) mem_host_sync_done(md, gw_begun);
                mem_gw_fences_done(md, fences, n, wait_all || n == 1);  // review F3 (wait-any: the fences A reports signalled)
                if (r.b_used && wait_all) {
                    for (uint32_t i = 0; i < n; ++i) lag_clear(ws[i]);
                    mem_verify_complete(md, false, ws, n);  // A and B both finished these fences
                }
                // Stage 2b P4: every fence the wait proved done hands over B's readback bytes before the call returns.
                if (afr::results_on(*md))
                    for (uint32_t i = 0; i < n; ++i) {
                        bool b = part[i] && r.b_used;
                        if (!wait_all) {
                            if (md->tab[0]->GetFenceStatus(md->dev[0], real_a[i]) != VK_SUCCESS) continue;
                            if (b && md->b_usable()) {
                                const BSanctioned bs;  // gated: in flight
                                b = dtab(md, 1)->GetFenceStatus(md->dev[1], handle_from<VkFence>(ws[i]->real[1])) == VK_SUCCESS;
                            } else {
                                b = false;
                            }
                        }
                        afr::results_fence_done(*md, ws[i], b, afr::Trigger::Wait);
                    }
                return VK_SUCCESS;
            case sync::TwoPhaseEnd::AResult: return a_res(*md, "vkWaitForFences", r.result);
            case sync::TwoPhaseEnd::AppTimeoutInB:
                // The app's own timeout ran out while B was still behind: remember when the lag started, so that
                // an app polling with short timeouts is bounded too.
                for (uint32_t i = 0; i < n; ++i)
                    if (part[i] && (wait_all || cand[i])) lag_arm(ws[i], r.start_ns);
                return VK_TIMEOUT;
            case sync::TwoPhaseEnd::BLagExpired: {
                ObjName o("fences", n ? handle_bits(fences[0]) : 0);
                return b_fail(*md, "vkWaitForFences", o.s, "b_lag_timeout", VK_TIMEOUT, VK_SUCCESS);
            }
            case sync::TwoPhaseEnd::BError: {
                ObjName o("fences", n ? handle_bits(fences[0]) : 0);
                return b_fail(*md, "vkWaitForFences", o.s, "b_error", r.result, VK_SUCCESS);
            }
        }
        return VK_ERROR_UNKNOWN;
    });
}

// vkSetEvent: a host signal that can release GPU work reading upload memory written since the last submit, so the dirty shadows
// are flushed first (as for a submit). Then both devices, A first.
VKAPI_ATTR VkResult VKAPI_CALL hw_vkSetEvent(VkDevice device, VkEvent event) {
    return guard_ret<VkResult>("vkSetEvent", VK_ERROR_OUT_OF_HOST_MEMORY, [&]() -> VkResult {
        MDev* md = md_of_device(device);
        Wrapped* w = checked(event);
        if (!md || !w) {
            if (md && event) {
                log_bad_magic("vkSetEvent");
                count_drop(kCmd_vkSetEvent, DropReason::BadMagic);
            }
            return VK_ERROR_UNKNOWN;
        }
        if (md->lost()) return VK_ERROR_DEVICE_LOST;
        mem_pre_host_signal(md);
        VkResult res = VK_SUCCESS;
        for (uint32_t d = 0; d < 2; ++d) {
            if (d == 1 && !md->b_usable()) break;
            const BSanctioned bs(d == 1);  // gated: in flight
            if (!((w->mask >> d) & 1u)) {
                count_drop(kCmd_vkSetEvent, d == 0 ? DropReason::MissingOnA : DropReason::MissingOnB);
                if (d == 0) return VK_ERROR_UNKNOWN;
                continue;
            }
            if (!dtab(md, d)->SetEvent) {
                count_drop(kCmd_vkSetEvent, DropReason::NoEntryPoint);
                continue;
            }
            const VkResult r = dtab(md, d)->SetEvent(md->dev[d], handle_from<VkEvent>(w->real[d]));
            if (d == 0) {
                res = a_res(*md, "vkSetEvent", r);
                if (r < 0) return r;
            } else if (r < 0) {
                ObjName o("event", handle_bits(event));
                res = b_fail(*md, "vkSetEvent", o.s, "b_error", r, res);
            }
        }
        return res;
    });
}

// ---- semaphores -----------------------------------------------------------------------------------------------------------

VKAPI_ATTR VkResult VKAPI_CALL hw_vkCreateSemaphore(VkDevice device, const VkSemaphoreCreateInfo* ci, const VkAllocationCallbacks* alloc, VkSemaphore* out) {
    return guard_ret<VkResult>("vkCreateSemaphore", VK_ERROR_OUT_OF_HOST_MEMORY, [&]() -> VkResult {
        MDev* md = md_of_device(device);
        if (!md || !ci || !out) return VK_ERROR_UNKNOWN;
        ArenaScope arena;
        UnwrapCtx c[2] = {UnwrapCtx("vkCreateSemaphore", kCmd_vkCreateSemaphore), UnwrapCtx("vkCreateSemaphore", kCmd_vkCreateSemaphore)};
        const VkSemaphoreCreateInfo* a[2];
        for (uint32_t d = 0; d < 2; ++d) {
            a[d] = per_device_ci(ci, d, c[d]);
            if (!c[d].ok()) {
                count_drop(kCmd_vkCreateSemaphore, c[d].err_reason);
                return c[d].err;
            }
        }
        if (md->hetero) a[1] = without_export(a[1], VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO, c[1]);  // chaos exec (IV18): fd export is A's
        bool timeline = false;
        if (auto* t = find_chain_node(ci->pNext, VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO))
            timeline = reinterpret_cast<const VkSemaphoreTypeCreateInfo*>(t)->semaphoreType == VK_SEMAPHORE_TYPE_TIMELINE;
        Wrapped* w = nullptr;
        VkResult r = create_wrapped<VkSemaphore>(
            *md, c[0].in_mask, out, [&](uint32_t d, VkSemaphore* h) { return dtab(md, d)->CreateSemaphore(md->dev[d], a[d], alloc, h); },
            [&](uint32_t d, VkSemaphore h) { dtab(md, d)->DestroySemaphore(md->dev[d], h, alloc); }, &w);
        if (r >= 0 && w) {
            if (timeline) wflags_or(w, kFlagTimeline);
            wr_store(w, 0);
        }
        return r;
    });
}

VKAPI_ATTR void VKAPI_CALL hw_vkDestroySemaphore(VkDevice device, VkSemaphore sem, const VkAllocationCallbacks* alloc) {
    guard_void("vkDestroySemaphore", [&] {
        if (!sem) return;
        MDev* md = md_of_device(device);
        Wrapped* w = checked(sem);
        if (!w) {
            log_bad_magic("vkDestroySemaphore");
            return;
        }
        if (!md) return;
        if (md->afr) afr::drain_for_destroy(*md, "semaphore_destroy");  // the application's presents came first (AFR.md 12.1, drains)
        btrace::forget(w);
        value_lag_forget(w);  // its B lag timer, if any
        if (md->hetero) {  // chaos exec: its B signal record goes with it (3.6.7)
            std::lock_guard<std::mutex> lk(md->hetero->tl_mu);
            md->hetero->b_signalled.erase(w);
        }
        for (int d = 1; d >= 0; --d) {
            if (!((w->mask >> d) & 1)) continue;
            const VkSemaphore h = handle_from<VkSemaphore>(w->real[d]);
            if (d == 1 && b_defer(*md, deferred_destroy(md->tab[1]->DestroySemaphore, h, alloc))) continue;  // invariant 22
            md->tab[d]->DestroySemaphore(md->dev[d], h, alloc);
        }
        release_wrapped(w);
    });
}

namespace {
// Timeline wait on both devices (wait-all, or wait-any with VK_SEMAPHORE_WAIT_ANY_BIT): same two-phase rule as fences.
VkResult wait_semaphores(VkDevice device, const VkSemaphoreWaitInfo* info, uint64_t timeout, bool khr) {
    MDev* md = md_of_device(device);
    if (!md || !info || (info->semaphoreCount && (!info->pSemaphores || !info->pValues))) return VK_ERROR_UNKNOWN;
    if (md->lost()) return VK_ERROR_DEVICE_LOST;
    const char* name = khr ? "vkWaitSemaphoresKHR" : "vkWaitSemaphores";
    const uint32_t id = khr ? kCmd_vkWaitSemaphoresKHR : kCmd_vkWaitSemaphores;
    const btrace::WaitMark wm(name, info->semaphoreCount ? handle_bits(info->pSemaphores[0]) : 0);
    auto fn = [&](uint32_t d) { return khr ? dtab(md, d)->WaitSemaphoresKHR : dtab(md, d)->WaitSemaphores; };
    auto cfn = [&](uint32_t d) { return khr ? dtab(md, d)->GetSemaphoreCounterValueKHR : dtab(md, d)->GetSemaphoreCounterValue; };
    if (!fn(0)) return VK_ERROR_EXTENSION_NOT_PRESENT;
    const uint32_t n = info->semaphoreCount;
    const bool wait_all = (info->flags & VK_SEMAPHORE_WAIT_ANY_BIT) == 0;
    ArenaScope arena;
    Arena& ar = thread_arena();
    const uint32_t cap = n ? n : 1;
    VkSemaphore* sa = ar.alloc_array<VkSemaphore>(cap);
    VkSemaphore* sb = ar.alloc_array<VkSemaphore>(cap);
    VkSemaphore* ss = ar.alloc_array<VkSemaphore>(cap);
    uint64_t* vb = ar.alloc_array<uint64_t>(cap);
    uint64_t* vs = ar.alloc_array<uint64_t>(cap);
    uint32_t* bi = ar.alloc_array<uint32_t>(cap);
    bool* a_done = ar.alloc_array<bool>(cap);
    bool* part = ar.alloc_array<bool>(cap);
    bool* cand = ar.alloc_array<bool>(cap);
    if (!sa || !sb || !ss || !vb || !vs || !bi || !a_done || !part || !cand) return VK_ERROR_OUT_OF_HOST_MEMORY;
    uint32_t k1 = 0;
    bool b_ok = false;
    if (md->b_usable()) {
        const BSanctioned bs;  // gated: in flight
        b_ok = fn(1) && cfn(1);
    }
    for (uint32_t i = 0; i < n; ++i) {
        Wrapped* w = checked(info->pSemaphores[i]);
        if (!w) {
            log_bad_magic(name);
            count_drop(id, DropReason::BadMagic);
            return VK_ERROR_UNKNOWN;
        }
        sa[i] = handle_from<VkSemaphore>(w->real[0]);
        part[i] = b_ok && (w->mask & kMaskB);
        if (part[i]) {
            sb[k1] = handle_from<VkSemaphore>(w->real[1]);
            vb[k1] = info->pValues[i];
            bi[k1] = i;
            ++k1;
        }
    }
    VkSemaphoreWaitInfo wa{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, nullptr, info->flags, n, sa, info->pValues};
    VkSemaphoreWaitInfo wb{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, nullptr, info->flags, k1, sb, vb};
    auto between = [&]() -> bool {
        if (k1 == 0 || !md->b_usable()) return false;
        if (wait_all) return true;
        for (uint32_t i = 0; i < n; ++i) {
            uint64_t v = 0;
            a_done[i] = cfn(0)(md->dev[0], sa[i], &v) == VK_SUCCESS && v >= info->pValues[i];
        }
        if (sync::plan_wait_any_b(a_done, part, n, cand)) return false;
        uint32_t m = 0;
        for (uint32_t j = 0; j < k1; ++j)
            if (cand[bi[j]]) {
                ss[m] = sb[j];
                vs[m] = vb[j];
                ++m;
            }
        wb.semaphoreCount = m;
        wb.pSemaphores = ss;
        wb.pValues = vs;
        return true;
    };
    const uint64_t t_wait = md->dep || md->fend ? mono_ns() : 0;
    const uint64_t gw_begun = mem_host_sync_begin(md);  // Stage 2b P10: GPU writes submitted before this wait
    sync::TwoPhase r = sync::two_phase_wait(
        mono_ns, timeout, md->b_lag_ns, 0, [&](uint64_t slice) { return sig::blocking(fn(0), md->dev[0], &wa, slice); }, between,
        [&](uint64_t slice) {
            const BSanctioned bs;  // a B slice under way (between() gated it): in flight
            return sig::blocking(fn(1), md->dev[1], &wb, slice);
        });
    account(r);
    // Stage 2b P5: frames in flight and the frame-end detection's waiter.
    if ((md->dep || md->fend) && r.end == sync::TwoPhaseEnd::Satisfied) dep::on_semaphores_reached(*md, info, mono_ns() - t_wait > 100000);
    switch (r.end) {
        case sync::TwoPhaseEnd::Satisfied:
            if (wait_all || n == 1) mem_host_sync_done(md, gw_begun);
            if (md->mem && wait_all) mem_gw_timeline(md, info->pSemaphores, info->pValues, n);  // review F3
            else if (md->mem)  // wait-any: the values A's counters now show
                for (uint32_t i = 0; i < n; ++i) {
                    uint64_t va = 0;
                    if (cfn(0)(md->dev[0], sa[i], &va) == VK_SUCCESS) mem_gw_timeline(md, &info->pSemaphores[i], &va, 1);
                }
            // (no fences: a semaphore wait does not say what else is in flight, so only idle waits compare)
            if (afr::results_on(*md))  // Stage 2b P4: every timeline the wait proved reached hands over B's readback bytes
                for (uint32_t i = 0; i < n; ++i) {
                    bool b = part[i] && r.b_used;
                    if (!wait_all) {
                        uint64_t va = 0, vb = 0;
                        if (cfn(0)(md->dev[0], sa[i], &va) != VK_SUCCESS || va < info->pValues[i]) continue;
                        if (b && md->b_usable()) {
                            const BSanctioned bs;  // gated: in flight
                            b = cfn(1)(md->dev[1], handle_from<VkSemaphore>(as_wrapped(info->pSemaphores[i])->real[1]), &vb) == VK_SUCCESS && vb >= info->pValues[i];
                        } else {
                            b = false;
                        }
                    }
                    afr::results_timeline_done(*md, as_wrapped(info->pSemaphores[i]), info->pValues[i], b);
                }
            // P8's frame-start gate at its token site (WDB_AFR_LATENCY on, site auto or token): the wait is complete and its
            // bookkeeping done; only the return may be delayed. No layer lock is held here.
            if (md->afr) afr::gate_token(*md, info);
            return VK_SUCCESS;
        case sync::TwoPhaseEnd::AResult: return a_res(*md, name, r.result);
        case sync::TwoPhaseEnd::AppTimeoutInB: return VK_TIMEOUT;
        case sync::TwoPhaseEnd::BLagExpired:
        case sync::TwoPhaseEnd::BError: {
            ObjName o("semaphore", n ? handle_bits(info->pSemaphores[0]) : 0);
            const bool lag = r.end == sync::TwoPhaseEnd::BLagExpired;
            return b_fail(*md, name, o.s, lag ? "b_lag_timeout" : "b_error", lag ? VK_TIMEOUT : r.result, VK_SUCCESS);
        }
    }
    return VK_ERROR_UNKNOWN;
}

// Signals both devices (A first). A's failure is returned as is; B's goes through D1.
VkResult signal_semaphore(VkDevice device, const VkSemaphoreSignalInfo* info, bool khr) {
    MDev* md = md_of_device(device);
    if (!md || !info) return VK_ERROR_UNKNOWN;
    if (md->lost()) return VK_ERROR_DEVICE_LOST;
    const char* name = khr ? "vkSignalSemaphoreKHR" : "vkSignalSemaphore";
    const uint32_t id = khr ? kCmd_vkSignalSemaphoreKHR : kCmd_vkSignalSemaphore;
    mem_pre_host_signal(md);  // the signal can release GPU work that reads upload memory written since the last submit
    VkResult res = VK_SUCCESS;
    for (uint32_t d = 0; d < 2; ++d) {
        if (d == 1 && !md->b_usable()) break;
        ArenaScope arena;
        UnwrapCtx c(name, id);
        const VkSemaphoreSignalInfo* a = fix_ptr(info, d, c, fix_VkSemaphoreSignalInfo);
        if (!c.ok()) {
            count_drop(id, c.err_reason);
            return c.err;
        }
        if (c.missing) {
            count_drop(id, d ? DropReason::MissingOnB : DropReason::MissingOnA);
            if (d == 0) return VK_ERROR_UNKNOWN;
            continue;
        }
        const BSanctioned bs(d == 1);  // gated at the top of the loop: in flight
        const VkuDeviceDispatchTable* tb = dtab(md, d);
        auto fn = khr ? tb->SignalSemaphoreKHR : tb->SignalSemaphore;
        if (!fn) return d == 0 ? VK_ERROR_EXTENSION_NOT_PRESENT : res;
        VkResult r = fn(md->dev[d], a);
        if (btrace::on()) btrace::app_host_signal(*md, d, checked(info->semaphore), info->value, r);
        if (d == 0) {
            res = a_res(*md, name, r);
            if (r < 0) return r;
        } else if (r < 0) {
            ObjName o("semaphore", handle_bits(info->semaphore));
            res = b_fail(*md, name, o.s, "b_error", r, res);
        }
    }
    return res;
}

// min(A, B) while B is healthy, else A. A value that A has reached and B has not for longer than the lag budget is D1.
VkResult counter_value(VkDevice device, VkSemaphore sem, uint64_t* out, bool khr) {
    MDev* md = md_of_device(device);
    Wrapped* w = checked(sem);
    if (!md || !w || !out) return VK_ERROR_UNKNOWN;
    auto fn = [&](uint32_t d) { return khr ? dtab(md, d)->GetSemaphoreCounterValueKHR : dtab(md, d)->GetSemaphoreCounterValue; };
    const char* name = khr ? "vkGetSemaphoreCounterValueKHR" : "vkGetSemaphoreCounterValue";
    if (!fn(0)) return VK_ERROR_EXTENSION_NOT_PRESENT;
    if (md->lost()) return VK_ERROR_DEVICE_LOST;
    uint64_t va = 0, vb = 0;
    VkResult ra = a_res(*md, name, fn(0)(md->dev[0], handle_from<VkSemaphore>(w->real[0]), &va));
    if (ra != VK_SUCCESS) return ra;
    mem_gw_timeline(md, &sem, &va, 1);  // review F3: a timeline polled reached va on A
    bool use_b = false;
    std::optional<BSanctioned> bs;
    if (md->b_usable() && (w->mask & kMaskB)) {
        bs.emplace();  // gated: in flight
        use_b = fn(1) != nullptr;
    }
    if (use_b) {
        VkResult rb = fn(1)(md->dev[1], handle_from<VkSemaphore>(w->real[1]), &vb);
        if (rb < 0) {
            *out = va;
            ObjName o("semaphore", handle_bits(sem));
            return b_fail(*md, name, o.s, "b_error", rb, ra);
        }
        // The lag is per value (syncstate.h value_lag_poll): B is late only when a value A had reached is still not reached
        // on B after the budget.
        const ValuePoll p = value_lag(w, va, vb, md->b_lag_ns, md->lag_per_object);
        if (p.sample_ns) sync::counters().b_lag.record(p.sample_ns);
        if (btrace::on()) btrace::lag_poll(w, va, vb, p.start_ns);
        if (p.step == sync::ValueLagStep::Expired) {
            stats().wait_timeouts.fetch_add(1, std::memory_order_relaxed);
            value_lag_forget(w);
            *out = va;
            btrace::dump(*md, "b_lag_timeout", name, w, va, vb, true);  // WDB_B_TRACE: why B did not reach the value (once)
            ObjName o("semaphore", handle_bits(sem));
            return b_fail(*md, name, o.s, "b_lag_timeout", VK_TIMEOUT, ra);
        }
    }
    *out = sync::combine_counter(va, vb, use_b);
    dep::on_counter_value(*md, sem, *out);  // Stage 2b P5: frames in flight (not a blocking wait)
    afr::results_timeline_done(*md, w, *out, use_b);  // Stage 2b P4: the value the application now knows is reached
    return VK_SUCCESS;
}
}  // namespace

VKAPI_ATTR VkResult VKAPI_CALL hw_vkWaitSemaphores(VkDevice d, const VkSemaphoreWaitInfo* i, uint64_t t) {
    return guard_ret<VkResult>("vkWaitSemaphores", VK_ERROR_OUT_OF_HOST_MEMORY, [&] { return wait_semaphores(d, i, t, false); });
}
VKAPI_ATTR VkResult VKAPI_CALL hw_vkWaitSemaphoresKHR(VkDevice d, const VkSemaphoreWaitInfo* i, uint64_t t) {
    return guard_ret<VkResult>("vkWaitSemaphoresKHR", VK_ERROR_OUT_OF_HOST_MEMORY, [&] { return wait_semaphores(d, i, t, true); });
}
VKAPI_ATTR VkResult VKAPI_CALL hw_vkSignalSemaphore(VkDevice d, const VkSemaphoreSignalInfo* i) {
    return guard_ret<VkResult>("vkSignalSemaphore", VK_ERROR_OUT_OF_HOST_MEMORY, [&] { return signal_semaphore(d, i, false); });
}
VKAPI_ATTR VkResult VKAPI_CALL hw_vkSignalSemaphoreKHR(VkDevice d, const VkSemaphoreSignalInfo* i) {
    return guard_ret<VkResult>("vkSignalSemaphoreKHR", VK_ERROR_OUT_OF_HOST_MEMORY, [&] { return signal_semaphore(d, i, true); });
}
VKAPI_ATTR VkResult VKAPI_CALL hw_vkGetSemaphoreCounterValue(VkDevice d, VkSemaphore s, uint64_t* v) {
    return guard_ret<VkResult>("vkGetSemaphoreCounterValue", VK_ERROR_OUT_OF_HOST_MEMORY, [&] { return counter_value(d, s, v, false); });
}
VKAPI_ATTR VkResult VKAPI_CALL hw_vkGetSemaphoreCounterValueKHR(VkDevice d, VkSemaphore s, uint64_t* v) {
    return guard_ret<VkResult>("vkGetSemaphoreCounterValueKHR", VK_ERROR_OUT_OF_HOST_MEMORY, [&] { return counter_value(d, s, v, true); });
}

// ---- queue submit ---------------------------------------------------------------------------------------------------------

namespace {

bool is_timeline(const Wrapped* w) { return (wflags(w) & kFlagTimeline) != 0; }

// A binary semaphore handed to device d in a submit's wait list: elide it where it is not pending (B never
// sees the acquire signal), and record the consumption.
enum class Take : uint8_t { Use, Skip, Bad };
Take take_wait(Wrapped* w, uint32_t d, uint32_t* elided) {
    if (!w) return Take::Bad;
    if (!((w->mask >> d) & 1)) return Take::Skip;
    if (is_timeline(w)) return Take::Use;
    if (d == 1 && sync::plan_binary_wait(wr_bits(w), 1) == sync::WaitPlan::Elide) {
        ++*elided;
        return Take::Skip;
    }
    wr_and_not(w, bit(d));  // the pending bit of d is consumed (atomic: other bits belong to the other device)
    return Take::Use;
}
Take take_signal(Wrapped* w, uint32_t d) {
    if (!w) return Take::Bad;
    if (!((w->mask >> d) & 1)) return Take::Skip;
    if (!is_timeline(w)) wr_or(w, bit(d));
    return Take::Use;
}

// One application command buffer as device d executed it in a submit (Stage 2b P3): reported to afr::on_cb_routed once the
// device's vkQueueSubmit* returned >= 0 (critique 5: never for work a driver rejected or a B half that was not sent).
struct Routed {
    const CbState* st;
    afr::Variant v;
};

struct BuildStats {
    uint32_t cbs_dropped = 0;  // B: not recorded there (or record-only); MIRROR_STATS b_cmdbufs_dropped
    uint32_t elided = 0;
    uint32_t cbs_sent = 0;
    // AFR, owner routes only (AFR_STATS)
    uint32_t afr_exec = 0;          // put into this device's batches in full
    uint32_t afr_skipped = 0;       // not in full (left out, or its xfer variant instead)
    uint32_t cbs_both = 0;          // A's pass: render work both devices run (kCbBoth)
    uint32_t cbs_b_incomplete = 0;  // A's pass: render work of a B-owned frame B does not run faithfully (afr_logic.h frame_split)
    // Ruling 60 (AFR_BUFW), device A's half only: submitted, render work, render work on both devices with a buffer-write reason,
    // ... with no other reason, and per buffer-write reason.
    uint32_t cbs_sub = 0, cbs_render = 0, bufw_both = 0, bufw_only = 0, bufw_why[4] = {0, 0, 0, 0};
    uint32_t afr_xfer = 0;          // Stage 2b P3: xfer variants put into this device's batches
    uint32_t xfer_partial = 0;      // ... of them partial
    uint32_t xfer_full = 0;         // the non-owner ran the full recording because its variant was bad
    uint32_t xfer_lost = 0;         // the non-owner needed its variant and ran nothing
    Routed* routed = nullptr;       // arena, one per application command buffer (owner routes only)
    uint32_t nrouted = 0, cap = 0;
    const uint8_t* force = nullptr;  // Stage 2b P4: per application command buffer (batch order), kCbBoth from submit-time reasons
    uint32_t fi = 0;                 // ... the next index (cb_for)
};

// Device d's command buffer for a submitted application command buffer under `route` (docs/AFR.md 5.2, Stage 2b P3), or null:
// left out of d's batch. Route::Mirror is mirror mode: A runs every command buffer, B the ones it recorded (not record-only).
// b_half: this submit has a B half (B usable, the queue has a B queue); always true when d == 1, and without it B runs
// nothing, so under an owner route A must take the frame's render work. Under an owner route the device that does not run a
// frame's render work gets the command buffer's xfer variant instead of nothing (afr_logic.h cb_variant).
VkCommandBuffer cb_for(const MDev& md, afr::Route route, bool b_half, uint32_t d, VkCommandBuffer a, BuildStats* bs) {
    const uint32_t fi = bs->fi++;
    if (d == 0 && route == afr::Route::Mirror) return a;  // no lookup: what mirror mode has always done
    const auto* st = static_cast<const CbEntry*>(cb_state(a));  // null (unknown): no flags, not on B, no variant
    const bool b_ok = b_half && md.b_executes() && st && st->b_active && st->cb[1];
    const bool d_exec = d == 0 || (b_half && md.b_executes());
    // Stage 2b P4: a submit-time reason (afr_results.cpp results_plan) makes it run on both devices, the same on both halves.
    const uint8_t f = st ? static_cast<uint8_t>(st->afr | (bs->force ? bs->force[fi] : 0)) : 0;
    const uint8_t xs = st ? st->xs[d] : afr::kXOff;
    const afr::CbRoute rt = afr::route_cb(route, d, f, b_ok, d_exec, xs);
    if (route != afr::Route::Mirror) {
        ++(rt.v == afr::Variant::Full ? bs->afr_exec : bs->afr_skipped);
        if (rt.v == afr::Variant::Xfer) {
            ++bs->afr_xfer;
            if (xs == afr::kXPartial) ++bs->xfer_partial;
        }
        bs->cbs_both += rt.both;
        if (d == 0) {
            ++bs->cbs_sub;
            if (f & afr::kCbRender) ++bs->cbs_render;
            const uint32_t why = st ? st->afr_why : 0;
            if (rt.both && (why & afr::kWhyBufMask)) {
                ++bs->bufw_both;
                const bool forced = bs->force && bs->force[fi];
                if (!forced && (why & afr::kWhyForcingMask & ~afr::kWhyBufMask) == 0) ++bs->bufw_only;
                const uint32_t bits[4] = {afr::kWhyBufStorage, afr::kWhyBufUnreflected, afr::kWhyBufBda, afr::kWhyBufXfer};
                for (uint32_t k = 0; k < 4; ++k) bs->bufw_why[k] += (why & bits[k]) ? 1u : 0u;
            }
        }
        bs->cbs_b_incomplete += rt.split;  // kCbBoth included: B's half of it is partial
        bs->xfer_full += rt.xfer_full;
        bs->xfer_lost += rt.xfer_lost;
        if (st && rt.v != afr::Variant::None && bs->nrouted < bs->cap) bs->routed[bs->nrouted++] = Routed{st, rt.v};
    }
    if (d == 0) return rt.v == afr::Variant::Full ? a : rt.v == afr::Variant::Xfer ? st->xcb[0] : VK_NULL_HANDLE;
    if (rt.v == afr::Variant::None) {
        if (!b_ok) ++bs->cbs_dropped;  // B could not have run it; one the route gave to A is not a drop
        return VK_NULL_HANDLE;
    }
    ++bs->cbs_sent;  // an xfer variant counts: such a B batch is not sync-only
    return rt.v == afr::Variant::Full ? st->cb[1] : st->xcb[1];
}

// F6: the devices that run an application command buffer (its full recording or its xfer variant), as cb_for decides it, for the
// layouts afr::dsync follows per device. i: its index in batch order (P4's force flags).
struct DsyncRuns {
    const MDev* md;
    afr::Route route;
    bool b_half;
    const uint8_t* force;
};
uint8_t dsync_runs(const void* ctx, VkCommandBuffer a, uint32_t i) {
    const DsyncRuns& x = *static_cast<const DsyncRuns*>(ctx);
    const auto* st = static_cast<const CbEntry*>(cb_state(a));
    const bool b_exec = x.b_half && x.md->b_executes();
    const bool b_ok = b_exec && st && st->b_active && st->cb[1];
    const uint8_t f = st ? static_cast<uint8_t>(st->afr | (x.force ? x.force[i] : 0)) : 0;
    uint8_t m = 0;
    for (uint32_t d = 0; d < 2; ++d)
        if (afr::cb_variant(x.route, d, f, b_ok, d == 0 || b_exec, st ? st->xs[d] : afr::kXOff) != afr::Variant::None)
            m |= d ? afr::dsync::kRunsB : afr::dsync::kRunsA;
    return m;
}

// Application command buffers in a submit (the size of BuildStats::routed).
uint32_t count_cbs(int kind, uint32_t n, const void* subs) {
    uint32_t t = 0;
    for (uint32_t i = 0; i < n; ++i)
        t += kind == 0 ? static_cast<const VkSubmitInfo*>(subs)[i].commandBufferCount : static_cast<const VkSubmitInfo2*>(subs)[i].commandBufferInfoCount;
    return t;
}

// A B-owned frame has render work B does not run faithfully (docs/AFR.md 5.2): the frame is split across the devices, and
// the handover would present B's proxy without A's part. AFR stops now (kIncompleteFramesLimit is 1): begin_present then
// sees it off and A presents its own image, one bad frame (A11), and the later frames are mirror.
void note_b_incomplete(MDev& md, uint32_t n) {
    afr::AfrDev* a = md.afr;
    if (!a) return;
    a->incomplete_run.fetch_add(n, std::memory_order_relaxed);
    afr::turn_off(md, afr::OffReason::BIncomplete);
}

// VkSubmitInfo[] for device d. Command buffers per `route` (A: the application's, B: B's; none on B when record-only).
// Timeline value arrays are rebuilt to follow the filtered semaphore lists, and the pNext chain is rebuilt for B.
VkResult build_submit1(MDev& md, afr::Route route, bool b_half, uint32_t d, uint32_t n, const VkSubmitInfo* in, VkSubmitInfo** out, BuildStats* bs, UnwrapCtx& c) {
    VkSubmitInfo* o = c.alloc<VkSubmitInfo>(n ? n : 1);
    if (!o) return VK_ERROR_OUT_OF_HOST_MEMORY;
    for (uint32_t i = 0; i < n; ++i) {
        const VkSubmitInfo& s = in[i];
        o[i] = s;
        const auto* tl = reinterpret_cast<const VkTimelineSemaphoreSubmitInfo*>(find_chain_node(s.pNext, VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO));
        auto* ws = c.alloc<VkSemaphore>(s.waitSemaphoreCount ? s.waitSemaphoreCount : 1);
        auto* wm = c.alloc<VkPipelineStageFlags>(s.waitSemaphoreCount ? s.waitSemaphoreCount : 1);
        auto* wv = c.alloc<uint64_t>(s.waitSemaphoreCount ? s.waitSemaphoreCount : 1);
        auto* ss = c.alloc<VkSemaphore>(s.signalSemaphoreCount ? s.signalSemaphoreCount : 1);
        auto* sv = c.alloc<uint64_t>(s.signalSemaphoreCount ? s.signalSemaphoreCount : 1);
        auto* cb = c.alloc<VkCommandBuffer>(s.commandBufferCount ? s.commandBufferCount : 1);
        if (!c.ok()) return c.err;
        uint32_t nw = 0, ns = 0, nc = 0;
        for (uint32_t k = 0; k < s.waitSemaphoreCount; ++k) {
            Wrapped* w = checked(s.pWaitSemaphores[k]);
            Take t = take_wait(w, d, &bs->elided);
            if (t == Take::Bad) {
                c.set_bad();
                return c.err;
            }
            if (t == Take::Skip) continue;
            ws[nw] = handle_from<VkSemaphore>(w->real[d]);
            wm[nw] = s.pWaitDstStageMask ? s.pWaitDstStageMask[k] : 0;
            wv[nw] = tl && tl->pWaitSemaphoreValues && k < tl->waitSemaphoreValueCount ? tl->pWaitSemaphoreValues[k] : 0;
            ++nw;
        }
        for (uint32_t k = 0; k < s.signalSemaphoreCount; ++k) {
            Wrapped* w = checked(s.pSignalSemaphores[k]);
            Take t = take_signal(w, d);
            if (t == Take::Bad) {
                c.set_bad();
                return c.err;
            }
            if (t == Take::Skip) continue;
            ss[ns] = handle_from<VkSemaphore>(w->real[d]);
            sv[ns] = tl && tl->pSignalSemaphoreValues && k < tl->signalSemaphoreValueCount ? tl->pSignalSemaphoreValues[k] : 0;
            ++ns;
        }
        for (uint32_t k = 0; k < s.commandBufferCount; ++k)
            if (VkCommandBuffer x = cb_for(md, route, b_half, d, s.pCommandBuffers[k], bs)) cb[nc++] = x;
        o[i].waitSemaphoreCount = nw;
        o[i].pWaitSemaphores = nw ? ws : nullptr;
        o[i].pWaitDstStageMask = nw ? wm : nullptr;
        o[i].signalSemaphoreCount = ns;
        o[i].pSignalSemaphores = ns ? ss : nullptr;
        o[i].commandBufferCount = nc;
        o[i].pCommandBuffers = nc ? cb : nullptr;
        // pNext: A keeps the application's chain (timeline counts still match: semaphores are never filtered on A, only
        // command buffers); B gets a rebuilt one.
        if (d == 1) {
            VkBaseOutStructure* first = nullptr;
            VkBaseOutStructure* last = nullptr;
            for (auto* nd = static_cast<const VkBaseInStructure*>(s.pNext); nd; nd = nd->pNext) {
                VkBaseOutStructure* cp = nullptr;
                if (nd->sType == VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO) {
                    auto* t = c.alloc<VkTimelineSemaphoreSubmitInfo>(1);
                    if (!t) return c.err;
                    *t = *tl;
                    t->waitSemaphoreValueCount = nw;
                    t->pWaitSemaphoreValues = nw ? wv : nullptr;
                    t->signalSemaphoreValueCount = ns;
                    t->pSignalSemaphoreValues = ns ? sv : nullptr;
                    cp = reinterpret_cast<VkBaseOutStructure*>(t);
                } else if (nd->sType == VK_STRUCTURE_TYPE_PROTECTED_SUBMIT_INFO) {
                    cp = copy_chain_node(nd, c);
                } else {
                    const StypeInfo* si = find_stype(static_cast<uint32_t>(nd->sType));
                    if (!pnext_stripped(static_cast<uint32_t>(nd->sType), si ? si->name : nullptr, "vkQueueSubmit")) return VK_ERROR_FEATURE_NOT_PRESENT;
                    continue;
                }
                if (!cp) return c.ok() ? VK_ERROR_UNKNOWN : c.err;
                cp->pNext = nullptr;
                if (last) last->pNext = cp;
                else first = cp;
                last = cp;
            }
            o[i].pNext = first;
        }
    }
    *out = o;
    return VK_SUCCESS;
}

VkResult build_submit2(MDev& md, afr::Route route, bool b_half, uint32_t d, uint32_t n, const VkSubmitInfo2* in, VkSubmitInfo2** out, BuildStats* bs, UnwrapCtx& c) {
    VkSubmitInfo2* o = c.alloc<VkSubmitInfo2>(n ? n : 1);
    if (!o) return VK_ERROR_OUT_OF_HOST_MEMORY;
    for (uint32_t i = 0; i < n; ++i) {
        const VkSubmitInfo2& s = in[i];
        o[i] = s;
        auto* ws = c.alloc<VkSemaphoreSubmitInfo>(s.waitSemaphoreInfoCount ? s.waitSemaphoreInfoCount : 1);
        auto* ss = c.alloc<VkSemaphoreSubmitInfo>(s.signalSemaphoreInfoCount ? s.signalSemaphoreInfoCount : 1);
        auto* cb = c.alloc<VkCommandBufferSubmitInfo>(s.commandBufferInfoCount ? s.commandBufferInfoCount : 1);
        if (!c.ok()) return c.err;
        uint32_t nw = 0, ns = 0, nc = 0;
        for (uint32_t k = 0; k < s.waitSemaphoreInfoCount; ++k) {
            Wrapped* w = checked(s.pWaitSemaphoreInfos[k].semaphore);
            Take t = take_wait(w, d, &bs->elided);
            if (t == Take::Bad) {
                c.set_bad();
                return c.err;
            }
            if (t == Take::Skip) continue;
            ws[nw] = s.pWaitSemaphoreInfos[k];
            ws[nw].semaphore = handle_from<VkSemaphore>(w->real[d]);
            ++nw;
        }
        for (uint32_t k = 0; k < s.signalSemaphoreInfoCount; ++k) {
            Wrapped* w = checked(s.pSignalSemaphoreInfos[k].semaphore);
            Take t = take_signal(w, d);
            if (t == Take::Bad) {
                c.set_bad();
                return c.err;
            }
            if (t == Take::Skip) continue;
            ss[ns] = s.pSignalSemaphoreInfos[k];
            ss[ns].semaphore = handle_from<VkSemaphore>(w->real[d]);
            ++ns;
        }
        for (uint32_t k = 0; k < s.commandBufferInfoCount; ++k) {
            if (VkCommandBuffer x = cb_for(md, route, b_half, d, s.pCommandBufferInfos[k].commandBuffer, bs)) {
                cb[nc] = s.pCommandBufferInfos[k];
                cb[nc].commandBuffer = x;
                ++nc;
            }
        }
        o[i].waitSemaphoreInfoCount = nw;
        o[i].pWaitSemaphoreInfos = nw ? ws : nullptr;
        o[i].signalSemaphoreInfoCount = ns;
        o[i].pSignalSemaphoreInfos = ns ? ss : nullptr;
        o[i].commandBufferInfoCount = nc;
        o[i].pCommandBufferInfos = nc ? cb : nullptr;
        if (d == 1 && s.pNext) {  // B: chain nodes of the app are not carried (counted; fails under WDB_MIRROR_STRICT)
            for (auto* nd = static_cast<const VkBaseInStructure*>(s.pNext); nd; nd = nd->pNext) {
                const StypeInfo* si = find_stype(static_cast<uint32_t>(nd->sType));
                if (!pnext_stripped(static_cast<uint32_t>(nd->sType), si ? si->name : nullptr, "vkQueueSubmit2")) return VK_ERROR_FEATURE_NOT_PRESENT;
            }
            o[i].pNext = nullptr;
        }
    }
    *out = o;
    return VK_SUCCESS;
}

// WDB_TEST_B_STALL: puts `cb` in front of the first batch of the built B submit (the arrays are the arena's, rewritten in place).
void prepend_cb(const MDev&, int kind, uint32_t n, void* built, VkCommandBuffer cb, UnwrapCtx& c) {
    if (n == 0) return;
    if (kind == 0) {
        VkSubmitInfo& b0 = static_cast<VkSubmitInfo*>(built)[0];
        auto* cbs = c.alloc<VkCommandBuffer>(b0.commandBufferCount + 1);
        if (!cbs) return;
        cbs[0] = cb;
        for (uint32_t i = 0; i < b0.commandBufferCount; ++i) cbs[i + 1] = b0.pCommandBuffers[i];
        b0.pCommandBuffers = cbs;
        ++b0.commandBufferCount;
    } else {
        VkSubmitInfo2& b0 = static_cast<VkSubmitInfo2*>(built)[0];
        auto* cbs = c.alloc<VkCommandBufferSubmitInfo>(b0.commandBufferInfoCount + 1);
        if (!cbs) return;
        cbs[0] = VkCommandBufferSubmitInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, nullptr, cb, 0};
        for (uint32_t i = 0; i < b0.commandBufferInfoCount; ++i) cbs[i + 1] = b0.pCommandBufferInfos[i];
        b0.pCommandBufferInfos = cbs;
        ++b0.commandBufferInfoCount;
    }
}

// kind: 0 = vkQueueSubmit, 1 = vkQueueSubmit2, 2 = vkQueueSubmit2KHR.
// ---- chaos exec (docs/CHAOS_EXEC.md 3.6.7): timeline waits on a B queue that two A queues share ----------------------------------
// The submit's timeline waits and signals per batch (application handles, wrapped).
struct TlOps {
    std::vector<hetero::TimelineOp> ops;
    std::vector<hetero::BatchOps> batches;
};
void timeline_ops(int kind, uint32_t n, const void* subs, TlOps* out) {
    std::vector<std::pair<size_t, size_t>> waits(n), sigs(n);  // [begin, end) into ops, per batch
    auto add = [&](VkSemaphore s, uint64_t v) {
        const Wrapped* w = checked(s);
        if (w && is_timeline(w)) out->ops.push_back({reinterpret_cast<uint64_t>(w), v});
    };
    for (uint32_t i = 0; i < n; ++i) {
        if (kind == 0) {
            const VkSubmitInfo& si = static_cast<const VkSubmitInfo*>(subs)[i];
            const auto* tl = reinterpret_cast<const VkTimelineSemaphoreSubmitInfo*>(find_chain_node(si.pNext, VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO));
            waits[i].first = out->ops.size();
            for (uint32_t k = 0; k < si.waitSemaphoreCount && tl && tl->pWaitSemaphoreValues && k < tl->waitSemaphoreValueCount; ++k)
                add(si.pWaitSemaphores[k], tl->pWaitSemaphoreValues[k]);
            waits[i].second = sigs[i].first = out->ops.size();
            for (uint32_t k = 0; k < si.signalSemaphoreCount && tl && tl->pSignalSemaphoreValues && k < tl->signalSemaphoreValueCount; ++k)
                add(si.pSignalSemaphores[k], tl->pSignalSemaphoreValues[k]);
            sigs[i].second = out->ops.size();
        } else {
            const VkSubmitInfo2& si = static_cast<const VkSubmitInfo2*>(subs)[i];
            waits[i].first = out->ops.size();
            for (uint32_t k = 0; k < si.waitSemaphoreInfoCount; ++k) add(si.pWaitSemaphoreInfos[k].semaphore, si.pWaitSemaphoreInfos[k].value);
            waits[i].second = sigs[i].first = out->ops.size();
            for (uint32_t k = 0; k < si.signalSemaphoreInfoCount; ++k) add(si.pSignalSemaphoreInfos[k].semaphore, si.pSignalSemaphoreInfos[k].value);
            sigs[i].second = out->ops.size();
        }
    }
    for (uint32_t i = 0; i < n; ++i)
        out->batches.push_back({out->ops.data() + waits[i].first, static_cast<uint32_t>(waits[i].second - waits[i].first), out->ops.data() + sigs[i].first,
                                static_cast<uint32_t>(sigs[i].second - sigs[i].first)});
}
// What B is known to reach on a timeline semaphore: its counter now, and every signal value already submitted to B.
uint64_t b_known(MDev& md, uint64_t key) {
    const Wrapped* w = reinterpret_cast<const Wrapped*>(key);
    uint64_t v = 0;
    {
        std::lock_guard<std::mutex> lk(md.hetero->tl_mu);
        auto it = md.hetero->b_signalled.find(w);
        if (it != md.hetero->b_signalled.end()) v = it->second;
    }
    if ((w->mask & kMaskB) && dtab(&md, 1)->GetSemaphoreCounterValue) {
        uint64_t c = 0;
        if (dtab(&md, 1)->GetSemaphoreCounterValue(md.dev[1], handle_from<VkSemaphore>(w->real[1]), &c) == VK_SUCCESS) v = std::max(v, c);
    }
    return v;
}
void note_b_signals(MDev& md, const TlOps& t) {
    std::lock_guard<std::mutex> lk(md.hetero->tl_mu);
    for (const hetero::BatchOps& b : t.batches)
        for (uint32_t k = 0; k < b.n_signals; ++k) {
            uint64_t& v = md.hetero->b_signalled[reinterpret_cast<const void*>(b.signals[k].sem)];
            v = std::max(v, b.signals[k].value);
        }
}

VkResult submit_impl(VkQueue queue, uint32_t n, const void* subs, VkFence fence, int kind) {
    static const char* const kNames[3] = {"vkQueueSubmit", "vkQueueSubmit2", "vkQueueSubmit2KHR"};
    static const uint32_t kIds[3] = {kCmd_vkQueueSubmit, kCmd_vkQueueSubmit2, kCmd_vkQueueSubmit2KHR};
    MDev* md = md_of_queue(queue);
    QueueEntry qe;
    if (!md || !find_queue(*md, queue, &qe)) {
        count_drop(kIds[kind], DropReason::NoState);
        return VK_ERROR_UNKNOWN;
    }
    dep::CallClock dep_clk(*md, false);  // Stage 2b P5: the layer's own time in this call (submit_us, submit_b_us)
    const uint64_t t_call = btrace::on() ? mono_ns() : 0;  // WDB_B_TRACE: pre_us of the records
    bool b_sent = false;
    mem_pre_submit(md, queue);  // before any real submission (WP5: dirty host memory goes to A and B first)
    if (md->lost()) return VK_ERROR_DEVICE_LOST;
    Wrapped* fw = fence ? checked(fence) : nullptr;
    if (fence && !fw) {
        log_bad_magic(kNames[kind]);
        count_drop(kIds[kind], DropReason::BadMagic);
        return VK_ERROR_UNKNOWN;
    }
    ArenaScope arena;
    note_arena();
    VkResult res = VK_SUCCESS;
    reap_consumes(*md);
    // AFR (docs/AFR.md 5.2): one route for the whole submit, both halves. Mirror without AFR state: today's batches (F1).
    afr::Route route = afr::route_now(*md);
    // Ruling 57: a second queue waits for an overlapped copy in flight; before any queue lock and after the route (review F2): a
    // submit that sees the owner a present set (acquire) also sees that present's job (taken before, under job_mu). A wait may
    // span another present: the route is read again after it, and the rule applied again to the jobs in flight then.
    const uint64_t t_xq = md->dsync_lines ? mono_ns() : 0;  // ruling 68 package L (WDB_AFR_REPORT=1 only)
    for (int i = 0; md->afr && i < 4; ++i) {
        const uint8_t full = route == afr::Route::Mirror ? 3u : route == afr::Route::OwnerB ? 2u : 1u;
        if (!afr::dsync::before_submit(*md, queue, qe.b, full, kind, n, subs, i)) break;  // ruling 67: a held copy-in may land first
        route = afr::route_now(*md);
    }
    if (md->afr)  // ruling 68.10: a same-card pair copy in flight on another queue of a device this submit runs on
        afr::dsync::pairs_before_submit(*md, queue, qe.b, route == afr::Route::Mirror ? 3u : route == afr::Route::OwnerB ? 2u : 1u);
    if (t_xq) afr::dsync::skel_submit(*md, queue, kind, n, subs, mono_ns() - t_xq);  // ruling 68 package L: the game-session lines
    if (route != afr::Route::Mirror) {
        afr::note_kick(*md);  // the pacer's t_kick (D7); nothing under Mirror (F1)
    }
    // chaos exec (VII2): an A queue whose family maps to no B family cannot mirror its work: B degrades before its half
    if (md->hetero && !qe.b && md->b_usable()) {
        ObjName o("queue", handle_bits(queue));
        (void)b_failed(*md, kNames[kind], VK_ERROR_FEATURE_NOT_PRESENT, VK_SUCCESS, "chaos_queue_unmapped", o.s);
    }
    bool b_half = md->b_usable() && qe.b;
    std::unique_lock<wdb::UTimedMutex> bq;  // B's queue, held for the B half (invariant 9)
    // Under an owner route A's half leaves out what B's half runs, so B's half must go out once A's has. B's queue is held
    // from before A's half is built: a B declared failed meanwhile still gets this submit, in flight (the idle probe takes
    // the same mutex, so it queues behind it, invariant 22). Mirror keeps today's order and checks (F1).
    const bool hold_b = route != afr::Route::Mirror && b_half;
    // Lock order aq -> bq (P1 section 4): when B's queue is held from the start, A's queue mutex is taken first and kept for
    // A's half only. Otherwise a thread waiting here for aq (the present thread inside A's present) would hold B's stripe.
    AqGuard aq_first(hold_b ? qe : QueueEntry{});
    if (hold_b) {
        b_half = bq_lock(*md, qe.b, &bq) && md->b_usable();  // A takes the whole frame when B already went
    }
    // chaos exec (3.6.7, check.defects d): a wait on a B queue two A queues share that only a later submit could satisfy. Under an
    // owner route it is checked here, with B's queue held and before A's half is built: refused, B degrades and A's half is the
    // whole frame, as when B already went. Never after A's half went out without B's command buffers (their work would be lost).
    auto shared_wait_refused = [&](TlOps* tl, VkResult* r) {
        timeline_ops(kind, n, subs, tl);
        uint64_t sem = 0;
        if (hetero::submit_waits_unsafe(qe.b_shared, tl->batches.data(), static_cast<uint32_t>(tl->batches.size()),
                                        [&](uint64_t k) { return b_known(*md, k); }, &sem) < 0)
            return false;
        ObjName o("semaphore", sem);
        *r = b_failed(*md, kNames[kind], VK_ERROR_FEATURE_NOT_PRESENT, *r, "chaos_shared_queue_wait", o.s);
        return true;
    };
    TlOps tl_owner;  // the owner route's timeline ops, reused for B's signal record below
    if (md->hetero && b_half && hetero::shared_wait_check_at(hold_b) == hetero::SharedWaitCheck::BeforeA && shared_wait_refused(&tl_owner, &res))
        b_half = false;
    if (route != afr::Route::Mirror && !md->b_usable()) afr::turn_off(*md, afr::OffReason::BDegraded);  // before frame_split names it
    // Stage 2b P4: one results plan for both halves, after B's queue mutex (plan order = B queue order) and before A's half is
    // built; then A's GPU reads of earlier B-only readback writes are made safe. Every way out below commits or drops it.
    afr::ResPlan rplan;
    if (md->afr && md->afr->res) {
        afr::results_plan(*md, route, hold_b ? b_half : (md->b_usable() && qe.b), qe, queue, kind, n, subs, fw, &rplan);
        if (rplan.oom) {  // nothing was submitted: the application sees the error and may retry (no half ran, no record exists)
            afr::results_note_oom(*md);
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }
        afr::results_gpu_read_sync(*md, &rplan);
    }
    // Stage 2b P5: the recon applies the logs in submit order (observe only). After P4's plan, so that under results tracking its
    // cb_both / both_* are P4's own decision (AFR_STATS cbs_both, AFR_RESULTS both_*). Tracker::mu is a leaf: no queue mutex is
    // ever taken under it.
    dep::on_submit(*md, kind, n, subs, fence, rplan.active ? rplan.both : nullptr, reinterpret_cast<const void*>(queue));
    {  // Stage 2b P6: the layouts the batch leaves tracked images in, per device (no queue mutex under it)
        const DsyncRuns runs{md, route, hold_b ? b_half : (md->b_usable() && qe.b), rplan.active ? rplan.force : nullptr};
        afr::dsync::on_submit(*md, kind, n, subs, dsync_runs, &runs);
    }
    // Stage 2b P10 (ruling 27): what A's transfers read from CPU-written cached memory reaches B's mapping before B's half, after
    // P4 brought A's copy of earlier B-only readback bytes up to date (a GPU read of those must not get A's stale bytes on B).
    if (hold_b ? b_half : (md->b_usable() && qe.b)) mem_cached_src_submit(*md, kind, n, subs);
    // Review F3: what this submit may write in shadowed upload memory, before A's half goes out (a completion point on another thread
    // may follow it at once).
    const uint64_t gw_token = mem_gw_submit(*md, queue, kind, n, subs, fence);
    for (uint32_t d = 0; d < 2; ++d) {
        if (d == 1 && hold_b && !b_half) break;
        if (d == 1 && !hold_b) {
            if (!md->b_usable() || !qe.b) break;
            if (!bq_lock(*md, qe.b, &bq)) break;
            if (!md->b_usable()) break;  // declared failed meanwhile: the idle probe may be behind us (invariant 22)
        }
        const BSanctioned b_inflight(d == 1);  // gated under B's queue mutex: in flight
        TlOps tl;
        if (d == 1 && md->hetero) {
            // chaos exec (3.6.7): on a B queue two A queues share, a wait only a later submit to that same queue could satisfy
            // would block it for good: B degrades and the batch goes to A only. Mirror: checked in batch order before B's half;
            // an owner route checked it before A's half (above).
            if (hetero::shared_wait_check_at(hold_b) == hetero::SharedWaitCheck::BeforeA) tl = std::move(tl_owner);
            else if (shared_wait_refused(&tl, &res)) break;
        }
        UnwrapCtx c(kNames[kind], kIds[kind]);
        BuildStats bs;
        bs.force = rplan.force;
        if (route != afr::Route::Mirror) {  // Stage 2b P3: what each device executed, for afr::on_cb_routed after the submit
            bs.cap = count_cbs(kind, n, subs);
            bs.routed = bs.cap ? thread_arena().alloc_array<Routed>(bs.cap) : nullptr;
            if (!bs.routed) bs.cap = 0;  // out of arena memory: the hook misses this submit, the submit itself goes on
        }
        VkResult br;
        const void* built = nullptr;
        if (kind == 0) {
            VkSubmitInfo* o = nullptr;
            br = build_submit1(*md, route, b_half, d, n, static_cast<const VkSubmitInfo*>(subs), &o, &bs, c);
            built = o;
        } else {
            VkSubmitInfo2* o = nullptr;
            br = build_submit2(*md, route, b_half, d, n, static_cast<const VkSubmitInfo2*>(subs), &o, &bs, c);
            built = o;
        }
        if (br != VK_SUCCESS) {
            count_drop(kIds[kind], c.err_reason);
            if (d == 0) mem_gw_submit_failed(*md, queue, gw_token);
            afr::results_finish(*md, &rplan, d == 0);
            return d == 0 ? br : b_fail(*md, kNames[kind], "submit", "b_error", br, res);
        }
        if (d == 1 && n > 0) {
            if (VkCommandBuffer sc = stall_claim(*md, qe)) prepend_cb(*md, kind, n, const_cast<void*>(built), sc, c);
        }
        VkFence f = VK_NULL_HANDLE;
        // Under an owner route B's half is sure to follow A's (hold_b): the fence takes part on B from before A's half goes out, so
        // a waiter that sees A's half done never skips B's (whose B-only work and readback writes are the frame's). Mirror keeps
        // today's order (F1).
        const bool arm_b_early = d == 0 && hold_b && b_half && fw && (fw->mask & kMaskB);
        if (fw && ((fw->mask >> d) & 1)) {
            f = handle_from<VkFence>(fw->real[d]);
            uint16_t armed = sync::fence_on_submit(wr_bits(fw), d);
            if (arm_b_early) armed = sync::fence_on_submit(armed, 1);
            wr_store(fw, armed);
            if (d == 0) mem_note_fence_submit(md, fw);
        }
        VkQueue q = d ? qe.b : queue;
        VkResult r;
        {
            // A: the queue's layer mutex (afr: the present thread uses it too, P1 L1). B: watched (P1 section 9).
            const AqGuard aq(d == 0 && !hold_b ? qe : QueueEntry{});
            const afr::BWatch watch(*md, d == 1);
            const uint64_t t_drv = dep_clk.on() ? mono_ns() : 0;
            if (kind == 0) r = dtab(md, d)->QueueSubmit(q, n, static_cast<const VkSubmitInfo*>(built), f);
            else if (kind == 1) r = dtab(md, d)->QueueSubmit2(q, n, static_cast<const VkSubmitInfo2*>(built), f);
            else r = dtab(md, d)->QueueSubmit2KHR(q, n, static_cast<const VkSubmitInfo2*>(built), f);
            if (dep_clk.on()) dep_clk.driver(d, mono_ns() - t_drv);
        }
        if (d == 1) afr::results_b_submitted(*md, &rplan, q, r);  // the layer fence and the commit, still under B's queue mutex
        if (d == 1) b_sent = true;
        if (t_call)
            btrace::app_submit(*md, d, queue, q, kind, n, subs, static_cast<uint8_t>(route), bs.cbs_sent, count_cbs(kind, n, subs), r, true, nullptr,
                               mono_ns() - t_call);
        Stats& st = stats();
        if (route != afr::Route::Mirror) {
            afr::Stats& as = afr::stats();
            (d == 0 ? as.a_cbs_exec : as.b_cbs_exec).fetch_add(bs.afr_exec, std::memory_order_relaxed);
            (d == 0 ? as.a_cbs_skipped : as.b_cbs_skipped).fetch_add(bs.afr_skipped, std::memory_order_relaxed);
            if (bs.cbs_both) as.cbs_both.fetch_add(bs.cbs_both, std::memory_order_relaxed);
            if (d == 0) {  // ruling 60 (AFR_BUFW)
                as.cbs_submitted.fetch_add(bs.cbs_sub, std::memory_order_relaxed);
                as.cbs_render.fetch_add(bs.cbs_render, std::memory_order_relaxed);
                if (bs.bufw_both) {
                    as.bufw_both.fetch_add(bs.bufw_both, std::memory_order_relaxed);
                    as.bufw_only.fetch_add(bs.bufw_only, std::memory_order_relaxed);
                    as.bufw_storage.fetch_add(bs.bufw_why[0], std::memory_order_relaxed);
                    as.bufw_unreflected.fetch_add(bs.bufw_why[1], std::memory_order_relaxed);
                    as.bufw_bda.fetch_add(bs.bufw_why[2], std::memory_order_relaxed);
                    as.bufw_xfer.fetch_add(bs.bufw_why[3], std::memory_order_relaxed);
                }
            }
            if (bs.cbs_b_incomplete) {
                as.cbs_b_incomplete.fetch_add(bs.cbs_b_incomplete, std::memory_order_relaxed);
                note_b_incomplete(*md, bs.cbs_b_incomplete);
            }
            if (bs.afr_xfer) (d == 0 ? as.a_cbs_xfer : as.b_cbs_xfer).fetch_add(bs.afr_xfer, std::memory_order_relaxed);
            if (bs.xfer_partial) as.cbs_xfer_partial.fetch_add(bs.xfer_partial, std::memory_order_relaxed);
            if (bs.xfer_full) as.cbs_xfer_full.fetch_add(bs.xfer_full, std::memory_order_relaxed);
            if (bs.xfer_lost) {  // this device's layouts / uploads now differ from the owner's: no later frame may depend on them
                as.cbs_xfer_lost.fetch_add(bs.xfer_lost, std::memory_order_relaxed);
                afr::turn_off(*md, afr::OffReason::XferLost);
            }
            if (r >= 0)
                for (uint32_t i = 0; i < bs.nrouted; ++i) afr::on_cb_routed(*md, route, d, bs.routed[i].st, bs.routed[i].v);
        }
        if (d == 0) {
            aq_first.release();  // A's half went out
            st.a_submits.fetch_add(1, std::memory_order_relaxed);
            res = a_res(*md, kNames[kind], r);
            if (r < 0) {
                if (arm_b_early) wr_store(fw, sync::clear(wr_bits(fw), 1));  // B's half does not follow a failed A half
                mem_gw_submit_failed(*md, queue, gw_token);
                afr::results_finish(*md, &rplan, true);
                return r;
            }
            if (route == afr::Route::OwnerB && bs.afr_skipped) afr::note_a_skipped(*md);  // ruling 28: A's image lacks this frame
            if (route != afr::Route::Mirror) afr::note_submit_thread(*md, queue);       // P8's site probe (opt-in only)
        } else {
            st.b_submits.fetch_add(1, std::memory_order_relaxed);
            if (md->hetero && r >= 0) note_b_signals(*md, tl);  // chaos exec: what B is now known to reach (3.6.7)
            if (bs.cbs_sent == 0) st.b_submits_sync_only.fetch_add(1, std::memory_order_relaxed);
            st.b_cmdbufs_dropped.fetch_add(bs.cbs_dropped, std::memory_order_relaxed);
            st.b_waits_elided.fetch_add(bs.elided, std::memory_order_relaxed);
            if (r < 0) {
                ObjName o("queue", handle_bits(qe.b));
                res = b_fail(*md, kNames[kind], o.s, "b_error", r, res);
            }
        }
    }
    if (t_call && !b_sent && qe.b)  // WDB_B_TRACE: B's half of this submit was not sent (B out of use, refused, lock timeout)
        btrace::app_submit(*md, 1, queue, qe.b, kind, n, subs, static_cast<uint8_t>(route), 0, count_cbs(kind, n, subs), VK_SUCCESS, false,
                           !md->b_usable() ? "b_out_of_use" : "refused", mono_ns() - t_call);
    // Review F10 / F7: the frame's render queue, noted once the submit went out (a present after this call is behind it).
    if (route != afr::Route::Mirror && res >= 0) afr::td::on_submit(*md, queue, route == afr::Route::OwnerB ? 1 : 0, kind, n, subs);
    afr::results_finish(*md, &rplan, false);  // the B half was not sent: its record is lost (no-op after a commit)
    stats_tick(md, false);
    return res;
}

}  // namespace

VKAPI_ATTR VkResult VKAPI_CALL hw_vkQueueSubmit(VkQueue q, uint32_t n, const VkSubmitInfo* s, VkFence f) {
    return guard_ret<VkResult>("vkQueueSubmit", VK_ERROR_OUT_OF_HOST_MEMORY, [&] { return submit_impl(q, n, s, f, 0); });
}
VKAPI_ATTR VkResult VKAPI_CALL hw_vkQueueSubmit2(VkQueue q, uint32_t n, const VkSubmitInfo2* s, VkFence f) {
    return guard_ret<VkResult>("vkQueueSubmit2", VK_ERROR_OUT_OF_HOST_MEMORY, [&] { return submit_impl(q, n, s, f, 1); });
}
VKAPI_ATTR VkResult VKAPI_CALL hw_vkQueueSubmit2KHR(VkQueue q, uint32_t n, const VkSubmitInfo2* s, VkFence f) {
    return guard_ret<VkResult>("vkQueueSubmit2KHR", VK_ERROR_OUT_OF_HOST_MEMORY, [&] { return submit_impl(q, n, s, f, 2); });
}

// ---- vkQueueBindSparse (ruling 61, sparse.h) --------------------------------------------------------------------------------
// Every bind is carried out on both devices, each with its own memory: A first, on the application's queue; then B on B's queue of
// that queue, under B's queue mutex, with B's halves of the application's semaphores (binary ones per the pending bits, as for a
// submit) and B's half of the fence. AFR classifies it "both" whatever the frame's route: it never goes to the owner only.
//
// Ordering on B: the application must order its later work that uses the bound pages after the bind with a semaphore (implicit
// submission order does not cover sparse binding against command buffers; vkd3d-proton waits on its queue's submission timeline,
// which the bind signals). B gets exactly A's semaphore graph, so a B command buffer that samples or copies into those pages waits
// on B for B's bind; the cost is the same semaphore on B, nothing more. A binary wait whose signal B never saw (work that ran on A
// only, such as an acquire) is elided on B as in a submit: the bind then runs on B without it, which is earlier than on A, never
// later. A bind of a resource or memory B lacks, or of memory whose pages both devices map (the dmabuf / hostptr rungs), cannot be
// mirrored: B degrades (A unaffected). A
// record-only B (it executes nothing) gets the semaphores and the fence with no binds. A B out of use gets nothing.
namespace {
// The semaphores of one VkBindSparseInfo for device d (arena), with the timeline values rebuilt for d's lists (B only; A keeps the
// application's chain, whose semaphore lists are never filtered on A).
VkResult build_bind_sems(const VkBindSparseInfo& s, uint32_t d, VkBindSparseInfo* o, uint32_t* elided, UnwrapCtx& c) {
    const auto* tl = reinterpret_cast<const VkTimelineSemaphoreSubmitInfo*>(find_chain_node(s.pNext, VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO));
    auto* ws = c.alloc<VkSemaphore>(s.waitSemaphoreCount ? s.waitSemaphoreCount : 1);
    auto* wv = c.alloc<uint64_t>(s.waitSemaphoreCount ? s.waitSemaphoreCount : 1);
    auto* ss = c.alloc<VkSemaphore>(s.signalSemaphoreCount ? s.signalSemaphoreCount : 1);
    auto* sv = c.alloc<uint64_t>(s.signalSemaphoreCount ? s.signalSemaphoreCount : 1);
    if (!c.ok()) return c.err;
    uint32_t nw = 0, ns = 0;
    for (uint32_t k = 0; k < s.waitSemaphoreCount; ++k) {
        Wrapped* w = checked(s.pWaitSemaphores[k]);
        const Take t = take_wait(w, d, elided);
        if (t == Take::Bad) {
            c.set_bad();
            return c.err;
        }
        if (t == Take::Skip) continue;
        ws[nw] = handle_from<VkSemaphore>(w->real[d]);
        wv[nw] = tl && tl->pWaitSemaphoreValues && k < tl->waitSemaphoreValueCount ? tl->pWaitSemaphoreValues[k] : 0;
        ++nw;
    }
    for (uint32_t k = 0; k < s.signalSemaphoreCount; ++k) {
        Wrapped* w = checked(s.pSignalSemaphores[k]);
        const Take t = take_signal(w, d);
        if (t == Take::Bad) {
            c.set_bad();
            return c.err;
        }
        if (t == Take::Skip) continue;
        ss[ns] = handle_from<VkSemaphore>(w->real[d]);
        sv[ns] = tl && tl->pSignalSemaphoreValues && k < tl->signalSemaphoreValueCount ? tl->pSignalSemaphoreValues[k] : 0;
        ++ns;
    }
    o->waitSemaphoreCount = nw;
    o->pWaitSemaphores = nw ? ws : nullptr;
    o->signalSemaphoreCount = ns;
    o->pSignalSemaphores = ns ? ss : nullptr;
    if (d == 0) return VK_SUCCESS;  // A: the application's chain
    // B: the timeline values follow the filtered lists; every other node is stripped (VkDeviceGroupBindSparseInfo and
    // VkFrameBoundaryEXT are hidden in mirror mode, so the application cannot have chained them legitimately).
    VkBaseOutStructure* first = nullptr;
    for (auto* nd = static_cast<const VkBaseInStructure*>(s.pNext); nd; nd = nd->pNext) {
        if (nd->sType == VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO) {
            auto* t = c.alloc<VkTimelineSemaphoreSubmitInfo>(1);
            if (!t) return c.err;
            *t = *tl;
            t->pNext = nullptr;
            t->waitSemaphoreValueCount = nw;
            t->pWaitSemaphoreValues = nw ? wv : nullptr;
            t->signalSemaphoreValueCount = ns;
            t->pSignalSemaphoreValues = ns ? sv : nullptr;
            first = reinterpret_cast<VkBaseOutStructure*>(t);
            continue;
        }
        const StypeInfo* si = find_stype(static_cast<uint32_t>(nd->sType));
        if (!pnext_stripped(static_cast<uint32_t>(nd->sType), si ? si->name : nullptr, "vkQueueBindSparse")) return VK_ERROR_FEATURE_NOT_PRESENT;
    }
    o->pNext = first;
    return VK_SUCCESS;
}

VkResult bind_sparse_impl(VkQueue queue, uint32_t n, const VkBindSparseInfo* infos, VkFence fence) {
    constexpr const char* kName = "vkQueueBindSparse";
    MDev* md = md_of_queue(queue);
    QueueEntry qe;
    if (!md || !find_queue(*md, queue, &qe)) {
        count_drop(kCmd_vkQueueBindSparse, DropReason::NoState);
        return VK_ERROR_UNKNOWN;
    }
    if (!md->inst || !md->inst->sparse_shown) {  // hidden (WDB_SPARSE=hide, a pair that differs): no sparse resource can exist
        count_drop(kCmd_vkQueueBindSparse, DropReason::Unsupported);
        return VK_ERROR_FEATURE_NOT_PRESENT;
    }
    if (md->lost()) return VK_ERROR_DEVICE_LOST;
    if (md->afr) guard_void("dsync::on_bind_sparse", [&] { afr::dsync::on_bind_sparse(*md, n, infos); });  // ruling 67 review R6
    if (n && !infos) return VK_ERROR_UNKNOWN;
    Wrapped* fw = fence ? checked(fence) : nullptr;
    if (fence && !fw) {
        log_bad_magic(kName);
        count_drop(kCmd_vkQueueBindSparse, DropReason::BadMagic);
        return VK_ERROR_UNKNOWN;
    }
    sparse::Counters& sc = sparse::counters();
    uint64_t nbinds = 0;
    for (uint32_t i = 0; i < n; ++i) nbinds += sparse::count_binds(infos[i]);
    sc.calls.fetch_add(1, std::memory_order_relaxed);
    sc.binds.fetch_add(nbinds, std::memory_order_relaxed);
    ArenaScope arena;
    note_arena();
    reap_consumes(*md);
    VkResult res = VK_SUCCESS;
    uint64_t gw_token = 0;
    std::unique_lock<wdb::UTimedMutex> bq;
    for (uint32_t d = 0; d < 2; ++d) {
        if (d == 1) {
            if (!md->b_usable() || !qe.b) {
                sc.skip_b_out_of_use.fetch_add(nbinds, std::memory_order_relaxed);
                break;
            }
            if (!bq_lock(*md, qe.b, &bq) || !md->b_usable()) {
                sc.skip_b_out_of_use.fetch_add(nbinds, std::memory_order_relaxed);
                break;
            }
        }
        if (d == 1) {  // B's family of this queue must do sparse binding (a mismatched pair could map it to one that cannot)
            const uint32_t bf = b_family_of(*md, qe.family);
            if (bf < 16 && md->b_qflags[bf] != 0 && !(md->b_qflags[bf] & VK_QUEUE_SPARSE_BINDING_BIT)) {  // 0: not known
                sc.refused_no_sparse_queue.fetch_add(1, std::memory_order_relaxed);
                ObjName on("queue", handle_bits(qe.b));
                res = b_fail(*md, kName, on.s, "sparse_queue_family", VK_ERROR_FEATURE_NOT_PRESENT, res);
                break;
            }
        }
        const BSanctioned b_inflight(d == 1);  // gated under B's queue mutex: in flight
        UnwrapCtx c(kName, kCmd_vkQueueBindSparse);
        // record-only B: its semaphores and fence only. WDB_TEST_SPARSE_B_SKIP=1 (the benches' negative control): the same on a B that
        // executes, so B's frames sample pages it never bound.
        const bool no_binds = d == 1 && (!md->b_executes() || md->inst->sparse_test_skip_b);
        auto* o = c.alloc<VkBindSparseInfo>(n ? n : 1);
        if (!o) {
            count_drop(kCmd_vkQueueBindSparse, DropReason::OutOfMemory);
            return d == 0 ? VK_ERROR_OUT_OF_HOST_MEMORY : b_fail(*md, kName, "bind", "b_error", VK_ERROR_OUT_OF_HOST_MEMORY, res);
        }
        uint64_t copied = 0, unbinds = 0;
        const char* refuse = nullptr;
        // The binds first (a refusal leaves the semaphores' pending bits untouched), then the semaphores.
        for (uint32_t i = 0; i < n && !refuse; ++i) {
            o[i] = infos[i];
            const sparse::BindCopy bc = sparse::copy_binds(infos[i], d, no_binds, c);
            if (bc.oom) {
                count_drop(kCmd_vkQueueBindSparse, DropReason::OutOfMemory);
                return d == 0 ? VK_ERROR_OUT_OF_HOST_MEMORY : b_fail(*md, kName, "bind", "b_error", VK_ERROR_OUT_OF_HOST_MEMORY, res);
            }
            if (d == 0 && bc.missing) {
                log_bad_magic(kName);
                count_drop(kCmd_vkQueueBindSparse, DropReason::MissingOnA);
                return VK_ERROR_UNKNOWN;
            }
            if (bc.refuse) {
                refuse = bc.refuse;
                break;
            }
            o[i].bufferBindCount = bc.buffer_count;
            o[i].pBufferBinds = bc.buffers;
            o[i].imageOpaqueBindCount = bc.opaque_count;
            o[i].pImageOpaqueBinds = bc.opaques;
            o[i].imageBindCount = bc.image_count;
            o[i].pImageBinds = bc.images;
            copied += bc.nbinds;
            unbinds += bc.nunbinds;
        }
        if (refuse) {  // d == 1: B cannot carry these binds out with its own memory
            (std::strcmp(refuse, "sparse_shared_memory") == 0 ? sc.refused_shared_memory : sc.missing_on_b).fetch_add(1, std::memory_order_relaxed);
            count_drop(kCmd_vkQueueBindSparse, DropReason::MissingOnB);
            ObjName on("queue", handle_bits(qe.b));
            res = b_fail(*md, kName, on.s, refuse, VK_ERROR_FEATURE_NOT_PRESENT, res);
            break;
        }
        uint32_t elided = 0;
        for (uint32_t i = 0; i < n; ++i) {
            const VkResult br = build_bind_sems(infos[i], d, &o[i], &elided, c);
            if (br != VK_SUCCESS) {
                count_drop(kCmd_vkQueueBindSparse, c.ok() ? DropReason::PnextStrict : c.err_reason);
                return d == 0 ? br : b_fail(*md, kName, "bind", "b_error", br, res);
            }
        }
        VkFence f = VK_NULL_HANDLE;
        if (fw && ((fw->mask >> d) & 1)) {
            f = handle_from<VkFence>(fw->real[d]);
            wr_store(fw, sync::fence_on_submit(wr_bits(fw), d));
            if (d == 0) mem_note_fence_submit(md, fw);
        }
        // Review F3 against ruling 61: the call's fence and semaphores in the GPU-write tracker (a queue of its own), so a completion
        // learned through the bind reaches the submits it waited for, and a binary signal it consumes is not taken for another.
        if (d == 0) gw_token = mem_gw_bind_sparse(*md, queue, n, infos, fence);
        VkResult r;
        {
            const AqGuard aq(d == 0 ? qe : QueueEntry{});  // afr: the present thread uses A's queue too (P1 L1)
            const afr::BWatch watch(*md, d == 1);
            r = dtab(md, d)->QueueBindSparse ? dtab(md, d)->QueueBindSparse(d ? qe.b : queue, n, o, f) : VK_ERROR_FEATURE_NOT_PRESENT;
        }
        if (btrace::on()) btrace::app_bind_sparse(*md, d, queue, d ? qe.b : queue, n, infos, r);
        Stats& st = stats();
        if (d == 0) {
            res = a_res(*md, kName, r);
            if (r < 0) {
                sc.a_failures.fetch_add(1, std::memory_order_relaxed);
                mem_gw_bind_failed(*md, gw_token);
                return r;
            }
            sc.binds_a.fetch_add(copied, std::memory_order_relaxed);
        } else {
            st.b_submits.fetch_add(1, std::memory_order_relaxed);
            st.b_waits_elided.fetch_add(elided, std::memory_order_relaxed);
            if (r < 0) {
                sc.b_failures.fetch_add(1, std::memory_order_relaxed);
                ObjName on("queue", handle_bits(qe.b));
                res = b_fail(*md, kName, on.s, "b_error", r, res);
            } else if (no_binds) {
                sc.skip_record_only.fetch_add(nbinds, std::memory_order_relaxed);
            } else {
                sc.binds_b.fetch_add(copied, std::memory_order_relaxed);
                sc.unbinds_b.fetch_add(unbinds, std::memory_order_relaxed);
            }
        }
    }
    stats_tick(md, false);
    return res;
}
}  // namespace

VKAPI_ATTR VkResult VKAPI_CALL hw_vkQueueBindSparse(VkQueue q, uint32_t n, const VkBindSparseInfo* s, VkFence f) {
    return guard_ret<VkResult>("vkQueueBindSparse", VK_ERROR_OUT_OF_HOST_MEMORY, [&] { return bind_sparse_impl(q, n, s, f); });
}

// A as the app expects (native blocking wait), then B under the lag budget: B gets WDB_B_LAG_MS after A went idle.
namespace {
VkResult idle_b_after_a(MDev& md, const char* what, const char* object, const VkQueue* qs, uint32_t n, VkResult ra) {
    const uint64_t t0 = mono_ns();
    VkResult rb = b_idle(md, qs, n, md.b_lag_ns);
    if (rb == VK_SUCCESS) {
        sync::counters().b_lag.record(mono_ns() - t0);
        mem_verify_complete(&md, true);  // both devices are idle
        return ra;
    }
    if (rb == VK_TIMEOUT) stats().wait_timeouts.fetch_add(1, std::memory_order_relaxed);
    return b_fail(md, what, object, rb == VK_TIMEOUT ? "b_lag_timeout" : "b_error", rb, ra);
}
}  // namespace

VKAPI_ATTR VkResult VKAPI_CALL hw_vkQueueWaitIdle(VkQueue queue) {
    return guard_ret<VkResult>("vkQueueWaitIdle", VK_ERROR_OUT_OF_HOST_MEMORY, [&]() -> VkResult {
        MDev* md = md_of_queue(queue);
        QueueEntry qe;
        if (!md || !find_queue(*md, queue, &qe)) return VK_ERROR_UNKNOWN;
        if (md->lost()) return VK_ERROR_DEVICE_LOST;
        if (md->afr) {
            afr::drain_queue(*md, queue, "queue_wait_idle");  // the deferred presents on it first (P1 section 1.5)
            afr::dsync::drain(*md);                            // ruling 57: overlapped copies resolved (bounded)
            afr::pace_reset(*md, afr::pace::Reset::Soft);     // the application waited: no frame was in flight (P7)
        }
        VkResult ra;
        const uint64_t gw_begun = mem_host_sync_begin(md);  // Stage 2b P10
        {
            const AqGuard aq(qe);
            ra = a_res(*md, "vkQueueWaitIdle", sig::blocking(md->tab[0]->QueueWaitIdle, queue));
        }
        if (ra == VK_SUCCESS) mem_host_sync_done(md, gw_begun);
        if (ra == VK_SUCCESS) mem_gw_queue_idle(md, queue);  // review F3
        if (ra != VK_SUCCESS || !md->b_usable() || !qe.b) return ra;
        reap_consumes(*md);
        ObjName o("queue", handle_bits(qe.b));
        const VkResult r = idle_b_after_a(*md, "vkQueueWaitIdle", o.s, &qe.b, 1, ra);
        if (r == VK_SUCCESS && md->b_usable()) afr::results_queue_idle(*md, queue, qe.b);  // Stage 2b P4
        return r;
    });
}

VKAPI_ATTR VkResult VKAPI_CALL hw_vkDeviceWaitIdle(VkDevice device) {
    return guard_ret<VkResult>("vkDeviceWaitIdle", VK_ERROR_OUT_OF_HOST_MEMORY, [&]() -> VkResult {
        MDev* md = md_of_device(device);
        if (!md) return VK_ERROR_UNKNOWN;
        if (md->lost()) return VK_ERROR_DEVICE_LOST;
        if (md->afr) {
            afr::drain_all(*md, "device_wait_idle");
            afr::dsync::drain(*md);  // ruling 57: overlapped copies resolved (bounded)
            afr::pace_reset(*md, afr::pace::Reset::Soft);
        }
        VkResult ra;
        const uint64_t gw_begun = mem_host_sync_begin(md);  // Stage 2b P10
        {
            const AqGuardAll aq(*md);  // A's vkDeviceWaitIdle externally synchronises every queue of the device (P1 O7)
            ra = a_res(*md, "vkDeviceWaitIdle", sig::blocking(md->tab[0]->DeviceWaitIdle, md->dev[0]));
        }
        if (ra == VK_SUCCESS) mem_host_sync_done(md, gw_begun);
        if (ra == VK_SUCCESS) mem_gw_device_idle(md);  // review F3
        if (ra != VK_SUCCESS || !md->b_usable()) return ra;
        reap_consumes(*md);
        std::vector<VkQueue> qs = b_queues(*md);
        const VkResult r = idle_b_after_a(*md, "vkDeviceWaitIdle", "device", qs.data(), static_cast<uint32_t>(qs.size()), ra);
        if (r == VK_SUCCESS && md->b_usable()) afr::results_device_idle(*md);  // Stage 2b P4
        return r;
    });
}

// ---- swapchain (A only) -----------------------------------------------------------------------------------------------------
// The presentable images exist on A only (wrapped with mask A): B renders into its own copies once WP5 mirrors them.
// The HUD (docs/HUD.md) is called with A's real handles through A's next-layer table: its objects never become wrapped
// handles and never reach B.

namespace {
hud::Ctx hud_ctx(MDev& md) { return hud::Ctx{md.data, md.tab[0], md.dev[0], md.phys_a}; }
}  // namespace

// For the AFR handover (afr_present.cpp).
bool b_queue_lock(MDev& md, VkQueue qb, std::unique_lock<wdb::UTimedMutex>* lk) { return bq_lock(md, qb, lk); }
VkResult fail_b(MDev& md, const char* what, const char* object, const char* reason, VkResult r, VkResult a_result) {
    return b_fail(md, what, object, reason, r, a_result);
}
VkResult note_a_result(MDev& md, const char* what, VkResult r) { return a_res(md, what, r); }
VkCommandBuffer test_stall_handover(MDev& md, const QueueEntry& qe) { return stall_claim(md, qe, kStallHandover); }

void wrapped_swapchain_free(Wrapped* w) {
    auto* e = static_cast<SwapchainExt*>(w->ext);
    if (!e) return;
    if (e->afr) afr::swapchain_free(w);
    for (VkImage img : e->images) release_wrapped(as_wrapped(img));
    delete e;
    w->ext = nullptr;
}

VKAPI_ATTR VkResult VKAPI_CALL hw_vkCreateSwapchainKHR(VkDevice device, const VkSwapchainCreateInfoKHR* ci, const VkAllocationCallbacks* alloc, VkSwapchainKHR* out) {
    guard_void("sig::check", [] { sig::check("swapchain"); });  // ruling 47: re-wrap a SIGQUIT handler installed since
    return guard_ret<VkResult>("vkCreateSwapchainKHR", VK_ERROR_OUT_OF_HOST_MEMORY, [&]() -> VkResult {
        MDev* md = md_of_device(device);
        if (!md || !ci || !out) return VK_ERROR_UNKNOWN;
        ArenaScope arena;
        UnwrapCtx c("vkCreateSwapchainKHR", kCmd_vkCreateSwapchainKHR);
        VkSwapchainCreateInfoKHR* a = const_cast<VkSwapchainCreateInfoKHR*>(fix_ptr(ci, 0, c, fix_VkSwapchainCreateInfoKHR));
        if (a) a->pNext = walk_pnext(ci->pNext, 0, c);
        if (!c.ok()) {
            count_drop(kCmd_vkCreateSwapchainKHR, c.err_reason);
            return c.err;
        }
        // WDB_VSYNC (ruling 55): the present mode first, so that AFR, the screen timing and the HUD see the mode used.
        const vsync::Plan vplan = a ? vsync::edit_create(*md, a, ci, c) : vsync::Plan{};
        if (!c.ok()) {
            count_drop(kCmd_vkCreateSwapchainKHR, c.err_reason);
            return c.err;
        }
        // AFR: the records of the swapchain being replaced are presented first (P1 section 1.5).
        if (md->afr && ci->oldSwapchain) {
            afr::drain_swapchain(*md, checked(ci->oldSwapchain), "recreate");
            afr::pace_reset(*md, afr::pace::Reset::Hard);  // a new swapchain: the cadence starts again (P7)
        }
        // TRANSFER_DST for the handover and the depth's minImageCount, before the HUD's edit
        if (a && md->afr && md->afr->on()) afr::edit_swapchain_ci(*md, a);
        const hud::ScPlan plan = md->data && md->data->hud ? hud::edit_swapchain_ci(hud_ctx(*md), a) : hud::ScPlan{};
        Wrapped* w = nullptr;
        VkResult r = create_wrapped<VkSwapchainKHR>(
            *md, kMaskA, out, [&](uint32_t, VkSwapchainKHR* h) { return md->tab[0]->CreateSwapchainKHR(md->dev[0], a, alloc, h); },
            [&](uint32_t, VkSwapchainKHR h) { md->tab[0]->DestroySwapchainKHR(md->dev[0], h, alloc); }, &w);
        if (r >= 0 && w) {
            w->ext = new (std::nothrow) SwapchainExt{};
            if (!w->ext) {
                md->tab[0]->DestroySwapchainKHR(md->dev[0], handle_from<VkSwapchainKHR>(w->real[0]), alloc);
                release_wrapped(w);
                *out = VK_NULL_HANDLE;
                return VK_ERROR_OUT_OF_HOST_MEMORY;
            }
            static_cast<SwapchainExt*>(w->ext)->used_mode = static_cast<int32_t>(a ? a->presentMode : ci->presentMode);
            static_cast<SwapchainExt*>(w->ext)->format = a ? a->imageFormat : ci->imageFormat;
            static_cast<SwapchainExt*>(w->ext)->vsync_forced = vplan.d.reason == vsync::Reason::Forced || vplan.d.reason == vsync::Reason::FallbackMailbox;
            if (md->afr) afr::swapchain_created(*md, w, a, ci->minImageCount);
            screen_rt::swapchain_created(*md, handle_from<VkSwapchainKHR>(w->real[0]), a ? a->presentMode : ci->presentMode);  // AFR.md 19
            if (md->data && md->data->hud) hud::on_swapchain_created(hud_ctx(*md), handle_from<VkSwapchainKHR>(w->real[0]), a, plan);
        } else if (r < 0 && md->data && md->data->hud) {
            hud::on_swapchain_create_failed(hud_ctx(*md), a, plan, r);
        }
        vsync::log_create(vplan, r, r >= 0 && out ? handle_bits(*out) : 0);
        return r;
    });
}

VKAPI_ATTR void VKAPI_CALL hw_vkDestroySwapchainKHR(VkDevice device, VkSwapchainKHR sc, const VkAllocationCallbacks* alloc) {
    guard_void("vkDestroySwapchainKHR", [&] {
        if (!sc) return;
        MDev* md = md_of_device(device);
        Wrapped* w = checked(sc);
        if (!w) {
            log_bad_magic("vkDestroySwapchainKHR");
            return;
        }
        if (!md) return;
        if (md->afr) {
            afr::drain_swapchain(*md, w, "destroy");  // its deferred presents first (P1 section 1.5)
            afr::pace_reset(*md, afr::pace::Reset::Hard);
        }
        if (md->data && md->data->hud) hud::on_swapchain_destroying(hud_ctx(*md), handle_from<VkSwapchainKHR>(w->real[0]));
        if (md->afr) afr::swapchain_destroying(*md, w);  // B's proxies (b_defer) and the A staging, before A's images go
        screen_rt::swapchain_destroying(*md, handle_from<VkSwapchainKHR>(w->real[0]));  // AFR.md 19: helper joined first
        md->tab[0]->DestroySwapchainKHR(md->dev[0], handle_from<VkSwapchainKHR>(w->real[0]), alloc);
        release_wrapped(w);  // its image wrappers go with it
    });
}

VKAPI_ATTR VkResult VKAPI_CALL hw_vkGetSwapchainImagesKHR(VkDevice device, VkSwapchainKHR sc, uint32_t* count, VkImage* images) {
    return guard_ret<VkResult>("vkGetSwapchainImagesKHR", VK_ERROR_OUT_OF_HOST_MEMORY, [&]() -> VkResult {
        MDev* md = md_of_device(device);
        Wrapped* w = checked(sc);
        if (!md || !w || !count) return VK_ERROR_UNKNOWN;
        auto* e = static_cast<SwapchainExt*>(w->ext);
        if (!e) return VK_ERROR_UNKNOWN;
        bool have;
        {
            SpinGuard g(e->mu);
            have = !e->images.empty();
        }
        if (!have) {
            uint32_t n = 0;
            VkSwapchainKHR real = handle_from<VkSwapchainKHR>(w->real[0]);
            VkResult r = md->tab[0]->GetSwapchainImagesKHR(md->dev[0], real, &n, nullptr);
            if (r != VK_SUCCESS) return r;
            std::vector<VkImage> ra(n);
            r = md->tab[0]->GetSwapchainImagesKHR(md->dev[0], real, &n, ra.data());
            if (r < 0) return r;
            ra.resize(n);
            // AFR: B's proxy for each image (real[1]); the generated code then mirrors views, framebuffers, render scopes,
            // barriers and copies of the swapchain images onto B. All zero without AFR or when they could not be made.
            std::vector<uint64_t> rb(n, 0);
            if (md->afr) afr::make_proxies(*md, w, ra, &rb);
            std::vector<VkImage> wrapped;
            for (uint32_t k = 0; k < n; ++k) {
                VkImage wi = new_wrapped<VkImage>(handle_bits(ra[k]), rb[k], rb[k] ? kMaskBoth : kMaskA);
                if (!wi) {
                    for (VkImage x : wrapped) release_wrapped(as_wrapped(x));
                    return VK_ERROR_OUT_OF_HOST_MEMORY;
                }
                as_wrapped(wi)->reserved |= kResPresent;  // a presentation image (mirror_drop_logic.h); not yet published
                wr_set_image_format(as_wrapped(wi), e->format);  // its own bits (runtime.h Wrapped::reserved): footprints of copies from it
                wrapped.push_back(wi);
            }
            SpinGuard g(e->mu);
            if (e->images.empty()) {
                dep::on_swapchain_images(*md, wrapped.data(), static_cast<uint32_t>(wrapped.size()));  // excluded from the recon's counts
                e->images = std::move(wrapped);
            } else {
                for (VkImage x : wrapped) release_wrapped(as_wrapped(x));  // another thread got there first
            }
        }
        SpinGuard g(e->mu);
        const uint32_t n = static_cast<uint32_t>(e->images.size());
        if (!images) {
            *count = n;
            return VK_SUCCESS;
        }
        const uint32_t m = std::min(*count, n);
        for (uint32_t i = 0; i < m; ++i) images[i] = e->images[i];
        *count = m;
        return m < n ? VK_INCOMPLETE : VK_SUCCESS;
    });
}

namespace {
// A signals the semaphore and fence of an acquire; B never sees them (pending / armed bits record that).
VkResult acquire(MDev& md, VkSwapchainKHR sc, uint64_t timeout, VkSemaphore sem, VkFence fence, uint32_t device_mask, bool v2, uint32_t* idx) {
    Wrapped* sw = checked(sc);
    Wrapped* mw = sem ? checked(sem) : nullptr;
    Wrapped* fw = fence ? checked(fence) : nullptr;
    if (!sw || (sem && !mw) || (fence && !fw)) {
        log_bad_magic("vkAcquireNextImageKHR");
        count_drop(v2 ? kCmd_vkAcquireNextImage2KHR : kCmd_vkAcquireNextImageKHR, DropReason::BadMagic);
        return VK_ERROR_UNKNOWN;
    }
    struct Call {
        MDev* md;
        VkSwapchainKHR sc;
        VkSemaphore sem;
        VkFence fence;
        uint32_t mask;
        bool v2;
        uint32_t* idx;
        static VkResult run(void* p, uint64_t t) {
            const Call& c = *static_cast<const Call*>(p);
            if (c.v2) {
                VkAcquireNextImageInfoKHR ai{VK_STRUCTURE_TYPE_ACQUIRE_NEXT_IMAGE_INFO_KHR, nullptr, c.sc, t, c.sem, c.fence, c.mask};
                return sig::blocking(c.md->tab[0]->AcquireNextImage2KHR, c.md->dev[0], &ai, c.idx);
            }
            return sig::blocking(c.md->tab[0]->AcquireNextImageKHR, c.md->dev[0], c.sc, t, c.sem, c.fence, c.idx);
        }
    };
    Call call{&md, handle_from<VkSwapchainKHR>(sw->real[0]), mw ? handle_from<VkSemaphore>(mw->real[0]) : VK_NULL_HANDLE,
              fw ? handle_from<VkFence>(fw->real[0]) : VK_NULL_HANDLE, device_mask, v2, idx};
    VkResult r;
    // afr with a present thread: polls while records are queued (P1 section 1.6); otherwise A's acquire as it is.
    if (!md.afr || !afr::acquire_afr(md, sw, timeout, &Call::run, &call, &r)) r = Call::run(&call, timeout);
    if (r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR) {
        if (sem) mem_gw_binary_elsewhere(&md, &sem, 1);  // review F3: a signal the GPU-write tracker cannot follow
        if (mw) wr_or(mw, bit(0));  // pending on A only: B batches that wait for it drop that wait (counted)
        if (fw) wr_or(fw, bit(0));
        afr::results_poll(md, afr::Trigger::Poll);  // Stage 2b P4: opportunistic, non-blocking
        if (md.afr) afr::phase_start(md, timeout);           // ruling 51 (WDB_AFR_PHASE; a no-op when off): no layer lock is held
        screen_rt::note_acquire(md, sw);                      // ruling 59: the frame's first acquire return (WDB_AFR_SCREEN only), per swapchain
    }
    return a_res(md, v2 ? "vkAcquireNextImage2KHR" : "vkAcquireNextImageKHR", r);
}
}  // namespace

VKAPI_ATTR VkResult VKAPI_CALL hw_vkAcquireNextImageKHR(VkDevice device, VkSwapchainKHR sc, uint64_t timeout, VkSemaphore sem, VkFence fence, uint32_t* idx) {
    return guard_ret<VkResult>("vkAcquireNextImageKHR", VK_ERROR_OUT_OF_HOST_MEMORY, [&]() -> VkResult {
        MDev* md = md_of_device(device);
        if (!md || !idx) return VK_ERROR_UNKNOWN;
        return acquire(*md, sc, timeout, sem, fence, 1, false, idx);
    });
}
VKAPI_ATTR VkResult VKAPI_CALL hw_vkAcquireNextImage2KHR(VkDevice device, const VkAcquireNextImageInfoKHR* info, uint32_t* idx) {
    return guard_ret<VkResult>("vkAcquireNextImage2KHR", VK_ERROR_OUT_OF_HOST_MEMORY, [&]() -> VkResult {
        MDev* md = md_of_device(device);
        if (!md || !info || !idx) return VK_ERROR_UNKNOWN;
        return acquire(*md, info->swapchain, info->timeout, info->semaphore, info->fence, info->deviceMask, true, idx);
    });
}

namespace {
// An empty B submit that waits for `n` binary semaphores that a present consumed on A only. Its fence is tracked
// (reap_consumes) and bounded by WDB_WAIT_LIMIT_MS: a layer-internal wait. Never blocks the present itself.
VkResult consume_on_b(MDev& md, const QueueEntry& qe, const VkSemaphore* sems, const VkPipelineStageFlags* stages, uint32_t n, VkResult a_result) {
    VkFence f = VK_NULL_HANDLE;
    VkResult r = take_fence(md, &f);
    if (r == VK_SUCCESS) {
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, n, sems, stages, 0, nullptr, 0, nullptr};
        bool sent = false;
        {
            std::unique_lock<wdb::UTimedMutex> lk;
            if (bq_lock(md, qe.b, &lk) && md.b_usable()) {  // declared failed meanwhile: the idle probe may be behind us (invariant 22)
                const BSanctioned bs;
                const afr::BWatch watch(md);
                r = dtab(&md, 1)->QueueSubmit(qe.b, 1, &si, f);
                sent = true;
                if (btrace::on()) btrace::layer_submit(md, 1, qe.b, "present_consume", 1, &si, r);
            }
        }
        if (!sent) {  // unsignalled, never submitted: needs no reset (invariant 22: no B call); kept up to kSpareMax (the teardown
                      // drain destroys it), beyond that a deferred destroy like any other
            {
                InternalFences& in = ifences();
                std::lock_guard<std::mutex> lk(in.mu);
                size_t k = 0;
                for (auto& sp : in.spare) k += sp.first == &md;
                if (k < kSpareMax) {
                    in.spare.emplace_back(&md, f);
                    return a_result;
                }
            }
            if (!b_defer(md, deferred_destroy(md.tab[1]->DestroyFence, f, nullptr))) md.tab[1]->DestroyFence(md.dev[1], f, nullptr);
            return a_result;
        }
        if (r != VK_SUCCESS) {
            const BSanctioned rollback;
            dtab(&md, 1)->DestroyFence(md.dev[1], f, nullptr);
        } else {
            InternalFences& in = ifences();
            std::lock_guard<std::mutex> lk(in.mu);
            in.live.push_back(Pending{&md, f, mono_ns(), 0});
            if (in.live.size() > sync::counters().consume_inflight_hwm.load(std::memory_order_relaxed))
                sync::counters().consume_inflight_hwm.store(in.live.size(), std::memory_order_relaxed);
        }
    }
    Stats& st = stats();
    st.b_consumes.fetch_add(1, std::memory_order_relaxed);
    st.b_submits.fetch_add(1, std::memory_order_relaxed);
    st.b_submits_sync_only.fetch_add(1, std::memory_order_relaxed);
    if (r < 0) {
        ObjName o("queue", handle_bits(qe.b));
        return b_fail(md, "vkQueuePresentKHR consume", o.s, "b_error", r, a_result);
    }
    return a_result;
}
}  // namespace

namespace {
// The B half of a present: semaphores still pending on B (a submit signalled them there too) are consumed there by an empty
// submit, so that they can be signalled again (invariant 13). `a_consumed`: a layer submit on A already consumed them there.
VkResult consume_present_waits_on_b(MDev& md, const QueueEntry& qe, const VkPresentInfoKHR* pi, bool a_consumed, bool b_consumed, VkResult res) {
    const uint32_t nw = pi->waitSemaphoreCount;
    VkSemaphore* consume = thread_arena().alloc_array<VkSemaphore>(nw ? nw : 1);
    VkPipelineStageFlags* stages = thread_arena().alloc_array<VkPipelineStageFlags>(nw ? nw : 1);
    if (!consume || !stages) return VK_ERROR_OUT_OF_HOST_MEMORY;
    uint32_t nc = 0;
    for (uint32_t i = 0; i < nw; ++i) {
        Wrapped* w = checked(pi->pWaitSemaphores[i]);
        if (!w || is_timeline(w)) continue;
        if (!a_consumed) wr_and_not(w, bit(0));
        if (!b_consumed && md.b_usable() && qe.b && (w->mask & kMaskB) && sync::needs_b_consume(wr_bits(w))) {
            wr_and_not(w, bit(1));
            stages[nc] = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
            consume[nc++] = handle_from<VkSemaphore>(w->real[1]);
        }
    }
    if (nc) res = consume_on_b(md, qe, consume, stages, nc, res);
    return res;
}

// The Stage 2a present (mirror mode with owner 0 and no AFR state: exactly as before, F1). The block that calls A's queue
// holds the queue's layer mutex in afr mode (P1 L1); it is the only place where that mutex is held across a (bounded) wait
// for B: the depth-0 handover.
// `pace` (afr mode): the pacer's view of this present (t_release just before A's present, a depth-0 B frame's ready time).
VkResult present_stage2a(MDev& md, const QueueEntry& qe, VkQueue queue, const VkPresentInfoKHR* pi, const VkPresentInfoKHR* a, uint8_t owner,
                         afr::InlinePace* pace = nullptr) {
    afr::HandoverResult hr;
    hr.present = a;
    VkResult pres;
    {
        const AqGuard aq(qe);
        // AFR: a frame B owns is handed over first (B's proxy -> A's image, docs/AFR.md 6.3); A then presents with the
        // layer's semaphores, which the HUD chains behind as it would behind the application's.
        if (owner == 1) {
            hr = afr::handover(md, qe, queue, pi, a);
            a = hr.present;
            if (hr.handed_over) afr::results_poll(md, afr::Trigger::Present);  // Stage 2b P4: B finished the frame (D11)
        }
        // Ruling 28: A skipped this frame's render work (B rendered it, or began to) and nothing was handed over: A's image is
        // put into PRESENT_SRC_KHR by a layer submit first (contents undefined, one bad frame), never presented UNDEFINED.
        if (md.afr && !hr.handed_over && afr::frame_a_skipped(md)) {
            hr = afr::stale_present(md, qe, queue, pi, a, md.afr->frame.load(std::memory_order_relaxed), owner == 1 ? "handover_failed" : "a_skipped");
            a = hr.present;
        }
        // The HUD draws into A's image first: its submit waits for the application's semaphores, the present for the HUD's.
        const bool hud_on = md.data && md.data->hud;
        if (hud_on) a = hud::filter_present(hud_ctx(md), queue, qe.family, a);
        if (pace) {
            pace->t_release = mono_ns();
            pace->handed = hr.handed_over;
            pace->t_ready = hr.t_ready_ns;
            pace->sample_ok = hr.sample_ok;
            pace->t_done = hr.t_done_ns;
            pace->t_xfer_start = hr.t_xfer_start_ns;
            pace->t_xfer_done = hr.t_xfer_done_ns;
            pace->a_work = hr.handed_over || hr.stale;
        }
        screen_rt::Edit scr;  // AFR.md 19: the layer's present id (a no-op without WDB_AFR_SCREEN)
        const VkPresentInfoKHR* a_used = screen_rt::before_present(md, a, scr);
        pres = sig::blocking(md.tab[0]->QueuePresentKHR, queue, a_used);
        uint64_t scr_start = 0, scr_acq = 0;
        screen_rt::app_times(md, pi, &scr_start, &scr_acq);  // ruling 59: this frame's start (the previous present's return), per swapchain
        screen_rt::after_present(scr, a_used, pres, md.afr ? md.afr->frame.load(std::memory_order_relaxed) : 0, hr.handed_over ? 1 : 0,
                                 pace ? pace->t_kick : 0, scr_start, scr_acq);
        if (pace) pace->t_present_ret = mono_ns();
        if (hud_on) hud::after_present(hud_ctx(md), a, pres);
        if (hr.handed_over || hr.stale) afr::after_present(md, hr, a, pres);
    }
    VkResult res = a_res(md, "vkQueuePresentKHR", pres);
    if (owner == 1 && md.lost()) res = VK_ERROR_DEVICE_LOST;  // the handover declared B failed under WDB_B_FAIL=lost (D1)
    // The present consumed its wait semaphores on A only. A handover consumed them already: on A by its copy-in, on B
    // (consumed_b) by its copy-out.
    res = consume_present_waits_on_b(md, qe, pi, hr.handed_over, hr.consumed_b, res);
    if (md.afr) {
        if (!hr.handed_over) WDB_LOG_DEBUG("AFR_FRAME frame=%llu owner=a", u(md.afr->frame.load(std::memory_order_relaxed)));
        afr::end_present(md, hr.handed_over ? 1 : 0);
    }
    return res;
}

// afr mode (docs/stage2b/P1-present-thread.md section 1.1): Stage 2a / inline in the application's call, or deferred to the
// present thread.
// `*frame`: the frame this present ended (the frame-start gate's next frame is *frame + 1).
VkResult present_afr(MDev& md, const QueueEntry& qe, VkQueue queue, const VkPresentInfoKHR* pi, const VkPresentInfoKHR* a, uint64_t* frame) {
    afr::AfrDev& ad = *md.afr;
    const uint64_t t_call = mono_ns();
    *frame = ad.frame.load(std::memory_order_relaxed);
    if (ad.a_lost.load(std::memory_order_acquire)) return VK_ERROR_DEVICE_LOST;
    afr::InlinePace pace;
    pace.t_kick = afr::pace_boundary(md, t_call);  // first thing of every afr present (P7)
    const uint8_t owner = afr::begin_present(md);
    *frame = ad.frame.load(std::memory_order_relaxed);
    afr::td::on_present(md, qe, queue, owner, *frame, t_call, pace.t_kick);  // WDB_AFR_TRUE_DONE (AFR.md 19.4); off: one pointer test
    afr::lat_call(md, *frame, owner, pace.t_kick, t_call, queue, &pace.t_start, &pace.gate_ns);  // P8 (no-op without the objects)
    // Stage 2b P6: the frame's transfer-policy images reach the next frame's owner before this present goes on (WDB_AFR_PROFILE).
    afr::dsync::on_present(md, qe, owner, *frame);
    afr::audit::on_present(md, qe, *frame);  // Stage 2b P6 audit: pre / post readback and compare (WDB_AFR_AUDIT)
    afr::PresentPath path = afr::plan_app_present(md, qe, pi, owner);
    VkResult res = VK_SUCCESS;
    bool done = false;
    if (path == afr::PresentPath::DeferA || path == afr::PresentPath::DeferB) {
        const afr::DeferResult dr = afr::defer_present(md, qe, queue, pi, a, path, t_call, pace.t_kick, pace.t_start, pace.gate_ns);
        if (dr.fallback) {
            path = afr::PresentPath::DrainThenStage2a;  // nothing was consumed (P1 critique 5)
        } else {
            // On A the forward submit consumed the application's semaphores; on B the copy-out did, or this does.
            res = consume_present_waits_on_b(md, qe, pi, true, false, dr.res);
            if (dr.res == VK_ERROR_DEVICE_LOST) res = dr.res;
            afr::end_present(md, dr.b_frame ? 1 : 0, /*deferred=*/true);  // the present thread feeds the HUD strip
            done = true;
        }
    }
    if (!done) {
        if (path == afr::PresentPath::DrainThenStage2a) {
            afr::drain_present(md, pi, "blocking_present");
            path = afr::PresentPath::Stage2a;
        }
        res = present_stage2a(md, qe, queue, pi, a, owner, &pace);
        res = afr::finish_inline(md, path, pi, res, t_call, owner, pace);
    }
    afr::stats().app_present.record(mono_ns() - t_call);
    return res;
}
}  // namespace

namespace {
// The D1 degrade with reason live_off (the owner asked, whatever WDB_B_FAIL says): MIRROR_B_DEGRADED reason=live_off at INFO,
// not counted in b_failures. `waited`: the application's presents between AFR's live_off turn-off and this one (0 in mirror).
void live_degrade_b(MDev& md, uint64_t waited) {
    if (md.b_state() != sync::BState::Healthy) return;
    g_b_degraded.store(true, std::memory_order_release);  // first, as b_failed: whoever sees the new B state also sees it
    uint8_t expect = static_cast<uint8_t>(sync::BState::Healthy);
    if (!md.bstate.compare_exchange_strong(expect, static_cast<uint8_t>(sync::BState::Degraded), std::memory_order_acq_rel)) return;
    sync::counters().degrade_events.fetch_add(1, std::memory_order_relaxed);
    timespec rt{};
    clock_gettime(CLOCK_REALTIME, &rt);
    const uint64_t now = static_cast<uint64_t>(rt.tv_sec) * 1000000000ull + static_cast<uint64_t>(rt.tv_nsec);
    const uint64_t w = live::off_mtime_ns();
    WDB_LOG_INFO("MIRROR_B_DEGRADED reason=live_off what=live_switch object=- vk=VK_SUCCESS b_lag_ms=%llu since_write_ms=%lld waited_presents=%llu",
                 u(md.b_lag_ns / 1000000), w ? static_cast<long long>(live::age_ms(w, now)) : -1LL, u(waited));
    stall_release(md);
}

// WDB_LIVE=off (the owner's switch, layer/live.h): this device drops to A at the end of the application's present, where
// a frame boundary is (as BIncomplete's turn-off in afr::end_present). One relaxed-cost atomic load while the switch is on.
//  afr:    AFR's one-way turn-off (reason live_off; AFR_OFF): frames already in the deferred queue are presented by the
//          present thread as for every other reason, never dropped; every later frame is A's. Then, at the first present
//          at which nothing B owes is outstanding (live_logic.h b_rest_after_live_off: no record queued for presentation,
//          no results record undelivered from B, no query whose result exists on B only, no overlapped dependency copy in
//          flight), B is put to rest by the same
//          degrade as mirror: it makes no further driver call and its queues go idle. live_off only: every other AFR
//          turn-off reason leaves B executing the mirrored work. Allocation-free: atomic loads and, once, the degrade.
//  mirror: device B is degraded at once (the D1 degrade, whatever WDB_B_FAIL says: the owner asked): MIRROR_B_DEGRADED
//          reason=live_off at INFO, the game continues on A alone.
void live_apply(MDev& md) {
    if (!live::must_drop(live::state())) return;
    if (md.afr) {
        if (md.afr->on()) {
            afr::turn_off(md, afr::OffReason::LiveOff);
            md.afr->live_off_frame.store(md.afr->frame.load(std::memory_order_acquire), std::memory_order_relaxed);
        }
        live::RestIn in;
        in.switch_off = true;
        in.afr_off_live = md.afr->off.load(std::memory_order_acquire) == static_cast<uint8_t>(afr::OffReason::LiveOff);
        in.b_healthy = md.b_state() == sync::BState::Healthy;
        if (!in.afr_off_live || !in.b_healthy) return;  // nothing further to do: the common case after the rest
        in.presents_queued = afr::records_queued(md);
        const afr::ResDev* rd = afr::results_of(md);
        in.results_owed = rd ? rd->core.undelivered_atomic().load(std::memory_order_acquire) : 0;
        in.queries_on_b = afr::queries_on_b().load(std::memory_order_acquire);
        in.copies_in_flight = afr::dsync::jobs_in_flight(md);  // review F1: no overlapped copy may still run on B
        if (live::b_rest_after_live_off(in) != live::RestWhy::Rest) return;
        const uint64_t f = md.afr->frame.load(std::memory_order_acquire), f0 = md.afr->live_off_frame.load(std::memory_order_relaxed);
        live_degrade_b(md, f > f0 ? f - f0 : 0);
        return;
    }
    live_degrade_b(md, 0);
}
}  // namespace

VKAPI_ATTR VkResult VKAPI_CALL hw_vkQueuePresentKHR(VkQueue queue, const VkPresentInfoKHR* pi) {
    return guard_ret<VkResult>("vkQueuePresentKHR", VK_ERROR_OUT_OF_HOST_MEMORY, [&]() -> VkResult {
        MDev* md = md_of_queue(queue);
        QueueEntry qe;
        if (!md || !pi || !find_queue(*md, queue, &qe)) return VK_ERROR_UNKNOWN;
        // Ruling 59: the next frame's start is this call's return, on every way out (an early return or an exception included:
        // review F12), after every hold below (WDB_AFR_SCREEN only).
        struct PresentReturn {
            MDev& md;
            const VkPresentInfoKHR* pi;
            ~PresentReturn() { screen_rt::note_present_return(md, pi); }
        } present_return{*md, pi};
        if (md->lost()) return VK_ERROR_DEVICE_LOST;
        const btrace::WaitMark wm("vkQueuePresentKHR", handle_bits(queue));  // WDB_B_TRACE: the application's present in progress
        ArenaScope arena;
        note_arena();
        UnwrapCtx c("vkQueuePresentKHR", kCmd_vkQueuePresentKHR);
        const VkPresentInfoKHR* a = fix_ptr(pi, 0, c, fix_VkPresentInfoKHR);
        if (a) vsync::edit_present(*md, const_cast<VkPresentInfoKHR*>(a), pi, c);  // ruling 55: `a` is the layer's arena copy
        if (!c.ok()) {
            count_drop(kCmd_vkQueuePresentKHR, c.err_reason);
            return c.err;
        }
        reap_consumes(*md);
        // Stage 2b P5: the application's present ends the recon's frame, whoever presents it later (never the present thread).
        dep::CallClock dep_clk(*md, true);
        dep::on_present(*md);
        if (md->afr) afr::results_poll(*md, afr::Trigger::Poll);  // Stage 2b P4: opportunistic, A-owned frames too
        uint64_t frame = 0;
        mem_gw_binary_elsewhere(md, pi->pWaitSemaphores, pi->waitSemaphoreCount);  // review F3: waits the tracker cannot follow
        const VkResult res = md->afr ? present_afr(*md, qe, queue, pi, a, &frame) : present_stage2a(*md, qe, queue, pi, a, 0);
        if (btrace::on()) btrace::on_frame(*md, frame);
        if (!md->afr && md->dsync_measure) afr::dsync::mirror_present(*md);  // ruling 41: measure-only selection (mirror mode)
        live_apply(*md);  // WDB_LIVE=off: drop to A at this frame boundary (no-op while the switch is on)
        mem_note_present(md);  // review F3: MIRROR_GPU_WRITTEN's per-frame figures
        stats_tick(md, false);
        // P8's frame-start gate at its present site (opt-in only, DECISIONS 25): no layer lock is held here.
        if (md->afr) afr::gate_hold(*md, frame + 1, res);
        if (md->afr) afr::phase_present_return(*md, frame + 1, res);  // ruling 59 (WDB_TEST_AFR_PHASE_SITE=present only)
        return res;
    });
}

// ---- queue debug labels (P1 O5): A under the queue's layer mutex, B under B's queue mutex ------------------------------------
// Same drops as the generated pass-through they replace; the label holds no handles.
namespace {
template <class CallA, class CallB>
void queue_label(VkQueue queue, uint32_t id, CallA&& on_a, CallB&& on_b) {
    MDev* md = md_of_queue(queue);
    QueueEntry qe;
    if (!md || !find_queue(*md, queue, &qe)) {
        count_drop(id, DropReason::NoState);
        return;
    }
    ArenaScope arena;
    {
        const AqGuard aq(qe);
        if (!on_a(*md->tab[0])) count_drop(id, DropReason::NoEntryPoint);
    }
    if (!b_live(md)) {
        count_drop(id, DropReason::BOutOfUse);
        return;
    }
    if (!qe.b) return;
    if (!md->afr) {  // mirror mode: B's label as the generated pass-through made it, no queue mutex (F1)
        const BSanctioned bs;  // the gate passed (b_live)
        if (!on_b(*dtab(md, 1), qe.b)) count_drop(id, DropReason::NoEntryPoint);
        return;
    }
    std::unique_lock<wdb::UTimedMutex> lk;
    if (!bq_lock(*md, qe.b, &lk) || !md->b_usable()) {
        count_drop(id, DropReason::BOutOfUse);
        return;
    }
    const BSanctioned bs;  // gated under B's queue mutex
    if (!on_b(*dtab(md, 1), qe.b)) count_drop(id, DropReason::NoEntryPoint);
}
}  // namespace

VKAPI_ATTR void VKAPI_CALL hw_vkQueueBeginDebugUtilsLabelEXT(VkQueue queue, const VkDebugUtilsLabelEXT* info) {
    guard_void("vkQueueBeginDebugUtilsLabelEXT", [&] {
        queue_label(
            queue, kCmd_vkQueueBeginDebugUtilsLabelEXT,
            [&](const VkuDeviceDispatchTable& t) { return t.QueueBeginDebugUtilsLabelEXT && (t.QueueBeginDebugUtilsLabelEXT(queue, info), true); },
            [&](const VkuDeviceDispatchTable& t, VkQueue qb) { return t.QueueBeginDebugUtilsLabelEXT && (t.QueueBeginDebugUtilsLabelEXT(qb, info), true); });
    });
}
VKAPI_ATTR void VKAPI_CALL hw_vkQueueEndDebugUtilsLabelEXT(VkQueue queue) {
    guard_void("vkQueueEndDebugUtilsLabelEXT", [&] {
        queue_label(
            queue, kCmd_vkQueueEndDebugUtilsLabelEXT, [&](const VkuDeviceDispatchTable& t) { return t.QueueEndDebugUtilsLabelEXT && (t.QueueEndDebugUtilsLabelEXT(queue), true); },
            [&](const VkuDeviceDispatchTable& t, VkQueue qb) { return t.QueueEndDebugUtilsLabelEXT && (t.QueueEndDebugUtilsLabelEXT(qb), true); });
    });
}
VKAPI_ATTR void VKAPI_CALL hw_vkQueueInsertDebugUtilsLabelEXT(VkQueue queue, const VkDebugUtilsLabelEXT* info) {
    guard_void("vkQueueInsertDebugUtilsLabelEXT", [&] {
        queue_label(
            queue, kCmd_vkQueueInsertDebugUtilsLabelEXT,
            [&](const VkuDeviceDispatchTable& t) { return t.QueueInsertDebugUtilsLabelEXT && (t.QueueInsertDebugUtilsLabelEXT(queue, info), true); },
            [&](const VkuDeviceDispatchTable& t, VkQueue qb) { return t.QueueInsertDebugUtilsLabelEXT && (t.QueueInsertDebugUtilsLabelEXT(qb, info), true); });
    });
}

// ---- semaphore / fence fds (A only; TODO-WP5: B's payload is not mirrored) --------------------------------------------------

VKAPI_ATTR VkResult VKAPI_CALL hw_vkGetSemaphoreFdKHR(VkDevice device, const VkSemaphoreGetFdInfoKHR* info, int* fd) {
    return guard_ret<VkResult>("vkGetSemaphoreFdKHR", VK_ERROR_OUT_OF_HOST_MEMORY, [&]() -> VkResult {
        MDev* md = md_of_device(device);
        if (!md || !info) return VK_ERROR_UNKNOWN;
        ArenaScope arena;
        UnwrapCtx c("vkGetSemaphoreFdKHR", kCmd_vkGetSemaphoreFdKHR);
        const VkSemaphoreGetFdInfoKHR* a = fix_ptr(info, 0, c, fix_VkSemaphoreGetFdInfoKHR);
        if (!c.ok()) return c.err;
        return md->tab[0]->GetSemaphoreFdKHR ? md->tab[0]->GetSemaphoreFdKHR(md->dev[0], a, fd) : VK_ERROR_EXTENSION_NOT_PRESENT;
    });
}
VKAPI_ATTR VkResult VKAPI_CALL hw_vkImportSemaphoreFdKHR(VkDevice device, const VkImportSemaphoreFdInfoKHR* info) {
    return guard_ret<VkResult>("vkImportSemaphoreFdKHR", VK_ERROR_OUT_OF_HOST_MEMORY, [&]() -> VkResult {
        MDev* md = md_of_device(device);
        if (!md || !info) return VK_ERROR_UNKNOWN;
        ArenaScope arena;
        UnwrapCtx c("vkImportSemaphoreFdKHR", kCmd_vkImportSemaphoreFdKHR);
        const VkImportSemaphoreFdInfoKHR* a = fix_ptr(info, 0, c, fix_VkImportSemaphoreFdInfoKHR);
        if (!c.ok()) return c.err;
        if (!md->tab[0]->ImportSemaphoreFdKHR) return VK_ERROR_EXTENSION_NOT_PRESENT;
        VkResult r = md->tab[0]->ImportSemaphoreFdKHR(md->dev[0], a);
        if (r == VK_SUCCESS)
            if (Wrapped* w = checked(info->semaphore); w && !is_timeline(w)) wr_or(w, bit(0));
        return r;
    });
}
VKAPI_ATTR VkResult VKAPI_CALL hw_vkGetFenceFdKHR(VkDevice device, const VkFenceGetFdInfoKHR* info, int* fd) {
    return guard_ret<VkResult>("vkGetFenceFdKHR", VK_ERROR_OUT_OF_HOST_MEMORY, [&]() -> VkResult {
        MDev* md = md_of_device(device);
        if (!md || !info) return VK_ERROR_UNKNOWN;
        ArenaScope arena;
        UnwrapCtx c("vkGetFenceFdKHR", kCmd_vkGetFenceFdKHR);
        const VkFenceGetFdInfoKHR* a = fix_ptr(info, 0, c, fix_VkFenceGetFdInfoKHR);
        if (!c.ok()) return c.err;
        return md->tab[0]->GetFenceFdKHR ? md->tab[0]->GetFenceFdKHR(md->dev[0], a, fd) : VK_ERROR_EXTENSION_NOT_PRESENT;
    });
}
VKAPI_ATTR VkResult VKAPI_CALL hw_vkImportFenceFdKHR(VkDevice device, const VkImportFenceFdInfoKHR* info) {
    return guard_ret<VkResult>("vkImportFenceFdKHR", VK_ERROR_OUT_OF_HOST_MEMORY, [&]() -> VkResult {
        MDev* md = md_of_device(device);
        if (!md || !info) return VK_ERROR_UNKNOWN;
        ArenaScope arena;
        UnwrapCtx c("vkImportFenceFdKHR", kCmd_vkImportFenceFdKHR);
        const VkImportFenceFdInfoKHR* a = fix_ptr(info, 0, c, fix_VkImportFenceFdInfoKHR);
        if (!c.ok()) return c.err;
        return md->tab[0]->ImportFenceFdKHR ? md->tab[0]->ImportFenceFdKHR(md->dev[0], a) : VK_ERROR_EXTENSION_NOT_PRESENT;
    });
}

}  // namespace wdb::mirror
