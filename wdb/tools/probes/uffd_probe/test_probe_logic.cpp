#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest/doctest.h"
#include "probe_logic.h"

using namespace uffdprobe;

TEST_CASE("percentile uses nearest rank") {
    std::vector<uint64_t> v;
    for (uint64_t i = 1; i <= 100; ++i) v.push_back(i);
    CHECK(percentile_sorted(v, 50) == 50);
    CHECK(percentile_sorted(v, 99) == 99);
    CHECK(percentile_sorted(v, 100) == 100);
    CHECK(percentile_sorted(v, 0) == 1);
    CHECK(percentile_sorted({}, 99) == 0);
    CHECK(percentile_sorted({7}, 99) == 7);
}

TEST_CASE("compute_stats sorts and summarises") {
    std::vector<uint64_t> v = {5, 1, 3, 2, 4};
    Stats s = compute_stats(v);
    CHECK(s.count == 5);
    CHECK(s.mean == doctest::Approx(3.0));
    CHECK(s.p50 == 3);
    CHECK(s.max == 5);
    std::vector<uint64_t> e;
    CHECK(compute_stats(e).count == 0);
}

TEST_CASE("random_subset sets exactly k pages, deterministically") {
    auto a = random_subset(1000, 123, 42);
    auto b = random_subset(1000, 123, 42);
    auto c = random_subset(1000, 123, 43);
    CHECK(a == b);
    CHECK(a != c);
    uint32_t n = 0;
    for (auto x : a) n += x;
    CHECK(n == 123);
    CHECK(random_subset(10, 50, 1) == std::vector<uint8_t>(10, 1));
}

TEST_CASE("permutation covers every index once") {
    auto p = make_permutation(500, 7);
    std::vector<uint8_t> seen(500, 0);
    for (auto i : p) seen[i]++;
    for (auto s : seen) CHECK(s == 1);
}

TEST_CASE("compare_dirty classifies missing and extra") {
    CHECK(compare_dirty({1, 0, 1}, {1, 0, 1}).exact());
    auto d = compare_dirty({1, 0, 1, 0}, {1, 1, 0, 0});
    CHECK(d.expected == 2);
    CHECK(d.reported == 2);
    CHECK(d.missing == 1);
    CHECK(d.extra == 1);
    CHECK(d.first_bad == 1);
    CHECK(!d.exact());
    auto s = compare_dirty({1, 1}, {1});  // short actual is zero-padded
    CHECK(s.missing == 1);
    CHECK(s.first_bad == 1);
}

TEST_CASE("kv formatting round-trips and stays on one line") {
    CHECK(kv_line("a b/c", "x\ny") == "a_b_c=x y\n");
    std::string k, v;
    CHECK(parse_kv("env.uname=6.9.1-arch=x\n", &k, &v));
    CHECK(k == "env.uname");
    CHECK(v == "6.9.1-arch=x");
    CHECK(!parse_kv("# summary line=1", &k, &v));
    CHECK(!parse_kv("no equals", &k, &v));
    CHECK(!parse_kv("=novalue", &k, &v));
    CHECK(parse_kv("empty=", &k, &v));
    CHECK(v.empty());
}

TEST_CASE("formatters") {
    CHECK(fmt_double(1.23456, 2) == "1.23");
    CHECK(fmt_double(std::nan("")) == "nan");
    CHECK(hex64(0x8001) == "0x8001");
}

TEST_CASE("status_field extracts values") {
    const char* t = "Name:\tuffd\nSeccomp:\t2\nSeccomp_filters:\t1\nCapEff:\t0000000000000000\n";
    CHECK(status_field(t, "Seccomp") == "2");
    CHECK(status_field(t, "Seccomp_filters") == "1");
    CHECK(status_field(t, "CapEff") == "0000000000000000");
    CHECK(status_field(t, "Missing").empty());
}

TEST_CASE("errno_name") {
    CHECK(std::string(errno_name(EPERM)) == "EPERM");
    CHECK(std::string(errno_name(0)) == "OK");
    CHECK(std::string(errno_name(99999)) == "E?");
}

static Candidate cand(const char* n, bool av, bool ex, bool kr, double ov) {
    Candidate c;
    c.name = n; c.available = av; c.exact = ex; c.kread_ok = kr; c.overhead_ms = ov;
    return c;
}

TEST_CASE("choose_path takes the first qualifying candidate in preference order") {
    Thresholds th;
    auto v = choose_path({cand("uffd_async", true, true, true, 0.4), cand("uffd_sync", true, true, true, 0.1)}, th);
    CHECK(v.path == "uffd_async");
}

TEST_CASE("choose_path skips rejected candidates and explains") {
    Thresholds th;
    auto v = choose_path({cand("uffd_async", false, false, false, 0),
                          cand("uffd_sync", true, true, false, 0.2),
                          cand("soft_dirty", true, true, true, 0.9)}, th);
    CHECK(v.path == "soft_dirty");
}

TEST_CASE("choose_path returns none with best-effort when everything is too slow") {
    Thresholds th;
    auto v = choose_path({cand("uffd_sync", true, true, true, 40.0), cand("soft_dirty", true, true, true, 3.0)}, th);
    CHECK(v.path == "none");
    CHECK(v.best_effort == "soft_dirty");
    CHECK(v.reason.find("uffd_sync: overhead 40.000 ms > 1.000 ms") != std::string::npos);
}

TEST_CASE("choose_path rejects inexact and missing data") {
    Thresholds th;
    auto v = choose_path({cand("uffd_async", true, false, true, 0.1), cand("uffd_sync", true, true, true, std::nan(""))}, th);
    CHECK(v.path == "none");
    CHECK(v.best_effort == "none");
    CHECK(v.reason.find("not exact") != std::string::npos);
    CHECK(v.reason.find("no throughput data") != std::string::npos);
}

TEST_CASE("threshold is configurable and inclusive") {
    Thresholds th;
    th.max_overhead_ms_32mib = 5.0;
    CHECK(choose_path({cand("soft_dirty", true, true, true, 5.0)}, th).path == "soft_dirty");
}
