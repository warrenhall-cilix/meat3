// Test support for WP12 (tests/unit/test_got.cpp): a fake libdrm_amdgpu exporting amdgpu_device_initialize,
// amdgpu_device_initialize2 and amdgpu_device_get_fd, so IsoWindow::open/close can run against a fake driver (fake_driver.c)
// exactly as against RADV. The handle is a pointer to a per-thread record holding the fd it was created for, and the dedup
// argument of the last call is per thread too, so tests that call from several threads at once read their own; the call
// counters are atomic and process-wide.
#include "fake_drm.h"

struct fake_dev {
    int fd;
};
static _Thread_local struct fake_dev g_dev;
static _Thread_local int g_last_dedup = -1;
static int g_init_calls, g_init2_calls;  // __atomic builtins only

GOT_EXPORT int amdgpu_device_initialize(int fd, uint32_t* major, uint32_t* minor, void** dev) {
    __atomic_fetch_add(&g_init_calls, 1, __ATOMIC_RELAXED);
    g_last_dedup = 1;
    g_dev.fd = fd;
    if (major) *major = 3;
    if (minor) *minor = 0;
    if (dev) *dev = &g_dev;
    return 0;
}

GOT_EXPORT int amdgpu_device_initialize2(int fd, bool dedup, uint32_t* major, uint32_t* minor, void** dev) {
    __atomic_fetch_add(&g_init2_calls, 1, __ATOMIC_RELAXED);
    g_last_dedup = dedup ? 1 : 0;
    g_dev.fd = fd;
    if (major) *major = 3;
    if (minor) *minor = 0;
    if (dev) *dev = &g_dev;
    return 0;
}

GOT_EXPORT int amdgpu_device_get_fd(void* dev) { return dev ? ((struct fake_dev*)dev)->fd : -1; }

GOT_EXPORT int fake_drm_init_calls(void) { return __atomic_load_n(&g_init_calls, __ATOMIC_RELAXED); }
GOT_EXPORT int fake_drm_init2_calls(void) { return __atomic_load_n(&g_init2_calls, __ATOMIC_RELAXED); }
GOT_EXPORT int fake_drm_last_dedup(void) { return g_last_dedup; }
GOT_EXPORT void fake_drm_reset(void) {
    __atomic_store_n(&g_init_calls, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_init2_calls, 0, __ATOMIC_RELAXED);
    g_last_dedup = -1;
}
