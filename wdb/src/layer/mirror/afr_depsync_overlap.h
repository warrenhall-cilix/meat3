// AFR Stage 2b P6, ruling 57: the overlapped history copy (WDB_AFR_DEPSYNC_WAIT=gpu, docs/AFR.md 17.10). The pure parts of
// afr_depsync.cpp's GPU-waited form: the knob, the timeline value book of a receiving device, the ring of jobs in flight (the
// back-pressure), the resolve plan every job follows whatever happened to it, and the second-queue rule. No Vulkan calls, no
// layer state; unit-tested in tests/unit/test_afr_depsync_overlap.cpp.
//
// The mechanism in one paragraph. At a present that changes the owner, the application's thread records and submits the
// owner's copy-out (queue-ordered behind the frame), then records and submits the reader's copy-in on the reader's half of
// the same present queue, with a wait on a timeline semaphore of the reader's device that the layer signals from the CPU
// (value v), and returns. A helper thread (one per device pair) waits for the copy-out's fence, runs the host step, signals v,
// waits for the copy-in's fence and releases the transport slots. Every later submit of the application on the reader's
// queue follows the copy-in by queue order (the copy-in's last barrier has ALL_COMMANDS as its second scope); a submit on
// another queue of either device of a job in flight waits on the CPU until the job is resolved (counted). The copy-in is
// submitted before any later application submit on its queue, so no application batch ever waits on a signal submitted
// after it on the same queue.
#pragma once

#include <cstdint>
#include <cstring>

