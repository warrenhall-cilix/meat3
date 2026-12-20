// Two-device software ICD for tests (Stage 2b, ARCH D9; docs/stage2b/P7-pacer-twin-icd.md part B and its critique).
// It exposes two physical devices, each backed by its own lavapipe VkInstance, so the layer's two-card paths (TwoCard
// topology, the two-card B selection, identity checks across two physical devices) run in Docker. Only instance-level
// calls and the identity of the physical devices are touched; physical devices, devices, queues and command buffers are
// lavapipe's own objects (lavapipe dispatches every call through its object, so either instance's entry points serve
// both). Built only with the tests (CMakeLists.txt, Linux), never shipped.
//
// Knobs (prefix WDBTWIN_, not WDB_: the layer warns about unknown WDB_* variables):
//   WDBTWIN_LVP         lavapipe library to load (default libvulkan_lvp.so)
//   WDBTWIN_LVP_B       a second copy of the library for device 1 (optional)
//   WDBTWIN_COUNT       1 or 2 devices (default 2)
//   WDBTWIN_PCI         1 (default): fake VK_EXT_pci_bus_info, device N at 0000:0(N+1):00.0; 0: deviceUUID identity only
//   WDBTWIN_SWAP        1: enumerate device 1 first
//   WDBTWIN_IDENTICAL   1: the two devices look like two identical cards (the two-card day: two RX 9070 XT): one device name
//                       (no " [twin N]" suffix), deviceType DISCRETE_GPU, same vendor / device ID / driver; only the PCI address
//                       (0000:01:00.0, 0000:02:00.0) and the deviceUUID (last two bytes 'T','0'/'1') differ
//   WDBTWIN_APP_HIDE    0 or 1: twin N is missing from every instance the Vulkan loader creates (the application's, as Mesa's
//                       device-select layer with MESA_VK_DEVICE_SELECT_FORCE_DEFAULT_DEVICE=1, DRI_PRIME or a container filter
//                       would leave it); instances created by anyone else (the WDB layer's private instance for device B, which
//                       calls the ICD directly) still see both. Told apart by the object that calls vkCreateInstance (libvulkan)
//   WDBTWIN_LOSE_AFTER  n: from the n-th queue submit on a device of twin 1 (the n-th is the first affected), every submit,
//                       fence / semaphore wait or query and wait-idle on such a device returns VK_ERROR_DEVICE_LOST (a lost
//                       submit runs nothing but still releases its signal semaphores, as a GPU reset ends pending work;
//                       a lost device's semaphores, fences and the device itself are leaked at destroy, because lavapipe
//                       cannot abort a batch that still waits and would block there)
//   WDBTWIN_HANG_AFTER  n: from the n-th submit on, submits on a device of twin 1 return VK_SUCCESS but are dropped (their
//                       fences and semaphores never signal); fence and semaphore queries are forwarded unchanged with the
//                       caller's timeout, so earlier work behaves honestly. vkQueueWaitIdle / vkDeviceWaitIdle, once a
//                       submit was dropped, sleep 5 s and return VK_ERROR_DEVICE_LOST (a driver's GPU reset), else forward
//   WDBTWIN_SPARSE_DIFF 1: twin 1 reports sparseProperties.residencyAlignedMipSize the other way round (vkGetPhysicalDeviceProperties
//                       and ...2): a pair that differs in its sparse properties (ruling 61: the layer then keeps sparse hidden)
//   WDBTWIN_TRACE       1: one stderr line per intercepted call
//   WDBTWIN_HETERO      1: twin 1 is a different card (chaos exec, docs/CHAOS_EXEC.md 3.12.1): memory types {0: HOST_VISIBLE |
//                       HOST_COHERENT (a decoy, heap 0), then lavapipe's shifted by one}; queue families {0: TRANSFER x1 (a decoy),
//                       then lavapipe's shifted by one}; min{Uniform,Storage}BufferOffsetAlignment and nonCoherentAtomSize x4,
//                       maxImageDimension2D / maxFramebufferWidth / maxFramebufferHeight halved, maxPushConstantsSize 128,
//                       VK_EXT_custom_border_color removed, deviceID + 1. The device of twin 1 translates every index back
//                       (allocation, requirement queries (bits shifted, alignment x4, size rounded up to it), host-pointer / fd
//                       properties, device queues, command pools, CONCURRENT lists, barrier families of recorded commands)
//   WDBTWIN_HETERO_NOIMG 1 (with WDBTWIN_HETERO): image requirement queries report the decoy type only (bits 0x1)
//   WDBTWIN_FAIL_DESCSETS 1 (with WDBTWIN_HETERO): vkAllocateDescriptorSets on twin 1 returns VK_ERROR_OUT_OF_POOL_MEMORY
//   WDBTWIN_ADDR        1: separate device address spaces with capture / replay (below)
//   WDBTWIN_REPLAY_REFUSE_NTH    n: (with WDBTWIN_ADDR) the n-th replay on twin 1 (an allocation carrying an opaque capture
//                       address, counted from 1 over the process, the layer's topology probe included) is refused
//   WDBTWIN_REPLAY_REFUSE_TYPES  mask: (with WDBTWIN_ADDR) every replay on twin 1 into a memory type whose bit is set is refused
//
// Address mode (WDBTWIN_ADDR=1). Lavapipe's device addresses are host pointers, so two lavapipe devices of one process never
// need capture / replay (A's addresses are valid on B anyway) and lavapipe does not offer it. In this mode each twin hands out
// device addresses of its own: twin k's memory allocated with DEVICE_ADDRESS gets an address from its own range
// [kAddrBase + k * kAddrHalf, + kAddrHalf), never the host pointer, so A's and B's addresses never coincide unless B replays
// A's. Each twin is one address space over the whole window [kAddrBase, kAddrBase + 2 * kAddrHalf) (a VM per physical device):
//   - bufferDeviceAddressCaptureReplay is reported wherever bufferDeviceAddress is (and cleared from what lavapipe is given);
//   - vkGetDeviceMemoryOpaqueCaptureAddress is the allocation's address; an allocation with
//     VkMemoryOpaqueCaptureAddressAllocateInfo is placed at that address when the range is free in that twin's space and inside
//     the window, else refused with VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS (and the two test controls above);
//   - a buffer's address follows its memory (memory address + bind offset), so its opaque capture address is 0 (as NVIDIA's
//     driver answers) and a buffer asking for a non-zero one is refused with VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS.
// Shaders: lavapipe's compiled shaders dereference the raw value they are given, which in this mode is not a host pointer. The
// twin translates at one boundary: vkCmdPushConstants rewrites every 8-byte-aligned value that lies inside a bound buffer of
// that twin's space to the host pointer behind it (an address another twin holds, or nothing, is left as it is and counted
// unresolved). Addresses stored in memory are NOT translated, so only scenarios that pass addresses in push constants (or
// only compare and store them) may run in this mode: wdb_smoke bda with WDB_SMOKE_BDA_PUSH_ONLY=1, bda_capture. One stderr
// line per twin at each vkDestroyDevice:
//   WDBTWIN_ADDR twin=<k> allocs=<n> replays=<n> placed=<n> refused=<n> pushed=<n> resolved=<n> unresolved=<n>
// (allocs: device-address allocations; replays: those with an opaque address, placed / refused; pushed: push-constant values
// inside the window, resolved / unresolved in that twin's space).
//   (WDBTWIN_ADDR and WDBTWIN_HETERO are not combined: under both, twin 1's device entry points are HETERO's)
//   WDBTWIN_DEVLOCAL    1: both twins show the memory types of a discrete card: type 0 DEVICE_LOCAL only (VRAM the CPU
//                       cannot map), type 1 HOST_VISIBLE | HOST_COHERENT (upload memory, not cached), then lavapipe's own
//                       types shifted by two (HOST_CACHED: readback memory), all on lavapipe's type 0's heap. Lavapipe's own
//                       types are all HOST_CACHED, which the layer treats as memory the CPU reads back (or, under
//                       WDB_TEST_MEM=shadow_cached, shadows and still treats as read back), so on lavapipe alone every command
//                       buffer that writes a buffer runs on both devices; with this knob a program's GPU-only buffers, uploads
//                       and readbacks land in the kinds of memory they land in on the card (docs/REALAPPS.md). Requirement
//                       queries report types 0 and 1 wherever they report lavapipe's type 0; an allocation of type 0, 1 or 2
//                       is lavapipe's type 0. Not combined with WDBTWIN_HETERO, WDBTWIN_ADDR or
//                       WDBTWIN_LVP_B (ignored under any of them)
#define _GNU_SOURCE  // dladdr (WDBTWIN_APP_HIDE)
#define VK_NO_PROTOTYPES
#include <vulkan/vk_icd.h>
#include <vulkan/vulkan.h>

#include <dlfcn.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define EXPORT __attribute__((visibility("default")))

typedef struct Lib {
    void* h;
    PFN_vkGetInstanceProcAddr gipa;
    PFN_vk_icdGetPhysicalDeviceProcAddr gpdpa;
    PFN_vk_icdNegotiateLoaderICDInterfaceVersion neg;
} Lib;

typedef struct TwinInst {
    VK_LOADER_DATA ld;  // dispatchable: the first word belongs to the loader
    int n;
    Lib* lib[2];
    VkInstance lvp[2];
    VkPhysicalDevice pd[2];  // pd[k] is twin k, whatever the enumeration order
    int hide;                // WDBTWIN_APP_HIDE: the twin this instance does not enumerate, or -1
    struct TwinInst* next;
} TwinInst;

// Devices created on a twin physical device (fault injection and the per-library device entry points).
typedef struct DevRec {
    VkDevice dev;
    int k;  // twin index
    PFN_vkGetDeviceProcAddr gdpa;
    PFN_vkDestroyDevice destroy;
} DevRec;
#define MAX_DEVS 64

static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static Lib libs[2];
static int nlibs;
static int inited;
static TwinInst* head;
static DevRec devs[MAX_DEVS];
static int fake_pci = 1, count = 2, swap_order = 0, trace = 0;
static long lose_after = 0, hang_after = 0;  // 0 = off
static int hetero = 0, hetero_noimg = 0;     // WDBTWIN_HETERO, WDBTWIN_HETERO_NOIMG
static int devlocal = 0;                     // WDBTWIN_DEVLOCAL
static int identical = 0;                    // WDBTWIN_IDENTICAL
static int app_hide = -1;                    // WDBTWIN_APP_HIDE (-1: off)
static int fail_descsets = 0;                // WDBTWIN_FAIL_DESCSETS
static atomic_long submits_k1;               // submits on devices of twin 1
static atomic_int dropped_any;
static int addr_mode = 0;
static int sparse_diff = 0;  // WDBTWIN_SPARSE_DIFF
static long refuse_nth = 0;
static unsigned long refuse_types = 0;

// The real entry points behind the fault wrappers: twin 1's library (all its devices share them: Mesa entry points take
// the object). Resolved through the device's GetDeviceProcAddr when the first wrapper is handed out.
static struct {
    PFN_vkQueueSubmit QueueSubmit;
    PFN_vkQueueSubmit2 QueueSubmit2;
    PFN_vkWaitForFences WaitForFences;
    PFN_vkGetFenceStatus GetFenceStatus;
    PFN_vkWaitSemaphores WaitSemaphores;
    PFN_vkGetSemaphoreCounterValue GetSemaphoreCounterValue;
    PFN_vkQueueWaitIdle QueueWaitIdle;
    PFN_vkDeviceWaitIdle DeviceWaitIdle;
    PFN_vkDestroySemaphore DestroySemaphore;
    PFN_vkDestroyFence DestroyFence;
} real;

#define TRACE(name)                                         \
    do {                                                    \
        if (trace) fprintf(stderr, "wdb_twin_icd: %s\n", name); \
    } while (0)

// dlsym returns an object pointer; ISO C has no conversion to a function pointer, so copy the bits.
static PFN_vkVoidFunction sym(void* h, const char* name) {
    void* p = dlsym(h, name);
    PFN_vkVoidFunction f;
    memcpy(&f, &p, sizeof f);
    return f;
}

static int load(Lib* l, const char* path) {
    l->h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!l->h) {
        fprintf(stderr, "wdb_twin_icd: dlopen %s: %s\n", path, dlerror());
        return 0;
    }
    l->gipa = (PFN_vkGetInstanceProcAddr)sym(l->h, "vk_icdGetInstanceProcAddr");
    l->gpdpa = (PFN_vk_icdGetPhysicalDeviceProcAddr)sym(l->h, "vk_icdGetPhysicalDeviceProcAddr");
    l->neg = (PFN_vk_icdNegotiateLoaderICDInterfaceVersion)sym(l->h, "vk_icdNegotiateLoaderICDInterfaceVersion");
    return l->gipa && l->neg;
}

