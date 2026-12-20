// Dependency recon (Stage 2b P5, WDB_AFR_REPORT): the part of a recording's access log that the generated mirror_vkCmd* code
// touches inline (runtime.h CbState::dep), so runtime.h does not pull in the tracker. The rest of the log is dep_track.h DepLog.
#pragma once

#include <time.h>

#include <cstdint>

namespace wdb::mirror::dep {

inline uint64_t now_ns() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
}

// Cost samples of one recording (critique item 8). cmds / samples / sampled_ns: the whole generated mirror_vkCmd* (1 in 64;
// the mirror's own recording cost, informational); hooks / hook_samples / hook_sampled_ns: the recon's rec_* hooks (1 in 64);
// own_ns: log_begin + log_end, measured exactly.
struct LogHead {
    uint32_t cmds = 0, samples = 0;
    uint64_t sampled_ns = 0;
    uint32_t hooks = 0, hook_samples = 0;
    uint64_t hook_sampled_ns = 0;
    uint64_t own_ns = 0;
};

// The whole generated vkCmd*, 1 call in 64 (mirror_rec_us). One load and a branch while the recon is off (CbState::dep null).
class CmdClock {
public:
    explicit CmdClock(LogHead* l) {
        if (l && ((++l->cmds & 63u) == 0)) {
            l_ = l;
            t0_ = now_ns();
        }
    }
    ~CmdClock() {
        if (l_) {
            l_->sampled_ns += now_ns() - t0_;
            ++l_->samples;
        }
    }
    CmdClock(const CmdClock&) = delete;
    CmdClock& operator=(const CmdClock&) = delete;

private:
    LogHead* l_ = nullptr;
    uint64_t t0_ = 0;
};

// One rec_* hook, 1 call in 64 (dep_rec_us).
class HookClock {
public:
    explicit HookClock(LogHead* l) {
        if ((++l->hooks & 63u) == 0) {
            l_ = l;
            t0_ = now_ns();
        }
    }
    ~HookClock() {
        if (l_) {
            l_->hook_sampled_ns += now_ns() - t0_;
            ++l_->hook_samples;
        }
    }
    HookClock(const HookClock&) = delete;
    HookClock& operator=(const HookClock&) = delete;

private:
    LogHead* l_ = nullptr;
    uint64_t t0_ = 0;
};

}  // namespace wdb::mirror::dep