namespace wdb::mirror::afr::dsync::overlap {

// WDB_AFR_DEPSYNC_WAIT: cpu (the copy is waited for inside the present, sections 17.1-17.9) | gpu (this form) | auto (the default
// since ruling 67a: gpu on a pair of two RADV devices, cpu otherwise; gpu falls back to cpu as below).
enum class Wait : uint8_t { Cpu = 0, Gpu = 1, Auto = 2 };
// Unset or empty: auto. False: malformed (the caller warns and keeps auto).
inline bool parse_wait(const char* s, Wait* out) {
    if (!s || !*s || !std::strcmp(s, "auto")) return *out = Wait::Auto, true;
    if (!std::strcmp(s, "cpu")) return *out = Wait::Cpu, true;
    if (!std::strcmp(s, "gpu")) return *out = Wait::Gpu, true;
    return false;
}
inline const char* to_string(Wait w) { return w == Wait::Gpu ? "gpu" : w == Wait::Auto ? "auto" : "cpu"; }
// Ruling 67 (1), amended by ruling 67a: what auto means for a device pair. two: A and B are two physical devices (icd.cpp
// same_physical_device false); radv: both are driven by RADV (driverID VK_DRIVER_ID_MESA_RADV on A and on B), the driver the gpu
// form was measured and soaked on (its timeline semaphores are served by a submit thread, so a wait submitted before its signal
// is supported). Every other pair runs cpu under auto; gpu asked by name still forces it anywhere.
inline bool wants_gpu(Wait w, bool two, bool radv) { return w == Wait::Gpu || (w == Wait::Auto && two && radv); }
// AFR_DEP_INIT / AFR_DEP_SYNC_TOTAL wait_why= when auto chose (no fallback): why.
inline const char* auto_why(bool two, bool radv) { return !two ? "auto_same_device" : radv ? "auto_radv_pair" : "auto_unverified_driver"; }
// Ruling 67a: VK_DRIVER_ID_MESA_RADV (a number: no Vulkan header here; tests/unit/test_afr_depsync_overlap.cpp checks it).
inline constexpr uint32_t kDriverRadv = 3;
inline bool radv_pair(bool a_has, uint32_t a_id, bool b_has, uint32_t b_id) { return a_has && b_has && a_id == kDriverRadv && b_id == kDriverRadv; }

// Why a device asked for gpu runs cpu instead (AFR_DEP_INIT wait_why=, AFR_DEP_SYNC_TOTAL fallback_why=). Decided at device
// creation (version, feature, entry points) or at the first owner change that would use it (the semaphores); for good.
enum class Fallback : uint8_t {
    None = 0,     // gpu in use (or cpu asked)
    ApiVersion,   // the instance's API version is below 1.2: no core timeline semaphores
    NoFeature,    // timelineSemaphore not supported on A or on B
    NoEntry,      // vkSignalSemaphore / vkCreateSemaphore missing from a dispatch table
    Semaphore,    // creating the per-device timeline semaphore failed
    Pool,         // the job's command buffers or fences could not be made
    Chain,        // the device create chain could not be edited to enable the feature
};
inline const char* to_string(Fallback f) {
    switch (f) {
        case Fallback::ApiVersion: return "api_version";
        case Fallback::NoFeature: return "no_timeline_feature";
        case Fallback::NoEntry: return "no_entry_point";
        case Fallback::Semaphore: return "semaphore";
        case Fallback::Pool: return "pool";
        case Fallback::Chain: return "create_chain";
        case Fallback::None: break;
    }
    return "none";
}

// The values of one receiving device's timeline semaphore. reserve() at the present (under the present's lock); the helper
// signals in job order, so the signalled value only grows. A host signal must be strictly greater than the current value:
// note_signal says whether v still has to be signalled (false: a later value is already signalled, which satisfies v's
// waiter too).
struct Book {
    uint64_t next = 0;       // the last value handed to a copy-in
    uint64_t signalled = 0;  // the highest value signalled
    uint64_t reserve() { return ++next; }
    bool note_signal(uint64_t v) {
        if (v <= signalled) return false;
        signalled = v;
        return true;
    }
    bool pending() const { return signalled < next; }
};

// Jobs in flight per device pair. Owner changes alternate direction (a -> b, then b -> a), so job k + 1 uses the other
// direction's channels and job k + 2 reuses job k's slots and command buffers: two entries (kRing, the default), and a present
// whose entry is still busy waits for it first (back-pressure, counted). seq counts jobs from 0. WDB_TEST_DSYNC_RING=3|4 (test
// only, open item of ruling 57) gives n entries and slots_per_dir(n) transport slots per channel and direction.
inline constexpr uint32_t kRing = 2;
inline constexpr uint32_t kRingMax = 4;
struct Ring {
    uint32_t n = kRing;  // entries in use (2..kRingMax)
    bool busy[kRingMax] = {};
    uint64_t seq = 0;  // the next job's number
    uint32_t next_index() const { return static_cast<uint32_t>(seq % n); }
    bool next_free() const { return !busy[next_index()]; }
    // Takes the next entry (the caller checked next_free). Returns its index.
    uint32_t take() {
        const uint32_t k = next_index();
        busy[k] = true;
        ++seq;
        return k;
    }
    void done(uint32_t k) {
        if (k < kRingMax) busy[k] = false;
    }
    bool idle() const {
        for (bool b : busy)
            if (b) return false;
        return true;
    }
};

// WDB_TEST_DSYNC_RING: unset or 2 (the default), 3 or 4. False: malformed (the caller keeps 2 and warns).
inline bool parse_ring(const char* s, uint32_t* out) {
    if (!s || !*s) return *out = kRing, true;
    if ((s[0] == '2' || s[0] == '3' || s[0] == '4') && !s[1]) return *out = static_cast<uint32_t>(s[0] - '0'), true;
    return false;
}
// Transport slots per channel (one channel per image and direction) for n ring entries: the jobs of one direction in flight at
// once, when owner changes alternate (2: one, as before; 3 and 4: two).
inline uint32_t slots_per_dir(uint32_t n) { return (n + 1) / 2; }
// The slot of the next job in direction `from`: each direction rotates over its slots (dir_jobs: that direction's jobs so far).
inline uint32_t job_slot(uint64_t dir_jobs, uint32_t slots) { return slots ? static_cast<uint32_t>(dir_jobs % slots) : 0; }
// The next job may start: its ring entry is free, and no job in flight uses the same direction's channels in the same slot.
// Directions repeat when an owner change copied nothing (a -> b with a job, b -> a without, a -> b again): the job then reuses
// a slot whose job may still be in flight, which the entry alone does not stop. from / slot: each entry's job.
inline bool may_start(const Ring& r, const uint32_t* from, const uint32_t* slot, uint32_t want_from, uint32_t want_slot) {
    if (!r.next_free()) return false;
    for (uint32_t k = 0; k < r.n; ++k)
        if (r.busy[k] && from[k] == want_from && slot[k] == want_slot) return false;
    return true;
}

// What happened to one job, step by step (the helper fills it in order). A step that did not happen is false.
struct Outcome {
    bool out_submitted = false;  // the copy-out was submitted on the source device (in the present)
    bool in_submitted = false;   // the copy-in was submitted on the reader (in the present, or by a flush), waiting for the value
    bool in_held = false;        // ruling 67 (at=touch): the copy-in was recorded and held (not yet submitted) when the helper looked
    bool out_done = false;       // the copy-out's fence was seen signalled
    bool host_done = false;      // every image's host step succeeded
    bool can_signal = false;     // the reader may still be called (A always; B while usable)
    bool signalled = false;      // the value was signalled (or a later one already was)
    bool in_done = false;        // the copy-in's fence was seen signalled
};

// The device bits of transport sides (xfer.h kBusyA = 1, kBusyB = 2).
inline constexpr uint8_t dev_busy(uint32_t dev) { return dev == 0 ? 1u : 2u; }

// What the helper does after the copy-out's wait (and the host step), whatever happened: every path signals the value when
// the copy-in was submitted and the reader can be called, so no submit of the application ever waits for a value nobody
// signals (a reader that cannot be called is a B out of use: its queue is abandoned with it, as every other B queue).
struct Plan {
    bool signal = false;   // signal the reader's value now
    bool wait_in = false;  // then wait for the copy-in's fence
};
inline Plan plan_after_out(const Outcome& o) {
    Plan p;
    p.signal = (o.in_submitted || o.in_held) && o.can_signal;  // a held copy-in finds its value signalled when it is submitted
    p.wait_in = p.signal;  // wait_in is decided again once the signal's result is known (finish)
    return p;
}

// The end of a job. ok: every step ran (the slots go back to Free, the statistics count it, AFR_DEP_SYNC); else the job failed
// (AFR_DEP_FAIL, AFR off: as the CPU-waited form) and `busy` names the sides that may still touch the slots (abort_slot): the
// source while its copy-out was submitted and not seen done; the reader while its copy-in was submitted and not seen done
// (a copy-in whose value was never signalled still runs when a later value is: it stays busy).
struct Finish {
    bool ok = false;
    uint8_t busy = 0;
};
inline Finish finish(const Outcome& o, uint32_t from, uint32_t to) {
    Finish f;
    f.ok = o.out_submitted && o.in_submitted && o.out_done && o.host_done && o.signalled && o.in_done;
    if (f.ok) return f;
    if (o.out_submitted && !o.out_done) f.busy = static_cast<uint8_t>(f.busy | dev_busy(from));
    if (o.in_submitted && !o.in_done) f.busy = static_cast<uint8_t>(f.busy | dev_busy(to));
    return f;
}
// The step named in AFR_DEP_FAIL for a failed job (the first that did not happen; the present's own failure wins).
inline const char* fail_step(const Outcome& o, const char* present_step) {
    if (present_step) return present_step;
    if (!o.out_done) return "wait";
    if (!o.host_done) return "host_step";
    if (!o.signalled) return o.can_signal ? "signal" : "b_out_of_use";
    if (!o.in_done) return "wait";
    return "none";
}

// The second-queue rule: a submit whose half on device d goes to queue q while a job in flight uses device d on another queue
// (the copy-out's queue on the source, the copy-in's on the reader) waits on the CPU until that job is resolved. The job's
// own queue needs no wait: queue order puts the submit behind the copy.
inline bool must_wait(bool job_uses_dev, uint64_t job_queue, uint64_t submit_queue) {
    return job_uses_dev && job_queue != 0 && submit_queue != 0 && job_queue != submit_queue;
}
// AFR_DEP_SYNC ahead_us (review F9): a submit counts as made ahead of a held copy-in only when it is on the copy-in's queue and
// the reader's half of it runs the application's recording (full: bit 0 A, bit 1 B, from the submit's route; a submit routed
// to the other device sends the reader only the xfer variant, or nothing).
inline bool counts_ahead(uint8_t full, uint32_t reader, uint64_t job_queue, uint64_t submit_queue) {
    return reader < 2 && ((full >> reader) & 1u) != 0 && submit_queue != 0 && submit_queue == job_queue;
}

}  // namespace wdb::mirror::afr::dsync::overlap
