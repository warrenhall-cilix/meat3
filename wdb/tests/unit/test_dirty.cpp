// Dirty-page tracking (src/layer/mirror/dirty.{h,cpp}): the pure bitmap / span logic, a fake backend driving the same
// drain path as the layer, backend selection order, and each real backend's exactness where the kernel offers it.
#include <sys/mman.h>

#include <algorithm>
#include <cstring>
#include <map>
#include <memory>
#include <set>
#include <vector>

#include "doctest/doctest.h"
#include "layer/mirror/dirty.h"
#include "test_util.h"

using namespace wdb::mirror::dirty;

namespace {

using U = std::pair<uint64_t, uint64_t>;

std::vector<size_t> pages_of(PageBits& b) {
    std::vector<size_t> v;
    b.take_runs([&](size_t first, size_t n) {
        for (size_t i = 0; i < n; ++i) v.push_back(first + i);
    });
    return v;
}

// What the layer's copy loop does with a region's pending bits: the byte runs that would be copied.
std::vector<std::pair<uint64_t, uint64_t>> drain(PageBits& pending, uint64_t alloc_size, size_t page) {
    std::vector<std::pair<uint64_t, uint64_t>> out;
    pending.take_runs([&](size_t first, size_t count) {
        const ByteRun br = bytes_for_pages(first, count, alloc_size, page);
        if (br.len) out.emplace_back(br.off, br.len);
    });
    return out;
}

// A backend with a scripted write set: scan() reports exactly the pages "written" since the previous scan.
class FakeTracker final : public Tracker {
public:
    Backend backend() const override { return Backend::SoftDirty; }
    Range* add(uint8_t* base, size_t len, std::string*) override {
        auto* r = new Range;
        r->base = base;
        r->len = len;
        r->npages = len / page_size();
        r->pending.init(r->npages);
        ranges_.push_back(r);
        return r;
    }
    void remove(Range* r) override {
        ranges_.erase(std::remove(ranges_.begin(), ranges_.end(), r), ranges_.end());
        delete r;
    }
    bool scan(std::string*) override {
        ++scans;
        for (Range* r : ranges_) {
            if (!r->active.load()) continue;
            for (size_t p : written_[r]) r->pending.set(p);
            written_[r].clear();
        }
        return true;
    }
    void write(Range* r, size_t page) { written_[r].insert(page); }
    int scans = 0;

private:
    std::vector<Range*> ranges_;
    std::map<Range*, std::set<size_t>> written_;
};

}  // namespace

TEST_CASE("dirty: PageBits take_runs is exact and clears") {
    PageBits b;
    REQUIRE(b.init(200));
    for (size_t p : {0u, 1u, 2u, 63u, 64u, 65u, 130u, 199u}) b.set(p);
    CHECK(b.count() == 8);
    std::vector<std::pair<size_t, size_t>> runs;
    b.for_each_run([&](size_t f, size_t n) { runs.emplace_back(f, n); });
    CHECK(runs == std::vector<std::pair<size_t, size_t>>{{0, 3}, {63, 3}, {130, 1}, {199, 1}});  // a run crosses a word boundary
    CHECK(pages_of(b) == std::vector<size_t>{0, 1, 2, 63, 64, 65, 130, 199});
    CHECK(b.count() == 0);
    CHECK(pages_of(b).empty());
}

TEST_CASE("dirty: PageBits full words, ranges and clamping") {
    PageBits b;
    REQUIRE(b.init(300));
    b.set_range(10, 200);  // spans three words, one of them complete
    CHECK(b.count() == 200);
    CHECK_FALSE(b.test(9));
    CHECK(b.test(10));
    CHECK(b.test(209));
    CHECK_FALSE(b.test(210));
    std::vector<std::pair<size_t, size_t>> runs;
    b.take_runs([&](size_t f, size_t n) { runs.emplace_back(f, n); });
    CHECK(runs == std::vector<std::pair<size_t, size_t>>{{10, 200}});
    b.set_range(290, 100);  // clamped to npages
    CHECK(b.count() == 10);
    b.set_range(400, 5);    // entirely outside
    CHECK(b.count() == 10);
    b.set_all();
    CHECK(b.count() == 300);
}

