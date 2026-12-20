// AFR Stage 2b P6 pure logic (src/layer/mirror/afr_dep_profile.h): image signatures, the glob, the profile parser and
// rule matching. The fixtures in tests/unit/fixtures/profiles are shared with tests/tools/test_afr_profile.py.
#include <doctest/doctest.h>

#include <fstream>
#include <sstream>
#include <string>

#include "layer/mirror/afr_dep_profile.h"

using namespace wdb::mirror::afr::dep;

namespace {
std::string fixture(const char* name) {
    std::ifstream f(std::string(WDB_DEP_FIXTURES) + "/" + name, std::ios::binary);
    REQUIRE(f);
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}
ImageDesc rt(uint32_t w, uint32_t h, uint32_t usage, uint32_t format = 97 /* R16G16B16A16_SFLOAT */) {
    ImageDesc d;
    d.format = format;
    d.w = w;
    d.h = h;
    d.usage = usage;
    return d;
}
bool has_error(const Profile& p, uint32_t line, const char* reason) {
    const std::string want = "line " + std::to_string(line) + ": " + reason + ": ";
    for (const auto& e : p.errors)
        if (e.rfind(want, 0) == 0) return true;
    return false;
}
}  // namespace

TEST_CASE("dep: image signatures are fixed strings") {
    ImageDesc d = rt(1707, 960, 0x97);
    CHECK(image_sig(d, "R16G16B16A16_SFLOAT") == "2d:R16G16B16A16_SFLOAT:1707x960x1:m1:l1:s1:u0x97:f0x0:t0");
    ImageDesc v;
    v.type = 2;
    v.format = 37;
    v.w = 64;
    v.h = 32;
    v.d = 16;
    v.mips = 7;
    v.usage = 0x8;
    CHECK(image_sig(v, "R8G8B8A8_UNORM") == "3d:R8G8B8A8_UNORM:64x32x16:m7:l1:s1:u0x8:f0x0:t0");
    ImageDesc cube = rt(512, 512, 0x24, 126);  // D32_SFLOAT, depth attachment + sampled, cube compatible, 6 layers
    cube.layers = 6;
    cube.flags = 0x10;
    CHECK(image_sig(cube, "D32_SFLOAT") == "2d:D32_SFLOAT:512x512x1:m1:l6:s1:u0x24:f0x10:t0");
    ImageDesc ms = rt(8, 8, 0x10, 130);
    ms.samples = 4;
    ms.tiling = 1;
    ms.type = 0;
    CHECK(image_sig(ms, "D24_UNORM_S8_UINT") == "1d:D24_UNORM_S8_UINT:8x8x1:m1:l1:s4:u0x10:f0x0:t1");
    ImageDesc unk = rt(4, 4, 0x10, 1000999123);
    CHECK(image_sig(unk, nullptr) == "2d:1000999123:4x4x1:m1:l1:s1:u0x10:f0x0:t0");
    CHECK(image_sig(unk, "") == "2d:1000999123:4x4x1:m1:l1:s1:u0x10:f0x0:t0");
    unk.tiling = 1000158000;
    unk.type = 9;
    CHECK(image_sig(unk, "X") == "t9:X:4x4x1:m1:l1:s1:u0x10:f0x0:t1000158000");
    CHECK(sig_format("2d:D32_SFLOAT:512x512x1:m1") == "D32_SFLOAT");
    CHECK(sig_format("nonsense") == "");
}

