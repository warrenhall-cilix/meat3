// Mirror mode, WDB_TEST_ISOLATE=got (WP12): device B gets its own kernel VM on the same card by bypassing libdrm_amdgpu's
// device dedup for B's vkCreateDevice only. Line formats: docs/MIRROR_LOG_FORMAT.md (MIRROR_ISOLATE).
//
// Why: libdrm's amdgpu_device_initialize() dedups devices by primary node name (amdgpu_device.c fd_compare, dev_list), so
// B's winsys gets A's amdgpu_device and A's fd, i.e. A's VM. amdgpu_device_initialize2(fd, false, ...) (amdgpu.h:562) skips
// the lookup, does not add the device to dev_list (a later dedup'd call cannot match it) and dups `fd`. RADV opens its own
// render-node fd inside vkCreateDevice and calls amdgpu_device_initialize through its PLT/GOT (ac_linux_drm.c
// ac_drm_device_initialize), then closes that fd, so B's VM is decided inside B's vkCreateDevice.
//
// Mechanism (invariant 21): for the duration of that one call, RADV's GOT slot(s) for amdgpu_device_initialize (and
// amdgpu_device_initialize2, should RADV import it) point at a hook. The hook routes to
// amdgpu_device_initialize2(fd, false, ...) only on a thread whose routing flag is set (the thread creating B), and to the
// original everywhere else. The slots are restored, byte for byte, before icd_create_device returns.
//
// This module only produces evidence (IsoEvidence). Whether isolation is used is decided in topology.cpp (decide_report,
// invariant 11): the window must have worked, B's DRM file must be proven distinct from every other DRM file of the process
// (drm-client-id, else kcmp), and B must replay A's capture address at the same device address. The VA-overlap probe is
// supporting evidence only (logged, never decisive). Anything else - including any Unknown - is a fallback to record_only. Never compare primary node names: libdrm's fd_compare treats a failed name lookup
// as "equal", which is exactly the quirk that must not be trusted here.
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace wdb::mirror {

// Why WDB_TEST_ISOLATE=got fell back. no_slot..client_id_shared come from this module; replay from decide_report.
enum class IsoFail : uint8_t {
    None,
    NoSlot,          // no amdgpu_device_initialize(2) GOT slot in the driver (scan_got)
    NoInit2,         // libdrm lacks amdgpu_device_initialize2 / _initialize, or differs from the one the hooks are bound to
    Interposed,      // a slot holds neither the driver's symbol nor a .plt lazy stub
    Mprotect,        // got_store could not install the hook
    NoCall,          // nothing called amdgpu_device_initialize(2) during B's vkCreateDevice
    Init2Failed,     // a routed amdgpu_device_initialize2(fd, false) failed (the original ran instead)
    MultiCall,       // more than one routed call in one window: the verified handle may not be the winsys's
    Restore,         // a slot could not be written back (it keeps pointing at the hook: the designed safe state)
    ClientIdShared,  // B's DRM file not proven distinct (shared, or Unknown)
    Replay,          // B did not replay A's capture address at the same device address
};
// none | no_slot | no_init2 | interposed | mprotect | no_call | init2_failed | multi_call | restore | client_id_shared | replay
const char* to_string(IsoFail f);

enum class IsoState : uint8_t {
    Off,          // not requested
    TwoCardNoop,  // requested, but A and B are two physical devices: nothing patched
    Ran,          // the window was attempted (see IsoEvidence::fail)
};
const char* to_string(IsoState s);  // off | noop | ran

// Is B's DRM file distinct from every other DRM file of the process?
enum class ClientId : uint8_t { Unknown, Unique, Shared };
const char* to_string(ClientId c);  // unknown | unique | shared

struct IsoEvidence {
    IsoState state = IsoState::Off;
    IsoFail fail = IsoFail::None;  // the first failure of the window (none .. client_id_shared)
    std::string detail;            // the reason in words ("" when none)
    int slots = 0;                 // GOT slots patched for the window
    std::string relocs;            // "<symbol>:<JUMP_SLOT|GLOB_DAT>[:lazy][:relro]",... ("-" when none)
    int calls = 0;                 // calls routed to amdgpu_device_initialize2(fd, false) during the window that succeeded
    int init2_failures = 0;        // routed calls whose amdgpu_device_initialize2 failed (the original ran instead)
    bool restored = false;         // every slot was written back with the value read before the window
    std::string va = "-";          // the VA-overlap probe (supporting evidence only; set by decide_report)
    ClientId client = ClientId::Unknown;
    std::string client_how = "-";  // fdinfo | kcmp | -
    std::string b_client_id = "-";  // drm-client-id of B's fd
    int b_fd = -1;                  // amdgpu_device_get_fd() of B's routed device (taken in IsoWindow::close, under the lock)
    int other_drm_fds = 0;          // DRM fds B's was compared against
    std::string libdrm_path = "-";  // dladdr() of the amdgpu_device_initialize definition
    std::string sym_version = "-";  // .gnu.version of RADV's import: "<version>@<file>" | unversioned
};

// ---- pure decisions (unit-tested) ------------------------------------------------------------------

// cmp[i] for B's DRM file against the i-th other DRM fd: 0 same file, > 0 different, < 0 not known. Any same => Shared;
// else any unknown => Unknown; else Unique. No other fd at all is Unknown: no evidence never means "distinct".
ClientId judge_file_compare(const std::vector<int>& cmp);
// B's drm-client-id against those of the other DRM fds ("" = not known). Any match => Shared; else Unknown when B's or
// any other id is not known, or there is no other id at all; else Unique.
ClientId judge_client_ids(const std::string& b, const std::vector<std::string>& others);
// The verdict of a window that installed its hooks, from what close() counted: restore (a slot not written back) first,
// then init2_failed, no_call (calls == 0), multi_call (calls > 1); else none.
IsoFail judge_window(int calls, int init2_failures, bool restored);
// The fdinfo value of `key` ("drm-client-id") in the text of /proc/self/fdinfo/<fd>; "" when absent.
std::string fdinfo_value(const std::string& text, const char* key);

// ---- GOT slots (Linux; unit-tested with test DSOs) ----------------------------------------------

struct GotSlot {
    uintptr_t addr = 0;    // the slot: load address + r_offset
    uintptr_t saved = 0;   // its value when read (what restore writes back)
    std::string sym;
    bool glob_dat = false;  // R_*_GLOB_DAT (-fno-plt) rather than R_*_JUMP_SLOT
    bool relro = false;     // in the part of PT_GNU_RELRO the dynamic loader made read-only
    bool lazy = false;      // held a lazy-binding stub (an address inside the object's .plt)
    std::string version;    // "<version>@<file>" | unversioned
};

struct GotScan {
    bool ok = false;      // the object could be inspected (no slot is not an error)
    std::string detail;   // why not
    std::string path;     // the object's file
    std::vector<GotSlot> slots;
    uintptr_t plt_lo = 0, plt_hi = 0;  // .plt / .plt.sec (from the section headers), else the executable segment
};
// Relocations of the object behind the dlopen handle `handle` (JUMP_SLOT and GLOB_DAT; x86_64 and aarch64) whose symbol is
// one of `names`; each slot's current value is read into `saved`.
GotScan scan_got(void* handle, const std::vector<std::string>& names);
// Atomic 8-byte release store into a slot. A slot whose page is not writable has its page made writable for the store and
// its ORIGINAL protection put back afterwards. False (with `err`) when mprotect fails; nothing is written then.
bool got_store(const GotSlot& s, uintptr_t value, std::string* err);
// The page of `addr` is writable (from /proc/self/maps; false when not found).
bool page_writable(uintptr_t addr);

// ---- the isolation window -------------------------------------------------------------------------

// Around B's vkCreateDevice (icd.cpp icd_create_device): open() patches RADV's slot(s) and sets the routing flag of the
// calling thread; close() clears the flag and restores every slot. Windows are serialised process-wide (open() blocks
// while another window is open). Not copyable; the destructor closes.
class IsoWindow {
public:
    explicit IsoWindow(IsoEvidence* ev);
    ~IsoWindow();
    IsoWindow(const IsoWindow&) = delete;
    IsoWindow& operator=(const IsoWindow&) = delete;
    // `icd` is the ICD's dlopen handle. False: ev->fail says why (no_slot, no_init2, interposed, mprotect) and nothing
    // stays patched. Sets ev->state = Ran either way.
    bool open(void* icd);
    // Idempotent. Restores every slot, then sets ev->restored, ev->calls, ev->init2_failures and ev->fail from judge_window,
    // and - when `b_created` (B's vkCreateDevice succeeded, so the routed handle is live) and the window verdict is none -
    // ev->b_fd from the routed handle through amdgpu_device_get_fd, under the window lock. A failed restore is logged as an
    // ERROR and forces fail = restore. The destructor calls close(false).
    void close(bool b_created = false);
    bool is_open() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    IsoEvidence* ev_;
};

// After a successful window: B's DRM file (ev->b_fd, from close()) against every other amdgpu /dev/dri fd of the process, by
// drm-client-id from fdinfo, else kcmp(KCMP_FILE). B's fd must be in the snapshot and at least one other amdgpu DRM fd
// must exist (else Unknown). Not proven unique => fail = client_id_shared. Reads no globals.
void verify_isolation(IsoEvidence* ev);

}  // namespace wdb::mirror
