// AFR Stage 2b P6, the dependency audit (WDB_AFR_AUDIT=<n>, docs/stage2b/P6-depsync-audit.md section 9; as built:
// docs/AFR.md section 18). Under exec=owner each device renders every second frame; something the game carries from frame to
// frame that nobody synchronises makes B's frames silently wrong. Every n-th frame runs on both devices (Route::Mirror, A
// presents it); every audited image is read back on both devices through its transport channels (afr_depsync.cpp
// audit_readback: the dependency transfer's own channels and copy path) at the present before it (pre phase) and at its own
// present (post phase), and compared (afr_dep_audit.h). A difference names the image (AFR_AUDIT_RES, WARN) and the exit
// summary suggests the profile rule that fixes it (AFR_PROFILE_SUGGEST).
//
// Nothing here exists, runs or logs unless WDB_AFR_AUDIT > 0 in afr mode with exec=owner and a transport (F14).
#pragma once

#include <vulkan/vulkan.h>

#include <cstdint>
#include <string>

namespace wdb {
class Config;
}

namespace wdb::mirror {
struct MDev;
struct Wrapped;
struct QueueEntry;

namespace xfer {
struct Channel;
}

namespace afr {
struct Options;

namespace audit {

// afr.cpp parse_options: WDB_AFR_AUDIT, _SCOPE, _MAX_MB, _DELTA, _PPM (a malformed value: one WARN, the default).
void parse_options(const Config& cfg, Options* o);
// afr.cpp device_created, after dsync::device_created: the device's audit state when the audit is on and dsync state exists
// (AFR_AUDIT_INIT, INFO).
void device_created(MDev& md);
// afr.cpp device_destroying, before dsync's: AFR_AUDIT_SUMMARY, AFR_PROFILE_SUGGEST, AFR_AUDIT_STATS; the state goes.
void device_destroying(MDev& md);

// afr_depsync.cpp image_precreate: does the audit want this image (it then gets the transport's usage and channels)?
// matched_line: the profile line that matched it (0: none).
bool wants(const MDev& md, const VkImageCreateInfo* ci, uint32_t matched_line);
// afr_depsync.cpp image_created, after its channels exist. An audit-only image (transfer false) is admitted while the cap
// allows (false: the caller drops its channels); a transfer image is always registered.
struct ImageInfo {
    std::string sig;
    uint32_t ord = 0;
    uint32_t line = 0;
    uint8_t policy = 0;  // dep::Policy
    uint8_t when = 0;    // dep::When
    bool transfer = false;
};
bool image_registered(MDev& md, Wrapped* w, const VkImageCreateInfo* ci, const ImageInfo& info, const xfer::Channel& ch);
// afr_depsync.cpp forget: the image is released.
void forget(Wrapped* w);
// afr_depsync.cpp on_name: an image's debug name (AFR_AUDIT_RES name=).
void note_name(MDev& md, VkObjectType type, uint64_t handle, const char* name);

// sync.cpp present_afr, after dsync::on_present: the pre phase (the next frame is an audit frame) or the post phase (this is
// one), both in the application's present call.
void on_present(MDev& md, const QueueEntry& qe, uint64_t frame);

}  // namespace audit
}  // namespace afr
}  // namespace wdb::mirror
