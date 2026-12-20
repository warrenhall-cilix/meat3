#include "doctest/doctest.h"

#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "common/config.h"
#include "common/log.h"

using namespace wdb;

TEST_CASE("config: defaults") {
    Config c = Config::build({}, "");
    CHECK(c.get_string("WDB_MODE") == "recon");
    CHECK(c.get_string("WDB_LOG_LEVEL") == "info");
    CHECK_FALSE(c.get_bool("WDB_VERIFY"));
    CHECK(c.source("WDB_MODE") == Source::Default);
    CHECK(c.warnings().empty());
}

TEST_CASE("config: file parsing, comments and trimming") {
    Config c = Config::build({}, "# header\n  WDB_MODE =  afr  # trailing\n\nWDB_PROCESS=a.exe, b.exe\r\nWDB_GPU_A=03:00.0\n");
    CHECK(c.get_string("WDB_MODE") == "afr");
    CHECK(c.source("WDB_MODE") == Source::File);
    CHECK(c.get_list("WDB_PROCESS") == std::vector<std::string>{"a.exe", "b.exe"});
    CHECK(c.get_string("WDB_GPU_A") == "03:00.0");
    CHECK(c.warnings().empty());
}

TEST_CASE("config: env wins over file") {
    Config c = Config::build({"WDB_MODE=mirror", "HOME=/x"}, "WDB_MODE=afr\nWDB_VERIFY=1\n");
    CHECK(c.get_string("WDB_MODE") == "mirror");
    CHECK(c.source("WDB_MODE") == Source::Env);
    CHECK(c.get_bool("WDB_VERIFY"));
    CHECK(c.source("WDB_VERIFY") == Source::File);
}

TEST_CASE("config: bools") {
    for (const char* t : {"1", "true", "YES", " On "}) {
        CHECK(Config::build({std::string("WDB_VERIFY=") + t}, "").get_bool("WDB_VERIFY") == true);
    }
    for (const char* f : {"0", "false", "No", "off"}) {
        CHECK(Config::build({std::string("WDB_VERIFY=") + f}, "").get_bool("WDB_VERIFY", true) == false);
    }
    CHECK(Config::build({"WDB_VERIFY=maybe"}, "").get_bool("WDB_VERIFY", true) == true);  // fallback
}

TEST_CASE("config: ints, lists, ranges") {
    Config c = Config::build({"WDB_PROBE= a ,,b,  ,c", "WDB_RECON_FRAMES=10-20", "WDB_HOSTSHARE=0x10"}, "");
    CHECK(c.get_list("WDB_PROBE") == std::vector<std::string>{"a", "b", "c"});
    CHECK(c.get_list("WDB_HIDE").empty());
    auto r = c.get_range("WDB_RECON_FRAMES");
    REQUIRE(r);
    CHECK(r->first == 10);
    CHECK(r->last == 20);
    CHECK(c.get_int("WDB_HOSTSHARE") == 16);
    CHECK_FALSE(c.get_int("WDB_MODE"));

    CHECK(Config::build({"WDB_RECON_FRAMES=7"}, "").get_range("WDB_RECON_FRAMES")->last == 7);
    CHECK_FALSE(Config::build({"WDB_RECON_FRAMES=5-3"}, "").get_range("WDB_RECON_FRAMES"));
    CHECK_FALSE(Config::build({"WDB_RECON_FRAMES=a-b"}, "").get_range("WDB_RECON_FRAMES"));
    CHECK_FALSE(Config::build({}, "").get_range("WDB_RECON_FRAMES"));
}

TEST_CASE("config: unknown knobs warn once each") {
    Config c = Config::build({"WDB_BOGUS=1", "WDB_MODE=afr", "NOT_WDB=1"}, "WDB_ALSO_BOGUS=2\nnonsense\nFOO=1\n");
    REQUIRE(c.warnings().size() == 4);
    int bogus = 0;
    for (const auto& w : c.warnings()) {
        if (w.find("WDB_BOGUS") != std::string::npos) ++bogus;
    }
    CHECK(bogus == 1);

    std::vector<std::string> lines;
    log::set_sink([&](const std::string& l) { lines.push_back(l); });
    log::set_level(log::Level::Info);
    c.log_summary();
    log::set_sink(nullptr);
    int warns = 0;
    for (const auto& l : lines) {
        if (l.find(" WARN ") != std::string::npos) ++warns;
    }
    CHECK(warns == 4);
    CHECK(lines.size() == 4 + known_knobs().size());
}

