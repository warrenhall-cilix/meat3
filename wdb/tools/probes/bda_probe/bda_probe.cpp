// bda_probe: does cross-device buffer-device-address capture/replay give identical addresses on card B?
//
// Allocations are made on A with capture/replay flags, then replayed on B with A's opaque addresses, using a
// realistic mixed-size / interleaved-free pattern, with B-native driver-internal allocations in between.
// Replayed addresses are proven by a compute shader on B that reads through the raw 64-bit address.
// Verdict line: BDA_PROBE_VERDICT=pass|fail.
#include <cstdio>
#include <cstdlib>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

#include "logic.h"
#include "report.h"
#include "shaders.h"
#include "vkh.h"

using namespace wdbt;

namespace {

constexpr const char* kVerdictKey = "BDA_PROBE_VERDICT";
constexpr uint64_t kMinBudget = 32 * MiB;  // below this a scenario is skipped rather than run starved

struct Scenario {
    const char* name;
    VkMemoryPropertyFlags req, forbid, prefer;
    bool cpu_fill;  // host-visible: fill the sampled words through a CPU mapping, else vkCmdUpdateBuffer
};

const Scenario kScenarios[] = {
    {"devlocal", VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, 0, false},
    {"rebar", VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, 0,
     VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, true},
    {"hostvis", VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
     VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0, true},
};

struct Opts {
    uint32_t count = 5000;
    uint64_t seed = 0;
    uint64_t budget = 6 * GiB;
    uint64_t verify_max = 64 * MiB;
    uint32_t verify_min = 500;
    double noise_prob = 0.5;
    bool native_first = true;
    bool smoke = false;  // no capture/replay: exercises the code paths on drivers without it
    std::string scenarios;  // empty = all
};

// ---- B-native noise: allocations the driver makes for itself ----------------------------------

class Noise {
public:
    static constexpr int kKinds = 7;
    Noise(Device& d, Rng& rng) : d_(d), rng_(rng) {}

    static const char* kind_name(int k) {
        static const char* n[kKinds] = {"buffer", "native_bda", "image", "descriptor_pool", "pipeline", "cmd_pool",
                                        "query_pool"};
        return k >= 0 && k < kKinds ? n[k] : "none";
    }

