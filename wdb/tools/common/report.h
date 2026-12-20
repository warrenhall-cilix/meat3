// Output, argument parsing, timing and watchdog helpers for the WDB probe tools.
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdarg>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#if defined(__GNUC__)
#define WDBT_PRINTF(fmt, args) __attribute__((format(printf, fmt, args)))
#else
#define WDBT_PRINTF(fmt, args)
#endif

namespace wdbt {

uint64_t now_ns();  // CPU monotonic clock
inline double ns_to_ms(uint64_t ns) { return static_cast<double>(ns) / 1e6; }

// Human lines and key=value lines, mirrored to stdout and to <out>/<tool>-<timestamp>.log; flushed per
// line so a hang or watchdog abort never loses earlier output. Thread-safe.
class Reporter {
public:
    static Reporter& get();
    // `dir` is created (one level) if missing. Returns false if the file could not be opened (stdout only).
    bool open(const std::string& tool, const std::string& dir);
    void line(const char* fmt, ...) WDBT_PRINTF(2, 3);
    void kv_s(const std::string& key, const std::string& value);
    void kv_u(const std::string& key, uint64_t value);
    void kv_d(const std::string& key, double value, int precision = 3);
    void kv_b(const std::string& key, bool value);
    const std::string& path() const { return path_; }
    void close();

private:
    void emit(const std::string& s);
    std::mutex mu_;
    FILE* file_ = nullptr;
    std::string path_;
};

struct OptSpec {
    const char* name;  // without the leading "--"
    bool takes_value;
    const char* help;
};

// "--name value", "--name=value" and bare flags. Unknown options and bad values are errors.
class Args {
public:
    bool parse(int argc, char** argv, const std::vector<OptSpec>& specs, std::string* err);
    bool has(const std::string& name) const { return vals_.count(name) != 0; }
    std::string str(const std::string& name, const std::string& def = "") const;
    uint64_t u64(const std::string& name, uint64_t def);  // K/M/G suffixes; bad value recorded in error()
    double f64(const std::string& name, double def);
    const std::string& error() const { return bad_; }
    static std::string help_text(const char* tool, const char* summary, const std::vector<OptSpec>& specs);

private:
    std::map<std::string, std::string> vals_;
    std::string bad_;
};

// Options every tool accepts.
const std::vector<OptSpec>& common_opts();

// Aborts the process if not destroyed within `seconds`: prints "FAIL watchdog ..." plus
// "<verdict_key>=fail reason=watchdog" and _exit(124).
class Watchdog {
public:
    Watchdog(unsigned seconds, std::string verdict_key);
    ~Watchdog();
    Watchdog(const Watchdog&) = delete;
    Watchdog& operator=(const Watchdog&) = delete;
    void stage(const std::string& s);  // shown in the abort message

private:
    std::mutex mu_;
    std::condition_variable cv_;
    bool done_ = false;
    std::string stage_ = "start";
    std::string key_;
    unsigned seconds_;
    std::thread th_;
};

}  // namespace wdbt
