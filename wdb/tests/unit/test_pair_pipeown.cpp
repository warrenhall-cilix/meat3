// Round 19 (M19-PIPE-OWNER.md): WDB_PAIR_PIPE_OWNER / _KEEP and the naming diagnostics' pure logic (pair_pipeown.h).
#include <doctest/doctest.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "layer/pair/pair_cfother.h"
#include "layer/pair/pair_logic.h"
#include "layer/pair/pair_pipeown.h"
#include "smoke_bufstate.comp.spv.h"
#include "smoke_desc.comp.spv.h"

using namespace wdb::pair;

namespace {

PoStage stage(uint32_t bit, const char* entry, uint64_t mod) {
    PoStage s;
    s.stage = bit;
    s.entry = entry;
    s.module = mod;
    return s;
}

}  // namespace

TEST_CASE("pair round 19: with the knob unused the class is today's for every input") {
    // today's class: split_pipe_class (round 10), then cf_pipe_class (round 16)
    for (int may_write = 0; may_write < 2; ++may_write)
        for (int wrong = 0; wrong < 2; ++wrong)
            for (int nohv = 0; nohv < 2; ++nohv)
                for (int rt = 0; rt < 2; ++rt)
                    for (uint64_t hash : {0ull, 1ull, 0x0123456789abcdefull})
                        for (int named = 0; named < 2; ++named)
                            for (int kept = 0; kept < 2; ++kept) {
                                const uint32_t today = cf_pipe_class(nohv != 0, split_pipe_class(may_write != 0, wrong != 0));
                                PoIn in;
                                in.active = false;
                                in.cls = today;
                                in.rt = rt != 0;
                                in.hash = hash;
                                in.named = named != 0;
                                in.kept = kept != 0;
                                const PoOut o = pipe_owner_class(in);
                                CHECK(o.cls == today);
                                CHECK(o.why == PoWhy::Off);
                            }
}

TEST_CASE("pair round 19: the knob hands OWNER only to a named, not kept, hashable non-ray-tracing pipeline whose class is BOTH") {
    for (uint32_t cls : {VK_PAIR_CLASS_BOTH_WDB, VK_PAIR_CLASS_OWNER_WDB})
        for (int rt = 0; rt < 2; ++rt)
            for (uint64_t hash : {0ull, 0x42ull})
                for (int named = 0; named < 2; ++named)
                    for (int kept = 0; kept < 2; ++kept) {
                        PoIn in;
                        in.active = true;
                        in.cls = cls;
                        in.rt = rt != 0;
                        in.hash = hash;
                        in.named = named != 0;
                        in.kept = kept != 0;
                        const PoOut o = pipe_owner_class(in);
                        const bool force = !rt && hash && named && !kept && cls == VK_PAIR_CLASS_BOTH_WDB;
                        CHECK(o.cls == (force ? VK_PAIR_CLASS_OWNER_WDB : cls));
                        CHECK((o.why == PoWhy::Forced) == force);
                        if (rt) CHECK(o.why == PoWhy::Rt);
                        else if (!hash) CHECK(o.why == PoWhy::Unhashed);
                        else if (!named) CHECK(o.why == PoWhy::NotNamed);
                        else if (kept) CHECK(o.why == PoWhy::Kept);
                        else if (cls == VK_PAIR_CLASS_OWNER_WDB) CHECK(o.why == PoWhy::Already);
                    }
    // a class is never turned from OWNER to BOTH by the knob
    PoIn in;
    in.active = true;
    in.cls = VK_PAIR_CLASS_OWNER_WDB;
    in.hash = 7;
    in.named = true;
    CHECK(pipe_owner_class(in).cls == VK_PAIR_CLASS_OWNER_WDB);
}

TEST_CASE("pair round 19: the keep-list form keeps exactly the kept ones") {
    const uint64_t h[4] = {0x1111111111111111ull, 0x2222222222222222ull, 0x3333333333333333ull, 0x4444444444444444ull};
    const PoList owner = parse_pipe_list("1111111111111111+2222222222222222+3333333333333333+4444444444444444");
    const PoList keep = parse_pipe_list("3333333333333333");
    REQUIRE(owner.err.empty());
    REQUIRE(keep.err.empty());
    int forced = 0, kept = 0;
    for (uint64_t x : h) {
        PoIn in;
        in.active = true;
        in.cls = VK_PAIR_CLASS_BOTH_WDB;
        in.hash = x;
        in.named = std::find(owner.hashes.begin(), owner.hashes.end(), x) != owner.hashes.end();
        in.kept = std::find(keep.hashes.begin(), keep.hashes.end(), x) != keep.hashes.end();
        const PoOut o = pipe_owner_class(in);
        if (o.why == PoWhy::Forced) ++forced;
        if (o.why == PoWhy::Kept) {
            ++kept;
            CHECK(x == h[2]);
            CHECK(o.cls == VK_PAIR_CLASS_BOTH_WDB);
        }
    }
    CHECK(forced == 3);
    CHECK(kept == 1);
}

