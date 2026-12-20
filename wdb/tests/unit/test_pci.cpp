#include "doctest/doctest.h"

#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <string>

#include "common/pci.h"
#include "test_util.h"

using namespace wdb;

TEST_CASE("pci: parse_bdf") {
    auto a = parse_bdf("0000:03:00.0");
    REQUIRE(a);
    CHECK(bdf_matches(*a, 0, 3, 0, 0));
    auto b = parse_bdf("  0a:1f.7 ");
    REQUIRE(b);
    CHECK(bdf_matches(*b, 0, 0x0a, 0x1f, 7));
    auto c = parse_bdf("0001:AB:02.1");
    REQUIRE(c);
    CHECK(bdf_matches(*c, 1, 0xab, 2, 1));
    CHECK(format_bdf(*b) == "0000:0a:1f.7");

    CHECK_FALSE(parse_bdf(""));
    CHECK_FALSE(parse_bdf("03:00"));
    CHECK_FALSE(parse_bdf("03:20.0"));   // device > 0x1f
    CHECK_FALSE(parse_bdf("03:00.8"));   // function > 7
    CHECK_FALSE(parse_bdf("zz:00.0"));
    CHECK_FALSE(parse_bdf("100:00.0"));  // bus > 0xff
    CHECK_FALSE(parse_bdf("10000:03:00.0"));  // domain > 0xffff
}

TEST_CASE("pci: bdf_matches distinguishes every field") {
    Bdf b{0, 3, 0, 0};
    CHECK(bdf_matches(b, 0, 3, 0, 0));
    CHECK_FALSE(bdf_matches(b, 1, 3, 0, 0));
    CHECK_FALSE(bdf_matches(b, 0, 4, 0, 0));
    CHECK_FALSE(bdf_matches(b, 0, 3, 1, 0));
    CHECK_FALSE(bdf_matches(b, 0, 3, 0, 1));
}

namespace {

std::string g_root;

void put(const std::string& rel, const std::string& content) {
    std::string path = g_root + "/" + rel;
    for (size_t i = g_root.size() + 1; i < path.size(); ++i) {
        if (path[i] == '/') mkdir(path.substr(0, i).c_str(), 0755);
    }
    FILE* f = std::fopen(path.c_str(), "w");
    REQUIRE(f);
    std::fputs(content.c_str(), f);
    std::fclose(f);
}

void put_sized(const std::string& rel, long size) {
    put(rel, "");
    REQUIRE(truncate((g_root + "/" + rel).c_str(), size) == 0);
}

void rm_rf(const std::string& p) {
    if (DIR* d = opendir(p.c_str())) {
        while (dirent* e = readdir(d)) {
            std::string n = e->d_name;
            if (n == "." || n == "..") continue;
            std::string c = p + "/" + n;
            struct stat sb{};
            if (lstat(c.c_str(), &sb) == 0 && S_ISDIR(sb.st_mode)) rm_rf(c);
            else unlink(c.c_str());
        }
        closedir(d);
        rmdir(p.c_str());
    }
}

struct FakeSysfs {
    FakeSysfs() {
        const char* tmp = std::getenv("TMPDIR");
        std::string t = std::string(tmp && *tmp ? tmp : "/tmp") + "/wdb-pci-test-XXXXXX";
        std::vector<char> buf(t.begin(), t.end());
        buf.push_back(0);
        REQUIRE(mkdtemp(buf.data()));
        g_root = buf.data();
        const std::string d = "bus/pci/devices/";
        // GPU 0000:03:00.0: AMD, not boot VGA, resizable BAR
        put(d + "0000:03:00.0/class", "0x030000\n");
        put(d + "0000:03:00.0/vendor", "0x1002\n");
        put(d + "0000:03:00.0/device", "0x7550\n");
        put(d + "0000:03:00.0/boot_vga", "0\n");
        put(d + "0000:03:00.0/current_link_speed", "16.0 GT/s PCIe\n");
        put(d + "0000:03:00.0/max_link_speed", "32.0 GT/s PCIe\n");
        put(d + "0000:03:00.0/current_link_width", "16\n");
        put(d + "0000:03:00.0/max_link_width", "16\n");
        put_sized(d + "0000:03:00.0/resource0", 16L << 30);
        put_sized(d + "0000:03:00.0/resource2", 2L << 20);
        put_sized(d + "0000:03:00.0/resource1", 0);
        put(d + "0000:03:00.0/drm/card1/dummy", "");
        put(d + "0000:03:00.0/drm/renderD128/dummy", "");
        put(d + "0000:03:00.0/drm/card1/card1-DP-1/status", "connected\n");
        put(d + "0000:03:00.0/drm/card1/card1-DP-2/status", "connected\n");
        put(d + "0000:03:00.0/drm/card1/card1-HDMI-A-1/status", "disconnected\n");
        put(d + "0000:03:00.0/drm/card1/card1-DP-3/status", "unknown\n");
        // GPU 0000:0a:00.0: boot VGA, no extras
        put(d + "0000:0a:00.0/class", "0x038000\n");
        put(d + "0000:0a:00.0/vendor", "0x1002\n");
        put(d + "0000:0a:00.0/device", "0x7550\n");
        put(d + "0000:0a:00.0/boot_vga", "1\n");
        // Non-GPU: audio (0x04) and bridge (0x06)
        put(d + "0000:03:00.1/class", "0x040300\n");
        put(d + "0000:00:01.0/class", "0x060400\n");
    }
    ~FakeSysfs() { rm_rf(g_root); }
};

}  // namespace

