// libFuzzer harness: the configuration parser (src/common/config.cpp). The input is split at the first 0xFF byte:
// before it the WDB_CONFIG file text, after it environment entries separated by '\n' (as environ would hold them), up to
// an optional second 0xFF; after that the process identity for the file's "[process ...]" blocks: the executable path,
// then argv tokens, separated by '\n'. Every getter is then called for every known knob and for a few names that are not knobs; and the file, filtered as one
// accepted via an unmapped owner, must set nothing but the knobs meat3 writes.
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <vector>

#include "common/config.h"

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    const std::string in(reinterpret_cast<const char*>(data), size);
    const size_t sep = in.find('\xff');
    const std::string file = in.substr(0, sep);
    std::vector<std::string> env;
    wdb::ProcessIdentity who;
    if (sep != std::string::npos) {
        std::string rest = in.substr(sep + 1);
        const size_t sep2 = rest.find('\xff');
        if (sep2 != std::string::npos) {
            const std::string id = rest.substr(sep2 + 1);
            rest.resize(sep2);
            size_t i = 0;
            bool first = true;
            while (i <= id.size()) {
                size_t j = id.find('\n', i);
                if (j == std::string::npos) j = id.size();
                if (first) who.exe = id.substr(i, j - i);
                else who.argv.push_back(id.substr(i, j - i));
                first = false;
                i = j + 1;
            }
        }
        size_t i = 0;
        while (i <= rest.size()) {
            size_t j = rest.find('\n', i);
            if (j == std::string::npos) j = rest.size();
            env.push_back(rest.substr(i, j - i));
            i = j + 1;
        }
    }
    const wdb::Config c = wdb::Config::build(env, file, who);
    std::vector<std::string> names;
    for (const wdb::Knob& k : wdb::known_knobs()) names.emplace_back(k.name);
    names.insert(names.end(), {"", "WDB_", "WDB_NOT_A_KNOB", "X"});
    for (const std::string& n : names) {
        (void)c.is_set(n);
        (void)c.source(n);
        (void)c.get_string(n);
        (void)c.get_bool(n, true);
        (void)c.get_int(n);
        (void)c.get_list(n);
        if (auto r = c.get_range(n)) {
            if (r->first > r->last) std::abort();
        }
    }
    // A knob can come from a process block only when some block matched, and never without an identity.
    for (const std::string& n : names) {
        if (c.source(n) == wdb::Source::Process && c.matched_blocks().empty()) std::abort();
    }
    if (!wdb::Config::build(env, file).matched_blocks().empty()) std::abort();
    (void)c.effective_lines();
    (void)c.warnings();
    // A file accepted only via an unmapped owner (config.h): after keep_unmapped_knobs no other knob may be set from it.
    std::vector<std::string> ignored;
    const wdb::Config u = wdb::Config::build({}, wdb::keep_unmapped_knobs(file, &ignored), who);
    for (const std::string& n : names) {
        if (u.is_set(n) && !wdb::unmapped_file_may_set(n)) std::abort();
    }
    for (const std::string& s : env) {
        (void)wdb::trim(s);
        (void)wdb::parse_bool(s);
        for (const std::string& item : wdb::split_list(s)) {
            if (item.empty() || item != wdb::trim(item)) std::abort();  // "trimmed, no empties"
        }
    }
    return 0;
}