TEST_CASE("pair round 19: the hash list parser") {
    PoList l = parse_pipe_list("");
    CHECK(l.err.empty());
    CHECK(l.hashes.empty());
    l = parse_pipe_list("0123456789abcdef+FEDCBA9876543210:00000000000000ff,1000000000000000;2000000000000000 3000000000000000");
    REQUIRE(l.err.empty());
    REQUIRE(l.hashes.size() == 6);
    CHECK(l.hashes[0] == 0x0123456789abcdefull);
    CHECK(l.hashes[1] == 0xfedcba9876543210ull);
    CHECK(l.hashes[2] == 0xffull);
    l = parse_pipe_list("+0123456789abcdef++0123456789ABCDEF+");  // separators at the ends, a duplicate in another case
    CHECK(l.err.empty());
    CHECK(l.hashes.size() == 1);
    for (const char* bad : {"0123456789abcde", "0123456789abcdef0", "0x23456789abcdef", "0123456789abcdeg", "0000000000000000", "all",
                            "0123456789abcdef+zz"}) {
        l = parse_pipe_list(bad);
        CHECK_MESSAGE(!l.err.empty(), bad);
        CHECK(l.hashes.empty());
    }
    std::string s64, s65;
    for (int i = 1; i <= 65; ++i) {
        char b[20];
        std::snprintf(b, sizeof b, "%016x", i);
        if (i <= 64) s64 += std::string(i > 1 ? "+" : "") + b;
        s65 += std::string(i > 1 ? "+" : "") + b;
    }
    l = parse_pipe_list(s64);
    CHECK(l.err.empty());
    CHECK(l.hashes.size() == 64);
    l = parse_pipe_list(s65);
    CHECK(l.err == "more than 64 hashes");
    CHECK(l.hashes.empty());
    CHECK(hash_str(0x0123456789abcdefull) == "0123456789abcdef");
    CHECK(hash_str(0xffull) == "00000000000000ff");
}

TEST_CASE("pair round 19: refusals (each one PAIR_KNOB line, the knob off)") {
    PoDevIn ok;
    ok.owner_set = true;
    ok.paired = ok.split_on = ok.both_pattern = true;
    CHECK(po_refusal(ok) == nullptr);
    PoDevIn none;
    CHECK(po_refusal(none) == nullptr);  // nothing set: nothing to refuse
    PoDevIn x = ok;
    x.owner_err = "bad";
    CHECK(std::string(po_refusal(x)) == "malformed");
    x = ok;
    x.keep_set = true;
    x.keep_err = "more than 64 hashes";
    CHECK(std::string(po_refusal(x)) == "malformed");
    x = ok;
    x.owner_set = false;
    x.keep_set = true;
    CHECK(std::string(po_refusal(x)).find("WITHOUT") == std::string::npos);
    CHECK(std::string(po_refusal(x)).find("KEEP without") != std::string::npos);
    x = ok;
    x.paired = false;
    CHECK(po_refusal(x) != nullptr);
    x = ok;
    x.split_on = false;
    CHECK(std::string(po_refusal(x)).find("WDB_PAIR_SPLIT=1") != std::string::npos);
    x = ok;
    x.both_pattern = false;
    CHECK(std::string(po_refusal(x)).find("one-card") != std::string::npos);
    x = ok;
    x.rt_shown = true;
    CHECK(std::string(po_refusal(x)).find("ray tracing") != std::string::npos);
    x = ok;
    x.db_forced = true;
    CHECK(std::string(po_refusal(x)).find("descriptor buffers") != std::string::npos);
    x = ok;
    x.cf_other = true;
    CHECK(std::string(po_refusal(x)).find("WDB_PAIR_CF_OTHER") != std::string::npos);
}

