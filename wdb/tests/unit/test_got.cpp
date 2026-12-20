// WP12 unit tests: the WDB_TEST_ISOLATE=got GOT-patch machinery (src/layer/mirror/isolate.*).
//
// The pure helpers (parse/strings, fdinfo_value, the client-id / file-compare / window verdicts, page_writable) and the
// isolation verdict table (finalise_iso through decide_report) run everywhere. On Linux the GOT core (scan_got, got_store;
// docs/WP12_GOT_CORE.md) is exercised against test DSOs that import a symbol from a provider DSO in every relocation shape it
// must handle - lazy binding without RELRO, lazy binding in an object with RELRO, `-z now -z relro`, and `-fno-plt`
// (GLOB_DAT) - plus two fake drivers importing amdgpu_device_initialize(2) from a fake libdrm, so IsoWindow::open/close run
// end to end: routing on one thread only, concurrent callers, two slots, an install that fails (rollback) and a restore that
// fails (the slot stays on the hook), the last two in a forked child where seccomp denies mprotect. Layouts no linker flag
// produces (DT_RELASZ spanning .rela.plt, no section headers, a slot in RELRO's last partial page) come from patched copies.
#include <doctest/doctest.h>

#include <atomic>
#include <string>
#include <thread>
#include <vector>

#include "layer/mirror/icd.h"
#include "layer/mirror/isolate.h"
#include "layer/mirror/memory.h"
#include "layer/mirror/topology.h"
#include "test_util.h"

#if defined(__linux__)
#include <unistd.h>
#endif

#if defined(WDB_GOT_DSO_DIR) && defined(__linux__)
#include <dlfcn.h>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>

#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <elf.h>
#include <link.h>
#define WDB_GOT_DSO 1
#endif

using namespace wdb::mirror;

TEST_CASE("got: parse and enum strings") {
    CHECK(parse_isolation("got") == IsolationMode::Got);
    CHECK(parse_isolation("GOT") == IsolationMode::Got);
    CHECK(std::string(to_string(IsolationMode::Got)) == "got");
    CHECK(std::string(to_string(IsolationMode::None)) == "none");
    CHECK(std::string(to_string(IsolationMode::Dlmopen)) == "dlmopen");

    CHECK(std::string(to_string(IsoFail::None)) == "none");
    CHECK(std::string(to_string(IsoFail::NoSlot)) == "no_slot");
    CHECK(std::string(to_string(IsoFail::NoInit2)) == "no_init2");
    CHECK(std::string(to_string(IsoFail::Interposed)) == "interposed");
    CHECK(std::string(to_string(IsoFail::Mprotect)) == "mprotect");
    CHECK(std::string(to_string(IsoFail::NoCall)) == "no_call");
    CHECK(std::string(to_string(IsoFail::Init2Failed)) == "init2_failed");
    CHECK(std::string(to_string(IsoFail::MultiCall)) == "multi_call");
    CHECK(std::string(to_string(IsoFail::Restore)) == "restore");
    CHECK(std::string(to_string(IsoFail::ClientIdShared)) == "client_id_shared");
    CHECK(std::string(to_string(IsoFail::Replay)) == "replay");

    CHECK(std::string(to_string(IsoState::Off)) == "off");
    CHECK(std::string(to_string(IsoState::TwoCardNoop)) == "noop");
    CHECK(std::string(to_string(IsoState::Ran)) == "ran");
    CHECK(std::string(to_string(ClientId::Unique)) == "unique");
    CHECK(std::string(to_string(ClientId::Shared)) == "shared");
    CHECK(std::string(to_string(ClientId::Unknown)) == "unknown");
}

TEST_CASE("got: fdinfo_value parses drm-client-id") {
    const std::string fdinfo =
        "pos:\t0\n"
        "flags:\t02100002\n"
        "drm-driver:\tamdgpu\n"
        "drm-client-id:\t4215\n"
        "drm-engine-gfx:\t12345 ns\n";
    CHECK(fdinfo_value(fdinfo, "drm-client-id") == "4215");
    CHECK(fdinfo_value(fdinfo, "drm-driver") == "amdgpu");
    CHECK(fdinfo_value(fdinfo, "drm-engine-gfx") == "12345 ns");
    CHECK(fdinfo_value(fdinfo, "absent") == "");
    CHECK(fdinfo_value("", "drm-client-id") == "");
    // A space-separated form, and no trailing newline.
    CHECK(fdinfo_value("drm-client-id: 7", "drm-client-id") == "7");
}

TEST_CASE("got: judge_client_ids (never name equality)") {
    CHECK(judge_client_ids("10", {"11", "12"}) == ClientId::Unique);
    CHECK(judge_client_ids("10", {"11", "10"}) == ClientId::Shared);   // another fd shares B's drm-client-id => same VM
    CHECK(judge_client_ids("", {"11"}) == ClientId::Unknown);          // B's id unknown => not proven
    CHECK(judge_client_ids("10", {}) == ClientId::Unknown);            // no evidence never means "distinct"
    CHECK(judge_client_ids("10", {""}) == ClientId::Unknown);          // an unknown other: not proven
    CHECK(judge_client_ids("10", {"11", ""}) == ClientId::Unknown);    // one unknown among knowns: not proven
    CHECK(judge_client_ids("10", {"", "10"}) == ClientId::Shared);     // a definite share wins over an unknown
}

TEST_CASE("got: judge_file_compare (kcmp fallback)") {
    CHECK(judge_file_compare({1, 1}) == ClientId::Unique);     // all different open files
    CHECK(judge_file_compare({1, 0}) == ClientId::Shared);     // one is the same open file => same VM
    CHECK(judge_file_compare({1, -1}) == ClientId::Unknown);   // a comparison failed => not proven
    CHECK(judge_file_compare({}) == ClientId::Unknown);        // nothing to compare against: no evidence, not "distinct"
    CHECK(judge_file_compare({0, -1}) == ClientId::Shared);    // a definite share wins over an unknown
}

TEST_CASE("got: judge_window") {
    CHECK(judge_window(1, 0, true) == IsoFail::None);
    CHECK(judge_window(0, 0, true) == IsoFail::NoCall);
    CHECK(judge_window(2, 0, true) == IsoFail::MultiCall);    // the verified handle may not be the winsys's
    CHECK(judge_window(1, 1, true) == IsoFail::Init2Failed);
    CHECK(judge_window(0, 1, true) == IsoFail::Init2Failed);  // init2 failed, the original ran: not isolated
    CHECK(judge_window(1, 0, false) == IsoFail::Restore);     // a slot still points at the hook: always a fallback
    CHECK(judge_window(2, 1, false) == IsoFail::Restore);     // restore outranks everything
}

namespace {
// A RADV-like identity (not lavapipe, so the host-rung ladder is the plain one).
DeviceIdentity radv_id() {
    DeviceIdentity id;
    id.vendor_id = 0x1002;
    id.has_driver = true;
    id.driver_id = static_cast<uint32_t>(VK_DRIVER_ID_MESA_RADV);
    id.has_id = true;
    id.device_uuid.fill(1);
    return id;
}
}  // namespace