TEST_CASE("dep: glob") {
    CHECK(glob_match("*", ""));
    CHECK(glob_match("*", "anything"));
    CHECK(glob_match("TAA*", "TAA_History"));
    CHECK(!glob_match("TAA*", "taa_history"));  // case-sensitive
    CHECK(glob_match("*History", "TAA_History"));
    CHECK(glob_match("a*b*c", "aXXbYYc"));
    CHECK(!glob_match("a*b*c", "aXXbYY"));
    CHECK(glob_match("?b", "ab"));
    CHECK(!glob_match("?b", "b"));
    CHECK(glob_match("[abc]x", "bx"));
    CHECK(!glob_match("[abc]x", "dx"));
    CHECK(glob_match("[!abc]x", "dx"));
    CHECK(!glob_match("[!abc]x", "ax"));
    CHECK(glob_match("[a-z]1", "q1"));
    CHECK(!glob_match("[a-z]1", "Q1"));
    CHECK(glob_match("[]]", "]"));
    CHECK(glob_match("[!]]", "a"));
    CHECK(glob_match("[a-]", "-"));
    CHECK(glob_match("[^a]", "^"));     // '^' is not a negation (as Python's fnmatch)
    CHECK(glob_match("x[", "x["));      // unclosed class: a literal '['
    CHECK(!glob_match("x[", "xa"));
    CHECK(glob_match("a\\b", "a\\b"));  // backslash is literal
    CHECK(glob_match("2d:B8G8R8A8_UNORM:*:m1:l1:s1:u0x13:f0x0:t0", "2d:B8G8R8A8_UNORM:1280x720x1:m1:l1:s1:u0x13:f0x0:t0"));
    CHECK(!glob_match("2d:B8G8R8A8_UNORM:*:m1:l1:s1:u0x13:f0x0:t0", "2d:B8G8R8A8_UNORM:1280x720x1:m1:l1:s1:u0x17:f0x0:t0"));
    CHECK(glob_match("**a**", "a"));
    CHECK(glob_escape("a*b?c[d]") == "a[*]b[?]c[[]d]");
    for (const char* n : {"a*b?c[d]", "plain", "[!x]", "*", "x[", "]"}) CHECK(glob_match(glob_escape(n), n));
    CHECK(!glob_match(glob_escape("a*"), "abc"));
    CHECK(glob_match("", ""));
    CHECK(!glob_match("", "a"));
}

TEST_CASE("dep: profile parses the spec's example") {
    const Profile p = parse_profile(fixture("example.prof"));
    REQUIRE(!p.fatal);
    CHECK(p.errors.empty());
    CHECK(p.version == 1);
    REQUIRE(p.rules.size() == 3);
    CHECK(p.rules[0].sel.name_glob == "wdb_smoke.afr_accum.history");
    CHECK(p.rules[0].sel.name_only());
    CHECK(p.rules[0].policy == Policy::Transfer);
    CHECK(p.rules[0].when == When::Written);
    CHECK(p.rules[0].line == 3);
    CHECK(p.rules[1].sel.sig_glob == "2d:B8G8R8A8_UNORM:*:m1:l1:s1:u0x13:f0x0:t0");
    CHECK(p.rules[1].sel.ord == 0);
    CHECK(!p.rules[1].sel.name_only());
    CHECK(p.rules[2].policy == Policy::Discard);
    REQUIRE(p.def);
    CHECK(p.def->policy == Policy::Tolerate);
    CHECK(p.def->line == 6);
    CHECK(p.has_name_rules);
    CHECK(p.has_transfer);
    CHECK(!p.has_recon_rules);
}

TEST_CASE("dep: profile parses every directive, key, quote and comment") {
    const Profile p = parse_profile(fixture("full.prof"));
    REQUIRE(!p.fatal);
    CHECK(p.errors.empty());
    REQUIRE(p.rules.size() == 11);
    CHECK(p.rules[0].sel.name_glob == "my rt");
    CHECK(p.rules[0].when == When::Always);
    CHECK(p.rules[0].line == 4);  // CRLF line ends are stripped, line numbers count every line
    CHECK(p.rules[1].sel.name_glob == "quote\"d \\ back");
    CHECK(p.rules[1].sel.sig_glob == "2d:*");
    CHECK(p.rules[1].policy == Policy::Replicate);
    CHECK(p.rules[2].sel.format == "R16G16B16A16_SFLOAT");
    CHECK(p.rules[2].sel.w == 1707);
    CHECK(p.rules[2].sel.h == 960);
    CHECK(p.rules[2].sel.d == 0);
    CHECK(p.rules[3].sel.format.empty());  // format=* is "any"
    CHECK(p.rules[3].sel.w == 0);
    CHECK(p.rules[3].sel.h == 960);
    CHECK(p.rules[3].sel.d == 1);
    CHECK(p.rules[3].sel.layers == 6);
    CHECK(p.rules[3].sel.count == 5);
    CHECK(p.rules[4].sel.usage_has == 0xbf);
    CHECK(p.rules[5].sel.ord == -1);
    CHECK(p.rules[6].sel.ord == 12);
    CHECK(p.rules[7].sel.recon == Selector::Recon::Persistent);
    CHECK(p.rules[8].sel.recon == Selector::Recon::Unknown);
    CHECK(p.rules[9].sel.recon == Selector::Recon::Any);
    CHECK(p.rules[10].sel.name_glob == "a\\b");
    REQUIRE(p.def);
    CHECK(p.def->when == When::Always);
    CHECK(p.def->policy == Policy::Transfer);
    REQUIRE(p.recon.size() == 3);
    CHECK(p.recon[0].name == "TAA_History");
    CHECK(p.recon[0].ord == 0);
    CHECK(p.recon[0].bytes == 29491200);
    CHECK(p.recon[0].cls == ReconEntry::Class::Persistent);
    CHECK(p.recon[1].ord == -1);
    CHECK(p.recon[1].cls == ReconEntry::Class::Unknown);
    CHECK(p.recon[2].ord == 3);
    CHECK(p.recon[2].cls == ReconEntry::Class::Transient);
    CHECK(p.has_recon_rules);
}

