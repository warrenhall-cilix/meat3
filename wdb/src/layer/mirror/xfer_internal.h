// AFR Stage 2b transport: what xfer.cpp shares with xfer_select.cpp (the self-test and the bench make their channels on
// a forced rung, without the fallback). Not for clients: they use xfer.h.
#pragma once

#include "layer/mirror/deferred.h"
#include "layer/mirror/xfer.h"

namespace wdb::mirror::xfer {

uint32_t dev_index(const MDev& md);  // the "D<n>" of log lines
Dev* dev_of(const MDev& md);         // md.afr->xd or null

// A destroy of a B handle, prepared as a Deferred entry: through b_defer (invariant 22). `teardown` (device destroy, after
// the B drain): a B that is out of use and not proven idle gets no idle probe any more; the entry is queued and goes (or
// is leaked) with B. (A copy of afr_present.cpp's b_release, taking a prepared entry so that a host-pointer import can
// carry its munmap; the integrator may move both into state.h, P2-transport.md 7.5.)
void b_release_entry(MDev& md, const Deferred& e, bool teardown);

// One channel on exactly `rung`, from a layout already planned. `count`: this is a client creation (Dev::creates and
// WDB_TEST_XFER_FAIL); the self-test passes false. No log line, no statistics.
Channel* create_on(MDev& md, const ChannelDesc& d, const Layout& l, Rung rung, bool count, const char** step, VkResult* r);
// One AFR_XFER_CHANNEL line (INFO for clients, DEBUG for the self-test and the bench, WARN on failure).
void log_channel(const MDev& md, const ChannelDesc& d, const Layout& l, Rung rung, const Channel* ch, const char* step, VkResult r);

}  // namespace wdb::mirror::xfer
