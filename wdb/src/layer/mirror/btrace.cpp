// WDB_B_TRACE: see btrace.h. Everything here runs only while the trace is on; the store is one mutex, a ring of records and a
// map of semaphores (both bounded), allocated at the first record.
#include "layer/mirror/btrace.h"

#include <sys/syscall.h>
#include <unistd.h>

#include <algorithm>
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "common/log.h"
#include "layer/mirror/afr.h"
#include "layer/mirror/afr_depsync.h"
#include "layer/mirror/chain.h"
#include "layer/mirror/state.h"

namespace wdb::mirror::btrace {

std::atomic<bool> g_on{false};

namespace {

using u64 = unsigned long long;
inline u64 u(uint64_t v) { return static_cast<u64>(v); }

constexpr uint32_t kOps = 8;         // waits / signals kept per record
constexpr uint32_t kRing = 16384;    // records kept (both devices, every queue)
constexpr uint32_t kSigHist = 12;    // signal events kept per semaphore
constexpr size_t kSems = 8192;       // semaphores tracked (beyond: not traced)
constexpr uint32_t kWbs = 64;        // wait-before-signal events kept
constexpr int kWaitSlots = 64;

struct Op {
    uint64_t key = 0;  // the semaphore: the application's wrapper, or the layer's real handle
    uint64_t v = 0;
    bool tl = false;
};
struct Rec {
    uint64_t seq = 0, t = 0, tid = 0, q = 0, qa = 0, pre_ns = 0;
    const char* tag = "";
    const char* why = "";
    uint32_t nbatch = 0, cbs_sent = 0, cbs_app = 0;
    int32_t r = 0;
    uint8_t dev = 0, route = 0, nw = 0, ns = 0, more = 0;
    bool issued = true;
    uint8_t wbs = 0;  // bit k: wait k was not yet covered by a signal submitted / made on this device when the record was made
    Op w[kOps], s[kOps];
};
struct SigEv {
    uint64_t seq = 0, v = 0, t = 0;
    uint8_t dev = 0;
    bool host = false;
};
struct Sem {
    uint64_t real[2] = {0, 0};  // the handles on A, B (0: none)
    bool tl = false, dead = false, layer = false;
    uint64_t max[2] = {0, 0};   // the highest value submitted / host-signalled per device
    SigEv hist[kSigHist];
    uint32_t nh = 0;
    // The counter-value lag watch (lag_poll): polls in all, polls that saw B behind; for the timer in force: its start, A's and B's
    // values at its first poll, its polls, the most values B was behind at one of them, the polls where B had moved on since the
    // previous poll.
    uint64_t polls = 0, behind = 0, arm = 0, va_arm = 0, vb_arm = 0, arm_polls = 0, arm_gap_max = 0, arm_moved = 0, vb_last = 0, va_last = 0, t_last = 0;
};
struct Wbs {
    uint64_t seq = 0, key = 0, v = 0, t = 0, q = 0;
    uint8_t dev = 0;
};
struct Store {
    std::mutex mu;
    std::vector<Rec> ring;
    uint64_t next = 1;
    std::unordered_map<uint64_t, Sem> sems;
    Wbs wbs[kWbs];
    uint32_t nwbs = 0;
};
Store& store() {
    static Store* s = new Store;  // leaked: application threads may still submit during exit
    return *s;
}
std::atomic<uint64_t> g_dump_at{0};
std::atomic<bool> g_dumped{false};

struct Slot {
    std::atomic<uint64_t> tid{0};
    std::atomic<const char*> what{nullptr};
    std::atomic<uint64_t> obj{0}, since{0};
};
Slot g_slots[kWaitSlots];

uint64_t tid_now() { return static_cast<uint64_t>(::syscall(SYS_gettid)); }

// Under store().mu.
Sem* sem_of(uint64_t key, const Wrapped* w, uint32_t d_real, uint64_t real) {
    Store& st = store();
    auto it = st.sems.find(key);
    if (it == st.sems.end()) {
        if (st.sems.size() >= kSems) return nullptr;
        it = st.sems.emplace(key, Sem{}).first;
        if (w) {
            it->second.real[0] = (w->mask & kMaskA) ? w->real[0] : 0;
            it->second.real[1] = (w->mask & kMaskB) ? w->real[1] : 0;
            it->second.tl = (wflags(w) & kFlagTimeline) != 0;
        } else {
            it->second.layer = true;
            it->second.real[d_real] = real;
        }
    }
    if (w && it->second.dead) {  // a wrapper address reused by a new semaphore
        it->second = Sem{};
        it->second.real[0] = (w->mask & kMaskA) ? w->real[0] : 0;
        it->second.real[1] = (w->mask & kMaskB) ? w->real[1] : 0;
        it->second.tl = (wflags(w) & kFlagTimeline) != 0;
    }
    return &it->second;
}
void note_signal(Sem* s, uint32_t d, uint64_t v, uint64_t seq, uint64_t t, bool host) {
    if (!s) return;
    if (s->tl) s->max[d] = std::max(s->max[d], v);
    SigEv& e = s->hist[s->nh++ % kSigHist];
    e = SigEv{seq, v, t, static_cast<uint8_t>(d), host};
}
Rec& new_rec(uint32_t d, uint64_t q, const char* tag) {
    Store& st = store();
    if (st.ring.empty()) st.ring.resize(kRing);
    Rec& r = st.ring[st.next % kRing];
    r = Rec{};
    r.seq = st.next++;
    r.t = mono_ns();
    r.tid = tid_now();
    r.dev = static_cast<uint8_t>(d);
    r.q = q;
    r.tag = tag;
    return r;
}
// Waits are checked against what this device was given so far (submitted signals and host signals): a wait not covered is a
// wait-before-signal on that device.
void add_wait(Rec& r, uint64_t key, Sem* s, uint64_t v) {
    if (r.nw >= kOps) {
        r.more |= 1;
        return;
    }
    const uint32_t k = r.nw++;
    r.w[k] = Op{key, v, s && s->tl};
    if (s && s->tl && s->max[r.dev] < v) {
        r.wbs |= static_cast<uint8_t>(1u << k);
        Store& st = store();
        st.wbs[st.nwbs++ % kWbs] = Wbs{r.seq, key, v, r.t, r.q, r.dev};
    }
}
void add_signal(Rec& r, uint64_t key, Sem* s, uint64_t v) {
    note_signal(s, r.dev, v, r.seq, r.t, false);
    if (r.ns >= kOps) {
        r.more |= 2;
        return;
    }
    r.s[r.ns++] = Op{key, v, s && s->tl};
}

// The application's semaphore lists of one batch, for device d (only the semaphores d has).
template <class F>
void each_app_sem(uint32_t d, const Wrapped* w, F&& f) {
    if (!w || !((w->mask >> d) & 1)) return;
    f(w);
}

const char* route_name(uint8_t r) { return r == 0 ? "mirror" : r == 1 ? "owner_a" : r == 2 ? "owner_b" : "-"; }

}  // namespace

void configure(bool enabled, uint64_t dump_at_frame) {
    g_dump_at.store(dump_at_frame, std::memory_order_relaxed);
    if (enabled) {
        g_on.store(true, std::memory_order_relaxed);
        WDB_LOG_INFO("MIRROR_B_TRACE state=on ring=%u sems=%zu dump_at_frame=%llu", kRing, kSems, u(dump_at_frame));
    }
}

void app_submit(MDev& md, uint32_t d, VkQueue app_queue, VkQueue dev_queue, int kind, uint32_t n, const void* subs, uint8_t route, uint32_t cbs_sent,
                uint32_t cbs_app, VkResult r, bool issued, const char* why, uint64_t pre_ns) {
    (void)md;
    if (!on()) return;
    Store& st = store();
    std::lock_guard<std::mutex> lk(st.mu);
    Rec& rec = new_rec(d, handle_bits(dev_queue), issued ? "app" : "app_not_sent");
    rec.qa = handle_bits(app_queue);
    rec.route = route;
    rec.cbs_sent = cbs_sent;
    rec.cbs_app = cbs_app;
    rec.r = static_cast<int32_t>(r);
    rec.issued = issued;
    rec.why = why ? why : "";
    rec.nbatch = n;
    rec.pre_ns = pre_ns;
    for (uint32_t i = 0; i < n; ++i) {
        if (kind == 0) {
            const VkSubmitInfo& s = static_cast<const VkSubmitInfo*>(subs)[i];
            const auto* tl = reinterpret_cast<const VkTimelineSemaphoreSubmitInfo*>(find_chain_node(s.pNext, VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO));
            for (uint32_t k = 0; k < s.waitSemaphoreCount; ++k)
                each_app_sem(d, checked(s.pWaitSemaphores[k]), [&](const Wrapped* w) {
                    const uint64_t v = tl && tl->pWaitSemaphoreValues && k < tl->waitSemaphoreValueCount ? tl->pWaitSemaphoreValues[k] : 0;
                    add_wait(rec, reinterpret_cast<uint64_t>(w), sem_of(reinterpret_cast<uint64_t>(w), w, 0, 0), v);
                });
            if (issued)
                for (uint32_t k = 0; k < s.signalSemaphoreCount; ++k)
                    each_app_sem(d, checked(s.pSignalSemaphores[k]), [&](const Wrapped* w) {
                        const uint64_t v = tl && tl->pSignalSemaphoreValues && k < tl->signalSemaphoreValueCount ? tl->pSignalSemaphoreValues[k] : 0;
                        add_signal(rec, reinterpret_cast<uint64_t>(w), sem_of(reinterpret_cast<uint64_t>(w), w, 0, 0), v);
                    });
        } else {
            const VkSubmitInfo2& s = static_cast<const VkSubmitInfo2*>(subs)[i];
            for (uint32_t k = 0; k < s.waitSemaphoreInfoCount; ++k)
                each_app_sem(d, checked(s.pWaitSemaphoreInfos[k].semaphore), [&](const Wrapped* w) {
                    add_wait(rec, reinterpret_cast<uint64_t>(w), sem_of(reinterpret_cast<uint64_t>(w), w, 0, 0), s.pWaitSemaphoreInfos[k].value);
                });
            if (issued)
                for (uint32_t k = 0; k < s.signalSemaphoreInfoCount; ++k)
                    each_app_sem(d, checked(s.pSignalSemaphoreInfos[k].semaphore), [&](const Wrapped* w) {
                        add_signal(rec, reinterpret_cast<uint64_t>(w), sem_of(reinterpret_cast<uint64_t>(w), w, 0, 0), s.pSignalSemaphoreInfos[k].value);
                    });
        }
    }
}

void app_bind_sparse(MDev& md, uint32_t d, VkQueue app_queue, VkQueue dev_queue, uint32_t n, const VkBindSparseInfo* infos, VkResult r) {
    (void)md;
    if (!on() || !infos) return;
    Store& st = store();
    std::lock_guard<std::mutex> lk(st.mu);
    Rec& rec = new_rec(d, handle_bits(dev_queue), "app_bind_sparse");
    rec.qa = handle_bits(app_queue);
    rec.r = static_cast<int32_t>(r);
    rec.nbatch = n;
    for (uint32_t i = 0; i < n; ++i) {
        const VkBindSparseInfo& s = infos[i];
        const auto* tl = reinterpret_cast<const VkTimelineSemaphoreSubmitInfo*>(find_chain_node(s.pNext, VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO));
        for (uint32_t k = 0; k < s.waitSemaphoreCount; ++k)
            each_app_sem(d, checked(s.pWaitSemaphores[k]), [&](const Wrapped* w) {
                const uint64_t v = tl && tl->pWaitSemaphoreValues && k < tl->waitSemaphoreValueCount ? tl->pWaitSemaphoreValues[k] : 0;
                add_wait(rec, reinterpret_cast<uint64_t>(w), sem_of(reinterpret_cast<uint64_t>(w), w, 0, 0), v);
            });
        for (uint32_t k = 0; k < s.signalSemaphoreCount; ++k)
            each_app_sem(d, checked(s.pSignalSemaphores[k]), [&](const Wrapped* w) {
                const uint64_t v = tl && tl->pSignalSemaphoreValues && k < tl->signalSemaphoreValueCount ? tl->pSignalSemaphoreValues[k] : 0;
                add_signal(rec, reinterpret_cast<uint64_t>(w), sem_of(reinterpret_cast<uint64_t>(w), w, 0, 0), v);
            });
    }
}

void app_host_signal(MDev& md, uint32_t d, const Wrapped* w, uint64_t value, VkResult r) {
    (void)md;
    if (!on() || !w) return;
    Store& st = store();
    std::lock_guard<std::mutex> lk(st.mu);
    Rec& rec = new_rec(d, 0, "app_host_signal");
    rec.r = static_cast<int32_t>(r);
    Sem* s = sem_of(reinterpret_cast<uint64_t>(w), w, 0, 0);
    note_signal(s, d, value, rec.seq, rec.t, true);
    rec.s[rec.ns++] = Op{reinterpret_cast<uint64_t>(w), value, s && s->tl};
}

void layer_submit(MDev& md, uint32_t d, VkQueue q, const char* tag, uint32_t n, const VkSubmitInfo* si, VkResult r) {
    (void)md;
    if (!on()) return;
    Store& st = store();
    std::lock_guard<std::mutex> lk(st.mu);
    Rec& rec = new_rec(d, handle_bits(q), tag);
    rec.r = static_cast<int32_t>(r);
    rec.nbatch = n;
    for (uint32_t i = 0; si && i < n; ++i) {
        const VkSubmitInfo& s = si[i];
        rec.cbs_sent += s.commandBufferCount;
        const auto* tl = reinterpret_cast<const VkTimelineSemaphoreSubmitInfo*>(find_chain_node(s.pNext, VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO));
        for (uint32_t k = 0; k < s.waitSemaphoreCount; ++k) {
            const uint64_t key = handle_bits(s.pWaitSemaphores[k]);
            Sem* sm = sem_of(key, nullptr, d, key);
            const bool has_v = tl && tl->pWaitSemaphoreValues && k < tl->waitSemaphoreValueCount;
            if (sm && has_v) sm->tl = true;
            add_wait(rec, key, sm, has_v ? tl->pWaitSemaphoreValues[k] : 0);
        }
        for (uint32_t k = 0; k < s.signalSemaphoreCount; ++k) {
            const uint64_t key = handle_bits(s.pSignalSemaphores[k]);
            Sem* sm = sem_of(key, nullptr, d, key);
            const bool has_v = tl && tl->pSignalSemaphoreValues && k < tl->signalSemaphoreValueCount;
            if (sm && has_v) sm->tl = true;
            if (r >= 0) add_signal(rec, key, sm, has_v ? tl->pSignalSemaphoreValues[k] : 0);
        }
    }
}

void layer_host_signal(MDev& md, uint32_t d, VkSemaphore s, uint64_t value, const char* tag, VkResult r) {
    (void)md;
    if (!on()) return;
    Store& st = store();
    std::lock_guard<std::mutex> lk(st.mu);
    Rec& rec = new_rec(d, 0, tag);
    rec.r = static_cast<int32_t>(r);
    const uint64_t key = handle_bits(s);
    Sem* sm = sem_of(key, nullptr, d, key);
    if (sm) sm->tl = true;
    note_signal(sm, d, value, rec.seq, rec.t, true);
    rec.s[rec.ns++] = Op{key, value, true};
}

void lag_poll(const Wrapped* w, uint64_t va, uint64_t vb, uint64_t armed_ns) {
    if (!on() || !w) return;
    Store& st = store();
    std::lock_guard<std::mutex> lk(st.mu);
    Sem* s = sem_of(reinterpret_cast<uint64_t>(w), w, 0, 0);
    if (!s) return;
    ++s->polls;
    if (vb < va) ++s->behind;
    if (armed_ns && armed_ns != s->arm) {  // a new timer
        s->arm = armed_ns;
        s->va_arm = va;
        s->vb_arm = vb;
        s->arm_polls = 0;
        s->arm_gap_max = 0;
        s->arm_moved = 0;
    }
    if (armed_ns) {
        ++s->arm_polls;
        s->arm_gap_max = std::max(s->arm_gap_max, va > vb ? va - vb : 0);
        if (vb > s->vb_last) ++s->arm_moved;
    } else {
        s->arm = 0;
    }
    s->vb_last = vb;
    s->va_last = va;
    s->t_last = mono_ns();
}

void forget(const Wrapped* w) {
    if (!on() || !w) return;
    Store& st = store();
    std::lock_guard<std::mutex> lk(st.mu);
    auto it = st.sems.find(reinterpret_cast<uint64_t>(w));
    if (it != st.sems.end()) it->second.dead = true;
}

void on_frame(MDev& md, uint64_t frame) {
    const uint64_t at = g_dump_at.load(std::memory_order_relaxed);
    if (at && frame == at && on()) dump(md, "knob", "WDB_TEST_B_TRACE_DUMP_AT", nullptr, 0, 0, true);
}

WaitMark::WaitMark(const char* what, uint64_t obj) {
    if (!on()) return;
    const uint64_t me = tid_now();
    for (int i = 0; i < kWaitSlots; ++i) {
        uint64_t z = 0;
        if (g_slots[i].tid.compare_exchange_strong(z, me, std::memory_order_acq_rel)) {
            g_slots[i].what.store(what, std::memory_order_relaxed);
            g_slots[i].obj.store(obj, std::memory_order_relaxed);
            g_slots[i].since.store(mono_ns(), std::memory_order_release);
            slot = i;
            return;
        }
    }
}
WaitMark::~WaitMark() {
    if (slot >= 0) g_slots[slot].tid.store(0, std::memory_order_release);
}

// ---- the dump ------------------------------------------------------------------------------------------------------------
namespace {
struct Now {
    bool known = false;
    uint64_t v = 0;
};
// Under store().mu. A semaphore's value on device d now (timeline, alive, handle known).
Now value_now(MDev& md, const Sem* s, uint32_t d) {
    Now n;
    if (!s || !s->tl || s->dead || !s->real[d]) return n;
    if (d == 1 && !md.b_usable()) return n;
    const BSanctioned bs(d == 1);
    auto fn = md.tab[d]->GetSemaphoreCounterValue ? md.tab[d]->GetSemaphoreCounterValue : md.tab[d]->GetSemaphoreCounterValueKHR;
    if (!fn) return n;
    if (fn(md.dev[d], reinterpret_cast<VkSemaphore>(s->real[d]), &n.v) == VK_SUCCESS) n.known = true;
    return n;
}
const Rec* rec_by_seq(uint64_t seq) {
    Store& st = store();
    if (!seq || st.ring.empty() || seq >= st.next || st.next - seq > kRing) return nullptr;
    const Rec& r = st.ring[seq % kRing];
    return r.seq == seq ? &r : nullptr;
}
std::string ops_text(MDev& md, const Rec& r, bool waits) {
    std::string out;
    const Op* ops = waits ? r.w : r.s;
    const uint32_t n = waits ? r.nw : r.ns;
    char b[160];
    for (uint32_t k = 0; k < n; ++k) {
        const Op& o = ops[k];
        auto it = store().sems.find(o.key);
        const Sem* s = it == store().sems.end() ? nullptr : &it->second;
        if (!o.tl) {
            std::snprintf(b, sizeof b, "%s0x%llx:bin", out.empty() ? "" : ",", u(o.key));
        } else {
            const Now nw = value_now(md, s, r.dev);
            const char* st = !nw.known ? "?" : nw.v >= o.v ? "ok" : "NOT_REACHED";
            std::snprintf(b, sizeof b, "%s0x%llx:%llu(now=%s%llu,%s%s)", out.empty() ? "" : ",", u(o.key), u(o.v), nw.known ? "" : "?", u(nw.v), st,
                          waits && (r.wbs >> k & 1) ? ",wbs" : "");
        }
        out += b;
    }
    if (out.empty()) out = "-";
    if (r.more & (waits ? 1 : 2)) out += ",more";
    return out;
}
void rec_line(MDev& md, const char* role, const Rec& r, uint64_t now) {
    const std::string w = ops_text(md, r, true), s = ops_text(md, r, false);
    WDB_LOG_ERROR("MIRROR_B_STALL rec role=%s seq=%llu dev=%c q=0x%llx qa=0x%llx tag=%s%s%s route=%s age_ms=%llu tid=%llu pre_us=%llu batches=%u cbs=%u/%u r=%d "
                  "waits=%s signals=%s",
                  role, u(r.seq), r.dev ? 'B' : 'A', u(r.q), u(r.qa), r.tag, r.why[0] ? ":" : "", r.why, route_name(r.route), u((now - r.t) / 1000000), u(r.tid),
                  u(r.pre_ns / 1000), r.nbatch, r.cbs_sent, r.cbs_app, r.r, w.c_str(), s.c_str());
}
void sem_line(MDev& md, const char* role, uint64_t key, uint64_t want, uint64_t now) {
    auto it = store().sems.find(key);
    if (it == store().sems.end()) {
        WDB_LOG_ERROR("MIRROR_B_STALL sem role=%s key=0x%llx want=%llu known=0", role, u(key), u(want));
        return;
    }
    const Sem& s = it->second;
    const Now a = value_now(md, &s, 0), b = value_now(md, &s, 1);
    std::string hist;
    char t[96];
    const uint32_t from = s.nh > kSigHist ? s.nh - kSigHist : 0;
    for (uint32_t i = from; i < s.nh; ++i) {
        const SigEv& e = s.hist[i % kSigHist];
        std::snprintf(t, sizeof t, "%s%c%s:%llu@%llu/%llums", hist.empty() ? "" : ",", e.dev ? 'B' : 'A', e.host ? "h" : "", u(e.v), u(e.seq), u((now - e.t) / 1000000));
        hist += t;
    }
    WDB_LOG_ERROR("MIRROR_B_STALL sem role=%s key=0x%llx kind=%s%s%s want=%llu a_now=%s%llu b_now=%s%llu a_given=%llu b_given=%llu real_a=0x%llx real_b=0x%llx signals=%s",
                  role, u(key), s.layer ? "layer" : "app", s.tl ? ",timeline" : ",binary", s.dead ? ",destroyed" : "", u(want), a.known ? "" : "?", u(a.v),
                  b.known ? "" : "?", u(b.v), u(s.max[0]), u(s.max[1]), u(s.real[0]), u(s.real[1]), hist.empty() ? "-" : hist.c_str());
    if (s.polls)
        WDB_LOG_ERROR("MIRROR_B_STALL lag role=%s key=0x%llx polls=%llu behind=%llu timer_ms=%llu timer_polls=%llu timer_b_moved=%llu timer_gap_max=%llu a_at_start=%llu "
                      "b_at_start=%llu a_last=%llu b_last=%llu last_poll_ms=%llu",
                      role, u(key), u(s.polls), u(s.behind), u(s.arm ? (now - s.arm) / 1000000 : 0), u(s.arm_polls), u(s.arm_moved), u(s.arm_gap_max), u(s.va_arm),
                      u(s.vb_arm), u(s.va_last), u(s.vb_last), u(s.t_last ? (now - s.t_last) / 1000000 : 0));
}
// The newest record on device d that signals `key` with a value >= want (the submit that should reach it), or null.
const Rec* signaller(uint64_t key, uint64_t want, uint32_t d) {
    auto it = store().sems.find(key);
    if (it == store().sems.end()) return nullptr;
    const Sem& s = it->second;
    const Rec* best = nullptr;
    uint64_t best_v = 0;
    const uint32_t from = s.nh > kSigHist ? s.nh - kSigHist : 0;
    for (uint32_t i = from; i < s.nh; ++i) {
        const SigEv& e = s.hist[i % kSigHist];
        if (e.dev != d || e.v < want) continue;
        const Rec* r = rec_by_seq(e.seq);
        if (r && (!best || e.v < best_v)) best = r, best_v = e.v;  // the first value that reaches it
    }
    return best;
}
// Follow B's unmet waits from (key, want): which B submit should signal it, which of its waits B has not reached, and so on.
void chain(MDev& md, uint64_t key, uint64_t want, uint64_t now, int depth, std::unordered_set<uint64_t>* seen) {
    if (depth > 8 || !seen->insert(key ^ (want * 0x9E3779B97F4A7C15ull)).second) return;
    char role[32];
    std::snprintf(role, sizeof role, "chain%d", depth);
    sem_line(md, role, key, want, now);
    const Rec* rb = signaller(key, want, 1);
    if (!rb) {
        const Rec* ra = signaller(key, want, 0);
        WDB_LOG_ERROR("MIRROR_B_STALL verdict depth=%d key=0x%llx want=%llu b_signal=none a_signal=%s (no signal of this value was given to B: its A twin is the record below)",
                      depth, u(key), u(want), ra ? "seq" : "none_in_trace");
        if (ra) {
            rec_line(md, "a_signaller", *ra, now);
            // B's record of the same application submit (the next record after A's on the same application queue).
            Store& st = store();
            for (uint64_t s = ra->seq + 1; s < st.next && s < ra->seq + 64; ++s) {
                const Rec* r = rec_by_seq(s);
                if (r && r->dev == 1 && r->qa == ra->qa && ra->qa) {
                    rec_line(md, "its_b_half", *r, now);
                    break;
                }
            }
        }
        return;
    }
    rec_line(md, "b_signaller", *rb, now);
    bool any = false;
    for (uint32_t k = 0; k < rb->nw; ++k) {
        const Op& o = rb->w[k];
        if (!o.tl) continue;
        auto it = store().sems.find(o.key);
        const Now nv = value_now(md, it == store().sems.end() ? nullptr : &it->second, 1);
        if (nv.known && nv.v >= o.v) continue;
        any = true;
        chain(md, o.key, o.v, now, depth + 1, seen);
    }
    if (!any) {
        // Its waits are all met (or unknown): the record ahead of it on the same B queue is what holds it.
        const Rec* prev = nullptr;
        Store& st = store();
        for (uint64_t s = rb->seq - 1; s > 0 && rb->seq - s < kRing; --s) {
            const Rec* r = rec_by_seq(s);
            if (!r) break;
            if (r->dev == 1 && r->q == rb->q) {
                prev = r;
                break;
            }
        }
        (void)st;
        WDB_LOG_ERROR("MIRROR_B_STALL verdict depth=%d key=0x%llx want=%llu b_signal=seq%llu waits_met=1 (B was given the signal and its waits are reached: the "
                      "queue is held by earlier work)",
                      depth, u(key), u(want), u(rb->seq));
        if (prev) rec_line(md, "ahead_on_queue", *prev, now);
    }
}
}  // namespace

void dump(MDev& md, const char* why, const char* what, const Wrapped* sem, uint64_t want, uint64_t have, bool no_locks) {
    if (!on()) return;
    bool f = false;
    if (!g_dumped.compare_exchange_strong(f, true)) return;
    // Before store().mu (job_mu is taken outside it), and only from a caller that holds no layer lock (b_fail may run under job_mu).
    const int64_t jobs = no_locks && md.afr ? static_cast<int64_t>(afr::dsync::jobs_in_flight(md)) : -1;
    Store& st = store();
    std::lock_guard<std::mutex> lk(st.mu);
    const uint64_t now = mono_ns();
    const uint64_t frame = md.afr ? md.afr->frame.load(std::memory_order_relaxed) : 0;
    WDB_LOG_ERROR("MIRROR_B_STALL head why=%s what=%s sem=0x%llx want=%llu b_has=%llu frame=%llu records=%llu sems=%zu b_usable=%d", why, what,
                  u(reinterpret_cast<uint64_t>(sem)), u(want), u(have), u(frame), u(st.next - 1), st.sems.size(), md.b_usable() ? 1 : 0);
    if (sem) {
        std::unordered_set<uint64_t> seen;
        chain(md, reinterpret_cast<uint64_t>(sem), want, now, 0, &seen);
    }
    // Each queue's last records (both devices).
    std::vector<std::pair<uint64_t, uint8_t>> qs;
    for (uint64_t s = st.next - 1; s > 0 && st.next - s <= kRing; --s) {
        const Rec* r = rec_by_seq(s);
        if (!r) break;
        if (!r->q) continue;
        const std::pair<uint64_t, uint8_t> k{r->q, r->dev};
        if (std::find(qs.begin(), qs.end(), k) == qs.end()) qs.push_back(k);
        if (qs.size() >= 16) break;
    }
    for (const auto& k : qs) {
        uint32_t n = 0;
        const Rec* last[6] = {};
        for (uint64_t s = st.next - 1; s > 0 && st.next - s <= kRing && n < 6; --s) {
            const Rec* r = rec_by_seq(s);
            if (!r) break;
            if (r->q == k.first && r->dev == k.second) last[n++] = r;
        }
        for (uint32_t i = n; i-- > 0;) rec_line(md, "queue_tail", *last[i], now);
    }
    // Waits given to a device before their signal (newest kWbs), with whether that device has reached them now.
    const uint32_t from = st.nwbs > kWbs ? st.nwbs - kWbs : 0;
    uint32_t open = 0;
    for (uint32_t i = from; i < st.nwbs; ++i) {
        const Wbs& e = st.wbs[i % kWbs];
        auto it = st.sems.find(e.key);
        const Now nv = value_now(md, it == st.sems.end() ? nullptr : &it->second, e.dev);
        const bool reached = nv.known && nv.v >= e.v;
        const uint64_t given = it == st.sems.end() ? 0 : it->second.max[e.dev];
        if (reached && given >= e.v) continue;
        if (++open > 24) break;
        WDB_LOG_ERROR("MIRROR_B_STALL wbs seq=%llu dev=%c q=0x%llx key=0x%llx want=%llu given=%llu now=%s%llu age_ms=%llu", u(e.seq), e.dev ? 'B' : 'A', u(e.q), u(e.key),
                      u(e.v), u(given), nv.known ? "" : "?", u(nv.v), u((now - e.t) / 1000000));
    }
    for (int i = 0; i < kWaitSlots; ++i) {
        const uint64_t t = g_slots[i].tid.load(std::memory_order_acquire);
        if (!t) continue;
        const char* w = g_slots[i].what.load(std::memory_order_relaxed);
        WDB_LOG_ERROR("MIRROR_B_STALL waiting tid=%llu in=%s obj=0x%llx for_ms=%llu", u(t), w ? w : "?", u(g_slots[i].obj.load(std::memory_order_relaxed)),
                      u((now - g_slots[i].since.load(std::memory_order_relaxed)) / 1000000));
    }
    if (jobs >= 0) WDB_LOG_ERROR("MIRROR_B_STALL jobs in_flight=%lld", static_cast<long long>(jobs));
    else WDB_LOG_ERROR("MIRROR_B_STALL jobs in_flight=?");
    WDB_LOG_ERROR("MIRROR_B_STALL end");
    log::flush();
}

}  // namespace wdb::mirror::btrace
