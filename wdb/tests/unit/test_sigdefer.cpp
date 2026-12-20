// Ruling 47: the deferred thread-ending signal (common/sigdefer.h). Pure decisions, then the real mechanism in this process:
// a Wine-style SIGQUIT handler (SA_SIGINFO | SA_ONSTACK) wrapped by install_or_rewrap, signals raised inside an entry
// trampoline and inside blocking(), and threads ended by pthread_exit from the handler.
#include <pthread.h>
#include <signal.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/syscall.h>
#endif

#include <atomic>
#include <cstring>

#include "common/sigdefer.h"
#include "doctest/doctest.h"

using namespace wdb::sig;

TEST_CASE("sigdefer: on_signal defers only inside the layer, enabled, not while the thread runs the application's handler") {
    CHECK(on_signal(1, true, false) == Act::Defer);
    CHECK(on_signal(3, true, false) == Act::Defer);
    CHECK(on_signal(0, true, false) == Act::Chain);
    CHECK(on_signal(1, false, false) == Act::Chain);
    CHECK(on_signal(1, true, true) == Act::Chain);
}

TEST_CASE("sigdefer: should_reraise once the depth is back to zero with a pending signal") {
    CHECK(should_reraise(0, 1, 0));
    CHECK_FALSE(should_reraise(1, 1, 0));
    CHECK_FALSE(should_reraise(0, 0, 0));
    CHECK_FALSE(should_reraise(0, 1, 1));
}

TEST_CASE("sigdefer: wrap_decision") {
    CHECK(wrap_decision(true, false, false, false) == Wrap::Install);
    CHECK(wrap_decision(true, true, false, false) == Wrap::Nothing);   // SIG_DFL / SIG_IGN: nothing to chain to
    CHECK(wrap_decision(false, false, false, false) == Wrap::Nothing);  // WDB_TEST_DEFER_SIGNAL=off
    CHECK(wrap_decision(true, false, true, false) == Wrap::AlreadyOurs);
    CHECK(wrap_decision(true, false, false, true) == Wrap::Refuse);  // SA_RESETHAND
}

#if defined(__linux__)
namespace {

std::atomic<int> g_app_calls{0};
std::atomic<int> g_app_depth_seen{-1};
std::atomic<int> g_app2_calls{0};
std::atomic<int> g_phase{0};  // what the test layer function observed when it returned

void app_handler(int, siginfo_t*, void*) {  // records, returns
    g_app_depth_seen.store(current() ? current()->depth : -2);
    g_app_calls.fetch_add(1);
}
void app_handler_exit(int, siginfo_t*, void*) {  // as Wine's quit_handler: ends the thread
    g_app_calls.fetch_add(1);
    pthread_exit(nullptr);
}
void app_handler2(int) { g_app2_calls.fetch_add(1); }

void raise_self() { syscall(SYS_tgkill, static_cast<long>(getpid()), static_cast<long>(syscall(SYS_gettid)), static_cast<long>(SIGQUIT)); }

int layer_fn(int x) {  // the layer's entry point: the signal arrives inside it
    raise_self();
    g_phase.store(g_app_calls.load() == 0 ? 1 : 2);  // 1: deferred (the application's handler has not run yet)
    return x + 1;
}

using DriverWait = int (*)(int);
int driver_wait(int x) {  // a blocking driver call: the signal arrives while the thread is in it
    raise_self();
    g_phase.store(g_app_calls.load() == 1 ? 3 : 4);  // 3: delivered at once
    return x;
}
int layer_fn_blocking(int x) {
    DriverWait volatile w = &driver_wait;
    return blocking(static_cast<DriverWait>(w), x);
}
int layer_fn_pending_then_blocking(int x) {
    raise_self();  // deferred here ...
    DriverWait volatile w = &driver_wait;
    return blocking(static_cast<DriverWait>(w), x);  // ... re-raised at the start of the blocking window
}

void install(void (*fn)(int, siginfo_t*, void*)) {
    struct sigaction sa;
    std::memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = fn;
    sa.sa_flags = SA_SIGINFO | SA_RESTART | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    REQUIRE(sigaction(SIGQUIT, &sa, nullptr) == 0);
}

void* thread_in_layer(void*) {
    (void)Entry<&layer_fn>::call(1);
    return reinterpret_cast<void*>(1);  // not reached: the re-raise at leave() ends the thread
}

struct Restore {
    struct sigaction old;
    Restore() { sigaction(SIGQUIT, nullptr, &old); }
    ~Restore() {
        sigaction(SIGQUIT, &old, nullptr);
        set_enabled(true);
    }
};

}  // namespace

