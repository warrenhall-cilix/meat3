// Compiled SPIR-V for the probe shaders (see shaders/*.comp, shaders/build.sh).
#pragma once

#include <cstddef>
#include <cstdint>

namespace wdbt {

struct Spirv {
    const uint32_t* data;
    size_t bytes;
};

Spirv spv_bda_read();  // push constants {u64 src, u64 dst, u32 nwords, pad}: dst[0..2] = src words first/middle/last
Spirv spv_bw_read();   // push constants {u64 src, u64 dst, u32 n_uvec4, pad}; local_size_x = 256

constexpr uint32_t kShaderPcBytes = 24;
struct ShaderPc {
    uint64_t src, dst;
    uint32_t n, pad;
};
static_assert(sizeof(ShaderPc) == kShaderPcBytes, "push constant layout");

}  // namespace wdbt
