// AFR Stage 2b transport: the device's rung. Prerequisite queries, the functional self-test of every shared rung at or
// below the cap (a pattern written through one device is read back through the other, both directions, two slots), the
// decision (topology.cpp decide_xfer_rung), the AFR_XFER* lines and the WDB_TEST_XFER_BENCH timing. Interface: xfer.h;
// design: docs/stage2b/P2-transport.md section 6 with the critique's corrections 2 and 8.
//
// All of this runs inside vkCreateDevice (afr::device_created), before the MDev is published and before the application
// can reach any queue of the new device: the layer's submits here cannot race an application thread, so no A queue mutex
// is taken (critique 8; DECISIONS 12 gives invariant 9 its written exception). B submits still take B's queue mutex and
// re-check b_usable() under it, as every layer B submit does. Every wait is bounded.
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <new>
#include <string>
#include <vector>

#include "common/log.h"
#include "generated/enum_strings.h"
#include "common/content_gen.h"
#include "layer/mirror/icd.h"
#include "layer/mirror/state.h"
#include "layer/mirror/xfer.h"
#include "layer/mirror/xfer_internal.h"

namespace wdb::mirror::xfer {
namespace {

constexpr uint64_t kSelftestCapNs = 2000ull * 1000 * 1000;  // a self-test wait: min(2 s, WDB_WAIT_LIMIT_MS)
constexpr uint64_t kBenchBudgetNs = 30000ull * 1000 * 1000;  // the whole bench
constexpr uint32_t kBenchWarm = 5, kBenchRuns = 60;
constexpr VkExtent2D kSelftestExtent{67, 33};  // 8844 bytes in RGBA8: not a page multiple, odd row length
// Ruling 50 (a): the blocking test's unrelated job on the other device: copies inside one device-local buffer, sized to
// about kJobTargetNs (calibrated per device); a job shorter than kJobMinNs cannot tell (block_verdict Unknown).
constexpr VkDeviceSize kJobBytes = 8ull << 20;  // two halves of 4 MiB
constexpr uint64_t kJobTargetNs = 6ull * 1000 * 1000, kJobMinNs = 3ull * 1000 * 1000;
constexpr uint32_t kJobCalReps = 16, kJobMaxReps = 8192;

unsigned long long u(uint64_t v) { return static_cast<unsigned long long>(v); }
const char* res_name(VkResult r) {
    const char* s = gen::enum_name_VkResult(static_cast<int64_t>(r));
    return s ? s : "?";
}

// ---- prerequisite queries ----------------------------------------------------------------------------------------------

PFN_vkGetPhysicalDeviceExternalBufferProperties ext_buf_fn(const VkuInstanceDispatchTable& t) {
    return t.GetPhysicalDeviceExternalBufferProperties ? t.GetPhysicalDeviceExternalBufferProperties : t.GetPhysicalDeviceExternalBufferPropertiesKHR;
}
// `p`: what the instance allows (A: InstanceState::a_props2; B's own instance: Auto).
PFN_vkGetPhysicalDeviceProperties2 props2_fn(const VkuInstanceDispatchTable& t, Props2 p) {
    return props2_pick(t.GetPhysicalDeviceProperties2, t.GetPhysicalDeviceProperties2KHR, p);
}
// The external-memory features of `ht` for TRANSFER_SRC|TRANSFER_DST buffers (0 when the query is missing).
VkExternalMemoryProperties ext_buf_props(PFN_vkGetPhysicalDeviceExternalBufferProperties fn, VkPhysicalDevice pd, VkExternalMemoryHandleTypeFlagBits ht) {
    VkPhysicalDeviceExternalBufferInfo bi{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_BUFFER_INFO, nullptr, 0,
                                          VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, ht};
    VkExternalBufferProperties p{VK_STRUCTURE_TYPE_EXTERNAL_BUFFER_PROPERTIES, nullptr, {}};
    if (fn) fn(pd, &bi, &p);
    return p.externalMemoryProperties;
}
// minImportedHostPointerAlignment (0 = unknown). The same query as memory.cpp mem_device_created's host_align lambda.
uint64_t query_host_align(const VkuInstanceDispatchTable& t, VkPhysicalDevice pd, Props2 p) {
    auto fn = props2_fn(t, p);
    if (!fn) return 0;
    VkPhysicalDeviceExternalMemoryHostPropertiesEXT h{};
    h.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT;
    VkPhysicalDeviceProperties2 p2{};
    p2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
    p2.pNext = &h;
    fn(pd, &p2);
    return h.minImportedHostPointerAlignment;
}
VkDeviceSize query_max_alloc(const VkuInstanceDispatchTable& t, VkPhysicalDevice pd, Props2 p) {
    auto fn = props2_fn(t, p);
    if (!fn) return 0;
    VkPhysicalDeviceMaintenance3Properties m3{};
    m3.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_3_PROPERTIES;
    VkPhysicalDeviceProperties2 p2{};
    p2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
    p2.pNext = &m3;
    fn(pd, &p2);
    return m3.maxMemoryAllocationSize;
}

// ---- the self-test's and the bench's objects ---------------------------------------------------------------------------

struct Rig {  // one device's objects
    VkQueue q = VK_NULL_HANDLE;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cb = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkImage img = VK_NULL_HANDLE;
    VkDeviceMemory img_mem = VK_NULL_HANDLE;
    VkBuffer pat = VK_NULL_HANDLE;  // producer: upload source; consumer: readback target (self-test only)
    VkDeviceMemory pat_mem = VK_NULL_HANDLE;
    uint8_t* pat_map = nullptr;
    bool pat_coherent = true;
    bool pending = false;  // submitted and not seen finished: never destroyed directly
    // Ruling 50 (a): the blocking test's job (only when the test runs: two physical devices).
    VkCommandBuffer job_cb = VK_NULL_HANDLE;
    VkFence job_fence = VK_NULL_HANDLE;
    VkBuffer job = VK_NULL_HANDLE;
    VkDeviceMemory job_mem = VK_NULL_HANDLE;
    bool job_pending = false;
};
struct Bench {
    MDev* md = nullptr;
    uint32_t family_d[2] = {0, 0};  // the queue family of each device's rig (B's: mapped under a chaos pair, docs/CHAOS_EXEC.md 3.6.6)
    VkFormat format = VK_FORMAT_R8G8B8A8_UNORM;
    VkExtent2D extent{};
    VkDeviceSize bytes = 0;  // the image, tightly packed
    Rig d[2];
    uint64_t wait_ns = 0;
    bool b_timed_out = false;
    // Ruling 50 (a): transfer() submits the job of device 1 - V right before V's step: job_stage 0 = before the producer's
    // submit, 1 = before the consumer's, -1 = no job. job_ns: the job's completion seen, from V's submit.
    int job_stage = -1;
    uint64_t job_ns = 0;
    // Ruling 58 (the pack self-test and bench): the producer uploads `src` instead of the byte pattern (every transfer when
    // `upload_always`), the consumer's readback is compared with `want`, and `after_host` sees the slot after the host step
    // (false: the step "stream").
    const uint8_t* src = nullptr;
    const uint8_t* want = nullptr;
    bool upload_always = false;
    bool (*after_host)(void* ctx, Channel& ch, uint32_t slot) = nullptr;
    void* after_ctx = nullptr;
};

uint32_t pick_any(const VkPhysicalDeviceMemoryProperties& mp, uint32_t bits, VkMemoryPropertyFlags prefer) {
    for (int strict = 1; strict >= 0; --strict)
        for (uint32_t i = 0; i < mp.memoryTypeCount && i < 32; ++i) {
            if (!type_ok(mp, bits, i)) continue;
            if (strict && (mp.memoryTypes[i].propertyFlags & prefer) != prefer) continue;
            return i;
        }
    return UINT32_MAX;
}

// The objects of one device. nullptr: done; else the step (*r). B: the caller gated and holds BSanctioned.
const char* make_rig(MDev& md, Dev& xd, Bench& b, uint32_t d, VkQueue q, bool with_pattern, bool with_job, VkResult* r) {
    Rig& g = b.d[d];
    g.q = q;
    const VkuDeviceDispatchTable* t = dtab(&md, d);
    const VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, b.family_d[d]};
    if ((*r = t->CreateCommandPool(md.dev[d], &pci, nullptr, &g.pool)) != VK_SUCCESS) return "objects";
    const VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, g.pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    if ((*r = t->AllocateCommandBuffers(md.dev[d], &ai, &g.cb)) != VK_SUCCESS) return "objects";
    // Dispatchable objects made below the loader: A's get the loader's dispatch pointer (HUD H7), B's the ICD stub (icd.h).
    if (d == 0) {
        if ((*r = md.data->set_loader_data(md.dev[0], g.cb)) != VK_SUCCESS) return "objects";
    } else {
        prepare_icd_dispatchable(g.cb);
    }
    const VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, 0};
    if ((*r = t->CreateFence(md.dev[d], &fci, nullptr, &g.fence)) != VK_SUCCESS) return "objects";
    VkImageCreateInfo ici{};
    ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = b.format;
    ici.extent = {b.extent.width, b.extent.height, 1};
    ici.mipLevels = 1;
    ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if ((*r = t->CreateImage(md.dev[d], &ici, nullptr, &g.img)) != VK_SUCCESS) return "objects";
    VkMemoryRequirements mr{};
    t->GetImageMemoryRequirements(md.dev[d], g.img, &mr);
    const uint32_t it = pick_any(xd.mem[d], mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (it == UINT32_MAX) {
        *r = VK_ERROR_FEATURE_NOT_PRESENT;
        return "objects";
    }
    const VkMemoryAllocateInfo iai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, mr.size, it};
    if (d == 1 && !hetero::b_alloc_admit(md, mr.size, "afr_xfer_test")) {  // chaos exec: B's budget (3.8.3)
        *r = VK_ERROR_OUT_OF_DEVICE_MEMORY;
        return "b_budget";
    }
    if ((*r = t->AllocateMemory(md.dev[d], &iai, nullptr, &g.img_mem)) != VK_SUCCESS) return "objects";
    if (d == 1) hetero::b_alloc_done(md, g.img_mem, mr.size);
    if ((*r = t->BindImageMemory(md.dev[d], g.img, g.img_mem, 0)) != VK_SUCCESS) return "objects";
    if (with_job) {
        if ((*r = t->AllocateCommandBuffers(md.dev[d], &ai, &g.job_cb)) != VK_SUCCESS) return "job";
        if (d == 0) {
            if ((*r = md.data->set_loader_data(md.dev[0], g.job_cb)) != VK_SUCCESS) return "job";
        } else {
            prepare_icd_dispatchable(g.job_cb);
        }
        if ((*r = t->CreateFence(md.dev[d], &fci, nullptr, &g.job_fence)) != VK_SUCCESS) return "job";
        const VkBufferCreateInfo jci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, nullptr, 0, kJobBytes,
                                     VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, nullptr};
        if ((*r = t->CreateBuffer(md.dev[d], &jci, nullptr, &g.job)) != VK_SUCCESS) return "job";
        VkMemoryRequirements jr{};
        t->GetBufferMemoryRequirements(md.dev[d], g.job, &jr);
        const uint32_t jt = pick_any(xd.mem[d], jr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (jt == UINT32_MAX) {
            *r = VK_ERROR_FEATURE_NOT_PRESENT;
            return "job";
        }
        const VkMemoryAllocateInfo jai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, jr.size, jt};
        if (d == 1 && !hetero::b_alloc_admit(md, jr.size, "afr_xfer_test")) {
            *r = VK_ERROR_OUT_OF_DEVICE_MEMORY;
            return "b_budget";
        }
        if ((*r = t->AllocateMemory(md.dev[d], &jai, nullptr, &g.job_mem)) != VK_SUCCESS) return "job";
        if (d == 1) hetero::b_alloc_done(md, g.job_mem, jr.size);
        if ((*r = t->BindBufferMemory(md.dev[d], g.job, g.job_mem, 0)) != VK_SUCCESS) return "job";
    }
    if (!with_pattern) return nullptr;
    const VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, nullptr, 0, b.bytes,
                                 VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, nullptr};
    if ((*r = t->CreateBuffer(md.dev[d], &bci, nullptr, &g.pat)) != VK_SUCCESS) return "objects";
    t->GetBufferMemoryRequirements(md.dev[d], g.pat, &mr);
    const uint32_t bt = pick_staging_type(xd.mem[d], mr.memoryTypeBits, true);
    if (bt == UINT32_MAX) {
        *r = VK_ERROR_FEATURE_NOT_PRESENT;
        return "objects";
    }
    g.pat_coherent = (xd.mem[d].memoryTypes[bt].propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
    const VkMemoryAllocateInfo bai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, mr.size, bt};
    if (d == 1 && !hetero::b_alloc_admit(md, mr.size, "afr_xfer_test")) {
        *r = VK_ERROR_OUT_OF_DEVICE_MEMORY;
        return "b_budget";
    }
    if ((*r = t->AllocateMemory(md.dev[d], &bai, nullptr, &g.pat_mem)) != VK_SUCCESS) return "objects";
    if (d == 1) hetero::b_alloc_done(md, g.pat_mem, mr.size);
    if ((*r = t->BindBufferMemory(md.dev[d], g.pat, g.pat_mem, 0)) != VK_SUCCESS) return "objects";
    void* p = nullptr;
    if ((*r = t->MapMemory(md.dev[d], g.pat_mem, 0, VK_WHOLE_SIZE, 0, &p)) != VK_SUCCESS || !p) {
        if (*r == VK_SUCCESS) *r = VK_ERROR_MEMORY_MAP_FAILED;
        return "objects";
    }
    g.pat_map = static_cast<uint8_t*>(p);
    return nullptr;
}

