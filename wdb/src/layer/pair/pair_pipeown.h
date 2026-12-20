// Pair mode round 19 (M19-PIPE-OWNER.md; the task after R2, l-r18-cfo-full-2): the per-shader class knob and the naming diagnostics. Pure
// logic (no Vulkan call, no layer state): unit-tested in tests/unit/test_pair_pipeown.cpp; included by the pair mock as the definition of
// the hash. Everything here is OFF unless a knob below is set (pair_pipeown.cpp makes PDev::po only then).
//
//   WDB_PAIR_PIPE_OWNER=<hash>[+<hash>...]  (with WDB_PAIR_SPLIT=1 active) the buffer-writing graphics / compute pipelines whose hash is
//                         listed are handed VK_PAIR_CLASS_OWNER_WDB at creation instead of BOTH: in a list the driver splits, the card that
//                         does not own the frame skips their draws / dispatches. Everything else keeps today's class.
//   WDB_PAIR_PIPE_KEEP=<hash>[+<hash>...]   hashes taken OUT of WDB_PAIR_PIPE_OWNER's list (they keep today's class). The "all but a keep
//                         list" form: OWNER = the set a dry run proved to be the big list's writers (PAIR_PIPESET big=), KEEP = the ones
//                         to keep on both cards (M19-PIPE-OWNER.md 1: why "all" is this and not an in-run rule).
//   WDB_PAIR_DIAG_PIPES=1  naming: PAIR_PIPEHASH (one line per buffer-writing pipeline at its first use in a list placed on both cards in a
//                         frame), PAIR_PIPEUSE (per hash: lists / work a frame by kind of list), PAIR_PIPESET (the big list's writers as
//                         a ready-made value for WDB_PAIR_PIPE_OWNER, and those also bound in other split lists).
//   WDB_PAIR_DIAG_SPV=1    each such pipeline's SPIR-V once into <log directory>/spv/<hash>.<stage>.spv (bounded: 2048 files, 256 MiB).
//   WDB_PAIR_PIPE_BIG_MIN=<n> (default 30), WDB_PAIR_PIPE_BIG_TS=any|ts|nots (default ts): which split lists count as "the big list" for
//                         the counters and PAIR_PIPESET (the shape WDB_PAIR_CF_OTHER_MIN=30 _TS=ts selected on the machine). They never
//                         change a class.
//
// The hash (identity of a pipeline across runs; independent of handles, creation order, layouts, caches and flags). FNV-1a 64 over BYTES
// (offset basis 0xcbf29ce484222325, prime 0x100000001b3):
//   module hash   = FNV-1a 64 of the SPIR-V exactly as the application passed it (codeSize bytes, in memory order: on the x86 machine
//                   the bytes of a .spv file). Reproducible offline from a dumped file.
//   pipeline hash = FNV-1a 64 of the byte stream: "wdbpipe1"; u32 kind (1 graphics, 2 compute); u32 number of stages; then the stages
//                   SORTED by their stage bit, each: u32 stage bit, u32 entry-point name length, its bytes, u64 module hash, u32 number of
//                   specialization map entries, then the entries sorted by constantID, each: u32 constantID, u32 size, `size` bytes of
//                   pData at its offset; then u32 number of pipeline libraries and each library's pipeline hash in the given order.
//                   Every integer little-endian. 0 means "not hashable" (a stage without SPIR-V: a module identifier, an unknown module or
//                   library, a malformed specialization); a computed 0 is replaced by 1.
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "layer/mirror/spirv_reflect.h"
#include "layer/pair/vk_wdb_pair.h"