TEST_CASE("config: effective dump names source") {
    Config c = Config::build({"WDB_MODE=afr"}, "");
    bool found = false;
    for (const auto& l : c.effective_lines()) found |= (l == "WDB_MODE=afr (env)");
    CHECK(found);
}

// ---- WDB_CONFIG file trust (config.h) ------------------------------------------------------------------------

namespace {

ConfigFileFacts facts(uint32_t file_mode, uint32_t file_uid, uint32_t dir_mode, uint32_t dir_uid, uint32_t uid, bool under_home) {
    ConfigFileFacts f;
    f.file_mode = file_mode;
    f.file_uid = file_uid;
    f.dir_mode = dir_mode;
    f.dir_uid = dir_uid;
    f.uid = uid;
    f.under_home = under_home;
    return f;
}

constexpr uint32_t kReg = S_IFREG, kDir = S_IFDIR;

}  // namespace

TEST_CASE("config file trust: the decision") {
    using R = ConfigRefusal;
    // The meat3 daemon's file: root 0644 in root 0755 (/tmp/meat3), read by uid 1000.
    CHECK(config_file_trust(facts(kReg | 0644, 0, kDir | 0755, 0, 1000, false)).refusal == R::None);
    // The user's own file in the user's own private directory, anywhere.
    CHECK(config_file_trust(facts(kReg | 0600, 1000, kDir | 0700, 1000, 1000, false)).refusal == R::None);
    // Another user's file, or one in another user's directory (the attack: /tmp/meat3 made by uid 1001 first).
    CHECK(config_file_trust(facts(kReg | 0644, 1001, kDir | 0755, 0, 1000, false)).refusal == R::FileOwner);
    CHECK(config_file_trust(facts(kReg | 0644, 0, kDir | 0755, 1001, 1000, false)).refusal == R::DirOwner);
    CHECK(config_file_trust(facts(kReg | 0644, 1000, kDir | 0755, 1001, 1000, false)).refusal == R::DirOwner);
    // Writable by group or others: the file, or (outside home) its directory, /tmp itself included.
    CHECK(config_file_trust(facts(kReg | 0664, 1000, kDir | 0700, 1000, 1000, false)).refusal == R::FileMode);
    CHECK(config_file_trust(facts(kReg | 0646, 0, kDir | 0755, 0, 1000, false)).refusal == R::FileMode);
    CHECK(config_file_trust(facts(kReg | 0644, 1000, kDir | 01777, 0, 1000, false)).refusal == R::DirMode);
    CHECK(config_file_trust(facts(kReg | 0644, 0, kDir | 0775, 0, 1000, false)).refusal == R::DirMode);
    // Under the home directory the directory is not checked; the file still is.
    CHECK(config_file_trust(facts(kReg | 0644, 1000, kDir | 0777, 1001, 1000, true)).refusal == R::None);
    CHECK(config_file_trust(facts(kReg | 0666, 1000, kDir | 0755, 1000, 1000, true)).refusal == R::FileMode);
    CHECK(config_file_trust(facts(kReg | 0644, 1001, kDir | 0755, 1000, 1000, true)).refusal == R::FileOwner);
    // Not a regular file: a directory, a FIFO, a device.
    CHECK(config_file_trust(facts(kDir | 0755, 0, kDir | 0755, 0, 1000, false)).refusal == R::NotRegular);
    CHECK(config_file_trust(facts(S_IFIFO | 0644, 1000, kDir | 0700, 1000, 1000, false)).refusal == R::NotRegular);
    CHECK(config_file_trust(facts(S_IFCHR | 0644, 0, kDir | 0755, 0, 1000, false)).refusal == R::NotRegular);
    // Root's processes: only root's files.
    CHECK(config_file_trust(facts(kReg | 0644, 0, kDir | 0755, 0, 0, false)).refusal == R::None);
    CHECK(config_file_trust(facts(kReg | 0644, 1000, kDir | 0755, 0, 0, false)).refusal == R::FileOwner);
}

