#include "report.h"

#include <sys/stat.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>

#include "logic.h"

namespace wdbt {

uint64_t now_ns() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

Reporter& Reporter::get() {
    static Reporter r;
    return r;
}

bool Reporter::open(const std::string& tool, const std::string& dir) {
    std::lock_guard<std::mutex> lk(mu_);
    std::string d = dir.empty() ? "./" : dir;
    ::mkdir(d.c_str(), 0755);  // best effort; an existing directory is fine
    char ts[32];
    const std::time_t t = std::time(nullptr);
    std::tm tmv{};
    localtime_r(&t, &tmv);
    std::strftime(ts, sizeof ts, "%Y%m%d-%H%M%S", &tmv);
    if (d.back() != '/') d += '/';
    path_ = d + tool + "-" + ts + ".log";
    file_ = std::fopen(path_.c_str(), "w");
    if (!file_) {
        std::fprintf(stderr, "warning: cannot open %s; writing to stdout only\n", path_.c_str());
        path_.clear();
    }
    return file_ != nullptr;
}

void Reporter::emit(const std::string& s) {
    std::lock_guard<std::mutex> lk(mu_);
    std::fwrite(s.data(), 1, s.size(), stdout);
    std::fputc('\n', stdout);
    std::fflush(stdout);
    if (file_) {
        std::fwrite(s.data(), 1, s.size(), file_);
        std::fputc('\n', file_);
        std::fflush(file_);
    }
}

void Reporter::line(const char* fmt, ...) {
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    emit(buf);
}

void Reporter::kv_s(const std::string& key, const std::string& value) { emit(key + "=" + value); }
void Reporter::kv_u(const std::string& key, uint64_t value) { emit(key + "=" + std::to_string(value)); }
void Reporter::kv_b(const std::string& key, bool value) { emit(key + "=" + (value ? "1" : "0")); }
void Reporter::kv_d(const std::string& key, double value, int precision) {
    char buf[64];
    std::snprintf(buf, sizeof buf, "%.*f", precision, value);
    emit(key + "=" + buf);
}

void Reporter::close() {
    std::lock_guard<std::mutex> lk(mu_);
    if (file_) std::fclose(file_);
    file_ = nullptr;
}

bool Args::parse(int argc, char** argv, const std::vector<OptSpec>& specs, std::string* err) {
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a.size() < 3 || a.compare(0, 2, "--") != 0) {
            *err = "unexpected argument '" + a + "'";
            return false;
        }
        std::string name = a.substr(2), val;
        bool has_val = false;
        const size_t eq = name.find('=');
        if (eq != std::string::npos) {
            val = name.substr(eq + 1);
            name.resize(eq);
            has_val = true;
        }
        const OptSpec* spec = nullptr;
        for (const OptSpec& s : specs)
            if (name == s.name) spec = &s;
        if (!spec) {
            *err = "unknown option '--" + name + "'";
            return false;
        }
        if (spec->takes_value) {
            if (!has_val) {
                if (i + 1 >= argc) {
                    *err = "option '--" + name + "' needs a value";
                    return false;
                }
                val = argv[++i];
            }
        } else if (has_val) {
            *err = "option '--" + name + "' takes no value";
            return false;
        }
        vals_[name] = val;
    }
    return true;
}

std::string Args::str(const std::string& name, const std::string& def) const {
    auto it = vals_.find(name);
    return it == vals_.end() ? def : it->second;
}

uint64_t Args::u64(const std::string& name, uint64_t def) {
    auto it = vals_.find(name);
    if (it == vals_.end()) return def;
    if (auto v = parse_u64(it->second)) return *v;
    bad_ = "bad value '" + it->second + "' for --" + name;
    return def;
}

double Args::f64(const std::string& name, double def) {
    auto it = vals_.find(name);
    if (it == vals_.end()) return def;
    char* end = nullptr;
    const double v = std::strtod(it->second.c_str(), &end);
    if (end == it->second.c_str() || *end) {
        bad_ = "bad value '" + it->second + "' for --" + name;
        return def;
    }
    return v;
}

std::string Args::help_text(const char* tool, const char* summary, const std::vector<OptSpec>& specs) {
    std::string s = std::string("usage: ") + tool + " [options]\n" + summary + "\n\noptions:\n";
    for (const OptSpec& o : specs) {
        std::string l = std::string("  --") + o.name + (o.takes_value ? " <v>" : "");
        while (l.size() < 26) l += ' ';
        s += l + o.help + "\n";
    }
    return s;
}

const std::vector<OptSpec>& common_opts() {
    static const std::vector<OptSpec> o = {
        {"gpu-a", true, "PCI BDF of GPU A (default: $WDB_GPU_A, else the boot_vga GPU)"},
        {"gpu-b", true, "PCI BDF of GPU B (default: $WDB_GPU_B, else the other AMD GPU)"},
        {"same-device", false, "A and B are two VkDevices on one physical device (smoke test, e.g. lavapipe)"},
        {"device-index", true, "physical device index to use when PCI matching is impossible (default 0)"},
        {"out", true, "output directory (default: $WDB_LOG_DIR or ./)"},
        {"timeout", true, "global watchdog limit in seconds"},
        {"op-timeout", true, "per fence/semaphore wait limit in seconds (default 20)"},
        {"allow-layers", false, "do not disable implicit Vulkan layers (default: they are disabled)"},
        {"help", false, "show this help"},
    };
    return o;
}

Watchdog::Watchdog(unsigned seconds, std::string verdict_key) : key_(std::move(verdict_key)), seconds_(seconds) {
    th_ = std::thread([this] {
        std::unique_lock<std::mutex> lk(mu_);
        if (cv_.wait_for(lk, std::chrono::seconds(seconds_), [this] { return done_; })) return;
        const std::string st = stage_;
        lk.unlock();
        Reporter& r = Reporter::get();
        r.line("FAIL watchdog: global limit of %u s exceeded during stage '%s'; aborting", seconds_, st.c_str());
        r.kv_s(key_, "fail");
        r.kv_s(key_ + "_REASON", "watchdog timeout in stage " + st);
        r.close();
        _exit(124);
    });
}

Watchdog::~Watchdog() {
    {
        std::lock_guard<std::mutex> lk(mu_);
        done_ = true;
    }
    cv_.notify_all();
    th_.join();
}

void Watchdog::stage(const std::string& s) {
    std::lock_guard<std::mutex> lk(mu_);
    stage_ = s;
}

}  // namespace wdbt