    int step(const Scenario& sc) {
        const int kind = static_cast<int>(rng_.below(kKinds));
        try {
            switch (kind) {
                case 0: plain_buffer(sc); break;
                case 1: native_bda(sc); break;
                case 2: image(); break;
                case 3: descriptor_pool(); break;
                case 4: pipeline(); break;
                case 5: cmd_pool(); break;
                default: query_pool(); break;
            }
        } catch (const VkFail&) {
            // Best effort: noise failing (e.g. out of memory) is not a replay result.
        }
        return kind;
    }
    void drain() {
        ring_.clear();
        pipes_.clear();
    }

private:
    void keep(Buffer&& b) {
        ring_.push_back(std::move(b));
        if (ring_.size() > 24) ring_.erase(ring_.begin());
    }
    void plain_buffer(const Scenario& sc) {
        BufferSpec s;
        s.size = (rng_.range(1, 8192)) * 4 * KiB;
        s.usage |= VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
        s.req = sc.req; s.forbid = sc.forbid; s.prefer = sc.prefer;
        Buffer b;
        const char* st;
        if (create_buffer(d_, s, &b, &st) == VK_SUCCESS && rng_.chance(0.5)) keep(std::move(b));
    }
    void native_bda(const Scenario& sc) {  // BDA without capture/replay: gets a driver-chosen address
        BufferSpec s;
        s.size = static_cast<uint64_t>(rng_.log_uniform(64.0 * 1024, 16.0 * 1024 * 1024)) / 4096 * 4096 + 4096;
        s.bda = true;
        s.req = sc.req; s.forbid = sc.forbid; s.prefer = sc.prefer;
        Buffer b;
        const char* st;
        if (create_buffer(d_, s, &b, &st) == VK_SUCCESS) keep(std::move(b));
    }
    void image() {
        auto ii = sinit<VkImageCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO);
        ii.imageType = VK_IMAGE_TYPE_2D;
        ii.format = VK_FORMAT_R8G8B8A8_UNORM;
        ii.extent = {static_cast<uint32_t>(rng_.range(1, 32) * 64), static_cast<uint32_t>(rng_.range(1, 32) * 64), 1};
        ii.mipLevels = 1;
        ii.arrayLayers = 1;
        ii.samples = VK_SAMPLE_COUNT_1_BIT;
        ii.tiling = VK_IMAGE_TILING_OPTIMAL;
        ii.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        ii.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VkImage img = VK_NULL_HANDLE;
        WDBT_VK(vkf.vkCreateImage(d_.dev, &ii, nullptr, &img));
        VkMemoryRequirements mr{};
        vkf.vkGetImageMemoryRequirements(d_.dev, img, &mr);
        const int t = d_.find_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
        VkDeviceMemory mem = VK_NULL_HANDLE;
        if (t >= 0) {
            auto ai = sinit<VkMemoryAllocateInfo>(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);
            ai.allocationSize = mr.size;
            ai.memoryTypeIndex = static_cast<uint32_t>(t);
            if (vkf.vkAllocateMemory(d_.dev, &ai, nullptr, &mem) == VK_SUCCESS) {
                vkf.vkBindImageMemory(d_.dev, img, mem, 0);
                vkf.vkFreeMemory(d_.dev, mem, nullptr);
            }
        }
        vkf.vkDestroyImage(d_.dev, img, nullptr);
    }
    void descriptor_pool() {
        VkDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 64};
        auto pi = sinit<VkDescriptorPoolCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO);
        pi.maxSets = 16;
        pi.poolSizeCount = 1;
        pi.pPoolSizes = &ps;
        VkDescriptorPool dp = VK_NULL_HANDLE;
        WDBT_VK(vkf.vkCreateDescriptorPool(d_.dev, &pi, nullptr, &dp));
        vkf.vkDestroyDescriptorPool(d_.dev, dp, nullptr);
    }
    void pipeline() {
        auto p = std::make_unique<ComputePipe>();
        const Spirv sp = spv_bda_read();
        make_compute_pipe(d_, sp.data, sp.bytes, kShaderPcBytes, p.get());
        pipes_.push_back(std::move(p));
        if (pipes_.size() > 4) pipes_.erase(pipes_.begin());
    }
    void cmd_pool() {
        auto pi = sinit<VkCommandPoolCreateInfo>(VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO);
        pi.queueFamilyIndex = d_.qfam;
        VkCommandPool cp = VK_NULL_HANDLE;
        WDBT_VK(vkf.vkCreateCommandPool(d_.dev, &pi, nullptr, &cp));
        auto ai = sinit<VkCommandBufferAllocateInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO);
        ai.commandPool = cp;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 4;
        VkCommandBuffer cbs[4];
        vkf.vkAllocateCommandBuffers(d_.dev, &ai, cbs);
        vkf.vkDestroyCommandPool(d_.dev, cp, nullptr);
    }
    void query_pool() {
        auto qi = sinit<VkQueryPoolCreateInfo>(VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO);
        qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
        qi.queryCount = 128;
        VkQueryPool qp = VK_NULL_HANDLE;
        WDBT_VK(vkf.vkCreateQueryPool(d_.dev, &qi, nullptr, &qp));
        vkf.vkDestroyQueryPool(d_.dev, qp, nullptr);
    }

    Device& d_;
    Rng& rng_;
    std::vector<Buffer> ring_;
    std::vector<std::unique_ptr<ComputePipe>> pipes_;
};

// ---- Probe context ----------------------------------------------------------------------------

struct Ctx {
    Device* a;
    Device* b;
    ComputePipe pa, pb;
    Buffer res_a, res_b;  // host-visible, coherent, BDA: shader results
};

