// Test support for WP12 (tests/unit/test_got.cpp): the "provider" DSO, standing in for libdrm_amdgpu. It exports the
// symbol the importer DSOs call through their GOT, like RADV calling amdgpu_device_initialize. The replacement below
// stands in for the hook the GOT slot is redirected to.
#include "provider.h"

int got_provider_fn(int x) { return x + 1; }        // the "original" (like amdgpu_device_initialize)
int got_provider_fn2(int x) { return x + 2; }       // a second import, for the two-symbol case
int got_provider_replacement(int x) { return -x; }  // the "hook" the slot is redirected to in the patch test