TEST_CASE("pair round 19: the module hash is FNV-1a 64 of the bytes") {
    CHECK(spv_hash("", 0) == 0xcbf29ce484222325ull);  // the published FNV-1a 64 test vectors
    CHECK(spv_hash("a", 1) == 0xaf63dc4c8601ec8cull);
    CHECK(spv_hash("foobar", 6) == 0x85944171f73967e8ull);
    const uint64_t h1 = spv_hash(smoke_bufstate_comp_spv, sizeof smoke_bufstate_comp_spv);
    CHECK(h1 == spv_hash(smoke_bufstate_comp_spv, sizeof smoke_bufstate_comp_spv));  // stable
    std::vector<uint32_t> w(smoke_bufstate_comp_spv, smoke_bufstate_comp_spv + sizeof smoke_bufstate_comp_spv / 4);
    w[w.size() / 2] ^= 1;  // one word changed
    CHECK(spv_hash(w.data(), w.size() * 4) != h1);
    CHECK(spv_hash(smoke_desc_comp_spv, sizeof smoke_desc_comp_spv) != h1);
}

TEST_CASE("pair round 19: the pipeline hash: stable, independent of stage order, sensitive to what it covers") {
    const uint64_t m1 = 0x1234, m2 = 0x5678;
    const std::vector<PoStage> vf = {stage(0x1, "main", m1), stage(0x10, "main", m2)};
    const std::vector<PoStage> fv = {stage(0x10, "main", m2), stage(0x1, "main", m1)};
    const uint64_t h = pipe_hash(kPoGraphics, vf, {});
    CHECK(h != 0);
    CHECK(h == pipe_hash(kPoGraphics, vf, {}));
    CHECK(h == pipe_hash(kPoGraphics, fv, {}));               // the application's stage order does not matter
    CHECK(h != pipe_hash(kPoCompute, vf, {}));                // the kind does
    CHECK(h != pipe_hash(kPoGraphics, {stage(0x1, "main", m1), stage(0x10, "main2", m2)}, {}));  // an entry point
    CHECK(h != pipe_hash(kPoGraphics, {stage(0x1, "main", m1), stage(0x10, "main", m1)}, {}));  // a module
    CHECK(h != pipe_hash(kPoGraphics, vf, {0x99}));           // a library
    CHECK(pipe_hash(kPoGraphics, vf, {0}) == 0);              // an unknown library: not hashable
    CHECK(pipe_hash(kPoGraphics, {stage(0x1, "main", 0)}, {}) == 0);  // a stage without SPIR-V: not hashable
    // specialization: covered, and its entries' order does not matter
    PoStage c = stage(0x20, "main", m1);
    const uint64_t c0 = pipe_hash(kPoCompute, {c}, {});
    PoStage c1 = c;
    c1.spec = {{1, std::string("\x01\x00\x00\x00", 4)}, {2, std::string("\x02\x00\x00\x00", 4)}};
    PoStage c2 = c;
    c2.spec = {{2, std::string("\x02\x00\x00\x00", 4)}, {1, std::string("\x01\x00\x00\x00", 4)}};
    PoStage c3 = c;
    c3.spec = {{1, std::string("\x01\x00\x00\x00", 4)}, {2, std::string("\x03\x00\x00\x00", 4)}};
    CHECK(pipe_hash(kPoCompute, {c1}, {}) != c0);
    CHECK(pipe_hash(kPoCompute, {c1}, {}) == pipe_hash(kPoCompute, {c2}, {}));
    CHECK(pipe_hash(kPoCompute, {c1}, {}) != pipe_hash(kPoCompute, {c3}, {}));
    PoStage cb = c;
    cb.spec_bad = true;
    CHECK(pipe_hash(kPoCompute, {cb}, {}) == 0);
    // po_spec: the map entries as given, an entry outside pData refused
    const uint32_t data[2] = {7, 9};
    const VkSpecializationMapEntry me[2] = {{5, 0, 4}, {6, 4, 4}};
    VkSpecializationInfo si{2, me, sizeof data, data};
    std::vector<PoSpec> sp;
    CHECK(po_spec(&si, sp));
    REQUIRE(sp.size() == 2);
    CHECK(sp[1].id == 6);
    CHECK(std::memcmp(sp[1].data.data(), &data[1], 4) == 0);
    const VkSpecializationMapEntry bad[1] = {{5, 4, 8}};
    VkSpecializationInfo sb{1, bad, sizeof data, data};
    CHECK(!po_spec(&sb, sp));
    CHECK(po_spec(nullptr, sp));
    CHECK(sp.empty());
}

