// Mirror mode topology probe and decision tables. See topology.h.

#include "layer/mirror/topology.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <vector>

#include <cerrno>
#include <csignal>
#include <ctime>

#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include "common/log.h"
#include "layer/mirror/host_import_logic.h"
#include "layer/mirror/icd.h"
#include "layer/mirror/memory.h"
#include "layer/mirror/xfer_logic.h"

namespace wdb::mirror {

const char* to_string(Tri t) {
    switch (t) {
        case Tri::No: return "no";
        case Tri::Yes: return "yes";
        case Tri::Unknown: return "unknown";
    }
    return "?";
}
const char* to_string(Topology t) {
    switch (t) {
        case Topology::TwoCard: return "TwoCard";
        case Topology::SameIso: return "SameIso";
        case Topology::SameShared: return "SameShared";
    }
    return "?";
}
const char* to_string(HostRung r) {
    switch (r) {
        case HostRung::Dmabuf: return "dmabuf";
        case HostRung::Hostptr: return "hostptr";
        case HostRung::Shadow: return "shadow";
        case HostRung::DirectA: return "direct_a";
    }
    return "?";
}
const char* to_string(BExec e) { return e == BExec::Full ? "full" : "record_only"; }
const char* to_string(ExecForce e) {
    switch (e) {
        case ExecForce::Auto: return "auto";
        case ExecForce::Full: return "full";
        case ExecForce::RecordOnly: return "record_only";
    }
    return "?";
}

std::optional<ExecForce> parse_b_exec(const std::string& s) {
    std::string t;
    for (char c : trim(s)) t += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (t.empty() || t == "auto") return ExecForce::Auto;
    if (t == "full") return ExecForce::Full;
    if (t == "record_only") return ExecForce::RecordOnly;
    return std::nullopt;
}

bool test_mem_has(const std::string& list, const char* item) {
    size_t i = 0;
    while (i <= list.size()) {
        size_t j = list.find(',', i);
        if (j == std::string::npos) j = list.size();
        std::string t;
        for (char c : trim(list.substr(i, j - i))) t += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (!t.empty() && t == item) return true;
        i = j + 1;
    }
    return false;
}

// ---- decision tables -----------------------------------------------------------------------------

Tri replay_outcome(bool ran, VkResult r) {
    if (!ran) return Tri::Unknown;
    if (r == VK_SUCCESS) return Tri::Yes;
    if (r == VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS) return Tri::No;
    return Tri::Unknown;  // out of memory etc.: says nothing about the address space
}

Tri xreplay_verdict(VkResult vk, uint64_t a_addr, uint64_t b_addr, uint64_t b_plain_addr) {
    if (a_addr == 0) return Tri::Unknown;
    if (vk == VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS) return Tri::No;
    if (vk != VK_SUCCESS) return Tri::Unknown;
    return b_addr == a_addr && b_plain_addr == a_addr ? Tri::Yes : Tri::No;
}

Tri replay_verdict(Tri outcome, uint64_t a_opaque, uint64_t a_addr, uint64_t b_addr, uint64_t b_plain_addr, const char** why) {
    *why = nullptr;
    if (outcome != Tri::Yes) return outcome;
    if (a_opaque == 0) return *why = " (A gave no opaque capture address)", Tri::Unknown;
    if (b_addr == 0 || b_addr != a_addr) return *why = " (B's address differs from A's)", Tri::No;
    if (b_plain_addr == 0) return *why = " (no plain buffer on B to check)", Tri::Unknown;
    if (b_plain_addr != a_addr) return *why = " (a plain buffer on B's replayed memory lands elsewhere)", Tri::No;
    return Tri::Yes;
}

bool replay_confirm_wanted(VkResult first) { return first == VK_ERROR_OUT_OF_DEVICE_MEMORY; }

Tri replay_confirm_verdict(VkResult first, bool retried, VkResult retry, bool retry_same_addr) {
    if (!replay_confirm_wanted(first)) return replay_outcome(true, first);
    return (retried && retry == VK_SUCCESS && retry_same_addr) ? Tri::No : Tri::Unknown;
}

std::optional<ReplayProbeKnob> parse_replay_probe(const std::string& s) {
    if (s.empty() || s == "auto") return ReplayProbeKnob::Auto;
    if (s == "force") return ReplayProbeKnob::Force;
    if (s == "skip") return ReplayProbeKnob::Skip;
    return std::nullopt;
}

ReplayProbePlan plan_replay_probe(bool same_physical, bool a_nvidia_proprietary, ReplayProbeKnob knob) {
    if (knob == ReplayProbeKnob::Force) return ReplayProbePlan::Run;
    if (knob == ReplayProbeKnob::Skip) return ReplayProbePlan::Skip;
    return (same_physical && a_nvidia_proprietary) ? ReplayProbePlan::DriverRuleShared : ReplayProbePlan::Run;
}

bool replay_refused(VkResult b_result, bool nvidia_proprietary) {
    if (b_result == VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS) return true;
    return nvidia_proprietary && b_result == VK_ERROR_OUT_OF_DEVICE_MEMORY;
}

Tri drm_heuristic(bool both_have_render_node, bool same_render_node, int new_render_fds, bool amdgpu) {
    if (!amdgpu || !both_have_render_node || !same_render_node) return Tri::Unknown;
    return new_render_fds > 0 ? Tri::Yes : Tri::No;
}

bool drm_dedup_driver(const DeviceIdentity* a) { return a && a->vendor_id == 0x1002; }

Tri decide_vm_isolated(Tri replay, Tri drm, Tri va, bool* conflict, std::string* basis) {
    Tri res = Tri::Unknown;
    std::string why = "none";
    if (replay != Tri::Unknown) {
        res = replay;
        why = "replay";
    } else if (va == Tri::Yes) {
        res = Tri::Yes;
        why = "va_overlap";
    } else if (drm != Tri::Unknown) {
        res = drm;
        why = "drm_fd";
    }
    bool c = false;
    if (res != Tri::Unknown && why == "replay") {
        c = (va == Tri::Yes && res == Tri::No) || (drm != Tri::Unknown && drm != res);
    }
    if (conflict) *conflict = c;
    if (basis) *basis = why;
    return res;
}

Topology decide_topology(bool same_physical, Tri vm_isolated) {
    if (!same_physical) return Topology::TwoCard;
    return vm_isolated == Tri::Yes ? Topology::SameIso : Topology::SameShared;
}

BExec decide_b_exec(Topology t, bool app_bda, ExecForce force) {
    if (force == ExecForce::Full) return BExec::Full;
    if (force == ExecForce::RecordOnly) return BExec::RecordOnly;
    return (t == Topology::SameShared && app_bda) ? BExec::RecordOnly : BExec::Full;
}

HostRung decide_host_rung(const HostRungProbe& p) {
    if (p.b_record_only && !p.force_shadow) return HostRung::DirectA;
    if (p.lavapipe) return HostRung::Shadow;
    if (p.dmabuf == Tri::Yes && !p.two_devices) return HostRung::Dmabuf;
    if (p.hostptr == Tri::Yes) return HostRung::Hostptr;
    return HostRung::Shadow;
}

const char* host_rung_basis(const HostRungProbe& p) {
    if (p.b_record_only && !p.force_shadow) return "b_record_only";
    if (p.lavapipe) return "lavapipe";
    if (p.dmabuf == Tri::Yes && !p.two_devices) return "dmabuf_probe";
    if (p.hostptr == Tri::Yes) return "hostptr_probe";
    if (p.dmabuf == Tri::Yes) return "dmabuf_serialises";
    return "baseline";
}

HostRung host_rung_for_alloc(HostRung device_rung, bool alloc_has_device_address) {
    if (device_rung == HostRung::DirectA) return HostRung::DirectA;
    return alloc_has_device_address ? HostRung::Shadow : device_rung;
}

// ---- AFR transport capability ----------------------------------------------------------------------

bool xfer_prereq(const XferInput& in, XferRung r, const char** why) {
    const char* w = nullptr;
    if (!in.afr) w = "not_requested";
    else if (r == XferRung::Memcpy) w = nullptr;
    else if (xfer::idx(r) < xfer::idx(xfer::cap_rung(in.cap))) w = "cap";
    else if (!in.fns || (r == XferRung::Dmabuf ? !in.ext_dmabuf : !in.ext_host)) w = "no_extensions";
    else if (!in.foreign) w = "no_foreign";
    else if (r == XferRung::Dmabuf && in.opaque_requested && !in.same_uuid) w = "opaque_needs_same_device";
    else if (r == XferRung::Dmabuf && !in.dmabuf_props) w = "dmabuf_not_exportable";
    else if (r == XferRung::Hostptr && !in.host_props) w = "hostptr_not_importable";
    else if (r == XferRung::Hostptr && in.host_align == 0) w = "hostptr_align";
    if (why) *why = w;
    return w == nullptr;
}

namespace {
Tri xfer_test(const XferInput& in, XferRung r) { return r == XferRung::Dmabuf ? in.dmabuf_test : in.hostptr_test; }
}  // namespace

Tri xfer_blocks(const XferInput& in, XferRung r) {
    return r == XferRung::Dmabuf ? in.dmabuf_blocks : r == XferRung::Hostptr ? in.hostptr_blocks : Tri::Unknown;
}

bool xfer_rung_blocked(const XferInput& in, XferRung r) {
    return in.cap == xfer::Cap::Auto && in.two_phys && r != XferRung::Memcpy && xfer_blocks(in, r) == Tri::Yes;
}

XferRung decide_xfer_rung(const XferInput& in) {
    if (!in.afr) return XferRung::Memcpy;
    for (uint32_t i = xfer::idx(xfer::cap_rung(in.cap)); i < xfer::idx(XferRung::Memcpy); ++i) {
        const auto r = static_cast<XferRung>(i);
        if (xfer_prereq(in, r, nullptr) && xfer_test(in, r) == Tri::Yes && !xfer_rung_blocked(in, r)) return r;
    }
    return XferRung::Memcpy;
}

const char* xfer_rung_basis(const XferInput& in) {
    if (!in.afr) return "not_requested";
    if (in.cap == xfer::Cap::Memcpy) return "cap_memcpy";
    const XferRung got = decide_xfer_rung(in);
    if (got == XferRung::Dmabuf) return "dmabuf_selftest";
    if (got == XferRung::Hostptr) return "hostptr_selftest";
    const XferRung top = xfer::cap_rung(in.cap);
    bool tested = false, untested = false, blocked = false;
    for (uint32_t i = xfer::idx(top); i < xfer::idx(XferRung::Memcpy); ++i) {
        const auto r = static_cast<XferRung>(i);
        if (!xfer_prereq(in, r, nullptr)) continue;
        if (xfer_test(in, r) == Tri::Unknown) untested = true;
        else tested = true;
        if (xfer_test(in, r) == Tri::Yes && xfer_rung_blocked(in, r)) blocked = true;
    }
    if (blocked) return "selftest_blocks";
    if (tested) return "selftest_failed";
    if (untested) return "selftest_not_run";
    const char* why = nullptr;
    xfer_prereq(in, top, &why);
    return why ? why : "selftest_not_run";
}

// ---- Vulkan probes -------------------------------------------------------------------------------

namespace {

const char* vkr(VkResult r) {
    switch (r) {
        case VK_SUCCESS: return "VK_SUCCESS";
        case VK_ERROR_OUT_OF_HOST_MEMORY: return "VK_ERROR_OUT_OF_HOST_MEMORY";
        case VK_ERROR_OUT_OF_DEVICE_MEMORY: return "VK_ERROR_OUT_OF_DEVICE_MEMORY";
        case VK_ERROR_INITIALIZATION_FAILED: return "VK_ERROR_INITIALIZATION_FAILED";
        case VK_ERROR_MEMORY_MAP_FAILED: return "VK_ERROR_MEMORY_MAP_FAILED";
        case VK_ERROR_FEATURE_NOT_PRESENT: return "VK_ERROR_FEATURE_NOT_PRESENT";
        case VK_ERROR_EXTENSION_NOT_PRESENT: return "VK_ERROR_EXTENSION_NOT_PRESENT";
        case VK_ERROR_INVALID_EXTERNAL_HANDLE: return "VK_ERROR_INVALID_EXTERNAL_HANDLE";
        case VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS: return "VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS";
        default: return "VK_RESULT_OTHER";
    }
}

constexpr uint32_t kNone = UINT32_MAX;

uint32_t pick_type(const VkPhysicalDeviceMemoryProperties& m, uint32_t bits, VkMemoryPropertyFlags want) {
    for (uint32_t i = 0; i < m.memoryTypeCount; ++i)
        if ((bits & (1u << i)) && (m.memoryTypes[i].propertyFlags & want) == want) return i;
    return kNone;
}

struct Blk {
    VkBuffer buf = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkDeviceSize size = 0;
    uint32_t type = 0;
    uint64_t addr = 0, opaque = 0;
};

uint64_t buffer_address(const ProbeSide& s, VkBuffer b) {
    VkBufferDeviceAddressInfo i{};
    i.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO;
    i.buffer = b;
    if (s.dt->GetBufferDeviceAddress) return s.dt->GetBufferDeviceAddress(s.device, &i);
    return s.dt->GetBufferDeviceAddressKHR ? s.dt->GetBufferDeviceAddressKHR(s.device, &i) : 0;
}

uint64_t memory_opaque(const ProbeSide& s, VkDeviceMemory m) {
    VkDeviceMemoryOpaqueCaptureAddressInfo i{};
    i.sType = VK_STRUCTURE_TYPE_DEVICE_MEMORY_OPAQUE_CAPTURE_ADDRESS_INFO;
    i.memory = m;
    if (s.dt->GetDeviceMemoryOpaqueCaptureAddress) return s.dt->GetDeviceMemoryOpaqueCaptureAddress(s.device, &i);
    return s.dt->GetDeviceMemoryOpaqueCaptureAddressKHR ? s.dt->GetDeviceMemoryOpaqueCaptureAddressKHR(s.device, &i) : 0;
}

void free_blk(const ProbeSide& s, Blk* b) {
    if (b->buf) s.dt->DestroyBuffer(s.device, b->buf, nullptr);
    if (b->mem) s.dt->FreeMemory(s.device, b->mem, nullptr);
    *b = Blk{};
}

VkResult make_blk(const ProbeSide& s, VkDeviceSize size, bool capture, Blk* out) {
    VkBufferCreateInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bi.flags = capture ? VkBufferCreateFlags{VK_BUFFER_CREATE_DEVICE_ADDRESS_CAPTURE_REPLAY_BIT} : VkBufferCreateFlags{0};
    bi.size = size;
    bi.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
    bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    Blk b;
    VkResult r = s.dt->CreateBuffer(s.device, &bi, nullptr, &b.buf);
    if (r != VK_SUCCESS) return r;
    VkMemoryRequirements rq{};
    s.dt->GetBufferMemoryRequirements(s.device, b.buf, &rq);
    uint32_t t = pick_type(s.mem, rq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (t == kNone) t = pick_type(s.mem, rq.memoryTypeBits, 0);
    if (t == kNone) {
        free_blk(s, &b);
        return VK_ERROR_FEATURE_NOT_PRESENT;
    }
    VkMemoryAllocateFlagsInfo fi{};
    fi.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO;
    fi.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;
    if (capture) fi.flags |= VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_CAPTURE_REPLAY_BIT;
    VkMemoryAllocateInfo ai{};
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.pNext = &fi;
    ai.allocationSize = rq.size;
    ai.memoryTypeIndex = t;
    r = s.dt->AllocateMemory(s.device, &ai, nullptr, &b.mem);
    if (r == VK_SUCCESS) r = s.dt->BindBufferMemory(s.device, b.buf, b.mem, 0);
    if (r != VK_SUCCESS) {
        free_blk(s, &b);
        return r;
    }
    b.size = rq.size;
    b.type = t;
    b.addr = buffer_address(s, b.buf);
    if (capture) b.opaque = memory_opaque(s, b.mem);
    *out = b;
    return VK_SUCCESS;
}

// B allocates `size` bytes of A's memory type at `opaque` (capture/replay) and binds a capture/replay buffer at offset 0 with
// `buf_opaque`; *b_addr is the address B's buffer got. With `b_plain`, a plain buffer is bound there too and *b_plain is its
// address (0 if it could not be made). Everything is freed again before returning.
VkResult b_replay_at(const ProbeInput& in, uint64_t opaque, uint64_t buf_opaque, VkDeviceSize size, uint32_t type, uint64_t* b_addr,
                     uint64_t* b_plain) {
    VkMemoryOpaqueCaptureAddressAllocateInfo oi{};
    oi.sType = VK_STRUCTURE_TYPE_MEMORY_OPAQUE_CAPTURE_ADDRESS_ALLOCATE_INFO;
    oi.opaqueCaptureAddress = opaque;
    VkMemoryAllocateFlagsInfo fi{};
    fi.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO;
    fi.pNext = &oi;
    fi.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT | VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_CAPTURE_REPLAY_BIT;
    VkMemoryAllocateInfo ai{};
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.pNext = &fi;
    ai.allocationSize = size;
    ai.memoryTypeIndex = type;
    VkDeviceMemory m = VK_NULL_HANDLE;
    VkBuffer bb = VK_NULL_HANDLE, bp = VK_NULL_HANDLE;
    *b_addr = 0;
    if (b_plain) *b_plain = 0;
    VkResult vk = in.b.dt->AllocateMemory(in.b.device, &ai, nullptr, &m);
    if (vk == VK_SUCCESS) {
        // The proof is the address B actually gets: a capture-replay buffer bound at offset 0 must land on A's address.
        VkBufferOpaqueCaptureAddressCreateInfo boi{};
        boi.sType = VK_STRUCTURE_TYPE_BUFFER_OPAQUE_CAPTURE_ADDRESS_CREATE_INFO;
        boi.opaqueCaptureAddress = buf_opaque;
        VkBufferCreateInfo bci{};
        bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bci.pNext = &boi;
        bci.flags = VK_BUFFER_CREATE_DEVICE_ADDRESS_CAPTURE_REPLAY_BIT;
        bci.size = 65536;
        bci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
        bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        vk = in.b.dt->CreateBuffer(in.b.device, &bci, nullptr, &bb);
        if (vk == VK_SUCCESS) vk = in.b.dt->BindBufferMemory(in.b.device, bb, m, 0);
        if (vk == VK_SUCCESS) *b_addr = buffer_address(in.b, bb);
        // The pairing (memory.cpp alloc_paired) replays the memory only and creates the app's buffers on B as the app did,
        // without a buffer capture address: a plain buffer on the replayed memory must land on A's address too.
        if (vk == VK_SUCCESS && b_plain) {
            bci.pNext = nullptr;
            bci.flags = 0;
            if (in.b.dt->CreateBuffer(in.b.device, &bci, nullptr, &bp) == VK_SUCCESS &&
                in.b.dt->BindBufferMemory(in.b.device, bp, m, 0) == VK_SUCCESS)
                *b_plain = buffer_address(in.b, bp);
        }
    }
    if (bp) in.b.dt->DestroyBuffer(in.b.device, bp, nullptr);
    if (bb) in.b.dt->DestroyBuffer(in.b.device, bb, nullptr);
    if (m) in.b.dt->FreeMemory(in.b.device, m, nullptr);
    return vk;
}
// Chaos exec (3.8.3): a probe's B allocation must fit B's budget. The probes free everything before vkCreateDevice returns, so only
// the size itself is admitted (nothing else is allocated on B yet).
bool b_probe_fits(const ProbeInput& in, uint64_t size) { return !in.hetero || in.b_cap == 0 || size <= in.b_cap; }

ProbeResult probe_replay(const ProbeInput& in) {
    ProbeResult p;
    if (!in.a.bda_replay || !in.b.bda_replay) {
        p.note = "bufferDeviceAddressCaptureReplay not enabled on A and B";
        return p;
    }
    Blk blk;
    VkResult r = make_blk(in.a, 65536, true, &blk);
    if (r != VK_SUCCESS) {
        p.vk = r;
        p.note = "capture block on A failed";
        return p;
    }
    p.ran = true;
    // A's buffer's own opaque address, when the entry point is there (buffer capture/replay); 0 lets the address follow
    // the memory, which is the same thing at bind offset 0.
    uint64_t buf_opaque = 0;
    if (in.a.dt->GetBufferOpaqueCaptureAddress) {
        VkBufferDeviceAddressInfo bi{};
        bi.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO;
        bi.buffer = blk.buf;
        buf_opaque = in.a.dt->GetBufferOpaqueCaptureAddress(in.a.device, &bi);
    }
    const uint64_t a_addr = blk.addr, a_opaque = blk.opaque;
    const VkDeviceSize a_size = blk.size;
    uint32_t b_type = blk.type;  // the type B replays in: A's own, or under chaos exec B's own type for A's (H5)
    if (in.mem_map) {
        b_type = blk.type < VK_MAX_MEMORY_TYPES ? in.mem_map[blk.type] : UINT32_MAX;
        if (b_type == UINT32_MAX) {
            free_blk(in.a, &blk);
            p.note = "no_b_type";
            return p;
        }
    }
    if (!b_probe_fits(in, a_size)) {
        free_blk(in.a, &blk);
        p.note = "skipped: B budget (WDB_TEST_CHAOS_B_MAX_MB)";
        return p;
    }
    uint64_t b_addr = 0, b_plain = 0;
    p.vk = b_replay_at(in, a_opaque, buf_opaque, a_size, b_type, &b_addr, &b_plain);
    // Confirmation (NVIDIA: OUT_OF_DEVICE_MEMORY because the range is taken): with A's block gone, the same replay again.
    bool retried = false;
    VkResult retry = VK_SUCCESS;
    uint64_t b_addr2 = 0;
    free_blk(in.a, &blk);
    if (replay_confirm_wanted(p.vk) && a_opaque != 0) {
        retried = true;
        retry = b_replay_at(in, a_opaque, buf_opaque, a_size, b_type, &b_addr2, nullptr);
    }
    // buf_opaque is A's buffer-level capture value, for the record only: RADV returns the buffer's address (non-zero).
    char n[256];
    snprintf(n, sizeof n, "opaque=0x%llx a_addr=0x%llx b_addr=0x%llx b_plain_addr=0x%llx buf_opaque=0x%llx",
             static_cast<unsigned long long>(a_opaque), static_cast<unsigned long long>(a_addr),
             static_cast<unsigned long long>(b_addr), static_cast<unsigned long long>(b_plain),
             static_cast<unsigned long long>(buf_opaque));
    p.note = n;
    const Tri first = replay_confirm_verdict(p.vk, retried, retry, b_addr2 != 0 && b_addr2 == a_addr);
    if (retried) {
        snprintf(n, sizeof n, " confirm: A's block freed, B replay=%s b_addr=0x%llx%s", vkr(retry), static_cast<unsigned long long>(b_addr2),
                 first == Tri::No ? " (A's live block held the range: one shared VA space)" : " (inconclusive)");
        p.note += n;
    }
    // Yes only with a real capture (opaque != 0) that B reproduced exactly with both its buffers (b_addr and b_plain == A's).
    const char* why = nullptr;
    p.outcome = replay_verdict(first, a_opaque, a_addr, b_addr, b_plain, &why);
    if (why) p.note += why;
    return p;
}

// A verdict the replay probe reached through its confirmation step (replay_confirm_verdict: OUT_OF_DEVICE_MEMORY, then success at A's
// address once A's block was freed) is kept for the process: the collision it needs makes NVIDIA's kernel module log a "VA Space
// alloc failed" line, and whether two devices of this process share a VA space does not change between device creations.
// Keyed by both devices' UUIDs; only that verdict is cached (RADV's INVALID_OPAQUE_CAPTURE_ADDRESS answer is silent and is
// probed every time, as before).
struct ReplayCache {
    std::mutex mu;
    bool valid = false;
    std::array<uint8_t, 16> a{}, b{};
    ProbeResult r;
};
ReplayCache& replay_cache() {
    static ReplayCache* c = new ReplayCache;  // never destroyed: device creation may run during exit
    return *c;
}
bool replay_cacheable(const ProbeInput& in) { return in.a_id && in.b_id && in.a_id->has_id && in.b_id->has_id; }

ProbeResult probe_replay_cached(const ProbeInput& in) {
    const bool keyed = replay_cacheable(in) && in.a.bda_replay && in.b.bda_replay;
    if (keyed) {
        ReplayCache& c = replay_cache();
        std::lock_guard<std::mutex> lk(c.mu);
        if (c.valid && c.a == in.a_id->device_uuid && c.b == in.b_id->device_uuid) {
            ProbeResult p = c.r;
            p.note = "cached from this process's first probe: " + p.note;
            return p;
        }
    }
    ProbeResult p = probe_replay(in);
    if (keyed && p.ran && p.outcome == Tri::No && replay_confirm_wanted(p.vk)) {
        ReplayCache& c = replay_cache();
        std::lock_guard<std::mutex> lk(c.mu);
        c.valid = true;
        c.a = in.a_id->device_uuid;
        c.b = in.b_id->device_uuid;
        c.r = p;
    }
    return p;
}

// Ruling 42: the cross-driver replay probe (WDB_TEST_XREPLAY=probe, B = RADV; the caller checked every condition). Across drivers A's
// opaque value means nothing to B, so B is given A's DEVICE address of the block (a buffer at offset 0) as its opaque value (RADV
// reads its opaque value as the GPU address). Yes only when both of B's buffers at offset 0 (a capture-replay one and a plain one)
// land on A's address exactly. One B allocation and two B buffers, all freed before returning.
ProbeResult probe_replay_x_once(const ProbeInput& in) {
    ProbeResult p;
    const char* an = in.a_id && in.a_id->has_driver ? in.a_id->driver_name.c_str() : "-";
    const char* bn = in.b_id && in.b_id->has_driver ? in.b_id->driver_name.c_str() : "-";
    uint64_t a_addr = 0, b_addr = 0, b_plain = 0;
    auto log_line = [&]() {
        WDB_LOG_INFO("MIRROR_ICD_DIAG probe name=bda_replay_x result=%s vk=%s a_addr=0x%llx b_addr=0x%llx b_plain_addr=0x%llx a_driver=%u:%s "
                     "b_driver=%u:%s note=\"%s\"",
                     p.ran ? to_string(p.outcome) : "skipped", vkr(p.vk), static_cast<unsigned long long>(a_addr),
                     static_cast<unsigned long long>(b_addr), static_cast<unsigned long long>(b_plain),
                     in.a_id ? in.a_id->driver_id : 0u, an, in.b_id ? in.b_id->driver_id : 0u, bn, p.note.c_str());
    };
    if (!in.a.bda_replay || !in.b.bda_replay) {
        p.note = "bufferDeviceAddressCaptureReplay not enabled on A and B";
        log_line();
        return p;
    }
    Blk blk;
    VkResult r = make_blk(in.a, 65536, true, &blk);
    if (r != VK_SUCCESS) {
        p.vk = r;
        p.note = "capture block on A failed";
        log_line();
        return p;
    }
    a_addr = blk.addr;
    const uint32_t bt = in.mem_map && blk.type < VK_MAX_MEMORY_TYPES ? in.mem_map[blk.type] : UINT32_MAX;
    if (bt == UINT32_MAX || !b_probe_fits(in, blk.size)) {
        p.note = bt == UINT32_MAX ? "no_b_type" : "skipped: B budget (WDB_TEST_CHAOS_B_MAX_MB)";
        free_blk(in.a, &blk);
        log_line();
        return p;
    }
    p.ran = true;
    VkMemoryOpaqueCaptureAddressAllocateInfo oi{};
    oi.sType = VK_STRUCTURE_TYPE_MEMORY_OPAQUE_CAPTURE_ADDRESS_ALLOCATE_INFO;
    oi.opaqueCaptureAddress = a_addr;
    VkMemoryAllocateFlagsInfo fi{};
    fi.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO;
    fi.pNext = &oi;
    fi.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT | VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_CAPTURE_REPLAY_BIT;
    VkMemoryAllocateInfo ai{};
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.pNext = &fi;
    ai.allocationSize = blk.size;
    ai.memoryTypeIndex = bt;
    VkDeviceMemory m = VK_NULL_HANDLE;
    VkBuffer bb = VK_NULL_HANDLE, bp = VK_NULL_HANDLE;
    p.vk = in.b.dt->AllocateMemory(in.b.device, &ai, nullptr, &m);
    if (p.vk == VK_SUCCESS) {
        VkBufferOpaqueCaptureAddressCreateInfo boi{};
        boi.sType = VK_STRUCTURE_TYPE_BUFFER_OPAQUE_CAPTURE_ADDRESS_CREATE_INFO;
        boi.opaqueCaptureAddress = a_addr;
        VkBufferCreateInfo bci{};
        bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bci.pNext = &boi;
        bci.flags = VK_BUFFER_CREATE_DEVICE_ADDRESS_CAPTURE_REPLAY_BIT;
        bci.size = 65536;
        bci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
        bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        p.vk = in.b.dt->CreateBuffer(in.b.device, &bci, nullptr, &bb);
        if (p.vk == VK_SUCCESS) p.vk = in.b.dt->BindBufferMemory(in.b.device, bb, m, 0);
        if (p.vk == VK_SUCCESS) b_addr = buffer_address(in.b, bb);
        if (p.vk == VK_SUCCESS) {  // the plain buffer: what an application buffer bound there gets
            bci.pNext = nullptr;
            bci.flags = 0;
            p.vk = in.b.dt->CreateBuffer(in.b.device, &bci, nullptr, &bp);
            if (p.vk == VK_SUCCESS) p.vk = in.b.dt->BindBufferMemory(in.b.device, bp, m, 0);
            if (p.vk == VK_SUCCESS) b_plain = buffer_address(in.b, bp);
        }
    }
    if (bp) in.b.dt->DestroyBuffer(in.b.device, bp, nullptr);
    if (bb) in.b.dt->DestroyBuffer(in.b.device, bb, nullptr);
    if (m) in.b.dt->FreeMemory(in.b.device, m, nullptr);
    free_blk(in.a, &blk);
    p.outcome = xreplay_verdict(p.vk, a_addr, b_addr, b_plain);
    char n[160];
    snprintf(n, sizeof n, "cross-driver: B given A's device address a_addr=0x%llx b_addr=0x%llx b_plain_addr=0x%llx%s",
             static_cast<unsigned long long>(a_addr), static_cast<unsigned long long>(b_addr), static_cast<unsigned long long>(b_plain),
             p.vk == VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS ? " (B refused the address)"
             : p.outcome == Tri::No                          ? " (B's address differs from A's)"
                                                             : "");
    p.note = n;
    log_line();
    return p;
}

// Once per process per pair (both devices' UUIDs): later devices reuse the first answer (the note says so) and log no new line.
ProbeResult probe_replay_x(const ProbeInput& in) {
    struct Entry { std::array<uint8_t, 16> a, b; ProbeResult r; };
    static std::mutex* mu = new std::mutex;
    static std::vector<Entry>* done = new std::vector<Entry>;
    std::array<uint8_t, 16> ua{}, ub{};
    if (in.a_id) ua = in.a_id->device_uuid;
    if (in.b_id) ub = in.b_id->device_uuid;
    std::lock_guard<std::mutex> lk(*mu);
    for (const Entry& e : *done)
        if (e.a == ua && e.b == ub) {
            ProbeResult r = e.r;
            r.note += " (cached)";
            return r;
        }
    ProbeResult r = probe_replay_x_once(in);
    done->push_back(Entry{ua, ub, r});
    return r;
}

ProbeResult probe_va(const ProbeInput& in) {
    ProbeResult p;
    if (!in.a.bda || !in.b.bda) {
        p.note = "bufferDeviceAddress not enabled on A and B";
        return p;
    }
    constexpr int kN = 8;
    constexpr VkDeviceSize kSize = 1u << 20;
    std::vector<Blk> as(kN), bs(kN);
    VkResult r = VK_SUCCESS;
    for (int i = 0; i < kN && r == VK_SUCCESS; ++i) r = make_blk(in.a, kSize, false, &as[static_cast<size_t>(i)]);
    for (int i = 0; i < kN && r == VK_SUCCESS; ++i) r = make_blk(in.b, kSize, false, &bs[static_cast<size_t>(i)]);
    if (r != VK_SUCCESS) {
        p.vk = r;
        p.note = "allocation failed";
    } else {
        p.ran = true;
        int overlaps = 0;
        for (const Blk& x : as)
            for (const Blk& y : bs)
                if (x.addr < y.addr + y.size && y.addr < x.addr + x.size) ++overlaps;
        char n[96];
        snprintf(n, sizeof n, "a0=0x%llx b0=0x%llx overlaps=%d", static_cast<unsigned long long>(as[0].addr),
                 static_cast<unsigned long long>(bs[0].addr), overlaps);
        p.note = n;
        // Overlap proves separate VMs; no overlap proves nothing (isolated VMs may simply lay out differently).
        p.outcome = overlaps > 0 ? Tri::Yes : Tri::Unknown;
        if (overlaps == 0) p.note += " (no overlap: inconclusive)";
    }
    for (Blk& b : as) free_blk(in.a, &b);
    for (Blk& b : bs) free_blk(in.b, &b);
    return p;
}

constexpr size_t kPage = 65536;

bool pattern_ok(const uint8_t* p) {
    for (size_t i = 0; i < kPage; ++i)
        if (p[i] != static_cast<uint8_t>(i * 7 + 1)) return false;
    return true;
}

ProbeResult probe_hostptr(const ProbeInput& in) {
    ProbeResult p;
    if (!b_probe_fits(in, kPage)) {
        p.note = "skipped: B budget (WDB_TEST_CHAOS_B_MAX_MB)";
        return p;
    }
    if (!in.a.ext_host || !in.b.ext_host || !in.a.dt->GetMemoryHostPointerPropertiesEXT || !in.b.dt->GetMemoryHostPointerPropertiesEXT) {
        p.note = "VK_EXT_external_memory_host not enabled on A and B";
        return p;
    }
    void* host = nullptr;
    if (posix_memalign(&host, kPage, kPage) != 0) {
        p.note = "posix_memalign failed";
        return p;
    }
    for (size_t i = 0; i < kPage; ++i) static_cast<uint8_t*>(host)[i] = static_cast<uint8_t>(i * 7 + 1);
    p.ran = true;
    p.outcome = Tri::Yes;
    const ProbeSide* sides[2] = {&in.a, &in.b};
    for (int k = 0; k < 2 && p.outcome == Tri::Yes; ++k) {
        const ProbeSide& s = *sides[k];
        const char* nm = k == 0 ? "A" : "B";
        VkMemoryHostPointerPropertiesEXT hp{};
        hp.sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT;
        p.vk = s.dt->GetMemoryHostPointerPropertiesEXT(s.device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, host, &hp);
        uint32_t t = p.vk == VK_SUCCESS ? pick_type(s.mem, hp.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) : kNone;
        if (t == kNone) {
            p.outcome = Tri::No;
            p.note = std::string(nm) + ": no host-visible type for host pointer";
            break;
        }
        VkImportMemoryHostPointerInfoEXT ii{};
        ii.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT;
        ii.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
        ii.pHostPointer = host;
        VkMemoryAllocateInfo ai{};
        ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        ai.pNext = &ii;
        ai.allocationSize = kPage;
        ai.memoryTypeIndex = t;
        VkDeviceMemory m = VK_NULL_HANDLE;
        p.vk = s.dt->AllocateMemory(s.device, &ai, nullptr, &m);
        if (p.vk != VK_SUCCESS) {
            p.outcome = Tri::No;
            p.note = std::string(nm) + ": import failed";
            break;
        }
        void* map = nullptr;
        p.vk = s.dt->MapMemory(s.device, m, 0, kPage, 0, &map);
        if (p.vk != VK_SUCCESS || !map || !pattern_ok(static_cast<const uint8_t*>(map))) {
            p.outcome = Tri::No;
            p.note = std::string(nm) + ": mapping does not show the host pattern";
        } else {
            p.vk = VK_SUCCESS;
        }
        if (map) s.dt->UnmapMemory(s.device, m);
        s.dt->FreeMemory(s.device, m, nullptr);
    }
    free(host);
    if (p.outcome == Tri::Yes) p.note = "import + mapped pattern verified on A and B";
    return p;
}

uint64_t probe_now_ns() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
}

// ---- ruling 48 (a): the two-device dmabuf probe, through B's GPU ------------------------------------------------------------

// B's type for its import of A's type `ta`: the rung's own rule (memory.cpp alloc_dmabuf), so the probe tests what the rung will do.
uint32_t probe_import_type_b(const ProbeInput& in, uint32_t ta, uint32_t bits) {
    if (in.mem_map) {  // chaos exec: B's own flags of the mapped type (hetero::pick_import_type_b's rule)
        const uint32_t hint = ta < VK_MAX_MEMORY_TYPES ? in.mem_map[ta] : kNone;
        VkMemoryPropertyFlags f[VK_MAX_MEMORY_TYPES];
        const uint32_t n = std::min<uint32_t>(in.b.mem.memoryTypeCount, VK_MAX_MEMORY_TYPES);
        for (uint32_t i = 0; i < n; ++i) f[i] = in.b.mem.memoryTypes[i].propertyFlags;
        const VkMemoryPropertyFlags want = hint < n ? f[hint] : in.a.mem.memoryTypes[ta].propertyFlags;
        const uint32_t t = pick_host_import_type(f, n, bits, hint, want, HostImportRelax::CachedOrDeviceLocal);  // = hetero::pick_import_type_b
        return t == kNoImportType ? kNone : t;
    }
    const uint32_t t = xfer::pick_import_type(in.b.mem, bits, in.a.mem.memoryTypes[ta].propertyFlags, ta);
    return t == UINT32_MAX ? kNone : t;
}

struct GpuCheck {
    const char* step = nullptr;  // null: B's copy showed A's pattern
    VkResult vk = VK_SUCCESS;
    bool leaked = false;  // B's fence wait timed out: B's objects are left alone (B may still be using them)
    uint32_t tb = kNone;
    uint64_t ns = 0;  // B's submit to fence
};

// A exports `ta` (64 KiB), its CPU writes the pattern through A's own mapping; B imports, copies the import into a buffer B
// allocated itself (host-visible on B) and the layer reads that buffer. The CPU never touches B's import.
GpuCheck gpu_check_type(const ProbeInput& in, uint32_t ta) {
    GpuCheck g;
    const VkuDeviceDispatchTable& A = *in.a.dt;
    const VkuDeviceDispatchTable& B = *in.b.dt;
    VkDeviceMemory ma = VK_NULL_HANDLE, imp = VK_NULL_HANDLE, dst_mem = VK_NULL_HANDLE;
    VkBuffer src = VK_NULL_HANDLE, dst = VK_NULL_HANDLE;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    int fd = -1;
    void* map_a = nullptr;
    void* map_d = nullptr;
    auto fail = [&](const char* step, VkResult r) {
        g.step = step;
        g.vk = r;
    };
    do {
        VkExportMemoryAllocateInfo ei{VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO, nullptr, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &ei, kPage, ta};
        VkResult r = A.AllocateMemory(in.a.device, &ai, nullptr, &ma);
        if (r != VK_SUCCESS) {
            fail("export_alloc_a", r);
            break;
        }
        if ((r = A.MapMemory(in.a.device, ma, 0, kPage, 0, &map_a)) != VK_SUCCESS || !map_a) {
            fail("map_a", r);
            break;
        }
        for (size_t i = 0; i < kPage; ++i) static_cast<uint8_t*>(map_a)[i] = static_cast<uint8_t>(i * 7 + 1);
        if (!(in.a.mem.memoryTypes[ta].propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
            const VkMappedMemoryRange mr{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, nullptr, ma, 0, VK_WHOLE_SIZE};
            A.FlushMappedMemoryRanges(in.a.device, 1, &mr);
        }
        VkMemoryGetFdInfoKHR gi{VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR, nullptr, ma, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
        if ((r = A.GetMemoryFdKHR(in.a.device, &gi, &fd)) != VK_SUCCESS || fd < 0) {
            fail("export_fd_a", r);
            break;
        }
        VkMemoryFdPropertiesKHR fp{VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR, nullptr, 0};
        if ((r = B.GetMemoryFdPropertiesKHR(in.b.device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, fd, &fp)) != VK_SUCCESS) {
            fail("fd_props_b", r);
            break;
        }
        const VkExternalMemoryBufferCreateInfo xb{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO, nullptr, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
        const VkBufferCreateInfo sci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, &xb, 0, kPage, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, nullptr};
        if ((r = B.CreateBuffer(in.b.device, &sci, nullptr, &src)) != VK_SUCCESS) {
            fail("src_buffer_b", r);
            break;
        }
        VkMemoryRequirements rq{};
        B.GetBufferMemoryRequirements(in.b.device, src, &rq);
        g.tb = probe_import_type_b(in, ta, fp.memoryTypeBits & rq.memoryTypeBits);
        if (g.tb == kNone) {
            fail("no_import_type_b", VK_ERROR_FEATURE_NOT_PRESENT);
            break;
        }
        VkImportMemoryFdInfoKHR ii{VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR, nullptr, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, fd};
        VkMemoryAllocateInfo bi{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &ii, kPage, g.tb};
        if ((r = B.AllocateMemory(in.b.device, &bi, nullptr, &imp)) != VK_SUCCESS) {
            fail("import_b", r);
            break;
        }
        fd = -1;  // consumed by the import
        if ((r = B.BindBufferMemory(in.b.device, src, imp, 0)) != VK_SUCCESS) {
            fail("bind_src_b", r);
            break;
        }
        const VkBufferCreateInfo dci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, nullptr, 0, kPage, VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, nullptr};
        if ((r = B.CreateBuffer(in.b.device, &dci, nullptr, &dst)) != VK_SUCCESS) {
            fail("dst_buffer_b", r);
            break;
        }
        B.GetBufferMemoryRequirements(in.b.device, dst, &rq);
        uint32_t td = pick_type(in.b.mem, rq.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
        if (td == kNone) td = pick_type(in.b.mem, rq.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
        if (td == kNone) {
            fail("no_dst_type_b", VK_ERROR_FEATURE_NOT_PRESENT);
            break;
        }
        const VkMemoryAllocateInfo dai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, rq.size, td};
        if ((r = B.AllocateMemory(in.b.device, &dai, nullptr, &dst_mem)) != VK_SUCCESS) {
            fail("dst_alloc_b", r);
            break;
        }
        if ((r = B.BindBufferMemory(in.b.device, dst, dst_mem, 0)) != VK_SUCCESS) {
            fail("bind_dst_b", r);
            break;
        }
        if ((r = B.MapMemory(in.b.device, dst_mem, 0, VK_WHOLE_SIZE, 0, &map_d)) != VK_SUCCESS || !map_d) {  // B's own memory
            fail("map_dst_b", r);
            break;
        }
        std::memset(map_d, 0, kPage);
        const VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, VK_COMMAND_POOL_CREATE_TRANSIENT_BIT, in.b.family};
        if ((r = B.CreateCommandPool(in.b.device, &pci, nullptr, &pool)) != VK_SUCCESS) {
            fail("pool_b", r);
            break;
        }
        VkCommandBuffer cb = VK_NULL_HANDLE;
        const VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
        if ((r = B.AllocateCommandBuffers(in.b.device, &cai, &cb)) != VK_SUCCESS) {
            fail("cmdbuf_b", r);
            break;
        }
        prepare_icd_dispatchable(cb);  // a B command buffer made below the loader (icd.h)
        const VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, 0};
        if ((r = B.CreateFence(in.b.device, &fci, nullptr, &fence)) != VK_SUCCESS) {
            fail("fence_b", r);
            break;
        }
        const VkCommandBufferBeginInfo cbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
        if ((r = B.BeginCommandBuffer(cb, &cbi)) != VK_SUCCESS) {
            fail("record_b", r);
            break;
        }
        const VkMemoryBarrier host_w{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_HOST_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT};
        B.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &host_w, 0, nullptr, 0, nullptr);
        const VkBufferCopy region{0, 0, kPage};
        B.CmdCopyBuffer(cb, src, dst, 1, &region);
        const VkMemoryBarrier to_host{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT};
        B.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &to_host, 0, nullptr, 0, nullptr);
        if ((r = B.EndCommandBuffer(cb)) != VK_SUCCESS) {
            fail("record_b", r);
            break;
        }
        const VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &cb, 0, nullptr};
        const uint64_t t0 = probe_now_ns();
        if ((r = B.QueueSubmit(in.b.queue, 1, &si, fence)) != VK_SUCCESS) {
            fail("submit_b", r);
            break;
        }
        r = B.WaitForFences(in.b.device, 1, &fence, VK_TRUE, 2000ull * 1000 * 1000);  // bounded: 2 s
        g.ns = probe_now_ns() - t0;
        if (r != VK_SUCCESS) {
            g.leaked = true;  // B may still run the copy: its objects stay (a hung B fails later through the normal paths)
            fail(r == VK_TIMEOUT ? "fence_timeout_b" : "fence_b", r);
            break;
        }
        if (!(in.b.mem.memoryTypes[td].propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
            const VkMappedMemoryRange mr{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, nullptr, dst_mem, 0, VK_WHOLE_SIZE};
            B.InvalidateMappedMemoryRanges(in.b.device, 1, &mr);
        }
        if (!pattern_ok(static_cast<const uint8_t*>(map_d))) fail("pattern_mismatch", VK_SUCCESS);
    } while (false);
    if (fd >= 0) close(fd);
    if (!g.leaked) {
        if (fence) B.DestroyFence(in.b.device, fence, nullptr);
        if (pool) B.DestroyCommandPool(in.b.device, pool, nullptr);
        if (map_d) B.UnmapMemory(in.b.device, dst_mem);
        if (dst) B.DestroyBuffer(in.b.device, dst, nullptr);
        if (dst_mem) B.FreeMemory(in.b.device, dst_mem, nullptr);
        if (src) B.DestroyBuffer(in.b.device, src, nullptr);
        if (imp) B.FreeMemory(in.b.device, imp, nullptr);
        if (map_a) A.UnmapMemory(in.a.device, ma);
        if (ma) A.FreeMemory(in.a.device, ma, nullptr);
    }
    return g;
}