TEST_CASE("pci: enumerate against fake sysfs") {
    FakeSysfs fs;
    auto gpus = enumerate_gpus(g_root);
    REQUIRE(gpus.size() == 2);
    const PciGpu& a = gpus[0];
    CHECK(a.bdf == "0000:03:00.0");
    CHECK(bdf_matches(a.addr, 0, 3, 0, 0));
    CHECK(a.vendor == 0x1002);
    CHECK(a.device == 0x7550);
    CHECK(a.class_code == 0x030000);
    CHECK_FALSE(a.boot_vga);
    CHECK(a.link_speed_cur == "16.0 GT/s PCIe");
    CHECK(a.link_speed_max == "32.0 GT/s PCIe");
    CHECK(a.link_width_cur == 16);
    CHECK(a.link_width_max == 16);
    REQUIRE(a.bar_sizes.size() == 2);  // resource1 is empty, skipped
    CHECK(a.bar_index[0] == 0);
    CHECK(a.bar_sizes[0] == (16ull << 30));
    CHECK(a.bar_index[1] == 2);
    CHECK(a.bar_sizes[1] == (2ull << 20));
    CHECK(a.render_node == "/dev/dri/renderD128");

    const PciGpu& b = gpus[1];
    CHECK(b.bdf == "0000:0a:00.0");
    CHECK(b.boot_vga);
    CHECK(b.class_code == 0x038000);
    CHECK(b.link_width_cur == 0);
    CHECK(b.bar_sizes.empty());
    CHECK(b.render_node.empty());
}

TEST_CASE("pci: link widths that are not small decimal numbers read as 0 (unreadable)") {
    FakeSysfs fs;
    const std::string d = "bus/pci/devices/0000:0b:00.0/";
    put(d + "class", "0x030000\n");
    put(d + "current_link_width", "99999999999999999999999\n");  // atoi: undefined behaviour
    put(d + "max_link_width", "-4\n");
    auto gpus = enumerate_gpus(g_root);
    REQUIRE(gpus.size() == 3);
    CHECK(gpus[2].bdf == "0000:0b:00.0");
    CHECK(gpus[2].link_width_cur == 0);
    CHECK(gpus[2].link_width_max == 0);
}

namespace {
// A real-sysfs-shaped tree: bus/pci/devices/<bdf> are symlinks into devices/pci0000:00/<root port>/.../<bdf>.
void link_dev(const std::string& real_rel, const std::string& bdf) {
    put("bus/pci/devices/.keep", "");
    std::string target = g_root + "/" + real_rel;
    REQUIRE(symlink(target.c_str(), (g_root + "/bus/pci/devices/" + bdf).c_str()) == 0);
}
void link_files(const std::string& rel, const char* speed, const char* width) {
    put(rel + "/current_link_speed", std::string(speed) + "\n");
    put(rel + "/current_link_width", std::string(width) + "\n");
}
}  // namespace

TEST_CASE("pci: link path of an RX 9070 XT behind its own switch in an x8 slot reads x8, not the endpoint's x16") {
    FakeSysfs fs;
    const std::string rp = "devices/pci0000:00/0000:00:01.1";
    const std::string up = rp + "/0000:01:00.0", dn = up + "/0000:02:00.0", ep = dn + "/0000:03:00.0";
    link_files(rp, "32.0 GT/s PCIe", "8");    // root port: the slot link, bifurcated x8
    link_files(up, "32.0 GT/s PCIe", "8");    // 1002:1478 upstream switch port: same link seen from below
    link_files(dn, "32.0 GT/s PCIe", "16");   // 1002:1479 downstream port: the internal hop
    link_files(ep, "32.0 GT/s PCIe", "16");   // the GPU endpoint
    put(ep + "/class", "0x030000\n");
    put(ep + "/vendor", "0x1002\n");
    put(ep + "/device", "0x7550\n");
    link_dev(ep, "0000:13:00.0");  // name it apart from the fixture's plain directories
    auto gpus = enumerate_gpus(g_root);
    const PciGpu* g = select_gpu(gpus, "0000:13:00.0");
    REQUIRE(g);
    CHECK(g->link_width_cur == 16);
    CHECK(g->path_link_width_cur == 8);
    CHECK(g->path_narrowest_bdf == "0000:00:01.1");
    CHECK(g->path_link_speed_cur == "32.0 GT/s PCIe");
    CHECK(g->path_hops == 3);
    CHECK(describe(*g).find("path_link=32.0 GT/s PCIe x8") != std::string::npos);
}