namespace wdb::pair {

// ---- the hash ----------------------------------------------------------------------------------------------------------------------
inline constexpr uint64_t kFnvBasis = 0xcbf29ce484222325ull, kFnvPrime = 0x100000001b3ull;
struct Fnv {
    uint64_t h = kFnvBasis;
    void bytes(const void* p, size_t n) {
        const auto* b = static_cast<const unsigned char*>(p);
        for (size_t i = 0; i < n; ++i) {
            h ^= b[i];
            h *= kFnvPrime;
        }
    }
    void u32(uint32_t v) {
        const unsigned char b[4] = {static_cast<unsigned char>(v), static_cast<unsigned char>(v >> 8), static_cast<unsigned char>(v >> 16),
                                    static_cast<unsigned char>(v >> 24)};
        bytes(b, 4);
    }
    void u64(uint64_t v) {
        u32(static_cast<uint32_t>(v));
        u32(static_cast<uint32_t>(v >> 32));
    }
};
inline uint64_t spv_hash(const void* code, size_t bytes) {
    Fnv f;
    if (code) f.bytes(code, bytes);
    return f.h;
}

// One stage as the pipeline hash sees it.
struct PoSpec {
    uint32_t id = 0;
    std::string data;  // the entry's bytes
};
struct PoStage {
    uint32_t stage = 0;     // VkShaderStageFlagBits
    std::string entry;      // pName
    uint64_t module = 0;    // its module hash (0: no SPIR-V: the pipeline is not hashable)
    std::vector<PoSpec> spec;
    bool spec_bad = false;  // an entry outside pData
};
inline constexpr uint32_t kPoGraphics = 1, kPoCompute = 2;
inline uint64_t pipe_hash(uint32_t kind, std::vector<PoStage> st, const std::vector<uint64_t>& libs) {
    for (const PoStage& s : st)
        if (!s.module || s.spec_bad) return 0;
    for (uint64_t l : libs)
        if (!l) return 0;
    std::stable_sort(st.begin(), st.end(), [](const PoStage& a, const PoStage& b) { return a.stage < b.stage; });
    Fnv f;
    f.bytes("wdbpipe1", 8);
    f.u32(kind);
    f.u32(static_cast<uint32_t>(st.size()));
    for (PoStage& s : st) {
        f.u32(s.stage);
        f.u32(static_cast<uint32_t>(s.entry.size()));
        f.bytes(s.entry.data(), s.entry.size());
        f.u64(s.module);
        std::stable_sort(s.spec.begin(), s.spec.end(), [](const PoSpec& a, const PoSpec& b) { return a.id < b.id; });
        f.u32(static_cast<uint32_t>(s.spec.size()));
        for (const PoSpec& e : s.spec) {
            f.u32(e.id);
            f.u32(static_cast<uint32_t>(e.data.size()));
            f.bytes(e.data.data(), e.data.size());
        }
    }
    f.u32(static_cast<uint32_t>(libs.size()));
    for (uint64_t l : libs) f.u64(l);
    return f.h ? f.h : 1;
}
// The specialization of one stage as the hash takes it (null info: none). False: an entry lies outside pData (not hashable).
inline bool po_spec(const VkSpecializationInfo* si, std::vector<PoSpec>& out) {
    out.clear();
    if (!si) return true;
    for (uint32_t i = 0; i < si->mapEntryCount; ++i) {
        const VkSpecializationMapEntry& e = si->pMapEntries[i];
        if (static_cast<uint64_t>(e.offset) + e.size > si->dataSize || (e.size && !si->pData)) return false;
        PoSpec s;
        s.id = e.constantID;
        if (e.size) s.data.assign(static_cast<const char*>(si->pData) + e.offset, e.size);
        out.push_back(std::move(s));
    }
    return true;
}

// ---- the knob's values --------------------------------------------------------------------------------------------------------------
inline constexpr size_t kPoMaxHashes = 64;
struct PoList {
    std::vector<uint64_t> hashes;  // in the order given, duplicates removed
    std::string err;               // non-empty: refused (one PAIR_KNOB line)
};
// "<16 hex digits>" separated by '+', ':', ',', ';' or blanks (the scripts pass '+': their own list separator is ','). Case is free; no 0x.
inline PoList parse_pipe_list(std::string_view s) {
    PoList r;
    size_t i = 0;
    while (i < s.size()) {
        const char c = s[i];
        if (c == '+' || c == ':' || c == ',' || c == ';' || c == ' ' || c == '\t') {
            ++i;
            continue;
        }
        size_t j = i;
        while (j < s.size() && s[j] != '+' && s[j] != ':' && s[j] != ',' && s[j] != ';' && s[j] != ' ' && s[j] != '\t') ++j;
        const std::string_view tok = s.substr(i, j - i);
        uint64_t v = 0;
        bool ok = tok.size() == 16;
        for (size_t k = 0; ok && k < tok.size(); ++k) {
            const char d = tok[k];
            const int x = d >= '0' && d <= '9' ? d - '0' : d >= 'a' && d <= 'f' ? d - 'a' + 10 : d >= 'A' && d <= 'F' ? d - 'A' + 10 : -1;
            if (x < 0) ok = false;
            v = (v << 4) | static_cast<uint64_t>(x < 0 ? 0 : x);
        }
        if (!ok) {
            r.err = "'" + std::string(tok.substr(0, 40)) + "' is not a hash (16 hex digits)";
            r.hashes.clear();
            return r;
        }
        if (v == 0) {
            r.err = "0000000000000000 is not a hash (0 means unhashable)";
            r.hashes.clear();
            return r;
        }
        if (std::find(r.hashes.begin(), r.hashes.end(), v) == r.hashes.end()) r.hashes.push_back(v);
        if (r.hashes.size() > kPoMaxHashes) {
            r.err = "more than 64 hashes";
            r.hashes.clear();
            return r;
        }
        i = j;
    }
    return r;
}
inline std::string hash_str(uint64_t h) {
    char b[17];
    static const char* const x = "0123456789abcdef";
    for (int i = 15; i >= 0; --i) {
        b[i] = x[h & 15];
        h >>= 4;
    }
    b[16] = 0;
    return b;
}

// The device-level decision: is the knob used, and if not, why (each refusal is one PAIR_KNOB line; the knob is then off).
struct PoDevIn {
    bool owner_set = false, keep_set = false;  // WDB_PAIR_PIPE_OWNER / _KEEP given non-empty
    std::string owner_err, keep_err;           // parse errors
    bool paired = false;
    bool split_on = false;     // WDB_PAIR_SPLIT=1 active (On or Dry)
    bool both_pattern = false; // a pattern that gives frames to both cards
    bool rt_shown = false;     // WDB_PAIR_RT=1 (and its rule not disabled by a test knob)
    bool db_forced = false;    // descriptor buffers shown while card B may execute
    bool cf_other = false;     // WDB_PAIR_CF_OTHER other than full, as asked
};
inline const char* po_refusal(const PoDevIn& in) {
    if (!in.owner_set && !in.keep_set) return nullptr;
    if (!in.owner_err.empty() || !in.keep_err.empty()) return "malformed";
    if (!in.owner_set) return "WDB_PAIR_PIPE_KEEP without WDB_PAIR_PIPE_OWNER";
    if (!in.paired) return "pair mode is off";
    if (!in.split_on) return "it needs WDB_PAIR_SPLIT=1 active (a class acts only in a list the driver splits)";
    if (!in.both_pattern) return "a one-card pattern (no card skips anything)";
    if (in.rt_shown) return "ray tracing is shown (WDB_PAIR_RT=1: round 6 keeps every buffer writer on both cards)";
    if (in.db_forced) return "descriptor buffers are shown while card B may execute (round 12 keeps every buffer writer on both cards)";
    if (in.cf_other) return "WDB_PAIR_CF_OTHER is set too (two ways to take the same work off the other card: refused together)";
    return nullptr;
}

// ---- the class of one pipeline --------------------------------------------------------------------------------------------------------
enum class PoWhy : uint8_t { Off = 0, Rt, Unhashed, NotNamed, Kept, Already, Forced, kCount };
inline const char* to_string(PoWhy w) {
    static const char* const n[] = {"off", "rt", "unhashed", "not_named", "kept", "already_owner", "forced"};
    return w < PoWhy::kCount ? n[static_cast<size_t>(w)] : "?";
}
struct PoIn {
    bool active = false;   // the knob is used on this device
    uint32_t cls = VK_PAIR_CLASS_BOTH_WDB;  // today's class (split_pipe_class, then cf_pipe_class)
    bool rt = false;       // a ray-tracing pipeline (never touched)
    uint64_t hash = 0;     // 0: not hashable
    bool named = false;    // hash in WDB_PAIR_PIPE_OWNER
    bool kept = false;     // hash in WDB_PAIR_PIPE_KEEP
};
struct PoOut {
    uint32_t cls = VK_PAIR_CLASS_BOTH_WDB;
    PoWhy why = PoWhy::Off;
};
// With the knob unused the class is today's for every input. Only a named, not kept, hashable graphics / compute pipeline whose class today
// is BOTH becomes OWNER.
inline PoOut pipe_owner_class(const PoIn& in) {
    PoOut o;
    o.cls = in.cls;
    if (!in.active) return o;
    if (in.rt) o.why = PoWhy::Rt;
    else if (!in.hash) o.why = PoWhy::Unhashed;
    else if (!in.named) o.why = PoWhy::NotNamed;
    else if (in.kept) o.why = PoWhy::Kept;
    else if (in.cls == VK_PAIR_CLASS_OWNER_WDB) o.why = PoWhy::Already;
    else {
        o.cls = VK_PAIR_CLASS_OWNER_WDB;
        o.why = PoWhy::Forced;
    }
    return o;
}

// ---- which lists count as "the big list" (counters and PAIR_PIPESET only) -----------------------------------------------------------
enum class PoTs : uint8_t { Any, Ts, NoTs };
inline const char* to_string(PoTs t) { return t == PoTs::Ts ? "ts" : t == PoTs::NoTs ? "nots" : "any"; }
inline std::optional<PoTs> parse_po_ts(std::string_view s) {
    if (s.empty() || s == "ts") return PoTs::Ts;  // (default ts: the machine's selection)
    if (s == "any") return PoTs::Any;
    if (s == "nots") return PoTs::NoTs;
    return std::nullopt;
}
inline bool po_big(uint32_t ndisp, bool ts, uint32_t min, PoTs t) {
    if (ndisp < min) return false;
    return t == PoTs::Any || (t == PoTs::Ts) == ts;
}
// The kind of list a use is counted under: placed on both cards in a frame and split (big-like or other), placed on both cards and run
// whole, on one card (or Loading).
enum class PoUse : uint8_t { BigSplit = 0, OtherSplit, Whole, One, kCount };
inline const char* to_string(PoUse u) {
    static const char* const n[] = {"big", "other", "whole", "one"};
    return u < PoUse::kCount ? n[static_cast<size_t>(u)] : "?";
}
inline PoUse po_use(bool frame, bool both, bool split, bool big) {
    if (!frame || !both) return PoUse::One;
    if (!split) return PoUse::Whole;
    return big ? PoUse::BigSplit : PoUse::OtherSplit;
}
// Round 19b (REVIEW-L19 L19-1): a both-card frame list the driver left unsplit only for want of OWNER work (reason 6) can be split by the
// knob when a named pipeline is its only OWNER work; the layer then places it split. Such a use is a "flip".
inline bool po_flip(bool frame, bool both, bool rb_valid, bool rb_split, uint32_t rb_reason) {
    return frame && both && rb_valid && !rb_split && rb_reason == VK_PAIR_NOT_SPLIT_NO_OWNER_WORK_WDB;
}
// PAIR_PIPESET's sets: 0 none, 1 big (big-shaped split lists only), 2 cross (big and another split list, or a flip), 3 other_split. A
// flip-exposed hash counts as bound in another split list (conservative: listed in cross=, never in big=).
enum class PoSet : uint8_t { None = 0, Big, Cross, Other };
inline PoSet po_set(uint64_t big_lists, uint64_t other_lists, bool flip) {
    const bool b = big_lists > 0, o = other_lists > 0 || flip;
    return b && !o ? PoSet::Big : b && o ? PoSet::Cross : o ? PoSet::Other : PoSet::None;
}

// ---- what a module tells about itself (PAIR_PIPEHASH) ----------------------------------------------------------------------------
// Bindings by kind; `write` = the layer's own writer rule says this binding may be written (reflect_storage: a storage buffer / texel buffer /
// image without NonWritable); `rt` = a runtime array (bindless), `arr` = a sized array.
enum class SpvKind : uint8_t { Other = 0, Ubo, Ssbo, Sampled, Storage, UTexel, STexel, Sampler, Combined, Accel };
inline const char* to_string(SpvKind k) {
    static const char* const n[] = {"other", "ubo", "ssbo", "sampled", "storage_image", "uniform_texel", "storage_texel", "sampler", "combined", "accel"};
    return n[static_cast<size_t>(k)];
}
struct SpvBind {
    uint32_t set = 0, binding = 0;
    SpvKind kind = SpvKind::Other;
    bool rt = false, arr = false, write = false;
};
struct SpvInfo {
    bool ok = false;
    std::vector<std::pair<uint32_t, std::string>> entries;  // (execution model, name)
    uint32_t local[3] = {0, 0, 0};
    bool local_id = false;      // LocalSizeId (the values are constants' ids, resolved when they are plain OpConstant)
    uint32_t src_lang = 0, src_ver = 0;
    bool has_source = false;
    std::vector<std::string> strings;  // OpString, OpSourceExtension, OpModuleProcessed, OpSource text (first 4, 64 chars each)
    uint32_t names = 0;                // OpName / OpMemberName count
    std::vector<std::string> first_names;  // the first 6 OpName strings (64 chars each)
    std::vector<SpvBind> binds;
    uint32_t push_constants = 0;       // PushConstant variables
};
inline std::string spv_string(const uint32_t* w, size_t nwords, size_t cap) {
    std::string s;
    const auto* b = reinterpret_cast<const unsigned char*>(w);
    for (size_t i = 0; i < nwords * 4; ++i) {
        if (!b[i]) break;
        if (s.size() < cap) s.push_back((b[i] >= 32 && b[i] < 127 && b[i] != ' ') ? static_cast<char>(b[i]) : '_');
    }
    return s;
}
inline SpvInfo spv_info(const uint32_t* w, size_t n) {
    SpvInfo r;
    if (!w || n < 5 || w[0] != mirror::spirv::kMagic || w[3] == 0 || w[3] > mirror::spirv::kMaxBound) return r;
    const uint32_t bound = w[3];
    enum : uint8_t { kNone, kStruct, kPtr, kArr, kRtArr, kImage, kSampler, kSImage, kAccel, kVar };
    struct Id {
        uint8_t kind = kNone;
        uint32_t a = 0, b = 0;   // ptr: storage class, pointee; arr: element; image: dim, sampled; var: type, storage class
        bool block = false, bblock = false, nw = false, has_set = false, has_bind = false;
        uint32_t set = 0, binding = 0, members = 0, nw_members = 0;
        uint32_t cval = 0;
        bool is_const = false;
    };
    std::vector<Id> ids(bound);
    std::vector<uint32_t> vars;
    uint32_t lsid[3] = {0, 0, 0};
    for (size_t i = 5; i < n;) {
        const uint32_t wc = w[i] >> 16, op = w[i] & 0xffffu;
        if (wc == 0 || wc > n - i) return r;
        const uint32_t* o = w + i + 1;
        const uint32_t no = wc - 1;
        auto at = [&](uint32_t id) -> Id* { return id < bound ? &ids[id] : nullptr; };
        switch (op) {
            case 3:  // OpSource
                if (no >= 2) {
                    r.has_source = true;
                    r.src_lang = o[0];
                    r.src_ver = o[1];
                    if (no >= 4 && r.strings.size() < 4) r.strings.push_back("src:" + spv_string(o + 3, no - 3, 60));
                }
                break;
            case 4:  // OpSourceExtension
                if (no >= 1 && r.strings.size() < 4) r.strings.push_back("ext:" + spv_string(o, no, 60));
                break;
            case 5:  // OpName
                ++r.names;
                if (no >= 2 && r.first_names.size() < 6) r.first_names.push_back(spv_string(o + 1, no - 1, 64));
                break;
            case 6: ++r.names; break;  // OpMemberName
            case 7:  // OpString
                if (no >= 2 && r.strings.size() < 4) r.strings.push_back("str:" + spv_string(o + 1, no - 1, 60));
                break;
            case 330:  // OpModuleProcessed
                if (no >= 1 && r.strings.size() < 4) r.strings.push_back("proc:" + spv_string(o, no, 60));
                break;
            case 15:  // OpEntryPoint
                if (no >= 3) r.entries.push_back({o[0], spv_string(o + 2, no - 2, 64)});
                break;
            case 16:  // OpExecutionMode
                if (no >= 5 && o[1] == 17) {
                    r.local[0] = o[2];
                    r.local[1] = o[3];
                    r.local[2] = o[4];
                }
                break;
            case 331:  // OpExecutionModeId
                if (no >= 5 && o[1] == 38) {
                    r.local_id = true;
                    lsid[0] = o[2];
                    lsid[1] = o[3];
                    lsid[2] = o[4];
                }
                break;
            case 43:  // OpConstant
                if (no >= 3)
                    if (Id* t = at(o[1])) {
                        t->is_const = true;
                        t->cval = o[2];
                    }
                break;
            case 71:  // OpDecorate
                if (no >= 2)
                    if (Id* t = at(o[0])) {
                        if (o[1] == 2) t->block = true;
                        else if (o[1] == 3) t->bblock = true;
                        else if (o[1] == 24) t->nw = true;
                        else if (o[1] == 34 && no >= 3) {
                            t->has_set = true;
                            t->set = o[2];
                        } else if (o[1] == 33 && no >= 3) {
                            t->has_bind = true;
                            t->binding = o[2];
                        }
                    }
                break;
            case 72:  // OpMemberDecorate
                if (no >= 3 && o[2] == 24)
                    if (Id* t = at(o[0])) ++t->nw_members;
                break;
            case 30:  // OpTypeStruct
                if (no >= 1)
                    if (Id* t = at(o[0])) {
                        t->kind = kStruct;
                        t->members = no - 1;
                    }
                break;
            case 32:  // OpTypePointer
                if (no >= 3)
                    if (Id* t = at(o[0])) {
                        t->kind = kPtr;
                        t->a = o[1];
                        t->b = o[2];
                    }
                break;
            case 28:  // OpTypeArray
            case 29:  // OpTypeRuntimeArray
                if (no >= 2)
                    if (Id* t = at(o[0])) {
                        t->kind = op == 28 ? kArr : kRtArr;
                        t->a = o[1];
                    }
                break;
            case 25:  // OpTypeImage
                if (no >= 7)
                    if (Id* t = at(o[0])) {
                        t->kind = kImage;
                        t->a = o[2];  // Dim
                        t->b = o[6];  // Sampled
                    }
                break;
            case 26:
                if (no >= 1)
                    if (Id* t = at(o[0])) t->kind = kSampler;
                break;
            case 27:
                if (no >= 2)
                    if (Id* t = at(o[0])) t->kind = kSImage;
                break;
            case 5341:  // OpTypeAccelerationStructureKHR
                if (no >= 1)
                    if (Id* t = at(o[0])) t->kind = kAccel;
                break;
            case 59:  // OpVariable
                if (no >= 3)
                    if (Id* t = at(o[1])) {
                        t->kind = kVar;
                        t->a = o[0];
                        t->b = o[2];
                        vars.push_back(o[1]);
                    }
                break;
            default: break;
        }
        i += wc;
    }
    for (int k = 0; k < 3 && r.local_id; ++k)
        if (lsid[k] < bound && ids[lsid[k]].is_const) r.local[k] = ids[lsid[k]].cval;
    std::vector<mirror::spirv::StorageBinding> sb;
    const bool refl = mirror::spirv::reflect_storage(w, n, &sb);
    for (uint32_t v : vars) {
        const Id& var = ids[v];
        if (var.b == 9) ++r.push_constants;  // PushConstant
        if (!var.has_set || !var.has_bind) continue;
        SpvBind b;
        b.set = var.set;
        b.binding = var.binding;
        uint32_t t = var.a < bound && ids[var.a].kind == kPtr ? ids[var.a].b : 0;
        const uint32_t sc = var.a < bound ? ids[var.a].a : 0;
        for (int depth = 0; depth < 4 && t && t < bound && (ids[t].kind == kArr || ids[t].kind == kRtArr); ++depth) {
            if (ids[t].kind == kRtArr) b.rt = true;
            else b.arr = true;
            t = ids[t].a;
        }
        const Id* ty = t && t < bound ? &ids[t] : nullptr;
        if (!ty) {
        } else if (ty->kind == kStruct) {
            b.kind = (sc == 12 || ty->bblock) ? SpvKind::Ssbo : SpvKind::Ubo;
        } else if (ty->kind == kImage) {
            const bool buf = ty->a == 5;
            b.kind = ty->b == 2 ? (buf ? SpvKind::STexel : SpvKind::Storage) : (buf ? SpvKind::UTexel : SpvKind::Sampled);
        } else if (ty->kind == kSampler) {
            b.kind = SpvKind::Sampler;
        } else if (ty->kind == kSImage) {
            b.kind = SpvKind::Combined;
        } else if (ty->kind == kAccel) {
            b.kind = SpvKind::Accel;
        }
        if (refl)
            for (const auto& s : sb)
                if (s.set == b.set && s.binding == b.binding && s.writable) b.write = true;
        if (!refl && (b.kind == SpvKind::Ssbo || b.kind == SpvKind::Storage || b.kind == SpvKind::STexel)) b.write = true;  // (the safe side)
        if (r.binds.size() < 64) r.binds.push_back(b);
    }
    std::sort(r.binds.begin(), r.binds.end(), [](const SpvBind& x, const SpvBind& y) { return x.set != y.set ? x.set < y.set : x.binding < y.binding; });
    r.ok = true;
    return r;
}
inline const char* model_name(uint32_t m) {
    switch (m) {
        case 0: return "vert";
        case 1: return "tesc";
        case 2: return "tese";
        case 3: return "geom";
        case 4: return "frag";
        case 5: return "comp";
        case 5364: return "task";
        case 5365: return "mesh";
        default: return "other";
    }
}
inline const char* stage_name(uint32_t bit) {
    switch (bit) {
        case 0x1: return "vert";
        case 0x2: return "tesc";
        case 0x4: return "tese";
        case 0x8: return "geom";
        case 0x10: return "frag";
        case 0x20: return "comp";
        case 0x40: return "task";
        case 0x80: return "mesh";
        default: return "stage";
    }
}
inline const char* lang_name(uint32_t l) {
    switch (l) {
        case 1: return "ESSL";
        case 2: return "GLSL";
        case 3: return "OpenCL_C";
        case 4: return "OpenCL_CPP";
        case 5: return "HLSL";
        case 6: return "CPP_for_OpenCL";
        case 7: return "SYCL";
        default: return "unknown";
    }
}
// "s2.b0:ssbo:rt:w" per binding, "+" between (no blanks: one field of a log line)
inline std::string bind_str(const std::vector<SpvBind>& b) {
    std::string s;
    char x[64];
    for (const SpvBind& v : b) {
        std::snprintf(x, sizeof x, "%ss%u.b%u:%s%s%s", s.empty() ? "" : "+", v.set, v.binding, to_string(v.kind), v.rt ? ":rt" : v.arr ? ":arr" : "",
                      v.write ? ":w" : ":r");
        s += x;
    }
    return s.empty() ? "-" : s;
}

// pipes= of PAIR_GPUTOP (P4-DIAG H): the round-19 hashes of the first 16 pipelines a signature binds, joined by '+'; a hash of 0 (not
// hashable) is printed as '-', and so is a list that binds none.
inline std::string pipes_str(const std::vector<uint64_t>& v) {
    std::string s;
    for (size_t i = 0; i < v.size() && i < 16; ++i) {
        if (i) s += '+';
        s += v[i] ? hash_str(v[i]) : std::string("-");
    }
    return s.empty() ? "-" : s;
}

// ---- stores= (P4-DIAG S; diagnostic only, never read by a placement decision) ----------------------------------------------------------
// One bit per field of spirv::StoreScan; a stage the layer has no scan for (an unknown module, a library) is kStoresAll: a writer.
inline constexpr uint8_t kStoresAll = 0x1f;
inline uint8_t stores_mask(const mirror::spirv::StoreScan& s) {
    return static_cast<uint8_t>((s.ssbo ? 1 : 0) | (s.texel ? 2 : 0) | (s.img ? 4 : 0) | (s.bda ? 8 : 0) | (s.atom ? 16 : 0));
}
inline std::string stores_str(uint8_t m) {
    char b[64];
    std::snprintf(b, sizeof b, "ssbo:%d,texel:%d,img:%d,bda:%d,atom:%d", m & 1 ? 1 : 0, m & 2 ? 1 : 0, m & 4 ? 1 : 0, m & 8 ? 1 : 0, m & 16 ? 1 : 0);
    return b;
}

// ---- the SPIR-V dump's bounds --------------------------------------------------------------------------------------------------------
inline constexpr uint32_t kSpvMaxFiles = 2048;  // P4-DIAG C: was 256
inline constexpr uint64_t kSpvMaxBytes = 256ull << 20;  // P4-DIAG C: was 64 MiB
inline constexpr uint64_t kSpvRetainMax = 128ull << 20;  // SPIR-V of buffer-writing modules kept for the dump until first use (WDB_PAIR_DIAG_SPV=1)
// Whether one more file of `bytes` fits.
inline bool spv_fits(uint32_t files, uint64_t total, uint64_t bytes) { return files < kSpvMaxFiles && total + bytes <= kSpvMaxBytes; }
// Round 19b (REVIEW-L19 L19-9): the dump's directory from the layer's log path: "<directory of the log>/spv". No log file, or a path
// without a directory ("x.log", "/x.log"): "" (no dump; every queued file is counted lost). Never "./spv" (the game's working directory).
inline std::string po_spv_dir(const std::string& log_path) {
    const size_t sl = log_path.rfind('/');
    if (!log_path.empty() && sl != std::string::npos && sl > 0) return log_path.substr(0, sl) + "/spv";
    return {};
}

}  // namespace wdb::pair
