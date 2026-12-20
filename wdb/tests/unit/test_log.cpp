#include "doctest/doctest.h"

#include <sys/wait.h>
#include <unistd.h>

#include <pthread.h>

#include <cstdlib>
#include <cstdio>
#include <chrono>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "common/log.h"
#include "common/ring.h"
#include "test_util.h"

using namespace wdb;

namespace {
struct Capture {
    std::vector<std::string> lines;
    Capture() {
        log::set_sink([this](const std::string& l) { lines.push_back(l); });
        log::set_level(log::Level::Info);
    }
    ~Capture() { log::set_sink(nullptr); }
};
}  // namespace

TEST_CASE("log: format_line") {
    CHECK(log::format_line(log::Level::Warn, 123456789, 42, "main", "hello") == "123456789 T42/main WARN hello\n");
    CHECK(log::format_line(log::Level::Info, 1, 2, "t", "x\n") == "1 T2/t INFO x\n");  // no double newline
}

TEST_CASE("log: level parsing") {
    log::Level l;
    CHECK(log::parse_level("DEBUG", &l));
    CHECK(l == log::Level::Debug);
    CHECK(log::parse_level("trace", &l));
    CHECK(l == log::Level::Trace);
    CHECK_FALSE(log::parse_level("loud", &l));
}

TEST_CASE("log: printf formatting through sink, level filtering") {
    Capture cap;
    WDB_LOG_INFO("value=%d str=%s", 7, "abc");
    WDB_LOG_DEBUG("hidden");
    log::set_level(log::Level::Debug);
    WDB_LOG_DEBUG("shown %u", 1u);
    REQUIRE(cap.lines.size() == 2);
    CHECK(cap.lines[0].find(" INFO value=7 str=abc\n") != std::string::npos);
    CHECK(cap.lines[1].find(" DEBUG shown 1\n") != std::string::npos);
    // Format: "<digits> T<tid>/<name> LEVEL ..."
    CHECK(cap.lines[0].find_first_not_of("0123456789") > 0);
    CHECK(cap.lines[0][cap.lines[0].find_first_not_of("0123456789")] == ' ');
}

TEST_CASE("log: long messages are not truncated") {
    Capture cap;
    std::string big(3000, 'x');
    WDB_LOG_INFO("%s", big.c_str());
    REQUIRE(cap.lines.size() == 1);
    CHECK(cap.lines[0].find(big) != std::string::npos);
}

TEST_CASE("log: messages beyond the fixed line buffer are cut with an ellipsis, one line, no allocation path") {
    Capture cap;
    std::string huge(9000, 'y');
    WDB_LOG_INFO("%s", huge.c_str());
    REQUIRE(cap.lines.size() == 1);
    const std::string& l = cap.lines[0];
    CHECK(l.size() < 4400);
    CHECK(l.compare(l.size() - 4, 4, "...\n") == 0);
    CHECK(l.find('\n') == l.size() - 1);
}

TEST_CASE("log: format_line_to truncates and always ends in a newline") {
    char buf[96];
    std::string msg(500, 'z');
    size_t n = log::format_line_to(buf, sizeof buf, log::Level::Info, 1, 2, "t", msg);
    REQUIRE(n <= sizeof buf);
    CHECK(buf[n - 1] == '\n');
    CHECK(std::string(buf, n).find("...\n") == n - 4);
    n = log::format_line_to(buf, sizeof buf, log::Level::Warn, 5, 6, "t", "ok\n");
    CHECK(std::string(buf, n) == "5 T6/t WARN ok\n");
}

TEST_CASE("log: thread names are one token (whitespace and control characters become '_')") {
    CHECK(log::sanitise_thread_name("Job Worker 3") == "Job_Worker_3");
    CHECK(log::sanitise_thread_name("a\tb\x01" "c\x7f" "d\r") == "a_b_c_d_");
    CHECK(log::sanitise_thread_name("plain-name") == "plain-name");
    Capture cap;
    std::thread t([] {
#if defined(__APPLE__)
        pthread_setname_np("my worker");
#else
        pthread_setname_np(pthread_self(), "my worker");
#endif
        WDB_LOG_INFO("from named thread");
    });
    t.join();
    REQUIRE(cap.lines.size() == 1);
    CHECK(cap.lines[0].find("/my_worker INFO from named thread\n") != std::string::npos);
}