TEST_CASE("pair round 19: what a module tells (PAIR_PIPEHASH)") {
    const SpvInfo a = spv_info(smoke_bufstate_comp_spv, sizeof smoke_bufstate_comp_spv / 4);
    REQUIRE(a.ok);
    REQUIRE(a.entries.size() == 1);
    CHECK(std::string(model_name(a.entries[0].first)) == "comp");
    CHECK(a.entries[0].second == "main");
    CHECK(a.local[0] == 1);
    CHECK(a.local[1] == 1);
    CHECK(a.local[2] == 1);
    CHECK(a.has_source);
    CHECK(std::string(lang_name(a.src_lang)) == "GLSL");
    REQUIRE(a.binds.size() == 1);
    CHECK(a.binds[0].set == 0);
    CHECK(a.binds[0].binding == 0);
    CHECK(a.binds[0].kind == SpvKind::Ssbo);
    CHECK(a.binds[0].write);
    CHECK(bind_str(a.binds) == "s0.b0:ssbo:w");

    const SpvInfo d = spv_info(smoke_desc_comp_spv, sizeof smoke_desc_comp_spv / 4);
    REQUIRE(d.ok);
    REQUIRE(d.binds.size() == 11);
    const SpvKind want[11] = {SpvKind::Ubo,     SpvKind::Ssbo,   SpvKind::Ssbo,   SpvKind::Combined, SpvKind::Storage, SpvKind::UTexel,
                              SpvKind::STexel,  SpvKind::Ubo,    SpvKind::Ssbo,   SpvKind::Sampled,  SpvKind::Sampler};
    for (uint32_t i = 0; i < 11; ++i) {
        CHECK(d.binds[i].binding == i);
        CHECK_MESSAGE(d.binds[i].kind == want[i], i);
        CHECK_MESSAGE(d.binds[i].write == (i == 2), i);  // only SsboOut may be written (readonly / uniform elsewhere)
        CHECK(!d.binds[i].rt);
    }
    // garbage is refused, never read past its end
    const uint32_t junk[6] = {0x07230203, 0x00010000, 0, 50, 0, 0xffff0001};
    CHECK(!spv_info(junk, 6).ok);
    CHECK(!spv_info(nullptr, 0).ok);
}

TEST_CASE("pair round 19: the big list's shape and the kind of list a use counts under") {
    CHECK(po_big(30, true, 30, PoTs::Ts));
    CHECK(!po_big(29, true, 30, PoTs::Ts));
    CHECK(!po_big(300, false, 30, PoTs::Ts));
    CHECK(po_big(300, false, 30, PoTs::NoTs));
    CHECK(po_big(300, false, 30, PoTs::Any));
    CHECK(parse_po_ts("").value() == PoTs::Ts);
    CHECK(!parse_po_ts("bad"));
    CHECK(po_use(true, true, true, true) == PoUse::BigSplit);
    CHECK(po_use(true, true, true, false) == PoUse::OtherSplit);
    CHECK(po_use(true, true, false, true) == PoUse::Whole);
    CHECK(po_use(true, false, true, true) == PoUse::One);
    CHECK(po_use(false, true, true, true) == PoUse::One);
    CHECK(spv_fits(0, 0, kSpvMaxBytes));
    CHECK(!spv_fits(0, 1, kSpvMaxBytes));
    CHECK(!spv_fits(kSpvMaxFiles, 0, 4));
    // P4-DIAG C: the diagnostic caps (WDB_PAIR_DIAG_SPV)
    CHECK(kSpvMaxFiles == 2048);
    CHECK(kSpvMaxBytes == (256ull << 20));
    CHECK(spv_fits(2047, 0, 4));
    CHECK(!spv_fits(2048, 0, 4));
}

TEST_CASE("pair P4-DIAG H: the pipes= field of PAIR_GPUTOP") {
    CHECK(pipes_str({}) == "-");  // a list that binds no pipeline
    CHECK(pipes_str({0x1}) == "0000000000000001");
    CHECK(pipes_str({0xabcdef0123456789ull, 0, 0x2}) == "abcdef0123456789+-+0000000000000002");  // a 0 hash (not hashable) is printed as -
    std::vector<uint64_t> many;
    for (uint64_t i = 1; i <= 20; ++i) many.push_back(i);
    const std::string s = pipes_str(many);  // the first 16 only
    CHECK(s.size() == 16 * 16 + 15);
    CHECK(s.substr(s.size() - 16) == "0000000000000010");
}