static int flag(const char* name, int def) {
    const char* v = getenv(name);
    return v && *v ? *v != '0' : def;
}
static long num(const char* name) {
    const char* v = getenv(name);
    return v && *v ? strtol(v, NULL, 10) : 0;
}

static int init(void) {
    pthread_mutex_lock(&mu);
    if (!inited) {
        inited = 1;
        const char* a = getenv("WDBTWIN_LVP");
        const char* b = getenv("WDBTWIN_LVP_B");
        fake_pci = flag("WDBTWIN_PCI", 1);
        swap_order = flag("WDBTWIN_SWAP", 0);
        trace = flag("WDBTWIN_TRACE", 0);
        const char* c = getenv("WDBTWIN_COUNT");
        count = c && *c == '1' ? 1 : 2;
        lose_after = num("WDBTWIN_LOSE_AFTER");
        hang_after = num("WDBTWIN_HANG_AFTER");
        hetero = flag("WDBTWIN_HETERO", 0);
        identical = flag("WDBTWIN_IDENTICAL", 0);
        {
            const char* h = getenv("WDBTWIN_APP_HIDE");
            app_hide = h && (h[0] == '0' || h[0] == '1') && !h[1] ? h[0] - '0' : -1;
        }
        hetero_noimg = hetero && flag("WDBTWIN_HETERO_NOIMG", 0);
        fail_descsets = hetero && flag("WDBTWIN_FAIL_DESCSETS", 0);
        addr_mode = flag("WDBTWIN_ADDR", 0);
        sparse_diff = flag("WDBTWIN_SPARSE_DIFF", 0);
        devlocal = !hetero && !addr_mode && flag("WDBTWIN_DEVLOCAL", 0);
        refuse_nth = num("WDBTWIN_REPLAY_REFUSE_NTH");
        refuse_types = (unsigned long)num("WDBTWIN_REPLAY_REFUSE_TYPES");
        if (load(&libs[0], a && *a ? a : "libvulkan_lvp.so")) nlibs = 1;
        if (nlibs && b && *b && load(&libs[1], b)) nlibs = 2;
        if (nlibs == 2) devlocal = 0;  // its device entry points are kept once for both twins: one library only
        if (trace)
            fprintf(stderr, "wdb_twin_icd: libs=%d count=%d pci=%d swap=%d identical=%d app_hide=%d lose_after=%ld hang_after=%ld addr=%d refuse_nth=%ld refuse_types=0x%lx\n",
                    nlibs, count, fake_pci, swap_order, identical, app_hide, lose_after, hang_after, addr_mode, refuse_nth, refuse_types);
    }
    int ok = nlibs > 0;
    pthread_mutex_unlock(&mu);
    return ok;
}

static TwinInst* T(VkInstance i) { return (TwinInst*)(void*)i; }

static int pd_index(VkPhysicalDevice pd, TwinInst** owner) {
    pthread_mutex_lock(&mu);
    for (TwinInst* t = head; t; t = t->next)
        for (int k = 0; k < t->n; ++k)
            if (t->pd[k] == pd) {
                if (owner) *owner = t;
                pthread_mutex_unlock(&mu);
                return k;
            }
    pthread_mutex_unlock(&mu);
    return -1;
}

// A physical-device function from the device's own lavapipe instance.
static PFN_vkVoidFunction pd_fn(VkPhysicalDevice pd, const char* name) {
    TwinInst* t = NULL;
    int k = pd_index(pd, &t);
    if (k < 0) return libs[0].gipa(VK_NULL_HANDLE, name);
    return t->lib[k]->gipa(t->lvp[k], name);
}
#define LFN(lib, inst, type, name) ((type)(lib)->gipa((inst), name))

static int dev_find(VkDevice d, DevRec* out) {
    int found = 0;
    pthread_mutex_lock(&mu);
    for (int i = 0; i < MAX_DEVS; ++i)
        if (devs[i].dev == d) {
            if (out) *out = devs[i];
            found = 1;
            break;
        }
    pthread_mutex_unlock(&mu);
    return found;
}

// ---- instance -----------------------------------------------------------------------------------------------------
// WDBTWIN_APP_HIDE: is `caller` (a return address) inside the Vulkan loader (libvulkan.so*)?
static int called_by_loader(void* caller) {
    Dl_info di;
    if (!caller || !dladdr(caller, &di) || !di.dli_fname) return 0;
    const char* b = strrchr(di.dli_fname, '/');
    return strncmp(b ? b + 1 : di.dli_fname, "libvulkan.so", 12) == 0;
}

static VKAPI_ATTR VkResult VKAPI_CALL t_CreateInstance(const VkInstanceCreateInfo* ci, const VkAllocationCallbacks* al, VkInstance* out) {
    TRACE("vkCreateInstance");
    void* caller = __builtin_return_address(0);
    if (!init()) return VK_ERROR_INITIALIZATION_FAILED;
    TwinInst* t = calloc(1, sizeof *t);
    if (!t) return VK_ERROR_OUT_OF_HOST_MEMORY;
    set_loader_magic_value(t);
    t->n = count;
    t->hide = (app_hide >= 0 && app_hide < count && called_by_loader(caller)) ? app_hide : -1;
    if (trace) fprintf(stderr, "wdb_twin_icd: instance %p hides twin %d\n", (void*)t, t->hide);
    for (int k = 0; k < t->n; ++k) {
        t->lib[k] = &libs[(k == 1 && nlibs == 2) ? 1 : 0];
        PFN_vkCreateInstance create = LFN(t->lib[k], VK_NULL_HANDLE, PFN_vkCreateInstance, "vkCreateInstance");
        VkResult r = create(ci, al, &t->lvp[k]);
        uint32_t one = 1;
        if (r == VK_SUCCESS) {
            PFN_vkEnumeratePhysicalDevices en = LFN(t->lib[k], t->lvp[k], PFN_vkEnumeratePhysicalDevices, "vkEnumeratePhysicalDevices");
            r = en(t->lvp[k], &one, &t->pd[k]);
            if (r == VK_INCOMPLETE) r = VK_SUCCESS;
            if (r == VK_SUCCESS && !one) r = VK_ERROR_INITIALIZATION_FAILED;
            if (r != VK_SUCCESS) LFN(t->lib[k], t->lvp[k], PFN_vkDestroyInstance, "vkDestroyInstance")(t->lvp[k], al);
        }
        if (r != VK_SUCCESS) {  // roll back what was made
            for (int j = 0; j < k; ++j) LFN(t->lib[j], t->lvp[j], PFN_vkDestroyInstance, "vkDestroyInstance")(t->lvp[j], al);
            free(t);
            return r;
        }
    }
    pthread_mutex_lock(&mu);
    t->next = head;
    head = t;
    pthread_mutex_unlock(&mu);
    *out = (VkInstance)(void*)t;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL t_DestroyInstance(VkInstance i, const VkAllocationCallbacks* al) {
    TRACE("vkDestroyInstance");
    if (!i) return;
    TwinInst* t = T(i);
    pthread_mutex_lock(&mu);
    for (TwinInst** p = &head; *p; p = &(*p)->next)
        if (*p == t) {
            *p = t->next;
            break;
        }
    pthread_mutex_unlock(&mu);
    for (int k = 0; k < t->n; ++k)
        if (t->lvp[k]) LFN(t->lib[k], t->lvp[k], PFN_vkDestroyInstance, "vkDestroyInstance")(t->lvp[k], al);
    free(t);
}

// Enumeration position j holds twin order[j] (WDBTWIN_APP_HIDE: the hidden twin is skipped).
static int order_of(const TwinInst* t, uint32_t j) {
    int o = (swap_order && t->n == 2) ? 1 - (int)j : (int)j;
    if (t->hide >= 0 && t->n == 2 && o == t->hide) o = 1 - o;  // only position 0 is ever asked for then
    return o;
}
static uint32_t visible(const TwinInst* t) { return (uint32_t)t->n - (t->hide >= 0 ? 1u : 0u); }

static VKAPI_ATTR VkResult VKAPI_CALL t_EnumeratePhysicalDevices(VkInstance i, uint32_t* n, VkPhysicalDevice* pd) {
    TRACE("vkEnumeratePhysicalDevices");
    TwinInst* t = T(i);
    const uint32_t have = visible(t);
    if (!pd) {
        *n = have;
        return VK_SUCCESS;
    }
    uint32_t w = *n < have ? *n : have;
    for (uint32_t j = 0; j < w; ++j) pd[j] = t->pd[order_of(t, j)];
    *n = w;
    return w < have ? VK_INCOMPLETE : VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL t_EnumeratePhysicalDeviceGroups(VkInstance i, uint32_t* n, VkPhysicalDeviceGroupProperties* g) {
    TRACE("vkEnumeratePhysicalDeviceGroups");
    TwinInst* t = T(i);
    const uint32_t have = visible(t);
    if (!g) {
        *n = have;
        return VK_SUCCESS;
    }
    uint32_t w = *n < have ? *n : have;
    for (uint32_t j = 0; j < w; ++j) {
        g[j].physicalDeviceCount = 1;
        memset(g[j].physicalDevices, 0, sizeof g[j].physicalDevices);
        g[j].physicalDevices[0] = t->pd[order_of(t, j)];
        g[j].subsetAllocation = VK_FALSE;
    }
    *n = w;
    return w < have ? VK_INCOMPLETE : VK_SUCCESS;
}

// ---- identity -----------------------------------------------------------------------------------------------------
static void patch_uuid(uint8_t* u, int k) {
    u[14] = 'T';
    u[15] = (uint8_t)('0' + k);
}
static void patch_props(VkPhysicalDeviceProperties* p, int k) {
    if (sparse_diff && k == 1) p->sparseProperties.residencyAlignedMipSize = !p->sparseProperties.residencyAlignedMipSize;
    if (identical) {  // two identical cards: one name, both discrete; the UUID and the PCI address still differ
        p->deviceType = VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU;
        return;
    }
    size_t l = strlen(p->deviceName);
    snprintf(p->deviceName + l, sizeof p->deviceName - l, " [twin %d]", k);
    if (hetero && k == 1) {  // a smaller, differently aligned card
        p->deviceID += 1;
        p->limits.minUniformBufferOffsetAlignment *= 4;
        p->limits.minStorageBufferOffsetAlignment *= 4;
        p->limits.nonCoherentAtomSize *= 4;
        p->limits.maxImageDimension2D /= 2;
        p->limits.maxFramebufferWidth /= 2;
        p->limits.maxFramebufferHeight /= 2;
        p->limits.maxPushConstantsSize = 128;
    }
}

static VKAPI_ATTR void VKAPI_CALL t_GetPhysicalDeviceProperties(VkPhysicalDevice pd, VkPhysicalDeviceProperties* p) {
    TRACE("vkGetPhysicalDeviceProperties");
    ((PFN_vkGetPhysicalDeviceProperties)pd_fn(pd, "vkGetPhysicalDeviceProperties"))(pd, p);
    int k = pd_index(pd, NULL);
    if (k >= 0) patch_props(p, k);
}

static VKAPI_ATTR void VKAPI_CALL t_GetPhysicalDeviceProperties2(VkPhysicalDevice pd, VkPhysicalDeviceProperties2* p) {
    TRACE("vkGetPhysicalDeviceProperties2");
    // An API 1.0 instance (vkcube) has only the KHR name: the loader routes vkGetPhysicalDeviceProperties2KHR here.
    PFN_vkGetPhysicalDeviceProperties2 f = (PFN_vkGetPhysicalDeviceProperties2)pd_fn(pd, "vkGetPhysicalDeviceProperties2");
    if (!f) f = (PFN_vkGetPhysicalDeviceProperties2)pd_fn(pd, "vkGetPhysicalDeviceProperties2KHR");
    if (!f) return;
    f(pd, p);
    int k = pd_index(pd, NULL);
    if (k < 0) return;
    patch_props(&p->properties, k);
    for (VkBaseOutStructure* s = (VkBaseOutStructure*)p->pNext; s; s = s->pNext) {
        if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES)
            patch_uuid(((VkPhysicalDeviceIDProperties*)(void*)s)->deviceUUID, k);
        else if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_PROPERTIES)
            patch_uuid(((VkPhysicalDeviceVulkan11Properties*)(void*)s)->deviceUUID, k);
        else if (fake_pci && s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PCI_BUS_INFO_PROPERTIES_EXT) {
            VkPhysicalDevicePCIBusInfoPropertiesEXT* b = (VkPhysicalDevicePCIBusInfoPropertiesEXT*)(void*)s;
            b->pciDomain = 0;
            b->pciBus = (uint32_t)(k + 1);
            b->pciDevice = 0;
            b->pciFunction = 0;
        }
    }
}

