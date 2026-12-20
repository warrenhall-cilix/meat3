// Ruling 60 (docs/AFR.md 5.4 and 18.5): the registry of buffers a shader may write through a storage buffer descriptor. Two
// readers: the dependency audit compares the largest of them between A and B (afr_audit.cpp, WDB_AFR_AUDIT), and the dependency
// report names them at device destroy (AFR_BUFW_BUF, WDB_AFR_REPORT). Nothing is registered unless one of the two is on for some
// device (g_bufreg, runtime.h).
//
// A buffer is registered at vkCreateBuffer when its usage has STORAGE_BUFFER (its size, an id), and marked written when a storage
// buffer descriptor that names it is written (vkUpdateDescriptorSets, the template form, push descriptors) at a binding no reflected
// pipeline has proven read-only (writable, or not reflected yet). Storage texel buffers are not registered (a buffer view would have
// to be resolved to its buffer); buffers written only through device addresses are not either.
//
// The dependency audit copies only buffers created with TRANSFER_SRC (the layer adds no usage); a picked buffer is busy until unpick,
// and vkDestroyBuffer waits for that before the real handles go (wrapped_dep_destroy_pre, review F7).
#pragma once

#include <vulkan/vulkan.h>

#include <cstddef>
#include <cstdint>

namespace wdb::mirror {
struct MDev;
struct Wrapped;

namespace afr::bufreg {

// How a registered buffer is written (AFR_BUFW_BUF how=, AFR_AUDIT_BUF how=).
enum class How : uint8_t { None = 0, StorageUnknown = 1, StorageWritable = 2 };
inline const char* to_string(How h) { return h == How::StorageWritable ? "storage_rw" : h == How::StorageUnknown ? "storage_unknown" : "none"; }

// dep.cpp / afr.cpp at device creation: the audit or the report is on for this device (sets g_bufreg, process-wide, never cleared).
void enable();
// memory.cpp hw_vkCreateBuffer: a buffer with STORAGE_BUFFER usage (only while g_bufreg).
void on_buffer(MDev& md, Wrapped* w, VkDeviceSize size, VkBufferUsageFlags usage);
// A storage buffer descriptor naming `buf` written at a binding whose writability is `rw` (runtime.h bufreg_storage_slow).
void note_storage(const Wrapped* buf, bool writable_known);
// dep.cpp wrapped_dep_free: the wrapper is released.
void forget(const Wrapped* w);

// One buffer picked for the audit.
struct Pick {
    const Wrapped* w = nullptr;
    uint64_t size = 0;
    uint32_t id = 0;
    How how = How::None;
};
// The written buffers of `md` in device-local memory on both devices (not upload class, not readback) that have TRANSFER_SRC usage,
// largest first, at most `max_n` and `budget` bytes in total (a buffer larger than what is left is passed over). Returns the number
// written to `out`; each is busy (its vkDestroyBuffer waits) until unpick. *no_src (optional): written buffers left out for lacking
// TRANSFER_SRC.
size_t pick(const MDev& md, uint64_t budget, uint32_t max_n, Pick* out, uint32_t* no_src = nullptr);
void unpick(const Pick* p, size_t n);
// vkDestroyBuffer, before the real handles go: waits while the buffer is picked, and keeps it from being picked again.
void destroy_pre(const Wrapped* w);
// AFR_BUFW_BUF lines at device destroy (WDB_AFR_REPORT): the `top` largest written buffers of `md`, then AFR_BUFW_BUFS with the totals.
void log_report(const MDev& md, uint32_t top);
// Device destroy: entries of `md` go.
void device_destroying(const MDev& md);

}  // namespace afr::bufreg
}  // namespace wdb::mirror