TEST_CASE("pair P4-DIAG S: the stores= field of PAIR_PIPEHASH") {
    using wdb::mirror::spirv::StoreScan;
    StoreScan none{false, false, false, false, false};
    CHECK(stores_str(stores_mask(none)) == "ssbo:0,texel:0,img:0,bda:0,atom:0");
    StoreScan some{true, false, true, false, true};
    CHECK(stores_str(stores_mask(some)) == "ssbo:1,texel:0,img:1,bda:0,atom:1");
    CHECK(stores_str(kStoresAll) == "ssbo:1,texel:1,img:1,bda:1,atom:1");  // unclassified: every field set
    CHECK(stores_mask(StoreScan{}) == kStoresAll);
    // a stage list: the union over the stages
    CHECK(stores_str(static_cast<uint8_t>(stores_mask(StoreScan{true, false, false, false, false}) | stores_mask(StoreScan{false, false, true, false, false}))) ==
          "ssbo:1,texel:0,img:1,bda:0,atom:0");
}

TEST_CASE("pair round 19b (L19-1): a list left whole for want of OWNER work is a flip, and a flip-exposed hash is never in big=") {
    // only a both-card frame list the driver read back as unsplit with reason 6
    CHECK(po_flip(true, true, true, false, VK_PAIR_NOT_SPLIT_NO_OWNER_WORK_WDB));
    CHECK(!po_flip(true, true, true, true, VK_PAIR_NOT_SPLIT_NONE_WDB));  // split
    CHECK(!po_flip(true, true, false, false, VK_PAIR_NOT_SPLIT_NO_OWNER_WORK_WDB));  // not read back
    CHECK(!po_flip(false, true, true, false, VK_PAIR_NOT_SPLIT_NO_OWNER_WORK_WDB));  // Loading
    CHECK(!po_flip(true, false, true, false, VK_PAIR_NOT_SPLIT_NO_OWNER_WORK_WDB));  // one card
    for (uint32_t r = 0; r < 16; ++r)
        if (r != VK_PAIR_NOT_SPLIT_NO_OWNER_WORK_WDB) CHECK_MESSAGE(!po_flip(true, true, true, false, r), r);  // whole for another reason
    // the sets: without a flip as round 19 had them
    for (uint64_t b = 0; b < 3; ++b)
        for (uint64_t o = 0; o < 3; ++o) {
            const PoSet want = b && !o ? PoSet::Big : b && o ? PoSet::Cross : o ? PoSet::Other : PoSet::None;
            CHECK(po_set(b, o, false) == want);
        }
    // with a flip: the big-only hash becomes cross (round 19 listed it in big=: the bug), a whole-only one other, never big
    CHECK(po_set(5, 0, true) == PoSet::Cross);
    CHECK(po_set(0, 0, true) == PoSet::Other);
    CHECK(po_set(5, 2, true) == PoSet::Cross);
    CHECK(po_set(0, 2, true) == PoSet::Other);
}

TEST_CASE("pair round 19b (L19-9): the dump's directory is the log's, never ./spv") {
    CHECK(po_spv_dir("/run/wdb/layer-x-1.log") == "/run/wdb/spv");
    CHECK(po_spv_dir("a/layer.log") == "a/spv");
    CHECK(po_spv_dir("").empty());             // stderr: no dump
    CHECK(po_spv_dir("layer.log").empty());    // no directory: refused (round 19 gave "./spv")
    CHECK(po_spv_dir("/layer.log").empty());   // the root: refused
}

// ---- WDB_PAIR_IMG_OWNER (SN2-IMAGE-STATE-PLAN.md P3) ---------------------------------------------------------------------------------------
TEST_CASE("pair P3: the round-19 pipeline hash is pinned (offline reproducible: the demotion list names the same values)") {
    PoStage v = stage(0x1, "main", 0x1111111111111111ull), f = stage(0x10, "main", 0x2222222222222222ull);
    PoStage c = stage(0x20, "cs", 0x3333333333333333ull);
    PoSpec sp;
    sp.id = 7;
    sp.data = std::string("\x01\x02\x03\x04", 4);
    c.spec.push_back(sp);
    CHECK(pipe_hash(kPoGraphics, {v, f}, {}) == 0xbbc5da8d2050ff91ull);
    CHECK(pipe_hash(kPoCompute, {c}, {}) == 0x61e38dbe8391101eull);
    CHECK(pipe_hash(kPoGraphics, {v}, {0x9999999999999999ull}) == 0xd3cf36b0c62208eeull);
}

