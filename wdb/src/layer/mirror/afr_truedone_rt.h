// AFR true completion times (WDB_AFR_TRUE_DONE, docs/AFR.md section 19.4): the runtime half. Statistics: afr_truedone.h.
// Every function is a no-op unless the knob is on and the device has a pacer (exec=owner, AFR on at creation): the default
// configuration runs none of this code beyond one pointer test per present.
#pragma once

#include <cstddef>
#include <cstdint>

#include <vulkan/vulkan.h>

namespace wdb::mirror {
struct MDev;
struct QueueEntry;
}  // namespace wdb::mirror

namespace wdb::mirror::afr::td {

struct Dev;

// afr::device_created, after the pacer is made: creates the fence pools and starts one watcher thread per device. Logs
// AFR_TDONE_INIT (on or failed). Nothing when the knob is off or there is no pacer.
void device_created(MDev& md);
// The start of the application's vkQueuePresentKHR in afr mode (sync.cpp present_afr, after begin_present): an empty batch
// with a fence of the pool on the queue of the device that owns the frame (A: the application's present queue under its aq;
// B: the matching B queue under its bq lock), handed to that device's watcher. `owner` 1 = B.
void on_present(MDev& md, const QueueEntry& qe, VkQueue queue_a, uint8_t owner, uint64_t frame, uint64_t t_call, uint64_t t_kick);
// Review F10, sync.cpp submit_impl under an owner route (one pointer test when off): a submit carrying render work for device
// `owner` (1 = B) on application queue `queue`; the frame's fence goes to the last such queue (fence_queue, afr_truedone.h).
void on_submit(MDev& md, VkQueue queue, uint8_t owner, int kind, uint32_t n, const void* subs);
// The present thread saw a B frame's copy-in fence signalled at t (the image complete on A).
void on_b_image(MDev& md, uint64_t frame, uint64_t t);
// afr::before_device_destroy, after the present thread stopped: the watchers stop and are joined.
void stop(MDev& md);
// afr::device_destroying (B drained or out of use): the fences go (B's only while B is usable; else they are left to B).
void destroy(MDev& md);
// afr::device_free: the object.
void dev_free(MDev& md);
// AFR_PACE's appended td_* fields (" td=0" when off).
int format_fields(char* buf, size_t cap, const MDev& md);

}  // namespace wdb::mirror::afr::td