TEST_CASE("config file trust: an owner a user namespace cannot name") {
    using R = ConfigRefusal;
    // In bubblewrap's namespace root's /tmp/meat3/wdb.conf reads as uid 65534 in a uid 65534 directory.
    ConfigFileFacts f = facts(kReg | 0644, 65534, kDir | 0755, 65534, 1000, false);
    CHECK(config_file_trust(f).refusal == R::FileOwner);  // outside such a namespace 65534 is just another user
    f.unmapped_owner_ok = true;
    ConfigTrust t = config_file_trust(f);
    CHECK(t.refusal == R::None);
    CHECK(t.via_unmapped);
    // The mode rules still apply in full.
    f.dir_mode = kDir | 01777;
    CHECK(config_file_trust(f).refusal == R::DirMode);
    f.dir_mode = kDir | 0755;
    f.file_mode = kReg | 0666;
    CHECK(config_file_trust(f).refusal == R::FileMode);
    // A known owner is not "via unmapped"; another uid is still refused.
    t = config_file_trust(facts(kReg | 0644, 0, kDir | 0755, 0, 1000, false));
    CHECK_FALSE(t.via_unmapped);
    ConfigFileFacts g = facts(kReg | 0644, 1001, kDir | 0755, 0, 1000, false);
    g.unmapped_owner_ok = true;
    CHECK(config_file_trust(g).refusal == R::FileOwner);
}

namespace {

struct TempDir {
    std::string path;
    TempDir() {
        const char* t = std::getenv("TMPDIR");
        std::string tmpl = std::string(t && *t ? t : "/tmp") + "/wdb-cfg-XXXXXX";
        std::vector<char> b(tmpl.begin(), tmpl.end());
        b.push_back('\0');
        REQUIRE(mkdtemp(b.data()) != nullptr);
        path = b.data();
        ::chmod(path.c_str(), 0700);
    }
    ~TempDir() { std::system(("rm -rf '" + path + "'").c_str()); }
    std::string put(const std::string& name, const std::string& text, mode_t mode = 0644) const {
        const std::string p = path + "/" + name;
        FILE* f = std::fopen(p.c_str(), "wb");
        REQUIRE(f != nullptr);
        std::fwrite(text.data(), 1, text.size(), f);
        std::fclose(f);
        ::chmod(p.c_str(), mode);
        return p;
    }
};

ConfigProcess me(const std::string& home = "") {
    ConfigProcess p;
    p.home = home;
    p.uid = static_cast<uint32_t>(::geteuid());
    return p;
}

}  // namespace