TEST_CASE("got: finalise_iso verdict table") {
    const DeviceIdentity a = radv_id();
    DeviceIdentity other = a;
    other.device_uuid.fill(9);

    // One row: what icd_create_device / verify_isolation produced, the probes, the forcing knobs, and the expected verdict.
    struct Row {
        const char* name;
        IsoState state;
        IsoFail window_fail;  // from the window / client-id check
        Tri replay;
        Tri va;
        ExecForce force;
        bool force_shadow;
        bool two_card;
        IsoFail fail;
        Topology topo;
        BExec exec;
        HostRung rung;
    };
    const Row rows[] = {
        // proven: one card, two VMs; VA overlap is supporting evidence only (unknown or no does not fail)
        {"ok", IsoState::Ran, IsoFail::None, Tri::Yes, Tri::Unknown, ExecForce::Auto, false, false, IsoFail::None,
         Topology::SameIso, BExec::Full, HostRung::Dmabuf},
        {"ok va=yes", IsoState::Ran, IsoFail::None, Tri::Yes, Tri::Yes, ExecForce::Auto, false, false, IsoFail::None,
         Topology::SameIso, BExec::Full, HostRung::Dmabuf},
        {"ok va=no", IsoState::Ran, IsoFail::None, Tri::Yes, Tri::No, ExecForce::Auto, false, false, IsoFail::None,
         Topology::SameIso, BExec::Full, HostRung::Dmabuf},
        // an explicit WDB_TEST_B_EXEC=record_only is respected: isolation ok, B still only records
        {"ok forced record_only", IsoState::Ran, IsoFail::None, Tri::Yes, Tri::Unknown, ExecForce::RecordOnly, false, false,
         IsoFail::None, Topology::SameIso, BExec::RecordOnly, HostRung::DirectA},
        {"ok forced record_only + shadow", IsoState::Ran, IsoFail::None, Tri::Yes, Tri::Unknown, ExecForce::RecordOnly, true,
         false, IsoFail::None, Topology::SameIso, BExec::RecordOnly, HostRung::Dmabuf},  // shadow: no direct_a, normal ladder
        {"ok + force_shadow", IsoState::Ran, IsoFail::None, Tri::Yes, Tri::Unknown, ExecForce::Auto, true, false, IsoFail::None,
         Topology::SameIso, BExec::Full, HostRung::Dmabuf},
        // replay is the proof: anything but yes falls back
        {"replay no", IsoState::Ran, IsoFail::None, Tri::No, Tri::Yes, ExecForce::Auto, false, false, IsoFail::Replay,
         Topology::SameShared, BExec::RecordOnly, HostRung::DirectA},
        {"replay unknown", IsoState::Ran, IsoFail::None, Tri::Unknown, Tri::Unknown, ExecForce::Auto, false, false,
         IsoFail::Replay, Topology::SameShared, BExec::RecordOnly, HostRung::DirectA},
        // a fallback is record_only even when full execution was forced
        {"fallback forced full", IsoState::Ran, IsoFail::NoSlot, Tri::No, Tri::Unknown, ExecForce::Full, false, false,
         IsoFail::NoSlot, Topology::SameShared, BExec::RecordOnly, HostRung::DirectA},
        {"fallback + force_shadow", IsoState::Ran, IsoFail::NoSlot, Tri::No, Tri::Unknown, ExecForce::Auto, true, false,
         IsoFail::NoSlot, Topology::SameShared, BExec::RecordOnly, HostRung::Dmabuf},
        // two cards: nothing patched, nothing overridden (host rung hostptr: ruling 48, two physical devices never take dmabuf)
        {"two-card noop", IsoState::TwoCardNoop, IsoFail::None, Tri::Unknown, Tri::Unknown, ExecForce::Auto, false, true,
         IsoFail::None, Topology::TwoCard, BExec::Full, HostRung::Hostptr},
        // not requested: the probes decide alone
        {"off", IsoState::Off, IsoFail::None, Tri::No, Tri::Unknown, ExecForce::Auto, false, false, IsoFail::None,
         Topology::SameShared, BExec::RecordOnly, HostRung::DirectA},
    };

    auto run = [&](const Row& w) {
        ProbeInput in;
        in.a_id = &a;
        in.b_id = w.two_card ? &other : &a;
        in.app_bda = true;
        in.force = w.force;
        in.force_shadow = w.force_shadow;
        in.iso.state = w.state;
        in.iso.fail = w.window_fail;
        TopologyReport r;
        r.replay.ran = true;
        r.replay.outcome = w.replay;
        r.va.ran = true;
        r.va.outcome = w.va;
        r.dmabuf.outcome = Tri::Yes;
        r.hostptr.outcome = Tri::Yes;
        decide_report(in, &r);
        return r;
    };

    for (const Row& w : rows) {
        const std::string row = w.name;
        CAPTURE(row);
        TopologyReport r = run(w);
        CHECK(r.iso.fail == w.fail);
        CHECK(r.topology == w.topo);
        CHECK(r.caps.b_exec == w.exec);
        CHECK(r.caps.host_rung == w.rung);
        if (w.state == IsoState::Ran && w.fail == IsoFail::None) {
            CHECK(r.caps.vm_isolated == Tri::Yes);
            CHECK(r.basis == "got_isolate");
            CHECK(r.iso.va == std::string(to_string(w.va)));  // logged, never decisive
        }
    }

    // Every window reason falls back to record_only (replay=yes, so only the window's verdict decides), forced full or not.
    const IsoFail window_reasons[] = {IsoFail::NoSlot,      IsoFail::NoInit2,     IsoFail::Interposed,
                                      IsoFail::Mprotect,    IsoFail::NoCall,      IsoFail::Init2Failed,
                                      IsoFail::MultiCall,   IsoFail::Restore,     IsoFail::ClientIdShared};
    for (IsoFail f : window_reasons) {
        const std::string reason = to_string(f);
        CAPTURE(reason);
        Row w{"window", IsoState::Ran, f, Tri::Yes, Tri::Yes, ExecForce::Auto, false, false,
              f, Topology::SameIso, BExec::RecordOnly, HostRung::DirectA};
        TopologyReport r = run(w);
        CHECK(r.iso.fail == f);
        CHECK(r.caps.b_exec == BExec::RecordOnly);
        CHECK(r.caps.host_rung == HostRung::DirectA);
        CHECK(r.basis != "got_isolate");
        w.force = ExecForce::Full;
        CHECK(run(w).caps.b_exec == BExec::RecordOnly);
    }

    // WDB_TEST_MEM=no_shared on an isolated B: the device rung stays dmabuf, but every upload allocation is capped at shadow
    // (memory.h decide_alloc), so the shadow path is what the iso stage-1 runs exercise.
    TopologyReport ok = run(rows[0]);
    REQUIRE(ok.caps.host_rung == HostRung::Dmabuf);
    MemTestFlags no_shared;
    no_shared.no_shared = true;
    const VkMemoryPropertyFlags upload = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    CHECK(decide_alloc(upload, false, ok.caps.host_rung, no_shared).rung == HostRung::Shadow);
    CHECK(decide_alloc(upload, false, ok.caps.host_rung).rung == HostRung::Dmabuf);
}

TEST_CASE("got: verify_isolation without evidence is never unique" * WDB_LINUX_ONLY) {
    // No routed fd at all.
    IsoEvidence none;
    none.calls = 1;
    verify_isolation(&none);
    CHECK(none.client == ClientId::Unknown);
    CHECK(none.fail == IsoFail::ClientIdShared);
#if defined(__linux__)
    // An fd that is not a /dev/dri node (so not in the DRM snapshot), and no other amdgpu DRM fd in this process.
    int p[2];
    REQUIRE(pipe(p) == 0);
    IsoEvidence ev;
    ev.calls = 1;
    ev.b_fd = p[0];
    verify_isolation(&ev);
    CHECK(ev.client == ClientId::Unknown);
    CHECK(ev.fail == IsoFail::ClientIdShared);
    close(p[0]);
    close(p[1]);
#endif
}

TEST_CASE("got: page_writable" * WDB_LINUX_ONLY) {
    int on_stack = 0;
    CHECK(page_writable(reinterpret_cast<uintptr_t>(&on_stack)));
    // A function's code page is not writable (W^X).
    CHECK_FALSE(page_writable(reinterpret_cast<uintptr_t>(&judge_file_compare)));
}

