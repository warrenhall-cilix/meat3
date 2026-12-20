// See fake_drm.c.
#pragma once
#include <stdbool.h>
#include <stdint.h>

#include "provider.h"  // GOT_EXPORT

#ifdef __cplusplus
extern "C" {
#endif
// The three libdrm_amdgpu entry points IsoWindow resolves, with libdrm's signatures (the handle as void*).
GOT_EXPORT int amdgpu_device_initialize(int fd, uint32_t* major, uint32_t* minor, void** dev);
GOT_EXPORT int amdgpu_device_initialize2(int fd, bool dedup, uint32_t* major, uint32_t* minor, void** dev);
GOT_EXPORT int amdgpu_device_get_fd(void* dev);
// What the fake saw: calls per entry point and the dedup argument of the last call (1 for amdgpu_device_initialize).
GOT_EXPORT int fake_drm_init_calls(void);
GOT_EXPORT int fake_drm_init2_calls(void);
GOT_EXPORT int fake_drm_last_dedup(void);
GOT_EXPORT void fake_drm_reset(void);
#ifdef __cplusplus
}
#endif