struct Pair {
    Buffer a, b;
    uint64_t size = 0;
};

struct RunResult {
    BdaCounts c;
    uint64_t skipped_oom = 0;
    uint64_t type_mismatch = 0;
    uint64_t noisy_attempts = 0, noisy_fail = 0, quiet_attempts = 0, quiet_fail = 0;
    uint64_t kind_attempts[Noise::kKinds] = {}, kind_fail[Noise::kKinds] = {};
    uint64_t verify_eligible = 0;
    uint32_t max_live = 0;
    double ms = 0;
    std::string first_failure;
};

void add_counts(BdaCounts* t, const BdaCounts& c) {
    t->attempts += c.attempts;
    t->invalid_opaque += c.invalid_opaque;
    t->other_errors += c.other_errors;
    t->mismatches += c.mismatches;
    t->verify_ok += c.verify_ok;
    t->verify_bad += c.verify_bad;
    t->inverse_ok += c.inverse_ok;
    t->inverse_bad += c.inverse_bad;
}

// Fills three words of `target` with id/offset-hash patterns, then has the shader on `d` read them back
// through the raw address and compares.
bool shader_check(Device& d, ComputePipe& pipe, Buffer& res, Buffer& target, uint32_t id, bool cpu_fill) {
    const uint64_t words = target.size / 4;
    const uint64_t idx[3] = {0, words / 2, words - 1};
    uint32_t expect[3];
    for (int i = 0; i < 3; ++i) expect[i] = pat_word(id, idx[i]);

    VkCommandBuffer cb = d.alloc_cb();
    if (cpu_fill) {
        auto* p = static_cast<uint32_t*>(target.map());
        for (int i = 0; i < 3; ++i) p[idx[i]] = expect[i];
        target.flush();
        target.unmap();
    }
    auto* r = static_cast<volatile uint32_t*>(res.map());
    for (int i = 0; i < 3; ++i) r[i] = 0xDEADBEEFu;
    d.begin(cb);
    if (!cpu_fill) {
        for (int i = 0; i < 3; ++i) vkf.vkCmdUpdateBuffer(cb, target.buf, idx[i] * 4, 4, &expect[i]);
        cmd_barrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
    }
    vkf.vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe.pipe);
    const ShaderPc pc{target.addr, res.addr, static_cast<uint32_t>(words), 0};
    vkf.vkCmdPushConstants(cb, pipe.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, kShaderPcBytes, &pc);
    vkf.vkCmdDispatch(cb, 1, 1, 1);
    cmd_barrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                VK_ACCESS_HOST_READ_BIT);
    d.end(cb);
    d.submit_wait(cb, "shader_check");
    d.free_cb(cb);
    res.invalidate();
    return r[0] == expect[0] && r[1] == expect[1] && r[2] == expect[2];
}

struct RunCfg {
    const Scenario* sc;
    const char* phase;
    bool b_first_free;
    bool verify;
    double noise_prob;
    uint32_t count;
    uint64_t seed;
    uint64_t budget;
};

void note_failure(RunResult& rr, const std::string& s) {
    if (rr.first_failure.empty()) rr.first_failure = s;
}