TEST_CASE("config file trust: opening the file") {
    TempDir d;
    std::string text, why;
    // Our own 0644 file in our own 0700 directory.
    const std::string ok = d.put("ok.conf", "WDB_MODE=mirror\n");
    REQUIRE(read_config_file(ok, me(), &text, &why));
    CHECK(text == "WDB_MODE=mirror\n");
    // Group/other writable file.
    const std::string gw = d.put("gw.conf", "WDB_MODE=mirror\n", 0664);
    CHECK_FALSE(read_config_file(gw, me(), &text, &why));
    CHECK(why.find("refused: writable by group or others (mode 0664)") != std::string::npos);
    CHECK(text.empty());
    // A symbolic link, even to an acceptable file.
    const std::string ln = d.path + "/link.conf";
    REQUIRE(::symlink(ok.c_str(), ln.c_str()) == 0);
    CHECK_FALSE(read_config_file(ln, me(), &text, &why));
    CHECK(why == "refused: it is a symbolic link");
    // A directory and a FIFO (which must not block the open).
    const std::string sub = d.path + "/sub";
    REQUIRE(::mkdir(sub.c_str(), 0700) == 0);
    CHECK_FALSE(read_config_file(sub, me(), &text, &why));
    CHECK(why == "refused: not a regular file");
    const std::string fifo = d.path + "/fifo";
    REQUIRE(::mkfifo(fifo.c_str(), 0600) == 0);
    CHECK_FALSE(read_config_file(fifo, me(), &text, &why));
    CHECK(why == "refused: not a regular file");
    CHECK_FALSE(read_config_file(d.path + "/", me(), &text, &why));
    // Missing.
    CHECK_FALSE(read_config_file(d.path + "/missing.conf", me(), &text, &why));
    CHECK(why.rfind("cannot be read: ", 0) == 0);
    CHECK_FALSE(read_config_file(d.path + "/nodir/x.conf", me(), &text, &why));
    // Size: 64 KiB is read, one byte more is refused.
    const std::string at_cap = d.put("cap.conf", std::string(kConfigFileMax, '#'));
    CHECK(read_config_file(at_cap, me(), &text, &why));
    CHECK(text.size() == kConfigFileMax);
    const std::string over = d.put("over.conf", std::string(kConfigFileMax + 1, '#'));
    CHECK_FALSE(read_config_file(over, me(), &text, &why));
    CHECK(why == "refused: larger than 64 KiB");
    // A group/other writable directory: refused, unless it is under the home directory.
    REQUIRE(::chmod(d.path.c_str(), 0777) == 0);
    CHECK_FALSE(read_config_file(ok, me(), &text, &why));
    CHECK(why.find("is writable by group or others (mode 0777)") != std::string::npos);
    CHECK(read_config_file(ok, me(d.path), &text, &why));
    CHECK(read_config_file(ok, me(d.path + "/../" + d.path.substr(d.path.rfind('/') + 1)), &text, &why));  // home canonicalised
    CHECK_FALSE(read_config_file(ok, me(d.path + "/sub"), &text, &why));  // below the file's directory is not above it
    CHECK_FALSE(read_config_file(ok, me("/"), &text, &why));             // a home of / puts nothing under it
    // ".." in the path cannot make a directory look like it is under home: the directory is canonicalised.
    CHECK_FALSE(read_config_file(sub + "/../ok.conf", me(sub), &text, &why));
    REQUIRE(::chmod(d.path.c_str(), 0700) == 0);
    // A directory owned by someone else is only testable as root (chown); the decision itself is covered above.
    if (::geteuid() == 0) {
        REQUIRE(::chown(ok.c_str(), 1234, 1234) == 0);
        CHECK_FALSE(read_config_file(ok, me(), &text, &why));
        CHECK(why == "refused: owned by uid 1234, not root or uid 0");
    }
}

TEST_CASE("config file trust: from_process uses the environment alone when the file is refused") {
    TempDir d;
    const std::string bad = d.put("bad.conf", "WDB_MODE=mirror\n", 0666);
    const std::string good = d.put("good.conf", "WDB_MODE=mirror\n", 0600);
    const char* old = std::getenv("WDB_CONFIG");
    const std::string saved = old ? old : "";
    ::setenv("WDB_CONFIG", bad.c_str(), 1);
    Config c = Config::from_process();
    CHECK(c.get_string("WDB_MODE") == "recon");
    bool warned = false;
    for (const std::string& w : c.warnings()) warned |= w.find("refused: writable by group or others") != std::string::npos;
    CHECK(warned);
    ::setenv("WDB_CONFIG", good.c_str(), 1);
    c = Config::from_process();
    if (std::getenv("WDB_MODE") == nullptr) CHECK(c.get_string("WDB_MODE") == "mirror");
    if (old) ::setenv("WDB_CONFIG", saved.c_str(), 1);
    else ::unsetenv("WDB_CONFIG");
}