TEST_CASE("dep: every error reason skips its line and keeps the rest") {
    const Profile p = parse_profile(fixture("errors.prof"));
    REQUIRE(!p.fatal);
    CHECK(has_error(p, 3, "unknown_directive"));
    CHECK(has_error(p, 4, "unknown_key"));
    CHECK(has_error(p, 5, "unknown_policy"));  // ruling 66: kept, read as transfer
    CHECK(has_error(p, 6, "bad_value"));
    CHECK(has_error(p, 7, "bad_number"));
    CHECK(has_error(p, 8, "bad_number"));
    CHECK(has_error(p, 9, "bad_number"));
    CHECK(has_error(p, 10, "bad_value"));
    CHECK(has_error(p, 11, "bad_value"));
    CHECK(has_error(p, 12, "bad_number"));
    CHECK(has_error(p, 13, "bad_number"));
    CHECK(has_error(p, 14, "bad_value"));
    CHECK(has_error(p, 15, "bad_value"));
    CHECK(has_error(p, 16, "bad_value"));
    CHECK(has_error(p, 17, "no_selector"));
    CHECK(has_error(p, 18, "no_policy"));
    CHECK(has_error(p, 19, "duplicate_key"));
    CHECK(has_error(p, 20, "expected_key_value"));
    CHECK(has_error(p, 21, "unterminated_quote"));
    CHECK(has_error(p, 22, "expected_key_value"));
    CHECK(has_error(p, 23, "selector_in_default"));
    CHECK(has_error(p, 24, "no_policy"));
    CHECK(has_error(p, 26, "duplicate_default"));
    CHECK(has_error(p, 27, "unsupported_in_2b"));
    CHECK(has_error(p, 28, "duplicate_version"));
    CHECK(has_error(p, 29, "missing_key"));
    CHECK(has_error(p, 30, "bad_value"));
    CHECK(has_error(p, 31, "bad_number"));
    CHECK(has_error(p, 32, "unknown_key"));
    CHECK(has_error(p, 33, "bad_value"));
    CHECK(has_error(p, 34, "unknown_directive"));
    CHECK(p.errors.size() == 31);
    // The error text carries the line itself.
    CHECK(p.errors[0] == "line 3: unknown_directive: frobnicate name=x policy=transfer");
    // The good lines around the bad ones survive.
    REQUIRE(p.rules.size() == 3);
    CHECK(p.rules[0].sel.name_glob == "ok");
    CHECK(p.rules[1].sel.name_glob == "x");
    CHECK(p.rules[1].policy == Policy::Transfer);
    CHECK(p.rules[2].sel.name_glob == "last");
    CHECK(p.rules[2].line == 35);
    REQUIRE(p.def);
    CHECK(p.def->line == 25);
    CHECK(p.def->policy == Policy::Discard);
}

