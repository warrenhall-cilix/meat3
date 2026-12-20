// Scenario bda_capture (ruling 32): the application itself enables bufferDeviceAddressCaptureReplay
// (WDB_SMOKE_CAPTURE_REPLAY=1) and does what a capture/replay tool does: "capture" an allocation and a buffer (their opaque
// capture addresses and the buffer's device address), free them, and "replay" them at those addresses. Requires the
// replayed buffer at the captured device address and a GPU fill of it to complete. Under the layer on one shared VA space,
// none of these addresses may reach device B (B is record-only for such an application).
#include <cstdio>
#include <cstring>

#include "scenarios.h"

namespace smoke {

namespace {

struct Captured {
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkBuffer buf = VK_NULL_HANDLE;
    uint64_t mem_addr = 0, buf_addr = 0;
    VkDeviceAddress dev_addr = 0;
};

constexpr VkDeviceSize kSize = 1u << 20;

// One buffer + its own allocation with capture/replay; mem_addr / buf_addr != 0: replayed at those addresses.
Captured make(Ctx& c, uint64_t mem_addr, uint64_t buf_addr) {
    Captured o;
    auto bi = sinit<VkBufferCreateInfo>(VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO);
    auto boi = sinit<VkBufferOpaqueCaptureAddressCreateInfo>(VK_STRUCTURE_TYPE_BUFFER_OPAQUE_CAPTURE_ADDRESS_CREATE_INFO);
    boi.opaqueCaptureAddress = buf_addr;
    if (buf_addr) bi.pNext = &boi;
    bi.flags = VK_BUFFER_CREATE_DEVICE_ADDRESS_CAPTURE_REPLAY_BIT;
    bi.size = kSize;
    bi.usage = VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VKCHK(vk.CreateBuffer(c.dev, &bi, nullptr, &o.buf));
    VkMemoryRequirements req{};
    vk.GetBufferMemoryRequirements(c.dev, o.buf, &req);
    int t = c.find_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
    if (t < 0) t = c.find_type(req.memoryTypeBits, 0, 0);
    if (t < 0) throw Fail("bda_capture: no memory type for the buffer");
    auto fl = sinit<VkMemoryAllocateFlagsInfo>(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO);
    fl.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT | VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_CAPTURE_REPLAY_BIT;
    auto moi = sinit<VkMemoryOpaqueCaptureAddressAllocateInfo>(VK_STRUCTURE_TYPE_MEMORY_OPAQUE_CAPTURE_ADDRESS_ALLOCATE_INFO);
    moi.opaqueCaptureAddress = mem_addr;
    if (mem_addr) fl.pNext = &moi;
    auto ai = sinit<VkMemoryAllocateInfo>(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);
    ai.pNext = &fl;
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = static_cast<uint32_t>(t);
    const VkResult r = vk.AllocateMemory(c.dev, &ai, nullptr, &o.mem);
    if (r != VK_SUCCESS) {
        vk.DestroyBuffer(c.dev, o.buf, nullptr);
        throw VkError(r, mem_addr ? "vkAllocateMemory at the captured address" : "vkAllocateMemory with capture/replay");
    }
    VKCHK(vk.BindBufferMemory(c.dev, o.buf, o.mem, 0));
    auto mi = sinit<VkDeviceMemoryOpaqueCaptureAddressInfo>(VK_STRUCTURE_TYPE_DEVICE_MEMORY_OPAQUE_CAPTURE_ADDRESS_INFO);
    mi.memory = o.mem;
    o.mem_addr = vk.GetDeviceMemoryOpaqueCaptureAddress(c.dev, &mi);
    auto bai = sinit<VkBufferDeviceAddressInfo>(VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO);
    bai.buffer = o.buf;
    o.buf_addr = vk.GetBufferOpaqueCaptureAddress(c.dev, &bai);
    o.dev_addr = vk.GetBufferDeviceAddress(c.dev, &bai);
    return o;
}

void destroy(Ctx& c, Captured& o) {
    if (o.buf) vk.DestroyBuffer(c.dev, o.buf, nullptr);
    if (o.mem) vk.FreeMemory(c.dev, o.mem, nullptr);
    o = Captured{};
}

}  // namespace

void sc_bda_capture(Ctx& c) {
    if (!c.caps.bda_replay) throw Skip("bufferDeviceAddressCaptureReplay not enabled (WDB_SMOKE_CAPTURE_REPLAY=1 and a device that has it)");
    if (!vk.GetBufferOpaqueCaptureAddress || !vk.GetDeviceMemoryOpaqueCaptureAddress || !vk.GetBufferDeviceAddress)
        throw Skip("the capture/replay entry points are missing (Vulkan 1.2 device needed)");

    set_stage("bda_capture: capture");
    Captured cap = make(c, 0, 0);
    const uint64_t mem_addr = cap.mem_addr, buf_addr = cap.buf_addr;
    const VkDeviceAddress dev_addr = cap.dev_addr;
    // A buffer's opaque capture address may be 0 (NVIDIA 615: the buffer's address comes from its allocation; the replay then
    // passes no VkBufferOpaqueCaptureAddressCreateInfo). The allocation's and the device address may not.
    if (!mem_addr || !dev_addr) {
        destroy(c, cap);
        throw Fail("bda_capture: a capture address is 0");
    }
    destroy(c, cap);

    set_stage("bda_capture: replay at the captured addresses");
    Captured rep = make(c, mem_addr, buf_addr);
    const VkDeviceAddress got = rep.dev_addr;
    std::printf("BDA_CAPTURE mem=0x%llx buf=0x%llx dev=0x%llx replayed_dev=0x%llx\n", static_cast<unsigned long long>(mem_addr),
                static_cast<unsigned long long>(buf_addr), static_cast<unsigned long long>(dev_addr), static_cast<unsigned long long>(got));
    if (got != dev_addr) {
        destroy(c, rep);
        throw Fail("bda_capture: the replayed buffer is not at the captured device address");
    }

    set_stage("bda_capture: GPU fill of the replayed buffer");
    VkCommandBuffer cb = c.alloc_cb(c.Q());
    c.begin(cb);
    vk.CmdFillBuffer(cb, rep.buf, 0, kSize, 0x5a5a5a5au);
    c.end(cb);
    try {
        c.submit_wait(cb, "bda_capture fill");
    } catch (...) {
        destroy(c, rep);
        throw;
    }
    destroy(c, rep);
}

}  // namespace smoke