TEST_CASE("config file trust: a file accepted via an unmapped owner sets only the knobs meat3 writes") {
    // Inside an unprivileged user namespace another user's /tmp/meat3/wdb.conf looks like root's, so such a file must not
    // be able to point the log at a file of the victim's (WDB_LOG=/home/victim/.profile) or set a test switch.
    const std::string planted =
        "# planted\n"
        "WDB_MODE = afr  # comment\n"
        "WDB_LOG=/home/victim/.profile\n"
        "  WDB_LOG_DIR=/home/victim/.config/autostart\n"
        "WDB_LOG_MAX_MB=0\n"
        "WDB_TEST_SYSFS_ROOT=/home/victim\n"
        "WDB_TEST_CHAOS=1\n"
        "WDB_LOG=/again\n"
        "not a key value line\n"
        "WDB_TEST_SAME_DEVICE=1\n"
        "WDB_HUD_SCALE=2\n"
        "WDB_LOG_LEVEL=debug\n"
        "#WDB_LOG=/commented\n"
        "WDB_HIDE#=x\n";
    std::vector<std::string> ignored;
    const std::string kept = keep_unmapped_knobs(planted, &ignored);
    const Config c = Config::build({}, kept);
    CHECK(c.get_string("WDB_MODE") == "afr");
    CHECK(c.get_string("WDB_TEST_SAME_DEVICE") == "1");
    CHECK(c.get_string("WDB_HUD_SCALE") == "2");
    CHECK(c.get_string("WDB_LOG_LEVEL") == "debug");
    for (const char* k : {"WDB_LOG", "WDB_LOG_DIR", "WDB_LOG_MAX_MB", "WDB_TEST_SYSFS_ROOT", "WDB_TEST_CHAOS", "WDB_HIDE"})
        CHECK_MESSAGE(!c.is_set(k), k);
    CHECK(ignored == std::vector<std::string>{"WDB_LOG", "WDB_LOG_DIR", "WDB_LOG_MAX_MB", "WDB_TEST_SYSFS_ROOT", "WDB_TEST_CHAOS",
                                              "a line that is not key=value"});  // "WDB_HIDE#=x" is "WDB_HIDE": no '=' 
    // The environment still sets anything.
    CHECK(Config::build({"WDB_LOG=/x"}, kept).get_string("WDB_LOG") == "/x");
    // Every knob on the list is one the layer knows; the paths and test switches meat3 never writes are not on it.
    for (const Knob& k : known_knobs()) {
        const std::string n = k.name;
        if (n == "WDB_LOG" || n == "WDB_LOG_DIR" || n == "WDB_LOG_MAX_MB" || n == "WDB_TEST_SYSFS_ROOT" || n == "WDB_CONFIG")
            CHECK_MESSAGE(!unmapped_file_may_set(n), n);
    }
    CHECK_FALSE(unmapped_file_may_set("WDB_NOT_A_KNOB"));
    CHECK(keep_unmapped_knobs("", nullptr).empty());
}

TEST_CASE("config file trust: read_config_file filters a file accepted via an unmapped owner") {
    // Our own file stands in for one whose owner the namespace cannot name: the process claims another uid, and our uid is
    // the "overflow uid". As root our files are root's, which is accepted outright, so this needs a non-root run.
    if (::geteuid() == 0) return;
    TempDir d;
    const std::string f = d.put("wdb.conf", "WDB_MODE=mirror\nWDB_LOG=/home/victim/.profile\n");
    ConfigProcess p;
    p.uid = static_cast<uint32_t>(::geteuid()) + 1;
    std::string text, why;
    bool via = true;
    std::vector<std::string> ignored{"stale"};
    CHECK_FALSE(read_config_file(f, p, &text, &why, &via, &ignored));  // without the namespace exception: another user's file
    CHECK(why.rfind("refused: owned by uid ", 0) == 0);
    CHECK_FALSE(via);
    CHECK(ignored.empty());
    p.unmapped_owner_ok = true;
    p.unmapped_uid = static_cast<uint32_t>(::geteuid());
    REQUIRE(read_config_file(f, p, &text, &why, &via, &ignored));
    CHECK(via);
    CHECK(text == "WDB_MODE=mirror\n");
    CHECK(ignored == std::vector<std::string>{"WDB_LOG"});
    // A file accepted normally is not filtered.
    REQUIRE(read_config_file(f, me(), &text, &why, &via, &ignored));
    CHECK_FALSE(via);
    CHECK(ignored.empty());
    CHECK(text == "WDB_MODE=mirror\nWDB_LOG=/home/victim/.profile\n");
}