TEST_CASE("dirty: page spans and byte runs") {
    constexpr size_t P = 4096;
    PageSpan s = pages_for_range(0, ~uint64_t{0}, 10000, P);
    CHECK(s.first == 0);
    CHECK(s.count == 3);
    s = pages_for_range(4095, 2, 10000, P);  // straddles a page boundary
    CHECK(s.first == 0);
    CHECK(s.count == 2);
    s = pages_for_range(4096, 4096, 10000, P);
    CHECK(s.first == 1);
    CHECK(s.count == 1);
    s = pages_for_range(8192, 1 << 20, 10000, P);  // size past the end clamps
    CHECK(s.first == 2);
    CHECK(s.count == 1);
    CHECK(pages_for_range(10000, 1, 10000, P).count == 0);
    CHECK(pages_for_range(0, 0, 10000, P).count == 0);

    ByteRun r = bytes_for_pages(0, 3, 10000, P);  // the last page is partial: clipped to the allocation
    CHECK(r.off == 0);
    CHECK(r.len == 10000);
    r = bytes_for_pages(2, 1, 10000, P);
    CHECK(r.off == 8192);
    CHECK(r.len == 10000 - 8192);
    CHECK(bytes_for_pages(3, 1, 10000, P).len == 0);  // page-aligned shadow longer than the allocation
    CHECK(bytes_for_pages(0, 0, 10000, P).len == 0);
}

TEST_CASE("dirty: pagemap entry rule") {
    constexpr uint64_t SD = 1ull << 55, SW = 1ull << 62, PR = 1ull << 63;
    CHECK(pagemap_entry_dirty(SD | PR));
    CHECK(pagemap_entry_dirty(SD | SW));
    CHECK_FALSE(pagemap_entry_dirty(SD));  // a fresh VMA reports soft-dirty on pages that were never touched
    CHECK_FALSE(pagemap_entry_dirty(PR));
    CHECK_FALSE(pagemap_entry_dirty(0));
}

TEST_CASE("dirty: backend names and the fall-back chain") {
    Backend b = Backend::FullCopy;
    bool autosel = false;
    CHECK(parse_backend("", &b, &autosel));
    CHECK(autosel);
    CHECK(parse_backend("auto", &b, &autosel));
    CHECK(autosel);
    for (Backend x : {Backend::UffdAsync, Backend::UffdSync, Backend::SoftDirty, Backend::FullCopy, Backend::Diff}) {
        CHECK(parse_backend(to_string(x), &b, &autosel));
        CHECK_FALSE(autosel);
        CHECK(b == x);
    }
    CHECK_FALSE(parse_backend("uffd", &b, &autosel));
    CHECK_FALSE(parse_backend("FULLCOPY", &b, &autosel));

    Backend chain[5];
    // auto: uffd_async, uffd_sync, fullcopy. soft_dirty has an unfixable scan-to-clear race, so auto never picks it.
    CHECK(candidate_chain(true, Backend::FullCopy, chain) == 3);
    CHECK(chain[0] == Backend::UffdAsync);
    CHECK(chain[1] == Backend::UffdSync);
    CHECK(chain[2] == Backend::FullCopy);
    CHECK(candidate_chain(false, Backend::UffdAsync, chain) == 3);  // nor is it a fall-back of an explicit uffd request
    CHECK(chain[2] == Backend::FullCopy);
    CHECK(candidate_chain(false, Backend::UffdSync, chain) == 2);   // an unavailable request falls to the ones below it only
    CHECK(chain[0] == Backend::UffdSync);
    CHECK(chain[1] == Backend::FullCopy);
    CHECK(candidate_chain(false, Backend::SoftDirty, chain) == 2);  // used only when explicitly requested
    CHECK(chain[0] == Backend::SoftDirty);
    CHECK(chain[1] == Backend::FullCopy);
    CHECK(candidate_chain(false, Backend::FullCopy, chain) == 1);
    CHECK(candidate_chain(true, Backend::FullCopy, chain) == 3);  // the testing backend is never part of auto
    CHECK(candidate_chain(false, Backend::Diff, chain) == 2);
    CHECK(chain[0] == Backend::Diff);
    CHECK(chain[1] == Backend::FullCopy);
}

