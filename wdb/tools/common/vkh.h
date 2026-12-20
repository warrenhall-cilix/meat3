// Minimal Vulkan helper for the WDB probe tools: loader bootstrap via dlopen("libvulkan.so.1"), an
// instance without layers, device selection by PCI BDF, device creation with a compute+transfer queue,
// memory/buffer helpers, timestamp queries and wait helpers (every wait has a finite timeout).
#pragma once

#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include <vulkan/vulkan_core.h>

#include <cstdint>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

#include "logic.h"
#include "report.h"

namespace wdb {
struct PciGpu;
}

namespace wdbt {

// ---- Function table ---------------------------------------------------------------------------

#define WDBT_VK_GLOBAL_FNS(X)                   \
    X(vkCreateInstance)                         \
    X(vkEnumerateInstanceVersion)               \
    X(vkEnumerateInstanceExtensionProperties)   \
    X(vkEnumerateInstanceLayerProperties)

#define WDBT_VK_INSTANCE_FNS(X)                    \
    X(vkDestroyInstance)                           \
    X(vkEnumeratePhysicalDevices)                  \
    X(vkGetPhysicalDeviceProperties2)              \
    X(vkGetPhysicalDeviceFeatures2)                \
    X(vkGetPhysicalDeviceMemoryProperties2)        \
    X(vkGetPhysicalDeviceQueueFamilyProperties)    \
    X(vkEnumerateDeviceExtensionProperties)        \
    X(vkCreateDevice)                              \
    X(vkGetPhysicalDeviceExternalBufferProperties) \
    X(vkGetPhysicalDeviceExternalSemaphoreProperties)

#define WDBT_VK_DEVICE_FNS(X)           \
    X(vkDestroyDevice)                  \
    X(vkGetDeviceQueue)                 \
    X(vkDeviceWaitIdle)                 \
    X(vkQueueSubmit)                    \
    X(vkCreateCommandPool)              \
    X(vkDestroyCommandPool)             \
    X(vkAllocateCommandBuffers)         \
    X(vkFreeCommandBuffers)             \
    X(vkBeginCommandBuffer)             \
    X(vkEndCommandBuffer)               \
    X(vkCmdCopyBuffer)                  \
    X(vkCmdFillBuffer)                  \
    X(vkCmdUpdateBuffer)                \
    X(vkCmdPipelineBarrier)             \
    X(vkCmdPushConstants)               \
    X(vkCmdBindPipeline)                \
    X(vkCmdDispatch)                    \
    X(vkCmdResetQueryPool)              \
    X(vkCmdWriteTimestamp)              \
    X(vkCreateQueryPool)                \
    X(vkDestroyQueryPool)               \
    X(vkGetQueryPoolResults)            \
    X(vkCreateFence)                    \
    X(vkDestroyFence)                   \
    X(vkResetFences)                    \
    X(vkWaitForFences)                  \
    X(vkCreateSemaphore)                \
    X(vkDestroySemaphore)               \
    X(vkWaitSemaphores)                 \
    X(vkSignalSemaphore)                \
    X(vkAllocateMemory)                 \
    X(vkFreeMemory)                     \
    X(vkMapMemory)                      \
    X(vkUnmapMemory)                    \
    X(vkFlushMappedMemoryRanges)        \
    X(vkInvalidateMappedMemoryRanges)   \
    X(vkCreateBuffer)                   \
    X(vkDestroyBuffer)                  \
    X(vkGetBufferMemoryRequirements)    \
    X(vkBindBufferMemory)               \
    X(vkGetBufferDeviceAddress)         \
    X(vkGetBufferOpaqueCaptureAddress)  \
    X(vkGetDeviceMemoryOpaqueCaptureAddress) \
    X(vkCreateImage)                    \
    X(vkDestroyImage)                   \
    X(vkGetImageMemoryRequirements)     \
    X(vkBindImageMemory)                \
    X(vkCreateShaderModule)             \
    X(vkDestroyShaderModule)            \
    X(vkCreateDescriptorSetLayout)      \
    X(vkDestroyDescriptorSetLayout)     \
    X(vkCreateDescriptorPool)           \
    X(vkDestroyDescriptorPool)          \
    X(vkCreatePipelineLayout)           \
    X(vkDestroyPipelineLayout)          \
    X(vkCreateComputePipelines)         \
    X(vkDestroyPipeline)                \
    X(vkGetMemoryFdKHR)                 \
    X(vkGetMemoryFdPropertiesKHR)       \
    X(vkGetSemaphoreFdKHR)              \
    X(vkImportSemaphoreFdKHR)

struct Fns {
    PFN_vkGetInstanceProcAddr vkGetInstanceProcAddr = nullptr;
#define X(n) PFN_##n n = nullptr;
    WDBT_VK_GLOBAL_FNS(X)
    WDBT_VK_INSTANCE_FNS(X)
    WDBT_VK_DEVICE_FNS(X)
#undef X
};
extern Fns vkf;

// Zero-initialised Vulkan struct with sType set (avoids -Wmissing-field-initializers noise).
template <class T>
inline T sinit(VkStructureType t) {
    T s{};
    s.sType = t;
    return s;
}

// ---- Errors -----------------------------------------------------------------------------------

const char* vk_result_name(VkResult r);

struct VkFail : std::runtime_error {
    VkResult result;
    VkFail(VkResult r, const std::string& what) : std::runtime_error(what + " -> " + vk_result_name(r)), result(r) {}
};
// A fence/semaphore wait timed out; the device is considered wedged (see Device::poisoned).
struct TimeoutFail : std::runtime_error {
    explicit TimeoutFail(const std::string& what) : std::runtime_error(what) {}
};

#define WDBT_VK(expr)                                                                             \
    do {                                                                                          \
        const VkResult wdbt_r_ = (expr);                                                          \
        if (wdbt_r_ != VK_SUCCESS) throw ::wdbt::VkFail(wdbt_r_, #expr);                          \
    } while (0)

// ---- Instance / devices -----------------------------------------------------------------------

struct PhysDev {
    VkPhysicalDevice h = nullptr;
    std::string name;
    uint32_t vendor = 0, device_id = 0, api = 0;
    VkPhysicalDeviceType type = VK_PHYSICAL_DEVICE_TYPE_OTHER;
    bool has_pci = false;
    int pci_domain = 0, pci_bus = 0, pci_device = 0, pci_function = 0;
    std::set<std::string> exts;
    bool bda = false, bda_replay = false, timeline = false, shader_int64 = false;
    std::string bdf() const;  // "0000:03:00.0" or "" without PCI info
};

struct Instance {
    VkInstance h = nullptr;
    uint32_t api = 0;
    std::vector<PhysDev> phys;
    std::set<std::string> exts, layers;  // what InstanceOpts asked for and the loader offered (enabled)
    ~Instance();
};

// Optional instance extensions and explicit layers: each is enabled only when the loader offers it, so a tool can ask
// for a window-system extension or the validation layer and read Instance::exts / ::layers to see what it got.
struct InstanceOpts {
    std::vector<std::string> extensions;
    std::vector<std::string> layers;
};

// Loads the loader, resolves global entry points and creates the instance (no layers requested unless `o` asks; implicit
// layers are disabled via VK_LOADER_LAYERS_DISABLE unless allow_layers). Throws on failure.
void create_instance(Instance& inst, bool allow_layers, const InstanceOpts& o = {});

struct Selection {
    const PhysDev* a = nullptr;
    const PhysDev* b = nullptr;
    bool same_device = false;
    std::string note;  // how the choice was made, for the log
};
// --gpu-a/--gpu-b, else $WDB_GPU_A/B, else boot_vga = A and the other AMD GPU = B. With same_device both
// point at the one physical device chosen for A. Returns false and sets *err if it cannot decide.
bool select_devices(const Instance& inst, const std::string& spec_a, const std::string& spec_b, bool same_device,
                    int device_index, Selection* sel, std::string* err);

struct DeviceOpts {
    bool external = false;       // VK_KHR_external_memory_fd, VK_EXT_external_memory_dma_buf, VK_KHR_external_semaphore_fd
    bool budget = false;         // VK_EXT_memory_budget
    bool bda_replay = true;      // enable bufferDeviceAddressCaptureReplay when supported
    bool host_import = false;    // VK_EXT_external_memory_host (when offered)
};

struct MemUsage {
    bool valid = false;
    uint64_t local_used = 0, nonlocal_used = 0, local_budget = 0, nonlocal_budget = 0;
};

class Device {
public:
    Device() = default;
    ~Device();
    Device(const Device&) = delete;
    Device& operator=(const Device&) = delete;

    // Throws VkFail/std::runtime_error on failure.
    void create(const PhysDev& pd, const std::string& label, const DeviceOpts& o, double op_timeout_s);
    void destroy();  // skips driver calls if poisoned

    bool has_ext(const char* e) const { return enabled.count(e) != 0; }
    bool can_export_dmabuf() const;  // extensions enabled and fd entry points resolved
    bool can_sync_fd() const { return has_ext("VK_KHR_external_semaphore_fd") && vkf.vkGetSemaphoreFdKHR; }

    // Best memory type in `bits` having all `req`, none of `forbid`, most of `prefer`; -1 if none.
    int find_type(uint32_t bits, VkMemoryPropertyFlags req, VkMemoryPropertyFlags forbid,
                  VkMemoryPropertyFlags prefer = 0) const;
    std::string describe_type(uint32_t index) const;
    MemUsage mem_usage() const;
    uint64_t heap_size(uint32_t type) const { return mem.memoryHeaps[mem.memoryTypes[type].heapIndex].size; }
    // Budget inputs for the heap behind `type` (VK_EXT_memory_budget when enabled, MemAvailable for host-backed heaps).
    HeapBudgetIn heap_budget_in(uint32_t type) const;

    // Command buffers / submission. All waits are bounded by op_timeout_ns.
    VkCommandBuffer alloc_cb();
    void free_cb(VkCommandBuffer cb);
    void begin(VkCommandBuffer cb);
    void end(VkCommandBuffer cb);
    VkFence make_fence(bool signalled = false);
    void destroy_fence(VkFence f);
    VkSemaphore make_semaphore(bool timeline, VkExternalSemaphoreHandleTypeFlags export_types = 0);
    void destroy_semaphore(VkSemaphore s);

    struct Submit {
        VkCommandBuffer cb = VK_NULL_HANDLE;
        std::vector<VkSemaphore> wait;
        std::vector<VkPipelineStageFlags> wait_stage;
        std::vector<uint64_t> wait_val;    // used when `timeline`
        std::vector<VkSemaphore> signal;
        std::vector<uint64_t> signal_val;  // used when `timeline`
        bool timeline = false;
        VkFence fence = VK_NULL_HANDLE;
    };
    VkResult submit(const Submit& s);
    void wait_fence(VkFence f, const char* what);  // throws TimeoutFail (and poisons) on timeout
    void reset_fence(VkFence f);
    void wait_timeline(VkSemaphore s, uint64_t value, const char* what);
    void signal_timeline(VkSemaphore s, uint64_t value);
    void submit_wait(VkCommandBuffer cb, const char* what);  // submit + own fence + wait

    // Handles and properties (public for the tools' convenience).
    std::string label, name, bdf;
    VkPhysicalDevice phys = nullptr;
    VkDevice dev = nullptr;
    VkQueue queue = nullptr;
    uint32_t qfam = 0;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkPhysicalDeviceMemoryProperties mem{};
    float ts_period_ns = 1.0f;
    uint32_t ts_valid_bits = 0;
    std::set<std::string> enabled;
    bool bda = false, bda_replay = false, timeline = false;
    bool poisoned = false;  // a wait timed out: skip all further driver teardown
    uint64_t op_timeout_ns = 20ull * 1000 * 1000 * 1000;
    VkPhysicalDeviceProperties props{};
};

// ---- Buffers ----------------------------------------------------------------------------------

struct BufferSpec {
    VkDeviceSize size = 0;
    VkBufferUsageFlags usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VkMemoryPropertyFlags req = 0, forbid = 0, prefer = 0;
    int force_type = -1;  // use exactly this memory type (must be allowed for the buffer)
    bool bda = false;     // SHADER_DEVICE_ADDRESS usage + DEVICE_ADDRESS allocate flag
    bool replay = false;  // capture/replay flags; capture the opaque addresses (or replay them, see below)
    bool use_opaque = false;  // replay: chain opaque_mem / opaque_buf from the capture side
    uint64_t opaque_mem = 0, opaque_buf = 0;
    VkExternalMemoryHandleTypeFlags export_types = 0;
    int import_fd = -1;  // dma-buf fd to import (ownership passes to the driver once vkAllocateMemory succeeds)
    VkExternalMemoryHandleTypeFlagBits import_type = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    uint32_t import_type_bits = ~0u;      // vkGetMemoryFdPropertiesKHR::memoryTypeBits
    VkDeviceSize alloc_size_override = 0; // import: the exporter's allocation size
};

class Buffer {
public:
    Buffer() = default;
    ~Buffer() { destroy(); }
    Buffer(Buffer&& o) noexcept { *this = std::move(o); }
    Buffer& operator=(Buffer&& o) noexcept;
    Buffer(const Buffer&) = delete;
    Buffer& operator=(const Buffer&) = delete;

    void destroy();  // destroy buffer then free memory (idempotent)
    void* map();     // persistent whole-range map (idempotent)
    void unmap();
    void flush() const;       // no-op for coherent memory
    void invalidate() const;
    bool coherent() const { return (props & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0; }
    bool valid() const { return buf != VK_NULL_HANDLE; }

    Device* d = nullptr;
    VkBuffer buf = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkDeviceSize size = 0, alloc_size = 0;
    uint32_t type = ~0u;
    VkMemoryPropertyFlags props = 0;
    uint64_t addr = 0, opaque_mem = 0, opaque_buf = 0;
    void* ptr = nullptr;
};

// Creates, allocates, binds (and captures addresses). Returns the failing VkResult (VK_SUCCESS on
// success) and names the failing step in *stage ("create_buffer", "no_memory_type", "allocate", "bind", ...).
// Partial objects are cleaned up. Never throws for driver errors.
// *fd_consumed (optional) is set once an import allocation succeeded: the driver then owns s.import_fd, even if
// a later step (bind) fails, and the caller must not close it.
VkResult create_buffer(Device& d, const BufferSpec& s, Buffer* out, const char** stage, bool* fd_consumed = nullptr);
Buffer make_buffer(Device& d, const BufferSpec& s);  // throws VkFail on failure
int export_fd(Buffer& b, VkExternalMemoryHandleTypeFlagBits type);  // throws VkFail

struct ImportAttempt {
    VkMemoryPropertyFlags req, forbid;
    const char* label;
};
// vkGetMemoryFdPropertiesKHR(DMA_BUF) memoryTypeBits for `fd`; throws VkFail.
uint32_t dmabuf_type_bits(Device& d, int fd);
// Imports a dma-buf into `d` as a buffer, trying each attempt's memory-type constraints in order (the fd is
// dup()ed per attempt, so the caller's fd is never consumed; each dup is closed unless the driver took it). `base` supplies usage/bda/replay/opaque fields; size and
// alloc_size come from the arguments. *how describes the winning attempt or the last failure.
VkResult import_dmabuf(Device& d, int fd, uint64_t size, uint64_t alloc_size, const std::vector<ImportAttempt>& attempts,
                       const BufferSpec& base, Buffer* out, std::string* how);

struct DmabufSupport {
    bool exportable = false, importable = false;
};
// vkGetPhysicalDeviceExternalBufferProperties for DMA_BUF buffers with `usage`.
DmabufSupport query_dmabuf_support(Device& d, VkBufferUsageFlags usage);

// ---- Timestamps, barriers, pipelines ---------------------------------------------------------

class GpuTimer {
public:
    // valid_bits: timestampValidBits of the queue family the stamps are written on (0: the device's own queue family).
    GpuTimer(Device& d, uint32_t count, uint32_t valid_bits = 0);
    ~GpuTimer();
    GpuTimer(const GpuTimer&) = delete;
    GpuTimer& operator=(const GpuTimer&) = delete;
    void reset(VkCommandBuffer cb);                                          // record a pool reset
    void stamp(VkCommandBuffer cb, uint32_t idx, bool bottom = false);       // top-of-pipe or bottom-of-pipe
    std::vector<uint64_t> read();                                            // raw masked ticks, waits for results
    double ms(const std::vector<uint64_t>& t, uint32_t i, uint32_t j) const; // (t[j]-t[i]) in ms

private:
    Device& d_;
    VkQueryPool pool_ = VK_NULL_HANDLE;
    uint32_t count_;
    uint32_t bits_;
};

void cmd_barrier(VkCommandBuffer cb, VkPipelineStageFlags src, VkAccessFlags src_acc, VkPipelineStageFlags dst,
                 VkAccessFlags dst_acc);

struct ComputePipe {
    Device* d = nullptr;
    VkShaderModule sm = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkPipeline pipe = VK_NULL_HANDLE;
    ~ComputePipe() { destroy(); }
    ComputePipe() = default;
    ComputePipe(const ComputePipe&) = delete;
    ComputePipe& operator=(const ComputePipe&) = delete;
    void destroy();
};
// Compute pipeline from SPIR-V with a push-constant block of `pc_bytes` and no descriptors.
void make_compute_pipe(Device& d, const uint32_t* spv, size_t spv_bytes, uint32_t pc_bytes, ComputePipe* out);

// ---- Misc -------------------------------------------------------------------------------------

// Owns a file descriptor; closes it on destruction unless released.
class ScopedFd {
public:
    ScopedFd() = default;
    explicit ScopedFd(int fd) : fd_(fd) {}
    ~ScopedFd() { reset(); }
    ScopedFd(const ScopedFd&) = delete;
    ScopedFd& operator=(const ScopedFd&) = delete;
    int get() const { return fd_; }
    void reset();  // close now
    int release() { const int f = fd_; fd_ = -1; return f; }  // give up ownership
private:
    int fd_ = -1;
};

// MemAvailable from /proc/meminfo in bytes; 0 if unreadable (not Linux).
uint64_t read_mem_available();

// Budget in bytes a probe may hold live on each of A (type ta) and B (type tb) at once: the smaller of both
// safe_heap_bytes(), `requested` as the upper bound. Prints the inputs and the choice as "budget[<label>]: ..." lines.
// `b` may be null when only A allocates (then nothing is shared or divided).
uint64_t choose_budget(const Device& a, uint32_t ta, const Device* b, uint32_t tb, uint64_t requested,
                       const std::string& label);

struct SysfsMem {
    bool ok = false;
    uint64_t vram_used = 0, gtt_used = 0;
};
SysfsMem read_sysfs_mem(const std::string& bdf);  // /sys/bus/pci/devices/<bdf>/mem_info_{vram,gtt}_used

// Link line for a PCI address ("PCIe 16.0 GT/s x16 (max 16.0 GT/s x16)") from src/common/pci.
// The leading "link: <speed> x<width>" is the narrowest / slowest link on the path from the card to its root port
// (wdb::PciGpu path_*), not the endpoint's own link (x16 behind the card's switch); the endpoint follows after "; ".
std::string pci_link_summary(const std::string& bdf);
std::string pci_link_summary_of(const wdb::PciGpu& g);
// Current PCIe payload ceiling in GB/s for a PCI address (pcie_ceiling_gbps of the sysfs link); 0 if unknown.
double pci_link_ceiling_gbps(const std::string& bdf);
void report_device(const char* prefix, const PhysDev& pd, const Device* d);

}  // namespace wdbt