// ---- per-process sections ("[process <names>]" / "[all]") --------------------------------------------------------

namespace {
ProcessIdentity proton(const char* exe) {
    // Proton: the executable is wine64-preloader; the Windows path is an argv token.
    return {"/home/u/.steam/proton/files/bin/wine64-preloader", {"/x/wine64-preloader", std::string("Z:\\games\\") + exe}};
}
}  // namespace

TEST_CASE("config sections: precedence env > matching block > global > default") {
    const std::string file =
        "WDB_MODE=mirror\nWDB_AFR_PATTERN=ab\nWDB_HUD=log\n"
        "[process Darktide.exe, other.exe]\nWDB_MODE=afr\nWDB_AFR_PATTERN=aab\n"
        "[process NotThis.exe]\nWDB_MODE=recon\nWDB_HUD=full\n"
        "[all]\nWDB_LOG_LEVEL=debug\n";
    Config c = Config::build({"WDB_AFR_PATTERN=b"}, file, proton("DARKTIDE.EXE"));
    CHECK(c.get_string("WDB_MODE") == "afr");
    CHECK(c.source("WDB_MODE") == Source::Process);
    CHECK(c.get_string("WDB_AFR_PATTERN") == "b");  // env wins over the block
    CHECK(c.source("WDB_AFR_PATTERN") == Source::Env);
    CHECK(c.get_string("WDB_HUD") == "log");  // the non-matching block does not apply
    CHECK(c.source("WDB_HUD") == Source::File);
    CHECK(c.get_string("WDB_LOG_LEVEL") == "debug");  // after [all]: global again
    CHECK(c.source("WDB_LOG_LEVEL") == Source::File);
    CHECK(c.get_string("WDB_AFR_EXEC") == "owner");
    CHECK(c.source("WDB_AFR_EXEC") == Source::Default);
    REQUIRE(c.matched_blocks().size() == 1);
    CHECK(c.matched_blocks()[0] == "[process Darktide.exe,other.exe] (line 4, matched 'DARKTIDE.EXE')");
    CHECK(c.warnings().empty());
    bool found = false;
    for (const auto& l : c.effective_lines()) found |= (l == "WDB_MODE=afr (process)");
    CHECK(found);

    // Another game, and no identity at all: the global block alone.
    Config o = Config::build({}, file, {"/usr/bin/vkcube", {"vkcube"}});
    CHECK(o.get_string("WDB_MODE") == "mirror");
    CHECK(o.matched_blocks().empty());
    CHECK(Config::build({}, file).get_string("WDB_MODE") == "mirror");
    CHECK(Config::build({}, file).get_string("WDB_HUD") == "log");
}

TEST_CASE("config sections: a block wins over a later global line, and later blocks over earlier ones") {
    const std::string file = "[process vkcube]\nWDB_MODE=afr\n[all]\nWDB_MODE=mirror\n[process vkcube]\nWDB_HUD=full\n";
    Config c = Config::build({}, file, {"/usr/bin/vkcube", {}});
    CHECK(c.get_string("WDB_MODE") == "afr");
    CHECK(c.get_string("WDB_HUD") == "full");
    CHECK(c.matched_blocks().size() == 2);
    // The same rule as WDB_PROCESS: a path in the header is reduced to its basename, the match is case-insensitive.
    CHECK(Config::build({}, "[process /opt/x/VKCUBE]\nWDB_MODE=afr\n", {"/usr/bin/vkcube", {}}).get_string("WDB_MODE") == "afr");
}

TEST_CASE("config sections: a bad header disables its own block only") {
    const std::string file =
        "WDB_MODE=mirror\n"
        "[profile vkcube]\nWDB_MODE=afr\nnot a line\n"
        "[process vkcube]\nWDB_HUD=full\n"
        "[process]\nWDB_HUD=log\n"
        "[process vkcube\nWDB_HUD=compact\n"
        "[ALL]\nWDB_LOG_LEVEL=debug\n";
    Config c = Config::build({}, file, {"/usr/bin/vkcube", {}});
    CHECK(c.get_string("WDB_MODE") == "mirror");  // the [profile] block was ignored
    CHECK(c.get_string("WDB_HUD") == "full");     // neither the empty [process] nor the unclosed header applied
    CHECK(c.get_string("WDB_LOG_LEVEL") == "debug");
    REQUIRE(c.warnings().size() == 3);  // three bad headers; the bad line inside the ignored block is not reported
    CHECK(c.warnings()[0].find("line 2: unknown section 'profile vkcube'") != std::string::npos);
    CHECK(c.warnings()[1].find("line 7: [process] names no process") != std::string::npos);
    CHECK(c.warnings()[2].find("line 9: a section header must end with ']'") != std::string::npos);
}

