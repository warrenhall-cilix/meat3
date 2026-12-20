// libFuzzer harness: the storage-descriptor reflector (src/layer/mirror/spirv_reflect.h) on SPIR-V the game hands to
// vkCreateShaderModule. The input is the module's bytes (codeSize / 4 words, as storage_rw.cpp passes them).
//
// A structure-aware mutator keeps a valid header most of the time and edits the instruction stream: random
// instructions from the set the reflector reads (decorations, types, variables), instructions cut short, word counts of
// 0 and 65535, ids at and beyond the bound, decorations on ids nothing declares, an id the module declares declared again
// as another kind (a pointer that is also a variable, a variable that is also a struct with more members than the bound),
// struct and array types that refer to themselves, storage classes of any value. Half of the time the
// plain libFuzzer mutators run instead, so byte-level damage is covered too.
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <random>
#include <vector>

#include "layer/mirror/spirv_reflect.h"

namespace sp = wdb::mirror::spirv;

extern "C" size_t LLVMFuzzerMutate(uint8_t* data, size_t size, size_t max_size);

namespace {

struct Rng {  // 32-bit draws (std::mt19937's result_type is wider on LP64)
    std::mt19937 g;
    explicit Rng(unsigned s) : g(s) {}
    uint32_t operator()() { return static_cast<uint32_t>(g()); }
};

std::vector<uint32_t> to_words(const uint8_t* data, size_t size) {
    std::vector<uint32_t> w(size / 4);
    if (!w.empty()) std::memcpy(w.data(), data, w.size() * 4);
    return w;
}

size_t from_words(const std::vector<uint32_t>& w, uint8_t* data, size_t max_size) {
    size_t n = w.size() * 4;
    if (n > max_size) n = max_size & ~size_t{3};
    std::memcpy(data, w.data(), n);
    return n;
}

// Start offsets of the instructions after the header (stops at the first malformed word count).
std::vector<size_t> instr_starts(const std::vector<uint32_t>& w) {
    std::vector<size_t> s;
    for (size_t i = 5; i < w.size();) {
        const uint32_t wc = w[i] >> 16;
        s.push_back(i);
        if (wc == 0) break;
        i += wc;
    }
    return s;
}

uint32_t pick_id(Rng& r, uint32_t bound) {
    switch (r() % 8) {
        case 0: return bound;                      // one past the end
        case 1: return bound ? bound - 1 : 0;      // the last valid id
        case 2: return 0;                          // id 0 is never valid in SPIR-V
        case 3: return r();                        // anything
        case 4: return 0xffffffffu;
        default: return bound ? r() % bound : 0;   // a plausible id
    }
}

// The result id of a declaration the reflector reads (OpVariable's is its second operand), if `at` starts one.
bool result_of(const std::vector<uint32_t>& w, size_t at, uint32_t* id) {
    const uint32_t wc = w[at] >> 16, op = w[at] & 0xffffu;
    const size_t pos = op == sp::kOpVariable ? 2 : 1;
    const bool decl = op == sp::kOpVariable || op == sp::kOpTypeStruct || op == sp::kOpTypePointer || op == sp::kOpTypeArray ||
                      op == sp::kOpTypeRuntimeArray || op == sp::kOpTypeImage;
    if (!decl || wc <= pos || at + pos >= w.size()) return false;
    *id = w[at + pos];
    return true;
}

// Inserts one instruction the reflector reads. With `result`, a declaration (type or variable) of that id: an id the module
// already declares, declared again as another kind.
void add_instruction(std::vector<uint32_t>& w, Rng& r, const uint32_t* result = nullptr) {
    const uint32_t bound = w.size() > 3 ? w[3] : 64;
    static const uint32_t ops[] = {sp::kOpDecorate, sp::kOpMemberDecorate, sp::kOpTypeStruct, sp::kOpTypePointer, sp::kOpTypeArray,
                                   sp::kOpTypeRuntimeArray, sp::kOpTypeImage, sp::kOpVariable};
    static const uint32_t decs[] = {sp::kDecBlock, sp::kDecBufferBlock, sp::kDecNonWritable, sp::kDecBinding, sp::kDecDescriptorSet};
    static const uint32_t scs[] = {sp::kScUniformConstant, sp::kScUniform, sp::kScStorageBuffer, 7, 0xffffffffu};
    auto sc = [&] { return r() % 4 ? scs[r() % 5] : r(); };  // storage classes are not ids: any value
    const uint32_t op = result ? ops[2 + r() % 6] : ops[r() % (sizeof ops / sizeof ops[0])];
    const uint32_t res = result ? *result : pick_id(r, bound);
    std::vector<uint32_t> o;
    switch (op) {
        case sp::kOpDecorate: o = {res, decs[r() % 5], r() % 4}; break;
        case sp::kOpMemberDecorate: o = {res, r() % 4, sp::kDecNonWritable}; break;
        case sp::kOpTypeStruct: {
            o = {res};
            const uint32_t members = r() % 8 == 0 ? 300 + r() % 2000 : r() % 6;  // sometimes more members than the bound
            for (uint32_t m = 0; m < members; ++m) o.push_back(r() % 2 ? o[0] : pick_id(r, bound));  // recursive members too
            break;
        }
        case sp::kOpTypePointer: o = {res, sc(), pick_id(r, bound)}; break;
        case sp::kOpTypeArray: o = {res, pick_id(r, bound), pick_id(r, bound)}; break;
        case sp::kOpTypeRuntimeArray: o = {res, r() % 2 ? res : pick_id(r, bound)}; break;  // an array of itself
        case sp::kOpTypeImage: o = {res, pick_id(r, bound), 1, 0, 0, 0, r() % 3, 0}; break;
        case sp::kOpVariable: o = {pick_id(r, bound), res, sc()}; break;
    }
    if (r() % 6 == 0 && !o.empty()) o.resize(r() % o.size());  // fewer operands than the opcode needs
    uint32_t wc = static_cast<uint32_t>(o.size() + 1);
    switch (r() % 16) {
        case 0: wc = 0; break;
        case 1: wc = 0xffff; break;
        case 2: wc = wc + 1 + r() % 4; break;  // claims more words than it has (truncated)
        default: break;
    }
    std::vector<uint32_t> ins{(wc << 16) | op};
    ins.insert(ins.end(), o.begin(), o.end());
    const std::vector<size_t> starts = instr_starts(w);
    const size_t at = starts.empty() || r() % 4 == 0 ? w.size() : starts[r() % starts.size()];
    w.insert(w.begin() + static_cast<std::ptrdiff_t>(at), ins.begin(), ins.end());
}

}  // namespace

