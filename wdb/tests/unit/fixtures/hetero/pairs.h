// Chaos exec fixtures (docs/CHAOS_EXEC.md appendix A): memory types, queue families and identities of the two real pairs.
#pragma once

#include <vulkan/vulkan.h>

#include <vector>

#include "layer/mirror/hetero.h"
#include "layer/mirror/icd.h"

namespace fx {

using wdb::mirror::MemTypeId;
using wdb::mirror::hetero::QFam;

// A.1 (flags / heap)
inline std::vector<MemTypeId> mem_rtx5080() { return {{0x0, 1}, {0x1, 0}, {0x6, 1}, {0xe, 1}, {0x7, 0}}; }
inline std::vector<MemTypeId> mem_igpu() {
    return {{0x1, 1}, {0x1, 1}, {0x6, 0}, {0x7, 1}, {0x7, 1}, {0xe, 0}, {0xe, 0}, {0xc1, 1}, {0xc6, 0}, {0xc7, 1}, {0xce, 0}};
}
inline std::vector<MemTypeId> mem_rx9070xt() { return {{0x1, 1}, {0x1, 1}, {0x6, 0}, {0x7, 1}, {0x7, 1}, {0xe, 0}, {0xe, 0}}; }

constexpr VkQueueFlags G = VK_QUEUE_GRAPHICS_BIT, C = VK_QUEUE_COMPUTE_BIT, T = VK_QUEUE_TRANSFER_BIT, SB = VK_QUEUE_SPARSE_BINDING_BIT,
                       VD = VK_QUEUE_VIDEO_DECODE_BIT_KHR, VE = VK_QUEUE_VIDEO_ENCODE_BIT_KHR, OF = VK_QUEUE_OPTICAL_FLOW_BIT_NV;
inline QFam q(VkQueueFlags f, uint32_t n, uint32_t ts = 64) { return QFam{f, n, {1, 1, 1}, ts}; }
// A.2
inline std::vector<QFam> q_rtx5080() { return {q(G | C | T | SB, 16), q(T | SB, 2), q(C | T | SB, 8), q(T | SB | VD, 2), q(T | SB | VE, 2), q(T | SB | OF, 1)}; }
inline std::vector<QFam> q_igpu() { return {q(G | C | T | SB, 1), q(C | T | SB, 4), q(VD, 1, 0), q(VE, 1, 0), q(SB, 1, 0)}; }
inline std::vector<QFam> q_rx9070xt() { return q_igpu(); }

inline wdb::mirror::DeviceIdentity id(const char* name, uint32_t vendor, uint32_t device, uint32_t type, uint32_t driver_id, uint8_t drv_uuid,
                                      int bus) {
    wdb::mirror::DeviceIdentity d;
    d.name = name;
    d.vendor_id = vendor;
    d.device_id = device;
    d.device_type = type;
    d.has_driver = true;
    d.driver_id = driver_id;
    d.has_id = true;
    d.driver_uuid.fill(drv_uuid);
    d.device_uuid.fill(static_cast<uint8_t>(bus));
    d.has_pci = true;
    d.bdf = {0, bus, 0, 0};
    return d;
}
inline wdb::mirror::DeviceIdentity rtx5080() {
    return id("NVIDIA GeForce RTX 5080", 0x10de, 0x2c02, VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU, VK_DRIVER_ID_NVIDIA_PROPRIETARY, 0x5a, 0x01);
}
inline wdb::mirror::DeviceIdentity igpu_owner() {
    return id("AMD Ryzen 7 9800X3D (RADV RAPHAEL_MENDOCINO)", 0x1002, 0x13c0, VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU, VK_DRIVER_ID_MESA_RADV, 0x7f, 0x79);
}
inline wdb::mirror::DeviceIdentity rx9070xt() {
    return id("AMD Radeon RX 9070 XT (RADV GFX1201)", 0x1002, 0x7550, VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU, VK_DRIVER_ID_MESA_RADV, 0x7f, 0x03);
}
inline wdb::mirror::DeviceIdentity igpu_tester() {
    return id("AMD Ryzen 7 9800X3D (RADV RAPHAEL_MENDOCINO)", 0x1002, 0x13c0, VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU, VK_DRIVER_ID_MESA_RADV, 0x7f, 0x74);
}

}  // namespace fx
