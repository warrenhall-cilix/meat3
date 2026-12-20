// Mirror mode, minimal SPIR-V reflection for the GPU-write detector (docs/DESIGN.md, WP11b): which storage descriptors
// (storage buffers, storage images and storage texel buffers) a shader module declares, and whether the module can write
// them. A storage descriptor is read-only when the variable is decorated NonWritable, or when every member of its block is
// (glslang puts `readonly` on the members). Everything else counts as writable.
//
// Reads only OpDecorate / OpMemberDecorate (Block, BufferBlock, NonWritable, DescriptorSet, Binding), the type
// declarations a descriptor variable's type goes through (pointer, array, runtime array, struct, image) and OpVariable.
// Module-wide, not per entry point: a variable another entry point writes counts as written (the safe direction).
// Pure and header-only (tests/unit/test_spirv_reflect.cpp); no dependency.
#pragma once

#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <vector>

namespace wdb::mirror::spirv {

inline constexpr uint32_t kMagic = 0x07230203u;
inline constexpr uint32_t kOpTypeImage = 25, kOpTypeArray = 28, kOpTypeRuntimeArray = 29, kOpTypeStruct = 30, kOpTypePointer = 32,
                          kOpVariable = 59, kOpDecorate = 71, kOpMemberDecorate = 72;
inline constexpr uint32_t kDecBlock = 2, kDecBufferBlock = 3, kDecNonWritable = 24, kDecBinding = 33, kDecDescriptorSet = 34;
inline constexpr uint32_t kScUniformConstant = 0, kScUniform = 2, kScStorageBuffer = 12;
inline constexpr uint32_t kDimBuffer = 5;  // OpTypeImage Dim: a texel buffer
inline constexpr uint32_t kMaxBound = 1u << 22;  // ids above this are refused (a module that large is not a shader)

struct StorageBinding {
    uint32_t set = 0, binding = 0;
    bool writable = true;
    bool image = false;  // storage image / storage texel buffer (else a storage buffer)
    bool texel = false;  // image: OpTypeImage Dim Buffer, a storage texel buffer (else a storage image: Dim 1D, 2D, 3D, Cube, Rect, SubpassData)
    bool array = false;  // the variable is a descriptor array (OpTypeArray / OpTypeRuntimeArray): indexed, maybe dynamically (diagnostics only)
};

// Stage 2b P5: does the module declare OpCapability `cap` (opcode 17)? The recon's kFlagPipeBda uses
// PhysicalStorageBufferAddresses. False for a malformed module.
inline constexpr uint32_t kOpCapability = 17, kCapPhysicalStorageBufferAddresses = 5347;
inline bool has_capability(const uint32_t* w, size_t n, uint32_t cap) {
    if (!w || n < 5 || w[0] != kMagic) return false;
    // Every OpCapability comes first in a module (the logical layout): stop at the first other instruction.
    for (size_t i = 5; i < n;) {
        const uint32_t wc = w[i] >> 16, op = w[i] & 0xffffu;
        if (wc == 0 || wc > n - i || op != kOpCapability) return false;
        if (wc >= 2 && w[i + 1] == cap) return true;
        i += wc;
    }
    return false;
}

// Appends the storage descriptors of a module to *out. false (nothing appended) for a malformed module.
//
// The module comes from the application and is not validated: an id may be declared several times as different kinds
// (a variable that is also a struct, a pointer that is also a variable), ids may be anything below the bound, and the
// bound may be far larger than the module. So every role keeps its own fields (a later declaration never turns a storage
// class or a member count into an id), every id is checked against the table before it is followed, and the table is
// sized by the largest id the module actually names (one pass first), not by the header's bound.
inline bool reflect_storage(const uint32_t* w, size_t n, std::vector<StorageBinding>* out) {
    if (!w || n < 5 || w[0] != kMagic || w[3] == 0 || w[3] > kMaxBound) return false;
    const uint32_t bound = w[3];
    // Pass 1: instruction framing and the largest id any instruction read below names (all must be below the bound).
    uint32_t max_id = 0;
    for (size_t i = 5; i < n;) {
        const uint32_t wc = w[i] >> 16, op = w[i] & 0xffffu;
        if (wc == 0 || wc > n - i) return false;
        const uint32_t* o = w + i + 1;
        const uint32_t no = wc - 1;
        uint32_t ids_named[2] = {0, 0};
        size_t k = 0;
        switch (op) {
            case kOpDecorate: if (no >= 2) ids_named[k++] = o[0]; break;
            case kOpMemberDecorate: if (no >= 3 && o[2] == kDecNonWritable) ids_named[k++] = o[0]; break;
            case kOpTypeStruct: if (no >= 1) ids_named[k++] = o[0]; break;
            case kOpTypePointer: if (no >= 3) { ids_named[k++] = o[0]; ids_named[k++] = o[2]; } break;
            case kOpTypeArray:
            case kOpTypeRuntimeArray: if (no >= 2) { ids_named[k++] = o[0]; ids_named[k++] = o[1]; } break;
            case kOpTypeImage: if (no >= 7) ids_named[k++] = o[0]; break;
            case kOpVariable: if (no >= 3) { ids_named[k++] = o[0]; ids_named[k++] = o[1]; } break;
            default: break;
        }
        for (size_t j = 0; j < k; ++j) {
            if (ids_named[j] >= bound) return false;
            if (ids_named[j] > max_id) max_id = ids_named[j];
        }
        i += wc;
    }
    enum : uint8_t { kNone, kStruct, kPointer, kArray, kImage };
    struct Id {
        uint8_t kind = kNone;  // the last type declaration of this id
        bool block = false, buffer_block = false, nonwritable = false, has_set = false, has_binding = false, storage_image = false, is_var = false;
        bool dim_buffer = false;    // image: Dim Buffer (a texel buffer)
        uint32_t members = 0;       // struct: member count
        uint32_t ptr_sc = 0;        // pointer: storage class
        uint32_t target = 0;        // pointer: pointee; array: element type (an id below the table size)
        uint32_t var_type = 0;      // variable: result type (an id below the table size)
        uint32_t var_sc = 0;        // variable: storage class
        uint32_t set = 0, binding = 0, nw_members = 0;
    };
    std::vector<Id> ids(static_cast<size_t>(max_id) + 1);
    std::vector<uint32_t> vars;
    // Pass 2: the facts. Framing and id ranges were checked by pass 1.
    for (size_t i = 5; i < n;) {
        const uint32_t wc = w[i] >> 16, op = w[i] & 0xffffu;
        const uint32_t* o = w + i + 1;  // operands
        const uint32_t no = wc - 1;
        switch (op) {
            case kOpDecorate:
                if (no >= 2) {
                    Id& t = ids[o[0]];
                    if (o[1] == kDecBlock) t.block = true;
                    else if (o[1] == kDecBufferBlock) t.buffer_block = true;
                    else if (o[1] == kDecNonWritable) t.nonwritable = true;
                    else if (o[1] == kDecDescriptorSet && no >= 3) {
                        t.has_set = true;
                        t.set = o[2];
                    } else if (o[1] == kDecBinding && no >= 3) {
                        t.has_binding = true;
                        t.binding = o[2];
                    }
                }
                break;
            case kOpMemberDecorate:
                if (no >= 3 && o[2] == kDecNonWritable) ++ids[o[0]].nw_members;
                break;
            case kOpTypeStruct:
                if (no >= 1) {
                    ids[o[0]].kind = kStruct;
                    ids[o[0]].members = no - 1;
                }
                break;
            case kOpTypePointer:
                if (no >= 3) {
                    ids[o[0]].kind = kPointer;
                    ids[o[0]].ptr_sc = o[1];
                    ids[o[0]].target = o[2];
                }
                break;
            case kOpTypeArray:
            case kOpTypeRuntimeArray:
                if (no >= 2) {
                    ids[o[0]].kind = kArray;
                    ids[o[0]].target = o[1];
                }
                break;
            case kOpTypeImage:
                if (no >= 7) {  // result, sampled type, dim, depth, arrayed, ms, sampled, format
                    ids[o[0]].kind = kImage;
                    ids[o[0]].storage_image = o[6] == 2;
                    ids[o[0]].dim_buffer = o[2] == kDimBuffer;
                }
                break;
            case kOpVariable:
                if (no >= 3) {  // result type, result, storage class
                    Id& v = ids[o[1]];
                    if (!v.is_var) vars.push_back(o[1]);  // a repeated declaration is one variable (its last facts)
                    v.is_var = true;
                    v.var_type = o[0];
                    v.var_sc = o[2];
                }
                break;
            default: break;
        }
        i += wc;
    }
    const size_t table = ids.size();
    std::vector<StorageBinding> found;
    for (uint32_t vid : vars) {
        const Id& v = ids[vid];
        if (!v.has_set || !v.has_binding) continue;
        const uint32_t sc = v.var_sc;
        if (sc != kScStorageBuffer && sc != kScUniform && sc != kScUniformConstant) continue;
        if (v.var_type >= table) continue;
        const Id& p = ids[v.var_type];
        if (p.kind != kPointer || p.target >= table) continue;
        uint32_t t = p.target;
        bool arr = false;
        for (int depth = 0; depth < 8 && ids[t].kind == kArray && ids[t].target < table; ++depth) {  // descriptor arrays
            t = ids[t].target;
            arr = true;
        }
        const Id& base = ids[t];
        StorageBinding sb;
        sb.array = arr;
        sb.set = v.set;
        sb.binding = v.binding;
        if (base.kind == kStruct && (sc == kScStorageBuffer || (sc == kScUniform && base.buffer_block))) {
            const bool all_members_ro = base.members > 0 && base.nw_members >= base.members;
            sb.writable = !(v.nonwritable || all_members_ro);
        } else if (base.kind == kImage && base.storage_image && sc == kScUniformConstant) {
            sb.image = true;
            sb.texel = base.dim_buffer;
            sb.writable = !v.nonwritable;
        } else {
            continue;
        }
        found.push_back(sb);
    }
    out->insert(out->end(), found.begin(), found.end());
    return true;
}

// Ruling 60 (docs/AFR.md 5.4): does the module write memory through a PhysicalStorageBuffer pointer (a buffer device address)?
// True when an OpStore, OpCopyMemory(Sized) target, a cooperative-matrix store or an atomic (OpAtomicStore and the read-modify-write
// atomics) names a value whose type is a pointer in the PhysicalStorageBuffer storage class (typed or untyped). Such values are tracked through every instruction that
// produces a pointer value with a result type (access chains, conversions from integers, bitcasts, loads of a pointer, phis,
// selects, copies, function parameters and calls, composite extracts, undef). False for a module without such pointer types.
// Malformed or unparsable: true (assumed to write, the safe direction).
// Pair mode stage 0 (SUBLIST-DESIGN.md 8, item 1): the same tracking for any pointer storage class `sc` (stores_class). Ray-tracing
// shaders can write their shader record (ShaderRecordBufferKHR, 5343: a buffer, the shader binding table) through such pointers;
// their payloads, hit attributes and callable data (RayPayloadKHR and friends) are invocation-private and are not memory writes.
inline constexpr uint32_t kScPhysicalStorageBuffer = 5349, kScShaderRecordBufferKHR = 5343;
inline bool stores_class(const uint32_t* w, size_t n, uint32_t sc);
// Does instruction `op` have a result type and a result (its first two operands)? Unknown opcodes count as yes (see below).
inline bool has_result_type(uint32_t op) {
    switch (op) {
        case 1: case 55: case 57: case 59: case 61: case 65: case 66: case 67: case 70: case 81: case 83: case 120: case 124:
        case 169: case 245: return true;
        default: break;
    }
    // Any other instruction with a result type and a result (review F9: untyped access chains, extended instructions, constants,
    // whatever a later extension adds): (result type, result) are its first two operands. Debug (1-8), mode-setting (10-17),
    // type (19-39) and annotation (71-78, OpDecorateId 332, OpDecorateString 5632, OpMemberDecorateString 5633) instructions are
    // not: their first operand may be a type id, the second is no value.
    return op == 12 || (op >= 41 && !(op >= 71 && op <= 78) && op != 332 && op != 5632 && op != 5633);
}
inline bool stores_physical(const uint32_t* w, size_t n) { return stores_class(w, n, kScPhysicalStorageBuffer); }
inline bool stores_class(const uint32_t* w, size_t n, uint32_t sc) {
    const uint32_t kScPhysical = sc;
    constexpr uint32_t kOpTypeForwardPointer = 39, kOpTypeUntypedPointerKHR = 4417;
    if (!w || n < 5 || w[0] != kMagic || w[3] == 0 || w[3] > kMaxBound) return true;
    const uint32_t bound = w[3];
    std::vector<uint8_t> psb(bound, 0);  // bit 0: a PSB pointer type id; bit 1: a value of such a type
    auto is_value_op = [](uint32_t op) { return has_result_type(op); };
    bool any_type = false;
    // Pass 1: the PSB pointer types (declared before use, a forward pointer included) and the values of those types.
    for (size_t i = 5; i < n;) {
        const uint32_t wc = w[i] >> 16, op = w[i] & 0xffffu;
        if (wc == 0 || wc > n - i) return true;
        const uint32_t* o = w + i + 1;
        if ((op == kOpTypePointer || op == kOpTypeForwardPointer || op == kOpTypeUntypedPointerKHR) && wc >= 3 && o[1] == kScPhysical) {
            if (o[0] >= bound) return true;
            psb[o[0]] |= 1;
            any_type = true;
        } else if (any_type && is_value_op(op) && wc >= 3 && o[0] < bound && o[1] < bound && (psb[o[0]] & 1)) {
            psb[o[1]] |= 2;
        }
        i += wc;
    }
    if (!any_type) return false;
    // Pass 2: writes whose pointer operand is such a value.
    for (size_t i = 5; i < n;) {
        const uint32_t wc = w[i] >> 16, op = w[i] & 0xffffu;
        const uint32_t* o = w + i + 1;
        uint32_t ptr = UINT32_MAX;
        if ((op == 62 || op == 63 || op == 64 || op == 228 || op == 4458 || op == 5360 || op == 5368) && wc >= 2)
            ptr = o[0];  // OpStore, OpCopyMemory(Sized), OpAtomicStore, OpCooperativeMatrixStoreKHR / NV, OpCooperativeMatrixStoreTensorNV
                         // (pair mode round 12: VK_NV_cooperative_matrix2 is shown there; the mirror hides it)
        else if (((op >= 229 && op <= 242) || op == 5614 || op == 5615 || op == 6035) && wc >= 4) ptr = o[2];  // read-modify-write atomics
        if (ptr != UINT32_MAX && (ptr >= bound || (psb[ptr] & 2))) return true;
        i += wc;
    }
    return false;
}

// P4-DIAG S (SN2-FASTER-AFR.md B.3): which kinds of store a module holds, for the `stores=` field of PAIR_PIPEHASH. Diagnostic only: the
// writer rule (module_may_write_buffer, reflect_storage) does not read it. Anything the scan cannot classify counts as 1 (a writer): a
// module that is not well formed sets every field; an image written through a value of no known image type sets texel and img; an atomic
// through a pointer of no known storage class sets atom.
//   ssbo   a store or an atomic through a StorageBuffer pointer (stores_class 12; a Uniform (legacy BufferBlock) pointer and a
//          ShaderRecordBufferKHR pointer count too: they are buffer stores the same way)
//   texel  OpImageWrite, or OpImageTexelPointer used by an atomic, on an OpTypeImage with Dim=Buffer
//   img    the same on any other image type
//   bda    a store or an atomic through a PhysicalStorageBuffer pointer (stores_physical)
//   atom   an atomic (OpAtomicStore, the read-modify-write atomics) on anything but Workgroup, Private or Function memory
struct StoreScan {
    bool ssbo = true, texel = true, img = true, bda = true, atom = true;  // the default is "unclassified": every field set
};
inline StoreScan scan_stores(const uint32_t* w, size_t n) {
    constexpr uint32_t kOpImageWrite = 99, kOpImageTexelPointer = 60, kOpTypeForwardPointer = 39, kOpTypeUntypedPointerKHR = 4417;
    constexpr uint32_t kScWorkgroup = 4, kScPrivate = 6, kScFunction = 7;
    const StoreScan unknown;
    if (!w || n < 5 || w[0] != kMagic || w[3] == 0 || w[3] > kMaxBound) return unknown;
    for (size_t i = 5; i < n;) {  // framing first: a truncated instruction anywhere makes the whole module unclassified
        const uint32_t wc = w[i] >> 16;
        if (wc == 0 || wc > n - i) return unknown;
        i += wc;
    }
    struct Info {
        uint8_t kind = 0;     // 1 pointer type, 2 image type
        uint32_t sc = 0;      // pointer type: storage class
        uint32_t target = 0;  // pointer type: pointee
        uint32_t dim = 0;     // image type: Dim
        uint32_t vtype = 0;   // a value: its result type (0: none seen)
        uint8_t texptr = 0;   // an OpImageTexelPointer result: 1 texel, 2 other image, 3 unknown
    };
    std::unordered_map<uint32_t, Info> ids;
    auto result_less = [](uint32_t op) {
        switch (op) {
            case 62: case 63: case 64: case kOpImageWrite: case 224: case 225: case 228: case 246: case 247: case 249: case 250: case 251:
            case 252: case 253: case 255: case 4458: case 5360: case 5368: return true;
            default: return false;
        }
    };
    StoreScan r{false, false, false, false, false};
    r.ssbo = stores_class(w, n, kScStorageBuffer) || stores_class(w, n, kScUniform) || stores_class(w, n, kScShaderRecordBufferKHR);
    r.bda = stores_physical(w, n);
    auto image_class = [&](uint32_t pointee, bool& texel, bool& img) {  // a type id: which image kind it is
        auto it = ids.find(pointee);
        if (it == ids.end() || it->second.kind != 2) texel = img = true;
        else (it->second.dim == kDimBuffer ? texel : img) = true;
    };
    for (size_t i = 5; i < n;) {
        const uint32_t wc = w[i] >> 16, op = w[i] & 0xffffu;
        const uint32_t* o = w + i + 1;
        const uint32_t no = wc - 1;
        if (op == kOpTypePointer && no >= 3) {
            Info& t = ids[o[0]];
            t.kind = 1;
            t.sc = o[1];
            t.target = o[2];
        } else if ((op == kOpTypeForwardPointer || op == kOpTypeUntypedPointerKHR) && no >= 2) {
            Info& t = ids[o[0]];
            t.kind = 1;
            t.sc = o[1];  // (forward pointer: id, class; untyped: result, class)
        } else if (op == kOpTypeImage && no >= 3) {
            Info& t = ids[o[0]];
            t.kind = 2;
            t.dim = o[2];
        } else if (op == kOpImageWrite) {
            if (no >= 1) {
                const auto it = ids.find(o[0]);
                const uint32_t ty = it == ids.end() ? 0 : it->second.vtype;
                image_class(ty, r.texel, r.img);  // (type 0: no known type: both)
            } else {
                r.texel = r.img = true;
            }
        } else if (op == kOpImageTexelPointer && no >= 3) {
            // the image operand is a pointer: its type's pointee is the image type
            uint8_t k = 3;
            const auto pit = ids.find(o[2]);
            if (pit != ids.end()) {
                const auto tit = ids.find(pit->second.vtype);
                if (tit != ids.end() && tit->second.kind == 1) {
                    const auto img = ids.find(tit->second.target);
                    if (img != ids.end() && img->second.kind == 2) k = img->second.dim == kDimBuffer ? 1 : 2;
                }
            }
            ids[o[1]].texptr = k;
            ids[o[1]].vtype = o[0];
        } else if (op == 228 || (op >= 229 && op <= 242) || op == 5614 || op == 5615 || op == 6035) {
            const bool store = op == 228;  // OpAtomicStore: pointer first, no result; the others: type, result, pointer
            if (no < (store ? 1u : 3u)) {
                r.atom = r.texel = r.img = true;
            } else {
                const uint32_t ptr = o[store ? 0 : 2];
                const auto it = ids.find(ptr);
                if (it != ids.end() && it->second.texptr) {
                    r.atom = true;
                    if (it->second.texptr != 2) r.texel = true;
                    if (it->second.texptr != 1) r.img = true;
                } else {
                    const auto tit = it == ids.end() ? ids.end() : ids.find(it->second.vtype);
                    const bool private_mem = tit != ids.end() && tit->second.kind == 1 &&
                                             (tit->second.sc == kScWorkgroup || tit->second.sc == kScPrivate || tit->second.sc == kScFunction);
                    if (!private_mem) r.atom = true;
                }
            }
            if (!store && no >= 2) ids[o[1]].vtype = o[0];
        } else if (!result_less(op) && has_result_type(op) && no >= 2) {
            ids[o[1]].vtype = o[0];
        }
        i += wc;
    }
    return r;
}

}  // namespace wdb::mirror::spirv
