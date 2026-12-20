// Pair mode round 19 (M19-PIPE-OWNER.md, pair_pipeown.h): WDB_PAIR_PIPE_OWNER / _KEEP (a named buffer-writing pipeline handed OWNER at
// creation), the naming diagnostics WDB_PAIR_DIAG_PIPES (PAIR_PIPEHASH, PAIR_PIPEUSE, PAIR_PIPESET), the SPIR-V dump WDB_PAIR_DIAG_SPV
// (PAIR_SPV) and the knob's counters (PAIR_PIPEOWN). With none of the knobs set PDev::po stays null and nothing here runs: every caller
// tests pd.po first.
//
// Locks: PipeOwn::mu guards every table and counter below. It is taken at module / pipeline creation and destruction, once per submitted
// command buffer that bound a buffer-writing pipeline (po_submit), and by the periodic line. The record path (po_bind, po_work) takes
// none: it reads the pipes LfMap and writes the recording's own PoCb.
#include "layer/pair/pair_pipeown.h"

#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cinttypes>
#include <cstdio>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "common/log.h"
#include "layer/pair/pair_internal.h"

namespace wdb::pair {

struct PipeOwn {
    // configuration (fixed at device creation)
    bool active = false;  // WDB_PAIR_PIPE_OWNER is used on this device
    bool diag = false, spv = false;
    std::vector<uint64_t> named_v, keep_v;
    std::unordered_set<uint64_t> named, keep;
    uint32_t big_min = 30;
    PoTs big_ts = PoTs::Ts;
    std::string spv_dir;  // "<log directory>/spv" ("" when the layer logs to stderr: no dump)
    // WDB_PAIR_IMG_OWNER (SN2-IMAGE-STATE-PLAN.md P3): the demotion list (hashes whose pipelines get kPipeImgOwn at creation) and, with
    // WDB_PAIR_DIAG_PIPES under WDB_PAIR_IMG_BOTH=all, the naming of every graphics / compute pipeline (img_diag)
    std::unordered_set<uint64_t> img_own, img_matched;
    std::vector<uint64_t> img_own_v;  // the list as given (for the unused= line)
    bool img_diag = false;