RunResult run_replay(Ctx& cx, const Opts& o, const RunCfg& cfg) {
    RunResult rr;
    rr.c.supported = true;
    const uint64_t t0 = now_ns();
    PlanParams pp;
    pp.count = cfg.count;
    pp.seed = cfg.seed;
    pp.budget = cfg.budget;
    const std::vector<PlanOp> plan = make_plan(pp);
    Rng rng(cfg.seed ^ 0x5bd1e995u);
    Noise noise(*cx.b, rng);
    std::vector<std::unique_ptr<Pair>> pairs(cfg.count);
    uint32_t live = 0;

    auto release = [&](Pair& p) {
        if (cfg.b_first_free) { p.b.destroy(); p.a.destroy(); }
        else { p.a.destroy(); p.b.destroy(); }
    };

    for (const PlanOp& op : plan) {
        if (op.kind == PlanOp::Free) {
            if (pairs[op.id]) { release(*pairs[op.id]); pairs[op.id].reset(); --live; }
            continue;
        }
        BufferSpec sa;
        sa.size = op.size;
        sa.usage |= VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
        sa.req = cfg.sc->req; sa.forbid = cfg.sc->forbid; sa.prefer = cfg.sc->prefer;
        sa.bda = true;
        sa.replay = !o.smoke;
        auto pr = std::make_unique<Pair>();
        pr->size = op.size;
        const char* st = "";
        VkResult r = create_buffer(*cx.a, sa, &pr->a, &st);
        if (r == VK_ERROR_OUT_OF_DEVICE_MEMORY || r == VK_ERROR_OUT_OF_HOST_MEMORY) { ++rr.skipped_oom; continue; }
        if (r != VK_SUCCESS) {
            ++rr.c.other_errors;
            note_failure(rr, std::string("A ") + st + " " + vk_result_name(r) + " size=" + std::to_string(op.size));
            continue;
        }

        int kind = -1;
        if (rng.chance(cfg.noise_prob)) kind = noise.step(*cfg.sc);

        BufferSpec sb = sa;
        sb.use_opaque = !o.smoke;
        sb.opaque_mem = pr->a.opaque_mem;
        sb.opaque_buf = pr->a.opaque_buf;
        ++rr.c.attempts;
        r = create_buffer(*cx.b, sb, &pr->b, &st);
        bool failed = false;
        if (r == VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS) {
            ++rr.c.invalid_opaque;
            failed = true;
            note_failure(rr, std::string("B replay ") + st + " INVALID_OPAQUE_CAPTURE_ADDRESS id=" +
                                 std::to_string(op.id) + " size=" + std::to_string(op.size) + " addr=0x" +
                                 [&] { char b[32]; std::snprintf(b, sizeof b, "%llx", static_cast<unsigned long long>(pr->a.addr)); return std::string(b); }());
        } else if (r != VK_SUCCESS) {
            ++rr.c.other_errors;
            failed = true;
            note_failure(rr, std::string("B replay ") + st + " " + vk_result_name(r) + " id=" + std::to_string(op.id));
        } else {
            if (!o.smoke && pr->b.addr != pr->a.addr) {
                ++rr.c.mismatches;
                failed = true;
                char b[96];
                std::snprintf(b, sizeof b, "A=0x%llx B=0x%llx", static_cast<unsigned long long>(pr->a.addr),
                              static_cast<unsigned long long>(pr->b.addr));
                note_failure(rr, std::string("address mismatch id=") + std::to_string(op.id) + " " + b);
            }
            if (pr->a.type != pr->b.type) ++rr.type_mismatch;
        }
        const int slot = kind < 0 ? Noise::kKinds : kind;
        if (kind >= 0) { ++rr.noisy_attempts; rr.noisy_fail += failed; }
        else { ++rr.quiet_attempts; rr.quiet_fail += failed; }
        if (slot < Noise::kKinds) { ++rr.kind_attempts[slot]; rr.kind_fail[slot] += failed; }

        if (op.size <= o.verify_max) {
            ++rr.verify_eligible;
            if (cfg.verify && pr->b.valid() && (o.smoke || pr->b.addr == pr->a.addr)) {
                const bool vb = shader_check(*cx.b, cx.pb, cx.res_b, pr->b, op.id, cfg.sc->cpu_fill);
                vb ? ++rr.c.verify_ok : ++rr.c.verify_bad;
                if (!vb) note_failure(rr, "shader read on B returned wrong data id=" + std::to_string(op.id));
            }
            if (cfg.verify) {
                const bool va = shader_check(*cx.a, cx.pa, cx.res_a, pr->a, op.id, cfg.sc->cpu_fill);
                va ? ++rr.c.inverse_ok : ++rr.c.inverse_bad;
                if (!va) note_failure(rr, "shader read on A returned wrong data id=" + std::to_string(op.id));
            }
        }
        pairs[op.id] = std::move(pr);
        ++live;
        rr.max_live = std::max(rr.max_live, live);
    }
    for (auto& p : pairs)
        if (p) release(*p);
    noise.drain();
    rr.ms = ns_to_ms(now_ns() - t0);
    return rr;
}

