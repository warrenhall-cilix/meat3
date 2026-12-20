#include "common/log.h"

#include <sys/stat.h>
#include <unistd.h>

#include <pthread.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <mutex>

#include "common/ring.h"
#include "common/sigblock.h"

#if defined(__linux__)
#include <sys/syscall.h>
#endif

extern char** environ;

namespace wdb::log {
namespace {

constexpr uint64_t kFlushIntervalNs = 100'000'000;  // legacy synchronous path only
constexpr size_t kLineMax = 4352;                      // formatted line incl. prefix and '\n'
constexpr uint64_t kWriterPollMs = 5;
constexpr uint64_t kDropReportNs = 1'000'000'000;
constexpr uint32_t kTagNone = 0;
constexpr uint32_t kTagStats = 1;  // lines exempt from the size cap (cap_exempt()): STATS, MIRROR_STATS, ...

enum Mode : int { kLegacy = 0, kRing = 1, kClosed = 2 };

struct State {
    std::mutex mu;               // init/shutdown, the sink and the legacy synchronous path; never taken on the ring path
    FILE* fp = nullptr;          // owned file, or nullptr
    bool use_stderr = false;
    bool initialised = false;
    bool atexit_installed = false;
    std::string path;
    Sink sink;
    uint64_t last_flush_ns = 0;

    std::atomic<bool> sink_set{false};
    std::atomic<int> mode{kLegacy};
    std::atomic<MpscRing*> ring{nullptr};  // leaked: late producers may still hold it
    std::atomic<uint64_t> dropped_total{0};
    std::atomic<uint64_t> dropped_unreported{0};