    std::mutex mu;
    struct Mod {
        uint64_t hash = 0;
        uint32_t words = 0;
        bool writes = false;
        uint8_t stores = kStoresAll;                        // WDB_PAIR_DIAG_PIPES: stores= (P4-DIAG S), computed once per module
        std::string desc;                                   // WDB_PAIR_DIAG_PIPES: what the module tells (writing modules only)
        std::shared_ptr<const std::vector<uint32_t>> code;  // WDB_PAIR_DIAG_SPV: the SPIR-V (writing modules, within kSpvRetainMax)
    };
    std::unordered_map<uint64_t, Mod> mods;
    struct Stage {
        uint32_t stage = 0;
        std::string entry, desc;
        uint8_t stores = kStoresAll;  // stores= of its module (kStoresAll: not scanned)
        uint64_t module = 0;
        uint32_t words = 0;
        std::shared_ptr<const std::vector<uint32_t>> code;
    };
    struct HInfo {
        uint32_t kind = 0;
        std::vector<Stage> stages;
        uint32_t pipes = 0;  // pipelines created with this hash
        PoWhy why = PoWhy::Off;
        uint8_t stores = kStoresAll;  // union of the stages' (P4-DIAG S)
        uint32_t cls = VK_PAIR_CLASS_BOTH_WDB;
        bool described = false, desc_queued = false, dump_queued = false, dumped = false;
        uint64_t first_frame = 0;
        uint32_t first_q = 0, first_pos = 0, first_ndisp = 0;
        uint64_t lists[4] = {}, draws[4] = {}, disp[4] = {}, ind[4] = {};
        std::map<uint64_t, uint64_t> where;  // (queue << 16 | position) -> lists (both-card frame lists; first 8 places)
        uint64_t where_other = 0;
        bool flip = false;  // L19-1: bound in a both-card frame list the driver left unsplit for want of OWNER work (the knob can split it)
    };
    std::unordered_map<uint64_t, HInfo> hashes;  // buffer-writing graphics / compute pipelines only
    struct PInfo {
        uint64_t hash = 0;
        bool writer = false, forced = false;
        uint8_t stores = kStoresAll;  // union of the stages' and libraries' (P4-DIAG S)
        uint32_t kind = 0;
    };
    std::unordered_map<uint64_t, PInfo> pipes;
    struct ImgInfo {  // img_diag: one per hash
        uint32_t kind = 0, pipes = 0;
        uint8_t stores = kStoresAll;
        bool demoted = false, used = false;
        uint64_t first_frame = 0, last_frame = 0, frames = 0;
    };
    std::unordered_map<uint64_t, ImgInfo> imgs;
    std::vector<uint64_t> img_q;  // hashes at their first use, for PAIR_PIPEHASH
    uint64_t c_img_own = 0;       // pipelines marked kPipeImgOwn
    std::unordered_set<uint64_t> matched;  // named hashes some pipeline had (any pipeline, writer or not)
    // counters (pipelines)
    uint64_t c_matched = 0, c_forced = 0, c_kept = 0, c_already = 0, c_unhashed_w = 0, c_writers = 0, c_rt = 0;
    // counters (work, run so far): forced pipelines' draws / dispatches in frame lists the driver reported on (moved from both_work to
    // owner_work), in split both-card lists (skipped on the other card), in big / other split lists, whole both-card lists, one-card lists
    uint64_t move_draw = 0, move_disp = 0, skip_draw = 0, skip_disp = 0, big_work = 0, cross_work = 0, whole_work = 0, one_work = 0;
    uint64_t cross_lists = 0, big_lists = 0;
    std::unordered_set<uint64_t> cross_hashes;
    uint64_t po_cbs = 0, po_over = 0;
    std::unordered_map<uint64_t, std::pair<uint64_t, uint32_t>> qpos;  // queue -> (frame, both-card lists so far in it)
    // dump
    std::vector<uint64_t> desc_q, dump_q;
    uint32_t spv_files = 0;
    uint64_t spv_bytes = 0, spv_cap = 0, spv_lost = 0, spv_fail = 0, spv_exist = 0, retained = 0, unretained = 0;
    bool dir_made = false;
    uint32_t intervals = 0;
};

namespace {

constexpr size_t kImgCap = 1024;  // distinct pipelines kept per recording for the image naming (WDB_PAIR_DIAG_PIPES + WDB_PAIR_IMG_BOTH)

std::string module_desc(const uint32_t* code, size_t bytes) {
    const SpvInfo si = spv_info(code, bytes / 4);
    if (!si.ok) return "unparsed";
    std::string s;
    char b[160];
    for (const auto& e : si.entries) {
        std::snprintf(b, sizeof b, "%s%s:%s", s.empty() ? "entries=" : ",", model_name(e.first), e.second.c_str());
        s += b;
    }
    std::snprintf(b, sizeof b, ":local=%ux%ux%u%s:src=%s/%u:names=%u", si.local[0], si.local[1], si.local[2], si.local_id ? "id" : "",
                  si.has_source ? lang_name(si.src_lang) : "none", si.src_ver, si.names);
    s += b;
    if (!si.first_names.empty()) {
        s += "[";
        for (size_t i = 0; i < si.first_names.size(); ++i) s += (i ? "," : "") + si.first_names[i];
        s += "]";
    }
    s += ":strings=";
    if (si.strings.empty()) s += "-";
    for (size_t i = 0; i < si.strings.size(); ++i) s += (i ? "," : "") + si.strings[i];
    std::snprintf(b, sizeof b, ":push=%u:bind=", si.push_constants);
    s += b;
    s += bind_str(si.binds);
    return s;
}

// A stage's module: hash, and (for a writing module) its description / retained code. Under mu.
// L19-4: `writer` = the pipeline may write a buffer; inline SPIR-V is described and retained for the dump only then.
PipeOwn::Stage stage_of(PipeOwn& po, const VkPipelineShaderStageCreateInfo& st, std::vector<PoSpec>& spec, bool& spec_ok, bool writer) {
    PipeOwn::Stage s;
    s.stage = static_cast<uint32_t>(st.stage);
    s.entry = st.pName ? st.pName : "";
    spec_ok = po_spec(st.pSpecializationInfo, spec);
    if (st.module != VK_NULL_HANDLE) {
        auto it = po.mods.find(handle_key(st.module));
        if (it == po.mods.end()) return s;  // not seen created: not hashable
        s.module = it->second.hash;
        s.words = it->second.words;
        s.desc = it->second.desc;
        s.stores = it->second.stores;
        s.code = it->second.code;
        return s;
    }
    for (auto* x = static_cast<const VkBaseInStructure*>(st.pNext); x; x = x->pNext)
        if (x->sType == VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO) {  // inline SPIR-V (maintenance5 / graphics pipeline libraries)
            const auto* mci = reinterpret_cast<const VkShaderModuleCreateInfo*>(x);
            s.module = spv_hash(mci->pCode, mci->codeSize);
            s.words = static_cast<uint32_t>(mci->codeSize / 4);
            if (po.diag && writer) s.desc = module_desc(mci->pCode, mci->codeSize);
            if (po.diag && mci->pCode) s.stores = stores_mask(mirror::spirv::scan_stores(mci->pCode, mci->codeSize / 4));
            if (po.spv && writer && mci->pCode) {
                if (po.retained + mci->codeSize <= kSpvRetainMax) {
                    s.code = std::make_shared<const std::vector<uint32_t>>(mci->pCode, mci->pCode + mci->codeSize / 4);
                    po.retained += mci->codeSize;
                } else {
                    ++po.unretained;
                }
            }
            return s;
        }
    return s;  // a module identifier: not hashable
}

// One pipeline after the layer noted it (pd.t.pipes holds its writer bits). Under mu.
void note_one(PDev& pd, PipeOwn& po, VkPipeline p, uint32_t kind, std::vector<PipeOwn::Stage> st, std::vector<std::vector<PoSpec>> specs, bool spec_bad,
              const VkPipelineLibraryCreateInfoKHR* li) {
    std::vector<uint64_t> libs;
    uint8_t sm = 0;  // stores= of this pipeline: the union over its stages and libraries; what is not known is kStoresAll
    for (uint32_t i = 0; li && i < li->libraryCount; ++i) {
        auto it = po.pipes.find(handle_key(li->pLibraries[i]));
        libs.push_back(it == po.pipes.end() ? 0 : it->second.hash);
        sm |= it == po.pipes.end() ? kStoresAll : it->second.stores;
    }
    for (const PipeOwn::Stage& s : st) sm |= s.stores;
    if (st.empty() && !(li && li->libraryCount)) sm = kStoresAll;
    std::vector<PoStage> hs;
    for (size_t i = 0; i < st.size(); ++i) {
        PoStage x;
        x.stage = st[i].stage;
        x.entry = st[i].entry;
        x.module = st[i].module;
        x.spec = std::move(specs[i]);
        x.spec_bad = spec_bad;
        hs.push_back(std::move(x));
    }
    const uint64_t h = pipe_hash(kind, std::move(hs), libs);
    const uint32_t v = pd.t.pipes.get(handle_key(p));
    const bool writer = !v || (v & (kPipeWrites | kPipeClassW));
    PipeOwn::PInfo& pi = po.pipes[handle_key(p)];
    pi = PipeOwn::PInfo{};
    pi.hash = h;
    pi.writer = writer;
    pi.stores = sm;
    pi.kind = kind;
    if (h && v) {  // WDB_PAIR_IMG_OWNER: the demotion bit, once per pipeline (a pipeline the layer did not note, v == 0, stays unknown)
        const bool dem = po.img_own.count(h) != 0;
        if (dem) {
            pd.t.pipes.add(handle_key(p), kPipeImgOwn);
            ++po.c_img_own;
            po.img_matched.insert(h);
            pd.c.img_own_pipes.fetch_add(1, std::memory_order_relaxed);
        }
        if (po.img_diag) {
            PipeOwn::ImgInfo& ii = po.imgs[h];
            ii.kind = kind;
            ii.stores = sm;
            ii.demoted = dem;
            ++ii.pipes;
        }
    }
    if (h && po.named.count(h)) {
        po.matched.insert(h);
        ++po.c_matched;
    }
    if (!writer) return;
    ++po.c_writers;
    if (!h) {
        ++po.c_unhashed_w;
        return;
    }
    PipeOwn::HInfo& hi = po.hashes[h];
    ++hi.pipes;
    if (hi.stages.empty()) {
        hi.kind = kind;
        hi.stores = sm;
        hi.stages = std::move(st);
    }
}

template <class CI>
void note_pipes_po(PDev& pd, uint32_t n, const CI* ci, const VkPipeline* out) {
    PipeOwn& po = *pd.po;
    std::lock_guard<std::mutex> lk(po.mu);
    for (uint32_t i = 0; i < n; ++i) {
        if (!out[i]) continue;
        const uint32_t pv = pd.t.pipes.get(handle_key(out[i]));
        const bool wr = !pv || (pv & (kPipeWrites | kPipeClassW));
        std::vector<PipeOwn::Stage> st;
        std::vector<std::vector<PoSpec>> specs;
        bool spec_bad = false;
        auto one = [&](const VkPipelineShaderStageCreateInfo& s) {
            std::vector<PoSpec> sp;
            bool ok = true;
            st.push_back(stage_of(po, s, sp, ok, wr));
            specs.push_back(std::move(sp));
            if (!ok) spec_bad = true;
        };
        uint32_t kind = kPoGraphics;
        if constexpr (std::is_same_v<CI, VkComputePipelineCreateInfo>) {
            kind = kPoCompute;
            one(ci[i].stage);
        } else {
            for (uint32_t s = 0; s < ci[i].stageCount && ci[i].pStages; ++s) one(ci[i].pStages[s]);
        }
        const VkPipelineLibraryCreateInfoKHR* li = nullptr;
        for (auto* x = static_cast<const VkBaseInStructure*>(ci[i].pNext); x; x = x->pNext)
            if (x->sType == VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR) li = reinterpret_cast<const VkPipelineLibraryCreateInfoKHR*>(x);
        note_one(pd, po, out[i], kind, std::move(st), std::move(specs), spec_bad, li);
    }
}

double per(uint64_t v, double fr) { return static_cast<double>(v) / fr; }

std::string set_str(const std::vector<uint64_t>& v, size_t cap) {
    std::string s;
    for (size_t i = 0; i < v.size() && i < cap; ++i) s += (i ? "+" : "") + hash_str(v[i]);
    if (v.size() > cap) s += "+...";
    return s.empty() ? "-" : s;
}

// Under mu: the SPIR-V of the queued hashes into spv_dir (bounded), then the descriptions.
void flush_locked(PDev& pd, PipeOwn& po) {
    for (uint64_t h : po.desc_q) {
        auto it = po.hashes.find(h);
        if (it == po.hashes.end() || it->second.described) continue;
        PipeOwn::HInfo& hi = it->second;
        hi.described = true;
        std::string st;
        char b[96];
        for (const PipeOwn::Stage& s : hi.stages) {
            std::snprintf(b, sizeof b, " st=%s:%s:mod=%s:words=%u:", stage_name(s.stage), s.entry.empty() ? "-" : s.entry.c_str(),
                          hash_str(s.module).c_str(), s.words);
            st += b;
            st += s.desc.empty() ? "nodesc" : s.desc;
        }
        WDB_LOG_INFO("PAIR_PIPEHASH dev=D%u hash=%s kind=%s pipes=%u class=%s why=%s first_frame=%" PRIu64 " first_list=q%u.%u#%u list_dispatches=%u stages=%zu%s stores=%s",
                     pd.index, hash_str(h).c_str(), hi.kind == kPoCompute ? "compute" : "graphics", hi.pipes,
                     hi.cls == VK_PAIR_CLASS_OWNER_WDB ? "owner" : "both", to_string(hi.why), hi.first_frame, hi.first_q >> 8, hi.first_q & 0xff,
                     hi.first_pos, hi.first_ndisp, hi.stages.size(), st.c_str(), stores_str(hi.stores).c_str());
    }
    po.desc_q.clear();
    for (uint64_t h : po.img_q) {  // WDB_PAIR_IMG_OWNER naming: every graphics / compute pipeline at its first use (same fields, then imgpipe=1 bp= demoted=)
        const PipeOwn::ImgInfo& ii = po.imgs[h];
        WDB_LOG_INFO("PAIR_PIPEHASH dev=D%u hash=%s kind=%s pipes=%u class=- why=- first_frame=%" PRIu64 " first_list=- list_dispatches=0 stages=0 imgpipe=1 bp=%s demoted=%d stores=%s",
                     pd.index, hash_str(h).c_str(), ii.kind == kPoCompute ? "compute" : "graphics", ii.pipes, ii.first_frame,
                     ii.kind == kPoCompute ? "compute" : "graphics", ii.demoted ? 1 : 0, stores_str(ii.stores).c_str());
    }
    po.img_q.clear();
    if (po.dump_q.empty()) return;
    if (po.spv_dir.empty()) {
        po.spv_lost += po.dump_q.size();
        po.dump_q.clear();
        return;
    }
    if (!po.dir_made) {
        po.dir_made = true;
        if (::mkdir(po.spv_dir.c_str(), 0755) != 0 && errno != EEXIST) {
            WDB_LOG_WARN("PAIR_SPV dev=D%u mkdir %s failed (errno %d): no dump", pd.index, po.spv_dir.c_str(), errno);
            po.spv_dir.clear();
            po.spv_lost += po.dump_q.size();
            po.dump_q.clear();
            return;
        }
    }
    for (uint64_t h : po.dump_q) {
        auto it = po.hashes.find(h);
        if (it == po.hashes.end() || it->second.dumped) continue;
        PipeOwn::HInfo& hi = it->second;
        hi.dumped = true;
        for (PipeOwn::Stage& s : hi.stages) {
            if (!s.code) {
                ++po.spv_lost;
                continue;
            }
            const uint64_t bytes = s.code->size() * 4;
            if (!spv_fits(po.spv_files, po.spv_bytes, bytes)) {
                ++po.spv_cap;
                continue;
            }
            const std::string path = po.spv_dir + "/" + hash_str(h) + "." + stage_name(s.stage) + ".spv";
            if (::access(path.c_str(), F_OK) == 0) {  // another device / process of this run wrote it
                ++po.spv_exist;
                s.code.reset();
                continue;
            }
            FILE* f = std::fopen(path.c_str(), "wb");
            if (!f || std::fwrite(s.code->data(), 4, s.code->size(), f) != s.code->size()) {
                ++po.spv_fail;
            } else {
                ++po.spv_files;
                po.spv_bytes += bytes;
            }
            if (f) std::fclose(f);
            s.code.reset();
        }
    }
    po.dump_q.clear();
}

}  // namespace

// ---- device ------------------------------------------------------------------------------------------------------------------------
void po_init(PDev& pd, const PInst& pi, const PoDevIn& din, const PoList& owner, const PoList& keep, const char* refused) {
    const bool use = (din.owner_set || din.keep_set) && !refused;
    const bool imgown = !pd.img_owner_v.empty();  // WDB_PAIR_IMG_OWNER (P3): hashing at pipeline creation only
    if (!pd.paired || (!use && !pi.po_diag && !pi.po_spv && !imgown)) return;
    auto* po = new PipeOwn;
    po->active = use;
    po->diag = pi.po_diag;
    po->spv = pi.po_spv;
    if (use) {
        for (uint64_t h : keep.hashes) {
            po->keep_v.push_back(h);
            po->keep.insert(h);
        }
        for (uint64_t h : owner.hashes) {
            po->named_v.push_back(h);
            po->named.insert(h);
        }
    }
    for (uint64_t h : pd.img_owner_v) {
        po->img_own.insert(h);
        po->img_own_v.push_back(h);
    }
    po->img_diag = pi.po_diag && pd.img_both;
    po->big_min = pi.po_big_min;
    if (std::optional<PoTs> t = parse_po_ts(pi.po_big_ts)) po->big_ts = *t;
    if (po->spv) {
        po->spv_dir = po_spv_dir(log::file_path());  // L19-9: "" without a log file or without a directory in its path (never "./spv")
        if (po->spv_dir.empty())
            WDB_LOG_WARN("PAIR_SPV dev=D%u no dump: the layer's log path '%s' has no directory (WDB_PAIR_DIAG_SPV writes only under the log's "
                         "directory); every file is counted lost",
                         pd.index, log::file_path().c_str());
    }
    pd.po_draws = po->diag || po->spv;  // L19-5
    pd.po_rec = use || po->diag || po->spv;  // (IMG_OWNER alone: only the hash at creation; no record-path hook, no dispatch intercept)
    pd.po = po;
}

void po_destroy(PDev& pd) {
    delete pd.po;
    pd.po = nullptr;
    pd.po_draws = false;
    pd.po_rec = false;
}

// ---- objects -----------------------------------------------------------------------------------------------------------------------
void po_module(PDev& pd, VkShaderModule m, const uint32_t* code, size_t bytes, bool writes) {
    PipeOwn& po = *pd.po;
    const uint64_t h = spv_hash(code, bytes);
    std::string desc = writes && po.diag && code ? module_desc(code, bytes) : std::string();
    const uint8_t stores = po.diag && code ? stores_mask(mirror::spirv::scan_stores(code, bytes / 4)) : kStoresAll;  // P4-DIAG S: once per module
    std::lock_guard<std::mutex> lk(po.mu);
    PipeOwn::Mod& x = po.mods[handle_key(m)];
    x = PipeOwn::Mod{};
    x.hash = h;
    x.words = static_cast<uint32_t>(bytes / 4);
    x.writes = writes;
    x.stores = stores;
    x.desc = std::move(desc);
    if (writes && po.spv && code) {
        if (po.retained + bytes <= kSpvRetainMax) {
            x.code = std::make_shared<const std::vector<uint32_t>>(code, code + bytes / 4);
            po.retained += bytes;
        } else {
            ++po.unretained;
        }
    }
}
void po_module_gone(PDev& pd, VkShaderModule m) {
    std::lock_guard<std::mutex> lk(pd.po->mu);
    pd.po->mods.erase(handle_key(m));
}
void po_pipes(PDev& pd, uint32_t n, const VkGraphicsPipelineCreateInfo* ci, const VkPipeline* out) {
    if (ci && out) note_pipes_po(pd, n, ci, out);
}
void po_pipes(PDev& pd, uint32_t n, const VkComputePipelineCreateInfo* ci, const VkPipeline* out) {
    if (ci && out) note_pipes_po(pd, n, ci, out);
}
void po_pipe_gone(PDev& pd, VkPipeline p) {
    std::lock_guard<std::mutex> lk(pd.po->mu);
    pd.po->pipes.erase(handle_key(p));
}

uint64_t po_hash_of(const PDev& pd, uint64_t pipe_key) {
    if (!pd.po) return 0;
    std::lock_guard<std::mutex> lk(pd.po->mu);
    auto it = pd.po->pipes.find(pipe_key);
    return it == pd.po->pipes.end() ? 0 : it->second.hash;
}

// The class handed to the driver for one new pipeline (split_pipes; `cls` = today's class). Marks kPipeOwnF when the knob forced OWNER.
uint32_t po_class(PDev& pd, VkPipeline p, uint32_t bits, uint32_t cls) {
    PipeOwn& po = *pd.po;
    PoIn in;
    in.active = po.active;
    in.cls = cls;
    in.rt = (bits & kPipeRt) != 0;
    {
        std::lock_guard<std::mutex> lk(po.mu);
        auto it = po.pipes.find(handle_key(p));
        in.hash = it == po.pipes.end() ? 0 : it->second.hash;
        in.named = in.hash && po.named.count(in.hash);
        in.kept = in.hash && po.keep.count(in.hash);
        const PoOut o = pipe_owner_class(in);
        if (po.active) {
            if (o.why == PoWhy::Forced) ++po.c_forced;
            else if (o.why == PoWhy::Kept) ++po.c_kept;
            else if (o.why == PoWhy::Already) ++po.c_already;
            else if (o.why == PoWhy::Rt) ++po.c_rt;
        }
        if (it != po.pipes.end()) {
            it->second.forced = o.why == PoWhy::Forced;
            auto hit2 = in.hash ? po.hashes.find(in.hash) : po.hashes.end();
            if (hit2 != po.hashes.end()) {
                hit2->second.why = o.why;
                hit2->second.cls = o.cls;
            }
        }
        if (o.why == PoWhy::Forced) pd.t.pipes.add(handle_key(p), kPipeOwnF);
        return o.cls;
    }
}

// ---- record path (no lock) -------------------------------------------------------------------------------------------------------
void po_bind(PDev& pd, PCb& cb, VkPipelineBindPoint bp, VkPipeline p, uint32_t bits) {
    const int i = bp == VK_PIPELINE_BIND_POINT_COMPUTE ? 1 : bp == VK_PIPELINE_BIND_POINT_GRAPHICS ? 0 : -1;
    if (i < 0) return;
    if (!cb.po) {
        cb.po = std::make_unique<PoCb>();
        if (pd.po->img_diag) cb.po->img.reserve(64);  // (grows to kImgCap at most; DIAG_PIPES only)
    }
    PoCb& q = *cb.po;
    if (pd.po->img_diag) {  // WDB_PAIR_DIAG_PIPES under WDB_PAIR_IMG_BOTH=all: every graphics / compute pipeline bound (at bind time, not per draw)
        const uint64_t k = handle_key(p);
        if (std::find(q.img.begin(), q.img.end(), k) == q.img.end()) {
            if (q.img.size() < kImgCap) q.img.push_back(k);
            else ++q.img_over;  // visible in PAIR_STATS img_over
        }
    }
    const bool writer = !bits || (bits & (kPipeWrites | kPipeClassW));
    if (!writer) {
        q.cur[i] = -1;
        return;
    }
    const uint64_t k = handle_key(p);
    for (size_t j = 0; j < q.e.size(); ++j)
        if (q.e[j].pipe == k) {
            q.cur[i] = static_cast<int>(j);
            return;
        }
    if (q.e.size() >= 64) {
        ++q.over;
        q.cur[i] = -1;
        return;
    }
    PoCb::E e;
    e.pipe = k;
    e.forced = (bits & kPipeOwnF) != 0;
    q.e.push_back(e);
    q.cur[i] = static_cast<int>(q.e.size() - 1);
}

// ---- submit ------------------------------------------------------------------------------------------------------------------------
void po_submit(PDev& pd, const PQueue& pq, Phase ph, const PCb& cb, const Place& pl) {
    if (!cb.po) return;
    PipeOwn& po = *pd.po;
    if (cb.po->img_over) pd.c.img_over.fetch_add(cb.po->img_over, std::memory_order_relaxed);
    if (po.img_diag && ph == Phase::Frame && !cb.po->img.empty()) {  // frames in which each pipeline was bound (PAIR_PIPEUSE imgpipe=1)
        const uint64_t fnow = pd.frame.load(std::memory_order_relaxed);
        std::lock_guard<std::mutex> lk(po.mu);
        for (uint64_t k : cb.po->img) {
            auto pit = po.pipes.find(k);
            if (pit == po.pipes.end() || !pit->second.hash) continue;
            auto iit = po.imgs.find(pit->second.hash);
            if (iit == po.imgs.end()) continue;
            PipeOwn::ImgInfo& ii = iit->second;
            if (!ii.used) {
                ii.used = true;
                ii.first_frame = fnow;
                ii.last_frame = fnow;
                ii.frames = 1;
                po.img_q.push_back(pit->second.hash);
            } else if (ii.last_frame != fnow) {
                ii.last_frame = fnow;
                ++ii.frames;
            }
        }
    }
    if (cb.po->e.empty() && !cb.po->over) return;
    // without the diagnostics only the forced pipelines are counted: a list without one takes no lock (the knob's cost in the game)
    const bool naming = po.diag || po.spv;
    if (!naming) {
        bool any = false;
        for (const PoCb::E& e : cb.po->e) any = any || e.forced;
        if (!any) return;
    }
    const bool frame = ph == Phase::Frame, both = pl.run == Run::Both;
    const bool big = po_big(cb.ndisp, (cb.flags & kPcTs) != 0, po.big_min, po.big_ts);
    const PoUse u = po_use(frame, both, pl.split, big);
    const size_t ui = static_cast<size_t>(u);
    const uint64_t fnow = pd.frame.load(std::memory_order_relaxed);
    std::lock_guard<std::mutex> lk(po.mu);
    ++po.po_cbs;
    po.po_over += cb.po->over;
    const uint32_t qk = (pq.family << 8) | (pq.index & 0xff);
    uint32_t pos = 0;
    if (frame && both) {
        auto& qp = po.qpos[qk];
        if (qp.first != fnow) qp = {fnow, 0};
        pos = qp.second++;
    }
    bool forced_here = false, cross_here = false;
    for (const PoCb::E& e : cb.po->e) {
        if (!naming && !e.forced) continue;
        auto pit = po.pipes.find(e.pipe);
        const uint64_t h = pit == po.pipes.end() ? 0 : pit->second.hash;
        if (h) {
            auto hit2 = po.hashes.find(h);
            if (hit2 != po.hashes.end()) {
                PipeOwn::HInfo& hi = hit2->second;
                ++hi.lists[ui];
                hi.draws[ui] += e.draws;
                hi.disp[ui] += e.disp;
                hi.ind[ui] += e.ind;
                if (po_flip(frame, both, cb.split_rb.valid, cb.split_rb.split, cb.split_rb.reason)) hi.flip = true;
                if (frame && both) {
                    const uint64_t wk = (static_cast<uint64_t>(qk) << 16) | pos;
                    auto w = hi.where.find(wk);
                    if (w != hi.where.end()) ++w->second;
                    else if (hi.where.size() < 8) hi.where[wk] = 1;
                    else ++hi.where_other;
                    if (!hi.desc_queued) {
                        hi.desc_queued = true;
                        hi.first_frame = fnow;
                        hi.first_q = qk;
                        hi.first_pos = pos;
                        hi.first_ndisp = cb.ndisp;
                        if (po.diag) po.desc_q.push_back(h);
                    }
                    if (po.spv && !hi.dump_queued) {
                        hi.dump_queued = true;
                        po.dump_q.push_back(h);
                    }
                }
            }
        }
        if (!e.forced) continue;
        forced_here = true;
        const uint64_t work = static_cast<uint64_t>(e.draws) + e.disp;
        if (frame && cb.split_rb.valid) {  // what PAIR_SUBLIST's owner_work moves by (the driver predicated these instead of running them BOTH)
            po.move_draw += e.draws;
            po.move_disp += e.disp;
        }
        switch (u) {
            case PoUse::BigSplit:
                po.skip_draw += e.draws;
                po.skip_disp += e.disp;
                po.big_work += work;
                break;
            case PoUse::OtherSplit:
                po.skip_draw += e.draws;
                po.skip_disp += e.disp;
                po.cross_work += work;
                cross_here = true;
                if (h) po.cross_hashes.insert(h);
                break;
            case PoUse::Whole: po.whole_work += work; break;
            default: po.one_work += work; break;
        }
    }
    if (forced_here && u == PoUse::BigSplit) ++po.big_lists;
    if (cross_here) ++po.cross_lists;
}

// ---- lines -------------------------------------------------------------------------------------------------------------------------
void po_log(PDev& pd, const char* why) {
    PipeOwn& po = *pd.po;
    const double fr = static_cast<double>(std::max<uint64_t>(pd.frame.load(), 1));
    std::lock_guard<std::mutex> lk(po.mu);
    flush_locked(pd, po);
    if (!po.img_own_v.empty() && !std::strcmp(why, "destroy")) {  // WDB_PAIR_IMG_OWNER: list entries no pipeline had
        std::vector<uint64_t> unused;
        for (uint64_t h : po.img_own_v)
            if (!po.img_matched.count(h)) unused.push_back(h);
        WDB_LOG_INFO("PAIR_IMGOWN dev=D%u why=%s promote=%d used=%zu listed=%zu matched_hashes=%zu matched_pipes=%" PRIu64 " unused=%zu:%s (WDB_PAIR_IMG_OWNER; promote=1: the list is WDB_PAIR_IMG_PROMOTE)", pd.index, why, pd.img_promote ? 1 : 0,
                     po.img_matched.size(), po.img_own_v.size(), po.img_matched.size(), po.c_img_own, unused.size(), set_str(unused, 64).c_str());
    }
    if (po.active) {
        std::vector<uint64_t> unused;
        for (uint64_t h : po.named_v)
            if (!po.matched.count(h)) unused.push_back(h);
        uint32_t keep_unnamed = 0;
        for (uint64_t h : po.keep_v)
            if (!po.named.count(h)) ++keep_unnamed;
        std::vector<uint64_t> cross(po.cross_hashes.begin(), po.cross_hashes.end());
        std::sort(cross.begin(), cross.end());
        WDB_LOG_INFO("PAIR_PIPEOWN dev=D%u why=%s frames=%.0f named=%zu keep=%zu keep_unnamed=%u matched=%" PRIu64 " matched_hashes=%zu forced=%" PRIu64
                     " kept=%" PRIu64 " already_owner=%" PRIu64 " rt=%" PRIu64 " unused=%zu:%s writers=%" PRIu64 " unhashed_writers=%" PRIu64
                     " move_disp_f=%.2f move_draw_f=%.2f skip_disp_f=%.2f skip_draw_f=%.2f big_lists_f=%.3f big_work_f=%.2f cross_pipes=%zu:%s"
                     " cross_lists_f=%.3f cross_work_f=%.2f whole_work_f=%.2f one_work_f=%.2f lists=%" PRIu64 " over=%" PRIu64
                     " (round 19: named pipelines handed OWNER; move_* = what PAIR_SUBLIST owner_work_f gains and both_work_f loses; skip_* = "
                     "work the other card skips in split both-card lists; cross = forced pipelines bound in a split list that is not the big list)",
                     pd.index, why, fr, po.named_v.size(), po.keep_v.size(), keep_unnamed, po.c_matched, po.matched.size(), po.c_forced, po.c_kept,
                     po.c_already, po.c_rt, unused.size(), set_str(unused, 64).c_str(), po.c_writers, po.c_unhashed_w, per(po.move_disp, fr),
                     per(po.move_draw, fr), per(po.skip_disp, fr), per(po.skip_draw, fr), per(po.big_lists, fr), per(po.big_work, fr), cross.size(),
                     set_str(cross, 16).c_str(), per(po.cross_lists, fr), per(po.cross_work, fr), per(po.whole_work, fr), per(po.one_work, fr), po.po_cbs,
                     po.po_over);
    }
    if (po.diag) {
        std::vector<uint64_t> big, crossd, other, flips;
        for (const auto& [h, hi] : po.hashes) {
            const PoSet k = po_set(hi.lists[0], hi.lists[1], hi.flip);  // L19-1: a flip-exposed hash is cross (or other), never big
            if (k == PoSet::Big) big.push_back(h);
            else if (k == PoSet::Cross) crossd.push_back(h);
            else if (k == PoSet::Other) other.push_back(h);
            if (hi.flip) flips.push_back(h);
        }
        std::sort(flips.begin(), flips.end());
        auto bywork = [&](std::vector<uint64_t>& v, size_t ui) {
            std::sort(v.begin(), v.end(), [&](uint64_t a, uint64_t b) {
                const auto& x = po.hashes[a];
                const auto& y = po.hashes[b];
                const uint64_t wx = x.draws[ui] + x.disp[ui], wy = y.draws[ui] + y.disp[ui];
                return wx != wy ? wx > wy : a < b;
            });
        };
        bywork(big, 0);
        bywork(crossd, 0);
        bywork(other, 1);
        WDB_LOG_INFO("PAIR_PIPESET dev=D%u why=%s frames=%.0f big_min=%u big_ts=%s big=%zu:%s cross=%zu:%s other_split=%zu:%s flip=%zu:%s (round 19: buffer-writing "
                     "pipelines bound in split both-card lists of the big list's shape and in no other split list (a value for WDB_PAIR_PIPE_OWNER), "
                     "in both kinds, only in other split lists; by work. 19b: flip = also bound in a both-card list left whole for want of OWNER "
                     "work, which the knob would split: counted as another split list)",
                     pd.index, why, fr, po.big_min, to_string(po.big_ts), big.size(), set_str(big, 64).c_str(), crossd.size(), set_str(crossd, 64).c_str(),
                     other.size(), set_str(other, 16).c_str(), flips.size(), set_str(flips, 16).c_str());
        if (++po.intervals % 10 == 0 || !std::strcmp(why, "destroy")) {
            std::vector<std::pair<uint64_t, uint64_t>> v;  // (work in both-card frame lists, hash)
            for (const auto& [h, hi] : po.hashes) {
                uint64_t w = 0;
                for (size_t k = 0; k < 3; ++k) w += hi.draws[k] + hi.disp[k];
                if (hi.lists[0] + hi.lists[1] + hi.lists[2]) v.push_back({w, h});
            }
            std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.first != b.first ? a.first > b.first : a.second < b.second; });
            for (size_t i = 0; i < v.size() && i < 64; ++i) {
                const PipeOwn::HInfo& hi = po.hashes[v[i].second];
                std::string where;
                char b[48];
                for (const auto& [wk, cnt] : hi.where) {
                    std::snprintf(b, sizeof b, "%sq%u.%u#%u:%.2f", where.empty() ? "" : ",", static_cast<uint32_t>(wk >> 24),
                                  static_cast<uint32_t>((wk >> 16) & 0xff), static_cast<uint32_t>(wk & 0xffff), per(cnt, fr));
                    where += b;
                }
                if (hi.where_other) {
                    std::snprintf(b, sizeof b, ",elsewhere:%.2f", per(hi.where_other, fr));
                    where += b;
                }
                WDB_LOG_INFO("PAIR_PIPEUSE dev=D%u why=%s frames=%.0f hash=%s class=%s big_lists_f=%.3f big_disp_f=%.2f big_draws_f=%.2f other_lists_f=%.3f "
                             "other_disp_f=%.2f other_draws_f=%.2f whole_lists_f=%.3f whole_disp_f=%.2f whole_draws_f=%.2f one_lists_f=%.3f one_disp_f=%.2f "
                             "one_draws_f=%.2f indirect_f=%.2f/%.2f/%.2f/%.2f where=%s",
                             pd.index, why, fr, hash_str(v[i].second).c_str(), hi.cls == VK_PAIR_CLASS_OWNER_WDB ? "owner" : "both", per(hi.lists[0], fr),
                             per(hi.disp[0], fr), per(hi.draws[0], fr), per(hi.lists[1], fr), per(hi.disp[1], fr), per(hi.draws[1], fr), per(hi.lists[2], fr),
                             per(hi.disp[2], fr), per(hi.draws[2], fr), per(hi.lists[3], fr), per(hi.disp[3], fr), per(hi.draws[3], fr),
                             per(hi.ind[0], fr), per(hi.ind[1], fr), per(hi.ind[2], fr), per(hi.ind[3], fr), where.empty() ? "-" : where.c_str());
            }
        }
    }
    if (po.img_diag && (po.intervals % 10 == 0 || !std::strcmp(why, "destroy"))) {  // (the counter was advanced above under diag)
        std::vector<std::pair<uint64_t, uint64_t>> v;  // (frames bound, hash)
        for (const auto& [h, ii] : po.imgs)
            if (ii.used) v.push_back({ii.frames, h});
        std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.first != b.first ? a.first > b.first : a.second < b.second; });
        for (size_t i = 0; i < v.size() && i < 256; ++i) {
            const PipeOwn::ImgInfo& ii = po.imgs[v[i].second];
            WDB_LOG_INFO("PAIR_PIPEUSE dev=D%u why=%s frames=%.0f hash=%s class=- big_lists_f=0.000 big_disp_f=0.00 big_draws_f=0.00 other_lists_f=0.000 "
                         "other_disp_f=0.00 other_draws_f=0.00 whole_lists_f=0.000 whole_disp_f=0.00 whole_draws_f=0.00 one_lists_f=0.000 one_disp_f=0.00 "
                         "one_draws_f=0.00 indirect_f=0.00/0.00/0.00/0.00 where=- imgpipe=1 bp=%s demoted=%d frames_bound=%" PRIu64 " frames_bound_f=%.3f",
                         pd.index, why, fr, hash_str(v[i].second).c_str(), ii.kind == kPoCompute ? "compute" : "graphics", ii.demoted ? 1 : 0, ii.frames,
                         per(ii.frames, fr));
        }
    }
    if (po.spv)
        WDB_LOG_INFO("PAIR_SPV dev=D%u why=%s dir=%s files=%u bytes=%" PRIu64 " cap_files=%u cap_bytes=%" PRIu64 " skipped_cap=%" PRIu64 " lost=%" PRIu64
                     " exist=%" PRIu64 " fail=%" PRIu64 " retained_MiB=%.1f unretained=%" PRIu64,
                     pd.index, why, po.spv_dir.empty() ? "NONE(no log directory)" : po.spv_dir.c_str(), po.spv_files, po.spv_bytes, kSpvMaxFiles, kSpvMaxBytes,
                     po.spv_cap, po.spv_lost, po.spv_exist, po.spv_fail, static_cast<double>(po.retained) / 1048576.0, po.unretained);
}

}  // namespace wdb::pair