TEST_CASE("dep: fatal profiles are ignored as a whole") {
    auto fatal = [](const char* f, const char* reason) {
        const Profile p = parse_profile(fixture(f));
        CHECK(p.fatal);
        CHECK(p.fatal_reason.find(reason) != std::string::npos);
        CHECK(p.rules.empty());
    };
    fatal("fatal_noversion.prof", "line 2: missing_version: image name=x policy=transfer");
    fatal("fatal_version2.prof", "line 1: unsupported_version: version 2");
    fatal("fatal_versionjunk.prof", "unsupported_version");
    fatal("fatal_empty.prof", "missing_version");
    fatal("fatal_comments_only.prof", "missing_version");
    // An unterminated quote before the version line is fatal too (the version cannot be read past it).
    CHECK(parse_profile("\"version 1\n").fatal);

    std::string big = "version 1\n";
    big.resize(kProfileMaxBytes, '#');
    CHECK(!parse_profile(big).fatal);
    big.push_back('#');
    const Profile pb = parse_profile(big);
    CHECK(pb.fatal);
    CHECK(pb.fatal_reason == "too_big");

    std::string many = "version 1\n";
    for (size_t i = 0; i < kProfileMaxRules; ++i) many += "image ord=" + std::to_string(i) + " policy=transfer\n";
    const Profile p4096 = parse_profile(many);
    CHECK(!p4096.fatal);
    CHECK(p4096.rules.size() == kProfileMaxRules);
    many += "image ord=99999 policy=transfer\n";
    const Profile p4097 = parse_profile(many);
    CHECK(p4097.fatal);
    CHECK(p4097.fatal_reason.find("too_many_rules") != std::string::npos);

    // The recon cap is a guard only: the shortest valid recon line is over 16 bytes, so 65536 of them pass 1 MiB and
    // the file is refused as too big first.
    std::string recon = "version 1\n";
    for (size_t i = 0; i <= kProfileMaxRecon; ++i) recon += "recon sig=x ord=* class=unknown\n";
    const Profile pr = parse_profile(recon);
    CHECK(pr.fatal);
    CHECK(pr.fatal_reason == "too_big");
    std::string r2 = "version 1\n";
    for (size_t i = 0; i < 1000; ++i) r2 += "recon sig=x ord=* class=unknown\n";
    CHECK(parse_profile(r2).recon.size() == 1000);
}

TEST_CASE("dep: match_image, first match wins, all selectors AND") {
    const Profile p = parse_profile(
        "version 1\n"
        "image name=TAA_* sig=2d:R16G16B16A16_SFLOAT:* policy=transfer\n"         // 2
        "image format=R16G16B16A16_SFLOAT extent=*x960 policy=replicate\n"        // 3
        "image usage_has=storage,sampled ord=2 policy=discard\n"                  // 4
        "image sig=2d:R16G16B16A16_SFLOAT:* ord=* mips=1 layers=1 samples=1 policy=tolerate when=always\n"  // 5
        "default policy=tolerate\n");
    REQUIRE(!p.fatal);
    const ImageDesc d = rt(1707, 960, 0x97);
    const std::string sig = image_sig(d, "R16G16B16A16_SFLOAT");
    Match m = match_image(p, d, sig, 0, "TAA_History");
    CHECK(m.rule == 0);
    CHECK(m.policy == Policy::Transfer);
    CHECK(m.line == 2);
    m = match_image(p, d, sig, 0, "");  // name= never matches an unnamed image, even with a broad glob
    CHECK(m.rule == 1);
    CHECK(m.policy == Policy::Replicate);
    const ImageDesc d2 = rt(1707, 961, 0x0c, 97);  // storage + sampled
    const std::string sig2 = image_sig(d2, "R16G16B16A16_SFLOAT");
    CHECK(match_image(p, d2, sig2, 1, "").rule == 3);  // ord 1 fails rule 4
    CHECK(match_image(p, d2, sig2, 2, "").rule == 2);
    const ImageDesc d3 = rt(64, 64, 0x10, 37);
    m = match_image(p, d3, image_sig(d3, "R8G8B8A8_UNORM"), 0, "x");
    CHECK(m.rule == -2);
    CHECK(m.policy == Policy::Tolerate);
    CHECK(m.line == 6);
    const Profile none = parse_profile("version 1\nimage name=x policy=transfer\n");
    m = match_image(none, d3, "s", 0, "y");
    CHECK(m.rule == -1);
    CHECK(m.policy == Policy::None);
    // name=* matches any named image.
    const Profile star = parse_profile("version 1\nimage name=* policy=discard\n");
    CHECK(match_image(star, d3, "s", 0, "y").rule == 0);
    CHECK(match_image(star, d3, "s", 0, "").rule == -1);
}

