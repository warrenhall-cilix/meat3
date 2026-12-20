// WDB_LIVE, the master switch for running games (docs/MEAT3.md "The switch"; decisions in live_logic.h).
#pragma once

#include <cstdint>

#include "layer/live_logic.h"

namespace wdb {
class Config;
namespace live {

// Called once from the layer's init (entry.cpp) for an active process in mirror or afr mode. Reads WDB_LIVE (LIVE_INIT,
// one INFO line) and, when WDB_CONFIG names a file in the environment, starts the watcher thread "wdb-live": it stats the
// file every 250 ms and re-reads it on a change under the same trust rule as at start (config.h read_config_file).
void init(const Config& cfg);

// The switch as of now (lock-free; read on the application's present path and by the statistics lines).
Live state();

// CLOCK_REALTIME ns of the file modification that turned the switch off (0 = not off, or off since start).
uint64_t off_mtime_ns();

}  // namespace live
}  // namespace wdb