// A: destroyed directly, or leaked when a submit may still use them. B: through b_release (invariant 22; a pending B
// submit after a degrade waits there until B is idle, or goes with B).
void free_rig(MDev& md, Bench& b) {
    Rig& a = b.d[0];
    if (a.pending || a.job_pending) {
        WDB_LOG_WARN("AFR_XFER_LEAK dev=D%u client=selftest side=A slots=0 bytes=%llu reason=busy (an A wait timed out: its objects are leaked)",
                     dev_index(md), u(b.bytes));
    } else {
        const VkuDeviceDispatchTable& t = *md.tab[0];
        if (a.pool) t.DestroyCommandPool(md.dev[0], a.pool, nullptr);
        if (a.fence) t.DestroyFence(md.dev[0], a.fence, nullptr);
        if (a.img) t.DestroyImage(md.dev[0], a.img, nullptr);
        if (a.img_mem) t.FreeMemory(md.dev[0], a.img_mem, nullptr);
        if (a.pat) t.DestroyBuffer(md.dev[0], a.pat, nullptr);
        if (a.pat_mem) t.FreeMemory(md.dev[0], a.pat_mem, nullptr);
        if (a.job_fence) t.DestroyFence(md.dev[0], a.job_fence, nullptr);
        if (a.job) t.DestroyBuffer(md.dev[0], a.job, nullptr);
        if (a.job_mem) t.FreeMemory(md.dev[0], a.job_mem, nullptr);
    }
    a = Rig{};
    Rig& g = b.d[1];
    if (md.tab[1]) {
        const VkuDeviceDispatchTable& t = *md.tab[1];
        // Oldest first is the order of these entries: the command pool (no FreeCommandBuffers on B), the fence, the image
        // before its memory, the buffer before its memory.
        if (g.pool) b_release_entry(md, deferred_destroy(t.DestroyCommandPool, g.pool, nullptr), false);
        if (g.fence) b_release_entry(md, deferred_destroy(t.DestroyFence, g.fence, nullptr), false);
        if (g.img) b_release_entry(md, deferred_destroy(t.DestroyImage, g.img, nullptr), false);
        hetero::b_alloc_free(md, g.img_mem);  // chaos exec: B's budget (no-op outside hetero or for a null handle)
        hetero::b_alloc_free(md, g.pat_mem);
        if (g.img_mem) b_release_entry(md, deferred_destroy(t.FreeMemory, g.img_mem, nullptr), false);
        if (g.pat) b_release_entry(md, deferred_destroy(t.DestroyBuffer, g.pat, nullptr), false);
        if (g.pat_mem) b_release_entry(md, deferred_destroy(t.FreeMemory, g.pat_mem, nullptr), false);
        hetero::b_alloc_free(md, g.job_mem);
        if (g.job_fence) b_release_entry(md, deferred_destroy(t.DestroyFence, g.job_fence, nullptr), false);
        if (g.job) b_release_entry(md, deferred_destroy(t.DestroyBuffer, g.job, nullptr), false);
        if (g.job_mem) b_release_entry(md, deferred_destroy(t.FreeMemory, g.job_mem, nullptr), false);
    }
    g = Rig{};
}

const char* setup(MDev& md, Dev& xd, Bench& b, VkQueue qa, VkQueue qb, bool with_pattern, VkResult* r, bool with_job = false) {
    const char* st = make_rig(md, xd, b, 0, qa, with_pattern, with_job, r);
    if (st) return st;
    if (!md.b_usable()) {
        *r = VK_ERROR_DEVICE_LOST;
        return "b_out_of_use";
    }
    const BSanctioned bs;  // gated above
    return make_rig(md, xd, b, 1, qb, with_pattern, with_job, r);
}

// The B degrade of a self-test or bench timeout: always degrade, whatever WDB_B_FAIL says (critique 8). The application
// has not seen the device yet, so a sticky VK_ERROR_DEVICE_LOST would make its first call fail although vkCreateDevice
// succeeded. Nothing else reads the MDev's policy before it is published.
void degrade_b(MDev& md, const char* what, VkFence f, VkResult r) {
    char obj[48];
    std::snprintf(obj, sizeof obj, "fence:0x%llx", u(reinterpret_cast<uintptr_t>(f)));
    const sync::FailPolicy keep = md.fail_policy;
    md.fail_policy = sync::FailPolicy::Degrade;
    (void)fail_b(md, what, obj, r == VK_TIMEOUT ? "selftest_timeout" : "b_error", r, VK_SUCCESS);
    md.fail_policy = keep;
}