#if defined(WDB_GOT_DSO)

namespace {
std::string dso(const char* name) { return std::string(WDB_GOT_DSO_DIR) + "/" + name; }

struct Dso {
    void* h = nullptr;
    explicit Dso(const char* name) { h = dlopen(dso(name).c_str(), RTLD_NOW | RTLD_LOCAL); }
    ~Dso() { if (h) dlclose(h); }
};

// A test hook standing in for the GOT target; routes on its own thread-local flag, as the real hook routes on t_isolate.
thread_local bool g_test_route = false;
extern "C" int test_got_hook(int x) { return g_test_route ? -x : x + 1; }

// The fake libdrm's counters (fake_drm.c), reached through the fake driver's dependency.
struct FakeDrm {
    int (*init_calls)() = nullptr;
    int (*init2_calls)() = nullptr;
    int (*last_dedup)() = nullptr;
    void (*reset)() = nullptr;
    explicit FakeDrm(void* h) {
        init_calls = reinterpret_cast<int (*)()>(dlsym(h, "fake_drm_init_calls"));
        init2_calls = reinterpret_cast<int (*)()>(dlsym(h, "fake_drm_init2_calls"));
        last_dedup = reinterpret_cast<int (*)()>(dlsym(h, "fake_drm_last_dedup"));
        reset = reinterpret_cast<void (*)()>(dlsym(h, "fake_drm_reset"));
    }
    bool ok() const { return init_calls && init2_calls && last_dedup && reset; }
};
}  // namespace

TEST_CASE("got: no_slot for an absent symbol") {
    Dso d("libgot_lazy.so");
    REQUIRE(d.h != nullptr);
    GotScan s = scan_got(d.h, {"this_symbol_does_not_exist_xyz"});
    CHECK(s.slots.empty());  // nothing to patch => reason=no_slot
}

TEST_CASE("got: window on a driver without the import falls back no_slot") {
    // Holds with the stub and with the real scan: libgot_lazy.so imports no amdgpu_device_initialize(2).
    Dso d("libgot_lazy.so");
    REQUIRE(d.h != nullptr);
    IsoEvidence ev;
    IsoWindow win(&ev);
    CHECK_FALSE(win.open(d.h));
    CHECK_FALSE(win.is_open());
    win.close();
    CHECK(ev.state == IsoState::Ran);
    CHECK(ev.fail == IsoFail::NoSlot);
    CHECK(ev.calls == 0);
}

TEST_CASE("got: fake driver and fake libdrm are wired") {
    // Not the GOT path: checks the test fixtures themselves, so the skipped window tests below fail only for real reasons.
    Dso drv("libgot_fakedrv.so");
    REQUIRE(drv.h != nullptr);
    FakeDrm drm(drv.h);
    REQUIRE(drm.ok());
    auto driver_init = reinterpret_cast<int (*)(int)>(dlsym(drv.h, "fake_driver_init"));
    REQUIRE(driver_init != nullptr);
    drm.reset();
    CHECK(driver_init(5) == 5);
    CHECK(drm.init_calls() == 1);
    CHECK(drm.init2_calls() == 0);
    CHECK(drm.last_dedup() == 1);
    CHECK(dlsym(drv.h, "amdgpu_device_initialize2") != nullptr);  // what IsoWindow::open resolves
    CHECK(dlsym(drv.h, "amdgpu_device_get_fd") != nullptr);
}

namespace {
uintptr_t provider_addr(void* h, const char* sym) { return reinterpret_cast<uintptr_t>(dlsym(h, sym)); }

// The fake drivers stay loaded for the whole process: the window binds its hooks to the first libdrm it sees and refuses
// a different one later (no_init2), so the fake libdrm must never be unloaded and reloaded at another address.
void* keep_loaded(const char* name) {
    void* h = dlopen(dso(name).c_str(), RTLD_NOW | RTLD_LOCAL);
    REQUIRE(h != nullptr);
    return h;
}
void* fakedrv() {
    static void* h = keep_loaded("libgot_fakedrv.so");
    return h;
}
void* fakedrv2() {
    static void* h = keep_loaded("libgot_fakedrv2.so");
    return h;
}

const GotSlot* slot_of(const GotScan& s, const char* sym) {
    for (const GotSlot& g : s.slots)
        if (g.sym == sym) return &g;
    return nullptr;
}

// Runs `body` in a forked child with mprotect denied (EPERM) by a seccomp filter, so a got_store that needs mprotect fails
// there - an install (reason=mprotect) or a restore (reason=restore) - without touching this process. The child's exit
// status is `body`'s return value: 0 for pass, else the number of the first failed check. 77: seccomp is not usable here
// (no filter support, or an emulator whose host architecture differs from the binary's).
int with_mprotect_denied(int (*body)(void*), void* arg, bool deny_before) {
    fflush(nullptr);
    const pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        auto deny = []() -> bool {
#if defined(__x86_64__)
            const uint32_t arch = AUDIT_ARCH_X86_64;
#else
            const uint32_t arch = AUDIT_ARCH_AARCH64;
#endif
            sock_filter f[] = {
                BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(seccomp_data, arch)),
                BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, arch, 1, 0),
                BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
                BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(seccomp_data, nr)),
                BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, __NR_mprotect, 0, 1),
                BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | (EPERM & SECCOMP_RET_DATA)),
                BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
            };
            sock_fprog prog{static_cast<unsigned short>(sizeof f / sizeof f[0]), f};
            if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) return false;
            if (prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &prog) != 0) return false;
            // Prove it: an mprotect that would succeed must now fail with EPERM (under an emulator it would not).
            void* p = mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            return p != MAP_FAILED && mprotect(p, 4096, PROT_READ) != 0 && errno == EPERM;
        };
        if (deny_before && !deny()) _exit(77);
        // When !deny_before, the body calls the denier itself at the right moment (passed through `arg`'s first field).
        if (!deny_before) *static_cast<bool (**)()>(arg) = +deny;
        _exit(body(arg));
    }
    int st = 0;
    if (waitpid(pid, &st, 0) != pid) return -1;
    return WIFEXITED(st) ? WEXITSTATUS(st) : 128 + (WIFSIGNALED(st) ? WTERMSIG(st) : 0);
}
}  // namespace