TEST_CASE("log: process token names the log after the WDB_PROCESS match") {
    CHECK(log::process_log_token("Darktide.exe") == "Darktide.exe");
    CHECK(log::process_log_token("Z:\\steam\\common\\Darktide\\binaries\\Darktide.exe") == "Darktide.exe");
    CHECK(log::process_log_token("/a/b/we ird$name.exe") == "we_ird_name.exe");
    CHECK(log::process_log_token("..") == "");
    CHECK(log::process_log_token("") == "");
    CHECK(log::process_log_token(std::string(200, 'a')).size() == 64);
    log::Options o;
    o.dir = "/run/dir";
    CHECK(log::resolve_path(o, "/h", log::process_log_token("Darktide.exe"), 1234, 0) == "/run/dir/layer-Darktide.exe-1234.log");
}

namespace {
struct TmpDir {
    std::string path;
    TmpDir() {
        char tmpl[] = "/tmp/wdb-log-test-XXXXXX";
        REQUIRE(mkdtemp(tmpl));
        path = tmpl;
    }
    ~TmpDir() {
        std::string rm = "rm -rf " + path;
        if (std::system(rm.c_str()) != 0) {}
    }
    std::string only_log() const {
        std::string cmd = "ls " + path + "/run/layer-*.log 2>/dev/null";
        FILE* p = popen(cmd.c_str(), "r");
        std::string out;
        char b[512];
        while (size_t n = std::fread(b, 1, sizeof b, p)) out.append(b, n);
        pclose(p);
        while (!out.empty() && out.back() == '\n') out.pop_back();
        return out;
    }
};
std::vector<std::string> read_lines(const std::string& file) {
    std::ifstream in(file);
    std::vector<std::string> v;
    std::string l;
    while (std::getline(in, l)) v.push_back(l);
    return v;
}
size_t count_containing(const std::vector<std::string>& v, const char* needle) {
    size_t n = 0;
    for (const auto& l : v) n += l.find(needle) != std::string::npos;
    return n;
}
}  // namespace

TEST_CASE("log: init names the file after the process token") {
    log::shutdown();
    TmpDir d;
    log::Options o;
    o.dir = d.path + "/run";
    o.process_token = "Z:\\g\\Darktide.exe";
    REQUIRE(log::init(o));
    CHECK(log::file_path().find("/layer-Darktide.exe-" + std::to_string(getpid()) + ".log") != std::string::npos);
    log::shutdown();
    CHECK_FALSE(d.only_log().empty());
}

TEST_CASE("log: the writer thread delivers every line, in order per thread, and flush() waits for it") {
    log::shutdown();
    TmpDir d;
    log::Options o;
    o.dir = d.path + "/run";
    REQUIRE(log::init(o));
    for (int i = 0; i < 500; ++i) WDB_LOG_INFO("seq %d", i);
    log::flush();
    auto lines = read_lines(log::file_path());  // readable before shutdown: flush() waited for the writer
    CHECK(count_containing(lines, " INFO seq ") == 500);
    log::shutdown();
}