// Submits device d's command buffer and waits for its fence (bounded by `limit`). *ns: submit to fence seen.
// B: under B's queue mutex with b_usable() re-checked; waits inside BSanctioned (gated before the submit).
// Submits `cb` on device d's rig queue with `fence` (no wait). B: under B's queue mutex with b_usable() re-checked.
VkResult submit_only(MDev& md, Bench& b, uint32_t d, VkCommandBuffer cb, VkFence fence, const char** step) {
    Rig& g = b.d[d];
    const VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &cb, 0, nullptr};
    if (d == 0) return md.tab[0]->QueueSubmit(g.q, 1, &si, fence);
    std::unique_lock<wdb::UTimedMutex> lk;  // bounded in afr mode (P1: b_queue_lock_timeout is D1)
    if (!b_queue_lock(md, g.q, &lk) || !md.b_usable()) {
        *step = "b_out_of_use";
        return VK_ERROR_DEVICE_LOST;
    }
    const BSanctioned bs;
    const afr::BWatch watch(md);  // a no-op until the present thread exists (it cannot, inside vkCreateDevice)
    return dtab(&md, 1)->QueueSubmit(g.q, 1, &si, fence);
}

// Waits for `fence` of device d (submitted; *pending set) bounded by `limit`, then resets it. A B timeout degrades B.
VkResult wait_reset(MDev& md, Bench& b, uint32_t d, VkFence fence, bool* pending, uint64_t limit) {
    const sync::BoundedResult w = sync::bounded_wait(mono_ns, limit, limit, [&](uint64_t slice) {
        const BSanctioned bs(d == 1);  // in flight: gated before the submit
        return dtab(&md, d)->WaitForFences(md.dev[d], 1, &fence, VK_TRUE, slice);
    });
    // Not counted in MIRROR_STATS wait_slices / wait_timeouts: those are the application's waits and Stage 2a's (F14, DECISIONS
    // 4); the self-test and the bench report their own outcome (AFR_XFER_SELFTEST, AFR_XFER_BENCH).
    if (w.result != VK_SUCCESS) {
        if (d == 1) {
            b.b_timed_out = true;
            degrade_b(md, "afr xfer selftest", fence, w.result);
        }
        return w.result;
    }
    *pending = false;
    if (d == 1 && !md.b_usable()) return VK_SUCCESS;  // degraded by now: the fence is not reset on B any more
    const BSanctioned bs(d == 1);
    return dtab(&md, d)->ResetFences(md.dev[d], 1, &fence);
}

// Submits device d's command buffer and waits for its fence (bounded by `limit`). *ns: submit to fence seen.
VkResult submit_wait(MDev& md, Bench& b, uint32_t d, uint64_t limit, uint64_t* ns, const char** step) {
    Rig& g = b.d[d];
    const uint64_t t0 = mono_ns();
    VkResult r = submit_only(md, b, d, g.cb, g.fence, step);
    if (r != VK_SUCCESS) return r;
    g.pending = true;
    r = wait_reset(md, b, d, g.fence, &g.pending, limit);
    *ns = mono_ns() - t0;
    return r;
}

// Ruling 50 (a): records device d's job: `reps` copies of one half of its job buffer into the other, each after the last.
VkResult record_job(MDev& md, Bench& b, uint32_t d, uint32_t reps) {
    Rig& g = b.d[d];
    const BSanctioned bs(d == 1);  // the caller gated B
    const VkuDeviceDispatchTable& t = *dtab(&md, d);
    const VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, 0, nullptr};
    VkResult r = t.BeginCommandBuffer(g.job_cb, &bi);
    if (r != VK_SUCCESS) return r;
    const VkBufferCopy rg{0, kJobBytes / 2, kJobBytes / 2};
    const VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT};
    for (uint32_t i = 0; i < reps; ++i) {
        if (i) t.CmdPipelineBarrier(g.job_cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
        t.CmdCopyBuffer(g.job_cb, g.job, g.job, 1, &rg);
    }
    return t.EndCommandBuffer(g.job_cb);
}

// Calibrates and records device d's job to about kJobTargetNs. false: the job could not be made or run (no blocking test).
bool prepare_job(MDev& md, Bench& b, uint32_t d, uint64_t limit) {
    Rig& g = b.d[d];
    if (!g.job_cb || (d == 1 && !md.b_usable())) return false;
    // Two passes: a short job first (its time is mostly submit overhead on a fast device), then one near the target.
    uint32_t reps = kJobCalReps;
    for (int pass = 0; pass < 2; ++pass) {
        if (d == 1 && !md.b_usable()) return false;
        if (record_job(md, b, d, reps) != VK_SUCCESS) return false;
        const char* st = nullptr;
        const uint64_t t0 = mono_ns();
        if (submit_only(md, b, d, g.job_cb, g.job_fence, &st) != VK_SUCCESS) return false;
        g.job_pending = true;
        if (wait_reset(md, b, d, g.job_fence, &g.job_pending, limit) != VK_SUCCESS) return false;
        const uint64_t per = std::max<uint64_t>(1, (mono_ns() - t0) / reps);
        reps = static_cast<uint32_t>(std::min<uint64_t>(kJobMaxReps, std::max<uint64_t>(kJobCalReps, kJobTargetNs / per)));
    }
    if (d == 1 && !md.b_usable()) return false;
    return record_job(md, b, d, reps) == VK_SUCCESS;
}

// Submits device d's job (transfer(): right before the other device's step).
bool start_job(MDev& md, Bench& b, uint32_t d) {
    Rig& g = b.d[d];
    if (d == 1 && !md.b_usable()) return false;
    const char* st = nullptr;
    if (submit_only(md, b, d, g.job_cb, g.job_fence, &st) != VK_SUCCESS) return false;
    g.job_pending = true;
    return true;
}

