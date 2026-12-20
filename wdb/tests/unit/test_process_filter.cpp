#include "doctest/doctest.h"

#include "common/process_filter.h"
#include "test_util.h"

using namespace wdb;

TEST_CASE("process filter: empty list matches all") {
    CHECK(evaluate_filter({}, "/usr/bin/anything", {}).active);
}

TEST_CASE("process filter: unix exe path and case") {
    CHECK(evaluate_filter({"darktide.exe"}, "/games/Darktide.EXE", {}).active);
    CHECK(evaluate_filter({"vkcube"}, "/usr/bin/vkcube", {}).active);
    CHECK_FALSE(evaluate_filter({"vkcube"}, "/usr/bin/vkcube2", {}).active);
    CHECK_FALSE(evaluate_filter({"cube"}, "/usr/bin/vkcube", {}).active);  // basename equality, not substring
}

TEST_CASE("process filter: wine windows paths in argv") {
    std::vector<std::string> argv = {"/proc/self/exe", "Z:\\home\\u\\steam\\Darktide.exe", "-flag"};
    auto d = evaluate_filter({"Darktide.exe"}, "/usr/bin/wine64-preloader", argv);
    CHECK(d.active);
    CHECK(d.matched == argv[1]);
    CHECK(evaluate_filter({"DARKTIDE.EXE"}, "/x/wine", {"C:\\Games\\darktide.exe"}).active);
    CHECK_FALSE(evaluate_filter({"Darktide.exe"}, "/x/wine", {"C:\\Games\\other.exe"}).active);
}

TEST_CASE("process filter: list with several names") {
    CHECK(evaluate_filter({"a.exe", "b.exe"}, "/x/b.exe", {}).active);
    CHECK_FALSE(evaluate_filter({"a.exe", "b.exe"}, "/x/c.exe", {"c.exe"}).active);
}

TEST_CASE("process filter: path_basename") {
    CHECK(path_basename("Z:\\a\\b.exe") == "b.exe");
    CHECK(path_basename("/a/b") == "b");
    CHECK(path_basename("plain") == "plain");
}

TEST_CASE("process filter: reads this process" * WDB_LINUX_ONLY) {
    CHECK_FALSE(read_self_exe().empty());
    CHECK_FALSE(read_self_argv().empty());
    CHECK(evaluate_filter_self({path_basename(read_self_exe())}).active);
    CHECK_FALSE(evaluate_filter_self({"definitely-not-this-process"}).active);
}