TEST_CASE("pair P3: WDB_PAIR_IMG_OWNER's list is the keep-list syntax (+ form, duplicates, bad hex)") {
    PoList l = parse_pipe_list("0123456789ABCDEF+fedcba9876543210+0123456789abcdef");
    CHECK(l.err.empty());
    REQUIRE(l.hashes.size() == 2);  // the duplicate (any case) is dropped, order kept
    CHECK(l.hashes[0] == 0x0123456789abcdefull);
    CHECK(l.hashes[1] == 0xfedcba9876543210ull);
    CHECK(parse_pipe_list("").hashes.empty());  // empty: no demotion
    CHECK(parse_pipe_list("").err.empty());
    l = parse_pipe_list("0123456789abcdef+12345");  // not 16 digits: refused whole
    CHECK(!l.err.empty());
    CHECK(l.hashes.empty());
    l = parse_pipe_list("0123456789abcdeg");
    CHECK(!l.err.empty());
    l = parse_pipe_list("0000000000000000");
    CHECK(!l.err.empty());
}

namespace {
// The recording's hook sequence: B / D = bind a graphics pipeline that is not demoted / a demoted one, b / d = the same on the compute bind point,
// O = open a render scope without clear or resolve ops (LOAD / DONT_CARE only), K = open one with a CLEAR load op or a resolve, C = close it,
// X = vkCmdClearAttachments.
struct Rec {
    ImgDem r;
    uint32_t flags = 0;
    void run(const char* seq) {
        for (const char* p = seq; *p; ++p) switch (*p) {
            case 'B': if (r.bind(false, true)) flags |= kPcImgW; break;
            case 'D': if (r.bind(true, true)) flags |= kPcImgW; break;
            case 'b': if (r.bind(false, false)) flags |= kPcImgW; break;
            case 'd': if (r.bind(true, false)) flags |= kPcImgW; break;
            case 'O': r.open_scope(false); break;
            case 'K': r.open_scope(true); break;
            case 'C': r.close_scope(); break;
            case 'X': r.clear_att(); break;
        }
    }
    uint32_t end(bool swap_w = false) { return img_end(swap_w, flags, r); }
};
// P2's rule for the same sequence: every bind, scope open and clear sets kPcImgW (swap_w drops it)
uint32_t p2_flags(const char* seq, bool swap_w) {
    uint32_t f = 0;
    for (const char* p = seq; *p; ++p)
        if (*p != 'C') f |= kPcImgW;
    return img_flag(true, swap_w, f);
}
}  // namespace