// B allocates lots of native BDA memory first, then replays.
RunResult run_native_first(Ctx& cx, const Opts& o, RunCfg cfg) {
    Rng rng(cfg.seed ^ 0xabcdefu);
    std::vector<Buffer> natives;
    // The natives and the replay set share the heap headroom the caller budgeted, so the replay set gets the rest.
    const uint64_t target = std::min<uint64_t>(cfg.budget / 4, 3 * GiB);
    cfg.budget -= target;
    uint64_t got = 0;
    while (got < target) {
        BufferSpec s;
        s.size = static_cast<uint64_t>(rng.log_uniform(1.0 * MiB, 64.0 * MiB)) / 4096 * 4096;
        s.bda = true;
        s.req = cfg.sc->req; s.forbid = cfg.sc->forbid; s.prefer = cfg.sc->prefer;
        Buffer b;
        const char* st;
        if (create_buffer(*cx.b, s, &b, &st) != VK_SUCCESS) break;
        got += s.size;
        natives.push_back(std::move(b));
    }
    Reporter::get().line("  native_first: B holds %zu native BDA allocations, %llu MiB", natives.size(),
                         static_cast<unsigned long long>(got / MiB));
    RunResult rr = run_replay(cx, o, cfg);
    natives.clear();
    return rr;
}

void emit_result(const std::string& prefix, const RunResult& rr) {
    Reporter& r = Reporter::get();
    r.kv_u(prefix + "_attempts", rr.c.attempts);
    r.kv_u(prefix + "_invalid_opaque", rr.c.invalid_opaque);
    r.kv_u(prefix + "_other_errors", rr.c.other_errors);
    r.kv_u(prefix + "_mismatches", rr.c.mismatches);
    r.kv_u(prefix + "_skipped_oom", rr.skipped_oom);
    r.kv_u(prefix + "_memtype_mismatch", rr.type_mismatch);
    r.kv_u(prefix + "_verify_eligible", rr.verify_eligible);
    r.kv_u(prefix + "_verify_ok", rr.c.verify_ok);
    r.kv_u(prefix + "_verify_bad", rr.c.verify_bad);
    r.kv_u(prefix + "_inverse_ok", rr.c.inverse_ok);
    r.kv_u(prefix + "_inverse_bad", rr.c.inverse_bad);
    r.kv_u(prefix + "_with_noise_attempts", rr.noisy_attempts);
    r.kv_u(prefix + "_with_noise_failures", rr.noisy_fail);
    r.kv_u(prefix + "_no_noise_attempts", rr.quiet_attempts);
    r.kv_u(prefix + "_no_noise_failures", rr.quiet_fail);
    for (int k = 0; k < Noise::kKinds; ++k)
        if (rr.kind_attempts[k])
            r.line("  failures after noise '%s': %llu / %llu", Noise::kind_name(k),
                   static_cast<unsigned long long>(rr.kind_fail[k]),
                   static_cast<unsigned long long>(rr.kind_attempts[k]));
    r.kv_u(prefix + "_max_live", rr.max_live);
    r.kv_d(prefix + "_ms", rr.ms, 1);
    if (!rr.first_failure.empty()) r.kv_s(prefix + "_first_failure", rr.first_failure);
}

bool same_counts(const RunResult& x, const RunResult& y) {
    return x.c.attempts == y.c.attempts && x.c.invalid_opaque == y.c.invalid_opaque &&
           x.c.other_errors == y.c.other_errors && x.c.mismatches == y.c.mismatches &&
           x.c.verify_bad == y.c.verify_bad && x.c.inverse_bad == y.c.inverse_bad;
}