TEST_CASE("dep: recon lines and recon= selectors") {
    const std::string s_hist = "2d:R16G16B16A16_SFLOAT:2560x1440x1:m1:l1:s1:u0x8f:f0x0:t0";
    const std::string s_rt = "2d:B8G8R8A8_UNORM:2560x1440x1:m1:l1:s1:u0x13:f0x0:t0";
    const Profile p = parse_profile(
        "version 1\n"
        "image recon=persistent policy=transfer\n"
        "image recon=unknown policy=replicate\n"
        "image recon=any policy=discard\n"
        "recon sig=" + s_hist + " ord=1 name=\"TAA_History\" class=persistent\n"
        "recon sig=" + s_hist + " ord=1 class=unknown\n"
        "recon sig=" + s_rt + " ord=* class=persistent\n"
        "recon sig=2d:R8_UNORM:* ord=0 class=transient\n");
    REQUIRE(!p.fatal);
    const ImageDesc d;
    // Named recon line: by name, whatever the ordinal.
    CHECK(find_recon(p, s_hist, 7, "TAA_History") == 0);
    CHECK(match_image(p, d, s_hist, 7, "TAA_History").policy == Policy::Transfer);
    // Unnamed image of the same signature: the named line does not apply, the unnamed ord=1 line does.
    CHECK(find_recon(p, s_hist, 1, "") == 1);
    CHECK(match_image(p, d, s_hist, 1, "").policy == Policy::Replicate);
    CHECK(find_recon(p, s_hist, 2, "") == -1);
    CHECK(match_image(p, d, s_hist, 2, "").policy == Policy::None);
    // ord=*.
    CHECK(find_recon(p, s_rt, 99, "whatever") == 2);
    CHECK(match_image(p, d, s_rt, 99, "whatever").policy == Policy::Transfer);
    // Signature globs in recon lines (tools/afr_profile.py writes them when the table has no sig=).
    const std::string s_r8 = "2d:R8_UNORM:4x4x1:m1:l1:s1:u0x4:f0x0:t0";
    CHECK(find_recon(p, s_r8, 0, "") == 3);
    CHECK(match_image(p, d, s_r8, 0, "").policy == Policy::None);  // transient: recon=any does not hold
}

TEST_CASE("dep: candidacy at creation") {
    const Profile p = parse_profile(
        "version 1\n"
        "image name=only_a_name policy=transfer\n"
        "image name=Tex* format=BC7_UNORM_BLOCK policy=transfer\n"
        "image extent=4096x4096 usage_has=sampled policy=replicate\n");
    REQUIRE(!p.fatal);
    CHECK(candidate_usage(0x10));
    CHECK(candidate_usage(0x20));
    CHECK(candidate_usage(0x8));
    CHECK(!candidate_usage(0x1 | 0x2 | 0x4 | 0x80));
    const ImageDesc rtd = rt(64, 64, 0x10, 37);
    CHECK(is_candidate(nullptr, rtd, "x", 0));
    const ImageDesc tex = rt(256, 256, 0x6, 145);
    CHECK(!is_candidate(nullptr, tex, "2d:BC7_UNORM_BLOCK:256x256x1", 0));
    CHECK(is_candidate(&p, tex, "2d:BC7_UNORM_BLOCK:256x256x1", 0));  // rule 2 holds apart from its name
    const ImageDesc big = rt(4096, 4096, 0x6, 37);
    CHECK(is_candidate(&p, big, "2d:R8G8B8A8_UNORM:4096x4096x1", 0));
    const ImageDesc other = rt(128, 128, 0x6, 37);
    CHECK(!is_candidate(&p, other, "2d:R8G8B8A8_UNORM:128x128x1", 0));  // only the name-only rule could apply
}

TEST_CASE("dep: canonical dump") {
    const Profile p = parse_profile("version 1\nimage name=\"a \\\"b\" ord=3 policy=transfer\ndefault policy=discard\nrecon sig=s ord=* class=unknown\nbogus\n");
    const std::string d = dump_profile(p);
    CHECK(d ==
          "version 1\n"
          "fatal 0 \"\"\n"
          "flags name_rules=1 transfer=1 recon_rules=0\n"
          "rule line=2 name=\"a \\\"b\" sig=\"\" format=\"\" ord=3 w=0 h=0 d=0 mips=0 layers=0 samples=0 usage_has=0x0 recon=off policy=transfer when=written evidence=needed need_mips=* need_layers=*\n"
          "default line=3 name=\"\" sig=\"\" format=\"\" ord=-1 w=0 h=0 d=0 mips=0 layers=0 samples=0 usage_has=0x0 recon=off policy=discard when=written evidence=needed need_mips=* need_layers=*\n"
          "recon line=4 sig=\"s\" name=\"\" ord=-1 bytes=0 class=unknown\n"
          "error line 5: unknown_directive: bogus\n");
    CHECK(dump_profile(parse_profile("")) == "version 0\nfatal 1 \"missing_version\"\n");
    CHECK(parse_policy("transfer") == Policy::Transfer);
    CHECK(!parse_policy("none"));
    CHECK(parse_wait_mode("cpu") == WaitMode::Cpu);
    CHECK(!parse_wait_mode("sync_fd"));
    CHECK(std::string(to_string(WaitMode::Gpu)) == "gpu");
}

