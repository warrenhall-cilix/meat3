// PCI GPU discovery via sysfs, and PCI address (BDF) helpers.
// No Vulkan headers here: bus-info fields are passed as plain ints.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace wdb {

struct Bdf {
    int domain = 0;
    int bus = 0;
    int device = 0;
    int function = 0;
    bool operator==(const Bdf& o) const {
        return domain == o.domain && bus == o.bus && device == o.device && function == o.function;
    }
};

// "0000:03:00.0" or "03:00.0" (domain 0); hex, surrounding whitespace ignored.
std::optional<Bdf> parse_bdf(std::string_view s);
std::string format_bdf(const Bdf& b);  // "0000:03:00.0"
// Compare against VkPhysicalDevicePCIBusInfoPropertiesEXT::{pciDomain,pciBus,pciDevice,pciFunction}.
bool bdf_matches(const Bdf& b, int domain, int bus, int device, int function);

struct PciGpu {
    std::string bdf;  // as named in sysfs, e.g. "0000:03:00.0"
    Bdf addr;
    uint32_t vendor = 0;
    uint32_t device = 0;
    uint32_t class_code = 0;                // 0x03xxxx
    bool boot_vga = false;
    int connectors = 0;                     // connected DRM connectors: <bdf>/drm/cardN/cardN-*/status == "connected" (the card that drives displays)
    std::string link_speed_cur, link_speed_max;  // e.g. "16.0 GT/s PCIe"; "" if unreadable
    int link_width_cur = 0, link_width_max = 0;  // 0 if unreadable
    std::vector<uint64_t> bar_sizes;        // size in bytes of resource0..5 files that exist and are non-empty (index = BAR)
    std::vector<int> bar_index;             // parallel to bar_sizes
    std::string render_node;                // "/dev/dri/renderD128" or ""
    // The PCIe path from the card up to its root port (sysfs parent chain of the device's real directory). The
    // endpoint's own link (link_*_cur above) is the card's internal hop when it sits behind its own switch (the
    // RX 9070 XT: endpoint 03:00.0 under 1002:1479 / 1002:1478): it reads x16 in an x8 slot. The path figures are
    // the narrowest width and the slowest current speed over every link on the path (each device's current_link_*
    // names the link to its upstream port; the root port's names the slot link). Equal to the endpoint's link when
    // the card sits directly on a root port; equal to it too when the parent chain cannot be resolved (path_hops=0).
    std::string path_link_speed_cur;  // slowest current speed on the path ("" if unreadable)
    int path_link_width_cur = 0;      // narrowest current width on the path (0 if unreadable)
    std::string path_narrowest_bdf;   // the device whose link is the narrowest (topmost when tied, so the root port names the slot; "" if unknown)
    std::string path_slowest_bdf;     // the device whose link is the slowest (topmost when tied)
    int path_hops = 0;                // links read above the endpoint (0 = endpoint only)
};

// Parses "32.0 GT/s PCIe" -> 32.0; 0 when unreadable.
double link_speed_gts(const std::string& s);
// Walks from `device_dir` (a real sysfs device directory, symlinks allowed) up its parents while their names are PCI
// addresses, and fills g's path_* fields (the endpoint itself included). Exposed for tests.
void scan_link_path(const std::string& device_dir, PciGpu* g);

// Lists display-class (0x03xxxx) devices under <sysfs_root>/bus/pci/devices, sorted by BDF.
std::vector<PciGpu> enumerate_gpus(const std::string& sysfs_root = "/sys");

// Selects by spec ("" = the boot_vga device, else the first device). nullptr if the spec is
// malformed or matches nothing.
const PciGpu* select_gpu(const std::vector<PciGpu>& gpus, const std::string& spec);

std::string describe(const PciGpu& g);  // one-line summary for logs

void log_gpus(const std::vector<PciGpu>& gpus);

}  // namespace wdb
