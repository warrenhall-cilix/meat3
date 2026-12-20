// Ruling 47 (addendum 4): the thread-ending signal is DEFERRED while a thread is inside the layer.
//
// Wine ends its threads at process exit with SIGQUIT, whose handler (ntdll quit_handler -> abort_thread) calls pthread_exit: a
// forced unwind that starts wherever the thread is. A layer frame with cleanups whose instruction pointer is not inside a
// call-site entry (a non-call instruction, a call to a function glibc declares noexcept such as a libc lock) makes the C++
// personality routine call std::terminate: the whole process aborts. Making every instruction unwindable is not possible, so:
//
//   - Every entry point the layer hands out (vkGet*ProcAddr results, the negotiate struct) is the trampoline Entry<fn>::call:
//     one thread-local increment of `depth` before the layer's function and the decrement after it. The trampoline has no
//     cleanups, so it carries no LSDA: an unwind passes any of its instructions.
//   - The layer wraps the application's SIGQUIT handler (install_or_rewrap). While depth > 0 the wrapper records `pending` and
//     returns without running the application's handler; when depth returns to 0 the trampoline re-raises SIGQUIT for this
//     thread (tgkill), so the application's handler runs outside every layer frame.
//   - The blocking driver calls the layer makes on an application thread (waits, presents, acquires) stay interruptible:
//     blocking() sets depth to 0 around exactly the driver call (re-raising a pending signal first) and restores it after.
//     blocking() has no cleanups either; its callers reach it through a call instruction that keeps a call-site entry (it is
//     not noexcept and calls through a pointer), the path made unwind-transparent by ruling 33.
//
// The per-thread state is reached through a pthread key (see current()): the signal handler stays async-signal-safe (no
// locks, no allocation). The pure decisions below are unit-tested (test_sigdefer.cpp). See DESIGN.md "Forced unwind".
#pragma once

#include <pthread.h>
#include <signal.h>

#include <atomic>
#include <cstdint>
#include <type_traits>

