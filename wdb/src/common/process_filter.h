// Process filter: decides whether the layer is active in this process, based on
// WDB_PROCESS (comma list of case-insensitive names such as Darktide.exe).
#pragma once

#include <string>
#include <vector>

namespace wdb {

// Last path component after treating both '/' and '\' as separators.
std::string path_basename(const std::string& path);

struct FilterDecision {
    bool active = true;
    std::string matched;  // the token that matched, empty if none/match-all
};

// `names` empty = match all. Compares each name case-insensitively against the basename of
// `exe_path` and of every argv token (Wine shows Windows paths like Z:\...\Darktide.exe).
FilterDecision evaluate_filter(const std::vector<std::string>& names, const std::string& exe_path,
                               const std::vector<std::string>& argv);

// /proc/self/exe target and /proc/self/cmdline tokens ("" / empty off Linux or on error).
std::string read_self_exe();
std::vector<std::string> read_self_argv();

// Convenience: evaluate against this process.
FilterDecision evaluate_filter_self(const std::vector<std::string>& names);

}  // namespace wdb