TEST_CASE("dirty: fake backend, dirty set is exact across passes") {
    FakeTracker t;
    const size_t P = page_size();
    const uint64_t alloc = 10 * P + 100;  // 11 pages, the last one partial
    uint8_t* fake = reinterpret_cast<uint8_t*>(0x100000);
    Range* r = t.add(fake, 11 * P, nullptr);
    r->active = true;
    std::string err;

    t.write(r, 2);
    t.write(r, 3);
    t.write(r, 10);
    REQUIRE(t.scan(&err));
    auto runs = drain(r->pending, alloc, P);
    REQUIRE(runs.size() == 2);
    CHECK(runs[0] == U(2 * P, 2 * P));
    CHECK(runs[1] == U(10 * P, 100));  // clipped to the allocation size

    REQUIRE(t.scan(&err));  // nothing written since: nothing to copy
    CHECK(drain(r->pending, alloc, P).empty());

    t.write(r, 3);  // a re-write of a page that was reported before is reported again
    REQUIRE(t.scan(&err));
    runs = drain(r->pending, alloc, P);
    REQUIRE(runs.size() == 1);
    CHECK(runs[0] == U(3 * P, P));

    r->active = false;  // an unmapped region is not scanned: its writes wait for the next map
    t.write(r, 5);
    REQUIRE(t.scan(&err));
    CHECK(r->pending.count() == 0);
    r->active = true;
    REQUIRE(t.scan(&err));
    CHECK(pages_of(r->pending) == std::vector<size_t>{5});
    t.remove(r);
}

TEST_CASE("dirty: selection order is the documented one and logged once") {
    // The knob is only read by the first call in a process; whatever it picked must be a real backend that passed self_test.
    const Selection& s = select_backend("");
    std::string why;
    std::string err;
    auto t = make_tracker(s.backend, s.sync_strict, &err);
    REQUIRE(t);
    CHECK(self_test(*t, &why));
    CHECK(&select_backend("fullcopy") == &s);  // decided once per process
}