// Debug level only, a diagnostic that decides nothing: B's CPU mapping of its import read in a forked child (child_read_pattern).
// Kept so a driver that fixes the CPU fault shows up in a debug log; off at the default level (a child per device creation, and a
// SIGBUS in it on amdgpu, is not something to do in every game's vkCreateDevice for a line nobody reads).
void log_dmabuf_cpu_diag(const ProbeInput& in, uint32_t ta) {
    if (!::wdb::log::enabled(::wdb::log::Level::Debug)) return;
    const VkuDeviceDispatchTable& A = *in.a.dt;
    const VkuDeviceDispatchTable& B = *in.b.dt;
    VkDeviceMemory ma = VK_NULL_HANDLE, mb = VK_NULL_HANDLE;
    void *map_a = nullptr, *map_b = nullptr;
    int fd = -1;
    std::string res = "setup_failed";
    VkExportMemoryAllocateInfo ei{VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO, nullptr, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &ei, kPage, ta};
    if (A.AllocateMemory(in.a.device, &ai, nullptr, &ma) == VK_SUCCESS && A.MapMemory(in.a.device, ma, 0, kPage, 0, &map_a) == VK_SUCCESS && map_a) {
        for (size_t i = 0; i < kPage; ++i) static_cast<uint8_t*>(map_a)[i] = static_cast<uint8_t>(i * 7 + 1);
        VkMemoryGetFdInfoKHR gi{VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR, nullptr, ma, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
        VkMemoryFdPropertiesKHR fp{VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR, nullptr, 0};
        if (A.GetMemoryFdKHR(in.a.device, &gi, &fd) == VK_SUCCESS && fd >= 0 &&
            B.GetMemoryFdPropertiesKHR(in.b.device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, fd, &fp) == VK_SUCCESS) {
            const uint32_t tb = pick_type(in.b.mem, fp.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
            VkImportMemoryFdInfoKHR ii{VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR, nullptr, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, fd};
            VkMemoryAllocateInfo bi{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &ii, kPage, tb};
            if (tb != kNone && B.AllocateMemory(in.b.device, &bi, nullptr, &mb) == VK_SUCCESS) {
                fd = -1;
                if (B.MapMemory(in.b.device, mb, 0, kPage, 0, &map_b) == VK_SUCCESS && map_b)
                    res = describe(child_read_pattern(static_cast<const volatile uint8_t*>(map_b), kPage, 2000));
            }
        }
    }
    if (fd >= 0) close(fd);
    if (map_b) B.UnmapMemory(in.b.device, mb);
    if (mb) B.FreeMemory(in.b.device, mb, nullptr);
    if (map_a) A.UnmapMemory(in.a.device, ma);
    if (ma) A.FreeMemory(in.a.device, ma, nullptr);
    WDB_LOG_DEBUG("MIRROR_ICD_DIAG probe name=dmabuf_cpu_diag type=%u result=%s note=\"B's CPU mapping of A's dma-buf, read in a forked child; diagnostic only, decides nothing (ruling 48 a)\"",
                  ta, res.c_str());
}

ProbeResult probe_dmabuf_gpu(const ProbeInput& in) {
    ProbeResult p;
    if (!in.b.queue || in.b.family == UINT32_MAX) {
        p.note = "two devices: no B queue for the GPU-side check";
        return p;
    }
    const uint32_t types = dmabuf_probe_types(in.a.mem);
    if (!types) {
        p.note = "no upload-class type on A";
        return p;
    }
    if (!b_probe_fits(in, 2 * kPage)) {
        p.note = "skipped: B budget (WDB_TEST_CHAOS_B_MAX_MB)";
        return p;
    }
    p.ran = true;
    p.outcome = Tri::Yes;
    std::string per;
    for (uint32_t ta = 0; ta < 32; ++ta) {
        if (!((types >> ta) & 1u)) continue;
        const GpuCheck g = gpu_check_type(in, ta);
        char n[160];
        snprintf(n, sizeof n, " a%u->b%s:%s(%lluus)", ta, g.tb == kNone ? "-" : std::to_string(g.tb).c_str(), g.step ? g.step : "ok",
                 static_cast<unsigned long long>(g.ns / 1000));
        per += n;
        if (g.step) {
            p.outcome = Tri::No;
            p.vk = g.vk;
        }
        if (g.leaked) break;  // B did not finish a 64 KiB copy in 2 s: no further work for it here
    }
    p.note = std::string("two devices: B's GPU copied its import of A's dma-buf into its own buffer, compared there (the CPU never "
                         "touches the import):") + per;
    if (p.outcome == Tri::Yes) log_dmabuf_cpu_diag(in, static_cast<uint32_t>(__builtin_ctz(types)));
    return p;
}

ProbeResult probe_dmabuf(const ProbeInput& in) {
    ProbeResult p;
    if (!b_probe_fits(in, kPage)) {
        p.note = "skipped: B budget (WDB_TEST_CHAOS_B_MAX_MB)";
        return p;
    }
    if (!in.a.ext_dmabuf || !in.b.ext_dmabuf || !in.a.dt->GetMemoryFdKHR || !in.b.dt->GetMemoryFdPropertiesKHR) {
        p.note = "VK_KHR_external_memory_fd + VK_EXT_external_memory_dma_buf not enabled on A and B";
        return p;
    }
    // Two physical devices: through B's GPU only (ruling 48 a). One physical device: the CPU reads B's mapping, as before.
    if (dmabuf_read_mode(in) == DmabufRead::GpuCopyOnB) return probe_dmabuf_gpu(in);
    const VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    uint32_t ta = pick_type(in.a.mem, ~0u, want);
    if (ta == kNone) {
        p.note = "no host-visible coherent type on A";
        return p;
    }
    p.ran = true;
    p.outcome = Tri::No;
    VkExportMemoryAllocateInfo ei{};
    ei.sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO;
    ei.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    VkMemoryAllocateInfo ai{};
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.pNext = &ei;
    ai.allocationSize = kPage;
    ai.memoryTypeIndex = ta;
    VkDeviceMemory ma = VK_NULL_HANDLE, mb = VK_NULL_HANDLE;
    void *map_a = nullptr, *map_b = nullptr;
    p.vk = in.a.dt->AllocateMemory(in.a.device, &ai, nullptr, &ma);
    if (p.vk != VK_SUCCESS) {
        p.note = "export allocation on A failed";
        return p;
    }
    int fd = -1;
    do {
        p.vk = in.a.dt->MapMemory(in.a.device, ma, 0, kPage, 0, &map_a);
        if (p.vk != VK_SUCCESS) {
            p.note = "map on A failed";
            break;
        }
        for (size_t i = 0; i < kPage; ++i) static_cast<uint8_t*>(map_a)[i] = static_cast<uint8_t>(i * 7 + 1);
        VkMemoryGetFdInfoKHR gi{};
        gi.sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR;
        gi.memory = ma;
        gi.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
        p.vk = in.a.dt->GetMemoryFdKHR(in.a.device, &gi, &fd);
        if (p.vk != VK_SUCCESS) {
            p.note = "vkGetMemoryFdKHR(dma_buf) on A failed";
            break;
        }
        VkMemoryFdPropertiesKHR fp{};
        fp.sType = VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR;
        p.vk = in.b.dt->GetMemoryFdPropertiesKHR(in.b.device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, fd, &fp);
        uint32_t tb = p.vk == VK_SUCCESS ? pick_type(in.b.mem, fp.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) : kNone;
        if (tb == kNone) {
            p.note = "B has no host-visible type for the dma-buf";
            break;
        }
        VkImportMemoryFdInfoKHR ii{};
        ii.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR;
        ii.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
        ii.fd = fd;
        VkMemoryAllocateInfo bi{};
        bi.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        bi.pNext = &ii;
        bi.allocationSize = kPage;
        bi.memoryTypeIndex = tb;
        p.vk = in.b.dt->AllocateMemory(in.b.device, &bi, nullptr, &mb);
        if (p.vk != VK_SUCCESS) {
            p.note = "import on B failed";
            break;
        }
        fd = -1;  // consumed by the import
        p.vk = in.b.dt->MapMemory(in.b.device, mb, 0, kPage, 0, &map_b);
        if (p.vk != VK_SUCCESS || !map_b) {
            p.note = "B could not map its import";
            break;
        }
        if (!pattern_ok(static_cast<const uint8_t*>(map_b))) {
            p.note = "B's mapping does not show A's pattern";
            break;
        }
        p.vk = VK_SUCCESS;
        p.outcome = Tri::Yes;
        p.note = "export on A, import on B, mapped pattern verified";
    } while (false);
    if (fd >= 0) {
        close(fd);
    }
    if (map_b) in.b.dt->UnmapMemory(in.b.device, mb);
    if (mb) in.b.dt->FreeMemory(in.b.device, mb, nullptr);
    if (map_a) in.a.dt->UnmapMemory(in.a.device, ma);
    in.a.dt->FreeMemory(in.a.device, ma, nullptr);
    return p;
}

std::string render_str(const DeviceIdentity* d) {
    if (!d || !d->has_drm || !d->drm_has_render) return "-";
    return std::to_string(d->drm_render_major) + ":" + std::to_string(d->drm_render_minor);
}

}  // namespace

void decide_report(const ProbeInput& in, TopologyReport* r) {
    r->same_physical = in.a_id && in.b_id && same_physical_device(*in.a_id, *in.b_id);
    bool both_render = in.a_id && in.b_id && in.a_id->has_drm && in.b_id->has_drm && in.a_id->drm_has_render && in.b_id->drm_has_render;
    r->same_render_node = both_render && in.a_id->drm_render_major == in.b_id->drm_render_major &&
                          in.a_id->drm_render_minor == in.b_id->drm_render_minor;
    r->drm_heur = drm_heuristic(both_render, r->same_render_node, in.new_render_fds, drm_dedup_driver(in.a_id));
    r->va_heur = r->va.outcome;
    r->caps.bda_replay_b = r->replay.outcome;
    Tri iso = decide_vm_isolated(r->replay.outcome, r->drm_heur, r->va_heur, &r->conflict, &r->basis);
    if (r->replay.by_rule && r->basis == "replay") r->basis = "driver_rule";  // ruling 32: not probed, NVIDIA same-device rule
    if (!r->same_physical) {
        iso = Tri::Yes;  // two physical devices cannot share a VM
        r->basis = "two_devices";
        r->conflict = false;
    }
    r->caps.vm_isolated = iso;
    r->topology = decide_topology(r->same_physical, iso);
    r->caps.b_exec = decide_b_exec(r->topology, in.app_bda, in.force);
    r->lavapipe = in.a_id && in.a_id->has_driver && in.a_id->driver_id == static_cast<uint32_t>(VK_DRIVER_ID_MESA_LLVMPIPE);
    r->nvidia = in.a_id && in.a_id->has_driver && in.a_id->driver_id == static_cast<uint32_t>(VK_DRIVER_ID_NVIDIA_PROPRIETARY);
    r->nvidia_b = in.b_id && in.b_id->has_driver && in.b_id->driver_id == static_cast<uint32_t>(VK_DRIVER_ID_NVIDIA_PROPRIETARY);

    // WP12 override, before the host rung is computed (it depends on b_exec). Invariant 11: this reads evidence only;
    // nothing downstream reads WDB_TEST_ISOLATE.
    finalise_iso(in, r);

    // Chaos exec (H11): a hetero B executes, except for an application that uses buffer device addresses on a pair whose replay
    // probe did not say yes: A's raw addresses would reach B. After finalise_iso; WDB_TEST_B_EXEC=full does not override it.
    r->caps.hetero = in.hetero;
    if (in.hetero && in.app_bda && r->replay.outcome != Tri::Yes) {
        r->force_ignored = in.force == ExecForce::Full;
        r->caps.b_exec = BExec::RecordOnly;
        r->b_exec_reason = "chaos_bda_unreplayed";
    }

    HostRungProbe hp;
    hp.dmabuf = r->dmabuf.outcome;
    hp.hostptr = r->hostptr.outcome;
    hp.lavapipe = r->lavapipe;
    hp.b_record_only = r->caps.b_exec == BExec::RecordOnly;
    hp.force_shadow = in.force_shadow;
    hp.two_devices = !r->same_physical;
    r->caps.host_rung = decide_host_rung(hp);
    r->rung_basis = host_rung_basis(hp);
}

void finalise_iso(const ProbeInput& in, TopologyReport* r) {
    r->iso = in.iso;
    if (r->iso.state == IsoState::Off) return;  // isolation was not requested
    if (r->iso.state == IsoState::TwoCardNoop) return;  // two cards: already isolated, nothing patched

    // The window and the client-id check already set iso.fail (no_slot .. client_id_shared). The proof is a distinct VM
    // (client id, above) plus B replaying A's capture address at the same device address. VA overlap is supporting
    // evidence only: logged (va=), never decisive.
    r->iso.va = r->va.ran ? to_string(r->va.outcome) : "skipped";
    if (r->iso.fail == IsoFail::None && r->replay.outcome != Tri::Yes) {
        r->iso.fail = IsoFail::Replay;
        r->iso.detail = "B did not replay A's capture address at the same address (replay=" +
                        std::string(r->replay.ran ? to_string(r->replay.outcome) : "skipped") + ")";
    }

    if (r->iso.fail == IsoFail::None) {
        // Proven isolated: one card, two VMs (SameIso). B executes unless WDB_TEST_B_EXEC=record_only asked otherwise; the
        // host rung follows b_exec.
        r->topology = Topology::SameIso;
        r->caps.vm_isolated = Tri::Yes;
        r->caps.bda_replay_b = Tri::Yes;
        r->caps.b_exec = in.force == ExecForce::RecordOnly ? BExec::RecordOnly : BExec::Full;
        r->basis = "got_isolate";
        r->conflict = false;
    } else {
        // Any failure => fall back to record_only (the direct_a host rung), per the owner's requirement. The topology
        // itself stays whatever the probes said (SameShared on one shared-VM card).
        r->caps.b_exec = BExec::RecordOnly;
    }
}

void log_isolate(const IsoEvidence& ev) {
    if (ev.state == IsoState::Off) return;
    const char* result = ev.state == IsoState::TwoCardNoop ? "noop" : (ev.fail == IsoFail::None ? "ok" : "fallback");
    const char* reason = ev.state == IsoState::TwoCardNoop ? "two_card" : to_string(ev.fail);
    if (ev.fail == IsoFail::None && ev.state != IsoState::TwoCardNoop) {
        WDB_LOG_INFO(
            "MIRROR_ISOLATE mode=got result=%s reason=%s slots=%d relocs=%s calls=%d init2_fail=%d restored=%d client=%s "
            "client_how=%s b_client_id=%s b_fd=%d others=%d va=%s libdrm=%s symver=%s",
            result, reason, ev.slots, ev.relocs.empty() ? "-" : ev.relocs.c_str(), ev.calls, ev.init2_failures,
            ev.restored ? 1 : 0, to_string(ev.client), ev.client_how.c_str(), ev.b_client_id.c_str(), ev.b_fd,
            ev.other_drm_fds, ev.va.c_str(), ev.libdrm_path.c_str(), ev.sym_version.c_str());
    } else {
        // result=fallback / noop: an ERROR for fallback (the owner's requirement), INFO for the two-card no-op.
        auto log = [&](const char* line) {
            if (ev.state == IsoState::TwoCardNoop) WDB_LOG_INFO("%s", line);
            else WDB_LOG_ERROR("%s", line);
        };
        char buf[512];
        snprintf(buf, sizeof buf,
                 "MIRROR_ISOLATE mode=got result=%s reason=%s slots=%d relocs=%s calls=%d init2_fail=%d restored=%d "
                 "client=%s client_how=%s va=%s libdrm=%s symver=%s detail=\"%s\"",
                 result, reason, ev.slots, ev.relocs.empty() ? "-" : ev.relocs.c_str(), ev.calls, ev.init2_failures,
                 ev.restored ? 1 : 0, to_string(ev.client), ev.client_how.c_str(), ev.va.c_str(), ev.libdrm_path.c_str(),
                 ev.sym_version.c_str(), ev.detail.c_str());
        log(buf);
    }
}

void log_topology(const ProbeInput& in, const TopologyReport& r) {
    auto pr = [](const ProbeResult& p) {
        if (p.by_rule) return std::string(to_string(p.outcome)) + "/not_probed";
        return std::string(p.ran ? to_string(p.outcome) : "skipped") + "/" + vkr(p.vk);
    };
    WDB_LOG_INFO("MIRROR_ICD_DIAG probe name=bda_replay result=%s vk=%d note=\"%s\"", pr(r.replay).c_str(), static_cast<int>(r.replay.vk), r.replay.note.c_str());
    WDB_LOG_INFO("MIRROR_ICD_DIAG probe name=va_overlap result=%s vk=%d note=\"%s\"", pr(r.va).c_str(), static_cast<int>(r.va.vk), r.va.note.c_str());
    WDB_LOG_INFO("MIRROR_ICD_DIAG probe name=hostptr result=%s vk=%d note=\"%s\"", pr(r.hostptr).c_str(), static_cast<int>(r.hostptr.vk), r.hostptr.note.c_str());
    WDB_LOG_INFO("MIRROR_ICD_DIAG probe name=dmabuf result=%s vk=%d note=\"%s\"", pr(r.dmabuf).c_str(), static_cast<int>(r.dmabuf.vk), r.dmabuf.note.c_str());
    // libdrm_dedup=bypassed only when the GOT patch actually isolated B; otherwise the dedup is assumed to apply.
    const bool iso_ok = r.iso.state == IsoState::Ran && r.iso.fail == IsoFail::None;
    WDB_LOG_INFO(
        "MIRROR_TOPOLOGY topology=%s same_physical=%d bda_replay_b=%s vm_isolated=%s vm_basis=%s conflict=%d replay=%s va_overlap=%s "
        "drm_heur=%s new_render_fds=%d a_render=%s b_render=%s same_render_node=%d libdrm_dedup=%s libdrm=%s symver=%s app_bda=%d b_exec=%s "
        "b_exec_forced=%s host_rung=%s hostptr=%s dmabuf=%s lavapipe=%d isolate=%s hetero=%d%s pair_driver=%s b_icd=%s",
        to_string(r.topology), r.same_physical ? 1 : 0, to_string(r.caps.bda_replay_b), to_string(r.caps.vm_isolated), r.basis.c_str(),
        r.conflict ? 1 : 0, pr(r.replay).c_str(), pr(r.va).c_str(), to_string(r.drm_heur), in.new_render_fds, render_str(in.a_id).c_str(),
        render_str(in.b_id).c_str(), r.same_render_node ? 1 : 0, iso_ok ? "bypassed" : "assumed", r.iso.libdrm_path.c_str(),
        r.iso.sym_version.c_str(), in.app_bda ? 1 : 0, to_string(r.caps.b_exec), r.force_ignored ? "ignored" : to_string(in.force),
        to_string(r.caps.host_rung), pr(r.hostptr).c_str(), pr(r.dmabuf).c_str(), r.lavapipe ? 1 : 0, to_string(r.iso.state), r.caps.hetero ? 1 : 0,
        r.b_exec_reason ? (std::string(" b_exec_reason=") + r.b_exec_reason).c_str() : "", in.hetero ? (in.same_driver ? "same" : "cross") : "-",
        in.hetero ? (in.b_icd_other ? "other" : "same") : "-");
    log_isolate(r.iso);
}

const char* host_probe_skip(const ProbeInput& in) {
    if (in.no_probe) return "skipped: WDB_TEST_MEM=no_probe";
    return nullptr;
}

const char* hetero_dmabuf_skip(const ProbeInput& in) {
    if (in.hetero && !in.same_driver) return "skipped: cross-driver dma-buf CPU map (SIGBUS)";
    return nullptr;
}

DmabufRead dmabuf_read_mode(const ProbeInput& in) {
    return in.a_id && in.b_id && same_physical_device(*in.a_id, *in.b_id) ? DmabufRead::InProcess : DmabufRead::GpuCopyOnB;
}

uint32_t dmabuf_probe_types(const VkPhysicalDeviceMemoryProperties& a) {
    uint32_t mask = 0;
    VkMemoryPropertyFlags seen[VK_MAX_MEMORY_TYPES];
    uint32_t nseen = 0;
    for (uint32_t i = 0; i < a.memoryTypeCount && i < 32; ++i) {
        const VkMemoryPropertyFlags f = a.memoryTypes[i].propertyFlags;
        if (!(f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) || (f & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) || (f & kRefuseFlags)) continue;
        if (std::find(seen, seen + nseen, f) != seen + nseen) continue;
        seen[nseen++] = f;
        mask |= 1u << i;
    }
    return mask;
}

ChildRead child_read_pattern(const volatile uint8_t* p, size_t n, unsigned timeout_ms) {
    ChildRead out;
    // A raw clone with exit signal 0: no pthread_atfork handlers run (the application's or Wine's), no SIGCHLD reaches the
    // application, and its wait(-1) / waitpid(-1) do not reap the child (only __WALL / __WCLONE see it). Flags 0 and null
    // stack / tid / tls arguments mean the same on x86_64 and aarch64.
    const long pid = syscall(SYS_clone, 0L, 0L, 0L, 0L, 0L);
    if (pid < 0) {
        out.err = errno;
        return out;
    }
    if (pid == 0) {
        // The child: only system calls and a plain loop (it shares nothing with the parent's threads, whose locks may be held).
        prctl(PR_SET_DUMPABLE, 0, 0, 0, 0);  // the expected fault leaves no core file
        const struct rlimit no_core{0, 0};
        setrlimit(RLIMIT_CORE, &no_core);
        struct sigaction dfl{};
        dfl.sa_handler = SIG_DFL;
        sigemptyset(&dfl.sa_mask);
        sigaction(SIGBUS, &dfl, nullptr);  // the application's (Wine's) handlers must not run on the fault
        sigaction(SIGSEGV, &dfl, nullptr);
        sigset_t m;
        sigfillset(&m);
        sigdelset(&m, SIGBUS);
        sigdelset(&m, SIGSEGV);
        sigprocmask(SIG_SETMASK, &m, nullptr);
        long bad = 0;
        for (size_t i = 0; i < n && !bad; ++i)
            if (p[i] != static_cast<uint8_t>(i * 7 + 1)) bad = 1;
        syscall(SYS_exit_group, bad);
        __builtin_unreachable();
    }
    int st = 0;
    unsigned waited_ms = 0;
    for (;;) {
        const pid_t w = waitpid(static_cast<pid_t>(pid), &st, WNOHANG | __WALL);
        if (w == static_cast<pid_t>(pid)) break;
        if (w < 0 && errno != EINTR) {
            out.err = errno;  // reaped by someone else: unknown, treated as not proven
            return out;
        }
        if (waited_ms >= timeout_ms) {
            kill(static_cast<pid_t>(pid), SIGKILL);
            while (waitpid(static_cast<pid_t>(pid), &st, __WALL) < 0 && errno == EINTR) {
            }
            out.kind = ChildRead::Kind::Timeout;
            return out;
        }
        const struct timespec ms{0, 1000000};
        nanosleep(&ms, nullptr);
        ++waited_ms;
    }
    if (WIFEXITED(st)) {
        out.kind = WEXITSTATUS(st) == 0 ? ChildRead::Kind::Ok : ChildRead::Kind::Mismatch;
    } else if (WIFSIGNALED(st)) {
        out.kind = ChildRead::Kind::Signal;
        out.sig = WTERMSIG(st);
    }
    return out;
}

std::string describe(const ChildRead& c) {
    switch (c.kind) {
        case ChildRead::Kind::Ok: return "ok";
        case ChildRead::Kind::Mismatch: return "mismatch";
        case ChildRead::Kind::Timeout: return "timeout";
        case ChildRead::Kind::Signal:
            return c.sig == SIGBUS ? "SIGBUS" : c.sig == SIGSEGV ? "SIGSEGV" : c.sig == SIGKILL ? "SIGKILL" : "signal " + std::to_string(c.sig);
        case ChildRead::Kind::NoChild: break;
    }
    return "no_child(" + std::to_string(c.err) + ")";
}

TopologyReport probe_topology(const ProbeInput& in) {
    TopologyReport r;
    if (in.hetero) {
        // Chaos exec: two physical devices are separate VMs by definition (va skipped); the replay probe runs only for a pair that
        // may replay (same driver, both report capture/replay: H11), with B's own memory type (H5). The host probes run as on any
        // pair (each side's own table: H7), except the dmabuf probe on a cross-driver pair (3.7 item 6).
        r.va.note = "skipped: two cards";
        if (in.replay_allowed) r.replay = probe_replay(in);
        else if (in.xreplay) r.replay = probe_replay_x(in);  // ruling 42: WDB_TEST_XREPLAY=probe, B = RADV
        else r.replay.note = "skipped: hetero B, replay not allowed (H11)";
        if (!in.replay_allowed && !in.xreplay && in.xreplay_skip)  // the knob was set and a condition of ruling 42 failed
            WDB_LOG_INFO("MIRROR_ICD_DIAG probe name=bda_replay_x result=skipped vk=- a_addr=0x0 b_addr=0x0 b_plain_addr=0x0 a_driver=%u:%s "
                         "b_driver=%u:%s note=\"%s\"",
                         in.a_id ? in.a_id->driver_id : 0u, in.a_id && in.a_id->has_driver ? in.a_id->driver_name.c_str() : "-",
                         in.b_id ? in.b_id->driver_id : 0u, in.b_id && in.b_id->has_driver ? in.b_id->driver_name.c_str() : "-",
                         in.xreplay_skip);
        if (const char* why = host_probe_skip(in)) {
            r.hostptr.note = why;
            r.dmabuf.note = why;
        } else {
            r.hostptr = probe_hostptr(in);
            if (const char* d = hetero_dmabuf_skip(in)) r.dmabuf.note = d;
            else r.dmabuf = probe_dmabuf(in);
        }
    } else {
        const bool same = in.a_id && in.b_id && same_physical_device(*in.a_id, *in.b_id);
        const bool nv = in.a_id && in.a_id->has_driver && in.a_id->driver_id == static_cast<uint32_t>(VK_DRIVER_ID_NVIDIA_PROPRIETARY);
        switch (plan_replay_probe(same, nv, in.replay_knob)) {
            case ReplayProbePlan::Run:
                r.replay = probe_replay_cached(in);
                if (in.replay_knob == ReplayProbeKnob::Force) r.replay.note = "WDB_TEST_REPLAY_PROBE=force: " + r.replay.note;
                break;
            case ReplayProbePlan::DriverRuleShared:
                // Ruling 32: A's capture address is occupied in the VA space B allocates from; asking for it crashes the driver
                // under Wine. Not probed: shared by driver rule.
                r.replay.outcome = Tri::No;
                r.replay.by_rule = true;
                r.replay.note = "not probed: NVIDIA proprietary driver, one physical device => one shared VA space (driver rule, ruling 32)";
                break;
            case ReplayProbePlan::Skip:
                r.replay.note = "skipped: WDB_TEST_REPLAY_PROBE=skip";
                break;
        }
        r.va = probe_va(in);
        if (const char* why = host_probe_skip(in)) {
            r.hostptr.note = why;  // ran=false, outcome Unknown: logged as skipped
            r.dmabuf.note = why;
        } else {
            r.hostptr = probe_hostptr(in);
            r.dmabuf = probe_dmabuf(in);
        }
    }
    decide_report(in, &r);
    log_topology(in, r);
    return r;
}

}  // namespace wdb::mirror