TEST_CASE("pci: link path of a card directly on a root port, and a slow hop above a wide one") {
    FakeSysfs fs;
    const std::string rp = "devices/pci0000:00/0000:00:03.1", ep = rp + "/0000:05:00.0";
    link_files(rp, "16.0 GT/s PCIe", "16");
    link_files(ep, "16.0 GT/s PCIe", "16");
    put(ep + "/class", "0x030000\n");
    link_dev(ep, "0000:15:00.0");
    // Second card: endpoint Gen5 x16, root port idle at Gen1 x16 (link power state): the slowest speed is the root's.
    const std::string rp2 = "devices/pci0000:00/0000:00:01.2", up2 = rp2 + "/0000:06:00.0", ep2 = up2 + "/0000:07:00.0";
    link_files(rp2, "2.5 GT/s PCIe", "16");
    put(up2 + "/class", "0x060400\n");  // a hop with no link files: skipped
    link_files(ep2, "32.0 GT/s PCIe", "16");
    put(ep2 + "/class", "0x030000\n");
    link_dev(ep2, "0000:17:00.0");
    auto gpus = enumerate_gpus(g_root);
    const PciGpu* g = select_gpu(gpus, "0000:15:00.0");
    REQUIRE(g);
    CHECK(g->path_link_width_cur == 16);
    CHECK(g->path_link_speed_cur == "16.0 GT/s PCIe");
    CHECK(g->path_hops == 1);
    const PciGpu* g2 = select_gpu(gpus, "0000:17:00.0");
    REQUIRE(g2);
    CHECK(g2->path_link_speed_cur == "2.5 GT/s PCIe");
    CHECK(g2->path_slowest_bdf == "0000:00:01.2");
    CHECK(g2->path_hops == 1);
    // The fixture's plain (non-symlinked) device: no parents that are PCI addresses, so the path is the endpoint.
    const PciGpu* p = select_gpu(gpus, "0000:03:00.0");
    REQUIRE(p);
    CHECK(p->path_hops == 0);
    CHECK(p->path_link_width_cur == 16);
    CHECK(p->path_link_speed_cur == "16.0 GT/s PCIe");
    CHECK(link_speed_gts("32.0 GT/s PCIe") == 32.0);
    CHECK(link_speed_gts("Unknown") == 0);
}

TEST_CASE("pci: connected connectors per card (ruling 53)") {
    FakeSysfs fs;
    auto gpus = enumerate_gpus(g_root);
    REQUIRE(gpus.size() == 2);
    CHECK(gpus[0].connectors == 2);  // two connected, one disconnected, one unknown, the renderD128 node is not a card
    CHECK(gpus[1].connectors == 0);  // no drm directory
}

TEST_CASE("pci: select_gpu") {
    FakeSysfs fs;
    auto gpus = enumerate_gpus(g_root);
    REQUIRE(gpus.size() == 2);
    CHECK(select_gpu(gpus, "")->bdf == "0000:0a:00.0");  // default = boot_vga
    CHECK(select_gpu(gpus, "03:00.0")->bdf == "0000:03:00.0");
    CHECK(select_gpu(gpus, "0000:0a:00.0")->bdf == "0000:0a:00.0");
    CHECK(select_gpu(gpus, "05:00.0") == nullptr);
    CHECK(select_gpu(gpus, "garbage") == nullptr);
    CHECK(select_gpu({}, "") == nullptr);
}

TEST_CASE("pci: missing sysfs root yields no devices") {
    CHECK(enumerate_gpus("/nonexistent-wdb-root").empty());
}

TEST_CASE("pci: real sysfs enumeration does not crash" * WDB_LINUX_ONLY) {
    auto gpus = enumerate_gpus("/sys");  // container may have none; only checks robustness
    for (const auto& g : gpus) CHECK_FALSE(g.bdf.empty());
}
