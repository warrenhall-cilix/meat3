// Test support for WP12 (tests/unit/test_got.cpp): an "importer" DSO, standing in for RADV's amdgpu winsys. It calls
// got_provider_fn (and got_provider_fn2) from the provider DSO through its own GOT, so test_got can find and patch that
// slot. The same source is built into several variants with different flags (lazy, -z now -z relro, -fno-plt, Arch's
// flags; see CMakeLists.txt); the relocation type and placement of the slot differ between them, which is exactly what
// scan_got must handle.
#include "provider.h"

GOT_EXPORT int importer_call(int x) { return got_provider_fn(x); }
GOT_EXPORT int importer_call2(int x) { return got_provider_fn2(x); }

// A pointer to a local function in writable data: a relative relocation, so the archlike variant
// (-z pack-relative-relocs) has a DT_RELR table next to its GLOB_DAT, as a real Arch build does.
static int importer_local(int x) { return x; }
GOT_EXPORT int (*importer_local_ptr)(int) = importer_local;
