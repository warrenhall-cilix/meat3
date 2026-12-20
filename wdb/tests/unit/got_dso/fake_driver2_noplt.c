// See fake_driver2.c. Built -fno-plt: the call to amdgpu_device_initialize2 loads its target from a GLOB_DAT slot in .got.
#include "fake_drm.h"

GOT_EXPORT int fake_driver2_init2(int fd, int dedup) {
    uint32_t major = 0, minor = 0;
    void* dev = 0;
    int r = amdgpu_device_initialize2(fd, dedup != 0, &major, &minor, &dev);
    return r == 0 ? amdgpu_device_get_fd(dev) : -1;
}