static VKAPI_ATTR VkResult VKAPI_CALL t_EnumerateDeviceExtensionProperties(VkPhysicalDevice pd, const char* layer, uint32_t* n,
                                                                         VkExtensionProperties* e) {
    TRACE("vkEnumerateDeviceExtensionProperties");
    PFN_vkEnumerateDeviceExtensionProperties f = (PFN_vkEnumerateDeviceExtensionProperties)pd_fn(pd, "vkEnumerateDeviceExtensionProperties");
    const int drop_cbc = hetero && pd_index(pd, NULL) == 1;  // WDBTWIN_HETERO: twin 1 lacks VK_EXT_custom_border_color
    if ((!fake_pci && !drop_cbc) || layer) return f(pd, layer, n, e);
    uint32_t real_n = 0;
    VkResult r = f(pd, NULL, &real_n, NULL);
    if (r != VK_SUCCESS) return r;
    VkExtensionProperties* tmp = calloc(real_n + 1, sizeof *tmp);
    if (!tmp) return VK_ERROR_OUT_OF_HOST_MEMORY;
    r = f(pd, NULL, &real_n, tmp);
    uint32_t have = 0;
    for (uint32_t j = 0; j < real_n; ++j)
        if (!drop_cbc || strcmp(tmp[j].extensionName, "VK_EXT_custom_border_color") != 0) tmp[have++] = tmp[j];
    if (fake_pci) {
        snprintf(tmp[have].extensionName, sizeof tmp[have].extensionName, "%s", VK_EXT_PCI_BUS_INFO_EXTENSION_NAME);
        tmp[have].specVersion = VK_EXT_PCI_BUS_INFO_SPEC_VERSION;
        ++have;
    }
    if (!e) {
        free(tmp);
        *n = have;
        return VK_SUCCESS;
    }
    uint32_t w = *n < have ? *n : have;
    memcpy(e, tmp, w * sizeof *e);
    free(tmp);
    *n = w;
    return w < have ? VK_INCOMPLETE : r;
}

// ---- address mode (WDBTWIN_ADDR, see the header comment) ----------------------------------------------------------
#define kAddrBase 0x00005e0000000000ull
#define kAddrHalf 0x0000010000000000ull  // 1 TiB per twin's natural range
#define kAddrAlign 0x10000ull

typedef struct AMem {
    VkDeviceMemory mem;
    uint64_t addr, size;
} AMem;
typedef struct ABuf {
    VkBuffer buf;
    VkDeviceMemory mem;  // 0 until bound (or bound to memory without an address)
    uint64_t size, addr, real;
} ABuf;
typedef struct Space {
    AMem* m;
    int nm, cm;
    ABuf* b;
    int nb, cb;
    uint64_t cursor;
    long allocs, replays, placed, refused, pushed, resolved, unresolved;
} Space;
static Space spaces[2];
static pthread_mutex_t amu = PTHREAD_MUTEX_INITIALIZER;

// The real entry points per twin (two lavapipe copies may differ), resolved through a device of that twin on first use.
typedef struct AReal {
    PFN_vkAllocateMemory AllocateMemory;
    PFN_vkFreeMemory FreeMemory;
    PFN_vkCreateBuffer CreateBuffer;
    PFN_vkDestroyBuffer DestroyBuffer;
    PFN_vkBindBufferMemory BindBufferMemory;
    PFN_vkBindBufferMemory2 BindBufferMemory2;
    PFN_vkGetBufferDeviceAddress GetBufferDeviceAddress;
    PFN_vkCmdPushConstants CmdPushConstants;
} AReal;
static AReal areal[2];

static int twin_of(VkDevice d) {
    DevRec r;
    return dev_find(d, &r) ? r.k : -1;
}

static int overlaps(const Space* s, uint64_t a, uint64_t size) {
    for (int i = 0; i < s->nm; ++i)
        if (a < s->m[i].addr + s->m[i].size && s->m[i].addr < a + size) return 1;
    return 0;
}

static const void* find_node(const void* chain, VkStructureType t) {
    for (const VkBaseInStructure* n = (const VkBaseInStructure*)chain; n; n = n->pNext)
        if (n->sType == t) return n;
    return NULL;
}

static VKAPI_ATTR VkResult VKAPI_CALL a_AllocateMemory(VkDevice d, const VkMemoryAllocateInfo* ai, const VkAllocationCallbacks* al, VkDeviceMemory* out) {
    const int k = twin_of(d);
    const VkMemoryAllocateFlagsInfo* fl = (const VkMemoryAllocateFlagsInfo*)find_node(ai->pNext, VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO);
    const VkMemoryOpaqueCaptureAddressAllocateInfo* oi =
        (const VkMemoryOpaqueCaptureAddressAllocateInfo*)find_node(ai->pNext, VK_STRUCTURE_TYPE_MEMORY_OPAQUE_CAPTURE_ADDRESS_ALLOCATE_INFO);
    const AReal* R = &areal[k < 0 ? 0 : k];
    if (k < 0 || !fl || !(fl->flags & VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT)) return R->AllocateMemory(d, ai, al, out);
    const uint64_t size = (ai->allocationSize + kAddrAlign - 1) & ~(kAddrAlign - 1);
    const uint64_t want = oi ? oi->opaqueCaptureAddress : 0;
    uint64_t at = 0;
    pthread_mutex_lock(&amu);
    Space* s = &spaces[k];
    s->allocs++;
    if (want) {
        const long n = ++s->replays;
        const int refuse = k == 1 && ((refuse_nth > 0 && n == refuse_nth) ||
                                      (ai->memoryTypeIndex < 8u * sizeof refuse_types && ((refuse_types >> ai->memoryTypeIndex) & 1ul)));
        const int inside = want >= kAddrBase && want + size <= kAddrBase + 2 * kAddrHalf && (want & (kAddrAlign - 1)) == 0;
        if (refuse || !inside || overlaps(s, want, size)) {
            s->refused++;
            pthread_mutex_unlock(&amu);
            if (trace)
                fprintf(stderr, "wdb_twin_icd: twin %d refuses replay #%ld at 0x%llx (%s)\n", k, n, (unsigned long long)want,
                        refuse ? "test control" : !inside ? "outside the window" : "taken");
            return VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS;
        }
        s->placed++;
        at = want;
    } else {
        if (!s->cursor) s->cursor = kAddrBase + (unsigned long long)k * kAddrHalf;
        while (overlaps(s, s->cursor, size)) s->cursor += kAddrAlign;
        at = s->cursor;
        s->cursor += size;
    }
    // Reserve the range before the real call (another thread's replay must not take it meanwhile).
    if (s->nm == s->cm) {
        int c = s->cm ? 2 * s->cm : 64;
        AMem* m = realloc(s->m, (size_t)c * sizeof *m);
        if (!m) {
            pthread_mutex_unlock(&amu);
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }
        s->m = m;
        s->cm = c;
    }
    s->m[s->nm++] = (AMem){VK_NULL_HANDLE, at, size};
    pthread_mutex_unlock(&amu);
    VkResult r = R->AllocateMemory(d, ai, al, out);
    pthread_mutex_lock(&amu);
    for (int i = 0; i < s->nm; ++i)
        if (s->m[i].addr == at && s->m[i].mem == VK_NULL_HANDLE) {
            if (r == VK_SUCCESS) s->m[i].mem = *out;
            else s->m[i] = s->m[--s->nm];
            break;
        }
    pthread_mutex_unlock(&amu);
    return r;
}

static VKAPI_ATTR void VKAPI_CALL a_FreeMemory(VkDevice d, VkDeviceMemory mem, const VkAllocationCallbacks* al) {
    const int k = twin_of(d);
    if (k >= 0 && mem) {
        pthread_mutex_lock(&amu);
        Space* s = &spaces[k];
        for (int i = 0; i < s->nm; ++i)
            if (s->m[i].mem == mem) {
                s->m[i] = s->m[--s->nm];
                break;
            }
        pthread_mutex_unlock(&amu);
    }
    areal[k < 0 ? 0 : k].FreeMemory(d, mem, al);
}

static VKAPI_ATTR uint64_t VKAPI_CALL a_GetDeviceMemoryOpaqueCaptureAddress(VkDevice d, const VkDeviceMemoryOpaqueCaptureAddressInfo* i) {
    const int k = twin_of(d);
    uint64_t a = 0;
    if (k < 0 || !i) return 0;
    pthread_mutex_lock(&amu);
    for (int j = 0; j < spaces[k].nm; ++j)
        if (spaces[k].m[j].mem == i->memory) a = spaces[k].m[j].addr;
    pthread_mutex_unlock(&amu);
    return a;
}

static VKAPI_ATTR VkResult VKAPI_CALL a_CreateBuffer(VkDevice d, const VkBufferCreateInfo* ci, const VkAllocationCallbacks* al, VkBuffer* out) {
    const int k = twin_of(d);
    const AReal* R = &areal[k < 0 ? 0 : k];
    const VkBufferOpaqueCaptureAddressCreateInfo* bo =
        (const VkBufferOpaqueCaptureAddressCreateInfo*)find_node(ci->pNext, VK_STRUCTURE_TYPE_BUFFER_OPAQUE_CAPTURE_ADDRESS_CREATE_INFO);
    if (bo && bo->opaqueCaptureAddress) return VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS;  // this twin's buffers capture 0
    VkBufferCreateInfo c = *ci;
    c.flags &= ~(VkBufferCreateFlags)VK_BUFFER_CREATE_DEVICE_ADDRESS_CAPTURE_REPLAY_BIT;  // lavapipe has no capture / replay
    VkResult r = R->CreateBuffer(d, &c, al, out);
    if (r != VK_SUCCESS || k < 0) return r;
    pthread_mutex_lock(&amu);
    Space* s = &spaces[k];
    if (s->nb == s->cb) {
        int n = s->cb ? 2 * s->cb : 256;
        ABuf* b = realloc(s->b, (size_t)n * sizeof *b);
        if (b) {
            s->b = b;
            s->cb = n;
        }
    }
    if (s->nb < s->cb) s->b[s->nb++] = (ABuf){*out, VK_NULL_HANDLE, ci->size, 0, 0};
    pthread_mutex_unlock(&amu);
    return r;
}

static VKAPI_ATTR void VKAPI_CALL a_DestroyBuffer(VkDevice d, VkBuffer b, const VkAllocationCallbacks* al) {
    const int k = twin_of(d);
    if (k >= 0 && b) {
        pthread_mutex_lock(&amu);
        Space* s = &spaces[k];
        for (int i = 0; i < s->nb; ++i)
            if (s->b[i].buf == b) {
                s->b[i] = s->b[--s->nb];
                break;
            }
        pthread_mutex_unlock(&amu);
    }
    areal[k < 0 ? 0 : k].DestroyBuffer(d, b, al);
}

// After a successful bind: the buffer's address in this twin's space and the host pointer behind it.
static void note_bind(VkDevice d, int k, VkBuffer b, VkDeviceMemory mem, VkDeviceSize off) {
    uint64_t base = 0;
    pthread_mutex_lock(&amu);
    for (int i = 0; i < spaces[k].nm; ++i)
        if (spaces[k].m[i].mem == mem) base = spaces[k].m[i].addr;
    pthread_mutex_unlock(&amu);
    if (!base) return;
    VkBufferDeviceAddressInfo bi = {VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, NULL, b};
    const uint64_t host = areal[k].GetBufferDeviceAddress ? areal[k].GetBufferDeviceAddress(d, &bi) : 0;
    pthread_mutex_lock(&amu);
    for (int i = 0; i < spaces[k].nb; ++i)
        if (spaces[k].b[i].buf == b) {
            spaces[k].b[i].mem = mem;
            spaces[k].b[i].addr = base + off;
            spaces[k].b[i].real = host;
        }
    pthread_mutex_unlock(&amu);
}