namespace wdb::sig {

struct Tls {
    int depth;    // layer entry points this thread is inside (0 outside the layer and inside blocking())
    int pending;  // a thread-ending signal arrived while depth > 0; re-raised when depth returns to 0
    int exiting;  // this thread is running the application's handler (it may be ending): nothing is deferred or re-raised
    int pad;
};

// Per-thread state lives in a static pool reached through a pthread key, not in ELF TLS: the layer's TLS block (about 7 KiB)
// is too large for glibc's static TLS surplus, so an initial-exec variable makes dlopen fail ("cannot allocate memory in static
// TLS block", seen on the RX 9070 XT machine), and a general-dynamic one goes through __tls_get_addr, which may allocate (not
// async-signal-safe). pthread_getspecific is a plain read of the thread descriptor (no lock, no allocation). The key exists
// only once the wrapper is installed (and the layer pinned in memory): before that the trampolines track nothing.
extern pthread_key_t g_key;
extern std::atomic<bool> g_ready;
Tls* claim();  // first layer call of a thread: a pool slot (none left: nullptr, the thread is not tracked)
inline Tls* current() {
    if (!g_ready.load(std::memory_order_acquire)) return nullptr;
    void* p = pthread_getspecific(g_key);
    return p ? static_cast<Tls*>(p) : claim();
}

// ---- pure decisions (unit-tested) ------------------------------------------------------------------------------------------

enum class Act { Defer, Chain };
// The wrapper's choice for one delivery of the signal.
constexpr Act on_signal(int depth, bool enabled, bool exiting) { return enabled && depth > 0 && !exiting ? Act::Defer : Act::Chain; }
// After a trampoline (or blocking()) leaves the layer with `depth_now`: re-raise a deferred signal?
constexpr bool should_reraise(int depth_now, int pending, int exiting) { return depth_now == 0 && pending != 0 && exiting == 0; }

enum class Wrap { Nothing, Install, AlreadyOurs, Refuse };
// What install_or_rewrap does with the current disposition: nothing for SIG_DFL / SIG_IGN (no handler: the default action ends
// the process, nothing to chain to), nothing when it is already the layer's wrapper, refuse SA_RESETHAND (the kernel would reset
// the disposition at the deferred delivery and the re-raise would hit SIG_DFL), else install the wrapper in its place.
constexpr Wrap wrap_decision(bool enabled, bool is_dfl_or_ign, bool is_ours, bool resethand) {
    if (!enabled || is_dfl_or_ign) return Wrap::Nothing;
    if (is_ours) return Wrap::AlreadyOurs;
    if (resethand) return Wrap::Refuse;
    return Wrap::Install;
}

// ---- runtime ---------------------------------------------------------------------------------------------------------------

// The signal Wine ends its threads with (dlls/ntdll/unix/signal_x86_64.c: SIGQUIT -> quit_handler -> abort_thread ->
// pthread_exit; installed with SA_SIGINFO | SA_RESTART | SA_ONSTACK, mask server_block_set).
constexpr int kSigno = SIGQUIT;

// WDB_TEST_DEFER_SIGNAL (on | off, default on): false makes install_or_rewrap install nothing and the wrapper (if installed
// earlier) chain at once. Set once at layer init, before the first install.
void set_enabled(bool on) noexcept;
bool enabled() noexcept;

struct InstallResult {
    Wrap what = Wrap::Nothing;
    bool changed = false;  // the wrapper was (re)installed by this call
    unsigned long prev_flags = 0;
    bool prev_siginfo = false;
    bool prev_onstack = false;
    bool pin_failed = false;  // the layer could not be pinned in memory (RTLD_NODELETE) or the key not created: nothing installed
};
// Reads the current SIGQUIT disposition and wraps the application's handler (first call: layer init; later calls: slow paths
// such as device / swapchain creation, which re-wrap a handler the application installed after the layer). Thread-safe.
InstallResult install_or_rewrap() noexcept;
// install_or_rewrap plus its SIG_DEFER log line. `where`: init (layer initialisation, active process), device (vkCreateDevice),
// swapchain (vkCreateSwapchainKHR): the slow paths where a handler the application installed after the layer is wrapped again.
void check(const char* where);

struct Stats {
    uint64_t deferred, reraised, chained, wraps, untracked;
};
Stats stats() noexcept;

// Out of line, not noexcept: the application's handler may end the thread from inside it (forced unwind through this frame).
void reraise_pending();

// The counter, opened and closed (no cleanups: these are inlined into frames that carry no LSDA). t may be null (not tracked).
inline int enter(Tls* t) noexcept {
    if (!t) return 0;
    const int d = t->depth;
    t->depth = d + 1;
    std::atomic_signal_fence(std::memory_order_seq_cst);
    return d;
}
inline void leave(Tls* t, int d) {
    if (!t) return;
    std::atomic_signal_fence(std::memory_order_seq_cst);
    t->depth = d;
    std::atomic_signal_fence(std::memory_order_seq_cst);
    if (should_reraise(d, t->pending, t->exiting)) reraise_pending();
}

template <class P>
inline P launder_fn(P p) noexcept {
    asm volatile("" : "+r"(p));  // the compiler cannot see the target: it is called, never inlined into the trampoline
    return p;
}

// The entry trampoline. Entry<&fn>::call has the signature of fn; it must stay free of cleanups (no LSDA): only trivially
// destructible values (Vulkan's handles, pointers, scalars).
template <auto F>
struct Entry;
template <class R, class... A, R (*F)(A...)>
struct Entry<F> {
    static R call(A... a) {
        Tls* const t = current();
        const int d = enter(t);
        R (*const fp)(A...) = launder_fn(F);
        if constexpr (std::is_void_v<R>) {
            fp(a...);
            leave(t, d);
        } else {
            R r = fp(a...);
            leave(t, d);
            return r;
        }
    }
};

// A blocking driver call made on an application thread: interruptible by the thread-ending signal (see the header comment).
template <class R, class... P, class... A>
[[gnu::noinline]] R blocking(R (*fn)(P...), A... a) {
    Tls* const t = current();
    if (!t) return fn(static_cast<P>(a)...);
    const int d = t->depth;
    t->depth = 0;
    std::atomic_signal_fence(std::memory_order_seq_cst);
    if (d != 0 && should_reraise(0, t->pending, t->exiting)) reraise_pending();
    if constexpr (std::is_void_v<R>) {
        fn(static_cast<P>(a)...);
        std::atomic_signal_fence(std::memory_order_seq_cst);
        t->depth = d;
    } else {
        R r = fn(static_cast<P>(a)...);
        std::atomic_signal_fence(std::memory_order_seq_cst);
        t->depth = d;
        return r;
    }
}

}  // namespace wdb::sig

// The pointer the layer hands out for its entry point `fn` (a function, not a pointer variable).
#define WDB_ENTRY(fn) reinterpret_cast<PFN_vkVoidFunction>(&::wdb::sig::Entry<&fn>::call)