VkImageMemoryBarrier img_barrier(VkImage img, VkAccessFlags src, VkAccessFlags dst, VkImageLayout from, VkImageLayout to) {
    return VkImageMemoryBarrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, src, dst, from, to, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
                                img, VkImageSubresourceRange{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
}

uint8_t pattern_byte(size_t i, uint32_t slot, Dir dir) {
    return static_cast<uint8_t>((i * 131 + slot * 17 + static_cast<uint32_t>(dir) * 59 + 7) & 0xff);
}

struct Outcome {
    const char* step = nullptr;  // null: ok
    VkResult vk = VK_SUCCESS;
    uint64_t first_diff = UINT64_MAX;
    uint64_t produce_ns = 0, host_ns = 0, consume_ns = 0;
};

// One transfer through `ch` slot `slot` in the channel's direction. `check`: the self-test (upload a pattern on P, read it
// back on C, compare); else the bench (copies only). The slot is released on success, aborted on failure.
Outcome transfer(MDev& md, Bench& b, Channel& ch, uint32_t slot, bool check, uint64_t limit) {
    Outcome o;
    const Dir dir = xfer::dir(ch);
    const uint32_t P = producer(dir), C = consumer(dir);
    Rig& p = b.d[P];
    Rig& c = b.d[C];
    auto fail = [&](const char* step, VkResult r, uint8_t busy) {
        o.step = step;
        o.vk = r;
        abort_slot(ch, slot, busy);
        return o;
    };
    if (P == 1 || C == 1) {
        if (!md.b_usable()) return fail("b_out_of_use", VK_ERROR_DEVICE_LOST, kBusyNone);
    }
    const bool upload = check || (b.upload_always && b.src);
    if (upload) {
        if (b.src) std::memcpy(p.pat_map, b.src, static_cast<size_t>(b.bytes));
        else for (size_t i = 0; i < b.bytes; ++i) p.pat_map[i] = pattern_byte(i, slot, dir);
        if (!p.pat_coherent) {
            const VkMappedMemoryRange mr{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, nullptr, p.pat_mem, 0, VK_WHOLE_SIZE};
            const BSanctioned bs(P == 1);
            (void)dtab(&md, P)->FlushMappedMemoryRanges(md.dev[P], 1, &mr);
        }
    }
    const VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
    const VkBufferImageCopy reg{0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {b.extent.width, b.extent.height, 1}};
    // ---- producer ----
    {
        const BSanctioned bs(P == 1);  // gated above
        const VkuDeviceDispatchTable& t = *dtab(&md, P);
        VkResult r = t.BeginCommandBuffer(p.cb, &bi);
        if (r != VK_SUCCESS) return fail("p_record", r, kBusyNone);
        if (upload) {
            const VkImageMemoryBarrier to_dst = img_barrier(p.img, 0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            t.CmdPipelineBarrier(p.cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &to_dst);
            t.CmdCopyBufferToImage(p.cb, p.pat, p.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &reg);
            const VkImageMemoryBarrier to_src = img_barrier(p.img, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                                                            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            t.CmdPipelineBarrier(p.cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &to_src);
        } else {  // the bench measures the copies: the image is not rendered
            const VkImageMemoryBarrier to_src = img_barrier(p.img, 0, VK_ACCESS_TRANSFER_READ_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            t.CmdPipelineBarrier(p.cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &to_src);
        }
        const ImageUse use{p.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT,
                           VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT};
        if (!record_produce(ch, slot, t, p.cb, b.family_d[P], use)) {
            (void)t.EndCommandBuffer(p.cb);
            return fail("p_record", VK_ERROR_UNKNOWN, kBusyNone);
        }
        if ((r = t.EndCommandBuffer(p.cb)) != VK_SUCCESS) return fail("p_record", r, kBusyNone);
    }
    const char* st = "p_submit";
    bool job = false;
    uint64_t tv = 0;
    if (b.job_stage == 0) {  // ruling 50 (a): the consumer's job, then the producer's step
        if (!start_job(md, b, C)) return fail("job", VK_ERROR_UNKNOWN, kBusyNone);
        job = true;
        tv = mono_ns();
    }
    VkResult r = submit_wait(md, b, P, limit, &o.produce_ns, &st);
    if (job) {
        const VkResult jr = wait_reset(md, b, C, c.job_fence, &c.job_pending, limit);
        b.job_ns = mono_ns() - tv;
        if (jr != VK_SUCCESS && r == VK_SUCCESS) return fail("job", jr, kBusyNone);
    }
    if (r != VK_SUCCESS) {
        const bool waited = p.pending;  // submitted: the wait failed
        return fail(waited ? "p_wait" : st, r, waited ? static_cast<uint8_t>(P == 0 ? kBusyA : kBusyB) : kBusyNone);
    }
    // ---- host ----
    const uint64_t th = mono_ns();
    if ((r = host_step(ch, slot, nullptr, nullptr)) != VK_SUCCESS) return fail("host_step", r, kBusyNone);
    o.host_ns = mono_ns() - th;
    if (b.after_host && !b.after_host(b.after_ctx, ch, slot)) return fail("stream", VK_SUCCESS, kBusyNone);
    // ---- consumer ----
    if (!md.b_usable()) return fail("b_out_of_use", VK_ERROR_DEVICE_LOST, kBusyNone);
    {
        const BSanctioned bs(C == 1);  // gated above
        const VkuDeviceDispatchTable& t = *dtab(&md, C);
        r = t.BeginCommandBuffer(c.cb, &bi);
        if (r != VK_SUCCESS) return fail("c_record", r, kBusyNone);
        const ImageUse use{c.img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                           VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT};
        if (!record_consume(ch, slot, t, c.cb, b.family_d[C], use)) {
            (void)t.EndCommandBuffer(c.cb);
            return fail("c_record", VK_ERROR_UNKNOWN, kBusyNone);
        }
        if (check) {
            t.CmdCopyImageToBuffer(c.cb, c.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, c.pat, 1, &reg);
            const VkBufferMemoryBarrier host{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER, nullptr, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT,
                                             VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, c.pat, 0, VK_WHOLE_SIZE};
            t.CmdPipelineBarrier(c.cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 0, nullptr, 1, &host, 0, nullptr);
        }
        if ((r = t.EndCommandBuffer(c.cb)) != VK_SUCCESS) return fail("c_record", r, kBusyNone);
    }
    st = "c_submit";
    job = false;
    if (b.job_stage == 1) {  // ruling 50 (a): the producer's job, then the consumer's step
        if (!start_job(md, b, P)) return fail("job", VK_ERROR_UNKNOWN, kBusyNone);
        job = true;
        tv = mono_ns();
    }
    r = submit_wait(md, b, C, limit, &o.consume_ns, &st);
    if (job) {
        const VkResult jr = wait_reset(md, b, P, p.job_fence, &p.job_pending, limit);
        b.job_ns = mono_ns() - tv;
        if (jr != VK_SUCCESS && r == VK_SUCCESS) return fail("job", jr, kBusyNone);
    }
    if (r != VK_SUCCESS) {
        const bool waited = c.pending;
        return fail(waited ? "c_wait" : st, r, waited ? static_cast<uint8_t>(C == 0 ? kBusyA : kBusyB) : kBusyNone);
    }
    if (check) {
        if (!c.pat_coherent) {
            const VkMappedMemoryRange mr{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, nullptr, c.pat_mem, 0, VK_WHOLE_SIZE};
            if (C == 1 && !md.b_usable()) return fail("b_out_of_use", VK_ERROR_DEVICE_LOST, kBusyNone);
            const BSanctioned bs(C == 1);
            (void)dtab(&md, C)->InvalidateMappedMemoryRanges(md.dev[C], 1, &mr);
        }
        for (size_t i = 0; i < b.bytes; ++i)
            if (c.pat_map[i] != (b.want ? b.want[i] : pattern_byte(i, slot, dir))) {
                o.first_diff = i;
                release_slot(ch, slot);
                o.step = "compare";
                o.vk = VK_SUCCESS;
                return o;
            }
    }
    release_slot(ch, slot);
    return o;
}

// Destroys a self-test / bench channel: a slot whose wait timed out is Lost with its side busy (abort_slot).
void drop_channel(MDev& md, Channel* ch) { destroy(md, ch, kBusyNone, false); }

struct TestResult {
    Tri outcome = Tri::Unknown;  // Unknown: skipped
    const char* reason = nullptr;
    std::string step;  // empty: none
    VkResult vk = VK_SUCCESS;
    int dir = -1, slot = -1;
    uint64_t first_diff = UINT64_MAX;
    uint32_t p_type = UINT32_MAX, c_type = UINT32_MAX;
    uint64_t us = 0;
    // Ruling 50 (a), two physical devices only: the consumer's copy against a producer job (c_us, c_job_us) and the
    // producer's write against a consumer job (p_us, p_job_us), direction b2a; blocks = block_combine of the two verdicts.
    bool block_ran = false;
    Tri blocks = Tri::Unknown;
    uint64_t c_us = 0, c_job_us = 0, p_us = 0, p_job_us = 0;
};

void log_selftest(const MDev& md, Rung r, Handle h, const TestResult& t) {
    char fd[24] = "-", pt[16] = "-", ct[16] = "-";
    if (t.first_diff != UINT64_MAX) std::snprintf(fd, sizeof fd, "%llu", u(t.first_diff));
    if (t.p_type != UINT32_MAX) std::snprintf(pt, sizeof pt, "%u", t.p_type);
    if (t.c_type != UINT32_MAX) std::snprintf(ct, sizeof ct, "%u", t.c_type);
    char sl[8] = "-";
    if (t.slot >= 0) std::snprintf(sl, sizeof sl, "%d", t.slot);
    const char* res = t.outcome == Tri::Yes ? "ok" : t.outcome == Tri::No ? "fail" : "skipped";
    char bl[160] = "blocks=-";
    if (t.block_ran)
        std::snprintf(bl, sizeof bl, "blocks=%s c_us=%llu c_job_us=%llu p_us=%llu p_job_us=%llu",
                      t.blocks == Tri::Yes ? "1" : t.blocks == Tri::No ? "0" : "-", u(t.c_us), u(t.c_job_us), u(t.p_us), u(t.p_job_us));
    log::write(t.outcome == Tri::No ? log::Level::Warn : log::Level::Info,
               "AFR_XFER_SELFTEST dev=D%u rung=%s handle=%s result=%s reason=%s step=%s vk=%s dir=%s slot=%s first_diff=%s p_type=%s c_type=%s us=%llu %s",
               dev_index(md), to_string(r), to_string(h), res, t.reason ? t.reason : "-", t.step.empty() ? "-" : t.step.c_str(), res_name(t.vk),
               t.dir < 0 ? "-" : to_string(static_cast<Dir>(t.dir)), sl, fd, pt, ct, u(t.us), bl);
}

// The self-test of one shared rung: a 67x33 RGBA8 image through a 2-slot channel, B->A then A->B, both slots.
TestResult selftest(MDev& md, Dev& xd, Rung rung, uint32_t family, VkQueue qa, VkQueue qb, bool block_test) {
    TestResult res;
    const uint64_t t0 = mono_ns();
    const uint64_t limit = std::min<uint64_t>(kSelftestCapNs, md.wait_limit_ns ? md.wait_limit_ns : kSelftestCapNs);
    Bench b;
    b.md = &md;
    b.family_d[0] = family;
    b.family_d[1] = b_family_of(md, family);
    b.format = VK_FORMAT_R8G8B8A8_UNORM;
    b.extent = kSelftestExtent;
    b.bytes = VkDeviceSize{b.extent.width} * b.extent.height * 4;
    VkResult r = VK_SUCCESS;
    const char* st = setup(md, xd, b, qa, qb, true, &r, block_test);
    std::string step = st ? st : "";
    for (int di = 0; di < 2 && step.empty(); ++di) {
        const Dir dir = di == 0 ? Dir::BtoA : Dir::AtoB;
        ChannelDesc cd;
        cd.shape.format = b.format;
        cd.shape.extent = {b.extent.width, b.extent.height, 1};
        cd.dir = dir;
        cd.slots = 2;
        cd.client = "selftest";
        cd.tag = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&md));
        Layout l;
        (void)plan_layout(cd.shape, xd.max_alloc, &l);
        const char* cst = nullptr;
        Channel* ch = create_on(md, cd, l, rung, false, &cst, &r);
        log_channel(md, cd, l, rung, ch, cst, r);
        res.dir = static_cast<int>(dir);
        if (!ch) {
            step = std::string("channel:") + (cst ? cst : "?");
            break;
        }
        res.p_type = ch->slot[0].side[producer(dir)].type;
        res.c_type = ch->slot[0].side[consumer(dir)].type;
        for (uint32_t s = 0; s < 2 && step.empty(); ++s) {
            res.slot = static_cast<int>(s);
            const Outcome o = transfer(md, b, *ch, s, true, limit);
            if (o.step) {
                step = o.step;
                r = o.vk;
                res.first_diff = o.first_diff;
            }
        }
        // Ruling 50 (a): the handover's direction, once the functional test passed: does the consumer's copy wait for an
        // unrelated producer job, does the producer's write wait for an unrelated consumer job? A failure here is not the
        // rung's: the test is Unknown.
        if (block_test && step.empty() && dir == Dir::BtoA && prepare_job(md, b, 0, limit) && prepare_job(md, b, 1, limit)) {
            res.block_ran = true;
            Tri v[2] = {Tri::Unknown, Tri::Unknown};
            for (int stage = 1; stage >= 0; --stage) {
                b.job_stage = stage;
                b.job_ns = 0;
                const Outcome o = transfer(md, b, *ch, 0, false, limit);
                b.job_stage = -1;
                if (o.step) break;
                const uint64_t vns = stage == 1 ? o.consume_ns : o.produce_ns;
                v[stage] = block_verdict(vns, b.job_ns, kJobMinNs);
                (stage == 1 ? res.c_us : res.p_us) = vns / 1000;
                (stage == 1 ? res.c_job_us : res.p_job_us) = b.job_ns / 1000;
            }
            res.blocks = block_combine(v[1], v[0]);
        }
        drop_channel(md, ch);
    }
    free_rig(md, b);
    res.us = (mono_ns() - t0) / 1000;
    res.outcome = step.empty() ? Tri::Yes : Tri::No;
    if (!step.empty()) {
        res.step = step;
        res.vk = r;
    } else {
        res.dir = res.slot = -1;
    }
    return res;
}

// ---- WDB_TEST_XFER_BENCH ------------------------------------------------------------------------------------------------

uint64_t pct(std::vector<uint64_t>& v, uint32_t p) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    const size_t i = std::min(v.size() - 1, (v.size() * p + 99) / 100 - (p ? 1 : 0));
    return v[i];
}

void bench(MDev& md, Dev& xd, uint32_t family, VkQueue qa, VkQueue qb, const BenchKnob& k) {
    const uint64_t t_start = mono_ns();
    const uint64_t limit = std::min<uint64_t>(kSelftestCapNs, md.wait_limit_ns ? md.wait_limit_ns : kSelftestCapNs);
    // The live rung first, made through create() (the ladder: WDB_TEST_XFER_FAIL and the fallback apply), then every lower
    // shared rung whose self-test passed, then memcpy, each forced.
    Rung rungs[kRungs];
    uint32_t nr = 0;
    const Rung top = live(md);
    rungs[nr++] = top;
    for (uint32_t i = idx(top) + 1; i < kRungs; ++i)
        if (i == idx(Rung::Memcpy) || (xd.ok_mask >> i & 1u)) rungs[nr++] = static_cast<Rung>(i);
    const VkFormat formats[2] = {VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R16G16B16A16_SFLOAT};
    bool stopped = false, first = true;
    for (uint32_t ri = 0; ri < nr && !stopped; ++ri)
        for (uint32_t e = 0; e < k.n && !stopped; ++e)
            for (VkFormat f : formats) {
                if (stopped) break;
                Bench b;
                b.md = &md;
                b.family_d[0] = family;
                b.family_d[1] = b_family_of(md, family);
                b.format = f;
                b.extent = k.ext[e];
                b.bytes = VkDeviceSize{b.extent.width} * b.extent.height * (f == VK_FORMAT_R8G8B8A8_UNORM ? 4 : 8);
                VkResult r = VK_SUCCESS;
                // Pattern buffers too: the first warm-up transfer of every combination is checked byte for byte.
                const char* st = setup(md, xd, b, qa, qb, true, &r);
                for (int di = 0; di < 2 && !st && !stopped; ++di) {
                    ChannelDesc cd;
                    cd.shape.format = f;
                    cd.shape.extent = {b.extent.width, b.extent.height, 1};
                    cd.dir = di == 0 ? Dir::BtoA : Dir::AtoB;
                    cd.slots = 1;
                    cd.client = "bench";
                    const char* cst = nullptr;
                    Channel* ch = nullptr;
                    if (first) {
                        ch = create(md, cd, &cst, &r);  // logs its own AFR_XFER_CHANNEL lines
                        first = false;
                    } else {
                        Layout l;
                        (void)plan_layout(cd.shape, xd.max_alloc, &l);
                        ch = create_on(md, cd, l, rungs[ri], false, &cst, &r);
                        log_channel(md, cd, l, rungs[ri], ch, cst, r);
                    }
                    if (!ch) {
                        WDB_LOG_WARN("AFR_XFER_BENCH dev=D%u rung=%s dir=%s extent=%ux%u format=%s result=fail step=channel:%s vk=%s", dev_index(md),
                                     to_string(rungs[ri]), to_string(cd.dir), b.extent.width, b.extent.height,
                                     gen::enum_name_VkFormat(static_cast<int64_t>(f)), cst ? cst : "?", res_name(r));
                        continue;
                    }
                    std::vector<uint64_t> tot, pro, hst, con;
                    tot.reserve(kBenchRuns);
                    const char* check = "-";
                    for (uint32_t i = 0; i < kBenchWarm + kBenchRuns; ++i) {
                        if (mono_ns() - t_start > kBenchBudgetNs) {
                            stopped = true;
                            break;
                        }
                        const Outcome o = transfer(md, b, *ch, 0, i == 0, limit);
                        if (i == 0) check = o.step && std::strcmp(o.step, "compare") == 0 ? "mismatch" : o.step ? "-" : "ok";
                        if (o.step && std::strcmp(o.step, "compare") == 0) continue;  // the slot was released; keep timing
                        if (o.step) {
                            WDB_LOG_WARN("AFR_XFER_BENCH dev=D%u rung=%s dir=%s extent=%ux%u result=fail step=%s vk=%s", dev_index(md), to_string(ch->rung),
                                         to_string(cd.dir), b.extent.width, b.extent.height, o.step, res_name(o.vk));
                            // The first timeout ends the bench (critique 8): an A timeout leaves objects pending, a B one degraded B.
                            stopped = b.b_timed_out || !md.b_usable() || std::strcmp(o.step, "p_wait") == 0 || std::strcmp(o.step, "c_wait") == 0;
                            break;
                        }
                        if (i < kBenchWarm) continue;
                        pro.push_back(o.produce_ns);
                        hst.push_back(o.host_ns);
                        con.push_back(o.consume_ns);
                        tot.push_back(o.produce_ns + o.host_ns + o.consume_ns);
                    }
                    if (!tot.empty()) {
                        const uint64_t p50 = pct(tot, 50), p99 = pct(tot, 99);
                        const double gbps = p50 ? static_cast<double>(b.bytes) / static_cast<double>(p50) : 0.0;  // bytes per ns = GB/s
                        WDB_LOG_INFO("AFR_XFER_BENCH dev=D%u rung=%s dir=%s extent=%ux%u format=%s bytes=%llu n=%zu total_p50_us=%llu total_p99_us=%llu "
                                     "produce_p50_us=%llu host_p50_us=%llu consume_p50_us=%llu gbps=%.2f check=%s%s",
                                     dev_index(md), to_string(ch->rung), to_string(cd.dir), b.extent.width, b.extent.height,
                                     gen::enum_name_VkFormat(static_cast<int64_t>(f)), u(b.bytes), tot.size(), u(p50 / 1000), u(p99 / 1000),
                                     u(pct(pro, 50) / 1000), u(pct(hst, 50) / 1000), u(pct(con, 50) / 1000), gbps, check, stopped ? " stopped=time" : "");
                    }
                    drop_channel(md, ch);
                }
                if (st) {
                    WDB_LOG_WARN("AFR_XFER_BENCH dev=D%u extent=%ux%u format=%s result=fail step=%s vk=%s", dev_index(md), b.extent.width, b.extent.height,
                                 gen::enum_name_VkFormat(static_cast<int64_t>(f)), st, res_name(r));
                    stopped = !md.b_usable();
                }
                free_rig(md, b);
                if (!md.b_usable()) stopped = true;
            }
}

// ---- ruling 58: packed transfers (xfer_pack.h) ------------------------------------------------------------------------

// The facts packing needs per device: queue family flags and timestamp bits, the timestamp period, maxStorageBufferRange.
void pack_facts(MDev& md, Dev& xd) {
    pack::DevState& ds = xd.pk;
    const VkuInstanceDispatchTable* ia = md.inst && md.inst->inst ? &md.inst->inst->table : nullptr;
    for (uint32_t d = 0; d < 2; ++d) {
        PFN_vkGetPhysicalDeviceQueueFamilyProperties qfp = nullptr;
        PFN_vkGetPhysicalDeviceProperties props = nullptr;
        VkPhysicalDevice pd = VK_NULL_HANDLE;
        if (d == 0) {
            if (!ia) continue;
            qfp = ia->GetPhysicalDeviceQueueFamilyProperties, props = ia->GetPhysicalDeviceProperties, pd = md.phys_a;
        } else {
            if (!md.inst) continue;
            const IcdBringup& br = md.inst->bring;
            qfp = br.itab.GetPhysicalDeviceQueueFamilyProperties;
            props = br.itab.GetPhysicalDeviceProperties;
            if (!qfp) qfp = reinterpret_cast<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(icd_get_physdev_proc(br, "vkGetPhysicalDeviceQueueFamilyProperties"));
            if (!props) props = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(icd_get_physdev_proc(br, "vkGetPhysicalDeviceProperties"));
            pd = br.phys;
        }
        if (!pd) continue;
        if (props) {
            VkPhysicalDeviceProperties pp{};
            props(pd, &pp);
            ds.ts_period[d] = pp.limits.timestampPeriod;
            ds.max_sb_range[d] = pp.limits.maxStorageBufferRange;
        }
        if (qfp) {
            uint32_t nq = 0;
            qfp(pd, &nq, nullptr);
            std::vector<VkQueueFamilyProperties> qp(nq);
            qfp(pd, &nq, qp.data());
            for (uint32_t i = 0; i < nq && i < 16; ++i) {
                ds.qflags[d][i] = qp[i].queueFlags;
                ds.ts_bits[d][i] = qp[i].timestampValidBits;
            }
        }
    }
}

// The stream check: the slot after the GPU encoder equals the reference encoder's output (stream header, block headers and
// every block's plane words), byte for byte.
struct StreamCheck {
    const uint8_t* raw = nullptr;
    std::vector<uint8_t> ref;
    uint64_t first_diff = UINT64_MAX;
    static bool fn(void* ctx, Channel& ch, uint32_t slot) {
        auto& sc = *static_cast<StreamCheck*>(ctx);
        if (!pack::packed(ch, slot)) return true;  // raw: nothing to compare
        const pack::Plan& p = ch.pk->plan;
        const uint8_t* got = peek(ch, slot);
        if (!got) return false;
        sc.ref.assign(p.slot_bytes, 0);
        const uint64_t counter = pack::encode(sc.raw, p, sc.ref.data());
        (void)counter;
        auto cmp = [&](uint64_t off, uint64_t n) {
            for (uint64_t i = 0; i < n; ++i)
                if (got[off + i] != sc.ref[off + i]) return sc.first_diff = off + i, false;
            return true;
        };
        if (!cmp(0, 16) || !cmp(pack::kStreamHeader, p.nblocks * p.hdr_words * 4ull)) return false;
        for (uint64_t blk = 0; blk < p.nblocks; ++blk) {
            const uint64_t t0 = blk * pack::kBlock;
            const pack::BlockHdr h = pack::choose(sc.raw, p, t0, static_cast<uint32_t>(std::min<uint64_t>(pack::kBlock, p.ntex - t0)));
            if (!cmp(p.data_off + blk * p.block_bytes, uint64_t{pack::block_words(p, h)} * 4)) return false;
        }
        return true;
    }
};

// The pack self-test (knob drop or auto): 67x33 images of RGBA8 and RGBA16F, opaque and not, through a one-slot channel of
// the live rung in both directions, with every content kind; the readback must equal the image (alpha = 1.0 where it was
// left out) and the GPU's stream the reference encoder's. A failure turns packing off on the device (why=selftest).
void pack_selftest(MDev& md, Dev& xd, uint32_t family, VkQueue qa, VkQueue qb) {
    const uint64_t t0 = mono_ns();
    const uint64_t limit = std::min<uint64_t>(kSelftestCapNs, md.wait_limit_ns ? md.wait_limit_ns : kSelftestCapNs);
    const Rung rung = live(md);
    uint32_t cases = 0, packed_n = 0;
    std::string fail;
    uint64_t first_diff = UINT64_MAX;
    const VkFormat formats[2] = {VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R16G16B16A16_SFLOAT};
    for (VkFormat f : formats) {
        if (!fail.empty()) break;
        Bench b;
        b.md = &md;
        b.family_d[0] = family;
        b.family_d[1] = b_family_of(md, family);
        b.format = f;
        b.extent = kSelftestExtent;
        const uint32_t texel = f == VK_FORMAT_B8G8R8A8_UNORM ? 4 : 8;
        b.bytes = VkDeviceSize{b.extent.width} * b.extent.height * texel;
        VkResult r = VK_SUCCESS;
        if (const char* st = setup(md, xd, b, qa, qb, true, &r)) {
            fail = std::string("rig:") + st;
            free_rig(md, b);
            break;
        }
        std::vector<uint8_t> src(b.bytes), want(b.bytes);
        using content::Kind;
        for (Kind k : {Kind::Saw, Kind::Noise, Kind::Gradient, Kind::Scene, Kind::Zero, Kind::Ones, Kind::Special16}) {
            if (k == Kind::Special16 && texel != 8) continue;
            content::fill(k, b.extent.width, b.extent.height, texel, 3, src.data());
            for (bool opaque : {false, true})
                for (int di = 0; di < 2 && fail.empty(); ++di) {
                    ChannelDesc cd;
                    cd.shape.format = f;
                    cd.shape.extent = {b.extent.width, b.extent.height, 1};
                    cd.dir = di == 0 ? Dir::BtoA : Dir::AtoB;
                    cd.slots = 1;
                    cd.client = "selftest";
                    cd.opaque = opaque;
                    Layout l;
                    (void)plan_layout(cd.shape, xd.max_alloc, &l);
                    const char* cst = nullptr;
                    Channel* ch = create_on(md, cd, l, rung, false, &cst, &r);
                    if (!ch) {
                        fail = std::string("channel:") + (cst ? cst : "?");
                        break;
                    }
                    want = src;
                    const pack::Fmt pf = pack::classify(f, opaque);
                    if (ch->pk && ch->pk->why == pack::Why::None && pf.nch == 3)
                        for (uint64_t t = 0; t < uint64_t{b.extent.width} * b.extent.height; ++t) pack::set_elem(want.data(), pf, t, 3, pf.fill);
                    StreamCheck sc;
                    sc.raw = src.data();
                    b.src = src.data();
                    b.want = want.data();
                    b.after_host = &StreamCheck::fn;
                    b.after_ctx = &sc;
                    const Outcome o = transfer(md, b, *ch, 0, true, limit);
                    ++cases;
                    if (pack::packed(*ch, 0)) ++packed_n;
                    if (o.step) {
                        char buf[160];
                        std::snprintf(buf, sizeof buf, "%s:%s:%s:%s:%s", gen::enum_name_VkFormat(static_cast<int64_t>(f)), content::to_string(k),
                                      opaque ? "opaque" : "alpha", to_string(cd.dir), o.step);
                        fail = buf;
                        first_diff = std::strcmp(o.step, "stream") == 0 ? sc.first_diff : o.first_diff;
                    }
                    drop_channel(md, ch);
                }
        }
        b.src = b.want = nullptr;
        free_rig(md, b);
        if (!md.b_usable()) {
            if (fail.empty()) fail = "b_out_of_use";
            break;
        }
    }
    xd.pk.selftest_failed = !fail.empty();
    char fd[24] = "-";
    if (first_diff != UINT64_MAX) std::snprintf(fd, sizeof fd, "%llu", u(first_diff));
    log::write(fail.empty() ? log::Level::Info : log::Level::Warn,
               "AFR_XFER_PACK_SELFTEST dev=D%u knob=%s rung=%s result=%s cases=%u packed=%u fail=%s first_diff=%s us=%llu", dev_index(md),
               pack::to_string(xd.pk.knob), to_string(rung), fail.empty() ? "ok" : "fail", cases, packed_n, fail.empty() ? "-" : fail.c_str(), fd,
               u((mono_ns() - t0) / 1000));
}

// WDB_TEST_XFER_BENCH with WDB_AFR_XFER_PACK set: per extent and format, B to A on the live rung, every variant (raw, drop on an
// opaque image, auto on gradient / scene / noise content, auto on an image that keeps alpha, auto on all zeros: the headers alone),
// the image uploaded before every transfer; the legs from the GPU's timestamps. AFR_XFER_PACK_BENCH lines. The device's knob is
// restored afterwards.
double us(uint64_t ns) { return static_cast<double>(ns) / 1000.0; }

void pack_bench(MDev& md, Dev& xd, uint32_t family, VkQueue qa, VkQueue qb, const BenchKnob& k) {
    const uint64_t t_start = mono_ns();
    const uint64_t limit = std::min<uint64_t>(kSelftestCapNs, md.wait_limit_ns ? md.wait_limit_ns : kSelftestCapNs);
    const pack::Knob saved = xd.pk.knob;
    const Rung rung = live(md);
    struct Variant {
        pack::Knob knob;
        bool opaque;
        content::Kind kind;
    };
    using content::Kind;
    const Variant vars[] = {{pack::Knob::Raw, true, Kind::Scene},     {pack::Knob::Drop, true, Kind::Scene},  {pack::Knob::Auto, true, Kind::Gradient},
                            {pack::Knob::Auto, true, Kind::Scene},    {pack::Knob::Auto, true, Kind::Noise},  {pack::Knob::Auto, false, Kind::Scene},
                            {pack::Knob::Auto, true, Kind::Zero}};
    bool stopped = false;
    for (uint32_t e = 0; e < k.n && !stopped; ++e)
        for (VkFormat f : {VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R16G16B16A16_SFLOAT}) {
            if (stopped) break;
            Bench b;
            b.md = &md;
            b.family_d[0] = family;
            b.family_d[1] = b_family_of(md, family);
            b.format = f;
            b.extent = k.ext[e];
            const uint32_t texel = f == VK_FORMAT_B8G8R8A8_UNORM ? 4 : 8;
            b.bytes = VkDeviceSize{b.extent.width} * b.extent.height * texel;
            VkResult r = VK_SUCCESS;
            if (const char* st = setup(md, xd, b, qa, qb, true, &r)) {
                WDB_LOG_WARN("AFR_XFER_PACK_BENCH dev=D%u extent=%ux%u result=fail step=%s", dev_index(md), b.extent.width, b.extent.height, st);
                free_rig(md, b);
                stopped = !md.b_usable();
                continue;
            }
            std::vector<uint8_t> src(b.bytes), want;
            Kind have = Kind::Zero;
            bool filled = false;
            for (const Variant& v : vars) {
                if (stopped) break;
                if (!filled || have != v.kind) content::fill(v.kind, b.extent.width, b.extent.height, texel, 1, src.data()), have = v.kind, filled = true;
                xd.pk.knob = v.knob;
                ChannelDesc cd;
                cd.shape.format = f;
                cd.shape.extent = {b.extent.width, b.extent.height, 1};
                cd.dir = Dir::BtoA;
                cd.slots = 1;
                cd.client = "bench";
                cd.opaque = v.opaque;
                Layout l;
                (void)plan_layout(cd.shape, xd.max_alloc, &l);
                const char* cst = nullptr;
                Channel* ch = create_on(md, cd, l, rung, false, &cst, &r);
                if (!ch) {
                    WDB_LOG_WARN("AFR_XFER_PACK_BENCH dev=D%u extent=%ux%u result=fail step=channel:%s", dev_index(md), b.extent.width, b.extent.height, cst ? cst : "?");
                    continue;
                }
                want = src;
                const pack::Fmt pf = pack::classify(f, v.opaque);
                if (ch->pk && ch->pk->why == pack::Why::None && pf.nch == 3)
                    for (uint64_t t = 0; t < uint64_t{b.extent.width} * b.extent.height; ++t) pack::set_elem(want.data(), pf, t, 3, pf.fill);
                b.src = src.data();
                b.want = want.data();
                b.upload_always = true;
                std::vector<uint64_t> outs, ins, tot;
                uint64_t sent = 0;
                uint32_t npacked = 0;
                const char* check = "-";
                const char* why = ch->pk ? pack::to_string(ch->pk->why) : "-";
                for (uint32_t i = 0; i < kBenchWarm + kBenchRuns; ++i) {
                    if (mono_ns() - t_start > kBenchBudgetNs) {
                        stopped = true;
                        break;
                    }
                    const Outcome o = transfer(md, b, *ch, 0, i == 0, limit);
                    if (i == 0) check = o.step && std::strcmp(o.step, "compare") == 0 ? "mismatch" : o.step ? "-" : "ok";
                    if (o.step && std::strcmp(o.step, "compare") != 0) {
                        WDB_LOG_WARN("AFR_XFER_PACK_BENCH dev=D%u extent=%ux%u result=fail step=%s vk=%s", dev_index(md), b.extent.width, b.extent.height, o.step,
                                     res_name(o.vk));
                        stopped = b.b_timed_out || !md.b_usable() || std::strcmp(o.step, "p_wait") == 0 || std::strcmp(o.step, "c_wait") == 0;
                        break;
                    }
                    if (i < kBenchWarm) continue;
                    uint64_t s = 0, on = 0, in = 0;
                    pack::last(*ch, 0, &s, &on, &in);
                    sent += s;
                    if (pack::packed(*ch, 0)) ++npacked;
                    if (on) outs.push_back(on);
                    if (in) ins.push_back(in);
                    tot.push_back(o.produce_ns + o.host_ns + o.consume_ns);
                }
                if (!tot.empty()) {
                    const uint64_t n = tot.size();
                    std::vector<uint64_t> o2 = outs, i2 = ins;
                    WDB_LOG_INFO("AFR_XFER_PACK_BENCH dev=D%u rung=%s dir=b2a extent=%ux%u format=%s variant=%s opaque=%d content=%s why=%s raw_bytes=%llu "
                                 "sent_bytes=%llu ratio=%.3f n=%llu packed=%u out_p50_us=%.1f in_p50_us=%.1f out_min_us=%.1f in_min_us=%.1f legs_p50_us=%.1f "
                                 "total_p50_us=%llu check=%s%s",
                                 dev_index(md), to_string(rung), b.extent.width, b.extent.height, gen::enum_name_VkFormat(static_cast<int64_t>(f)),
                                 pack::to_string(v.knob), v.opaque ? 1 : 0, content::to_string(v.kind), why, u(b.bytes), u(sent / n),
                                 static_cast<double>(sent / n) / static_cast<double>(b.bytes), u(n), npacked, us(pct(outs, 50)), us(pct(ins, 50)),
                                 o2.empty() ? 0.0 : us(*std::min_element(o2.begin(), o2.end())),
                                 i2.empty() ? 0.0 : us(*std::min_element(i2.begin(), i2.end())), us(pct(outs, 50) + pct(ins, 50)), u(pct(tot, 50) / 1000), check, stopped ? " stopped=time" : "");
                }
                b.src = b.want = nullptr;
                b.upload_always = false;
                drop_channel(md, ch);
            }
            free_rig(md, b);
            if (!md.b_usable()) stopped = true;
        }
    xd.pk.knob = saved;
}

}  // namespace

