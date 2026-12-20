// libFuzzer harness: the AFR pattern and option parsers and the routing decision (src/layer/mirror/afr_logic.h).
// The input is WDB_AFR_PATTERN / WDB_AFR_EXEC / WDB_AFR_HANDOVER text; its first bytes also drive the routing inputs.
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <string_view>

#include "layer/mirror/afr_logic.h"

using namespace wdb::mirror::afr;

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    const std::string_view s(reinterpret_cast<const char*>(data), size);
    if (std::optional<Pattern> p = parse_pattern(s)) {
        if (p->len == 0 || p->len > 32 || p->len != s.size()) std::abort();
        const std::string back = to_string(*p);
        std::optional<Pattern> again = parse_pattern(back);
        if (!again || again->bits != p->bits || again->len != p->len) std::abort();
        for (uint64_t f : {uint64_t{0}, uint64_t{1}, uint64_t{31}, uint64_t{32}, ~uint64_t{0}}) {
            if (pattern_owner(*p, f) > 1) std::abort();
        }
    }
    if (auto e = parse_exec(s)) (void)to_string(*e);
    if (auto h = parse_handover(s)) (void)to_string(*h);
    const uint8_t b0 = size > 0 ? data[0] : 0, b1 = size > 1 ? data[1] : 0;
    (void)to_string(static_cast<OffReason>(b0));
    (void)initial_off_reason(b0 & 1, b0 & 2, b0 & 4, b0 & 8);
    (void)next_incomplete_frames(b1, b0 & 16);
    const Route r = route_for(b0 & 32, (b0 & 64) ? Exec::Both : Exec::Owner, b0 & 128, b1 & 1);
    for (uint32_t d = 0; d < 2; ++d) (void)cb_runs_on(r, d, b1, b1 & 0x80);
    // Exactly one device renders a frame's render work (cb_runs_on's comment), whoever owns it.
    const uint8_t f = static_cast<uint8_t>(b1 & 7);
    if (r != Route::Mirror && (f & kCbRender) && !(f & kCbBoth) && cb_runs_on(r, 0, f, b1 & 0x80) == cb_runs_on(r, 1, f, b1 & 0x80))
        std::abort();
    (void)frame_split(r, b1, b1 & 0x80);
    return 0;
}
