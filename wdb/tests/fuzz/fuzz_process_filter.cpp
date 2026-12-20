// libFuzzer harness: the process filter (src/common/process_filter.cpp). Input lines: the first is WDB_PROCESS (a comma
// list, split as the layer splits it), the second the /proc/self/exe target, the rest are argv tokens (Wine's
// Z:\...\Game.exe paths among them).
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <vector>

#include "common/config.h"
#include "common/process_filter.h"

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    const std::string in(reinterpret_cast<const char*>(data), size);
    std::vector<std::string> lines;
    size_t i = 0;
    while (i <= in.size()) {
        size_t j = in.find('\n', i);
        if (j == std::string::npos) j = in.size();
        lines.push_back(in.substr(i, j - i));
        i = j + 1;
    }
    const std::vector<std::string> names = wdb::split_list(lines[0]);
    const std::string exe = lines.size() > 1 ? lines[1] : std::string();
    const std::vector<std::string> argv(lines.size() > 2 ? lines.begin() + 2 : lines.end(), lines.end());
    const wdb::FilterDecision d = wdb::evaluate_filter(names, exe, argv);
    if (names.empty() && (!d.active || !d.matched.empty())) std::abort();  // empty list = match all
    if (d.active && !names.empty() && d.matched.empty()) std::abort();    // a match names its token
    for (const std::string& l : lines) {
        const std::string b = wdb::path_basename(l);
        if (b.find('/') != std::string::npos || b.find('\\') != std::string::npos || b.size() > l.size()) std::abort();
    }
    return 0;
}
