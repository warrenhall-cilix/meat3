// Test support for WP12 (tests/unit/test_got.cpp): a second fake driver with two GOT slots of different kinds. This file
// calls amdgpu_device_initialize through the PLT (a JUMP_SLOT in writable .got.plt: the library links -z lazy -z relro);
// fake_driver2_noplt.c is built -fno-plt and calls amdgpu_device_initialize2 through .got (a GLOB_DAT inside RELRO).
#include "fake_drm.h"

GOT_EXPORT int fake_driver2_init(int fd) {
    uint32_t major = 0, minor = 0;
    void* dev = 0;
    int r = amdgpu_device_initialize(fd, &major, &minor, &dev);
    return r == 0 ? amdgpu_device_get_fd(dev) : -1;
}
