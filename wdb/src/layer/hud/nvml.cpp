// WDB HUD: the NVIDIA source (nvml.h; docs/HUD.md "NVIDIA: NVML").
#include "layer/hud/nvml.h"

#include <dlfcn.h>
#include <pthread.h>
#include <sched.h>
#include <sys/resource.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/syscall.h>
#endif

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <map>

#include "common/sigblock.h"

namespace wdb::hud::nvml {

std::string error_name(int rc) {
    switch (rc) {
        case kSuccess: return "ok";
        case kErrUninitialized: return "uninitialized";
        case kErrInvalidArgument: return "invalid_argument";
        case kErrNotSupported: return "not_supported";
        case kErrNoPermission: return "no_permission";
        case kErrNotFound: return "not_found";
        case kErrInsufficientSize: return "insufficient_size";
        case kErrDriverNotLoaded: return "driver_not_loaded";
        case kErrTimeout: return "timeout";
        case kErrIrqIssue: return "irq_issue";
        case kErrLibraryNotFound: return "library_not_found";
        case kErrFunctionNotFound: return "function_not_found";
        case kErrGpuIsLost: return "gpu_is_lost";
        case kErrLibRmVersionMismatch: return "lib_rm_version_mismatch";
        case kErrUnknown: return "unknown";
        case kNoSymbol: return "no_symbol";
        case kPidNotListed: return "pid_not_listed";
        case kValueNotAvailable: return "value_not_available";
        case kNotAsked: return "not_asked";
        default: return "err_" + std::to_string(rc);
    }
}

ProcMem proc_mem(const ProcessInfo* graphics, size_t ng, const ProcessInfo* compute, size_t nc, uint32_t pid) {
    ProcMem m;
    auto scan = [&](const ProcessInfo* p, size_t n) {
        for (size_t i = 0; p && i < n; ++i) {
            if (p[i].pid != pid) continue;
            if (p[i].usedGpuMemory == kNvmlValueNotAvailable) {
                if (m.rc != kSuccess) m.rc = kValueNotAvailable;
                continue;
            }
            m.bytes = m.rc == kSuccess ? std::max<uint64_t>(m.bytes, p[i].usedGpuMemory) : p[i].usedGpuMemory;
            m.rc = kSuccess;
        }
    };
    scan(graphics, ng);
    scan(compute, nc);
    return m;
}

const char* source_name(Field f) {
    switch (f) {
        case kUtilGpu:
        case kUtilMem: return "nvml_utilization";
        case kTemp: return "nvml_temperature";
        case kPower: return "nvml_power";
        case kSclk: return "nvml_clock_graphics";
        case kMclk: return "nvml_clock_memory";
        case kMemUsed:
        case kMemTotal: return "nvml_memory";
        case kFan: return "nvml_fan";
        case kProcMem: return "nvml_proc";
        case kFieldCount: break;
    }
    return "nvml";
}

namespace {

using Device = void*;
struct Api {
    int (*init)() = nullptr;
    int (*by_bus)(const char*, Device*) = nullptr;
    int (*util)(Device, Utilization*) = nullptr;
    int (*temp)(Device, unsigned, unsigned*) = nullptr;
    int (*power)(Device, unsigned*) = nullptr;
    int (*clock)(Device, unsigned, unsigned*) = nullptr;
    int (*mem)(Device, Memory*) = nullptr;
    int (*mem2)(Device, MemoryV2*) = nullptr;
    int (*fan)(Device, unsigned*) = nullptr;
    int (*gfx_procs)(Device, unsigned*, ProcessInfo*) = nullptr;
    int (*cmp_procs)(Device, unsigned*, ProcessInfo*) = nullptr;
};

// The helper's shared state: the sampler posts `want` and bumps `req`; the helper answers into `cards` and sets `done`.
struct Shared {
    std::mutex mu;
    std::condition_variable cv;
    uint64_t req = 0, done = 0;
    std::vector<std::string> want;
    std::vector<CardResult> cards;
    std::string fatal;
    std::chrono::steady_clock::time_point taken{};  // when the request in progress was posted, then taken
};
Shared& sh() {
    static Shared* s = new Shared;  // leaked: the helper may still run at process exit
    return *s;
}

template <class F>
bool sym(void* h, const char* name, F* out) {
    *out = reinterpret_cast<F>(dlsym(h, name));
    return *out != nullptr;
}

// Both running-process lists, read into `buf` (grown once when NVML says it is short). rc of the graphics query, or the
// compute one when only that answered.
int read_procs(const Api& a, Device d, uint32_t pid, ProcMem* out) {
    std::vector<ProcessInfo> g(64), c(64);
    unsigned ng = 0, nc = 0;
    auto q = [&](int (*fn)(Device, unsigned*, ProcessInfo*), std::vector<ProcessInfo>& v, unsigned* n) -> int {
        if (!fn) return kNoSymbol;
        *n = static_cast<unsigned>(v.size());
        int rc = fn(d, n, v.data());
        if (rc == kErrInsufficientSize) {
            v.resize(*n + 16);
            *n = static_cast<unsigned>(v.size());
            rc = fn(d, n, v.data());
        }
        if (rc != kSuccess) *n = 0;
        *n = std::min<unsigned>(*n, static_cast<unsigned>(v.size()));
        return rc;
    };
    const int rg = q(a.gfx_procs, g, &ng);
    const int rcmp = q(a.cmp_procs, c, &nc);
    if (rg != kSuccess && rcmp != kSuccess) return rg;
    *out = proc_mem(g.data(), ng, c.data(), nc, pid);
    return out->rc;
}

void read_card(const Api& a, Device d, uint32_t pid, Reading* r) {
    Utilization u{};
    const int ru = a.util ? a.util(d, &u) : kNoSymbol;
    r->rc[kUtilGpu] = r->rc[kUtilMem] = ru;
    r->v[kUtilGpu] = u.gpu;
    r->v[kUtilMem] = u.memory;
    unsigned t = 0;
    r->rc[kTemp] = a.temp ? a.temp(d, kTemperatureGpu, &t) : kNoSymbol;
    r->v[kTemp] = t;
    unsigned mw = 0;
    r->rc[kPower] = a.power ? a.power(d, &mw) : kNoSymbol;
    r->v[kPower] = mw / 1000.0;
    unsigned mhz = 0;
    r->rc[kSclk] = a.clock ? a.clock(d, kClockGraphics, &mhz) : kNoSymbol;
    r->v[kSclk] = mhz;
    mhz = 0;
    r->rc[kMclk] = a.clock ? a.clock(d, kClockMem, &mhz) : kNoSymbol;
    r->v[kMclk] = mhz;
    // v2 first: v1's `used` counts the driver's reservation too (about 400 MiB more than nvidia-smi on an RTX 5080).
    MemoryV2 m2{};
    m2.version = kMemoryV2Version;
    int rm = a.mem2 ? a.mem2(d, &m2) : kNoSymbol;
    if (rm == kSuccess) {
        r->v[kMemUsed] = static_cast<double>(m2.used >> 20);
        r->v[kMemTotal] = static_cast<double>(m2.total >> 20);
    } else {
        Memory m{};
        rm = a.mem ? a.mem(d, &m) : kNoSymbol;
        r->v[kMemUsed] = static_cast<double>(m.used >> 20);
        r->v[kMemTotal] = static_cast<double>(m.total >> 20);
    }
    r->rc[kMemUsed] = r->rc[kMemTotal] = rm;
    unsigned fan = 0;
    r->rc[kFan] = a.fan ? a.fan(d, &fan) : kNoSymbol;
    r->v[kFan] = fan;
    ProcMem pm;
    r->rc[kProcMem] = read_procs(a, d, pid, &pm);
    r->v[kProcMem] = static_cast<double>(pm.bytes >> 20);
}

void set_name() {
#if defined(__linux__)
    pthread_setname_np(pthread_self(), "wdb-hud-nvml");
#elif defined(__APPLE__)
    pthread_setname_np("wdb-hud-nvml");
#endif
}

void* helper_main(void*) {
    set_name();
#if defined(__linux__)
    // The sampler's class (sampler.cpp): background, lowest weight, still scheduled under load.
    sched_param sp{};
    pthread_setschedparam(pthread_self(), SCHED_BATCH, &sp);
    setpriority(PRIO_PROCESS, static_cast<id_t>(syscall(SYS_gettid)), 19);
#endif
    Shared& S = sh();
    Api a;
    std::string fatal;
    // By soname only: the driver's copy (the host's, or the one pressure-vessel imports), or a stub on LD_LIBRARY_PATH (the bench).
    void* h = dlopen("libnvidia-ml.so.1", RTLD_NOW | RTLD_LOCAL);  // never dlclosed: NVML keeps threads and fds of its own
    if (!h) {
        fatal = "dlopen_failed";
    } else if (!sym(h, "nvmlInit_v2", &a.init)) {
        fatal = "dlsym_nvmlInit_v2";
    } else if (!sym(h, "nvmlDeviceGetHandleByPciBusId_v2", &a.by_bus)) {
        fatal = "dlsym_nvmlDeviceGetHandleByPciBusId_v2";
    } else {
        sym(h, "nvmlDeviceGetUtilizationRates", &a.util);
        sym(h, "nvmlDeviceGetTemperature", &a.temp);
        sym(h, "nvmlDeviceGetPowerUsage", &a.power);
        sym(h, "nvmlDeviceGetClockInfo", &a.clock);
        sym(h, "nvmlDeviceGetMemoryInfo", &a.mem);
        sym(h, "nvmlDeviceGetMemoryInfo_v2", &a.mem2);
        sym(h, "nvmlDeviceGetFanSpeed", &a.fan);
        sym(h, "nvmlDeviceGetGraphicsRunningProcesses_v3", &a.gfx_procs);
        sym(h, "nvmlDeviceGetComputeRunningProcesses_v3", &a.cmp_procs);
        const int rc = a.init();
        if (rc != kSuccess) fatal = "init_" + error_name(rc);
    }
    const uint32_t pid = static_cast<uint32_t>(getpid());
    std::map<std::string, std::pair<int, Device>> handles;  // bdf -> (rc, handle); a failed lookup is not retried
    for (;;) {
        std::vector<std::string> want;
        uint64_t req = 0;
        {
            std::unique_lock<std::mutex> lk(S.mu);
            if (!fatal.empty()) {
                S.fatal = fatal;
                S.done = S.req;
                S.cv.notify_all();
                return nullptr;  // for good: polls see `fatal` and never wait again
            }
            S.cv.wait(lk, [&] { return S.req != S.done; });
            req = S.req;
            want = S.want;
            S.taken = std::chrono::steady_clock::now();
        }
        std::vector<CardResult> out;
        out.reserve(want.size());
        for (const std::string& bdf : want) {
            CardResult c;
            c.bdf = bdf;
            auto it = handles.find(bdf);
            if (it == handles.end()) {
                Device d = nullptr;
                const int rc = a.by_bus(bdf.c_str(), &d);
                it = handles.emplace(bdf, std::make_pair(rc, d)).first;
            }
            c.handle_rc = it->second.first;
            if (c.handle_rc == kSuccess) read_card(a, it->second.second, pid, &c.r);
            out.push_back(std::move(c));
        }
        std::lock_guard<std::mutex> lk(S.mu);
        S.cards = std::move(out);
        S.done = req;
        S.cv.notify_all();
    }
}

}  // namespace

void Source::poll(const std::vector<std::string>& bdfs, uint64_t wait_ns, uint64_t slow_ns, Snapshot* out) {
    Shared& S = sh();
    out->fresh = false;
    out->slow = false;
    std::unique_lock<std::mutex> lk(S.mu);
    if (!started_) {
        started_ = true;
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        pthread_attr_setstacksize(&attr, 256 * 1024);
        pthread_t tid;
        int rc;
        {
            BlockAllSignals block;  // as the sampler: process-directed signals go to the application's threads
            rc = pthread_create(&tid, &attr, helper_main, nullptr);
        }
        pthread_attr_destroy(&attr);
        if (rc != 0) S.fatal = "thread_" + std::to_string(rc);
    }
    if (S.fatal.empty()) {
        const bool posted = S.req == S.done;
        if (posted) {  // the helper is idle: a new request
            S.want = bdfs;
            ++S.req;
            S.taken = std::chrono::steady_clock::now();
            S.cv.notify_all();
        }
        // An answer not taken yet: the one to this request, or a slow one that arrived since the last poll (taken at once;
        // it is at most about a period old). Only a request posted now is waited for: while the helper is still on an
        // older one the sampler does not wait at all, so a slow NVML costs it at most one wait per request.
        out->fresh = S.cv.wait_for(lk, std::chrono::nanoseconds(posted ? wait_ns : 0), [&] { return S.done != seen_ || !S.fatal.empty(); }) &&
                     S.fatal.empty();
        if (out->fresh) seen_ = S.done;
        if (!out->fresh && S.fatal.empty() && S.req != S.done)
            out->slow = std::chrono::steady_clock::now() - S.taken > std::chrono::nanoseconds(slow_ns);
    }
    out->fatal = S.fatal;
    out->cards = S.cards;
}

}  // namespace wdb::hud::nvml
