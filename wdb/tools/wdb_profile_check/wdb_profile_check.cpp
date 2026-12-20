// wdb_profile_check: the layer's profile parser (src/layer/mirror/afr_dep_profile.h) on the command line, for the
// parser agreement test (tests/tools/test_afr_profile.py) and for checking a profile on a machine without Python.
//   wdb_profile_check <profile|->          canonical dump (the same text as `afr_profile.py dump`)
//   wdb_profile_check --glob <pat> <str>   prints 1 or 0
// Exit status: 0 parsed without errors, 1 errors (lines skipped), 2 fatal (the profile would be ignored), 3 usage / IO.
#include <cstdio>
#include <iostream>
#include <iterator>
#include <fstream>
#include <sstream>
#include <string>

#include "layer/mirror/afr_dep_profile.h"

namespace dep = wdb::mirror::afr::dep;

int main(int argc, char** argv) {
    if (argc == 4 && std::string(argv[1]) == "--glob") {
        std::printf("%d\n", dep::glob_match(argv[2], argv[3]) ? 1 : 0);
        return 0;
    }
    if (argc != 2) {
        std::fprintf(stderr, "usage: wdb_profile_check <profile|->  |  --glob <pattern> <string>\n");
        return 3;
    }
    std::string text;
    if (std::string(argv[1]) == "-") {
        text.assign(std::istreambuf_iterator<char>(std::cin), std::istreambuf_iterator<char>());
    } else {
        std::ifstream f(argv[1], std::ios::binary);
        if (!f) {
            std::fprintf(stderr, "wdb_profile_check: cannot read %s\n", argv[1]);
            return 3;
        }
        std::ostringstream ss;
        ss << f.rdbuf();
        text = ss.str();
    }
    const dep::Profile p = dep::parse_profile(text);
    std::fputs(dep::dump_profile(p).c_str(), stdout);
    return p.fatal ? 2 : p.errors.empty() ? 0 : 1;
}