extern "C" size_t LLVMFuzzerCustomMutator(uint8_t* data, size_t size, size_t max_size, unsigned int seed) {
    Rng r(seed);
    if (r() % 2 == 0 || max_size < 24) return LLVMFuzzerMutate(data, size, max_size);
    std::vector<uint32_t> w = to_words(data, size);
    if (w.size() < 5) w = {sp::kMagic, 0x00010500u, 0, 64, 0};
    if (r() % 8 != 0) w[0] = sp::kMagic;
    const unsigned n = 1 + r() % 4;
    for (unsigned k = 0; k < n; ++k) {
        switch (r() % 8) {
            case 0:
            case 1:
            case 2: add_instruction(w, r); break;
            case 3: {  // damage one word count
                const std::vector<size_t> s = instr_starts(w);
                if (s.empty()) break;
                uint32_t& word = w[s[r() % s.size()]];
                const uint32_t pick[] = {0u, 0xffffu, 1u, (word >> 16) + 1, (word >> 16) - 1};
                word = (pick[r() % 5] << 16) | (word & 0xffffu);
                break;
            }
            case 4:  // truncate the module (cut an instruction short)
                if (w.size() > 6) w.resize(5 + r() % (w.size() - 5));
                break;
            case 5: {  // the bound: tiny, exact, or huge
                const uint32_t pick[] = {0u, 1u, 2u, 16u, sp::kMaxBound, sp::kMaxBound + 1, 0xffffffffu};
                w[3] = pick[r() % 7];
                break;
            }
            case 6: {  // remove an instruction
                const std::vector<size_t> s = instr_starts(w);
                if (s.size() < 2) break;
                const size_t i = r() % (s.size() - 1);
                w.erase(w.begin() + static_cast<std::ptrdiff_t>(s[i]), w.begin() + static_cast<std::ptrdiff_t>(s[i + 1]));
                break;
            }
            case 7: {  // declare an id the module already declares again, as another kind (a pointer that is also a variable)
                const std::vector<size_t> s = instr_starts(w);
                std::vector<uint32_t> declared, chain;  // chain: what the reflector follows, variables and their types
                for (size_t at : s) {
                    uint32_t id;
                    if (result_of(w, at, &id)) declared.push_back(id);
                    if ((w[at] & 0xffffu) == sp::kOpVariable && (w[at] >> 16) >= 3 && at + 2 < w.size()) {
                        chain.push_back(w[at + 1]);
                        chain.push_back(w[at + 2]);
                    }
                }
                if (!chain.empty() && r() % 2) declared.swap(chain);
                if (declared.empty()) break;
                const uint32_t id = declared[r() % declared.size()];
                add_instruction(w, r, &id);
                break;
            }
        }
    }
    if (w.size() * 4 > max_size) w.resize(max_size / 4);
    return from_words(w, data, max_size);
}

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    // The layer passes the application's pCode (4-byte aligned by the spec) with codeSize / 4 words: copy into an exact
    // heap block so AddressSanitizer catches any read past the end.
    const size_t n = size / 4;
    std::vector<uint32_t> words(n);
    if (n) std::memcpy(words.data(), data, n * 4);
    std::vector<sp::StorageBinding> out;
    const bool ok = sp::reflect_storage(n ? words.data() : nullptr, n, &out);
    if (!ok && !out.empty()) std::abort();  // "false (nothing appended)"
    // The same module seen through a shorter codeSize must never read the cut-off words.
    if (n > 5) {
        std::vector<uint32_t> cut(words.begin(), words.begin() + static_cast<std::ptrdiff_t>(n - 1));
        std::vector<sp::StorageBinding> out2;
        (void)sp::reflect_storage(cut.data(), cut.size(), &out2);
    }
    return 0;
}
