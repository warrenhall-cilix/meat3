// Dependency recon (Stage 2b P5, ARCH D6, WDB_AFR_REPORT): the layer side. The pure model is dep_logic.h, the tracker
// dep_track.h, the line formats dep_report.h; the record hooks the generated code calls are generated/dep_hooks.h
// (dep_record.cpp). This header is what the hand-written mirror files call: knobs, device lifetime, the recording's log, the
// object registry, submit, present and the application's waits. docs/AFR.md "Dependency recon"; the interface as specified:
// docs/stage2b/P5-recon.wave1.md section 3.
//
// Observe only (F15): nothing here changes a Vulkan call, an argument, a result, an ordering or a MIRROR_STATS / AFR_STATS
// value, and nothing calls device B (invariant 22 does not apply). The one extra Vulkan call is A's read-only
// vkGetImageMemoryRequirements in vkCreateImage while the recon is on. Every entry point returns at once when the device has
// no tracker (MDev::dep null: WDB_AFR_REPORT unset or 0) and is wrapped in guard_void (invariant 16).
#pragma once

#include <vulkan/vulkan.h>

#include <cstdint>

#include "layer/mirror/dep_logic.h"

namespace wdb {
class Config;
}

namespace wdb::mirror {
struct MDev;
struct CbState;
struct Wrapped;

namespace dep {
struct FrameEnd;

// mirror/instance.cpp: the WDB_AFR_REPORT* knobs (each malformed value: one WARN in parse_options' wording).
Options options_from(const Config& cfg);
// WDB_MODE=recon with WDB_AFR_REPORT set: AFR_DEP_INIT state=off reason=mode (critique item 10); nothing else.
void recon_mode_device(uint32_t dev_index, const Config& cfg);

// device.cpp: after afr::device_created (AFR_DEP_INIT); before the device goes (AFR_DEP_TOTAL why=destroy, the table, AFR_DEP_FEND).
void device_created(MDev& md);
void device_destroying(MDev& md);
// device.cpp, right before the MDev is freed: frees MDev::fend (P8 token site's detection; kept for the final AFR_GATE line).
void device_free(MDev& md);

// cmdbuf.cpp: a recording begins / ends; the command buffer is freed (also with its pool). The recording thread only.
void log_begin(MDev& md, CbState* st, bool secondary, bool render_pass_continue);
void log_end(CbState* st);
void log_free(CbState* st);
// Ruling 60: A's pass noted a buffer-write reason (afr::kWhyBuf*) in a command buffer with an access log: the Stage 2a breakdown bit.
void note_bufw(CbState* st);
// objects.cpp hw_vkCmdPushDescriptorSetWithTemplate*: counted (push_tmpl), not decoded (spec section 3.2).
void note_push_template(VkCommandBuffer cb);

// The object registry (create / bind / name paths). `w` is the new object's wrapper.
void on_memory(MDev& md, Wrapped* w, uint64_t id, uint64_t size, uint32_t type_index, bool host_read);
void on_image(MDev& md, Wrapped* w, const VkImageCreateInfo* ci);
void on_buffer(MDev& md, Wrapped* w, VkDeviceSize size);
void on_bind_buffer(MDev& md, const Wrapped* buf, const Wrapped* mem, VkDeviceSize off);
void on_swapchain_images(MDev& md, const VkImage* images, uint32_t n);
void on_name(MDev& md, VkObjectType type, uint64_t handle, const char* name);

// sync.cpp submit_impl, after the route is known and after Stage 2b P4's results plan, before the device loop: applies each
// command buffer's log in batch order, then notes the fence and the timeline signals (frames in flight, frame-end detection).
// kind: 0 = VkSubmitInfo, else VkSubmitInfo2. p4_both: P4's decision per submitted command buffer, in the same order
// (afr::ResPlan::both: kP4Both | afr::kWhy* forcing bits), or null (no results plan: Stage 2a's record-time kCbBoth counts).
inline constexpr uint32_t kP4Both = 1u << 31;  // above every afr::kWhy* bit (afr_results_logic.h kWhyBits <= 31)
// queue: the application's queue (an opaque key for ruling 56's proof; null: unknown).
void on_submit(MDev& md, int kind, uint32_t n, const void* subs, VkFence fence, const uint32_t* p4_both = nullptr, const void* queue = nullptr);
// The application's vkQueuePresentKHR, before anything else of it: closes the frame and logs AFR_DEP (and the periodic totals).
void on_present(MDev& md);
// After A's success results of the application's waits. blocked: the wait did not return at once (more than 100 us).
void on_fences_done(MDev& md, const VkFence* fences, uint32_t n, bool wait_all, bool blocked);
void on_semaphores_reached(MDev& md, const VkSemaphoreWaitInfo* info, bool blocked);
void on_counter_value(MDev& md, VkSemaphore sem, uint64_t value);

// Stage 2b P8 token site: the frame-end detection (Tracker::frame_end) from MDev::fend when there is one (the detection made by
// device_created whenever afr::gate_wants_token, with or without the recon; fed by on_submit, on_present and
// on_semaphores_reached, nothing else), else from the recon's tracker. false while nothing meets the rule.
bool frame_end_of(const MDev& md, FrameEnd* out);
// The id the detection gives a thread (FrameEnd::sig_tid / waiter_tid).
uint64_t thread_id();

// The layer's own CPU time in a submit / present call (submit_us, submit_b_us, present_us): constructed at the call's entry,
// driver(d, ns) for each forwarded driver call, the destructor charges the rest. Nothing when the device has no tracker.
class CallClock {
public:
    CallClock(const MDev& md, bool present);
    ~CallClock();
    void driver(uint32_t d, uint64_t ns) { drv_[d ? 1 : 0] += ns; }
    bool on() const { return t_ != nullptr; }
    CallClock(const CallClock&) = delete;
    CallClock& operator=(const CallClock&) = delete;

private:
    void* t_ = nullptr;  // dep::Tracker*
    bool present_ = false;
    uint64_t t0_ = 0, drv_[2] = {0, 0};
};

}  // namespace dep
}  // namespace wdb::mirror