    // Writer thread.
    std::mutex wmu;
    std::condition_variable wcv;
    std::atomic<bool> stop{false};
    std::atomic<bool> writer_alive{false};
    // Owned by the writer thread while it runs (set before it starts).
    FILE* wfp = nullptr;
    bool wfile = false;
    uint64_t max_bytes = 0;
    std::atomic<uint64_t> written{0};
    std::atomic<bool> truncated{false};
};

// Intentionally leaked: the atexit flush and late threads must never see a destroyed object.
State& st() {
    static State* s = new State;
    return *s;
}

std::atomic<int> g_level{static_cast<int>(Level::Info)};

uint64_t mono_ns() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1'000'000'000ull + static_cast<uint64_t>(ts.tv_nsec);
}

uint64_t current_tid() {
#if defined(__linux__)
    return static_cast<uint64_t>(syscall(SYS_gettid));
#elif defined(__APPLE__)
    uint64_t t = 0;
    pthread_threadid_np(nullptr, &t);
    return t;
#else
    return 0;
#endif
}

bool is_space_or_control(char c) {
    unsigned char u = static_cast<unsigned char>(c);
    return u <= 0x20 || u == 0x7f;  // space, \t \n \v \f \r and every other control character
}

struct ThreadInfo {
    uint64_t tid = 0;
    char name[32] = {};
    ThreadInfo() {
        tid = current_tid();
#if defined(__linux__)
        char p[64];
        std::snprintf(p, sizeof p, "/proc/self/task/%llu/comm", static_cast<unsigned long long>(tid));
        if (FILE* f = std::fopen(p, "r")) {
            if (std::fgets(name, sizeof name, f)) {
                size_t n = std::strlen(name);
                while (n && (name[n - 1] == '\n' || name[n - 1] == '\r')) name[--n] = 0;
            }
            std::fclose(f);
        }
#elif defined(__APPLE__)
        pthread_getname_np(pthread_self(), name, sizeof name);
#endif
        for (char* c = name; *c; ++c) {
            if (is_space_or_control(*c)) *c = '_';
        }
        if (!name[0]) std::snprintf(name, sizeof name, "?");
    }
};

const ThreadInfo& thread_info() {
    thread_local ThreadInfo ti;  // cached per thread
    return ti;
}

bool mkdir_p(const std::string& dir) {
    if (dir.empty()) return false;
    std::string cur;
    size_t i = 0;
    while (i <= dir.size()) {
        size_t j = dir.find('/', i);
        if (j == std::string::npos) j = dir.size();
        cur = dir.substr(0, j);
        if (!cur.empty()) {
            if (mkdir(cur.c_str(), 0755) != 0 && errno != EEXIST) return false;
        }
        i = j + 1;
    }
    struct stat sb{};
    return stat(dir.c_str(), &sb) == 0 && S_ISDIR(sb.st_mode);
}

std::string dir_of(const std::string& path) {
    size_t p = path.rfind('/');
    return p == std::string::npos ? std::string() : path.substr(0, p);
}

std::string read_link(const char* p) {
    char buf[4096];
    ssize_t n = readlink(p, buf, sizeof buf - 1);
    return n > 0 ? std::string(buf, static_cast<size_t>(n)) : std::string();
}

std::string cmdline_string() {
    std::string out;
    if (FILE* f = std::fopen("/proc/self/cmdline", "r")) {
        char buf[4096];
        size_t n;
        while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) out.append(buf, n);
        std::fclose(f);
    }
    for (char& c : out) {
        if (c == '\0') c = ' ';
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

bool env_relevant(const char* kv) {
    // __GL_ / __NV_ / __VK_LAYER_NV_: NVIDIA's driver and its implicit layer read these (PRIME offload, shader cache, threading).
    static const char* const prefixes[] = {"WDB_", "VK_", "VKD3D_", "RADV_", "MESA_", "PROTON_", "DXVK_", "__GL_", "__NV_", "__VK_LAYER_NV_"};
    for (const char* p : prefixes) {
        if (std::strncmp(kv, p, std::strlen(p)) == 0) return true;
    }
    return false;
}

// Legacy synchronous path (before init, after shutdown, writer unavailable). Caller holds st().mu.
void emit_locked(State& s, const char* line, size_t len, bool force_flush) {
    if (s.sink) {
        s.sink(std::string(line, len));
        return;
    }
    FILE* out = s.fp ? s.fp : stderr;
    std::fwrite(line, 1, len, out);
    uint64_t now = mono_ns();
    if (force_flush || now - s.last_flush_ns >= kFlushIntervalNs) {
        std::fflush(out);
        s.last_flush_ns = now;
    }
}

void set_thread_name_self() {
#if defined(__linux__)
    pthread_setname_np(pthread_self(), "wdb-log");
#elif defined(__APPLE__)
    pthread_setname_np("wdb-log");
#endif
}

// Writer side of one record. Applies the size cap; the lines that cap_exempt() names are exempt once it is reached.
void write_record(State& s, const char* data, size_t len, uint32_t tag) {
    const bool stats = (tag & kTagStats) != 0;
    if (s.truncated.load(std::memory_order_relaxed)) {
        if (!stats) return;
    } else if (s.wfile && s.max_bytes && !stats && s.written.load(std::memory_order_relaxed) + len > s.max_bytes) {
        char line[256];
        char msg[128];
        int m = std::snprintf(msg, sizeof msg, "LOG_TRUNCATED max_mb=%llu",
                              static_cast<unsigned long long>(s.max_bytes >> 20));
        size_t n = format_line_to(line, sizeof line, Level::Warn, mono_ns(), current_tid(), "wdb-log",
                                  std::string_view(msg, m > 0 ? static_cast<size_t>(m) : 0));
        std::fwrite(line, 1, n, s.wfp);
        s.written.fetch_add(n, std::memory_order_relaxed);
        s.truncated.store(true, std::memory_order_relaxed);
        return;
    }
    std::fwrite(data, 1, len, s.wfp);
    s.written.fetch_add(len, std::memory_order_relaxed);
}

bool report_drops(State& s) {
    uint64_t n = s.dropped_unreported.exchange(0, std::memory_order_relaxed);
    if (!n) return false;
    char line[256];
    char msg[64];
    int m = std::snprintf(msg, sizeof msg, "LOG_DROPPED n=%llu", static_cast<unsigned long long>(n));
    size_t len = format_line_to(line, sizeof line, Level::Warn, mono_ns(), current_tid(), "wdb-log",
                                std::string_view(msg, m > 0 ? static_cast<size_t>(m) : 0));
    write_record(s, line, len, kTagNone);
    return true;
}

void* writer_main(void* arg) {
    State& s = *static_cast<State*>(arg);
    set_thread_name_self();
    MpscRing* ring = s.ring.load(std::memory_order_acquire);
    uint64_t last_drop_report = mono_ns();
    for (;;) {
        // Read `stop` before draining: everything pushed before it was set is then written.
        const bool stopping = s.stop.load(std::memory_order_acquire);
        size_t n = ring->drain([&](const char* d, size_t len, uint32_t tag) { write_record(s, d, len, tag); });
        uint64_t now = mono_ns();
        if ((stopping || now - last_drop_report >= kDropReportNs) && report_drops(s)) {
            last_drop_report = now;
            n = n ? n : 1;  // something was written: flush below
        }
        if (n) std::fflush(s.wfp);
        {
            std::lock_guard<std::mutex> lock(s.wmu);  // publish progress for flush() waiters
        }
        s.wcv.notify_all();
        if (stopping) break;
        if (!n) {
            std::unique_lock<std::mutex> lock(s.wmu);
            s.wcv.wait_for(lock, std::chrono::milliseconds(kWriterPollMs),
                           [&] { return s.stop.load(std::memory_order_acquire); });
        }
    }
    {
        std::lock_guard<std::mutex> lock(s.wmu);
        s.writer_alive.store(false, std::memory_order_release);
    }
    s.wcv.notify_all();
    return nullptr;
}

// Starts the detached writer. Caller holds s.mu. False if the thread could not be created.
bool start_writer(State& s, size_t ring_bytes) {
    if (s.writer_alive.load(std::memory_order_acquire)) return false;  // previous one still winding down
    MpscRing* r = s.ring.load(std::memory_order_acquire);
    if (!r || r->capacity() != MpscRing::round_capacity(ring_bytes) || r->reserved() != r->consumed()) {
        r = new MpscRing(ring_bytes);  // the old ring (tests only) is leaked on purpose
        if (!r->valid()) return false;
        s.ring.store(r, std::memory_order_release);
    }
    s.stop.store(false, std::memory_order_release);
    s.writer_alive.store(true, std::memory_order_release);
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&attr, 256 * 1024);
    pthread_t tid;
    int rc;
    {
        BlockAllSignals block;  // the writer is born with all but the fault signals blocked (common/sigblock.h)
        rc = pthread_create(&tid, &attr, writer_main, &s);
    }
    pthread_attr_destroy(&attr);
    if (rc != 0) {
        s.writer_alive.store(false, std::memory_order_release);
        return false;
    }
    return true;
}

// Stops the writer after it drained the ring; waits at most `wait_ms`. True if it finished.
// Caller holds s.mu. Never joins: the thread is detached.
bool stop_writer(State& s, int wait_ms) {
    if (!s.writer_alive.load(std::memory_order_acquire)) return true;
    s.stop.store(true, std::memory_order_release);
    s.wcv.notify_all();
    std::unique_lock<std::mutex> lock(s.wmu);
    return s.wcv.wait_for(lock, std::chrono::milliseconds(wait_ms),
                          [&] { return !s.writer_alive.load(std::memory_order_acquire); });
}

// Common tail of shutdown() / exit_flush().
void shutdown_impl(bool at_exit, int wait_ms) {
    State& s = st();
    std::unique_lock<std::mutex> lock(s.mu, std::defer_lock);
    if (at_exit) {
        // Never block exit on the mutex (a thread may hold it while stuck in the legacy path).
        if (!lock.try_lock()) return;
    } else {
        lock.lock();
    }
    bool stopped = true;
    if (s.mode.load(std::memory_order_acquire) == kRing) {
        s.mode.store(kClosed, std::memory_order_release);  // new lines are dropped, queued ones are written
        stopped = stop_writer(s, wait_ms);
    }
    if (stopped) {
        if (s.fp) {
            std::fflush(s.fp);
            std::fclose(s.fp);
            s.fp = nullptr;
        } else if (!s.sink) {
            std::fflush(stderr);
        }
        s.wfp = nullptr;
    }  // else the writer is stuck in I/O: leave the file open for it and go on exiting
    s.initialised = false;
    s.use_stderr = false;
    s.path.clear();
    if (!at_exit) s.mode.store(kLegacy, std::memory_order_release);
}

void atexit_flush() { shutdown_impl(true, 200); }

}  // namespace