TEST_CASE("got: scan finds the import slot, each variant") {
    struct V {
        const char* so;
        bool glob_dat;
        bool relro;
    };
    // RELRO per variant is set explicitly in CMakeLists.txt: lazy -z norelro; now -z relro (.got.plt inside RELRO); fnoplt
    // -z relro (GLOB_DAT in .got); lazyrelro -z lazy -z relro (the object has RELRO, but its .got.plt stays writable).
    // archlike: Arch's -fno-plt -z now -z relro -z pack-relative-relocs (GLOB_DAT in a read-only .got, DT_RELR present).
    const V variants[] = {{"libgot_lazy.so", false, false},
                          {"libgot_now.so", false, true},
                          {"libgot_fnoplt.so", true, true},
                          {"libgot_archlike.so", true, true},
                          {"libgot_lazyrelro.so", false, false}};
    Dso prov("libgot_provider.so");
    REQUIRE(prov.h != nullptr);
    const uintptr_t fn = provider_addr(prov.h, "got_provider_fn");
    REQUIRE(fn != 0);
    for (const V& v : variants) {
        CAPTURE(v.so);
        Dso d(v.so);
        REQUIRE(d.h != nullptr);
        GotScan s = scan_got(d.h, {"got_provider_fn"});
        CHECK(s.ok);
        CHECK(s.path.find(v.so) != std::string::npos);
        CHECK(s.detail.find("plt=") != std::string::npos);
        REQUIRE(s.slots.size() == 1);
        const GotSlot& g = s.slots[0];
        CHECK(g.sym == "got_provider_fn");
        CHECK(g.glob_dat == v.glob_dat);
        CHECK(g.relro == v.relro);
        CHECK(g.relro == !page_writable(g.addr));  // relro means: the loader made this page read-only
        CHECK(g.addr != 0);
        CHECK(g.addr % sizeof(uintptr_t) == 0);
        CHECK(g.saved == fn);   // RTLD_NOW: bound to the provider's definition
        CHECK_FALSE(g.lazy);
        CHECK(g.version == "unversioned");
        CHECK(g.saved == *reinterpret_cast<const uintptr_t*>(g.addr));
        if (std::string(v.so) == "libgot_archlike.so") {
            // The layout is really Arch's: a DT_RELR table (tag 36) beside the GLOB_DAT the scan found.
            struct link_map* lm = nullptr;
            REQUIRE(dlinfo(d.h, RTLD_DI_LINKMAP, &lm) == 0);
            bool relr = false;
            for (const ElfW(Dyn)* dy = lm->l_ld; dy->d_tag != DT_NULL; ++dy) relr = relr || dy->d_tag == 36;
            CHECK(relr);
            auto lp = reinterpret_cast<int (**)(int)>(dlsym(d.h, "importer_local_ptr"));
            REQUIRE(lp != nullptr);
            CHECK((*lp)(4) == 4);  // the relative relocation was applied
        }
        if (!v.glob_dat) {
            // A PLT object: the .plt range is known from the section headers and lies inside the object's code.
            CHECK(s.plt_lo != 0);
            CHECK(s.plt_hi > s.plt_lo);
            CHECK_FALSE((g.saved >= s.plt_lo && g.saved < s.plt_hi));
            Dl_info di;
            REQUIRE(dladdr(reinterpret_cast<void*>(s.plt_lo), &di));
            CHECK(std::string(di.dli_fname).find(v.so) != std::string::npos);
        }
    }
}

TEST_CASE("got: scan finds two slots, and a name it was not asked for is ignored") {
    Dso d("libgot_now.so");
    REQUIRE(d.h != nullptr);
    GotScan one = scan_got(d.h, {"got_provider_fn2"});
    REQUIRE(one.slots.size() == 1);
    CHECK(one.slots[0].sym == "got_provider_fn2");
    GotScan two = scan_got(d.h, {"got_provider_fn", "got_provider_fn2"});
    REQUIRE(two.slots.size() == 2);
    const GotSlot* a = slot_of(two, "got_provider_fn");
    const GotSlot* b = slot_of(two, "got_provider_fn2");
    REQUIRE(a != nullptr);
    REQUIRE(b != nullptr);
    CHECK(a->addr != b->addr);
    CHECK(b->addr == one.slots[0].addr);
    // Not an importer of the name: the provider defines it, it has no relocation for it.
    Dso prov("libgot_provider.so");
    GotScan p = scan_got(prov.h, {"got_provider_fn"});
    CHECK(p.ok);
    CHECK(p.slots.empty());
}

TEST_CASE("got: a versioned import reports its version") {
    // libdl / libc imports are versioned on glibc: this test binary's own dlopen import is, through its link map.
    void* self = dlopen(nullptr, RTLD_NOW);
    REQUIRE(self != nullptr);
    GotScan s = scan_got(self, {"dlopen", "dlsym", "dladdr"});
    CHECK(s.ok);
    REQUIRE_FALSE(s.slots.empty());
    // In a sanitizer build (scripts/test-sanitize-lavapipe.sh) the runtime library defines an unversioned interceptor for
    // some of these (libasan: dlopen) and is linked first, so the binary's import of that name carries no version at all
    // (readelf: "UND dlopen", next to "dlsym@GLIBC_2.34"); the scanner then rightly reports "unversioned". dladdr is
    // intercepted by no sanitizer runtime, so it stays versioned everywhere.
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
    constexpr bool kSanitizer = true;
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
    constexpr bool kSanitizer = true;
#else
    constexpr bool kSanitizer = false;
#endif
#else
    constexpr bool kSanitizer = false;
#endif
    bool dladdr_seen = false;
    for (const GotSlot& g : s.slots) {
        CAPTURE(g.sym);
        if (g.sym == "dladdr") dladdr_seen = true;
        if (kSanitizer && g.sym != "dladdr" && g.version == "unversioned") continue;
        CHECK(g.version.find("GLIBC_") == 0);
        CHECK(g.version.find("@lib") != std::string::npos);
    }
    CHECK(dladdr_seen);
}

TEST_CASE("got: lazy slot is recognised, patched, restored and still binds") {
    if (const char* bn = getenv("LD_BIND_NOW"); bn && *bn) {
        MESSAGE("LD_BIND_NOW is set: no lazy binding to test");
        return;
    }
    // libgot_lazyfresh.so is loaded by no other test, so with RTLD_LAZY its JUMP_SLOTs still hold the .plt stubs.
    void* h = dlopen(dso("libgot_lazyfresh.so").c_str(), RTLD_LAZY | RTLD_LOCAL);
    REQUIRE(h != nullptr);
    Dso prov("libgot_provider.so");
    const uintptr_t fn = provider_addr(prov.h, "got_provider_fn");
    auto importer_call = reinterpret_cast<int (*)(int)>(dlsym(h, "importer_call"));
    auto importer_call2 = reinterpret_cast<int (*)(int)>(dlsym(h, "importer_call2"));
    REQUIRE(importer_call != nullptr);
    REQUIRE(importer_call2 != nullptr);

    GotScan s = scan_got(h, {"got_provider_fn", "got_provider_fn2"});
    REQUIRE(s.slots.size() == 2);
    const GotSlot g = *slot_of(s, "got_provider_fn");
    CHECK(g.lazy);
    CHECK(g.saved >= s.plt_lo);
    CHECK(g.saved < s.plt_hi);
    CHECK(g.saved != fn);
    CHECK_FALSE(g.relro);

    // Patch the unbound slot: the call goes straight to the hook (no _dl_fixup), then restore the stub exactly.
    std::string err;
    REQUIRE(got_store(g, reinterpret_cast<uintptr_t>(&test_got_hook), &err));
    g_test_route = true;
    CHECK(importer_call(10) == -10);
    g_test_route = false;
    REQUIRE(got_store(g, g.saved, &err));
    CHECK(*reinterpret_cast<const uintptr_t*>(g.addr) == g.saved);
    // The restored stub still binds lazily on the first call, to the real definition.
    CHECK(importer_call(10) == 11);
    GotScan after = scan_got(h, {"got_provider_fn"});
    REQUIRE(after.slots.size() == 1);
    CHECK_FALSE(after.slots[0].lazy);
    CHECK(after.slots[0].saved == fn);
    // The other slot was never touched and binds as usual.
    CHECK(importer_call2(10) == 12);
    dlclose(h);
}