TEST_CASE("config: the kit's and the test tools' own variables are not 'unknown environment variable'") {
    Config c = Config::build({"WDB_CHAOS_LOGROOT=/tmp/x", "WDB_GPU_WAIT=60", "WDB_SMOKE_SELFCHECK=0", "WDB_STAGE3_LOGROOT=/tmp/y",
                              "WDB_SYSFS_ROOT=/tmp/z", "WDB_MODE=afr", "WDB_BOGUS=1"}, "");
    REQUIRE(c.warnings().size() == 1);
    CHECK(c.warnings()[0] == "unknown environment variable WDB_BOGUS");
    // a config file is the layer's own: a test-side name there is still unknown
    Config f = Config::build({}, "WDB_CHAOS_LOGROOT=/tmp/x\n");
    REQUIRE(f.warnings().size() == 1);
    CHECK(f.warnings()[0] == "unknown config key WDB_CHAOS_LOGROOT in config file");
}

TEST_CASE("config sections: unknown keys warn in a block that does not match") {
    Config c = Config::build({}, "[process other.exe]\nWDB_BOGUS=1\nWDB_MODE=afr\n", {"/usr/bin/vkcube", {}});
    REQUIRE(c.warnings().size() == 1);
    CHECK(c.warnings()[0] == "unknown config key WDB_BOGUS in config file");
    CHECK_FALSE(c.is_set("WDB_MODE"));
}

TEST_CASE("config sections: the unmapped-owner allowlist applies inside every block") {
    const std::string file = "WDB_LOG=/tmp/a\n[process vkcube]\nWDB_LOG_DIR=/tmp/b\nWDB_MODE=afr\n[all]\nWDB_HUD=log\n";
    std::vector<std::string> ignored;
    const std::string kept = keep_unmapped_knobs(file, &ignored);
    CHECK(kept == "[process vkcube]\nWDB_MODE=afr\n[all]\nWDB_HUD=log\n");
    CHECK(ignored == std::vector<std::string>{"WDB_LOG", "WDB_LOG_DIR"});
    Config c = Config::build({}, kept, {"/usr/bin/vkcube", {}});
    CHECK(c.get_string("WDB_MODE") == "afr");
    CHECK_FALSE(c.is_set("WDB_LOG_DIR"));
}

TEST_CASE("config sections: the log names the block that applied") {
    Config c = Config::build({}, "[process vkcube]\nWDB_MODE=afr\n", {"/usr/bin/vkcube", {}});
    std::vector<std::string> lines;
    log::set_sink([&](const std::string& l) { lines.push_back(l); });
    log::set_level(log::Level::Info);
    c.log_summary();
    log::set_sink(nullptr);
    bool found = false;
    for (const auto& l : lines) found |= l.find("config: process block [process vkcube] (line 1, matched 'vkcube') applies") != std::string::npos;
    CHECK(found);
}

TEST_CASE("config sections: self_identity names this process (the HUD's reload builds with it)") {
    const ProcessIdentity me = self_identity();
#ifdef __linux__
    REQUIRE_FALSE(me.exe.empty());
    const std::string base = me.exe.substr(me.exe.find_last_of('/') + 1);
    Config c = Config::build({}, "WDB_HUD_POS=top-left\n[process " + base + "]\nWDB_HUD_POS=bottom-left\n", me);
    CHECK(c.get_string("WDB_HUD_POS") == "bottom-left");
    CHECK(c.source("WDB_HUD_POS") == Source::Process);
#else
    (void)me;
#endif
}