const char* level_name(Level l) {
    switch (l) {
        case Level::Error: return "ERROR";
        case Level::Warn: return "WARN";
        case Level::Info: return "INFO";
        case Level::Debug: return "DEBUG";
        case Level::Trace: return "TRACE";
    }
    return "?";
}

bool parse_level(std::string_view s, Level* out) {
    std::string t;
    for (char c : s) t += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    static const struct { const char* n; Level l; } tbl[] = {
        {"error", Level::Error}, {"warn", Level::Warn}, {"info", Level::Info},
        {"debug", Level::Debug}, {"trace", Level::Trace}};
    for (const auto& e : tbl) {
        if (t == e.n) {
            *out = e.l;
            return true;
        }
    }
    return false;
}

std::string format_line(Level l, uint64_t mono_ns_v, uint64_t tid, std::string_view thread_name,
                        std::string_view msg) {
    std::string out(thread_name.size() + msg.size() + 96, '\0');
    out.resize(format_line_to(out.data(), out.size(), l, mono_ns_v, tid, thread_name, msg));
    return out;
}

size_t format_line_to(char* dst, size_t cap, Level l, uint64_t mono_ns_v, uint64_t tid, std::string_view thread_name,
                      std::string_view msg) {
    if (cap < 64) return 0;
    int n = std::snprintf(dst, cap, "%llu T%llu/", static_cast<unsigned long long>(mono_ns_v),
                          static_cast<unsigned long long>(tid));
    size_t pos = n > 0 ? std::min(static_cast<size_t>(n), cap - 1) : 0;
    auto put = [&](const char* d, size_t len) {
        size_t room = cap - 1 - pos;  // keep one byte for '\n'
        size_t c = std::min(len, room);
        std::memcpy(dst + pos, d, c);
        pos += c;
        return c == len;
    };
    const char* lvl = level_name(l);
    put(thread_name.data(), thread_name.size());
    put(" ", 1);
    put(lvl, std::strlen(lvl));
    put(" ", 1);
    bool whole = put(msg.data(), msg.size());
    if (!whole && pos >= 3) std::memcpy(dst + pos - 3, "...", 3);
    if (whole && pos > 0 && dst[pos - 1] == '\n') return pos;  // the message brought its own newline
    dst[pos++] = '\n';
    return pos;
}

