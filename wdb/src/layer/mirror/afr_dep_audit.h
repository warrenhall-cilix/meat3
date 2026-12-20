// AFR Stage 2b (P6), pure logic of the audit (WDB_AFR_AUDIT): which images an audit frame reads back within the byte
// budget, the texel comparison with its tolerances, the classification of each image and of the frame, the per-image
// aggregate and the profile suggestion, and the exact text of the audit's result lines. No Vulkan calls and no layer
// state; unit-tested in tests/unit/test_afr_dep_audit.cpp.
// Design: docs/stage2b/P6-depsync-audit.md section 9, DECISIONS.md 17, critique items 7, 8 and 12.
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

#include "layer/mirror/afr_dep_logic.h"

namespace wdb::mirror::afr::dep {

// ---- comparison formats (spec 9.4) ----------------------------------------------------------------------------
struct CmpFormat {
    // Bytes: per byte. U8 / I8: 8-bit components (unsigned / signed steps). F16 / F32: ULP distance per component,
    // sign-aware. Packed: the whole texel as one little-endian integer under `mask` (D16, D24: the top byte of a D24
    // depth texel in a buffer copy is undefined and masked off).
    enum Kind : uint8_t { Bytes, U8, I8, F16, F32, Packed } kind = Bytes;
    uint32_t texel_bytes = 1;
    uint32_t mask = 0xffffffffu;
};
inline const char* to_string(CmpFormat::Kind k) {
    static const char* const s[] = {"bytes", "u8", "i8", "f16", "f32", "packed"};
    return s[k];
}
inline CmpFormat cmp_format(VkFormat f, VkImageAspectFlags aspect) {
    CmpFormat c;
    if (aspect == VK_IMAGE_ASPECT_STENCIL_BIT) {
        c.kind = CmpFormat::U8;
        c.texel_bytes = 1;
        return c;
    }
    if (aspect == VK_IMAGE_ASPECT_DEPTH_BIT) {
        const uint32_t bits = vkuFormatDepthSize(f);
        if (vkuFormatDepthNumericalType(f) == VKU_FORMAT_NUMERICAL_TYPE_SFLOAT) {
            c.kind = CmpFormat::F32;
            c.texel_bytes = 4;
        } else {
            c.kind = CmpFormat::Packed;
            c.texel_bytes = bits <= 16 ? 2 : 4;
            c.mask = bits >= 32 ? 0xffffffffu : (1u << bits) - 1u;
        }
        return c;
    }
    c.texel_bytes = std::max(1u, vkuFormatTexelBlockSize(f));
    if (vkuFormatIsCompressed(f) || vkuFormatIsPacked(f) || vkuFormatIsMultiplane(f)) return c;
    if (vkuFormatIs8bit(f)) {
        if (vkuFormatIsSNORM(f) || vkuFormatIsSINT(f)) c.kind = CmpFormat::I8;
        else if (vkuFormatIsUNORM(f) || vkuFormatIsUINT(f) || vkuFormatIsSRGB(f)) c.kind = CmpFormat::U8;
    } else if (vkuFormatIsSFLOAT(f) && vkuFormatIs16bit(f)) {
        c.kind = CmpFormat::F16;
    } else if (vkuFormatIsSFLOAT(f) && vkuFormatIs32bit(f)) {
        c.kind = CmpFormat::F32;
    }
    return c;
}

struct CmpResult {
    uint64_t texels = 0, diff_texels = 0, max_delta = 0;
    uint64_t first_diff = UINT64_MAX;  // byte offset of the first texel beyond the tolerance
    void add(const CmpResult& o, uint64_t base) {
        if (o.diff_texels && first_diff == UINT64_MAX) first_diff = base + o.first_diff;
        texels += o.texels;
        diff_texels += o.diff_texels;
        max_delta = std::max(max_delta, o.max_delta);
    }
};

namespace detail {
// Float bits mapped to a line on which adjacent floats are 1 apart and the order is the numeric order (negative values
// mirrored below zero). +0 and -0 both map to 0; NaN payloads keep their distance from each other.
inline int64_t float_key(uint32_t bits, uint32_t sign_bit) {
    const int64_t mag = static_cast<int64_t>(bits & (sign_bit - 1));
    return (bits & sign_bit) ? -mag : mag;
}
inline uint64_t key_dist(int64_t a, int64_t b) { return a > b ? static_cast<uint64_t>(a - b) : static_cast<uint64_t>(b - a); }
inline uint32_t load_le(const uint8_t* p, uint32_t n) {
    uint32_t v = 0;
    for (uint32_t i = 0; i < n; ++i) v |= uint32_t{p[i]} << (8 * i);
    return v;
}
}  // namespace detail

// Compares two readbacks texel by texel. A texel whose every component differs by at most delta_tol counts as equal.
// A component whose bytes differ is at least 1 apart, so delta 0 is bit-exact (+0 against -0 included). Trailing bytes
// that do not fill a texel are compared per byte as one more texel.
inline CmpResult compare(const uint8_t* a, const uint8_t* b, uint64_t bytes, CmpFormat f, uint64_t delta_tol) {
    CmpResult r;
    const uint64_t tb = std::max(1u, f.texel_bytes);
    const uint64_t n = bytes / tb;
    r.texels = n + (bytes % tb ? 1 : 0);
    for (uint64_t t = 0; t < r.texels; ++t) {
        const uint64_t o = t * tb;
        const uint64_t len = std::min<uint64_t>(tb, bytes - o);
        if (f.kind != CmpFormat::Packed && std::memcmp(a + o, b + o, static_cast<size_t>(len)) == 0) continue;
        uint64_t worst = 0;
        if (t >= n) {  // the partial tail: per byte
            for (uint64_t i = 0; i < len; ++i) worst = std::max<uint64_t>(worst, a[o + i] > b[o + i] ? a[o + i] - b[o + i] : b[o + i] - a[o + i]);
        } else {
            switch (f.kind) {
                case CmpFormat::U8:
                case CmpFormat::Bytes:
                    for (uint64_t i = 0; i < len; ++i) worst = std::max<uint64_t>(worst, a[o + i] > b[o + i] ? a[o + i] - b[o + i] : b[o + i] - a[o + i]);
                    break;
                case CmpFormat::I8:
                    for (uint64_t i = 0; i < len; ++i) {
                        const int va = static_cast<int8_t>(a[o + i]), vb = static_cast<int8_t>(b[o + i]);
                        worst = std::max<uint64_t>(worst, static_cast<uint64_t>(va > vb ? va - vb : vb - va));
                    }
                    break;
                case CmpFormat::F16:
                    for (uint64_t i = 0; i + 2 <= len; i += 2) {
                        const uint32_t x = detail::load_le(a + o + i, 2), y = detail::load_le(b + o + i, 2);
                        if (x != y) worst = std::max<uint64_t>(worst, std::max<uint64_t>(1, detail::key_dist(detail::float_key(x, 0x8000u), detail::float_key(y, 0x8000u))));
                    }
                    break;
                case CmpFormat::F32:
                    for (uint64_t i = 0; i + 4 <= len; i += 4) {
                        const uint32_t x = detail::load_le(a + o + i, 4), y = detail::load_le(b + o + i, 4);
                        if (x != y) worst = std::max<uint64_t>(worst, std::max<uint64_t>(1, detail::key_dist(detail::float_key(x, 0x80000000u), detail::float_key(y, 0x80000000u))));
                    }
                    break;
                case CmpFormat::Packed: {
                    const uint32_t x = detail::load_le(a + o, static_cast<uint32_t>(len)) & f.mask, y = detail::load_le(b + o, static_cast<uint32_t>(len)) & f.mask;
                    worst = x > y ? x - y : y - x;
                    break;
                }
            }
        }
        r.max_delta = std::max(r.max_delta, worst);
        if (worst > delta_tol) {
            if (!r.diff_texels) r.first_diff = o;
            ++r.diff_texels;
        }
    }
    return r;
}
// Compares a whole copy plan's readback (every aspect region with its own format). first_diff is a byte offset into the
// plan's buffer (locate() turns it into mip / layer / x,y,z).
inline CmpResult compare_plan(const uint8_t* a, const uint8_t* b, const CopyPlan& p, const ImageDesc& d, uint64_t delta_tol) {
    CmpResult r;
    const auto f = static_cast<VkFormat>(d.format);
    for (size_t i = 0; i < p.regions.size(); ++i) {
        const uint64_t start = p.regions[i].bufferOffset;
        const uint64_t end = i + 1 < p.regions.size() ? p.regions[i + 1].bufferOffset : p.bytes;
        // Region bytes exclude the alignment padding before the next region: recompute from the extent.
        const VkBufferImageCopy& rg = p.regions[i];
        const VkImageAspectFlags asp = rg.imageSubresource.aspectMask;
        const bool color = asp == VK_IMAGE_ASPECT_COLOR_BIT;
        const VkExtent3D blk = vkuFormatTexelBlockExtent(f);
        const uint64_t bw = color ? std::max(1u, blk.width) : 1u, bh = color ? std::max(1u, blk.height) : 1u, bd = color ? std::max(1u, blk.depth) : 1u;
        const uint64_t len = (rg.imageExtent.width + bw - 1) / bw * ((rg.imageExtent.height + bh - 1) / bh) * ((rg.imageExtent.depth + bd - 1) / bd) *
                             aspect_block_bytes(f, asp) * rg.imageSubresource.layerCount;
        r.add(compare(a + start, b + start, std::min(len, end - start), cmp_format(f, asp), delta_tol), start);
    }
    return r;
}
inline bool within_tolerance(const CmpResult& r, uint32_t ppm) {
    if (!r.diff_texels) return true;
    return r.diff_texels <= r.texels && r.diff_texels * 1000000ull <= uint64_t{ppm} * r.texels;
}

// ---- classification (spec 9.4 table) -----------------------------------------------------------------------------
enum class Eq : uint8_t { Skip, Equal, Within, Differ };
inline const char* to_string(Eq e) {
    static const char* const s[] = {"skip", "eq", "within", "differ"};
    return s[static_cast<int>(e)];
}
inline Eq eq_of(const CmpResult& r, uint32_t ppm) {
    if (!r.diff_texels) return Eq::Equal;
    return within_tolerance(r, ppm) ? Eq::Within : Eq::Differ;
}
// OwnHistory (ruling 66): an image each device keeps its own copy of (WDB_AFR_HISTORY=own, policy=own): a difference is expected;
// never a mismatch, never a reason to promote (own_history()).
enum class AuditClass : uint8_t { Ok, StaleHarmless, StalePropagated, Diverged, ClaimBroken, Tolerated, Skipped, OwnHistory };
inline const char* to_string(AuditClass c) {
    static const char* const s[] = {"ok", "stale_harmless", "stale_propagated", "diverged", "claim_broken", "tolerated", "skipped", "own_history"};
    return s[static_cast<int>(c)];
}
inline bool same(Eq e) { return e == Eq::Equal || e == Eq::Within; }
// The raw class, then the policy overlay: tolerate turns every finding into tolerated; discard accepts stale_harmless
// (a discard is right exactly when the stale content never mattered) and keeps stale_propagated (a wrong discard).
// pre Skip (no readback at frame start): judged on post alone. post Skip: nothing to judge, except that a broken claim
// is still a broken claim.
inline AuditClass classify(Policy p, Eq pre, Eq post, bool claimed_both) {
    AuditClass c;
    if (post == Eq::Skip) {
        c = (pre == Eq::Differ && claimed_both) ? AuditClass::ClaimBroken : AuditClass::Skipped;
    } else if (pre == Eq::Skip) {
        c = same(post) ? AuditClass::Ok : AuditClass::Diverged;
    } else if (same(pre)) {
        c = same(post) ? AuditClass::Ok : AuditClass::Diverged;
    } else if (claimed_both) {
        c = AuditClass::ClaimBroken;
    } else {
        c = same(post) ? AuditClass::StaleHarmless : AuditClass::StalePropagated;
    }
    if (p == Policy::Tolerate && c != AuditClass::Ok && c != AuditClass::Skipped) return AuditClass::Tolerated;
    if (p == Policy::Discard && c == AuditClass::StaleHarmless) return AuditClass::Ok;
    return c;
}
inline bool is_mismatch(AuditClass c) {
    return c == AuditClass::ClaimBroken || c == AuditClass::StalePropagated || c == AuditClass::Diverged;
}
// Ruling 66: the class of an image kept own. Equal stays ok (and skipped stays skipped); any finding is own_history.
inline AuditClass own_history(AuditClass c) { return c == AuditClass::Ok || c == AuditClass::Skipped ? c : AuditClass::OwnHistory; }

enum class FrameResult : uint8_t { Ok, Mismatch, Tolerated, Incomplete };
inline const char* to_string(FrameResult r) {
    static const char* const s[] = {"ok", "mismatch", "tolerated", "incomplete"};
    return s[static_cast<int>(r)];
}
// backbuffer: Skip when it was not read back. Within counts as equal (the ppm tolerance said so).
inline FrameResult frame_result(const AuditClass* cls, size_t n, Eq backbuffer, bool incomplete) {
    if (incomplete) return FrameResult::Incomplete;
    bool tolerated = false;
    for (size_t i = 0; i < n; ++i) {
        if (is_mismatch(cls[i])) return FrameResult::Mismatch;
        tolerated |= cls[i] == AuditClass::Tolerated;
    }
    if (backbuffer == Eq::Differ) return FrameResult::Mismatch;
    return tolerated ? FrameResult::Tolerated : FrameResult::Ok;
}

struct AuditAgg {
    uint32_t audits = 0, ok = 0, stale_harmless = 0, stale_propagated = 0, diverged = 0, claim_broken = 0, tolerated = 0, skipped = 0;
    uint32_t own_history = 0;  // ruling 66
    uint32_t skipped_cap = 0;  // critique 7: audits that left this image out for the byte budget
    void add(AuditClass c) {
        ++audits;
        switch (c) {
            case AuditClass::Ok: ++ok; break;
            case AuditClass::StaleHarmless: ++stale_harmless; break;
            case AuditClass::StalePropagated: ++stale_propagated; break;
            case AuditClass::Diverged: ++diverged; break;
            case AuditClass::ClaimBroken: ++claim_broken; break;
            case AuditClass::Tolerated: ++tolerated; break;
            case AuditClass::Skipped: ++skipped; break;
            case AuditClass::OwnHistory: ++own_history; break;
        }
    }
    // Exit-summary order: claim_broken, stale_propagated, diverged, then the rest.
    int rank() const { return claim_broken ? 0 : stale_propagated ? 1 : diverged ? 2 : 3; }
};
// "transfer_always" | "transfer" | "discard" | "victim" | "keep". Only the first three produce a profile line.
inline const char* suggest(Policy p, When w, const AuditAgg& a) {
    if (a.claim_broken && p == Policy::Transfer) return w == When::Written ? "transfer_always" : "keep";
    if ((a.stale_propagated || a.claim_broken) && p != Policy::Transfer) return "transfer";
    if (p == Policy::Transfer && a.audits >= 3 && a.stale_harmless && !a.stale_propagated && !a.diverged && !a.claim_broken) return "discard";
    if (a.diverged && !a.stale_propagated && !a.claim_broken) return "victim";
    return "keep";
}

// ---- the audit set (P6.14 with critique 7) -------------------------------------------------------------------------
// Candidates in slot order. Tier 0: a profile rule matched it; tier 1: a recon line of the profile calls it persistent
// or unknown (the large history targets the audit exists to find); tier 2: every other candidate.
struct AuditCand {
    uint32_t id = 0;  // slot index
    uint64_t bytes = 0;
    uint8_t tier = 2;
    const char* skip = nullptr;  // layout | uncopyable | undefined: read nothing, reported with this reason
};
struct AuditSlot {
    uint32_t id = 0;
    uint64_t bytes = 0, pre_off = 0, post_off = 0;
};
struct AuditPick {
    std::vector<AuditSlot> set;     // read back this audit, with their buffer offsets
    std::vector<uint32_t> cap;      // left out for the budget this audit (skip=cap; AuditAgg::skipped_cap)
    std::vector<uint32_t> skipped;  // ineligible (their own skip reason)
    uint32_t next_cursor = 0;       // the round robin's start for the next audit (a slot index)
    uint64_t used = 0;
};
inline uint64_t audit_cost(uint64_t bytes) { return 2 * align_up(bytes, 256); }  // both phases, 256-byte aligned
// Pass 1 admits tier 0 then tier 1, largest first, within prio_pct of the budget. Pass 2 walks every other eligible
// candidate round robin from `cursor` and admits what fits; it stops at the first one that does not (the cursor then
// points at it, so it is first next time), except that an image too big for the space left when nothing of pass 2 was
// admitted yet is passed over (skip=cap) so that the walk always moves on. Every candidate whose cost fits in
// (budget - prio share) is therefore audited within a bounded number of audits.
inline AuditPick select_audit_set(const std::vector<AuditCand>& c, uint64_t budget, uint32_t cursor, uint32_t prio_pct = 50) {
    AuditPick p;
    std::vector<uint8_t> taken(c.size(), 0);
    std::vector<size_t> order;
    for (size_t i = 0; i < c.size(); ++i) {
        if (c[i].skip) {
            p.skipped.push_back(c[i].id);
            taken[i] = 2;
        } else if (c[i].tier < 2) {
            order.push_back(i);
        }
    }
    std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) {
        if (c[a].tier != c[b].tier) return c[a].tier < c[b].tier;
        return c[a].bytes > c[b].bytes;
    });
    const uint64_t prio_budget = budget / 100 * prio_pct + budget % 100 * prio_pct / 100;
    auto admit = [&](size_t i) {
        taken[i] = 1;
        p.used += audit_cost(c[i].bytes);
    };
    for (size_t i : order)
        if (p.used + audit_cost(c[i].bytes) <= prio_budget) admit(i);
    // Pass 2, round robin from the first candidate at or after the cursor.
    size_t start = 0;
    while (start < c.size() && c[start].id < cursor) ++start;
    if (start == c.size()) start = 0;
    p.next_cursor = c.empty() ? 0 : c[start].id;
    bool any = false, stopped = false;
    for (size_t k = 0; k < c.size(); ++k) {
        const size_t i = (start + k) % c.size();
        if (taken[i]) continue;
        if (stopped) {
            p.cap.push_back(c[i].id);
            continue;
        }
        if (p.used + audit_cost(c[i].bytes) <= budget) {
            admit(i);
            any = true;
            continue;
        }
        p.cap.push_back(c[i].id);
        if (any) {
            stopped = true;
            p.next_cursor = c[i].id;
        }
    }
    if (!stopped && !c.empty()) {
        // Everything fitted or was passed over: the next audit starts after the last candidate considered.
        p.next_cursor = c[(start + c.size() - 1) % c.size()].id + 1;
    }
    // Buffer layout: per image its pre-phase region then its post-phase region, 256-byte aligned.
    uint64_t off = 0;
    for (size_t i = 0; i < c.size(); ++i) {
        if (taken[i] != 1) continue;
        AuditSlot s{c[i].id, c[i].bytes, off, 0};
        off += align_up(c[i].bytes, 256);
        s.post_off = off;
        off += align_up(c[i].bytes, 256);
        p.set.push_back(s);
    }
    std::sort(p.cap.begin(), p.cap.end());
    return p;
}