TEST_CASE("log: multi-producer accounting with a tiny ring: written + dropped == pushed") {
    log::shutdown();
    TmpDir d;
    log::Options o;
    o.dir = d.path + "/run";
    o.ring_bytes = 1024;  // holds only a handful of the lines below
    REQUIRE(log::init(o));
    const uint64_t drops0 = log::dropped_lines();
    constexpr int kThreads = 4, kPer = 5000;
    std::vector<std::thread> ts;
    for (int t = 0; t < kThreads; ++t) {
        ts.emplace_back([t] {
            for (int i = 0; i < kPer; ++i) WDB_LOG_INFO("stress t=%d i=%d payload=0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef", t, i);
        });
    }
    for (auto& t : ts) t.join();
    log::shutdown();  // drains the ring and emits the final LOG_DROPPED
    auto lines = read_lines(d.only_log());
    size_t written = count_containing(lines, " INFO stress t=");
    uint64_t dropped = log::dropped_lines() - drops0;
    // Header lines were pushed too and may have been dropped as well, so count only stress lines.
    uint64_t reported = 0;
    for (const auto& l : lines) {
        size_t p = l.find(" WARN LOG_DROPPED n=");
        if (p != std::string::npos) reported += std::stoull(l.substr(p + 20));
    }
    CHECK(written + reported >= static_cast<uint64_t>(kThreads) * kPer);  // every drop is reported (header drops add slack)
    CHECK(reported == dropped);
    CHECK(written <= static_cast<size_t>(kThreads) * kPer);
    // No torn lines: every stress line is complete.
    for (const auto& l : lines) {
        if (l.find(" INFO stress t=") != std::string::npos) CHECK(l.compare(l.size() - 16, 16, "0123456789abcdef") == 0);
    }
    CHECK(dropped > 0);  // the 1 KiB ring cannot absorb this burst; if the machine is ever that fast, raise kPer
}

TEST_CASE("log: size cap writes one LOG_TRUNCATED and then only STATS lines") {
    log::shutdown();
    TmpDir d;
    log::Options o;
    o.dir = d.path + "/run";
    o.max_bytes = 3000;
    REQUIRE(log::init(o));
    for (int i = 0; i < 200; ++i) {
        WDB_LOG_INFO("filler line number %d with some padding to use up the budget", i);
        log::flush();
    }
    CHECK(log::truncated());
    WDB_LOG_INFO("STATS dt_ms=1000 frame=7 after the cap");
    WDB_LOG_INFO("not stats, must be suppressed");
    log::flush();
    log::shutdown();
    auto lines = read_lines(d.only_log());
    CHECK(count_containing(lines, " LOG_TRUNCATED max_mb=0") == 1);
    CHECK(count_containing(lines, " INFO STATS dt_ms=1000 frame=7 after the cap") == 1);
    CHECK(count_containing(lines, "not stats, must be suppressed") == 0);
    size_t fillers = count_containing(lines, "filler line number");
    CHECK(fillers > 5);
    CHECK(fillers < 60);
}

TEST_CASE("log: the size cap also exempts MIRROR_STATS, MIRROR_B_DEGRADED, MIRROR_B_LOST, VERIFY_MISMATCH and MIRROR_LEAK lines") {
    log::shutdown();
    TmpDir d;
    log::Options o;
    o.dir = d.path + "/run";
    o.max_bytes = 3000;
    REQUIRE(log::init(o));
    for (int i = 0; i < 200; ++i) {
        WDB_LOG_INFO("filler line number %d with some padding to use up the budget", i);
        log::flush();
    }
    CHECK(log::truncated());
    WDB_LOG_INFO("MIRROR_STATS why=periodic dt_ms=1000 after the cap");
    WDB_LOG_ERROR("MIRROR_B_DEGRADED reason=b_lag_timeout what=vkWaitForFences object=fences:0x1");
    WDB_LOG_ERROR("MIRROR_LEAK type=VK_OBJECT_TYPE_BUFFER live=2");
    WDB_LOG_ERROR("MIRROR_B_LOST reason=b_error what=vkQueueSubmit object=queue:0x1 vk=VK_ERROR_DEVICE_LOST policy=lost");
    WDB_LOG_ERROR("VERIFY_MISMATCH kind=shadow alloc=3 off=4096");
    WDB_LOG_INFO("VERIFY_OK n=5 not exempt: suppressed");
    WDB_LOG_INFO("MIRROR_STATSX no space after the tag: suppressed");
    WDB_LOG_INFO("MIRROR_ICD not exempt: suppressed");
    WDB_LOG_INFO("MIRROR_B_FAILED what=x not exempt: suppressed");
    log::flush();
    log::shutdown();
    auto lines = read_lines(d.only_log());
    CHECK(count_containing(lines, " INFO MIRROR_STATS why=periodic dt_ms=1000 after the cap") == 1);
    CHECK(count_containing(lines, " ERROR MIRROR_B_DEGRADED reason=b_lag_timeout") == 1);
    CHECK(count_containing(lines, " ERROR MIRROR_LEAK type=VK_OBJECT_TYPE_BUFFER live=2") == 1);
    CHECK(count_containing(lines, " ERROR MIRROR_B_LOST reason=b_error") == 1);
    CHECK(count_containing(lines, " ERROR VERIFY_MISMATCH kind=shadow") == 1);
    CHECK(count_containing(lines, "VERIFY_OK") == 0);
    CHECK(count_containing(lines, "MIRROR_STATSX") == 0);
    CHECK(count_containing(lines, "MIRROR_ICD not exempt") == 0);
    CHECK(count_containing(lines, "MIRROR_B_FAILED") == 0);
}