std::string sanitise_thread_name(std::string_view name) {
    std::string out(name);
    for (char& c : out) {
        if (is_space_or_control(c)) c = '_';
    }
    return out;
}

std::string process_log_token(std::string_view token) {
    size_t sl = token.find_last_of("/\\");
    if (sl != std::string_view::npos) token = token.substr(sl + 1);
    std::string out;
    for (char c : token) {
        bool ok = std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '_' || c == '-';
        out += ok ? c : '_';
        if (out.size() >= 64) break;
    }
    if (out.empty() || out.find_first_not_of('.') == std::string::npos) return {};  // "", ".", ".."
    return out;
}

std::string timestamp_dir_name(int64_t unix_seconds) {
    time_t t = static_cast<time_t>(unix_seconds);
    tm tmv{};
    localtime_r(&t, &tmv);
    char buf[32];
    std::strftime(buf, sizeof buf, "%Y%m%d-%H%M%S", &tmv);
    return buf;
}

std::string exe_basename(std::string_view p) {
    size_t s = p.find_last_of("/\\");
    std::string b(s == std::string_view::npos ? p : p.substr(s + 1));
    return b.empty() ? "unknown" : b;
}

std::string resolve_path(const Options& o, std::string_view home, std::string_view exe_base, int pid,
                         int64_t unix_seconds) {
    if (!o.path.empty()) return o.path;
    std::string dir = o.dir;
    if (dir.empty()) {
        if (home.empty()) return {};
        dir = std::string(home) + "/wdb-logs/" + timestamp_dir_name(unix_seconds);
    }
    while (dir.size() > 1 && dir.back() == '/') dir.pop_back();
    return dir + "/layer-" + std::string(exe_base) + "-" + std::to_string(pid) + ".log";
}