static VKAPI_ATTR VkResult VKAPI_CALL a_BindBufferMemory(VkDevice d, VkBuffer b, VkDeviceMemory mem, VkDeviceSize off) {
    const int k = twin_of(d);
    VkResult r = areal[k < 0 ? 0 : k].BindBufferMemory(d, b, mem, off);
    if (r == VK_SUCCESS && k >= 0) note_bind(d, k, b, mem, off);
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL a_BindBufferMemory2(VkDevice d, uint32_t n, const VkBindBufferMemoryInfo* bi) {
    const int k = twin_of(d);
    VkResult r = areal[k < 0 ? 0 : k].BindBufferMemory2(d, n, bi);
    if (r == VK_SUCCESS && k >= 0)
        for (uint32_t i = 0; i < n; ++i) note_bind(d, k, bi[i].buffer, bi[i].memory, bi[i].memoryOffset);
    return r;
}

static VKAPI_ATTR VkDeviceAddress VKAPI_CALL a_GetBufferDeviceAddress(VkDevice d, const VkBufferDeviceAddressInfo* i) {
    const int k = twin_of(d);
    uint64_t a = 0;
    if (k >= 0) {
        pthread_mutex_lock(&amu);
        for (int j = 0; j < spaces[k].nb; ++j)
            if (spaces[k].b[j].buf == i->buffer) a = spaces[k].b[j].addr;
        pthread_mutex_unlock(&amu);
    }
    return a ? a : areal[k < 0 ? 0 : k].GetBufferDeviceAddress(d, i);
}

static VKAPI_ATTR uint64_t VKAPI_CALL a_GetBufferOpaqueCaptureAddress(VkDevice d, const VkBufferDeviceAddressInfo* i) {
    (void)d;
    (void)i;
    return 0;  // a buffer's address follows its memory
}

// The push-constant boundary: values inside a bound buffer of twin k's space become the host pointer behind them.
static void push_translate(int k, uint32_t offset, uint32_t size, const void* in, void* out) {
    memcpy(out, in, size);
    long pushed = 0, resolved = 0;
    pthread_mutex_lock(&amu);
    const Space* s = &spaces[k];
    for (uint32_t i = (8 - offset % 8) % 8; i + 8 <= size; i += 8) {
        uint64_t v;
        memcpy(&v, (const char*)in + i, 8);
        if (v < kAddrBase || v >= kAddrBase + 2 * kAddrHalf) continue;
        ++pushed;
        for (int j = 0; j < s->nb; ++j)
            if (s->b[j].addr && s->b[j].real && v >= s->b[j].addr && v < s->b[j].addr + s->b[j].size) {
                const uint64_t r = s->b[j].real + (v - s->b[j].addr);
                memcpy((char*)out + i, &r, 8);
                ++resolved;
                break;
            }
    }
    spaces[k].pushed += pushed;
    spaces[k].resolved += resolved;
    spaces[k].unresolved += pushed - resolved;
    pthread_mutex_unlock(&amu);
}
#define PUSH_FN(K)                                                                                                         \
    static VKAPI_ATTR void VKAPI_CALL a_CmdPushConstants##K(VkCommandBuffer cb, VkPipelineLayout l, VkShaderStageFlags st, uint32_t off, \
                                                            uint32_t size, const void* v) {                                \
        char tmp[256];                                                                                                     \
        if (size > sizeof tmp || !v) {                                                                                     \
            areal[K].CmdPushConstants(cb, l, st, off, size, v);                                                            \
            return;                                                                                                        \
        }                                                                                                                  \
        push_translate(K, off, size, v, tmp);                                                                              \
        areal[K].CmdPushConstants(cb, l, st, off, size, tmp);                                                              \
    }
PUSH_FN(0)
PUSH_FN(1)

static void addr_report(int k) {
    pthread_mutex_lock(&amu);
    const Space* s = &spaces[k];
    fprintf(stderr, "WDBTWIN_ADDR twin=%d allocs=%ld replays=%ld placed=%ld refused=%ld pushed=%ld resolved=%ld unresolved=%ld\n", k, s->allocs,
            s->replays, s->placed, s->refused, s->pushed, s->resolved, s->unresolved);
    pthread_mutex_unlock(&amu);
}

static PFN_vkVoidFunction addr_wrapper(VkDevice d, int k, PFN_vkGetDeviceProcAddr gdpa, const char* n) {
#define A(name, field, fn, realname)                                                       \
    if (!strcmp(n, name)) {                                                                 \
        pthread_mutex_lock(&amu);                                                           \
        if (!areal[k].field) areal[k].field = (__typeof__(areal[k].field))gdpa(d, realname); \
        pthread_mutex_unlock(&amu);                                                         \
        return areal[k].field ? (PFN_vkVoidFunction)fn : NULL;                              \
    }
    // note_bind needs the real vkGetBufferDeviceAddress whatever the application asks for first
    pthread_mutex_lock(&amu);
    if (!areal[k].GetBufferDeviceAddress) areal[k].GetBufferDeviceAddress = (PFN_vkGetBufferDeviceAddress)gdpa(d, "vkGetBufferDeviceAddress");
    pthread_mutex_unlock(&amu);
    A("vkAllocateMemory", AllocateMemory, a_AllocateMemory, "vkAllocateMemory")
    A("vkFreeMemory", FreeMemory, a_FreeMemory, "vkFreeMemory")
    A("vkCreateBuffer", CreateBuffer, a_CreateBuffer, "vkCreateBuffer")
    A("vkDestroyBuffer", DestroyBuffer, a_DestroyBuffer, "vkDestroyBuffer")
    A("vkBindBufferMemory", BindBufferMemory, a_BindBufferMemory, "vkBindBufferMemory")
    A("vkBindBufferMemory2", BindBufferMemory2, a_BindBufferMemory2, "vkBindBufferMemory2")
    A("vkBindBufferMemory2KHR", BindBufferMemory2, a_BindBufferMemory2, "vkBindBufferMemory2")
    A("vkGetBufferDeviceAddress", GetBufferDeviceAddress, a_GetBufferDeviceAddress, "vkGetBufferDeviceAddress")
    A("vkGetBufferDeviceAddressKHR", GetBufferDeviceAddress, a_GetBufferDeviceAddress, "vkGetBufferDeviceAddress")
    A("vkGetBufferDeviceAddressEXT", GetBufferDeviceAddress, a_GetBufferDeviceAddress, "vkGetBufferDeviceAddress")
    A("vkCmdPushConstants", CmdPushConstants, (k ? a_CmdPushConstants1 : a_CmdPushConstants0), "vkCmdPushConstants")
#undef A
    if (!strcmp(n, "vkGetDeviceMemoryOpaqueCaptureAddress") || !strcmp(n, "vkGetDeviceMemoryOpaqueCaptureAddressKHR"))
        return (PFN_vkVoidFunction)a_GetDeviceMemoryOpaqueCaptureAddress;
    if (!strcmp(n, "vkGetBufferOpaqueCaptureAddress") || !strcmp(n, "vkGetBufferOpaqueCaptureAddressKHR"))
        return (PFN_vkVoidFunction)a_GetBufferOpaqueCaptureAddress;
    return NULL;
}

// Features: capture / replay wherever bufferDeviceAddress is (address mode only).
static VKAPI_ATTR void VKAPI_CALL t_GetPhysicalDeviceFeatures2(VkPhysicalDevice pd, VkPhysicalDeviceFeatures2* f) {
    TRACE("vkGetPhysicalDeviceFeatures2");
    PFN_vkGetPhysicalDeviceFeatures2 fn = (PFN_vkGetPhysicalDeviceFeatures2)pd_fn(pd, "vkGetPhysicalDeviceFeatures2");
    if (!fn) fn = (PFN_vkGetPhysicalDeviceFeatures2)pd_fn(pd, "vkGetPhysicalDeviceFeatures2KHR");
    if (!fn) return;
    fn(pd, f);
    if (!addr_mode || pd_index(pd, NULL) < 0) return;
    for (VkBaseOutStructure* s = (VkBaseOutStructure*)f->pNext; s; s = s->pNext) {
        if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES) {
            VkPhysicalDeviceVulkan12Features* v = (VkPhysicalDeviceVulkan12Features*)(void*)s;
            if (v->bufferDeviceAddress) v->bufferDeviceAddressCaptureReplay = VK_TRUE;
        } else if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES) {
            VkPhysicalDeviceBufferDeviceAddressFeatures* v = (VkPhysicalDeviceBufferDeviceAddressFeatures*)(void*)s;
            if (v->bufferDeviceAddress) v->bufferDeviceAddressCaptureReplay = VK_TRUE;
        }
    }
}

// vkCreateDevice: lavapipe would refuse the faked feature (Mesa checks every requested feature). Cleared in the caller's chain
// for the call and restored after it (the chain is the caller's; a test ICD may do this).
static void replay_feature_slots(const VkDeviceCreateInfo* ci, VkBool32** out, int max) {
    int n = 0;
    for (const VkBaseInStructure* s = (const VkBaseInStructure*)ci->pNext; s && n < max; s = s->pNext) {
        if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES)
            out[n++] = &((VkPhysicalDeviceVulkan12Features*)(void*)s)->bufferDeviceAddressCaptureReplay;
        else if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES)
            out[n++] = &((VkPhysicalDeviceBufferDeviceAddressFeatures*)(void*)s)->bufferDeviceAddressCaptureReplay;
    }
    for (int i = n; i < max; ++i) out[i] = NULL;
}

static int lost(void);

// ---- device -------------------------------------------------------------------------------------------------------
static VKAPI_ATTR VkResult VKAPI_CALL t_CreateDevice(VkPhysicalDevice pd, const VkDeviceCreateInfo* ci, const VkAllocationCallbacks* al,
                                                    VkDevice* out) {
    TRACE("vkCreateDevice");
    TwinInst* t = NULL;
    int k = pd_index(pd, &t);
    PFN_vkCreateDevice f = (PFN_vkCreateDevice)pd_fn(pd, "vkCreateDevice");
    VkDeviceCreateInfo c = *ci;
    const char* names[256];
    uint32_t m = 0;
    for (uint32_t j = 0; j < ci->enabledExtensionCount && m < 256; ++j)  // lavapipe would refuse the faked extension
        if (strcmp(ci->ppEnabledExtensionNames[j], VK_EXT_PCI_BUS_INFO_EXTENSION_NAME) != 0) names[m++] = ci->ppEnabledExtensionNames[j];
    c.enabledExtensionCount = m;
    c.ppEnabledExtensionNames = names;
    VkDeviceQueueCreateInfo qi[16];
    if (hetero && k == 1) {  // WDBTWIN_HETERO: families 0 (the decoy) and 1.. are lavapipe's 0.. (one info per lavapipe family)
        uint32_t nq = 0;
        for (uint32_t j = 0; j < ci->queueCreateInfoCount && nq < 16; ++j) {
            VkDeviceQueueCreateInfo q = ci->pQueueCreateInfos[j];
            q.queueFamilyIndex = q.queueFamilyIndex ? q.queueFamilyIndex - 1 : 0;
            int dup = -1;
            for (uint32_t x = 0; x < nq; ++x)
                if (qi[x].queueFamilyIndex == q.queueFamilyIndex) dup = (int)x;
            if (dup < 0) qi[nq++] = q;
            else if (q.queueCount > qi[dup].queueCount) qi[dup] = q;
        }
        c.queueCreateInfoCount = nq;
        c.pQueueCreateInfos = qi;
    }
    VkBool32* slots[4] = {NULL, NULL, NULL, NULL};
    VkBool32 saved[4] = {0, 0, 0, 0};
    if (addr_mode) {
        replay_feature_slots(ci, slots, 4);
        for (int i = 0; i < 4; ++i)
            if (slots[i]) {
                saved[i] = *slots[i];
                *slots[i] = VK_FALSE;
            }
    }
    VkResult r = f(pd, &c, al, out);
    for (int i = 0; i < 4; ++i)
        if (slots[i]) *slots[i] = saved[i];
    if (r != VK_SUCCESS || k < 0) return r;
    PFN_vkGetDeviceProcAddr gdpa = LFN(t->lib[k], t->lvp[k], PFN_vkGetDeviceProcAddr, "vkGetDeviceProcAddr");
    DevRec rec = {*out, k, gdpa, (PFN_vkDestroyDevice)gdpa(*out, "vkDestroyDevice")};
    pthread_mutex_lock(&mu);
    for (int i = 0; i < MAX_DEVS; ++i)
        if (!devs[i].dev) {
            devs[i] = rec;
            break;
        }
    pthread_mutex_unlock(&mu);
    return r;
}

static VKAPI_ATTR void VKAPI_CALL t_DestroyDevice(VkDevice d, const VkAllocationCallbacks* al) {
    TRACE("vkDestroyDevice");
    if (!d) return;
    PFN_vkDestroyDevice destroy = NULL;
    int k = -1;
    pthread_mutex_lock(&mu);
    for (int i = 0; i < MAX_DEVS; ++i)
        if (devs[i].dev == d) {
            destroy = devs[i].destroy;
            k = devs[i].k;
            memset(&devs[i], 0, sizeof devs[i]);
            break;
        }
    pthread_mutex_unlock(&mu);
    if (addr_mode && k >= 0) addr_report(k);
    // A lost device is leaked: lavapipe's destroy waits for every queued batch, and a batch blocked on a semaphore the
    // application signals on the host (which a degraded B no longer receives) would hang it, where a real driver tears a
    // lost device down at once.
    if (k == 1 && lost()) {
        if (trace) fprintf(stderr, "wdb_twin_icd: lost device leaked at vkDestroyDevice\n");
        return;
    }
    if (!destroy) destroy = (PFN_vkDestroyDevice)libs[0].gipa(VK_NULL_HANDLE, "vkDestroyDevice");
    if (destroy) destroy(d, al);
}