TEST_CASE("got: patch then restore is byte-identical, each variant") {
    for (const char* so :
         {"libgot_lazy.so", "libgot_now.so", "libgot_fnoplt.so", "libgot_lazyrelro.so", "libgot_archlike.so"}) {
        CAPTURE(so);
        Dso d(so);
        REQUIRE(d.h != nullptr);
        auto importer_call = reinterpret_cast<int (*)(int)>(dlsym(d.h, "importer_call"));
        REQUIRE(importer_call != nullptr);
        CHECK(importer_call(10) == 11);  // original: x + 1

        GotScan s = scan_got(d.h, {"got_provider_fn"});
        REQUIRE(s.slots.size() == 1);
        const uintptr_t before = s.slots[0].saved;
        const bool writable_before = page_writable(s.slots[0].addr);

        std::string err;
        REQUIRE(got_store(s.slots[0], reinterpret_cast<uintptr_t>(&test_got_hook), &err));
        CHECK(err.empty());
        CHECK(page_writable(s.slots[0].addr) == writable_before);  // protection put back after the install
        g_test_route = true;
        CHECK(importer_call(10) == -10);  // routed through the hook: the patch took
        g_test_route = false;
        CHECK(importer_call(10) == 11);   // hook, not routed: x + 1

        REQUIRE(got_store(s.slots[0], before, &err));  // restore the exact bytes
        CHECK(err.empty());
        CHECK(page_writable(s.slots[0].addr) == writable_before);  // the ORIGINAL protection, not a fixed one
        g_test_route = true;
        CHECK(importer_call(10) == 11);  // the original again, whatever the flag says
        g_test_route = false;
        GotScan again = scan_got(d.h, {"got_provider_fn"});
        REQUIRE(again.slots.size() == 1);
        CHECK(again.slots[0].saved == before);  // restored byte-identical
    }
}

TEST_CASE("got: two slots patched and restored independently") {
    Dso d("libgot_now.so");
    REQUIRE(d.h != nullptr);
    auto c1 = reinterpret_cast<int (*)(int)>(dlsym(d.h, "importer_call"));
    auto c2 = reinterpret_cast<int (*)(int)>(dlsym(d.h, "importer_call2"));
    GotScan s = scan_got(d.h, {"got_provider_fn", "got_provider_fn2"});
    REQUIRE(s.slots.size() == 2);
    const GotSlot a = *slot_of(s, "got_provider_fn");
    const GotSlot b = *slot_of(s, "got_provider_fn2");
    std::string err;
    REQUIRE(got_store(a, reinterpret_cast<uintptr_t>(&test_got_hook), &err));
    CHECK(c2(10) == 12);  // b untouched
    REQUIRE(got_store(b, reinterpret_cast<uintptr_t>(&test_got_hook), &err));
    g_test_route = true;
    CHECK(c1(10) == -10);
    CHECK(c2(10) == -10);
    g_test_route = false;
    REQUIRE(got_store(a, a.saved, &err));
    g_test_route = true;
    CHECK(c1(10) == 11);   // a restored
    CHECK(c2(10) == -10);  // b still patched
    g_test_route = false;
    REQUIRE(got_store(b, b.saved, &err));
    CHECK(c2(10) == 12);
    CHECK(*reinterpret_cast<const uintptr_t*>(a.addr) == a.saved);
    CHECK(*reinterpret_cast<const uintptr_t*>(b.addr) == b.saved);
}