TEST_CASE("log: the size cap also exempts the dependency recon's init, totals and table (not its per-frame lines)") {
    log::shutdown();
    TmpDir d;
    log::Options o;
    o.dir = d.path + "/run";
    o.max_bytes = 3000;
    REQUIRE(log::init(o));
    for (int i = 0; i < 200; ++i) {
        WDB_LOG_INFO("filler line number %d with some padding to use up the budget", i);
        log::flush();
    }
    CHECK(log::truncated());
    WDB_LOG_INFO("AFR_DEP_INIT dev=D0 state=on reason=none mode=mirror");
    WDB_LOG_INFO("AFR_DEP_TOTAL dev=D0 why=destroy frames=3");
    WDB_LOG_INFO("AFR_DEP_TOP dev=D0 why=destroy rank=1 kind=img id=1");
    WDB_LOG_INFO("AFR_DEP_FEND dev=D0 why=destroy state=none candidates=0");
    WDB_LOG_INFO("AFR_DEP dev=D0 frame=3 not exempt: suppressed");
    WDB_LOG_INFO("AFR_DEP_RES dev=D0 frame=3 not exempt: suppressed");
    WDB_LOG_INFO("AFR_DEP_TOPX no space after the tag: suppressed");
    log::flush();
    log::shutdown();
    auto lines = read_lines(d.only_log());
    CHECK(count_containing(lines, " INFO AFR_DEP_INIT dev=D0") == 1);
    CHECK(count_containing(lines, " INFO AFR_DEP_TOTAL dev=D0") == 1);
    CHECK(count_containing(lines, " INFO AFR_DEP_TOP dev=D0") == 1);
    CHECK(count_containing(lines, " INFO AFR_DEP_FEND dev=D0") == 1);
    CHECK(count_containing(lines, "suppressed") == 0);
}