bool init(const Options& o) {
    State& s = st();
    bool ok = true;
    std::string attempted;
    bool writer_failed = false;
    {
        std::lock_guard<std::mutex> lock(s.mu);
        if (s.initialised) return !s.use_stderr || s.sink != nullptr;
        s.initialised = true;
        Level lv = Level::Info;
        if (!o.level.empty()) parse_level(o.level, &lv);
        g_level.store(static_cast<int>(lv));

        const char* home = std::getenv("HOME");
        // Under Proton /proc/self/exe is wine64-preloader: name the log after the WDB_PROCESS match when there is one.
        std::string exe = process_log_token(o.process_token);
        if (exe.empty()) exe = exe_basename(read_link("/proc/self/exe"));
        std::string path = resolve_path(o, home ? home : "", exe, static_cast<int>(getpid()),
                                        static_cast<int64_t>(time(nullptr)));
        attempted = path;
        if (!path.empty()) {
            std::string dir = dir_of(path);
            // "e" (O_CLOEXEC): an exec'd image does not inherit this log, so a program that re-execs itself is seen
            // by meat3's scanner to drop the old log and open its own (wdb/docs/MEAT3.md section 4)
            if (dir.empty() || mkdir_p(dir)) s.fp = std::fopen(path.c_str(), "ae");
        }
        if (s.fp) {
            s.path = path;
        } else {
            s.use_stderr = true;
            ok = false;
        }
        if (!s.atexit_installed) {
            s.atexit_installed = true;
            std::atexit(atexit_flush);
        }
        // Start the writer; without it (thread creation failed) write() stays synchronous.
        s.wfp = s.fp ? s.fp : stderr;
        s.wfile = s.fp != nullptr;
        s.max_bytes = o.max_bytes;
        s.written.store(0, std::memory_order_relaxed);
        s.truncated.store(false, std::memory_order_relaxed);
        s.dropped_unreported.store(0, std::memory_order_relaxed);
        if (start_writer(s, o.ring_bytes)) s.mode.store(kRing, std::memory_order_release);
        else writer_failed = true;
    }

    if (!ok) {
        write(Level::Warn, "could not open log file (path='%s'); logging to stderr",
              attempted.empty() ? "(none: no WDB_LOG, WDB_LOG_DIR or HOME)" : attempted.c_str());
    }
    if (writer_failed) write(Level::Warn, "log writer thread unavailable; logging synchronously");
    // Header: anchors the monotonic clock to wall time and records the process context.
    timespec rt{};
    clock_gettime(CLOCK_REALTIME, &rt);
    tm tmv{};
    time_t sec = rt.tv_sec;
    gmtime_r(&sec, &tmv);
    char iso[40];
    std::strftime(iso, sizeof iso, "%Y-%m-%dT%H:%M:%S", &tmv);
    write(Level::Info, "header: realtime=%s.%09ldZ monotonic_ns=%llu", iso, rt.tv_nsec,
          static_cast<unsigned long long>(mono_ns()));
    write(Level::Info, "header: pid=%d exe=%s", static_cast<int>(getpid()), read_link("/proc/self/exe").c_str());
    write(Level::Info, "header: cmdline=%s", cmdline_string().c_str());
    for (char** e = environ; e && *e; ++e) {
        if (env_relevant(*e)) write(Level::Info, "header: env %s", *e);
    }
    return ok;
}