bool scenario_wanted(const Opts& o, const char* name) {
    if (o.scenarios.empty()) return true;
    return ("," + o.scenarios + ",").find(std::string(",") + name + ",") != std::string::npos;
}

std::string finish(const Opts& o, BdaCounts t, const std::string& reason, const std::vector<ScenarioResult>& scs) {
    Reporter& r = Reporter::get();
    r.line("---- summary ----");
    for (const ScenarioResult& sc : scs) {
        r.kv_s("bda_" + sc.name + "_verdict", sc.status == "pass" ? "pass" : sc.status == "fail" ? "fail" : sc.status == "skip" ? "SKIP" : "not_run");
        if (!sc.why.empty()) r.kv_s("bda_" + sc.name + "_verdict_note", sc.why);
    }
    const std::string ofail = reason.empty() ? overall_failure(scs) : "";
    const bool pass = reason.empty() && ofail.empty() && bda_pass(t);
    r.kv_u("bda_total_attempts", t.attempts);
    r.kv_u("bda_total_invalid_opaque", t.invalid_opaque);
    r.kv_u("bda_total_other_errors", t.other_errors);
    r.kv_u("bda_total_mismatches", t.mismatches);
    r.kv_u("bda_total_verify_ok", t.verify_ok);
    r.kv_u("bda_total_verify_bad", t.verify_bad);
    r.kv_u("bda_total_inverse_ok", t.inverse_ok);
    r.kv_u("bda_total_inverse_bad", t.inverse_bad);
    if (t.attempts) {
        r.kv_d("bda_invalid_opaque_rate", static_cast<double>(t.invalid_opaque) / static_cast<double>(t.attempts), 6);
        r.kv_d("bda_mismatch_rate", static_cast<double>(t.mismatches) / static_cast<double>(t.attempts), 6);
    }
    if (pass && t.verify_ok < o.verify_min)
        r.line("WARN: only %llu shader verifications ran (wanted >= %u)", static_cast<unsigned long long>(t.verify_ok),
               o.verify_min);
    std::string why = reason.empty() ? ofail : reason;
    if (why.empty() && !pass) why = "replay failures, address mismatches or data mismatches (see counts)";
    r.kv_s(kVerdictKey, pass ? "pass" : "fail");
    if (!pass) r.kv_s(std::string(kVerdictKey) + "_REASON", why);
    r.close();
    return pass ? "pass" : "fail";
}

}  // namespace