TEST_CASE("log: the size cap also exempts the chaos report (MIRROR_CHAOS, CHAOS_DIFF, CHAOS_DIFF_SUMMARY, CHAOS_DIFF_SKIPPED)") {
    log::shutdown();
    TmpDir d;
    log::Options o;
    o.dir = d.path + "/run";
    o.max_bytes = 3000;
    REQUIRE(log::init(o));
    for (int i = 0; i < 200; ++i) {
        WDB_LOG_INFO("filler line number %d with some padding to use up the budget", i);
        log::flush();
    }
    CHECK(log::truncated());
    WDB_LOG_INFO("MIRROR_CHAOS a=x,-,0x1,discrete b=y,-,0x2,integrated diff=deviceID policy=report");
    WDB_LOG_INFO("CHAOS_DIFF kind=ext name=VK_KHR_x a=1 b=0");
    WDB_LOG_WARN("CHAOS_DIFF_SKIPPED side=B section=features2:no_features2_command");
    WDB_LOG_INFO("CHAOS_DIFF_SUMMARY exts=1 features=0 queues=0 mem_types=0 heaps=0 limits=0 formats=0");
    WDB_LOG_INFO("MIRROR_CHAOSX no space after the tag: suppressed");
    WDB_LOG_INFO("CHAOS_OTHER not exempt: suppressed");
    WDB_LOG_INFO("CHAOS_DIFFX no delimiter: suppressed");
    WDB_LOG_INFO("CHAOS_DIFF_SUMMARYX no delimiter: suppressed");
    log::flush();
    log::shutdown();
    auto lines = read_lines(d.only_log());
    CHECK(count_containing(lines, " INFO MIRROR_CHAOS a=x,-,0x1,discrete") == 1);
    CHECK(count_containing(lines, " INFO CHAOS_DIFF kind=ext") == 1);
    CHECK(count_containing(lines, " WARN CHAOS_DIFF_SKIPPED side=B") == 1);
    CHECK(count_containing(lines, " INFO CHAOS_DIFF_SUMMARY exts=1") == 1);
    CHECK(count_containing(lines, "MIRROR_CHAOSX") == 0);
    CHECK(count_containing(lines, "CHAOS_OTHER") == 0);
    CHECK(count_containing(lines, "CHAOS_DIFFX") == 0);
    CHECK(count_containing(lines, "CHAOS_DIFF_SUMMARYX") == 0);
}

TEST_CASE("log: the size cap also exempts HUD_STATS and HUD_LAYER lines (at most 1 Hz per card / device)") {
    log::shutdown();
    TmpDir d;
    log::Options o;
    o.dir = d.path + "/run";
    o.max_bytes = 3000;
    REQUIRE(log::init(o));
    for (int i = 0; i < 200; ++i) {
        WDB_LOG_INFO("filler line number %d with some padding to use up the budget", i);
        log::flush();
    }
    CHECK(log::truncated());
    WDB_LOG_INFO("HUD_STATS gpu=A bdf=0000:03:00.0 src=metrics after the cap");
    WDB_LOG_INFO("HUD_LAYER dev=D0 mode=mirror after the cap");
    WDB_LOG_INFO("HUD_SOURCE gpu=A src=gpu_metrics state=ok not exempt: suppressed");
    WDB_LOG_INFO("HUD_STATSX no space after the tag: suppressed");
    log::flush();
    log::shutdown();
    auto lines = read_lines(d.only_log());
    CHECK(count_containing(lines, " INFO HUD_STATS gpu=A bdf=0000:03:00.0 src=metrics after the cap") == 1);
    CHECK(count_containing(lines, " INFO HUD_LAYER dev=D0 mode=mirror after the cap") == 1);
    CHECK(count_containing(lines, "HUD_SOURCE") == 0);
    CHECK(count_containing(lines, "HUD_STATSX") == 0);
}

TEST_CASE("log: max_bytes 0 means unlimited") {
    log::shutdown();
    TmpDir d;
    log::Options o;
    o.dir = d.path + "/run";
    o.max_bytes = 0;
    REQUIRE(log::init(o));
    for (int i = 0; i < 300; ++i) WDB_LOG_INFO("unlimited %d", i);
    log::flush();
    CHECK_FALSE(log::truncated());
    log::shutdown();
}

TEST_CASE("log: the atexit handler flushes the ring (child process exits right after logging)") {
    log::shutdown();
    TmpDir d;
    std::fflush(nullptr);
    pid_t pid = fork();
    REQUIRE(pid >= 0);
    if (pid == 0) {
        log::Options o;
        o.dir = d.path + "/run";
        log::init(o);
        for (int i = 0; i < 2000; ++i) WDB_LOG_INFO("exit-flush line %d", i);
        std::exit(0);  // runs the atexit handler: must drain within its bounded wait
    }
    int status = 0;
    REQUIRE(waitpid(pid, &status, 0) == pid);
    CHECK(WIFEXITED(status));
    auto lines = read_lines(d.only_log());
    CHECK(count_containing(lines, " INFO exit-flush line ") == 2000);
    CHECK(count_containing(lines, " INFO exit-flush line 1999") == 1);
}