void shutdown() { shutdown_impl(false, 2000); }

void exit_flush() { shutdown_impl(true, 200); }

bool initialised() {
    State& s = st();
    std::lock_guard<std::mutex> lock(s.mu);
    return s.initialised;
}

const std::string& file_path() { return st().path; }

void set_level(Level l) { g_level.store(static_cast<int>(l)); }
Level level() { return static_cast<Level>(g_level.load()); }
bool enabled(Level l) { return static_cast<int>(l) <= g_level.load(); }

void flush() {
    State& s = st();
    if (s.mode.load(std::memory_order_acquire) == kRing) {
        MpscRing* r = s.ring.load(std::memory_order_acquire);
        const uint64_t target = r->reserved();
        s.wcv.notify_all();
        std::unique_lock<std::mutex> lock(s.wmu);
        s.wcv.wait_for(lock, std::chrono::milliseconds(1000), [&] {
            return r->consumed() >= target || !s.writer_alive.load(std::memory_order_acquire);
        });
        return;
    }
    std::lock_guard<std::mutex> lock(s.mu);
    if (s.fp) std::fflush(s.fp);
}

uint64_t dropped_lines() { return st().dropped_total.load(std::memory_order_relaxed); }
uint64_t written_bytes() { return st().written.load(std::memory_order_relaxed); }
bool truncated() { return st().truncated.load(std::memory_order_relaxed); }

void set_sink(Sink sink) {
    State& s = st();
    std::lock_guard<std::mutex> lock(s.mu);
    s.sink = std::move(sink);
    s.sink_set.store(static_cast<bool>(s.sink), std::memory_order_release);
}

