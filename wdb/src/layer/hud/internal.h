// WDB HUD: what the sampler (sampler.cpp) and the drawing side (render.cpp) share. Not part of the layer's interface.
#pragma once

#include <cstdint>
#include <vector>

#include "layer/dispatch.h"
#include "layer/hud/layout.h"

namespace wdb::hud::detail {

constexpr uint32_t kRing = 256;  // present timestamps and present-path costs per device

// vkCreateDevice (from on_device_created, before the device enters the sampler's registry): makes dev.hud.
void render_device_created(InstanceData& inst, DeviceData& dev, const VkDeviceCreateInfo* ci);
// vkDestroyDevice (from on_device_destroying, after the device left the registry): frees dev.hud and everything in it.
void render_device_destroying(DeviceData& dev);

// What the sampler copies from a device's drawing state, under the registry mutex (copies only).
struct RenderSnap {
    bool has = false;
    uint64_t frames[kRing] = {};  // present timestamps (CLOCK_MONOTONIC ns; 0 = unused)
    std::vector<uint32_t> cost;   // present-path costs (ns) since the previous snapshot (`*cursor`), the submit included
    std::vector<uint32_t> submit; // of which the driver's vkQueueSubmit (same index)
    uint32_t drawing = 0;         // swapchains with an overlay
};
void render_snapshot(const HudDev* h, uint32_t* cursor, RenderSnap* out);
// The sampler (the only writer) publishes a new batch: double buffer plus seqlock; the present path copies it.
void render_publish(HudDev* h, const layout::Batch& b);

// The AFR frame-owner ring (note_frame_owner), copied by the sampler: relaxed loads, no lock. An entry claimed but not
// yet written when the copy was taken keeps its previous lap and layout::strip_from_ring shows no frame for it.
struct OwnerSnap {
    uint64_t total = 0;                   // frames recorded (the ring's claim counter)
    uint16_t ring[layout::kOwnerRing] = {};  // layout::owner_entry values
};
void owner_snapshot(OwnerSnap* out);

}  // namespace wdb::hud::detail