// ---- fault injection on the devices of twin 1 ---------------------------------------------------------------------
// One count over every such device (the layer's B; the application's only under WDBTWIN_SWAP). Submit number c (from 1)
// is affected when c >= n.
static int lost(void) { return lose_after > 0 && atomic_load(&submits_k1) >= lose_after; }
static int count_submit(void) {
    const long c = atomic_fetch_add(&submits_k1, 1) + 1;
    if (lose_after > 0 && c >= lose_after) return 1;
    if (hang_after > 0 && c >= hang_after) return 2;
    return 0;
}

// A lost submit still signals what it would have signalled (no waits, no work): a GPU reset ends every pending batch, so
// nothing that waits on it (a wait-before-signal on a timeline, a later batch on the same queue) may stay blocked inside
// lavapipe, which would hang the process at teardown where a real driver would not.
static void signal_only(VkQueue q, uint32_t n, const VkSubmitInfo* s) {
    for (uint32_t i = 0; i < n; ++i) {
        VkSubmitInfo c = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 0, NULL, s[i].signalSemaphoreCount, s[i].pSignalSemaphores};
        VkTimelineSemaphoreSubmitInfo tl = {VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO, NULL, 0, NULL, 0, NULL};
        for (const VkBaseInStructure* p = (const VkBaseInStructure*)s[i].pNext; p; p = p->pNext)
            if (p->sType == VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO) {
                const VkTimelineSemaphoreSubmitInfo* t = (const VkTimelineSemaphoreSubmitInfo*)(const void*)p;
                tl.signalSemaphoreValueCount = t->signalSemaphoreValueCount;
                tl.pSignalSemaphoreValues = t->pSignalSemaphoreValues;
                c.pNext = &tl;
            }
        if (c.signalSemaphoreCount) real.QueueSubmit(q, 1, &c, VK_NULL_HANDLE);
    }
}
static void signal_only2(VkQueue q, uint32_t n, const VkSubmitInfo2* s) {
    for (uint32_t i = 0; i < n; ++i) {
        VkSubmitInfo2 c = {VK_STRUCTURE_TYPE_SUBMIT_INFO_2, NULL, 0, 0, NULL, 0, NULL, s[i].signalSemaphoreInfoCount, s[i].pSignalSemaphoreInfos};
        if (c.signalSemaphoreInfoCount) real.QueueSubmit2(q, 1, &c, VK_NULL_HANDLE);
    }
}

static VKAPI_ATTR VkResult VKAPI_CALL f_QueueSubmit(VkQueue q, uint32_t n, const VkSubmitInfo* s, VkFence fence) {
    switch (count_submit()) {
    case 1: signal_only(q, n, s); return VK_ERROR_DEVICE_LOST;
    case 2: atomic_store(&dropped_any, 1); return VK_SUCCESS;
    default: return real.QueueSubmit(q, n, s, fence);
    }
}
static VKAPI_ATTR VkResult VKAPI_CALL f_QueueSubmit2(VkQueue q, uint32_t n, const VkSubmitInfo2* s, VkFence fence) {
    switch (count_submit()) {
    case 1:
        if (real.QueueSubmit2) signal_only2(q, n, s);
        return VK_ERROR_DEVICE_LOST;
    case 2: atomic_store(&dropped_any, 1); return VK_SUCCESS;
    default: return real.QueueSubmit2(q, n, s, fence);
    }
}
static VKAPI_ATTR VkResult VKAPI_CALL f_WaitForFences(VkDevice d, uint32_t n, const VkFence* f, VkBool32 all, uint64_t timeout) {
    return lost() ? VK_ERROR_DEVICE_LOST : real.WaitForFences(d, n, f, all, timeout);
}
static VKAPI_ATTR VkResult VKAPI_CALL f_GetFenceStatus(VkDevice d, VkFence f) {
    return lost() ? VK_ERROR_DEVICE_LOST : real.GetFenceStatus(d, f);
}
static VKAPI_ATTR VkResult VKAPI_CALL f_WaitSemaphores(VkDevice d, const VkSemaphoreWaitInfo* w, uint64_t timeout) {
    return lost() ? VK_ERROR_DEVICE_LOST : real.WaitSemaphores(d, w, timeout);
}
static VKAPI_ATTR VkResult VKAPI_CALL f_GetSemaphoreCounterValue(VkDevice d, VkSemaphore s, uint64_t* v) {
    return lost() ? VK_ERROR_DEVICE_LOST : real.GetSemaphoreCounterValue(d, s, v);
}
static VkResult hung_idle(void) {
    struct timespec ts = {5, 0};
    nanosleep(&ts, NULL);
    return VK_ERROR_DEVICE_LOST;
}
static VKAPI_ATTR VkResult VKAPI_CALL f_QueueWaitIdle(VkQueue q) {
    if (lost()) return VK_ERROR_DEVICE_LOST;
    if (hang_after > 0 && atomic_load(&dropped_any)) return hung_idle();
    return real.QueueWaitIdle(q);
}
static VKAPI_ATTR VkResult VKAPI_CALL f_DeviceWaitIdle(VkDevice d) {
    if (lost()) return VK_ERROR_DEVICE_LOST;
    if (hang_after > 0 && atomic_load(&dropped_any)) return hung_idle();
    return real.DeviceWaitIdle(d);
}

// Once lost, semaphores and fences are leaked: lavapipe cannot abort a batch that still waits (on a semaphore the
// application signals on the host, which a degraded B no longer receives), and destroying an object it waits on blocks in
// pthread_cond_destroy. A real driver ends all pending work at the loss, so the layer's destroys are valid there.
static VKAPI_ATTR void VKAPI_CALL f_DestroySemaphore(VkDevice d, VkSemaphore s, const VkAllocationCallbacks* a) {
    if (!lost()) real.DestroySemaphore(d, s, a);
}
static VKAPI_ATTR void VKAPI_CALL f_DestroyFence(VkDevice d, VkFence f, const VkAllocationCallbacks* a) {
    if (!lost()) real.DestroyFence(d, f, a);
}

// ---- WDBTWIN_HETERO: twin 1 as a different card -------------------------------------------------------------------
static uint32_t h_family(uint32_t f) {  // twin 1's family -> lavapipe's (special values kept)
    if (f == VK_QUEUE_FAMILY_IGNORED || f == VK_QUEUE_FAMILY_EXTERNAL || f == VK_QUEUE_FAMILY_FOREIGN_EXT) return f;
    return f ? f - 1 : 0;
}
static uint32_t h_bits(uint32_t lvp_bits) { return lvp_bits << 1; }  // lavapipe type i is twin 1's type i + 1
static void h_reqs(VkMemoryRequirements* r, int image) {
    r->memoryTypeBits = (image && hetero_noimg) ? 0x1u : h_bits(r->memoryTypeBits);
    r->alignment *= 4;
    r->size = (r->size + r->alignment - 1) / r->alignment * r->alignment;
}

static void t_mem_patch(VkPhysicalDeviceMemoryProperties* m) {
    VkPhysicalDeviceMemoryProperties o = *m;
    if (o.memoryTypeCount >= VK_MAX_MEMORY_TYPES) return;
    m->memoryTypes[0].propertyFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    m->memoryTypes[0].heapIndex = 0;
    for (uint32_t j = 0; j < o.memoryTypeCount; ++j) m->memoryTypes[j + 1] = o.memoryTypes[j];
    m->memoryTypeCount = o.memoryTypeCount + 1;
}
// WDBTWIN_DEVLOCAL: type 0 DEVICE_LOCAL only, type 1 HOST_VISIBLE | HOST_COHERENT, both on lavapipe's type 0's heap; then
// lavapipe's types.
#define DL_EXTRA 2u
static void dl_mem_patch(VkPhysicalDeviceMemoryProperties* m) {
    VkPhysicalDeviceMemoryProperties o = *m;
    if (o.memoryTypeCount == 0 || o.memoryTypeCount + DL_EXTRA > VK_MAX_MEMORY_TYPES) return;
    m->memoryTypes[0].propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    m->memoryTypes[0].heapIndex = o.memoryTypes[0].heapIndex;
    m->memoryTypes[1].propertyFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    m->memoryTypes[1].heapIndex = o.memoryTypes[0].heapIndex;
    for (uint32_t j = 0; j < o.memoryTypeCount; ++j) m->memoryTypes[j + DL_EXTRA] = o.memoryTypes[j];
    m->memoryTypeCount = o.memoryTypeCount + DL_EXTRA;
}
static uint32_t dl_bits(uint32_t lvp_bits) { return (lvp_bits << DL_EXTRA) | ((lvp_bits & 1u) ? 3u : 0u); }  // 0 and 1: lavapipe's 0
static VKAPI_ATTR void VKAPI_CALL t_GetPhysicalDeviceMemoryProperties(VkPhysicalDevice pd, VkPhysicalDeviceMemoryProperties* m) {
    ((PFN_vkGetPhysicalDeviceMemoryProperties)pd_fn(pd, "vkGetPhysicalDeviceMemoryProperties"))(pd, m);
    if (devlocal) dl_mem_patch(m);
    if (hetero && pd_index(pd, NULL) == 1) t_mem_patch(m);
}
static VKAPI_ATTR void VKAPI_CALL t_GetPhysicalDeviceMemoryProperties2(VkPhysicalDevice pd, VkPhysicalDeviceMemoryProperties2* m) {
    PFN_vkGetPhysicalDeviceMemoryProperties2 f = (PFN_vkGetPhysicalDeviceMemoryProperties2)pd_fn(pd, "vkGetPhysicalDeviceMemoryProperties2");
    if (!f) f = (PFN_vkGetPhysicalDeviceMemoryProperties2)pd_fn(pd, "vkGetPhysicalDeviceMemoryProperties2KHR");
    if (!f) return;
    f(pd, m);
    if (devlocal) dl_mem_patch(&m->memoryProperties);
    if (hetero && pd_index(pd, NULL) == 1) t_mem_patch(&m->memoryProperties);
}
static void t_qfam_patch(VkQueueFamilyProperties* out, uint32_t* n, const VkQueueFamilyProperties* lvp, uint32_t nl) {
    const uint32_t have = nl + 1;
    if (!out) {
        *n = have;
        return;
    }
    uint32_t w = *n < have ? *n : have;
    for (uint32_t j = 0; j < w; ++j) {
        if (j == 0) {
            VkQueueFamilyProperties d = {VK_QUEUE_TRANSFER_BIT, 1, 64, {1, 1, 1}};
            out[0] = d;
        } else {
            out[j] = lvp[j - 1];
        }
    }
    *n = w;
}
static VKAPI_ATTR void VKAPI_CALL t_GetPhysicalDeviceQueueFamilyProperties(VkPhysicalDevice pd, uint32_t* n, VkQueueFamilyProperties* q) {
    PFN_vkGetPhysicalDeviceQueueFamilyProperties f = (PFN_vkGetPhysicalDeviceQueueFamilyProperties)pd_fn(pd, "vkGetPhysicalDeviceQueueFamilyProperties");
    if (!(hetero && pd_index(pd, NULL) == 1)) {
        f(pd, n, q);
        return;
    }
    uint32_t nl = 0;
    f(pd, &nl, NULL);
    VkQueueFamilyProperties lvp[8];
    if (nl > 8) nl = 8;
    f(pd, &nl, lvp);
    t_qfam_patch(q, n, lvp, nl);
}
static VKAPI_ATTR void VKAPI_CALL t_GetPhysicalDeviceQueueFamilyProperties2(VkPhysicalDevice pd, uint32_t* n, VkQueueFamilyProperties2* q) {
    PFN_vkGetPhysicalDeviceQueueFamilyProperties2 f = (PFN_vkGetPhysicalDeviceQueueFamilyProperties2)pd_fn(pd, "vkGetPhysicalDeviceQueueFamilyProperties2");
    if (!f) f = (PFN_vkGetPhysicalDeviceQueueFamilyProperties2)pd_fn(pd, "vkGetPhysicalDeviceQueueFamilyProperties2KHR");
    if (!(hetero && pd_index(pd, NULL) == 1)) {
        f(pd, n, q);
        return;
    }
    uint32_t nl = 0;
    PFN_vkGetPhysicalDeviceQueueFamilyProperties f1 = (PFN_vkGetPhysicalDeviceQueueFamilyProperties)pd_fn(pd, "vkGetPhysicalDeviceQueueFamilyProperties");
    f1(pd, &nl, NULL);
    VkQueueFamilyProperties lvp[8];
    if (nl > 8) nl = 8;
    f1(pd, &nl, lvp);
    if (!q) {
        *n = nl + 1;
        return;
    }
    VkQueueFamilyProperties tmp[9];
    uint32_t w = *n < 9 ? *n : 9;
    t_qfam_patch(tmp, &w, lvp, nl);
    for (uint32_t j = 0; j < w; ++j) q[j].queueFamilyProperties = tmp[j];  // the output chains are left as they are
    *n = w;
}