int main(int argc, char** argv) {
    std::vector<OptSpec> specs = common_opts();
    specs.push_back({"count", true, "number of allocations per run (default 5000)"});
    specs.push_back({"seed", true, "PRNG seed (default: time-based; always printed)"});
    specs.push_back({"budget", true, "max live bytes per run (default 6G)"});
    specs.push_back({"verify-max", true, "shader-verify allocations up to this size (default 64M)"});
    specs.push_back({"verify-min", true, "warn if fewer shader verifications ran (default 500)"});
    specs.push_back({"noise-prob", true, "probability of B-native noise before each replay (default 0.5)"});
    specs.push_back({"scenarios", true, "comma list of devlocal,rebar,hostvis (default all)"});
    specs.push_back({"smoke-no-replay", false, "code-path smoke test: allocate without capture/replay, no address checks"});
    specs.push_back({"no-native-first", false, "skip the native-allocations-first phase"});
    Args args;
    std::string err;
    if (!args.parse(argc, argv, specs, &err) || args.has("help")) {
        std::fprintf(args.has("help") ? stdout : stderr, "%s%s",
                     err.empty() ? "" : (err + "\n").c_str(),
                     Args::help_text("bda_probe", "Cross-device buffer-device-address capture/replay probe.", specs).c_str());
        return args.has("help") ? 0 : 2;
    }
    Opts o;
    o.count = static_cast<uint32_t>(args.u64("count", 5000));
    o.seed = args.u64("seed", now_ns() & 0xffffffffu);
    o.budget = args.u64("budget", 6 * GiB);
    o.verify_max = args.u64("verify-max", 64 * MiB);
    o.verify_min = static_cast<uint32_t>(args.u64("verify-min", 500));
    o.noise_prob = args.f64("noise-prob", 0.5);
    o.scenarios = args.str("scenarios");
    o.native_first = !args.has("no-native-first");
    o.smoke = args.has("smoke-no-replay");
    const unsigned timeout = static_cast<unsigned>(args.u64("timeout", 900));
    const double op_timeout = args.f64("op-timeout", 20);
    if (!args.error().empty()) { std::fprintf(stderr, "%s\n", args.error().c_str()); return 2; }

    const char* env_out = std::getenv("WDB_LOG_DIR");
    Reporter& rep = Reporter::get();
    rep.open("bda_probe", args.str("out", env_out ? env_out : "./"));
    Watchdog wd(timeout, kVerdictKey);
    rep.line("bda_probe: seed=%llu count=%u budget=%llu MiB log=%s", static_cast<unsigned long long>(o.seed), o.count,
             static_cast<unsigned long long>(o.budget / MiB), rep.path().empty() ? "(stdout only)" : rep.path().c_str());
    rep.kv_u("bda_seed", o.seed);
    rep.kv_u("bda_count", o.count);

    BdaCounts total;
    std::string reason;
    std::vector<ScenarioResult> results;
    for (const Scenario& sc : kScenarios) results.push_back({sc.name, "not_run", ""});
    try {
        wd.stage("instance");
        Instance inst;
        create_instance(inst, args.has("allow-layers"));
        Selection sel;
        if (!select_devices(inst, args.str("gpu-a"), args.str("gpu-b"), args.has("same-device"),
                            static_cast<int>(args.u64("device-index", 0)), &sel, &err)) {
            rep.line("FAIL device selection: %s", err.c_str());
            finish(o, total, "device selection: " + err, results);
            return 1;
        }
        rep.line("selection: %s", sel.note.c_str());
        report_device("A", *sel.a, nullptr);
        report_device("B", *sel.b, nullptr);
        if (o.smoke) rep.line("NOTE smoke mode: verdict meaningless on real hardware");
        rep.kv_b("bda_smoke", o.smoke);
        if (!o.smoke && (!sel.a->bda_replay || !sel.b->bda_replay)) {
            total.supported = false;
            rep.kv_b("bda_capture_replay_A", sel.a->bda_replay);
            rep.kv_b("bda_capture_replay_B", sel.b->bda_replay);
            rep.line("FAIL bufferDeviceAddressCaptureReplay not supported on both devices");
            finish(o, total, "bufferDeviceAddressCaptureReplay unsupported", results);
            return 1;
        }
        wd.stage("devices");
        DeviceOpts dopts;
        dopts.budget = true;
        Device A, B;
        A.create(*sel.a, "A", dopts, op_timeout);
        B.create(*sel.b, "B", dopts, op_timeout);
        report_device("A", *sel.a, &A);
        report_device("B", *sel.b, &B);

        Ctx cx;
        cx.a = &A;
        cx.b = &B;
        const Spirv sp = spv_bda_read();
        make_compute_pipe(A, sp.data, sp.bytes, kShaderPcBytes, &cx.pa);
        make_compute_pipe(B, sp.data, sp.bytes, kShaderPcBytes, &cx.pb);
        BufferSpec rs;
        rs.size = 4096;
        rs.usage |= VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
        rs.bda = true;
        rs.req = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        rs.prefer = VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
        cx.res_a = make_buffer(A, rs);
        cx.res_b = make_buffer(B, rs);

        for (size_t si = 0; si < std::size(kScenarios); ++si) {
            const Scenario& sc = kScenarios[si];
            ScenarioResult& res = results[si];
            if (!scenario_wanted(o, sc.name)) continue;
            const int ta = A.find_type(~0u, sc.req, sc.forbid, sc.prefer);
            const int tb = B.find_type(~0u, sc.req, sc.forbid, sc.prefer);
            rep.line("== scenario %s ==", sc.name);
            if (ta < 0 || tb < 0) {
                rep.line("SKIP scenario %s: no matching memory type on %s", sc.name, ta < 0 ? "A" : "B");
                res.status = "skip";
                res.why = std::string("no matching memory type on ") + (ta < 0 ? "A" : "B");
                continue;
            }
            rep.line("  A %s", A.describe_type(static_cast<uint32_t>(ta)).c_str());
            rep.line("  B %s", B.describe_type(static_cast<uint32_t>(tb)).c_str());
            // Budget from VK_EXT_memory_budget (and MemAvailable for host-backed heaps); B-side noise buffers
            // (up to 24 kept, <= 32 MiB each) come out of the same heap, so reserve room for them.
            uint64_t budget = choose_budget(A, static_cast<uint32_t>(ta), &B, static_cast<uint32_t>(tb), o.budget, sc.name);
            budget -= std::min<uint64_t>(24 * 32 * MiB, budget / 4);
            rep.line("  budget[%s] after noise reserve: %llu MiB", sc.name, static_cast<unsigned long long>(budget / MiB));
            rep.kv_u(std::string("bda_") + sc.name + "_budget_mib", budget / MiB);
            if (budget < kMinBudget) {
                rep.line("SKIP scenario %s: safe budget %llu MiB is below the %llu MiB minimum", sc.name,
                         static_cast<unsigned long long>(budget / MiB), static_cast<unsigned long long>(kMinBudget / MiB));
                res.status = "skip";
                res.why = "safe memory budget too small";
                continue;
            }
            BdaCounts sc_counts;
            RunCfg cfg{&sc, "", true, true, o.noise_prob, o.count, o.seed, budget};

            auto phase = [&](const char* name, RunCfg c, bool native_first) -> RunResult {
                wd.stage(std::string(sc.name) + "/" + name);
                rep.line("-- %s/%s --", sc.name, name);
                c.phase = name;
                RunResult rr;
                try {
                    rr = native_first ? run_native_first(cx, o, c) : run_replay(cx, o, c);
                } catch (const TimeoutFail&) {
                    throw;
                } catch (const std::exception& e) {
                    rep.line("FAIL phase %s/%s: %s", sc.name, name, e.what());
                    ++rr.c.other_errors;
                    note_failure(rr, e.what());
                }
                emit_result(std::string("bda_") + sc.name + "_" + name, rr);
                add_counts(&total, rr.c);
                add_counts(&sc_counts, rr.c);
                return rr;
            };

            RunResult p1 = phase("free_b_first", cfg, false);
            RunCfg c2 = cfg;
            c2.b_first_free = false;
            RunResult p2 = phase("free_a_first", c2, false);
            rep.kv_b(std::string("bda_") + sc.name + "_free_order_differs", !same_counts(p1, p2));
            rep.line("  free-order variants %s", same_counts(p1, p2) ? "gave identical failure counts" : "DIFFER");
            if (o.native_first) {
                RunCfg c3 = cfg;
                c3.noise_prob = o.noise_prob / 2;
                c3.count = std::min<uint32_t>(o.count, 1000);
                c3.seed = o.seed + 1;
                phase("native_first", c3, true);
            }
            res.status = bda_pass(sc_counts) ? "pass" : "fail";
            if (res.status == "fail") res.why = "replay failures, address mismatches or data mismatches (see counts)";
            rep.line("== scenario %s verdict: %s ==", sc.name, res.status.c_str());
        }
    } catch (const TimeoutFail& e) {
        rep.line("FAIL timeout: %s", e.what());
        reason = std::string("timeout: ") + e.what();
    } catch (const std::exception& e) {
        rep.line("FAIL %s", e.what());
        reason = e.what();
    }
    const std::string v = finish(o, total, reason, results);
    return v == "pass" ? 0 : 1;
}
