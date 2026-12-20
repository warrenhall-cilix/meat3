// WDB HUD (docs/HUD.md, "NVIDIA: NVML"): the NVIDIA source of the sampler. libnvidia-ml.so.1 is opened with dlopen by a
// helper thread of the sampler ("wdb-hud-nvml"), never linked, never touched by a render or submit path. NVML calls can
// block (the driver's RM lock, a GPU falling off the bus): they run on the helper only, and the sampler waits for an answer
// for a bounded time (Source::poll), so a slow or hung NVML leaves the source unavailable instead of stalling the HUD.
//
// The first half is pure (the NVML ABI subset the HUD uses, error names, the per-process lookup) and unit-tested without
// NVML (tests/unit/test_hud_parse.cpp); the second is the helper thread (nvml.cpp).
#pragma once

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace wdb::hud::nvml {

// ---- the NVML ABI subset (nvml.h of the driver; stable since R470: the _v2 / _v3 entry points are the versioned ones) ----
constexpr int kSuccess = 0;
constexpr int kErrUninitialized = 1;
constexpr int kErrInvalidArgument = 2;
constexpr int kErrNotSupported = 3;
constexpr int kErrNoPermission = 4;
constexpr int kErrNotFound = 6;
constexpr int kErrInsufficientSize = 7;
constexpr int kErrDriverNotLoaded = 9;
constexpr int kErrTimeout = 10;
constexpr int kErrIrqIssue = 11;
constexpr int kErrLibraryNotFound = 12;
constexpr int kErrFunctionNotFound = 13;
constexpr int kErrGpuIsLost = 15;
constexpr int kErrLibRmVersionMismatch = 18;
constexpr int kErrUnknown = 999;
// The HUD's own codes (never returned by NVML).
constexpr int kNoSymbol = -1;         // the entry point is not exported by this libnvidia-ml
constexpr int kPidNotListed = -2;     // this process is in neither running-process list
constexpr int kValueNotAvailable = -3;  // NVML_VALUE_NOT_AVAILABLE (all ones) in the field
constexpr int kNotAsked = -4;         // not read yet

constexpr unsigned kTemperatureGpu = 0;  // NVML_TEMPERATURE_GPU
constexpr unsigned kClockGraphics = 0;   // NVML_CLOCK_GRAPHICS
constexpr unsigned kClockMem = 2;        // NVML_CLOCK_MEM
constexpr unsigned long long kNvmlValueNotAvailable = ~0ull;

struct Utilization {  // nvmlUtilization_t
    unsigned int gpu, memory;
};
struct Memory {  // nvmlMemory_t (v1)
    unsigned long long total, free, used;
};
struct MemoryV2 {  // nvmlMemory_v2_t: `used` without the driver's reservation, as nvidia-smi shows it
    unsigned int version;
    unsigned long long total, reserved, free, used;
};
constexpr unsigned int kMemoryV2Version = static_cast<unsigned int>(sizeof(MemoryV2)) | (2u << 24);  // NVML_STRUCT_VERSION(Memory, 2)
struct ProcessInfo {  // nvmlProcessInfo_t (the _v3 running-process queries)
    unsigned int pid;
    unsigned long long usedGpuMemory;
    unsigned int gpuInstanceId, computeInstanceId;
};
static_assert(sizeof(Utilization) == 8 && sizeof(Memory) == 24 && sizeof(MemoryV2) == 40 && sizeof(ProcessInfo) == 24, "NVML ABI");

// "not_supported", "no_permission", ... ("err_<n>" for a code not named here).
std::string error_name(int rc);

// The memory NVML reports for `pid` in the graphics and compute lists (one process may be in both: the larger entry, not
// the sum, since both name the same allocations). kValueNotAvailable when it is listed without a figure, kPidNotListed
// when it is not listed.
struct ProcMem {
    int rc = kPidNotListed;
    uint64_t bytes = 0;
};
ProcMem proc_mem(const ProcessInfo* graphics, size_t ng, const ProcessInfo* compute, size_t nc, uint32_t pid);

// ---- what one reading of a card holds ------------------------------------------------------------------------------------
enum Field { kUtilGpu, kUtilMem, kTemp, kPower, kSclk, kMclk, kMemUsed, kMemTotal, kFan, kProcMem, kFieldCount };
// The HUD_SOURCE name of each field's NVML query (several fields share one query).
const char* source_name(Field f);  // nvml_utilization, nvml_temperature, nvml_power, nvml_clock_graphics, nvml_clock_memory, nvml_memory, nvml_fan, nvml_proc
struct Reading {
    int rc[kFieldCount];
    double v[kFieldCount];  // units: %, C, W, MHz, MiB, % (fan), MiB (proc)
    Reading() {
        for (int& r : rc) r = kNotAsked;
        for (double& x : v) x = 0;
    }
};

// ---- the helper thread (nvml.cpp) ----------------------------------------------------------------------------------------
struct CardResult {
    std::string bdf;
    int handle_rc = kNotAsked;  // nvmlDeviceGetHandleByPciBusId_v2
    Reading r;
};
struct Snapshot {
    // "" while NVML works (or is still loading); else why the whole source is unavailable, for good: dlopen_failed,
    // dlsym_<name>, init_<error_name>. Never retried (a driver that was not there at start does not appear later).
    std::string fatal;
    bool fresh = false;           // this poll took an answer (`cards` is new)
    bool slow = false;            // the helper has been on one request for more than the slow limit (`fresh` is false)
    std::vector<CardResult> cards;  // the last completed answer (by bdf)
};
// One per process (leaked with the sampler). Every method runs on the sampler thread.
class Source {
public:
    // Asks the helper (started on the first call) for a reading of every card in `bdfs` ("0000:01:00.0" form) when it is
    // idle, and waits up to `wait_ns` for an answer not taken before (`fresh`). A request still in progress is not replaced:
    // its answer is taken by a later poll. `slow_ns`: a request older than this marks the snapshot slow.
    void poll(const std::vector<std::string>& bdfs, uint64_t wait_ns, uint64_t slow_ns, Snapshot* out);
private:
    bool started_ = false;
    uint64_t seen_ = 0;  // the helper's answer counter as last taken
};

}  // namespace wdb::hud::nvml
