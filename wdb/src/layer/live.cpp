// WDB_LIVE watcher (live.h). Its own small thread rather than the HUD sampler: the sampler exists only with the HUD on
// (invariant H1: HUD off = nothing of the HUD runs), its period is the HUD's (WDB_HUD_PERIOD_MS, up to 5 s) and it runs
// SCHED_BATCH at nice 19, while the switch must act within about a second whatever the HUD does. This thread does one
// stat() every 250 ms and touches no Vulkan object: the action itself happens on the application's own present
// (mirror/sync.cpp live_apply), where the layer's locking rules already hold.
#include "layer/live.h"

#include <dlfcn.h>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstring>
#include <ctime>
#include <string>
#include <vector>

#include "common/config.h"
#include "common/log.h"
#include "common/sigblock.h"
#include "layer/guard.h"

extern char** environ;

namespace wdb::live {
namespace {

std::atomic<uint8_t> g_state{static_cast<uint8_t>(Live::On)};
std::atomic<uint64_t> g_off_mtime{0};

constexpr long kPollNs = 250 * 1000000L;

struct Watch {
    std::string path;
    ConfigProcess proc;
    std::vector<std::string> env;  // environment snapshot (environ is not read from the thread)
    struct timespec mtime{}, ctime{};
    off_t size = -1;
    bool have = false;
    std::string refused;  // why the last re-read was refused ("" = it was not): the WARN is not repeated
    bool restart_told = false;
};

uint64_t ts_ns(const struct timespec& t) { return static_cast<uint64_t>(t.tv_sec) * 1000000000ull + static_cast<uint64_t>(t.tv_nsec); }

uint64_t realtime_ns() {
    timespec t{};
    clock_gettime(CLOCK_REALTIME, &t);
    return ts_ns(t);
}

// True when the file changed since the last look (mtime, ctime or size); the first look is the baseline.
bool changed(Watch& w) {
    struct stat sb{};
    if (::stat(w.path.c_str(), &sb) != 0) return false;
#if defined(__APPLE__)
    const timespec m = sb.st_mtimespec, c = sb.st_ctimespec;
#else
    const timespec m = sb.st_mtim, c = sb.st_ctim;
#endif
    const bool same = w.have && m.tv_sec == w.mtime.tv_sec && m.tv_nsec == w.mtime.tv_nsec && c.tv_sec == w.ctime.tv_sec &&
                      c.tv_nsec == w.ctime.tv_nsec && sb.st_size == w.size;
    w.mtime = m;
    w.ctime = c;
    w.size = sb.st_size;
    const bool first = !w.have;
    w.have = true;
    return !same && !first;
}

void check(Watch& w) {
    if (!changed(w)) return;
    std::string text, why;
    if (!read_config_file(w.path, w.proc, &text, &why)) {
        if (why != w.refused) WDB_LOG_WARN("LIVE_CONFIG reload: WDB_CONFIG file '%s' %s; keeping live=%s", w.path.c_str(), why.c_str(), to_string(state()));
        w.refused = why;
        return;
    }
    w.refused.clear();
    const Config c = Config::build(w.env, text);
    const std::string raw = c.get_string("WDB_LIVE");
    const std::optional<bool> want = parse_live(raw);
    if (!want) WDB_LOG_WARN("LIVE_CONFIG reload: WDB_LIVE='%s' is not on|off; keeping live=%s", raw.c_str(), to_string(state()));
    const Live cur = state();
    const LiveStep s = next_live(cur, want, w.restart_told);
    if (s.next == cur) return;
    const uint64_t age = age_ms(ts_ns(w.mtime), realtime_ns());
    if (s.next == Live::Off && cur == Live::On) g_off_mtime.store(ts_ns(w.mtime), std::memory_order_relaxed);
    g_state.store(static_cast<uint8_t>(s.next), std::memory_order_release);
    if (s.log_off) WDB_LOG_INFO("LIVE_OFF requested source=reload file_age_ms=%llu (each device drops to A at its next present)", static_cast<unsigned long long>(age));
    if (s.log_restart) {
        w.restart_told = true;
        WDB_LOG_INFO("LIVE_ON_RESTART_NEEDED source=reload file_age_ms=%llu (a running game stays on device A: restart the game to use both)",
                     static_cast<unsigned long long>(age));
    }
}

void* watch_main(void* arg) {
#if defined(__linux__)
    pthread_setname_np(pthread_self(), "wdb-live");
#elif defined(__APPLE__)
    pthread_setname_np("wdb-live");
#endif
    Watch* w = static_cast<Watch*>(arg);  // leaked with the thread: the process may exit at any point
    changed(*w);                          // baseline: init has just read the file
    for (;;) {
        timespec ts{0, kPollNs};
        while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
        }
        try {
            check(*w);
        } catch (...) {
            log_caught("live watcher", "exception in a watcher cycle");
        }
    }
    return nullptr;
}

// The loader may dlclose the layer when the last instance goes; the detached thread must never run unmapped code.
bool pin_library() {
    Dl_info info{};
    if (dladdr(reinterpret_cast<void*>(&pin_library), &info) == 0 || !info.dli_fname) return false;
    return dlopen(info.dli_fname, RTLD_NOW | RTLD_NOLOAD | RTLD_NODELETE) != nullptr;
}

}  // namespace

Live state() { return static_cast<Live>(g_state.load(std::memory_order_acquire)); }

uint64_t off_mtime_ns() { return g_off_mtime.load(std::memory_order_relaxed); }

void init(const Config& cfg) {
    const std::string raw = cfg.get_string("WDB_LIVE");
    std::optional<bool> on = parse_live(raw);
    if (!on) {
        WDB_LOG_WARN("config: WDB_LIVE='%s' is not on|off; using on", raw.c_str());
        on = true;
    }
    if (!*on) g_state.store(static_cast<uint8_t>(Live::Off), std::memory_order_release);
    std::string path;
    if (cfg.source("WDB_CONFIG") == Source::Env) path = trim(cfg.get_string("WDB_CONFIG"));
    const char* watcher = "none";
    if (!path.empty()) {
        if (!pin_library()) {
            watcher = "pin_failed";
        } else {
            Watch* w = new Watch;
            w->path = path;
            w->proc = config_process();
            for (char** e = environ; e && *e; ++e) w->env.emplace_back(*e);
            pthread_attr_t attr;
            pthread_attr_init(&attr);
            pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
            pthread_attr_setstacksize(&attr, 128 * 1024);
            pthread_t tid;
            int rc;
            {
                BlockAllSignals block;  // process-directed signals go to the application's threads
                rc = pthread_create(&tid, &attr, watch_main, w);
            }
            pthread_attr_destroy(&attr);
            if (rc == 0) watcher = "on";
            else {
                delete w;
                watcher = "start_failed";
            }
        }
    }
    WDB_LOG_INFO("LIVE_INIT live=%s source=%s watcher=%s period_ms=250 file=%s", to_string(state()),
                 cfg.source("WDB_LIVE") == Source::Env ? "env" : cfg.source("WDB_LIVE") == Source::File ? "file" : "default", watcher,
                 path.empty() ? "-" : path.c_str());
}

}  // namespace wdb::live
