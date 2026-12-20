// Exception firewall for the layer's VKAPI entry points: nothing the layer's own bookkeeping throws
// (typically std::bad_alloc from a map or vector) may unwind into the application or the loader.
#pragma once

#include <atomic>
#include <exception>
#if defined(__GLIBCXX__)
#include <cxxabi.h>
#endif

#include "common/log.h"

// Forced unwinds (glibc's pthread_exit / pthread_cancel; Wine ends its threads with pthread_exit, possibly while one is
// blocked inside a layer call such as hw_vkWaitSemaphores) must pass through the layer untouched: every catch-all in the
// layer starts with WDB_RETHROW_FORCED_UNWIND, and no frame between an entry point and the driver call is noexcept (a forced
// unwind meeting a noexcept frame, or swallowed by catch (...), makes the C++ runtime / glibc abort the process). Locks the
// layer holds there are RAII guards and are released by the unwind. See DESIGN.md "Forced unwind" (2026-11-18).
#if defined(__GLIBCXX__)
#define WDB_RETHROW_FORCED_UNWIND \
    catch (abi::__forced_unwind&) { throw; }
#else
#define WDB_RETHROW_FORCED_UNWIND
#endif

namespace wdb {

// The layer links libgcc statically (-static-libgcc, check-abi.sh: no libgcc_s dependency), so its personality routine calls
// the layer's private copy of _Unwind_SetGR. A forced unwind is driven by the system's libgcc_s (glibc's pthread_exit), whose
// context that copy can only write once its register-size table is initialised, which happens the first time the layer's own
// unwinder runs; until then _Unwind_SetGR aborts at the first landing pad (seen under Proton, 2026-11-18). One throw at layer
// init runs it. Called from init_once (entry.cpp).
inline void prime_unwinder() noexcept {
    try {
        throw 0;
    } catch (int) {
    }
}

// Logs one ERROR line for a caught exception; stops after 16 so a persistent failure cannot flood the log.
inline void log_caught(const char* where, const char* what) noexcept {
    static std::atomic<unsigned> n{0};
    if (n.fetch_add(1, std::memory_order_relaxed) >= 16) return;
    try {
        WDB_LOG_ERROR("EXCEPTION where=%s what=\"%s\" (swallowed; forwarding the call unchanged)", where, what ? what : "?");
    } catch (...) {
    }
}

// Runs f(); on any exception logs it and returns false. Wrap only the layer's own work, never the call
// into the next layer: that call must happen exactly once whatever the layer's bookkeeping does.
// Not noexcept: a forced unwind (thread exit / cancellation) is rethrown and must leave through this frame.
template <class F>
bool guarded(const char* where, F&& f) {
    try {
        f();
        return true;
    }
    WDB_RETHROW_FORCED_UNWIND
    catch (const std::exception& e) {
        log_caught(where, e.what());
    } catch (...) {
        log_caught(where, "unknown exception");
    }
    return false;
}

}  // namespace wdb