static struct {
    PFN_vkAllocateMemory AllocateMemory;
    PFN_vkGetBufferMemoryRequirements GetBufferMemoryRequirements;
    PFN_vkGetImageMemoryRequirements GetImageMemoryRequirements;
    PFN_vkGetBufferMemoryRequirements2 GetBufferMemoryRequirements2;
    PFN_vkGetImageMemoryRequirements2 GetImageMemoryRequirements2;
    PFN_vkGetDeviceBufferMemoryRequirements GetDeviceBufferMemoryRequirements;
    PFN_vkGetDeviceImageMemoryRequirements GetDeviceImageMemoryRequirements;
    PFN_vkGetMemoryHostPointerPropertiesEXT GetMemoryHostPointerPropertiesEXT;
    PFN_vkGetMemoryFdPropertiesKHR GetMemoryFdPropertiesKHR;
    PFN_vkGetDeviceQueue GetDeviceQueue;
    PFN_vkGetDeviceQueue2 GetDeviceQueue2;
    PFN_vkCreateCommandPool CreateCommandPool;
    PFN_vkCreateBuffer CreateBuffer;
    PFN_vkCreateImage CreateImage;
    PFN_vkCmdPipelineBarrier CmdPipelineBarrier;
    PFN_vkCmdPipelineBarrier2 CmdPipelineBarrier2;
    PFN_vkCmdWaitEvents CmdWaitEvents;
    PFN_vkCmdWaitEvents2 CmdWaitEvents2;
    PFN_vkCmdSetEvent2 CmdSetEvent2;
} hreal;

static VKAPI_ATTR VkResult VKAPI_CALL h_AllocateMemory(VkDevice d, const VkMemoryAllocateInfo* ai, const VkAllocationCallbacks* a, VkDeviceMemory* m) {
    VkMemoryAllocateInfo c = *ai;
    c.memoryTypeIndex = ai->memoryTypeIndex ? ai->memoryTypeIndex - 1 : 0;  // the decoy is lavapipe's type 0 too
    return hreal.AllocateMemory(d, &c, a, m);
}
static VKAPI_ATTR void VKAPI_CALL h_GetBufferMemoryRequirements(VkDevice d, VkBuffer b, VkMemoryRequirements* r) {
    hreal.GetBufferMemoryRequirements(d, b, r);
    h_reqs(r, 0);
}
static VKAPI_ATTR void VKAPI_CALL h_GetImageMemoryRequirements(VkDevice d, VkImage i, VkMemoryRequirements* r) {
    hreal.GetImageMemoryRequirements(d, i, r);
    h_reqs(r, 1);
}
static VKAPI_ATTR void VKAPI_CALL h_GetBufferMemoryRequirements2(VkDevice d, const VkBufferMemoryRequirementsInfo2* i, VkMemoryRequirements2* r) {
    hreal.GetBufferMemoryRequirements2(d, i, r);
    h_reqs(&r->memoryRequirements, 0);
}
static VKAPI_ATTR void VKAPI_CALL h_GetImageMemoryRequirements2(VkDevice d, const VkImageMemoryRequirementsInfo2* i, VkMemoryRequirements2* r) {
    hreal.GetImageMemoryRequirements2(d, i, r);
    h_reqs(&r->memoryRequirements, 1);
}
static VKAPI_ATTR void VKAPI_CALL h_GetDeviceBufferMemoryRequirements(VkDevice d, const VkDeviceBufferMemoryRequirements* i, VkMemoryRequirements2* r) {
    hreal.GetDeviceBufferMemoryRequirements(d, i, r);
    h_reqs(&r->memoryRequirements, 0);
}
static VKAPI_ATTR void VKAPI_CALL h_GetDeviceImageMemoryRequirements(VkDevice d, const VkDeviceImageMemoryRequirements* i, VkMemoryRequirements2* r) {
    hreal.GetDeviceImageMemoryRequirements(d, i, r);
    h_reqs(&r->memoryRequirements, 1);
}
static VKAPI_ATTR VkResult VKAPI_CALL h_GetMemoryHostPointerPropertiesEXT(VkDevice d, VkExternalMemoryHandleTypeFlagBits t, const void* p,
                                                                          VkMemoryHostPointerPropertiesEXT* o) {
    VkResult r = hreal.GetMemoryHostPointerPropertiesEXT(d, t, p, o);
    if (r == VK_SUCCESS) o->memoryTypeBits = h_bits(o->memoryTypeBits);
    return r;
}
static VKAPI_ATTR VkResult VKAPI_CALL h_GetMemoryFdPropertiesKHR(VkDevice d, VkExternalMemoryHandleTypeFlagBits t, int fd, VkMemoryFdPropertiesKHR* o) {
    VkResult r = hreal.GetMemoryFdPropertiesKHR(d, t, fd, o);
    if (r == VK_SUCCESS) o->memoryTypeBits = h_bits(o->memoryTypeBits);
    return r;
}
static VKAPI_ATTR void VKAPI_CALL h_GetDeviceQueue(VkDevice d, uint32_t f, uint32_t i, VkQueue* q) { hreal.GetDeviceQueue(d, h_family(f), i, q); }
static VKAPI_ATTR void VKAPI_CALL h_GetDeviceQueue2(VkDevice d, const VkDeviceQueueInfo2* i, VkQueue* q) {
    VkDeviceQueueInfo2 c = *i;
    c.queueFamilyIndex = h_family(i->queueFamilyIndex);
    hreal.GetDeviceQueue2(d, &c, q);
}
static VKAPI_ATTR VkResult VKAPI_CALL h_CreateCommandPool(VkDevice d, const VkCommandPoolCreateInfo* ci, const VkAllocationCallbacks* a, VkCommandPool* p) {
    VkCommandPoolCreateInfo c = *ci;
    c.queueFamilyIndex = h_family(ci->queueFamilyIndex);
    return hreal.CreateCommandPool(d, &c, a, p);
}
// CONCURRENT lists: translated, de-duplicated; fewer than two left: EXCLUSIVE
static uint32_t h_sharing(VkSharingMode* mode, const uint32_t* in, uint32_t n, uint32_t* out) {
    uint32_t k = 0;
    for (uint32_t j = 0; j < n && k < 16; ++j) {
        uint32_t f = h_family(in[j]), dup = 0;
        for (uint32_t x = 0; x < k; ++x) dup |= out[x] == f;
        if (!dup) out[k++] = f;
    }
    if (k < 2) {
        *mode = VK_SHARING_MODE_EXCLUSIVE;
        return 0;
    }
    return k;
}
static VKAPI_ATTR VkResult VKAPI_CALL h_CreateBuffer(VkDevice d, const VkBufferCreateInfo* ci, const VkAllocationCallbacks* a, VkBuffer* b) {
    VkBufferCreateInfo c = *ci;
    uint32_t fam[16];
    if (c.sharingMode == VK_SHARING_MODE_CONCURRENT && c.pQueueFamilyIndices) {
        c.queueFamilyIndexCount = h_sharing(&c.sharingMode, ci->pQueueFamilyIndices, ci->queueFamilyIndexCount, fam);
        c.pQueueFamilyIndices = c.queueFamilyIndexCount ? fam : NULL;
    }
    return hreal.CreateBuffer(d, &c, a, b);
}
static VKAPI_ATTR VkResult VKAPI_CALL h_CreateImage(VkDevice d, const VkImageCreateInfo* ci, const VkAllocationCallbacks* a, VkImage* i) {
    VkImageCreateInfo c = *ci;
    uint32_t fam[16];
    if (c.sharingMode == VK_SHARING_MODE_CONCURRENT && c.pQueueFamilyIndices) {
        c.queueFamilyIndexCount = h_sharing(&c.sharingMode, ci->pQueueFamilyIndices, ci->queueFamilyIndexCount, fam);
        c.pQueueFamilyIndices = c.queueFamilyIndexCount ? fam : NULL;
    }
    return hreal.CreateImage(d, &c, a, i);
}
// Barrier families: copies of the arrays with each family translated (at most 64 barriers of each kind per call here)
#define H_COPY(T, src, n, dst)                                                   \
    T dst[64];                                                                   \
    uint32_t dst##_n = (n) < 64 ? (n) : 64;                                      \
    for (uint32_t j = 0; j < dst##_n; ++j) {                                     \
        dst[j] = (src)[j];                                                       \
        dst[j].srcQueueFamilyIndex = h_family(dst[j].srcQueueFamilyIndex);      \
        dst[j].dstQueueFamilyIndex = h_family(dst[j].dstQueueFamilyIndex);      \
    }
static VKAPI_ATTR void VKAPI_CALL h_CmdPipelineBarrier(VkCommandBuffer cb, VkPipelineStageFlags s, VkPipelineStageFlags t, VkDependencyFlags f, uint32_t nm,
                                                       const VkMemoryBarrier* m, uint32_t nb, const VkBufferMemoryBarrier* b, uint32_t ni,
                                                       const VkImageMemoryBarrier* im) {
    H_COPY(VkBufferMemoryBarrier, b, nb, bb)
    H_COPY(VkImageMemoryBarrier, im, ni, ii)
    hreal.CmdPipelineBarrier(cb, s, t, f, nm, m, bb_n, bb, ii_n, ii);
}
static VKAPI_ATTR void VKAPI_CALL h_CmdWaitEvents(VkCommandBuffer cb, uint32_t ne, const VkEvent* e, VkPipelineStageFlags s, VkPipelineStageFlags t, uint32_t nm,
                                                  const VkMemoryBarrier* m, uint32_t nb, const VkBufferMemoryBarrier* b, uint32_t ni, const VkImageMemoryBarrier* im) {
    H_COPY(VkBufferMemoryBarrier, b, nb, bb)
    H_COPY(VkImageMemoryBarrier, im, ni, ii)
    hreal.CmdWaitEvents(cb, ne, e, s, t, nm, m, bb_n, bb, ii_n, ii);
}
static VkDependencyInfo h_dep(const VkDependencyInfo* d, VkBufferMemoryBarrier2* bb, VkImageMemoryBarrier2* ii) {
    VkDependencyInfo c = *d;
    c.bufferMemoryBarrierCount = d->bufferMemoryBarrierCount < 64 ? d->bufferMemoryBarrierCount : 64;
    c.imageMemoryBarrierCount = d->imageMemoryBarrierCount < 64 ? d->imageMemoryBarrierCount : 64;
    for (uint32_t j = 0; j < c.bufferMemoryBarrierCount; ++j) {
        bb[j] = d->pBufferMemoryBarriers[j];
        bb[j].srcQueueFamilyIndex = h_family(bb[j].srcQueueFamilyIndex);
        bb[j].dstQueueFamilyIndex = h_family(bb[j].dstQueueFamilyIndex);
    }
    for (uint32_t j = 0; j < c.imageMemoryBarrierCount; ++j) {
        ii[j] = d->pImageMemoryBarriers[j];
        ii[j].srcQueueFamilyIndex = h_family(ii[j].srcQueueFamilyIndex);
        ii[j].dstQueueFamilyIndex = h_family(ii[j].dstQueueFamilyIndex);
    }
    c.pBufferMemoryBarriers = bb;
    c.pImageMemoryBarriers = ii;
    return c;
}
static VKAPI_ATTR void VKAPI_CALL h_CmdPipelineBarrier2(VkCommandBuffer cb, const VkDependencyInfo* d) {
    VkBufferMemoryBarrier2 bb[64];
    VkImageMemoryBarrier2 ii[64];
    VkDependencyInfo c = h_dep(d, bb, ii);
    hreal.CmdPipelineBarrier2(cb, &c);
}
static VKAPI_ATTR void VKAPI_CALL h_CmdSetEvent2(VkCommandBuffer cb, VkEvent e, const VkDependencyInfo* d) {
    VkBufferMemoryBarrier2 bb[64];
    VkImageMemoryBarrier2 ii[64];
    VkDependencyInfo c = h_dep(d, bb, ii);
    hreal.CmdSetEvent2(cb, e, &c);
}
static VKAPI_ATTR void VKAPI_CALL h_CmdWaitEvents2(VkCommandBuffer cb, uint32_t n, const VkEvent* e, const VkDependencyInfo* d) {
    VkDependencyInfo c[8];
    VkBufferMemoryBarrier2 bb[8][64];
    VkImageMemoryBarrier2 ii[8][64];
    uint32_t m = n < 8 ? n : 8;
    for (uint32_t j = 0; j < m; ++j) c[j] = h_dep(&d[j], bb[j], ii[j]);
    hreal.CmdWaitEvents2(cb, m, e, c);
}

