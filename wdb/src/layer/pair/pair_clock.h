// Pair mode: the clock behind PAIR_STATS's processor-time columns (docs/PAIR_LOG_FORMAT.md "Timing").
// The cheapest honest clock: the CPU's own counter, read without a system call and without serialising the pipeline.
//   x86-64   rdtsc            (invariant TSC on every CPU the pair driver targets; about 7-25 ns a read)
//   aarch64  cntvct_el0       (the generic timer, its frequency in cntfrq_el0; tens of MHz, so one read's resolution is coarse but
//                              the sums over thousands of intervals are not)
//   other    steady_clock     (nanoseconds)
// Ticks are turned into nanoseconds at reporting time from the ticks and the steady_clock time elapsed since the device was created
// (no busy calibration at start-up). The cost of one read is measured once at device creation (cost_ticks): PAIR_STATS reports it
// and how many reads the layer made, so the share of the measuring in the measured time can be judged.
#pragma once

#include <chrono>
#include <cstdint>

#if defined(__x86_64__) || defined(_M_X64)
#include <x86intrin.h>
#endif

namespace wdb::pair::clk {

inline uint64_t ticks() {
#if defined(__x86_64__) || defined(_M_X64)
    return __rdtsc();
#elif defined(__aarch64__)
    uint64_t v;
    asm volatile("mrs %0, cntvct_el0" : "=r"(v));
    return v;
#else
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
#endif
}
inline const char* name() {
#if defined(__x86_64__) || defined(_M_X64)
    return "rdtsc";
#elif defined(__aarch64__)
    return "cntvct";
#else
    return "steady";
#endif
}
inline uint64_t steady_ns() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

// Ticks per nanosecond from two (ticks, steady ns) points; 1.0 when too little time passed to tell.
inline double ticks_per_ns(uint64_t t0, uint64_t ns0, uint64_t t1, uint64_t ns1) {
    if (ns1 <= ns0 + 1000000 || t1 <= t0) return 1.0;  // under 1 ms: not enough to calibrate
    return static_cast<double>(t1 - t0) / static_cast<double>(ns1 - ns0);
}

// The cost of one read, in ticks (x 1000, so a fraction of a tick survives): 4096 reads back to back.
inline uint64_t read_cost_milliticks() {
    const uint64_t a = ticks();
    uint64_t x = 0;
    for (int i = 0; i < 4096; ++i) x ^= ticks();
    const uint64_t b = ticks();
    (void)x;
    return b > a ? (b - a) * 1000 / 4097 : 0;
}

}  // namespace wdb::pair::clk
