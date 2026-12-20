// libFuzzer harness: PCI addresses and sysfs text (src/common/pci.cpp). parse_bdf / format_bdf / select_gpu on the
// input as a string (WDB_GPU_A, WDB_GPU_B, a drm-pdev value), then enumerate_gpus over a fake sysfs tree whose one device
// is made from the input: fields separated by '\0' are, in order, the device directory name, class, vendor, device,
// boot_vga, current_link_speed, current_link_width, max_link_width, and the name of an entry under drm/.
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>
#include <vector>

#include "common/pci.h"

namespace {

std::string g_root;  // <tmp>/sysfs, made once

void rm_rf(const std::string& p) {
    struct stat sb{};
    if (lstat(p.c_str(), &sb) != 0) return;
    if (S_ISDIR(sb.st_mode)) {
        if (DIR* d = opendir(p.c_str())) {
            std::vector<std::string> names;
            while (dirent* e = readdir(d)) {
                const std::string n = e->d_name;
                if (n != "." && n != "..") names.push_back(n);
            }
            closedir(d);
            for (const std::string& n : names) rm_rf(p + "/" + n);
        }
        rmdir(p.c_str());
    } else {
        unlink(p.c_str());
    }
}

bool safe_name(const std::string& n) {
    if (n.empty() || n.size() > 64 || n == "." || n == "..") return false;
    for (char c : n) {
        if (c == '/' || c == '\0') return false;
    }
    return true;
}

void put(const std::string& path, const std::string& content) {
    if (FILE* f = std::fopen(path.c_str(), "wb")) {
        std::fwrite(content.data(), 1, content.size(), f);
        std::fclose(f);
    }
}

}  // namespace

extern "C" int LLVMFuzzerInitialize(int*, char***) {
    const char* tmp = std::getenv("TMPDIR");
    std::string t = std::string(tmp && *tmp ? tmp : "/tmp") + "/wdb-fuzz-pci-XXXXXX";
    std::vector<char> buf(t.begin(), t.end());
    buf.push_back('\0');
    if (!mkdtemp(buf.data())) std::abort();
    g_root = std::string(buf.data()) + "/sysfs";
    mkdir(g_root.c_str(), 0700);
    mkdir((g_root + "/bus").c_str(), 0700);
    mkdir((g_root + "/bus/pci").c_str(), 0700);
    mkdir((g_root + "/bus/pci/devices").c_str(), 0700);
    return 0;
}

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    const std::string in(reinterpret_cast<const char*>(data), size);

    // ---- strings ----
    if (std::optional<wdb::Bdf> b = wdb::parse_bdf(in)) {
        const std::string f = wdb::format_bdf(*b);
        std::optional<wdb::Bdf> again = wdb::parse_bdf(f);
        if (!again || !(*again == *b)) std::abort();  // format_bdf output always parses back to the same address
        if (b->domain < 0 || b->domain > 0xffff || b->bus < 0 || b->bus > 0xff || b->device < 0 || b->device > 0x1f || b->function < 0 ||
            b->function > 7)
            std::abort();
    }

    // ---- fake sysfs ----
    std::vector<std::string> fld;
    size_t i = 0;
    while (i <= in.size() && fld.size() < 9) {
        size_t j = in.find('\0', i);
        if (j == std::string::npos) j = in.size();
        fld.push_back(in.substr(i, j - i));
        i = j + 1;
    }
    fld.resize(9);
    const std::string devs = g_root + "/bus/pci/devices";
    const std::string name = safe_name(fld[0]) ? fld[0] : "0000:03:00.0";
    const std::string dir = devs + "/" + name;
    mkdir(dir.c_str(), 0700);
    put(dir + "/class", fld[1].empty() ? "0x030000\n" : fld[1]);
    put(dir + "/vendor", fld[2]);
    put(dir + "/device", fld[3]);
    put(dir + "/boot_vga", fld[4]);
    put(dir + "/current_link_speed", fld[5]);
    put(dir + "/current_link_width", fld[6]);
    put(dir + "/max_link_width", fld[7]);
    put(dir + "/resource0", fld[8]);
    if (safe_name(fld[8])) {
        mkdir((dir + "/drm").c_str(), 0700);
        mkdir((dir + "/drm/" + fld[8]).c_str(), 0700);
    }
    const std::vector<wdb::PciGpu> gpus = wdb::enumerate_gpus(g_root);
    for (const wdb::PciGpu& g : gpus) (void)wdb::describe(g);
    (void)wdb::select_gpu(gpus, "");
    (void)wdb::select_gpu(gpus, in);
    (void)wdb::select_gpu(gpus, name);
    rm_rf(dir);
    return 0;
}