static VKAPI_ATTR VkResult VKAPI_CALL h_AllocateDescriptorSets(VkDevice d, const VkDescriptorSetAllocateInfo* ai, VkDescriptorSet* out) {
    (void)d;
    for (uint32_t j = 0; j < ai->descriptorSetCount; ++j) out[j] = VK_NULL_HANDLE;
    return VK_ERROR_OUT_OF_POOL_MEMORY;  // a pool that is fuller on this card (pool accounting differs between drivers)
}

static PFN_vkVoidFunction hetero_wrapper(VkDevice d, PFN_vkGetDeviceProcAddr gdpa, const char* n) {
    if (fail_descsets && !strcmp(n, "vkAllocateDescriptorSets")) return (PFN_vkVoidFunction)h_AllocateDescriptorSets;
#define H(name, field, fn)                                                       \
    if (!strcmp(n, name)) {                                                      \
        pthread_mutex_lock(&mu);                                                 \
        if (!hreal.field) hreal.field = (__typeof__(hreal.field))gdpa(d, name);  \
        pthread_mutex_unlock(&mu);                                               \
        return hreal.field ? (PFN_vkVoidFunction)fn : NULL;                      \
    }
    H("vkAllocateMemory", AllocateMemory, h_AllocateMemory)
    H("vkGetBufferMemoryRequirements", GetBufferMemoryRequirements, h_GetBufferMemoryRequirements)
    H("vkGetImageMemoryRequirements", GetImageMemoryRequirements, h_GetImageMemoryRequirements)
    H("vkGetBufferMemoryRequirements2", GetBufferMemoryRequirements2, h_GetBufferMemoryRequirements2)
    H("vkGetBufferMemoryRequirements2KHR", GetBufferMemoryRequirements2, h_GetBufferMemoryRequirements2)
    H("vkGetImageMemoryRequirements2", GetImageMemoryRequirements2, h_GetImageMemoryRequirements2)
    H("vkGetImageMemoryRequirements2KHR", GetImageMemoryRequirements2, h_GetImageMemoryRequirements2)
    H("vkGetDeviceBufferMemoryRequirements", GetDeviceBufferMemoryRequirements, h_GetDeviceBufferMemoryRequirements)
    H("vkGetDeviceBufferMemoryRequirementsKHR", GetDeviceBufferMemoryRequirements, h_GetDeviceBufferMemoryRequirements)
    H("vkGetDeviceImageMemoryRequirements", GetDeviceImageMemoryRequirements, h_GetDeviceImageMemoryRequirements)
    H("vkGetDeviceImageMemoryRequirementsKHR", GetDeviceImageMemoryRequirements, h_GetDeviceImageMemoryRequirements)
    H("vkGetMemoryHostPointerPropertiesEXT", GetMemoryHostPointerPropertiesEXT, h_GetMemoryHostPointerPropertiesEXT)
    H("vkGetMemoryFdPropertiesKHR", GetMemoryFdPropertiesKHR, h_GetMemoryFdPropertiesKHR)
    H("vkGetDeviceQueue", GetDeviceQueue, h_GetDeviceQueue)
    H("vkGetDeviceQueue2", GetDeviceQueue2, h_GetDeviceQueue2)
    H("vkCreateCommandPool", CreateCommandPool, h_CreateCommandPool)
    H("vkCreateBuffer", CreateBuffer, h_CreateBuffer)
    H("vkCreateImage", CreateImage, h_CreateImage)
    H("vkCmdPipelineBarrier", CmdPipelineBarrier, h_CmdPipelineBarrier)
    H("vkCmdPipelineBarrier2", CmdPipelineBarrier2, h_CmdPipelineBarrier2)
    H("vkCmdPipelineBarrier2KHR", CmdPipelineBarrier2, h_CmdPipelineBarrier2)
    H("vkCmdWaitEvents", CmdWaitEvents, h_CmdWaitEvents)
    H("vkCmdWaitEvents2", CmdWaitEvents2, h_CmdWaitEvents2)
    H("vkCmdWaitEvents2KHR", CmdWaitEvents2, h_CmdWaitEvents2)
    H("vkCmdSetEvent2", CmdSetEvent2, h_CmdSetEvent2)
    H("vkCmdSetEvent2KHR", CmdSetEvent2, h_CmdSetEvent2)
#undef H
    return NULL;
}

// ---- WDBTWIN_DEVLOCAL: the device side (both twins) ----------------------------------------------------------------
static struct {
    PFN_vkAllocateMemory AllocateMemory;
    PFN_vkGetBufferMemoryRequirements GetBufferMemoryRequirements;
    PFN_vkGetImageMemoryRequirements GetImageMemoryRequirements;
    PFN_vkGetBufferMemoryRequirements2 GetBufferMemoryRequirements2;
    PFN_vkGetImageMemoryRequirements2 GetImageMemoryRequirements2;
    PFN_vkGetDeviceBufferMemoryRequirements GetDeviceBufferMemoryRequirements;
    PFN_vkGetDeviceImageMemoryRequirements GetDeviceImageMemoryRequirements;
    PFN_vkGetMemoryHostPointerPropertiesEXT GetMemoryHostPointerPropertiesEXT;
    PFN_vkGetMemoryFdPropertiesKHR GetMemoryFdPropertiesKHR;
} dlreal;
static VKAPI_ATTR VkResult VKAPI_CALL dl_AllocateMemory(VkDevice d, const VkMemoryAllocateInfo* ai, const VkAllocationCallbacks* a, VkDeviceMemory* m) {
    VkMemoryAllocateInfo c = *ai;
    c.memoryTypeIndex = ai->memoryTypeIndex >= DL_EXTRA ? ai->memoryTypeIndex - DL_EXTRA : 0;  // types 0 and 1 are lavapipe's 0
    return dlreal.AllocateMemory(d, &c, a, m);
}
static VKAPI_ATTR void VKAPI_CALL dl_GetBufferMemoryRequirements(VkDevice d, VkBuffer b, VkMemoryRequirements* r) {
    dlreal.GetBufferMemoryRequirements(d, b, r);
    r->memoryTypeBits = dl_bits(r->memoryTypeBits);
}
static VKAPI_ATTR void VKAPI_CALL dl_GetImageMemoryRequirements(VkDevice d, VkImage i, VkMemoryRequirements* r) {
    dlreal.GetImageMemoryRequirements(d, i, r);
    r->memoryTypeBits = dl_bits(r->memoryTypeBits);
}
static VKAPI_ATTR void VKAPI_CALL dl_GetBufferMemoryRequirements2(VkDevice d, const VkBufferMemoryRequirementsInfo2* i, VkMemoryRequirements2* r) {
    dlreal.GetBufferMemoryRequirements2(d, i, r);
    r->memoryRequirements.memoryTypeBits = dl_bits(r->memoryRequirements.memoryTypeBits);
}
static VKAPI_ATTR void VKAPI_CALL dl_GetImageMemoryRequirements2(VkDevice d, const VkImageMemoryRequirementsInfo2* i, VkMemoryRequirements2* r) {
    dlreal.GetImageMemoryRequirements2(d, i, r);
    r->memoryRequirements.memoryTypeBits = dl_bits(r->memoryRequirements.memoryTypeBits);
}
static VKAPI_ATTR void VKAPI_CALL dl_GetDeviceBufferMemoryRequirements(VkDevice d, const VkDeviceBufferMemoryRequirements* i, VkMemoryRequirements2* r) {
    dlreal.GetDeviceBufferMemoryRequirements(d, i, r);
    r->memoryRequirements.memoryTypeBits = dl_bits(r->memoryRequirements.memoryTypeBits);
}
static VKAPI_ATTR void VKAPI_CALL dl_GetDeviceImageMemoryRequirements(VkDevice d, const VkDeviceImageMemoryRequirements* i, VkMemoryRequirements2* r) {
    dlreal.GetDeviceImageMemoryRequirements(d, i, r);
    r->memoryRequirements.memoryTypeBits = dl_bits(r->memoryRequirements.memoryTypeBits);
}
// Imported host memory and fds: lavapipe's types and the upload type 1 (never the device-local-only type 0).
static uint32_t dl_import_bits(uint32_t lvp_bits) { return (lvp_bits << DL_EXTRA) | ((lvp_bits & 1u) ? 2u : 0u); }
static VKAPI_ATTR VkResult VKAPI_CALL dl_GetMemoryHostPointerPropertiesEXT(VkDevice d, VkExternalMemoryHandleTypeFlagBits t, const void* p,
                                                                           VkMemoryHostPointerPropertiesEXT* o) {
    VkResult r = dlreal.GetMemoryHostPointerPropertiesEXT(d, t, p, o);
    if (r == VK_SUCCESS) o->memoryTypeBits = dl_import_bits(o->memoryTypeBits);
    return r;
}
static VKAPI_ATTR VkResult VKAPI_CALL dl_GetMemoryFdPropertiesKHR(VkDevice d, VkExternalMemoryHandleTypeFlagBits t, int fd, VkMemoryFdPropertiesKHR* o) {
    VkResult r = dlreal.GetMemoryFdPropertiesKHR(d, t, fd, o);
    if (r == VK_SUCCESS) o->memoryTypeBits = dl_import_bits(o->memoryTypeBits);
    return r;
}
static PFN_vkVoidFunction devlocal_wrapper(VkDevice d, PFN_vkGetDeviceProcAddr gdpa, const char* n) {
#define D(name, field, fn)                                                         \
    if (!strcmp(n, name)) {                                                        \
        pthread_mutex_lock(&mu);                                                   \
        if (!dlreal.field) dlreal.field = (__typeof__(dlreal.field))gdpa(d, name); \
        pthread_mutex_unlock(&mu);                                                 \
        return dlreal.field ? (PFN_vkVoidFunction)fn : NULL;                       \
    }
    D("vkAllocateMemory", AllocateMemory, dl_AllocateMemory)
    D("vkGetBufferMemoryRequirements", GetBufferMemoryRequirements, dl_GetBufferMemoryRequirements)
    D("vkGetImageMemoryRequirements", GetImageMemoryRequirements, dl_GetImageMemoryRequirements)
    D("vkGetBufferMemoryRequirements2", GetBufferMemoryRequirements2, dl_GetBufferMemoryRequirements2)
    D("vkGetBufferMemoryRequirements2KHR", GetBufferMemoryRequirements2, dl_GetBufferMemoryRequirements2)
    D("vkGetImageMemoryRequirements2", GetImageMemoryRequirements2, dl_GetImageMemoryRequirements2)
    D("vkGetImageMemoryRequirements2KHR", GetImageMemoryRequirements2, dl_GetImageMemoryRequirements2)
    D("vkGetDeviceBufferMemoryRequirements", GetDeviceBufferMemoryRequirements, dl_GetDeviceBufferMemoryRequirements)
    D("vkGetDeviceBufferMemoryRequirementsKHR", GetDeviceBufferMemoryRequirements, dl_GetDeviceBufferMemoryRequirements)
    D("vkGetDeviceImageMemoryRequirements", GetDeviceImageMemoryRequirements, dl_GetDeviceImageMemoryRequirements)
    D("vkGetDeviceImageMemoryRequirementsKHR", GetDeviceImageMemoryRequirements, dl_GetDeviceImageMemoryRequirements)
    D("vkGetMemoryHostPointerPropertiesEXT", GetMemoryHostPointerPropertiesEXT, dl_GetMemoryHostPointerPropertiesEXT)
    D("vkGetMemoryFdPropertiesKHR", GetMemoryFdPropertiesKHR, dl_GetMemoryFdPropertiesKHR)
#undef D
    return NULL;
}

