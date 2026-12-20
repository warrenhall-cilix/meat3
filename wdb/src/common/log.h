// WDB logging: one log file per process, thread-safe, printf-style.
//
// Line format: "<monotonic ns> T<tid>/<thread name> <LEVEL> <message>".
// Nothing here throws or installs signal handlers; if the log file cannot be opened the logger
// falls back to stderr.
//
// Cost model (the layer runs inside a game at 100+ fps): write() formats into a thread-local fixed
// buffer and pushes the line into a bounded lock-free MPSC ring; one background thread ("wdb-log")
// does all fwrite/fflush. Game threads never do I/O, never take a contended lock and never allocate.
// A full ring drops the line and counts it; the writer reports drops as "LOG_DROPPED n=<count>"
// about once a second. The file is capped (Options::max_bytes): at the cap the writer emits one
// "LOG_TRUNCATED" line and then writes only STATS-type lines (cap_exempt in log.cpp: STATS, MIRROR_STATS,
// HUD_STATS, HUD_LAYER, CHAOS_DIFF*, ...). An atexit handler drains the ring with a
// bounded wait (<= 200 ms) and never joins the thread. Before init(), after shutdown() and when the
// thread cannot be created, write() falls back to a synchronous locked write.
#pragma once

#include <cstdarg>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>

#if defined(__GNUC__)
#define WDB_PRINTF(fmt, args) __attribute__((format(printf, fmt, args)))
#else
#define WDB_PRINTF(fmt, args)
#endif

namespace wdb::log {

enum class Level : int { Error = 0, Warn = 1, Info = 2, Debug = 3, Trace = 4 };

const char* level_name(Level l);                              // "ERROR", "WARN", ...
bool parse_level(std::string_view s, Level* out);             // case-insensitive; false if unknown

constexpr uint64_t kDefaultMaxMb = 1024;  // WDB_LOG_MAX_MB default

struct Options {
    std::string path;       // WDB_LOG: full file path; wins over dir
    std::string dir;        // WDB_LOG_DIR: run directory
    std::string level;      // WDB_LOG_LEVEL; empty or invalid = info
    // WDB_PROCESS token that matched this process ("" = none). When set, the log is named after it
    // (see process_log_token) instead of /proc/self/exe, which under Proton is wine64-preloader.
    std::string process_token;
    uint64_t max_bytes = kDefaultMaxMb * 1024 * 1024;  // WDB_LOG_MAX_MB; 0 = unlimited. Files only.
    size_t ring_bytes = 4u << 20;                      // ring capacity (rounded up to a power of two)
};

// Pure helpers (unit-tested).
std::string format_line(Level l, uint64_t mono_ns, uint64_t tid, std::string_view thread_name,
                        std::string_view msg);
// Same line into a caller buffer of `cap` bytes (cap >= 64): always ends with '\n'; a message that
// does not fit is cut and ends in "...". Returns the length; no allocation.
size_t format_line_to(char* dst, size_t cap, Level l, uint64_t mono_ns, uint64_t tid, std::string_view thread_name,
                      std::string_view msg);
// Whitespace and control characters become '_' so a thread name stays one token of the line grammar.
std::string sanitise_thread_name(std::string_view name);
// File-name token for a WDB_PROCESS match: basename of the matched token, anything outside
// [A-Za-z0-9._-] replaced by '_', at most 64 chars; "" if nothing usable is left.
std::string process_log_token(std::string_view matched_token);
std::string timestamp_dir_name(int64_t unix_seconds);        // YYYYmmdd-HHMMSS (local time)
std::string exe_basename(std::string_view exe_path);
// Resolves the log file path. `home` may be empty (then, without path/dir, returns "" = stderr).
std::string resolve_path(const Options& o, std::string_view home, std::string_view exe_base, int pid,
                         int64_t unix_seconds);

// Opens the log, writes the header and installs an atexit flush. Idempotent.
// Returns false if it fell back to stderr (logging still works).
bool init(const Options& o);
void shutdown();                  // drain the ring, stop the writer (<= 2 s), close; used by tests
void exit_flush();                // what the atexit handler runs: bounded (<= 200 ms), never joins
bool initialised();
const std::string& file_path();   // "" when logging to stderr or a test sink
void set_level(Level l);
Level level();
bool enabled(Level l);
void flush();                     // wait (bounded) until every line pushed so far is written and flushed

// Counters (tests and diagnostics).
uint64_t dropped_lines();         // lines dropped because the ring was full or closed, since process start
uint64_t written_bytes();         // bytes the writer has written to the current file
bool truncated();                 // the size cap was reached

// Test hook: when set, formatted lines (including the newline) go to the sink instead of a file.
using Sink = std::function<void(const std::string&)>;
void set_sink(Sink s);

void write(Level l, const char* fmt, ...) WDB_PRINTF(2, 3);
void vwrite(Level l, const char* fmt, va_list ap);

}  // namespace wdb::log

#define WDB_LOG_ERROR(...) ::wdb::log::write(::wdb::log::Level::Error, __VA_ARGS__)
#define WDB_LOG_WARN(...) ::wdb::log::write(::wdb::log::Level::Warn, __VA_ARGS__)
#define WDB_LOG_INFO(...) ::wdb::log::write(::wdb::log::Level::Info, __VA_ARGS__)
#define WDB_LOG_DEBUG(...)                                                       \
    do {                                                                         \
        if (::wdb::log::enabled(::wdb::log::Level::Debug))                       \
            ::wdb::log::write(::wdb::log::Level::Debug, __VA_ARGS__);            \
    } while (0)
#define WDB_LOG_TRACE(...)                                                       \
    do {                                                                         \
        if (::wdb::log::enabled(::wdb::log::Level::Trace))                       \
            ::wdb::log::write(::wdb::log::Level::Trace, __VA_ARGS__);            \
    } while (0)