TEST_CASE("sigdefer: a SIGQUIT inside an entry trampoline is deferred and re-raised when the thread leaves the layer") {
    Restore restore;
    set_enabled(true);
    install(app_handler);
    const InstallResult r = install_or_rewrap();
    REQUIRE(r.what == Wrap::Install);
    CHECK(r.changed);
    CHECK(r.prev_onstack);
    CHECK(install_or_rewrap().what == Wrap::AlreadyOurs);

    g_app_calls = 0;
    g_phase = 0;
    CHECK(Entry<&layer_fn>::call(41) == 42);
    CHECK(g_phase.load() == 1);       // not delivered inside the layer
    CHECK(g_app_calls.load() == 1);   // delivered exactly once after it
    CHECK(g_app_depth_seen.load() == 0);
    REQUIRE(current() != nullptr);
    CHECK(current()->depth == 0);
    CHECK(current()->pending == 0);

    // Nested entries: delivered only when the outermost leaves.
    g_app_calls = 0;
    CHECK(Entry<&layer_fn_blocking>::call(5) == 5);  // inside blocking(): delivered at once
    CHECK(g_phase.load() == 3);
    CHECK(g_app_calls.load() == 1);

    g_app_calls = 0;
    CHECK(Entry<&layer_fn_pending_then_blocking>::call(6) == 6);
#if defined(__SANITIZE_THREAD__)
    // ThreadSanitizer queues an asynchronous signal and delivers it at its next synchronisation point, so the deferred
    // SIGQUIT re-raised at the window's start and the second one raised inside the driver call can reach the handler as one
    // delivery (a standard signal does not queue twice). Seen on w8-base 6a4eb5f and join-h alike (2026-11-18).
    CHECK(g_app_calls.load() >= 1);
    CHECK(g_app_calls.load() <= 2);
#else
    CHECK(g_app_calls.load() == 2);  // the deferred one at the window's start, the second inside the driver call
#endif

    // Off: the wrapper chains at once.
    set_enabled(false);
    g_app_calls = 0;
    g_phase = 0;
    CHECK(Entry<&layer_fn>::call(1) == 2);
    CHECK(g_phase.load() == 2);
    CHECK(g_app_calls.load() == 1);
    set_enabled(true);

    // The application replaces its handler after the layer: a slow-path check wraps the new one.
    struct sigaction sa;
    std::memset(&sa, 0, sizeof sa);
    sa.sa_handler = app_handler2;
    sigemptyset(&sa.sa_mask);
    REQUIRE(sigaction(SIGQUIT, &sa, nullptr) == 0);
    const InstallResult r2 = install_or_rewrap();
    CHECK(r2.what == Wrap::Install);
    CHECK(r2.changed);
    CHECK_FALSE(r2.prev_siginfo);
    g_app2_calls = 0;
    g_phase = 0;
    g_app_calls = 0;
    CHECK(Entry<&layer_fn>::call(1) == 2);
    CHECK(g_phase.load() == 1);
    CHECK(g_app2_calls.load() == 1);
}

TEST_CASE("sigdefer: pthread_exit from the application's handler ends the thread outside the layer, many times") {
    Restore restore;
    set_enabled(true);
    install(app_handler_exit);
    REQUIRE(install_or_rewrap().changed);
    g_app_calls = 0;
    for (int i = 0; i < 200; ++i) {
        pthread_t t;
        REQUIRE(pthread_create(&t, nullptr, thread_in_layer, nullptr) == 0);
        void* rv = reinterpret_cast<void*>(2);
        REQUIRE(pthread_join(t, &rv) == 0);
        CHECK(rv == nullptr);  // ended by pthread_exit (PTHREAD_CANCELED is not used), not returned
    }
    CHECK(g_app_calls.load() == 200);
}

TEST_CASE("sigdefer: SIG_DFL is left alone") {
    Restore restore;
    struct sigaction sa;
    std::memset(&sa, 0, sizeof sa);
    sa.sa_handler = SIG_DFL;
    sigemptyset(&sa.sa_mask);
    REQUIRE(sigaction(SIGQUIT, &sa, nullptr) == 0);
    const InstallResult r = install_or_rewrap();
    CHECK(r.what == Wrap::Nothing);
    CHECK_FALSE(r.changed);
    struct sigaction now;
    sigaction(SIGQUIT, nullptr, &now);
    CHECK(now.sa_handler == SIG_DFL);
}
#endif
