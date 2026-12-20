// Dependency recon (Stage 2b P5): the AFR_DEP* log lines, formatted from the tracker's reports. Pure (no logging, no Vulkan):
// each function writes the message part of one line (from the tag on, no timestamp prefix, no newline) into `buf` and returns
// its length. The formats are exact and documented in docs/stage2b/P5-recon.wave1.md ("Log lines"); keys are append-only.
// AFR_DEP_INIT, AFR_DEP_TOTAL and AFR_DEP_TOP are exempt from the log size cap (log.cpp cap_exempt); AFR_DEP and AFR_DEP_RES
// are not.
#pragma once

#include <cstddef>
#include <cstdint>

#include "layer/mirror/dep_track.h"

namespace wdb::mirror::dep {

inline constexpr size_t kLineCap = 3072;  // every line fits, even AFR_DEP with every value at 20 digits (log.cpp kLineMax is 4352)
// What the layer cannot see (section 7 of the spec); printed in AFR_DEP_INIT blind=.
inline constexpr const char* kBlind = "descriptor_reads,bda_reads,bda_writes,buffer_uav_writes,unbarriered_uav";

struct InitInfo {
    uint32_t dev = 0;
    bool on = false;
    const char* reason = "none";  // off: mode (WDB_MODE=recon) | internal (the tracker could not be made)
    const char* mode = "mirror";
    const char* b_exec = "full";
    Options opt;
};

size_t format_init(char* buf, size_t cap, const InitInfo& i);
size_t format_frame(char* buf, size_t cap, uint32_t dev, const FrameReport& f);
size_t format_res(char* buf, size_t cap, uint32_t dev, uint64_t frame, const ResLine& l);
size_t format_total(char* buf, size_t cap, uint32_t dev, const TotalReport& t);
// fmt: the VK_FORMAT_ name without the prefix (enum_strings.h), or null.
size_t format_top(char* buf, size_t cap, uint32_t dev, const char* why, const TopRow& r, const char* fmt);
// AFR_DEP_FEND: the frame-end detection (dep_track.h FrameEnd) for P8's later token site. why: change | destroy.
size_t format_fend(char* buf, size_t cap, uint32_t dev, const char* why, const FrameEnd& f);

}  // namespace wdb::mirror::dep