static PFN_vkVoidFunction fault_wrapper(VkDevice d, PFN_vkGetDeviceProcAddr gdpa, const char* n) {
#define W(name, field, fn)                                                              \
    if (!strcmp(n, name)) {                                                             \
        pthread_mutex_lock(&mu);                                                        \
        if (!real.field) real.field = (__typeof__(real.field))gdpa(d, name);            \
        pthread_mutex_unlock(&mu);                                                      \
        return real.field ? (PFN_vkVoidFunction)fn : NULL;                              \
    }
    if (!strcmp(n, "vkQueueSubmit2") || !strcmp(n, "vkQueueSubmit2KHR")) {  // signal_only uses vkQueueSubmit too
        pthread_mutex_lock(&mu);
        if (!real.QueueSubmit) real.QueueSubmit = (PFN_vkQueueSubmit)gdpa(d, "vkQueueSubmit");
        pthread_mutex_unlock(&mu);
    }
    W("vkQueueSubmit", QueueSubmit, f_QueueSubmit)
    W("vkQueueSubmit2", QueueSubmit2, f_QueueSubmit2)
    W("vkQueueSubmit2KHR", QueueSubmit2, f_QueueSubmit2)
    W("vkWaitForFences", WaitForFences, f_WaitForFences)
    W("vkGetFenceStatus", GetFenceStatus, f_GetFenceStatus)
    W("vkWaitSemaphores", WaitSemaphores, f_WaitSemaphores)
    W("vkWaitSemaphoresKHR", WaitSemaphores, f_WaitSemaphores)
    W("vkGetSemaphoreCounterValue", GetSemaphoreCounterValue, f_GetSemaphoreCounterValue)
    W("vkGetSemaphoreCounterValueKHR", GetSemaphoreCounterValue, f_GetSemaphoreCounterValue)
    W("vkQueueWaitIdle", QueueWaitIdle, f_QueueWaitIdle)
    W("vkDeviceWaitIdle", DeviceWaitIdle, f_DeviceWaitIdle)
    if (lose_after > 0) {
        W("vkDestroySemaphore", DestroySemaphore, f_DestroySemaphore)
        W("vkDestroyFence", DestroyFence, f_DestroyFence)
    }
#undef W
    return NULL;
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL t_GetDeviceProcAddr(VkDevice d, const char* n) {
    if (!strcmp(n, "vkGetDeviceProcAddr")) return (PFN_vkVoidFunction)t_GetDeviceProcAddr;
    if (!strcmp(n, "vkDestroyDevice")) return (PFN_vkVoidFunction)t_DestroyDevice;
    DevRec rec;
    if (!dev_find(d, &rec)) return ((PFN_vkGetDeviceProcAddr)libs[0].gipa(VK_NULL_HANDLE, "vkGetDeviceProcAddr"))(d, n);
    if (rec.k == 1 && (lose_after > 0 || hang_after > 0)) {
        PFN_vkVoidFunction w = fault_wrapper(d, rec.gdpa, n);
        if (w) return w;
    }
    if (rec.k == 1 && hetero) {
        PFN_vkVoidFunction w = hetero_wrapper(d, rec.gdpa, n);
        if (w) return w;
    }
    if (devlocal) {
        PFN_vkVoidFunction w = devlocal_wrapper(d, rec.gdpa, n);
        if (w) return w;
    }
    if (addr_mode) {
        PFN_vkVoidFunction w = addr_wrapper(d, rec.k, rec.gdpa, n);
        if (w) return w;
    }
    return rec.gdpa(d, n);
}

// ---- instance-handle calls ----------------------------------------------------------------------------------------
// Forwarded to lavapipe instance 0: Mesa's WSI surfaces and debug messengers are not tied to a physical device, so they
// work with both.
#define FWD0(ret, name, PARAMS, ARGS, TYPE)                                       \
    static VKAPI_ATTR ret VKAPI_CALL t_##name PARAMS {                            \
        TRACE("vk" #name);                                                        \
        TYPE fn_ = LFN(T(i)->lib[0], T(i)->lvp[0], TYPE, "vk" #name);             \
        return fn_ ARGS;                                                          \
    }
#define FWDV(name, PARAMS, ARGS, TYPE)                                            \
    static VKAPI_ATTR void VKAPI_CALL t_##name PARAMS {                           \
        TRACE("vk" #name);                                                        \
        TYPE fn_ = LFN(T(i)->lib[0], T(i)->lvp[0], TYPE, "vk" #name);             \
        fn_ ARGS;                                                                 \
    }
FWDV(DestroySurfaceKHR, (VkInstance i, VkSurfaceKHR s, const VkAllocationCallbacks* a), (T(i)->lvp[0], s, a), PFN_vkDestroySurfaceKHR)
FWD0(VkResult, CreateHeadlessSurfaceEXT, (VkInstance i, const VkHeadlessSurfaceCreateInfoEXT* c, const VkAllocationCallbacks* a, VkSurfaceKHR* s),
     (T(i)->lvp[0], c, a, s), PFN_vkCreateHeadlessSurfaceEXT)
FWD0(VkResult, CreateDebugUtilsMessengerEXT,
     (VkInstance i, const VkDebugUtilsMessengerCreateInfoEXT* c, const VkAllocationCallbacks* a, VkDebugUtilsMessengerEXT* m), (T(i)->lvp[0], c, a, m),
     PFN_vkCreateDebugUtilsMessengerEXT)
FWDV(DestroyDebugUtilsMessengerEXT, (VkInstance i, VkDebugUtilsMessengerEXT m, const VkAllocationCallbacks* a), (T(i)->lvp[0], m, a),
     PFN_vkDestroyDebugUtilsMessengerEXT)
FWDV(SubmitDebugUtilsMessageEXT,
     (VkInstance i, VkDebugUtilsMessageSeverityFlagBitsEXT s, VkDebugUtilsMessageTypeFlagsEXT ty, const VkDebugUtilsMessengerCallbackDataEXT* d),
     (T(i)->lvp[0], s, ty, d), PFN_vkSubmitDebugUtilsMessageEXT)
FWD0(VkResult, CreateDebugReportCallbackEXT,
     (VkInstance i, const VkDebugReportCallbackCreateInfoEXT* c, const VkAllocationCallbacks* a, VkDebugReportCallbackEXT* m), (T(i)->lvp[0], c, a, m),
     PFN_vkCreateDebugReportCallbackEXT)
FWDV(DestroyDebugReportCallbackEXT, (VkInstance i, VkDebugReportCallbackEXT m, const VkAllocationCallbacks* a), (T(i)->lvp[0], m, a),
     PFN_vkDestroyDebugReportCallbackEXT)
FWDV(DebugReportMessageEXT,
     (VkInstance i, VkDebugReportFlagsEXT fl, VkDebugReportObjectTypeEXT o, uint64_t ob, size_t l, int32_t c, const char* lp, const char* m),
     (T(i)->lvp[0], fl, o, ob, l, c, lp, m), PFN_vkDebugReportMessageEXT)

// Platform surface constructors share one shape (instance, create info, allocator, out surface).
typedef VkResult(VKAPI_PTR* PFN_create_surface)(VkInstance, const void*, const VkAllocationCallbacks*, VkSurfaceKHR*);
#define SURF(name)                                                                                                              \
    static VKAPI_ATTR VkResult VKAPI_CALL t_##name(VkInstance i, const void* c, const VkAllocationCallbacks* a, VkSurfaceKHR* s) { \
        TRACE("vk" #name);                                                                                                    \
        PFN_create_surface f = LFN(T(i)->lib[0], T(i)->lvp[0], PFN_create_surface, "vk" #name);                               \
        return f ? f(T(i)->lvp[0], c, a, s) : VK_ERROR_EXTENSION_NOT_PRESENT;                                                 \
    }
SURF(CreateXcbSurfaceKHR)
SURF(CreateXlibSurfaceKHR)
SURF(CreateWaylandSurfaceKHR)
SURF(CreateDisplayPlaneSurfaceKHR)

static PFN_vkVoidFunction intercept(const char* n) {
#define I(x) \
    if (!strcmp(n, "vk" #x)) return (PFN_vkVoidFunction)t_##x;
    I(CreateInstance) I(DestroyInstance) I(EnumeratePhysicalDevices) I(EnumeratePhysicalDeviceGroups) I(GetPhysicalDeviceProperties)
    I(GetPhysicalDeviceProperties2) I(EnumerateDeviceExtensionProperties) I(CreateDevice) I(DestroyDevice) I(GetDeviceProcAddr)
    I(DestroySurfaceKHR) I(CreateHeadlessSurfaceEXT) I(CreateDebugUtilsMessengerEXT) I(DestroyDebugUtilsMessengerEXT) I(SubmitDebugUtilsMessageEXT)
    I(CreateXcbSurfaceKHR) I(CreateXlibSurfaceKHR) I(CreateWaylandSurfaceKHR) I(CreateDisplayPlaneSurfaceKHR) I(CreateDebugReportCallbackEXT)
    I(DestroyDebugReportCallbackEXT) I(DebugReportMessageEXT)
#undef I
    if (!strcmp(n, "vkEnumeratePhysicalDeviceGroupsKHR")) return (PFN_vkVoidFunction)t_EnumeratePhysicalDeviceGroups;
    if (!strcmp(n, "vkGetPhysicalDeviceProperties2KHR")) return (PFN_vkVoidFunction)t_GetPhysicalDeviceProperties2;
    if (devlocal) {  // WDBTWIN_DEVLOCAL: both twins' memory types
        if (!strcmp(n, "vkGetPhysicalDeviceMemoryProperties")) return (PFN_vkVoidFunction)t_GetPhysicalDeviceMemoryProperties;
        if (!strcmp(n, "vkGetPhysicalDeviceMemoryProperties2") || !strcmp(n, "vkGetPhysicalDeviceMemoryProperties2KHR"))
            return (PFN_vkVoidFunction)t_GetPhysicalDeviceMemoryProperties2;
    }
    if (hetero) {  // WDBTWIN_HETERO: twin 1's memory types and queue families
        if (!strcmp(n, "vkGetPhysicalDeviceMemoryProperties")) return (PFN_vkVoidFunction)t_GetPhysicalDeviceMemoryProperties;
        if (!strcmp(n, "vkGetPhysicalDeviceMemoryProperties2") || !strcmp(n, "vkGetPhysicalDeviceMemoryProperties2KHR"))
            return (PFN_vkVoidFunction)t_GetPhysicalDeviceMemoryProperties2;
        if (!strcmp(n, "vkGetPhysicalDeviceQueueFamilyProperties")) return (PFN_vkVoidFunction)t_GetPhysicalDeviceQueueFamilyProperties;
        if (!strcmp(n, "vkGetPhysicalDeviceQueueFamilyProperties2") || !strcmp(n, "vkGetPhysicalDeviceQueueFamilyProperties2KHR"))
            return (PFN_vkVoidFunction)t_GetPhysicalDeviceQueueFamilyProperties2;
    }
    if (addr_mode && (!strcmp(n, "vkGetPhysicalDeviceFeatures2") || !strcmp(n, "vkGetPhysicalDeviceFeatures2KHR")))
        return (PFN_vkVoidFunction)t_GetPhysicalDeviceFeatures2;
    return NULL;
}

// Loader / Mesa drift (spec B7): an instance-handle command this file does not intercept would reach lavapipe with the
// twin's instance and crash. The known ones are listed; a forwarded name that looks like one is reported once.
static void warn_unintercepted(const char* n) {
    const int looks = (strncmp(n, "vkCreate", 8) == 0 && strstr(n, "Surface")) || strstr(n, "Messenger") || strstr(n, "DebugReport");
    if (!looks) return;
    static char seen[16][64];
    static int nseen;
    int fresh = 1;
    pthread_mutex_lock(&mu);
    for (int j = 0; j < nseen; ++j)
        if (!strcmp(seen[j], n)) fresh = 0;
    if (fresh && nseen < 16) snprintf(seen[nseen++], sizeof seen[0], "%s", n);
    pthread_mutex_unlock(&mu);
    if (fresh) fprintf(stderr, "wdb_twin_icd: forwarding %s unwrapped (an instance-handle command needs an intercept)\n", n);
}

EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vk_icdGetPhysicalDeviceProcAddr(VkInstance i, const char* n);

EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vk_icdGetInstanceProcAddr(VkInstance i, const char* n) {
    if (!init()) return NULL;
    if (!strcmp(n, "vkGetInstanceProcAddr")) return (PFN_vkVoidFunction)vk_icdGetInstanceProcAddr;
    if (!strcmp(n, "vk_icdGetPhysicalDeviceProcAddr")) return (PFN_vkVoidFunction)vk_icdGetPhysicalDeviceProcAddr;
    PFN_vkVoidFunction f = intercept(n);
    if (f) return f;
    f = libs[0].gipa(i ? T(i)->lvp[0] : VK_NULL_HANDLE, n);
    if (f && i) warn_unintercepted(n);
    return f;
}

EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vk_icdGetPhysicalDeviceProcAddr(VkInstance i, const char* n) {
    PFN_vkVoidFunction f = intercept(n);
    if (f) return f;
    if (libs[0].gpdpa) return libs[0].gpdpa(i ? T(i)->lvp[0] : VK_NULL_HANDLE, n);
    return NULL;
}

EXPORT VKAPI_ATTR VkResult VKAPI_CALL vk_icdNegotiateLoaderICDInterfaceVersion(uint32_t* v) {
    if (!init()) return VK_ERROR_INCOMPATIBLE_DRIVER;
    VkResult r = libs[0].neg(v);
    if (nlibs == 2) {
        uint32_t w = *v;
        libs[1].neg(&w);
    }
    return r;
}
