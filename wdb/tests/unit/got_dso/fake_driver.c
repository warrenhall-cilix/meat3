// Test support for WP12 (tests/unit/test_got.cpp): a fake driver standing in for RADV's winsys. It calls
// amdgpu_device_initialize from the fake libdrm (fake_drm.c) through its own GOT, as ac_drm_device_initialize does, so
// IsoWindow::open(handle of this DSO) finds, patches and restores that slot.
#include "fake_drm.h"

GOT_EXPORT int fake_driver_init(int fd) {
    uint32_t major = 0, minor = 0;
    void* dev = 0;
    int r = amdgpu_device_initialize(fd, &major, &minor, &dev);
    return r == 0 ? amdgpu_device_get_fd(dev) : -1;
}
