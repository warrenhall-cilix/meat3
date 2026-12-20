// WDB_B_TRACE (diagnostics, off by default): a bounded trace of every queue operation the layer makes on A and B (the
// application's submits as each device got them, the layer's own submits, host signals) and of the threads inside a layer
// wait, so that when B stops reaching a timeline value (MIRROR_B_DEGRADED reason=b_lag_timeout) the layer says why, once:
// the MIRROR_B_STALL lines (docs/MIRROR_LOG_FORMAT.md). Off: every hook is one relaxed load of a global flag.
#pragma once

#include <vulkan/vulkan.h>

#include <atomic>
#include <cstdint>

namespace wdb::mirror {
struct MDev;
struct Wrapped;

namespace btrace {

extern std::atomic<bool> g_on;
inline bool on() { return g_on.load(std::memory_order_relaxed); }

// From the instance's config: WDB_B_TRACE (bool), WDB_TEST_B_TRACE_DUMP_AT (a frame number: dump there once, 0 = never).
void configure(bool enabled, uint64_t dump_at_frame);

// The application's vkQueueSubmit* as device d got it (d == 1: the semaphores B has; `issued` false: B's half was not sent,
// `why` says why). kind 0: VkSubmitInfo, else VkSubmitInfo2. route: afr::Route as uint8 (0 mirror, 1 owner A, 2 owner B).
// pre_ns: the time the call spent in the layer before this device's driver call (CPU waits of the layer included).
void app_submit(MDev& md, uint32_t d, VkQueue app_queue, VkQueue dev_queue, int kind, uint32_t n, const void* subs, uint8_t route, uint32_t cbs_sent,
                uint32_t cbs_app, VkResult r, bool issued, const char* why, uint64_t pre_ns);
// vkQueueBindSparse on device d (the application's semaphores).
void app_bind_sparse(MDev& md, uint32_t d, VkQueue app_queue, VkQueue dev_queue, uint32_t n, const VkBindSparseInfo* infos, VkResult r);
// vkSignalSemaphore of the application on device d.
void app_host_signal(MDev& md, uint32_t d, const Wrapped* w, uint64_t value, VkResult r);
// The layer's own submit on device d (real handles). tag: a string literal naming the site.
void layer_submit(MDev& md, uint32_t d, VkQueue q, const char* tag, uint32_t n, const VkSubmitInfo* si, VkResult r);
// The layer's own vkSignalSemaphore on device d (real handle).
void layer_host_signal(MDev& md, uint32_t d, VkSemaphore s, uint64_t value, const char* tag, VkResult r);
// vkGetSemaphoreCounterValue's B lag watch, every poll of a semaphore B has: what A and B had, and the lag timer's start in force
// after the poll (0: not armed).
void lag_poll(const Wrapped* w, uint64_t va, uint64_t vb, uint64_t armed_ns);
// vkDestroySemaphore: its handles are no longer queried.
void forget(const Wrapped* w);
// A present ended frame `frame` (the test knob's dump point).
void on_frame(MDev& md, uint64_t frame);

// Once per process: the MIRROR_B_STALL lines. sem / want / have: the semaphore B did not reach (null when not a semaphore).
// no_locks: the caller holds no lock of the layer (the dependency jobs are then counted under their own mutex; else not).
void dump(MDev& md, const char* why, const char* what, const Wrapped* sem, uint64_t want, uint64_t have, bool no_locks = false);

// A thread inside a layer wait (RAII). what / obj: string literal and a handle (0: none).
struct WaitMark {
    int slot = -1;
    WaitMark(const char* what, uint64_t obj);
    ~WaitMark();
    WaitMark(const WaitMark&) = delete;
    WaitMark& operator=(const WaitMark&) = delete;
};

}  // namespace btrace
}  // namespace wdb::mirror