TEST_CASE("got: got_store refuses an unaligned or unmapped slot and writes nothing") {
    std::string err;
    GotSlot bad;
    bad.sym = "x";
    CHECK_FALSE(got_store(bad, 1, &err));  // address 0
    CHECK_FALSE(err.empty());
    alignas(16) static uintptr_t cell[2] = {0, 0};
    bad.addr = reinterpret_cast<uintptr_t>(&cell[0]) + 4;
    err.clear();
    CHECK_FALSE(got_store(bad, ~uintptr_t{0}, &err));
    CHECK(cell[0] == 0);
    CHECK(cell[1] == 0);
    // A page that is no longer mapped: refused from /proc/self/maps before any store (else this would fault).
    const long pg = sysconf(_SC_PAGESIZE);
    void* p = mmap(nullptr, static_cast<size_t>(pg), PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    REQUIRE(p != MAP_FAILED);
    REQUIRE(munmap(p, static_cast<size_t>(pg)) == 0);
    bad.addr = reinterpret_cast<uintptr_t>(p);
    err.clear();
    CHECK_FALSE(got_store(bad, 1, &err));
    CHECK(err.find("slot VMA not found in /proc/self/maps") != std::string::npos);
    // A writable cell is stored without any mprotect; a read-only page is made writable for the store and put back.
    GotSlot ok;
    ok.addr = reinterpret_cast<uintptr_t>(&cell[1]);
    CHECK(got_store(ok, 42, &err));
    CHECK(cell[1] == 42);
    void* ro = mmap(nullptr, static_cast<size_t>(pg), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    REQUIRE(ro != MAP_FAILED);
    REQUIRE(mprotect(ro, static_cast<size_t>(pg), PROT_READ) == 0);
    GotSlot r;
    r.addr = reinterpret_cast<uintptr_t>(ro) + 64;
    err.clear();
    CHECK(got_store(r, 0x1234, &err));
    CHECK(err.empty());
    CHECK(*reinterpret_cast<const uintptr_t*>(r.addr) == 0x1234);
    CHECK_FALSE(page_writable(r.addr));  // back to read-only
    munmap(ro, static_cast<size_t>(pg));
}

TEST_CASE("got: two threads, only the flagged one is routed") {
    // The slot is process-global; routing is per-thread via the hook's thread-local, so a thread without the flag must still
    // see the original.
    Dso d("libgot_now.so");
    REQUIRE(d.h != nullptr);
    auto importer_call = reinterpret_cast<int (*)(int)>(dlsym(d.h, "importer_call"));
    REQUIRE(importer_call != nullptr);
    GotScan s = scan_got(d.h, {"got_provider_fn"});
    REQUIRE(s.slots.size() == 1);
    std::string err;
    REQUIRE(got_store(s.slots[0], reinterpret_cast<uintptr_t>(&test_got_hook), &err));

    std::atomic<int> flagged{0}, plain{0};
    std::thread tf([&] { g_test_route = true; flagged = importer_call(10); });
    std::thread tp([&] { g_test_route = false; plain = importer_call(10); });
    tf.join();
    tp.join();
    CHECK(flagged.load() == -10);  // routed
    CHECK(plain.load() == 11);     // not routed: the original
    REQUIRE(got_store(s.slots[0], s.slots[0].saved, &err));
}

TEST_CASE("got: a thread calling through the slot while it is patched and restored keeps reaching a valid target") {
    // The hook and the original both return x + 1 when not routed, so every call the other thread makes while the slot
    // flips must return 6. This shows got_store's mprotect / store / mprotect sequence never leaves a caller with an
    // unmapped or wrong target; it does not prove the store is untearable (an aligned plain 8-byte store does not tear on
    // x86_64 or aarch64 either): that rests on __atomic_store_n in got_store.
    for (const char* so : {"libgot_now.so", "libgot_fnoplt.so", "libgot_lazy.so", "libgot_archlike.so"}) {
        CAPTURE(so);
        Dso d(so);
        REQUIRE(d.h != nullptr);
        auto importer_call = reinterpret_cast<int (*)(int)>(dlsym(d.h, "importer_call"));
        GotScan s = scan_got(d.h, {"got_provider_fn"});
        REQUIRE(s.slots.size() == 1);
        std::atomic<bool> stop{false};
        std::atomic<long> calls{0}, wrong{0};
        std::thread t([&] {
            while (!stop.load(std::memory_order_relaxed)) {
                if (importer_call(5) != 6) wrong.fetch_add(1);
                calls.fetch_add(1, std::memory_order_relaxed);
            }
        });
        std::string err;
        bool all = true;
        while (calls.load() == 0) std::this_thread::yield();  // the caller is running before the first store
        const long before = calls.load();
        for (int i = 0; i < 2000; ++i) {
            all = got_store(s.slots[0], reinterpret_cast<uintptr_t>(&test_got_hook), &err) && all;
            all = got_store(s.slots[0], s.slots[0].saved, &err) && all;
        }
        const long during = calls.load() - before;
        stop = true;
        t.join();
        MESSAGE(std::string(so) << ": " << during << " calls overlapped the 4000 stores");
        CHECK(during > 0);  // the caller really ran while the slot was being flipped
        CHECK(all);
        CHECK(wrong.load() == 0);
        CHECK(*reinterpret_cast<const uintptr_t*>(s.slots[0].addr) == s.slots[0].saved);
    }
}

TEST_CASE("got: interposed detection") {
    // A slot that already points at a foreign function (neither the driver's symbol nor a .plt lazy stub) must make
    // IsoWindow::open refuse (interposed), leaving the foreign value in place.
    void* drv = fakedrv();
    GotScan s = scan_got(drv, {"amdgpu_device_initialize"});
    REQUIRE(s.slots.size() == 1);
    CHECK(s.slots[0].relro);  // -z now -z relro, like a distro RADV
    CHECK(s.slots[0].saved == provider_addr(drv, "amdgpu_device_initialize"));
    std::string err;
    REQUIRE(got_store(s.slots[0], reinterpret_cast<uintptr_t>(&test_got_hook), &err));  // simulate a foreign interposer

    IsoEvidence ev;
    {
        IsoWindow win(&ev);
        CHECK_FALSE(win.open(drv));
        CHECK_FALSE(win.is_open());
    }
    CHECK(ev.fail == IsoFail::Interposed);
    GotScan after = scan_got(drv, {"amdgpu_device_initialize"});
    REQUIRE(after.slots.size() == 1);
    CHECK(after.slots[0].saved == reinterpret_cast<uintptr_t>(&test_got_hook));  // open() wrote nothing
    REQUIRE(got_store(after.slots[0], s.slots[0].saved, &err));
}

TEST_CASE("got: window routes only this thread, then restores") {
    // End to end on the fake driver: inside the window this thread's amdgpu_device_initialize goes to
    // amdgpu_device_initialize2(fd, false); another thread gets the original (dedup'd) call; close() restores the slot byte
    // for byte and reads B's fd through get_fd.
    void* drv = fakedrv();
    FakeDrm drm(drv);
    REQUIRE(drm.ok());
    auto driver_init = reinterpret_cast<int (*)(int)>(dlsym(drv, "fake_driver_init"));
    REQUIRE(driver_init != nullptr);
    const GotScan before = scan_got(drv, {"amdgpu_device_initialize"});
    REQUIRE(before.slots.size() == 1);
    drm.reset();

    IsoEvidence ev;
    IsoWindow win(&ev);
    REQUIRE(win.open(drv));
    CHECK(ev.slots == 1);
    CHECK(ev.relocs == "amdgpu_device_initialize:JUMP_SLOT:relro");
    CHECK(ev.sym_version == "unversioned");
    CHECK(*reinterpret_cast<const uintptr_t*>(before.slots[0].addr) != before.slots[0].saved);  // patched
    CHECK_FALSE(page_writable(before.slots[0].addr));  // and read-only again during the window
    int other_dedup = -1;
    std::thread t([&] {
        driver_init(5);
        other_dedup = drm.last_dedup();
    });
    t.join();
    CHECK(other_dedup == 1);  // the other thread: the original, dedup'd
    CHECK(drm.init_calls() == 1);
    CHECK(driver_init(7) == 7);    // this thread: routed
    CHECK(drm.last_dedup() == 0);  // amdgpu_device_initialize2(fd, false, ...)
    CHECK(drm.init2_calls() == 1);
    win.close(true);  // "B" exists: close() reads its fd through amdgpu_device_get_fd

    CHECK(ev.fail == IsoFail::None);
    CHECK(ev.calls == 1);
    CHECK(ev.restored);
    CHECK(ev.b_fd == 7);
    const GotScan after = scan_got(drv, {"amdgpu_device_initialize"});
    REQUIRE(after.slots.size() == 1);
    CHECK(after.slots[0].saved == before.slots[0].saved);  // restored byte-identical
    CHECK_FALSE(page_writable(before.slots[0].addr));
    CHECK(driver_init(9) == 9);
    CHECK(drm.last_dedup() == 1);  // after the window: the original again
}

TEST_CASE("got: a concurrent caller during repeated windows is never routed") {
    void* drv = fakedrv();
    FakeDrm drm(drv);
    REQUIRE(drm.ok());
    auto driver_init = reinterpret_cast<int (*)(int)>(dlsym(drv, "fake_driver_init"));
    const uintptr_t orig = scan_got(drv, {"amdgpu_device_initialize"}).slots.at(0).saved;
    drm.reset();
    std::atomic<bool> stop{false};
    std::atomic<long> calls{0}, routed{0}, bad{0};
    std::thread other([&] {
        while (!stop.load(std::memory_order_relaxed)) {
            if (driver_init(100) != 100) bad.fetch_add(1);
            if (drm.last_dedup() != 1) routed.fetch_add(1);
            calls.fetch_add(1, std::memory_order_relaxed);
        }
    });
    const int windows = 200;
    int ok = 0;
    while (calls.load() == 0) std::this_thread::yield();  // the other thread is running before the first window
    const long before = calls.load();
    for (int i = 0; i < windows; ++i) {
        IsoEvidence ev;
        IsoWindow win(&ev);
        if (!win.open(drv)) break;
        const int fd = driver_init(7);
        const int dedup = drm.last_dedup();
        win.close(true);
        if (fd == 7 && dedup == 0 && ev.fail == IsoFail::None && ev.calls == 1 && ev.restored && ev.b_fd == 7) ++ok;
    }
    const long during = calls.load() - before;
    stop = true;
    other.join();
    CHECK(during > 0);  // the other thread really called while the windows were opening and closing
    CHECK(ok == windows);
    CHECK(routed.load() == 0);  // the other thread always reached the dedup'd original
    CHECK(bad.load() == 0);
    CHECK(drm.init2_calls() == windows);  // only the windows' own calls were routed
    CHECK(scan_got(drv, {"amdgpu_device_initialize"}).slots.at(0).saved == orig);
}

TEST_CASE("got: two routed calls in one window is multi_call") {
    void* drv = fakedrv();
    auto driver_init = reinterpret_cast<int (*)(int)>(dlsym(drv, "fake_driver_init"));
    REQUIRE(driver_init != nullptr);
    IsoEvidence ev;
    IsoWindow win(&ev);
    REQUIRE(win.open(drv));
    driver_init(3);
    driver_init(4);
    win.close(true);
    CHECK(ev.calls == 2);
    CHECK(ev.fail == IsoFail::MultiCall);
    CHECK(ev.restored);
    CHECK(ev.b_fd == -1);  // never read from a handle that may not be the winsys's
}

TEST_CASE("got: a window with two slots of different kinds") {
    // fakedrv2: amdgpu_device_initialize through a JUMP_SLOT in writable .got.plt, amdgpu_device_initialize2 through a
    // GLOB_DAT in read-only .got. Both are patched, each routes on this thread, both are restored.
    void* drv = fakedrv2();
    FakeDrm drm(drv);
    REQUIRE(drm.ok());
    auto init = reinterpret_cast<int (*)(int)>(dlsym(drv, "fake_driver2_init"));
    auto init2 = reinterpret_cast<int (*)(int, int)>(dlsym(drv, "fake_driver2_init2"));
    REQUIRE(init != nullptr);
    REQUIRE(init2 != nullptr);
    const GotScan before = scan_got(drv, {"amdgpu_device_initialize", "amdgpu_device_initialize2"});
    REQUIRE(before.slots.size() == 2);
    const GotSlot* js = slot_of(before, "amdgpu_device_initialize");
    const GotSlot* gd = slot_of(before, "amdgpu_device_initialize2");
    REQUIRE(js != nullptr);
    REQUIRE(gd != nullptr);
    CHECK_FALSE(js->glob_dat);
    CHECK_FALSE(js->relro);
    CHECK(gd->glob_dat);
    CHECK(gd->relro);

    for (int which = 0; which < 2; ++which) {
        CAPTURE(which);
        drm.reset();
        IsoEvidence ev;
        IsoWindow win(&ev);
        REQUIRE(win.open(drv));
        CHECK(ev.slots == 2);
        CHECK(ev.relocs.find("amdgpu_device_initialize:JUMP_SLOT") != std::string::npos);
        CHECK(ev.relocs.find("amdgpu_device_initialize2:GLOB_DAT:relro") != std::string::npos);
        std::thread t([&] { init2(6, 1); });  // another thread asking for dedup keeps it
        t.join();
        CHECK(drm.init2_calls() == 1);
        // This thread: either import is routed with dedup off.
        CHECK((which == 0 ? init(8) : init2(8, 1)) == 8);
        CHECK(drm.last_dedup() == 0);
        win.close(true);
        CHECK(ev.fail == IsoFail::None);
        CHECK(ev.calls == 1);
        CHECK(ev.b_fd == 8);
        CHECK(ev.restored);
    }
    const GotScan after = scan_got(drv, {"amdgpu_device_initialize", "amdgpu_device_initialize2"});
    CHECK(slot_of(after, "amdgpu_device_initialize")->saved == js->saved);
    CHECK(slot_of(after, "amdgpu_device_initialize2")->saved == gd->saved);
    CHECK_FALSE(page_writable(gd->addr));
}

namespace {
// Child bodies for the mprotect-denied tests (with_mprotect_denied). Each returns 0 or the number of the failed check.
struct DenyArg {
    bool (*deny)() = nullptr;  // set by with_mprotect_denied when the body denies mprotect itself
    void* drv = nullptr;
};

// Install fails (fakedrv: one relro slot): reason=mprotect, nothing patched.
int body_install_fails(void* p) {
    auto* a = static_cast<DenyArg*>(p);
    const GotScan s = scan_got(a->drv, {"amdgpu_device_initialize"});
    if (s.slots.size() != 1) return 1;
    IsoEvidence ev;
    IsoWindow win(&ev);
    if (win.open(a->drv)) return 2;
    win.close(true);
    if (ev.fail != IsoFail::Mprotect) return 3;
    if (!ev.restored) return 4;
    if (*reinterpret_cast<const uintptr_t*>(s.slots[0].addr) != s.slots[0].saved) return 5;
    return 0;
}

// Two slots, the writable one installed first, the relro one fails: the first is rolled back, reason=mprotect.
int body_rollback(void* p) {
    auto* a = static_cast<DenyArg*>(p);
    const GotScan s = scan_got(a->drv, {"amdgpu_device_initialize", "amdgpu_device_initialize2"});
    if (s.slots.size() != 2) return 1;
    if (s.slots[0].relro || !s.slots[1].relro) return 2;  // the order the window installs them in
    IsoEvidence ev;
    IsoWindow win(&ev);
    if (win.open(a->drv)) return 3;
    win.close(true);
    if (ev.fail != IsoFail::Mprotect) return 4;
    if (!ev.restored) return 5;
    for (const GotSlot& g : s.slots)
        if (*reinterpret_cast<const uintptr_t*>(g.addr) != g.saved) return 6;
    return 0;
}

// The window opens, then mprotect is denied: the relro slot cannot be restored. reason=restore, the slot keeps pointing at
// the hook, and a call through it reaches the original (dedup kept) on every thread from now on.
int body_restore_fails(void* p) {
    auto* a = static_cast<DenyArg*>(p);
    const GotScan s = scan_got(a->drv, {"amdgpu_device_initialize", "amdgpu_device_initialize2"});
    if (s.slots.size() != 2) return 1;
    auto init = reinterpret_cast<int (*)(int)>(dlsym(a->drv, "fake_driver2_init"));
    auto init2 = reinterpret_cast<int (*)(int, int)>(dlsym(a->drv, "fake_driver2_init2"));
    FakeDrm drm(a->drv);
    IsoEvidence ev;
    IsoWindow win(&ev);
    if (!win.open(a->drv)) return 2;
    if (init(7) != 7 || drm.last_dedup() != 0) return 3;
    if (!a->deny || !a->deny()) return 77;
    win.close(true);
    if (ev.fail != IsoFail::Restore) return 4;
    if (ev.restored) return 5;
    const GotSlot* js = slot_of(s, "amdgpu_device_initialize");
    const GotSlot* gd = slot_of(s, "amdgpu_device_initialize2");
    if (*reinterpret_cast<const uintptr_t*>(js->addr) != js->saved) return 6;  // the writable one was restored
    if (*reinterpret_cast<const uintptr_t*>(gd->addr) == gd->saved) return 7;  // the relro one still holds the hook
    if (init2(9, 1) != 9 || drm.last_dedup() != 1) return 8;  // the hook, unrouted: the original with the caller's dedup
    if (init(9) != 9 || drm.last_dedup() != 1) return 9;
    return 0;
}

void check_child(const char* what, int rc) {
    CAPTURE(what);
    CAPTURE(rc);
    if (rc == 77) {
        MESSAGE("seccomp cannot deny mprotect here (no filter support, or an emulated architecture): not exercised");
        return;
    }
    CHECK(rc == 0);
}
}  // namespace

TEST_CASE("got: install fails (mprotect denied): reason=mprotect, nothing stays patched") {
    DenyArg a;
    a.drv = fakedrv();
    check_child("install_fails", with_mprotect_denied(body_install_fails, &a, true));
    DenyArg b;
    b.drv = fakedrv2();
    check_child("rollback", with_mprotect_denied(body_rollback, &b, true));
}

TEST_CASE("got: a slot that cannot be restored stays on the hook, which calls the original") {
    DenyArg a;
    a.drv = fakedrv2();
    check_child("restore_fails", with_mprotect_denied(body_restore_fails, &a, false));
}

// ---- layouts the linker will not produce on request: a patched copy of a test DSO ----------------------------------------

namespace {
// A byte copy of one test DSO, patched in memory and written to a fresh directory under /tmp for dlopen. The copy's
// $ORIGIN rpath no longer finds libgot_provider.so, so each test keeps the provider loaded (its soname then satisfies
// DT_NEEDED).
struct DsoCopy {
    std::vector<char> b;
    std::string dir, path;
    void* h = nullptr;
    explicit DsoCopy(const char* name) {
        FILE* f = std::fopen(dso(name).c_str(), "rb");
        if (!f) return;
        char buf[65536];
        size_t n;
        while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) b.insert(b.end(), buf, buf + n);
        std::fclose(f);
        if (b.size() < sizeof(ElfW(Ehdr)) || std::memcmp(b.data(), ELFMAG, SELFMAG) != 0) b.clear();
    }
    ~DsoCopy() {
        if (h) dlclose(h);
        if (!path.empty()) unlink(path.c_str());
        if (!dir.empty()) rmdir(dir.c_str());
    }
    bool ok() const { return !b.empty(); }
    ElfW(Ehdr)* eh() { return reinterpret_cast<ElfW(Ehdr)*>(b.data()); }
    ElfW(Phdr)* phdr(uint32_t type) {
        auto* ph = reinterpret_cast<ElfW(Phdr)*>(b.data() + eh()->e_phoff);
        for (int i = 0; i < eh()->e_phnum; ++i)
            if (ph[i].p_type == type) return &ph[i];
        return nullptr;
    }
    ElfW(Dyn)* dyn(ElfW(Sxword) tag) {
        ElfW(Phdr)* pd = phdr(PT_DYNAMIC);
        if (!pd) return nullptr;
        auto* d = reinterpret_cast<ElfW(Dyn)*>(b.data() + pd->p_offset);
        for (; d->d_tag != DT_NULL; ++d)
            if (d->d_tag == tag) return d;
        return nullptr;
    }
    // Writes the copy (same file name, new directory) and dlopens it; dlerror() text in `err` on failure.
    bool load(const char* name, int mode, std::string* err) {
        char tmpl[] = "/tmp/wdb-got-XXXXXX";
        if (!mkdtemp(tmpl)) return false;
        dir = tmpl;
        path = dir + "/" + name;
        FILE* f = std::fopen(path.c_str(), "wb");
        if (!f) return false;
        const bool w = std::fwrite(b.data(), 1, b.size(), f) == b.size();
        std::fclose(f);
        if (!w) return false;
        h = dlopen(path.c_str(), mode | RTLD_LOCAL);
        if (!h && err) *err = dlerror();
        return h != nullptr;
    }
};
}  // namespace

TEST_CASE("got: DT_RELASZ that also covers .rela.plt finds each slot once") {
    // Some linkers let DT_RELA / DT_RELASZ span .rela.plt as well (glibc accepts it: it trims the overlap). scan_got walks
    // both tables, so without its de-duplication by address each JUMP_SLOT would be listed, patched and restored twice.
    Dso prov("libgot_provider.so");
    REQUIRE(prov.h != nullptr);
    DsoCopy c("libgot_now.so");
    REQUIRE(c.ok());
    ElfW(Dyn)* rela = c.dyn(DT_RELA);
    ElfW(Dyn)* relasz = c.dyn(DT_RELASZ);
    ElfW(Dyn)* jmprel = c.dyn(DT_JMPREL);
    ElfW(Dyn)* pltrelsz = c.dyn(DT_PLTRELSZ);
    REQUIRE(rela != nullptr);
    REQUIRE(relasz != nullptr);
    REQUIRE(jmprel != nullptr);
    REQUIRE(pltrelsz != nullptr);
    // .rela.dyn directly followed by .rela.plt: the usual GNU ld layout; the patch only widens DT_RELASZ over it.
    REQUIRE(rela->d_un.d_ptr + relasz->d_un.d_val == jmprel->d_un.d_ptr);
    relasz->d_un.d_val += pltrelsz->d_un.d_val;
    std::string err;
    REQUIRE_MESSAGE(c.load("libgot_now.so", RTLD_NOW, &err), err);
    GotScan s = scan_got(c.h, {"got_provider_fn", "got_provider_fn2"});
    CHECK(s.ok);
    REQUIRE(s.slots.size() == 2);
    CHECK(s.slots[0].addr != s.slots[1].addr);
    for (const GotSlot& g : s.slots) {
        CAPTURE(g.sym);
        CHECK_FALSE(g.glob_dat);  // found first through DT_JMPREL, as a JUMP_SLOT
        CHECK(g.saved == provider_addr(prov.h, g.sym.c_str()));
    }
}

TEST_CASE("got: without section headers the .plt range is the executable segment, and a lazy slot is still lazy") {
    // A stripped driver has no section headers: scan_got takes the .plt range from the one executable PT_LOAD instead.
    Dso prov("libgot_provider.so");
    REQUIRE(prov.h != nullptr);
    DsoCopy c("libgot_lazy.so");  // lazy, no RELRO; the copy is a new object, so its JUMP_SLOTs are unbound
    REQUIRE(c.ok());
    c.eh()->e_shoff = 0;
    c.eh()->e_shnum = 0;
    c.eh()->e_shstrndx = SHN_UNDEF;
    std::string err;
    REQUIRE_MESSAGE(c.load("libgot_lazy.so", RTLD_LAZY, &err), err);
    GotScan s = scan_got(c.h, {"got_provider_fn"});
    CHECK(s.ok);
    CHECK(s.detail.find("plt=exec_segment") != std::string::npos);
    REQUIRE(s.slots.size() == 1);
    CHECK(s.plt_hi > s.plt_lo);
    Dl_info di;
    REQUIRE(dladdr(reinterpret_cast<void*>(s.plt_lo), &di));
    CHECK(std::string(di.dli_fname) == c.path);
    const uintptr_t fn = provider_addr(prov.h, "got_provider_fn");
    if (const char* bn = getenv("LD_BIND_NOW"); bn && *bn) {
        MESSAGE("LD_BIND_NOW is set: no lazy binding to test");
        CHECK(s.slots[0].saved == fn);
        return;
    }
    CHECK(s.slots[0].lazy);  // the .plt stub, inside the executable segment
    CHECK(s.slots[0].saved != fn);
    auto importer_call = reinterpret_cast<int (*)(int)>(dlsym(c.h, "importer_call"));
    REQUIRE(importer_call != nullptr);
    CHECK(importer_call(5) == 6);  // binds through _dl_fixup
    GotScan bound = scan_got(c.h, {"got_provider_fn"});
    REQUIRE(bound.slots.size() == 1);
    CHECK(bound.slots[0].saved == fn);
    CHECK_FALSE(bound.slots[0].lazy);  // the provider lies outside this object's executable segment
}

TEST_CASE("got: a slot in PT_GNU_RELRO's last partial page is not relro") {
    // The loader rounds both ends of PT_GNU_RELRO down to a page (_dl_protect_relro), so a slot in the segment's last
    // partial page stays writable. The copy's PT_GNU_RELRO is cut to end just past the slot, inside the slot's page.
    Dso prov("libgot_provider.so");
    REQUIRE(prov.h != nullptr);
    uintptr_t slot_vaddr = 0;
    {
        Dso d("libgot_now.so");
        REQUIRE(d.h != nullptr);
        struct link_map* lm = nullptr;
        REQUIRE(dlinfo(d.h, RTLD_DI_LINKMAP, &lm) == 0);
        GotScan s = scan_got(d.h, {"got_provider_fn"});
        REQUIRE(s.slots.size() == 1);
        REQUIRE(s.slots[0].relro);  // unpatched: inside RELRO
        slot_vaddr = s.slots[0].addr - lm->l_addr;
    }
    DsoCopy c("libgot_now.so");
    REQUIRE(c.ok());
    ElfW(Phdr)* rr = c.phdr(PT_GNU_RELRO);
    REQUIRE(rr != nullptr);
    const uintptr_t page = static_cast<uintptr_t>(sysconf(_SC_PAGESIZE));
    uintptr_t end = slot_vaddr + sizeof(uintptr_t);
    if (end % page == 0) end += sizeof(uintptr_t);  // keep the cut end inside the slot's page
    REQUIRE(end > rr->p_vaddr);
    REQUIRE(end <= rr->p_vaddr + rr->p_memsz);
    rr->p_memsz = end - rr->p_vaddr;
    rr->p_filesz = rr->p_memsz;
    std::string err;
    REQUIRE_MESSAGE(c.load("libgot_now.so", RTLD_NOW, &err), err);
    GotScan s = scan_got(c.h, {"got_provider_fn"});
    REQUIRE(s.slots.size() == 1);
    const GotSlot& g = s.slots[0];
    CHECK(page_writable(g.addr));  // what the loader did
    CHECK_FALSE(g.relro);          // what the scan must say: an unrounded end would call this slot relro
    CHECK(got_store(g, reinterpret_cast<uintptr_t>(&test_got_hook), &err));
    CHECK(got_store(g, g.saved, &err));
    CHECK(page_writable(g.addr));
}

#endif  // WDB_GOT_DSO
