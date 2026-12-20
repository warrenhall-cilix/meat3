// Every signal but the synchronous fault signals blocked for a scope, then the previous mask restored. A thread created
// inside the scope inherits that mask from its first instruction, so a process-directed signal is never delivered to it:
// the layer's own threads (log writer, HUD sampler, uffd handler, B DeviceWaitIdle helper) leave those to the
// application's threads (under Wine: Wine's). SIGSEGV, SIGBUS, SIGFPE, SIGILL, SIGTRAP and SIGSYS stay unblocked, so a
// fault on one of these threads reaches the installed handler exactly as before.
#pragma once

#include <pthread.h>
#include <signal.h>

#include <initializer_list>

namespace wdb {

class BlockAllSignals {
public:
    BlockAllSignals() {
        sigset_t all;
        sigfillset(&all);
        for (int s : {SIGSEGV, SIGBUS, SIGFPE, SIGILL, SIGTRAP, SIGSYS}) sigdelset(&all, s);
        ok_ = pthread_sigmask(SIG_SETMASK, &all, &old_) == 0;
    }
    ~BlockAllSignals() {
        if (ok_) pthread_sigmask(SIG_SETMASK, &old_, nullptr);
    }
    BlockAllSignals(const BlockAllSignals&) = delete;
    BlockAllSignals& operator=(const BlockAllSignals&) = delete;

private:
    sigset_t old_;
    bool ok_ = false;
};

}  // namespace wdb