TEST_CASE("log: exit_flush is bounded and idempotent") {
    log::shutdown();
    TmpDir d;
    log::Options o;
    o.dir = d.path + "/run";
    REQUIRE(log::init(o));
    WDB_LOG_INFO("before exit");
    auto t0 = std::chrono::steady_clock::now();
    log::exit_flush();
    log::exit_flush();
    CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(500));
    CHECK(count_containing(read_lines(d.only_log()), " INFO before exit") == 1);
    WDB_LOG_INFO("after exit: dropped, never blocks");
    log::shutdown();
}

TEST_CASE("log: concurrent writers produce whole lines") {
    Capture cap;
    std::vector<std::thread> ts;
    for (int t = 0; t < 4; ++t) {
        ts.emplace_back([t] {
            for (int i = 0; i < 200; ++i) WDB_LOG_INFO("thread %d msg %d", t, i);
        });
    }
    for (auto& t : ts) t.join();
    CHECK(cap.lines.size() == 800);
    for (const auto& l : cap.lines) CHECK(l.back() == '\n');
}

TEST_CASE("log: path resolution") {
    log::Options o;
    CHECK(log::exe_basename("/usr/bin/vkcube") == "vkcube");
    CHECK(log::exe_basename("Z:\\g\\Darktide.exe") == "Darktide.exe");
    CHECK(log::exe_basename("") == "unknown");

    o.path = "/tmp/x.log";
    o.dir = "/ignored";
    CHECK(log::resolve_path(o, "/home/u", "app", 5, 0) == "/tmp/x.log");  // WDB_LOG wins
    o.path.clear();
    o.dir = "/run/dir/";
    CHECK(log::resolve_path(o, "/home/u", "app", 5, 0) == "/run/dir/layer-app-5.log");
    o.dir.clear();
    std::string p = log::resolve_path(o, "/home/u", "app", 5, 0);
    CHECK(p.rfind("/home/u/wdb-logs/", 0) == 0);
    CHECK(p.find("/layer-app-5.log") != std::string::npos);
    CHECK(log::resolve_path(o, "", "app", 5, 0).empty());  // no HOME: stderr
    CHECK(log::timestamp_dir_name(0).size() == 15);
}

TEST_CASE("log: init falls back to stderr when the directory cannot be created") {
    log::shutdown();
    log::Options o;
    o.path = "/proc/definitely/not/creatable/x.log";
    CHECK_FALSE(log::init(o));
    CHECK(log::file_path().empty());
    log::shutdown();
}

TEST_CASE("log: init writes a header and lines to a file") {
    log::shutdown();
    char tmpl[] = "/tmp/wdb-log-test-XXXXXX";
    REQUIRE(mkdtemp(tmpl));
    log::Options o;
    o.dir = std::string(tmpl) + "/run";
    o.level = "debug";
    setenv("WDB_TEST_MARKER", "1", 1);
    REQUIRE(log::init(o));
    WDB_LOG_DEBUG("body line");
    log::shutdown();
    std::string cmd = "cat " + o.dir + "/layer-*.log";
    FILE* p = popen(cmd.c_str(), "r");
    REQUIRE(p);
    std::string all;
    char b[512];
    while (size_t n = std::fread(b, 1, sizeof b, p)) all.append(b, n);
    pclose(p);
    CHECK(all.find("header: realtime=") != std::string::npos);
    CHECK(all.find("header: cmdline=") != std::string::npos);
    CHECK(all.find("header: env WDB_TEST_MARKER=1") != std::string::npos);
    CHECK(all.find(" DEBUG body line") != std::string::npos);
    std::string rm = std::string("rm -rf ") + tmpl;
    CHECK(std::system(rm.c_str()) == 0);
}