namespace {
// Exactness of one real backend, the same sequence as the layer's self-test plus a larger range and a re-arm check.
void exercise(Backend b) {
    std::string err;
    std::unique_ptr<Tracker> t = make_tracker(b, false, &err);
    if (!t) {
        MESSAGE("backend " << std::string(to_string(b)) << " unavailable here: " << err);
        return;
    }
    if (!self_test(*t, &err)) {  // the object exists but the kernel does not deliver (e.g. soft-dirty compiled out)
        MESSAGE("backend " << std::string(to_string(b)) << " unavailable here: " << err);
        return;
    }
    const size_t P = page_size();
    constexpr size_t N = 200;
    void* mem = mmap(nullptr, N * P, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    REQUIRE(mem != MAP_FAILED);
#ifdef MADV_NOHUGEPAGE  // Linux only: keep the tracking granularity at one page
    madvise(mem, N * P, MADV_NOHUGEPAGE);
#endif
    uint8_t* base = static_cast<uint8_t*>(mem);
    Range* r = t->add(base, N * P, &err);
    if (!r) {
        MESSAGE("backend " << std::string(to_string(b)) << " cannot track a range here: " << err);
        munmap(mem, N * P);
        return;
    }
    r->active = true;
    uint8_t stamp = 0;  // a new value per write: the diff backend only sees changes
    auto touch = [&](size_t p) { *reinterpret_cast<volatile uint8_t*>(base + p * P + 1) = ++stamp; };
    auto scan_pages = [&]() {
        std::string e;
        REQUIRE_MESSAGE(t->scan(&e), e);
        return pages_of(r->pending);
    };
    // The self-test covers sparse writes; add one across a bitmap word boundary and a dense run.
    for (size_t p : {0u, 63u, 64u, 150u}) touch(p);
    CHECK(scan_pages() == std::vector<size_t>{0, 63, 64, 150});
    CHECK(scan_pages().empty());
    for (size_t p = 100; p < 140; ++p) touch(p);
    std::vector<size_t> want;
    for (size_t p = 100; p < 140; ++p) want.push_back(p);
    CHECK(scan_pages() == want);
    touch(63);  // pages reported earlier are armed again
    CHECK(scan_pages() == std::vector<size_t>{63});
    r->active = false;  // inactive ranges are not scanned
    touch(7);
    CHECK(scan_pages().empty());
    t->remove(r);
    munmap(mem, N * P);
}
}  // namespace

TEST_CASE("dirty: uffd_async exactness (where the kernel allows it)" * doctest::test_suite("dirty_backends") * WDB_LINUX_ONLY) { exercise(Backend::UffdAsync); }
TEST_CASE("dirty: uffd_sync exactness (where the kernel allows it)" * doctest::test_suite("dirty_backends") * WDB_LINUX_ONLY) { exercise(Backend::UffdSync); }
TEST_CASE("dirty: soft_dirty exactness (where the kernel allows it)" * doctest::test_suite("dirty_backends") * WDB_LINUX_ONLY) { exercise(Backend::SoftDirty); }

TEST_CASE("dirty: diff (testing backend) is exact on any kernel") { exercise(Backend::Diff); }

TEST_CASE("dirty: fullcopy reports every page of an active range") {
    std::string err;
    auto t = make_tracker(Backend::FullCopy, true, &err);
    REQUIRE(t);
    const size_t P = page_size();
    void* mem = mmap(nullptr, 8 * P, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    REQUIRE(mem != MAP_FAILED);
    Range* r = t->add(static_cast<uint8_t*>(mem), 8 * P, &err);
    REQUIRE(r);
    REQUIRE(t->scan(&err));
    CHECK(r->pending.count() == 0);  // inactive: the application has it unmapped
    r->active = true;
    REQUIRE(t->scan(&err));
    CHECK(pages_of(r->pending).size() == 8);
    t->remove(r);
    munmap(mem, 8 * P);
}

// Defence in depth for a leaked range (memory.cpp shadow_teardown): a range that overlaps a registered one is refused, so a
// stale range at a reused address can never take the faults meant for a new one.
TEST_CASE("dirty: a range overlapping a registered one is refused") {
    for (Backend b : {Backend::FullCopy, Backend::Diff}) {
        CAPTURE(to_string(b));
        std::string err;
        auto t = make_tracker(b, true, &err);
        REQUIRE(t);
        const size_t P = page_size();
        void* mem = mmap(nullptr, 8 * P, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        REQUIRE(mem != MAP_FAILED);
        uint8_t* base = static_cast<uint8_t*>(mem);
        Range* r = t->add(base + 2 * P, 4 * P, &err);
        REQUIRE(r);
        err.clear();
        CHECK(t->add(base + 2 * P, 4 * P, &err) == nullptr);  // the same range
        CHECK(err.find("overlaps") != std::string::npos);
        CHECK(t->add(base, 3 * P, &err) == nullptr);          // overlaps the start
        CHECK(t->add(base + 5 * P, 3 * P, &err) == nullptr);  // overlaps the end
        Range* lo = t->add(base, 2 * P, &err);                // adjacent: fine
        Range* hi = t->add(base + 6 * P, 2 * P, &err);
        CHECK(lo);
        CHECK(hi);
        t->remove(r);
        Range* again = t->add(base + 2 * P, 4 * P, &err);  // after remove the address is free again
        CHECK(again);
        t->remove(again);
        t->remove(lo);
        t->remove(hi);
        munmap(mem, 8 * P);
    }
}

TEST_CASE("dirty: shared tracker is reference counted and restartable") {
    Tracker* a = acquire("");
    REQUIRE(a);
    Tracker* b = acquire("");
    CHECK(a == b);
    release();
    release();  // last reference: destroyed (the uffd handler thread, if any, is joined here)
    Tracker* c = acquire("");  // a new device later in the process gets a fresh one
    REQUIRE(c);
    release();
}
