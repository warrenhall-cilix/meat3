// Ruling 32 (DECISIONS addendum 3): nothing that asks a driver to place something at an address captured on A reaches B
// when A and B share one GPU address space. Pure decisions and chain edits, unit-tested (tests/unit/test_topology.cpp).
#pragma once

#include <vulkan/vulkan.h>

#include <cstdint>
#include <cstring>

#include "generated/feature_names.h"
#include "layer/mirror/topology.h"

namespace wdb::mirror {

// A capture/replay feature: every VkBool32 member of a feature struct (generated from vk.xml) whose name contains
// "CaptureReplay" (bufferDeviceAddressCaptureReplay, accelerationStructureCaptureReplay, descriptorBufferCaptureReplay,
// rayTracingPipelineShaderGroupHandleCaptureReplay[Mixed], micromapCaptureReplay, ...).
inline bool is_capture_replay_feature(const char* member) { return member && std::strstr(member, "CaptureReplay") != nullptr; }

// Clears every capture/replay feature of one chain node in place when the node is a feature struct the generated table
// knows (VkPhysicalDeviceFeatures2's own block has none). Returns how many were VK_TRUE.
inline uint32_t clear_capture_replay_features(VkBaseOutStructure* node) {
    if (!node) return 0;
    const gen::FeatureStructInfo* info = gen::find_feature_struct(node->sType);
    if (!info) return 0;
    uint32_t n = 0;
    for (uint32_t i = 0; i < info->member_count; ++i) {
        if (!is_capture_replay_feature(info->members[i].name)) continue;
        auto* v = reinterpret_cast<VkBool32*>(reinterpret_cast<uint8_t*>(node) + info->members[i].offset);
        if (*v) ++n;
        *v = VK_FALSE;
    }
    return n;
}

// The device-creation plan. `layer_replay`: the layer may enable bufferDeviceAddressCaptureReplay itself (for its own
// address pairing of A and B). `b_capture_off`: the application's capture/replay features are cleared in B's chain, and
// every capture address of the application is stripped from what B receives, for the life of the device. Decided where the
// verdict "one shared address space" is known before B exists: the NVIDIA proprietary driver rule. WDB_TEST_REPLAY_PROBE
// changes only whether the probe runs: skip keeps the rule's consequences (32 d); force runs the probe for an experiment
// and lets the layer enable capture/replay, but the application's addresses still never reach B on a driver-rule pair.
struct CaptureReplayPlan {
    bool layer_replay = true;
    bool b_capture_off = false;
};
inline CaptureReplayPlan plan_capture_replay(bool same_physical, bool a_nvidia_proprietary, ReplayProbeKnob knob) {
    const bool rule = same_physical && a_nvidia_proprietary;
    CaptureReplayPlan p;
    p.b_capture_off = rule;
    p.layer_replay = !rule || knob == ReplayProbeKnob::Force;
    return p;
}

// Per object (allocation, buffer): the application's capture address (and the capture-replay flag) is stripped from what B
// receives unless the pair was shown to have separate address spaces (a probe said isolated) and the device plan allows it.
inline bool strip_app_capture_for_b(bool b_capture_off, Tri vm_isolated) { return b_capture_off || vm_isolated != Tri::Yes; }

// What B is asked for an object whose create info carries an application capture address (32 b, c).
enum class BCaptureAction {
    Forward,  // separate address spaces: B gets the create info unchanged
    Strip,    // B gets a copy without the address and without the capture-replay flag
    SkipB,    // the copy could not be made (a node of unknown size): B is not asked; the object is A-only (unpaired)
};
inline BCaptureAction b_capture_action(bool has_app_capture, bool strip, bool copy_ok) {
    if (!has_app_capture || !strip) return BCaptureAction::Forward;
    return copy_ok ? BCaptureAction::Strip : BCaptureAction::SkipB;
}

// 32 e: the layer's own replayed allocation on B failed (with_addr) and was retried without the address (retry). On NVIDIA
// an occupied range and a full heap give the same OUT_OF_DEVICE_MEMORY; the retry tells them apart.
enum class ReplayVerdict {
    Paired,          // with_addr succeeded
    AddressRefused,  // the address was the problem: B's allocation is the retry, not address-paired (b_exec=record_only)
    OutOfMemory,     // the retry failed too: a genuine out-of-memory on B, reported as such (B stays as it was)
    Failed,          // another error, not related to the address
};
inline ReplayVerdict judge_replay(VkResult with_addr, VkResult retry, bool nvidia_proprietary) {
    if (with_addr >= 0) return ReplayVerdict::Paired;
    if (!replay_refused(with_addr, nvidia_proprietary)) return ReplayVerdict::Failed;
    if (retry >= 0) return ReplayVerdict::AddressRefused;
    if (retry == VK_ERROR_OUT_OF_DEVICE_MEMORY || retry == VK_ERROR_OUT_OF_HOST_MEMORY) return ReplayVerdict::OutOfMemory;
    return with_addr == VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS ? ReplayVerdict::AddressRefused : ReplayVerdict::Failed;
}

// alloc_paired (memory.cpp): does this allocation get A's address on B? Only with the layer's capture/replay enabled on both
// devices (bda_replay), B in use, separate address spaces (vm_isolated), DEVICE_ADDRESS in the allocation's flags, and no
// application capture address of its own (the application replays itself: ruling 32 decides what B gets then).
inline bool replay_wanted(bool bda_replay, bool b_usable, Tri vm_isolated, bool device_address, bool app_capture_address) {
    return bda_replay && b_usable && vm_isolated == Tri::Yes && device_address && !app_capture_address;
}

// Which MIRROR_STATS counter one paired allocation adds to (bda_replay_paired / _refused / _oom). `addr`: A's opaque capture
// address (0: nothing to replay); `with_addr`: B's allocation at it; `retried`: B refused it and was asked again without the
// address, `v` the verdict of that (judge_replay).
enum class ReplayTally { None, Paired, Refused, OutOfMemory };
inline ReplayTally tally_replay(bool replay, uint64_t addr, VkResult with_addr, bool retried, ReplayVerdict v) {
    if (!replay || !addr) return ReplayTally::None;
    if (with_addr >= 0) return ReplayTally::Paired;
    if (!retried) return ReplayTally::None;  // an error that is not a refusal: B's allocation failed, reported as such
    if (v == ReplayVerdict::AddressRefused) return ReplayTally::Refused;
    if (v == ReplayVerdict::OutOfMemory) return ReplayTally::OutOfMemory;
    return ReplayTally::None;
}

}  // namespace wdb::mirror