TEST_CASE("pair P3: a recording's kPcImgW with demoted pipelines") {
    SUBCASE("demoted only, binds inside render scopes: not flagged") {
        Rec a;
        a.run("ODC");
        CHECK((a.end() & kPcImgW) == 0);
        CHECK(a.r.dem_binds == 1);
        Rec b;
        b.run("KDCODDC");
        CHECK((b.end() & kPcImgW) == 0);
        CHECK(b.r.dem_binds == 3);
        Rec c;
        c.run("d");  // a compute pipeline outside any scope
        CHECK((c.end() & kPcImgW) == 0);
    }
    SUBCASE("a demoted bind next to one that is not demoted: flagged, and counted as mixed") {
        Rec a;
        a.run("ODCB");
        CHECK((a.end() & kPcImgW) != 0);
        CHECK(a.r.mixed());
        Rec b;
        b.run("DOBC");
        CHECK((b.end() & kPcImgW) != 0);
        Rec c;
        c.run("OdCb");  // compute binds count for the mix too
        CHECK((c.end() & kPcImgW) != 0);
        CHECK(c.r.mixed());
    }
    SUBCASE("demoted only plus a pipeline-less image write: flagged") {
        Rec a;
        a.run("ODCX");  // vkCmdClearAttachments
        CHECK((a.end() & kPcImgW) != 0);
        CHECK(a.r.bare);
        Rec b;
        b.run("ODCKC");  // a clearing scope without any pipeline bind
        CHECK((b.end() & kPcImgW) != 0);
        Rec b2;
        b2.run("OCOC");  // a scope without a pipeline at all
        CHECK((b2.end() & kPcImgW) != 0);
        Rec c;
        c.run("OD");  // a scope still open at vkEndCommandBuffer, with a demoted pipeline: settled at the end, not flagged
        CHECK((c.end() & kPcImgW) == 0);
    }
    SUBCASE("a graphics pipeline bound before the scope counts when the scope has no clear or resolve op") {
        Rec a;
        a.run("DOC");  // demoted, LOAD / DONT_CARE scope, no in-scope bind: not pipeline-less
        CHECK((a.end() & kPcImgW) == 0);
        CHECK(!a.r.bare);
        Rec b;
        b.run("BOC");  // the same with a pipeline that is not demoted: flagged at its bind
        CHECK((b.end() & kPcImgW) != 0);
        Rec c;
        c.run("DKC");  // a CLEAR / resolve scope with no in-scope bind stays bare
        CHECK((c.end() & kPcImgW) != 0);
        CHECK(c.r.bare);
        Rec d;
        d.run("dOC");  // a compute bind before the scope does not make it bound
        CHECK((d.end() & kPcImgW) != 0);
        CHECK(d.r.bare);
        Rec e;
        e.run("DKDC");  // a rebind inside the scope still counts
        CHECK((e.end() & kPcImgW) == 0);
        Rec f;
        f.run("DOCOC");  // the pipeline stays bound across scopes
        CHECK((f.end() & kPcImgW) == 0);
        Rec g;
        g.run("OCD");  // a bind after an empty scope does not rescue it
        CHECK((g.end() & kPcImgW) != 0);
    }
    SUBCASE("a swapchain-writing recording drops the flag whatever the rest") {
        Rec a;
        a.run("OBCODC");
        CHECK((a.end(true) & kPcImgW) == 0);
        Rec b;
        b.run("OCX");
        CHECK((b.end(true) & kPcImgW) == 0);
    }
    SUBCASE("a secondary's facts merge into the primary, and it inherits no bound pipeline") {
        Rec s;  // a secondary of demoted pipelines (no scope of its own)
        s.run("DD");
        Rec p;
        p.run("K");
        p.r.merge(s.r);
        p.flags |= s.end();  // (its flags travel by merge_secondary)
        p.run("C");
        CHECK((p.end() & kPcImgW) == 0);  // the scope was not pipeline-less: the secondary drew in it
        Rec s2;
        s2.run("B");
        Rec p2;
        p2.run("OD");
        p2.r.merge(s2.r);
        p2.flags |= s2.end();
        p2.run("C");
        CHECK((p2.end() & kPcImgW) != 0);
        CHECK(p2.r.mixed());
        Rec s3;
        s3.run("X");
        Rec p3;
        p3.run("ODC");
        p3.r.merge(s3.r);
        p3.flags |= s3.end();
        CHECK((p3.end() & kPcImgW) != 0);
        Rec s4;
        s4.run("D");
        CHECK(!s4.r.scope);  // (a fresh secondary has gfx_cur false until it binds)
        Rec s5;
        CHECK(!s5.r.gfx_cur);
    }
}

TEST_CASE("pair P3: with nothing demoted the result is P2's for every hook sequence") {
    // every sequence of up to 6 hooks over B / b (graphics / compute bind), O / K (scope without / with clear ops), C, X (the demoted binds are absent
    // here), with and without swap_w
    const char alpha[] = {'B', 'b', 'O', 'K', 'C', 'X'};
    uint32_t n = 0;
    for (uint32_t len = 0; len <= 6; ++len) {
        uint32_t total = 1;
        for (uint32_t i = 0; i < len; ++i) total *= 6;
        for (uint32_t k = 0; k < total; ++k) {
            char seq[8] = {};
            uint32_t x = k;
            for (uint32_t i = 0; i < len; ++i, x /= 6) seq[i] = alpha[x % 6];
            for (bool sw : {false, true}) {
                Rec r;
                r.run(seq);
                // (a scope the sequence never closes is settled by finish(): it still has no pipeline, or it has one that set the flag)
                CHECK(r.end(sw) == p2_flags(seq, sw));
                ++n;
            }
        }
    }
    CHECK(n > 100000);
}