void select(MDev& md) {
    afr::AfrDev* ad = md.afr;
    if (!ad) return;
    auto* xd = new (std::nothrow) Dev;
    md.report.caps.xfer = Rung::Memcpy;
    if (!xd) {
        md.report.xfer_basis = "host_memory";
        WDB_LOG_WARN("AFR_XFER dev=D%u rung=memcpy basis=host_memory", dev_index(md));
        return;
    }
    ad->xd = xd;
    const afr::Options& opt = ad->opt;
    xd->export_mem = opt.xfer_mem;
    xd->fail = opt.xfer_fail;
    xd->handle = opt.xfer_handle == Handle::OpaqueFd ? Handle::OpaqueFd : Handle::DmaBuf;

    XferInput in;
    in.afr = ad->on();
    in.cap = opt.xfer_cap;
    in.opaque_requested = opt.xfer_handle == Handle::OpaqueFd;
    TestResult res[2];  // [0] dmabuf, [1] hostptr
    const VkuInstanceDispatchTable* ia = md.inst && md.inst->inst ? &md.inst->inst->table : nullptr;
    const VkuInstanceDispatchTable* ib = md.inst ? &md.inst->bring.itab : nullptr;
    if (in.afr && ia && ib && md.tab[1]) {
        if (ia->GetPhysicalDeviceMemoryProperties) ia->GetPhysicalDeviceMemoryProperties(md.phys_a, &xd->mem[0]);
        xd->mem[1] = md.inst->bring.b_mem;
        const VkPhysicalDevice pb = md.inst->bring.phys;
        const auto fa = ext_buf_fn(*ia), fb = ext_buf_fn(*ib);
        in.fns = fa && fb;
        in.foreign = md.ext_foreign;
        const VkuDeviceDispatchTable &ta = *md.tab[0], &tb = *md.tab[1];
        in.ext_dmabuf = md.ext_dmabuf && ta.GetMemoryFdKHR && tb.GetMemoryFdKHR && ta.GetMemoryFdPropertiesKHR && tb.GetMemoryFdPropertiesKHR;
        in.ext_host = md.ext_host && ta.GetMemoryHostPointerPropertiesEXT && tb.GetMemoryHostPointerPropertiesEXT;
        if (in.fns) {
            const auto ht = xd->handle == Handle::OpaqueFd ? VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT : VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
            const VkExternalMemoryFeatureFlags both = VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT | VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT;
            const VkExternalMemoryProperties da = ext_buf_props(fa, md.phys_a, ht), db = ext_buf_props(fb, pb, ht);
            in.dmabuf_props = (da.externalMemoryFeatures & both) == both && (db.externalMemoryFeatures & both) == both &&
                              (da.compatibleHandleTypes & ht) && (db.compatibleHandleTypes & ht);
            xd->dedicated[0] = (da.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_DEDICATED_ONLY_BIT) != 0;
            xd->dedicated[1] = (db.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_DEDICATED_ONLY_BIT) != 0;
            const auto hh = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
            in.host_props = (ext_buf_props(fa, md.phys_a, hh).externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT) &&
                            (ext_buf_props(fb, pb, hh).externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT);
        }
        if (md.ext_host)
            in.host_align = host_align(static_cast<uint64_t>(sysconf(_SC_PAGESIZE)), query_host_align(*ia, md.phys_a, md.inst->a_props2), query_host_align(*ib, pb, Props2::Auto));
        xd->host_align = in.host_align;
        const DeviceIdentity &ida = md.inst->bring.a, &idb = md.inst->bring.b;
        in.same_uuid = ida.has_id && idb.has_id && ida.device_uuid == idb.device_uuid && ida.driver_uuid == idb.driver_uuid;
        // Ruling 50 (a): the blocking test runs between two physical GPUs only (one device, software devices: unchanged).
        in.two_phys = xfer_block_test_applies(ida.has_id && idb.has_id && ida.device_uuid == idb.device_uuid, ida.device_type, idb.device_type);
        md.report.xfer_two_phys = in.two_phys;
        const VkDeviceSize ma = query_max_alloc(*ia, md.phys_a, md.inst->a_props2), mb = query_max_alloc(*ib, pb, Props2::Auto);
        if (ma && mb) xd->max_alloc = std::min(ma, mb);
        if (in.opaque_requested && !in.same_uuid)
            WDB_LOG_WARN("AFR_XFER dev=D%u WDB_TEST_XFER_HANDLE=opaque_fd needs A and B to be one physical device; the dmabuf rung is not tested",
                         dev_index(md));

        // The self-test queue: the first created family that can copy, index 0. A's handle is fetched below the loader:
        // it gets the loader's dispatch pointer before any call (the application's own vkGetDeviceQueue sets the same one).
        uint32_t family = UINT32_MAX;
        if (ia->GetPhysicalDeviceQueueFamilyProperties) {
            uint32_t nq = 0;
            ia->GetPhysicalDeviceQueueFamilyProperties(md.phys_a, &nq, nullptr);
            std::vector<VkQueueFamilyProperties> qp(nq);
            ia->GetPhysicalDeviceQueueFamilyProperties(md.phys_a, &nq, qp.data());
            for (uint32_t f : md.families)
                if (f < nq && (qp[f].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT))) {
                    family = f;
                    break;
                }
        }
        const char* no_test = nullptr;
        VkQueue qa = VK_NULL_HANDLE, qb = VK_NULL_HANDLE;
        if (family == UINT32_MAX) {
            no_test = "no_queue";
        } else if (!md.data || !md.data->set_loader_data) {
            no_test = "no_loader_data_callback";
        } else {
            md.tab[0]->GetDeviceQueue(md.dev[0], family, 0, &qa);
            if (!qa || md.data->set_loader_data(md.dev[0], qa) != VK_SUCCESS) no_test = "no_queue";
            if (!no_test) {
                // Chaos exec (3.6.6): B's queue 0 of the family A's maps to; no B family -> no self-test.
                const uint32_t bf = b_family_of(md, family);
                qb = bf == hetero::kNone ? VK_NULL_HANDLE : icd_get_queue(md.icd_b, bf, 0);  // prepared; register_queue fetches it again later
                if (!qb) no_test = "no_queue";
            }
        }
        // Every shared rung at or below the cap is tested (critique 2): a demotion may only land on a rung that passed.
        for (Rung r : {Rung::Dmabuf, Rung::Hostptr}) {
            TestResult& t = res[idx(r)];
            const char* why = nullptr;
            if (!xfer_prereq(in, r, &why)) {
                t.reason = why;
            } else if (no_test) {
                t.step = no_test;
            } else if (!md.b_usable()) {
                t.step = "b_out_of_use";
            } else {
                t = selftest(md, *xd, r, family, qa, qb, in.two_phys);
            }
            (r == Rung::Dmabuf ? in.dmabuf_test : in.hostptr_test) = t.outcome;
            (r == Rung::Dmabuf ? in.dmabuf_blocks : in.hostptr_blocks) = t.blocks;
            // A demotion may only land on a rung that passed and, under auto between two devices, does not block.
            if (t.outcome == Tri::Yes && !xfer_rung_blocked(in, r)) xd->ok_mask = static_cast<uint8_t>(xd->ok_mask | (1u << idx(r)));
            log_selftest(md, r, r == Rung::Dmabuf ? xd->handle : Handle::Host, t);
        }
        md.report.caps.xfer = decide_xfer_rung(in);
        md.report.xfer_basis = xfer_rung_basis(in);
        md.report.xfer_blocks = xfer_blocks(in, md.report.caps.xfer);
        for (Rung r : {Rung::Dmabuf, Rung::Hostptr})
            if (xfer_rung_blocked(in, r) && (r == Rung::Dmabuf ? in.dmabuf_test : in.hostptr_test) == Tri::Yes)
                WDB_LOG_WARN("AFR_XFER_BLOCKS dev=D%u rung=%s skipped=1 (a copy through it waits for the other device's unrelated work: ruling 50; "
                             "WDB_AFR_TRANSPORT=%s forces it)", dev_index(md), to_string(r), to_string(r));
        if (in.two_phys && md.report.caps.xfer != Rung::Memcpy && md.report.xfer_blocks == Tri::Yes)
            WDB_LOG_WARN("AFR_XFER_BLOCKS dev=D%u rung=%s skipped=0 (forced by WDB_AFR_TRANSPORT=%s: device A's work waits for device B's)",
                         dev_index(md), to_string(md.report.caps.xfer), to_string(opt.xfer_cap));
        for (Rung r : {Rung::Dmabuf, Rung::Hostptr}) {
            const TestResult& t = res[idx(r)];
            ProbeResult& pr = r == Rung::Dmabuf ? md.report.xfer_dmabuf : md.report.xfer_hostptr;
            pr.ran = t.outcome != Tri::Unknown;
            pr.outcome = t.outcome;
            pr.vk = t.vk;
            pr.note = !t.step.empty() ? t.step : (t.reason ? t.reason : "");
        }
        xd->cap = md.report.caps.xfer;
        xd->live.store(static_cast<uint8_t>(xd->cap), std::memory_order_release);
        auto word = [](const TestResult& t) { return t.outcome == Tri::Yes ? "ok" : t.outcome == Tri::No ? "fail" : "skipped"; };
        auto bw = [](Tri t) { return t == Tri::Yes ? "1" : t == Tri::No ? "0" : "-"; };
        WDB_LOG_INFO("AFR_XFER dev=D%u rung=%s basis=%s cap=%s handle=%s export_mem=%s foreign=%d host_align=%llu dmabuf=%s hostptr=%s dedicated=%d%d "
                     "two_phys=%d dmabuf_blocks=%s hostptr_blocks=%s",
                     dev_index(md), to_string(xd->cap), md.report.xfer_basis, to_string(opt.xfer_cap), to_string(xd->handle), to_string(xd->export_mem),
                     in.foreign ? 1 : 0, u(in.host_align), word(res[0]), word(res[1]), xd->dedicated[0] ? 1 : 0, xd->dedicated[1] ? 1 : 0,
                     in.two_phys ? 1 : 0, bw(res[0].blocks), bw(res[1].blocks));
        if (opt.xfer_bench && !no_test && md.b_usable()) bench(md, *xd, family, qa, qb, *opt.xfer_bench);
        // Ruling 58: packing is armed only now, after the rung's self-test and the raw bench (they never pack). Its own self-test
        // (drop / auto, on a shared rung) decides whether the device may pack; the pack bench follows WDB_TEST_XFER_BENCH.
        if (opt.xfer_pack != pack::Knob::Off) {
            pack_facts(md, *xd);
            xd->pk.knob = opt.xfer_pack;
            const bool shared = xd->cap != Rung::Memcpy;
            if (shared && opt.xfer_pack != pack::Knob::Raw) {
                if (!no_test && md.b_usable()) pack_selftest(md, *xd, family, qa, qb);
                else xd->pk.selftest_failed = true;
            }
            if (shared && opt.xfer_bench && !no_test && md.b_usable() && !xd->pk.selftest_failed)
                pack_bench(md, *xd, family, qa, qb, *opt.xfer_bench);
            WDB_LOG_INFO("AFR_XFER_PACK dev=D%u knob=%s rung=%s selftest=%s", dev_index(md), pack::to_string(xd->pk.knob), to_string(xd->cap),
                         !shared || opt.xfer_pack == pack::Knob::Raw ? "-" : xd->pk.selftest_failed ? "fail" : "ok");
        }
        return;
    }
    // AFR off at creation (or no B): nothing is tested; the rung is memcpy.
    md.report.xfer_basis = in.afr ? "no_b" : "afr_off";
    xd->live.store(static_cast<uint8_t>(Rung::Memcpy), std::memory_order_release);
    WDB_LOG_INFO("AFR_XFER dev=D%u rung=memcpy basis=%s cap=%s handle=%s export_mem=%s foreign=%d host_align=0 dmabuf=skipped hostptr=skipped dedicated=00",
                 dev_index(md), md.report.xfer_basis, to_string(opt.xfer_cap), to_string(xd->handle), to_string(xd->export_mem), md.ext_foreign ? 1 : 0);
}

}  // namespace wdb::mirror::xfer
