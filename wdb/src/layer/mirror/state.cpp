// Mirror mode: the runtime hooks the generated code calls (mirror_device, mirror_queue, cb_state), the global
// tables behind them, and the B-failure policy (WDB_B_FAIL).
#include "layer/mirror/state.h"

#include <time.h>

#include "generated/enum_strings.h"

namespace wdb::mirror {

CbMap<CbEntry>& cb_map() {
    static CbMap<CbEntry>* m = new CbMap<CbEntry>;  // leaked: the application may call in after static destruction
    return *m;
}
SlabPool<CbEntry, 512>& cb_slab() {
    static auto* p = new SlabPool<CbEntry, 512>;
    return *p;
}
SlabPool<DescSetExt, 1024>& descset_slab() {
    static auto* p = new SlabPool<DescSetExt, 1024>;
    return *p;
}
Stats& stats() {
    static Stats* s = new Stats;
    return *s;
}

uint64_t mono_ns() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
}

void note_arena() {
    const uint64_t hw = thread_arena().high_water();
    std::atomic<uint64_t>& g = stats().arena_hwm;
    uint64_t cur = g.load(std::memory_order_relaxed);
    while (hw > cur && !g.compare_exchange_weak(cur, hw, std::memory_order_relaxed)) {
    }
}

MDev* md_of_device(VkDevice device) {
    if (!device) return nullptr;
    DeviceData* d = find_device(dispatch_key(device));
    return d ? d->mirror : nullptr;
}
MDev* md_of_queue(VkQueue q) { return md_of_device(reinterpret_cast<VkDevice>(q)); }  // a queue shares its device's dispatch key

bool find_queue(MDev& md, VkQueue a, QueueEntry* out) {
    std::lock_guard<wdb::UMutex> lk(md.qmu);
    for (const QueueEntry& e : md.queues) {
        if (e.a == a) {
            *out = e;
            return true;
        }
    }
    return false;
}

VkResult b_failed(MDev& md, const char* what, VkResult r, VkResult a_result, const char* reason, const char* object) {
    // chaos exec (3.8.1): under hetero every reason reads chaos_<what>; the policy is always degrade there (on_instance_created)
    std::string hreason;
    if (md.report.caps.hetero) {
        hreason = hetero::chaos_reason(reason ? reason : "b_error");
        reason = hreason.c_str();
    }
    const sync::BState cur = md.b_state();
    const sync::BState nxt = sync::after_b_failure(cur, md.fail_policy);
    if (nxt != cur) {
        g_b_degraded.store(true, std::memory_order_release);  // first: whoever sees the new B state also sees the flag (runtime.h b_call)
        md.bstate.store(static_cast<uint8_t>(nxt), std::memory_order_release);
        stats().b_failures.fetch_add(1, std::memory_order_relaxed);
        // One canonical line per transition: MIRROR_B_DEGRADED (policy degrade) or MIRROR_B_LOST (policy lost).
        if (nxt == sync::BState::Degraded) {
            sync::counters().degrade_events.fetch_add(1, std::memory_order_relaxed);
            WDB_LOG_ERROR("MIRROR_B_DEGRADED reason=%s what=%s object=%s vk=%s b_lag_ms=%llu", reason, what, object, gen::enum_name_VkResult(static_cast<int64_t>(r)),
                          static_cast<unsigned long long>(md.b_lag_ns / 1000000));
        } else {
            WDB_LOG_ERROR("MIRROR_B_LOST reason=%s what=%s object=%s vk=%s policy=%s b_lag_ms=%llu", reason, what, object, gen::enum_name_VkResult(static_cast<int64_t>(r)),
                          sync::to_string(md.fail_policy), static_cast<unsigned long long>(md.b_lag_ns / 1000000));
        }
    }
    return sync::result_after_b_failure(nxt, a_result);
}

// ---- hooks declared in runtime.h --------------------------------------------------------------------

bool hetero_b_failed(const MirrorDevice* md, uint32_t cmd_id, VkResult rb, bool create) {
    auto* m = const_cast<MDev*>(static_cast<const MDev*>(md));
    if (!m || !m->hetero) return false;
    const char* name = cmd_id < kMirrorCmdCount ? kMirrorCmdNames[cmd_id] : "?";
    (void)b_failed(*m, name, rb, VK_SUCCESS, create ? "chaos_create" : "chaos_action");
    return true;
}

const MirrorDevice* mirror_device(VkDevice a) { return md_of_device(a); }

bool mirror_queue(VkQueue a, QueueRef* out) {
    MDev* md = md_of_queue(a);
    if (!md) return false;
    QueueEntry e;
    if (!find_queue(*md, a, &e)) return false;
    out->md = md;
    out->q[0] = a;
    out->q[1] = e.b;
    return true;
}

CbState* cb_state(VkCommandBuffer a) { return cb_map().find(reinterpret_cast<uintptr_t>(a)); }

}  // namespace wdb::mirror