TEST_CASE("dep: ruling 68.10: policy=own_pair; a reader that does not know it reads transfer") {
    const Profile p = parse_profile("version 1\nimage ord=2 policy=own_pair\nimage ord=3 policy=own_pair\n");
    REQUIRE(p.rules.size() == 2);
    CHECK(p.rules[0].policy == Policy::OwnPair);
    CHECK(p.rules[1].policy == Policy::OwnPair);
    CHECK(p.has_transfer);
    CHECK(p.errors.empty());
    CHECK(std::string(to_string(Policy::OwnPair)) == "own_pair");
    CHECK(parse_policy("own_pair") == Policy::OwnPair);
    CHECK(!parse_policy("own_pairs"));
    // The reader before ruling 68.10 met an unknown policy word: the line kept as transfer (ruling 66's rule, the test above with
    // policy=teleport): the image is synchronised, never left out.
    const Profile old = parse_profile("version 1\nimage ord=2 policy=own_pairz\n");
    REQUIRE(old.rules.size() == 1);
    CHECK(old.rules[0].policy == Policy::Transfer);
    CHECK(has_error(old, 2, "unknown_policy"));
    const ImageDesc d;
    CHECK(match_image(p, d, "2d:R8_UNORM", 3, {}).policy == Policy::OwnPair);
}

TEST_CASE("dep: rulings 64-66: evidence=, need_mips=, need_layers=, policy=own, an unknown policy read as transfer") {
    const Profile p = parse_profile(
        "version 1\nimage ord=1 policy=transfer evidence=uncertain need_mips=0,2-4 need_layers=*\nimage ord=2 policy=own\n"
        "image ord=3 policy=transfer need_mips=5-1\nimage ord=4 policy=transfer need_layers=a\nimage ord=5 policy=transfer evidence=maybe\n"
        "image ord=6 policy=\nimage ord=7 policy=teleport\n");
    REQUIRE(p.rules.size() == 3);
    CHECK(p.rules[0].uncertain);
    CHECK(p.rules[0].mips.text() == "0,2-4");
    CHECK(p.rules[0].mips.has(0));
    CHECK(!p.rules[0].mips.has(1));
    CHECK(p.rules[0].mips.has(3));
    CHECK(p.rules[0].layers.all());
    CHECK(p.rules[1].policy == Policy::Own);
    CHECK(p.rules[2].sel.ord == 7);
    CHECK(p.rules[2].policy == Policy::Transfer);  // a policy this reader does not know must not leave the image out
    CHECK(p.has_transfer);
    CHECK(has_error(p, 4, "bad_value"));
    CHECK(has_error(p, 5, "bad_number"));
    CHECK(has_error(p, 6, "bad_value"));
    CHECK(has_error(p, 7, "bad_value"));
    CHECK(has_error(p, 8, "unknown_policy"));
    const ImageDesc d;
    const Match m = match_image(p, d, "2d:R8_UNORM", 1, {});
    CHECK(m.uncertain);
    CHECK(m.mips.text() == "0,2-4");
    std::string many = "version 1\nimage ord=1 policy=transfer need_mips=";
    for (int i = 0; i <= 64; ++i) many += (i ? "," : "") + std::to_string(i);
    CHECK(has_error(parse_profile(many + "\n"), 2, "bad_value"));
    // An older reader skips a line with a key it does not know (unknown_key): the writer's plain transfer line after it decides.
    const Profile old = parse_profile("version 1\nimage ord=1 policy=transfer zz_future=0\nimage ord=1 policy=transfer when=written\n");
    REQUIRE(old.rules.size() == 1);
    CHECK(has_error(old, 2, "unknown_key"));
    CHECK(match_image(old, d, "s", 1, {}).policy == Policy::Transfer);
}
