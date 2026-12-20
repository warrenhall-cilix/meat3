#include "common/process_filter.h"

#include <unistd.h>

#include <cctype>
#include <cstdio>

namespace wdb {
namespace {

std::string lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

}  // namespace

std::string path_basename(const std::string& path) {
    size_t p = path.find_last_of("/\\");
    return p == std::string::npos ? path : path.substr(p + 1);
}

FilterDecision evaluate_filter(const std::vector<std::string>& names, const std::string& exe_path,
                               const std::vector<std::string>& argv) {
    FilterDecision d;
    if (names.empty()) return d;
    std::vector<std::string> wanted;
    for (const std::string& n : names) wanted.push_back(lower(path_basename(n)));

    auto check = [&](const std::string& token) {
        if (token.empty()) return false;
        std::string b = lower(path_basename(token));
        for (const std::string& w : wanted) {
            if (!w.empty() && b == w) {
                d.matched = token;
                return true;
            }
        }
        return false;
    };
    d.active = check(exe_path);
    for (size_t i = 0; !d.active && i < argv.size(); ++i) d.active = check(argv[i]);
    return d;
}

std::string read_self_exe() {
    char buf[4096];
    ssize_t n = readlink("/proc/self/exe", buf, sizeof buf - 1);
    return n > 0 ? std::string(buf, static_cast<size_t>(n)) : std::string();
}

std::vector<std::string> read_self_argv() {
    std::vector<std::string> out;
    FILE* f = std::fopen("/proc/self/cmdline", "r");
    if (!f) return out;
    std::string all;
    char buf[4096];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) all.append(buf, n);
    std::fclose(f);
    size_t i = 0;
    while (i < all.size()) {
        size_t j = all.find('\0', i);
        if (j == std::string::npos) j = all.size();
        out.push_back(all.substr(i, j - i));
        i = j + 1;
    }
    return out;
}

FilterDecision evaluate_filter_self(const std::vector<std::string>& names) {
    return evaluate_filter(names, read_self_exe(), read_self_argv());
}

}  // namespace wdb