// Lines that keep being written after the size cap: the periodic statistics and the few mirror lines that must survive
// a long run (a stats line, the D1 degrade / lost event, the leak report, a verify mismatch), and the HUD's periodic lines
// (at most 1 Hz per card / device, like STATS), AFR_STATS, AFR_PACE, AFR_LAT, AFR_GATE and AFR_RESULTS (next to MIRROR_STATS), AFR_RESULTS_INIT and AFR_BOTH_REASON (one per device / reason), AFR_OFF, AFR_PRESENT_THREAD and AFR_PACE_INIT (a few per device), the transport's AFR_XFER / AFR_XFER_FALLBACK (once per device / demotion), and the chaos-mode report (WDB_TEST_CHAOS: MIRROR_CHAOS and the CHAOS_DIFF lines,
// emitted once per process at start-up: at most about 2000 lines, see docs/MIRROR_LOG_FORMAT.md). Prefix checks only, each with its
// delimiter; the first byte rules out nearly all.
static bool cap_exempt(const char* m, size_t n) {
    auto starts = [&](const char* p, size_t len) { return n >= len && std::memcmp(m, p, len) == 0; };
    if (n < 6) return false;
    if (m[0] == 'S') return starts("STATS ", 6);
    if (m[0] == 'V') return starts("VERIFY_MISMATCH ", 16);
    if (m[0] == 'C') return starts("CHAOS_DIFF ", 11) || starts("CHAOS_DIFF_SUMMARY ", 19) || starts("CHAOS_DIFF_SKIPPED ", 19);  // once per process, bounded (C1)
    if (m[0] == 'H') return starts("HUD_STATS ", 10) || starts("HUD_LAYER ", 10);
    if (m[0] == 'A')
        return starts("AFR_STATS ", 10) || starts("AFR_OFF ", 8) || starts("AFR_PRESENT_THREAD ", 19) || starts("AFR_XFER ", 9) ||
               starts("AFR_XFER_FALLBACK ", 18) || starts("AFR_PACE ", 9) || starts("AFR_PACE_INIT ", 14) || starts("AFR_LAT ", 8) || starts("AFR_GATE ", 9) || starts("AFR_DEP_INIT ", 13) ||
               starts("AFR_DEP_TOTAL ", 14) || starts("AFR_DEP_TOP ", 12) || starts("AFR_DEP_FEND ", 13) ||
               starts("AFR_RESULTS ", 12) || starts("AFR_RESULTS_INIT ", 17) || starts("AFR_BOTH_REASON ", 16) || starts("AFR_BUFW ", 9);
    if (m[0] != 'M') return false;
    return starts("MIRROR_STATS ", 13) || starts("MIRROR_DROPS ", 13) || starts("MIRROR_B_DEGRADED ", 18) || starts("MIRROR_B_LOST ", 14) || starts("MIRROR_LEAK ", 12) || starts("MIRROR_CHAOS ", 13) ||
           starts("MIRROR_CHAOS_MAP ", 17) || starts("MIRROR_CHAOS_INTERSECT ", 23) || starts("MIRROR_CHAOS_BUDGET ", 20);  // chaos exec: bounded
}

void vwrite(Level l, const char* fmt, va_list ap) {
    if (!enabled(l)) return;
    // Formatted into a thread-local fixed buffer: no allocation, no lock.
    thread_local char line[kLineMax];
    const ThreadInfo& ti = thread_info();
    const uint64_t ts = mono_ns();
    const char* lvl = level_name(l);
    int p = std::snprintf(line, kLineMax - 1, "%llu T%llu/%s %s ", static_cast<unsigned long long>(ts),
                          static_cast<unsigned long long>(ti.tid), ti.name, lvl);
    size_t pos = p > 0 ? std::min(static_cast<size_t>(p), kLineMax - 2) : 0;
    const size_t room = kLineMax - 1 - pos;  // message bytes, excluding the '\n' slot
    int n = std::vsnprintf(line + pos, room, fmt, ap);
    size_t msg_len;
    if (n < 0) {
        msg_len = std::min<size_t>(14, room - 1);
        std::memcpy(line + pos, "(format error)", msg_len);
    } else if (static_cast<size_t>(n) < room) {
        msg_len = static_cast<size_t>(n);
    } else {
        msg_len = room - 1;  // cut: vsnprintf kept room-1 characters
        if (msg_len >= 3) std::memcpy(line + pos + msg_len - 3, "...", 3);
    }
    const bool stats = cap_exempt(line + pos, msg_len);
    size_t len = pos + msg_len;
    if (msg_len == 0 || line[len - 1] != '\n') line[len++] = '\n';

    State& s = st();
    if (s.sink_set.load(std::memory_order_acquire) || s.mode.load(std::memory_order_acquire) == kLegacy) {
        std::lock_guard<std::mutex> lock(s.mu);
        emit_locked(s, line, len, l <= Level::Warn);
        return;
    }
    MpscRing* r = s.ring.load(std::memory_order_acquire);
    if (s.mode.load(std::memory_order_relaxed) != kRing || !r || !r->push(line, len, stats ? kTagStats : kTagNone)) {
        s.dropped_total.fetch_add(1, std::memory_order_relaxed);
        s.dropped_unreported.fetch_add(1, std::memory_order_relaxed);
    }
}

void write(Level l, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vwrite(l, fmt, ap);
    va_end(ap);
}

}  // namespace wdb::log
