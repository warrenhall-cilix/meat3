// AFR Stage 2b P6, the dependency audit's runtime decisions (afr_audit.cpp): which images get audit channels, which
// present runs which phase, the memory cap, and the knobs' parsing. Pure: no Vulkan calls, no layer state; unit-tested in
// tests/unit/test_afr_audit_logic.cpp. The comparison, classification, suggestion and line texts are afr_dep_audit.h's.
// Design: docs/stage2b/P6-depsync-audit.md section 9 (P6.12-P6.14), as built: docs/AFR.md section 18.
#pragma once

#include <vulkan/vulkan.h>

#include <cstdint>
#include <cstdlib>
#include <string>

#include "layer/mirror/afr_dep_audit.h"

namespace wdb::mirror::afr::audit {

// P6.3: a candidate is a render target, a depth/stencil target or a storage image. Transfer-destination-only images are
// uploads that run on both devices and are never candidates.
constexpr VkImageUsageFlags kCandidateUsage =
    VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_STORAGE_BIT;
inline bool is_candidate(VkImageUsageFlags usage, uint32_t samples) { return (usage & kCandidateUsage) && samples <= 1; }

// P6.14: scope `written` audits every candidate; scope `profile` only images a profile rule (line > 0) matched.
inline bool wants_image(VkImageUsageFlags usage, uint32_t samples, bool scope_profile, uint32_t matched_line) {
    if (!is_candidate(usage, samples)) return false;
    return !scope_profile || matched_line > 0;
}

// The cap (WDB_AFR_AUDIT_MAX_MB): audit-only channels are admitted while their slot bytes fit. Transfer images already own
// channels and cost the audit nothing extra.
inline bool admit(uint64_t used_bytes, uint64_t bytes, uint32_t max_mb) {
    const uint64_t cap = uint64_t{max_mb} << 20;
    return bytes <= cap && used_bytes <= cap - bytes;
}

// Which phase a present runs. The audit frame f (end_present of f-1 chose it: `audit_now`) is executed on both devices; its
// present reads back the post phase. The present of f-1 reads back the pre phase: the state frame f starts from, after the
// dependency transfer of that present (the spec's pre phase at frame f's first submit, moved to the end of f-1).
enum class Phase : uint8_t { None, Pre, Post };
inline const char* to_string(Phase p) {
    static const char* const s[] = {"none", "pre", "post"};
    return s[static_cast<int>(p)];
}
inline Phase phase_for(bool afr_on, bool audit_now, uint64_t frame, uint32_t every) {
    if (!every) return Phase::None;
    if (audit_now) return Phase::Post;
    if (afr_on && dep::is_audit_frame(frame + 1, every)) return Phase::Pre;
    return Phase::None;
}

// end_present: is the next frame an audit frame (both devices execute it, A presents it)?
inline bool next_is_audit(bool afr_on, bool has_state, uint64_t frame, uint32_t every) {
    return afr_on && has_state && dep::is_audit_frame(frame + 1, every);
}

// The level of an AFR_AUDIT_RES line: a finding that needs a profile change is a WARN, a broken claim an ERROR.
enum class Level : uint8_t { Debug, Info, Warn, Error };
inline Level res_level(dep::AuditClass c) {
    switch (c) {
        case dep::AuditClass::Ok:
        case dep::AuditClass::OwnHistory: return Level::Debug;  // ruling 66: expected (AFR_AUDIT own_history= counts it)
        case dep::AuditClass::ClaimBroken: return Level::Error;
        case dep::AuditClass::StalePropagated:
        case dep::AuditClass::Diverged: return Level::Warn;
        default: return Level::Info;
    }
}

// Knob values: an unsigned decimal, else the default (the caller warns).
inline bool parse_u32(const std::string& s, uint32_t* out) {
    if (s.empty() || s.size() > 10) return false;
    uint64_t v = 0;
    for (char c : s) {
        if (c < '0' || c > '9') return false;
        v = v * 10 + static_cast<uint64_t>(c - '0');
    }
    if (v > 0xffffffffull) return false;
    *out = static_cast<uint32_t>(v);
    return true;
}

}  // namespace wdb::mirror::afr::audit