// ---- lines (spec 9.5, 9.6; formats appended only) -----------------------------------------------------------------
struct ResLine {
    uint64_t frame = 0, img = 0, ord = 0;
    std::string_view name, sig;
    Policy policy = Policy::None;
    uint8_t claim = 0;
    Eq pre = Eq::Skip, post = Eq::Skip;
    AuditClass cls = AuditClass::Skipped;
    CmpResult res;  // the phase that decided (post, or pre when post was equal)
    Where where;    // first_diff located, or !valid
    const char* skip = nullptr;
};
inline std::string format_res(const ResLine& l) {
    char fd[96] = "-";
    if (l.where.valid) std::snprintf(fd, sizeof fd, "%u/%u/%u,%u,%u", l.where.mip, l.where.layer, l.where.x, l.where.y, l.where.z);
    char buf[512];
    std::snprintf(buf, sizeof buf, "frame=%llu img=0x%llx name=%s sig=%.*s ord=%llu policy=%s claim=%s pre=%s post=%s class=%s diff_texels=%llu texels=%llu max_delta=%llu first_diff=%s skip=%s",
                  static_cast<unsigned long long>(l.frame), static_cast<unsigned long long>(l.img), quote(l.name).c_str(),
                  static_cast<int>(l.sig.size()), l.sig.data(), static_cast<unsigned long long>(l.ord), to_string(l.policy),
                  dev_mask_name(l.claim), to_string(l.pre), to_string(l.post), to_string(l.cls),
                  static_cast<unsigned long long>(l.res.diff_texels), static_cast<unsigned long long>(l.res.texels),
                  static_cast<unsigned long long>(l.res.max_delta), fd, l.skip ? l.skip : "-");
    return buf;
}
// The AFR_PROFILE_SUGGEST text: exactly the rule syntax (afr_profile.py make copies it). Named images are selected by
// signature and name (a name survives a change of creation order, an ordinal does not); unnamed ones by signature and
// ordinal. Empty for suggestions that produce no line.
inline std::string format_suggest(std::string_view sig, uint64_t ord, std::string_view name, const char* sug, const AuditAgg& a) {
    const std::string_view s = sug;
    const char* policy = s == "transfer" || s == "transfer_always" ? "transfer" : s == "discard" ? "discard" : nullptr;
    if (!policy) return {};
    std::string o = "image sig=";
    o.append(sig);
    if (!name.empty()) o += " name=" + quote(glob_escape(name));
    else o += " ord=" + std::to_string(ord);
    o += " policy=";
    o += policy;
    if (s == "transfer_always") o += " when=always";
    char tail[256];
    std::snprintf(tail, sizeof tail, "   # from %u audits: ok=%u stale_harmless=%u stale_propagated=%u diverged=%u claim_broken=%u tolerated=%u skipped=%u skipped_cap=%u",
                  a.audits, a.ok, a.stale_harmless, a.stale_propagated, a.diverged, a.claim_broken, a.tolerated, a.skipped, a.skipped_cap);
    return o + tail;
}
inline std::string format_summary(uint64_t img, std::string_view name, std::string_view sig, uint64_t ord, Policy p, When w, const AuditAgg& a, uint64_t bytes) {
    char buf[640];
    std::snprintf(buf, sizeof buf, "img=0x%llx name=%s sig=%.*s ord=%llu policy=%s when=%s audits=%u ok=%u stale_harmless=%u stale_propagated=%u diverged=%u claim_broken=%u tolerated=%u skipped=%u skipped_cap=%u bytes=%llu suggest=%s own_history=%u",
                  static_cast<unsigned long long>(img), quote(name).c_str(), static_cast<int>(sig.size()), sig.data(),
                  static_cast<unsigned long long>(ord), to_string(p), to_string(w), a.audits, a.ok, a.stale_harmless, a.stale_propagated,
                  a.diverged, a.claim_broken, a.tolerated, a.skipped, a.skipped_cap, static_cast<unsigned long long>(bytes), suggest(p, w, a), a.own_history);
    return buf;
}

}  // namespace wdb::mirror::afr::dep
