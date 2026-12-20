// Defect 2 (2026-11-18, Proton on the RTX 5080): Wine ends its threads with pthread_exit while one may be blocked inside a
// layer entry point (DXVK's queue thread in hw_vkWaitSemaphores -> guard_ret -> the driver's wait). glibc's forced unwind
// must pass through the layer's guards (guard.h WDB_RETHROW_FORCED_UNWIND, no noexcept frame): before the fix the C++
// runtime called std::terminate and the process aborted. Each case runs in a forked child, so an abort is a failed CHECK,
// not a crashed test binary; RAII locks taken inside the guarded call must be free afterwards.
#include "doctest/doctest.h"

#include <cstdlib>  // defines __GLIBC__ / __GLIBCXX__ for the check below

#if defined(__linux__) && defined(__GLIBC__) && defined(__GLIBCXX__)

#include <pthread.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <mutex>

#include "layer/guard.h"
#include "layer/mirror/state.h"
#include "layer/umutex.h"

namespace {

std::mutex g_layer_mu;  // stands for a layer mutex held across the blocking driver call (qmu, a B-queue lock)
std::atomic<int> g_in_callee{0};

// The fake driver: blocks in a cancellation point until cancelled, or leaves through pthread_exit as Wine's quit_handler does.
int fake_driver_wait(bool self_exit) {
    g_in_callee.store(1);
    if (self_exit) pthread_exit(nullptr);
    for (;;) pause();  // cancellation point
    return 0;
}

enum class How { CancelRet, CancelVoid, CancelGuarded, ExitRet };

void* worker(void* arg) {
    const How how = *static_cast<How*>(arg);
    switch (how) {
        case How::CancelRet:
        case How::ExitRet:
            (void)wdb::mirror::guard_ret<int>("test::wait", -1, [&] {
                std::lock_guard<std::mutex> lk(g_layer_mu);
                return fake_driver_wait(how == How::ExitRet);
            });
            break;
        case How::CancelVoid:
            wdb::mirror::guard_void("test::wait_void", [&] {
                std::unique_lock<std::mutex> lk(g_layer_mu);
                (void)fake_driver_wait(false);
            });
            break;
        case How::CancelGuarded:
            (void)wdb::guarded("test::guarded", [&] {
                std::lock_guard<std::mutex> lk(g_layer_mu);
                (void)fake_driver_wait(false);
            });
            break;
    }
    return reinterpret_cast<void*>(42);  // never reached: the unwind ends the thread
}

// 0: clean (the thread ended through the unwind, the lock is free); otherwise a code naming what went wrong.
int child(How how) {
    pthread_t t;
    if (pthread_create(&t, nullptr, worker, &how) != 0) return 10;
    while (!g_in_callee.load()) usleep(1000);
    usleep(20000);  // inside pause() (or already exited)
    if (how != How::ExitRet) pthread_cancel(t);
    void* rv = nullptr;
    if (pthread_join(t, &rv) != 0) return 11;
    if (how != How::ExitRet && rv != PTHREAD_CANCELED) return 12;
    if (!g_layer_mu.try_lock()) return 13;  // the unwind must have released the RAII lock
    g_layer_mu.unlock();
    return 0;
}

int run_in_child(How how) {
    const pid_t pid = fork();
    if (pid == 0) _exit(child(how));
    int st = 0;
    if (pid < 0 || waitpid(pid, &st, 0) != pid) return -1;
    if (WIFSIGNALED(st)) return 100 + WTERMSIG(st);  // 106: SIGABRT (std::terminate)
    return WIFEXITED(st) ? WEXITSTATUS(st) : -2;
}

}  // namespace

TEST_CASE("forced unwind: a thread cancelled inside guard_ret leaves cleanly and releases the layer's lock") {
    CHECK(run_in_child(How::CancelRet) == 0);
}
TEST_CASE("forced unwind: guard_void") { CHECK(run_in_child(How::CancelVoid) == 0); }
TEST_CASE("forced unwind: guarded (guard.h)") { CHECK(run_in_child(How::CancelGuarded) == 0); }
TEST_CASE("forced unwind: pthread_exit inside the guarded callee (Wine's quit_handler)") { CHECK(run_in_child(How::ExitRet) == 0); }

TEST_CASE("forced unwind: ordinary exceptions are still swallowed") {
    CHECK(wdb::mirror::guard_ret<int>("test::throw", -7, []() -> int { throw 5; }) == -7);
    CHECK_FALSE(wdb::guarded("test::throw", [] { throw 5; }));
}

// Ruling 33, the contended-lock case: Wine's quit signal ends a thread (pthread_exit in the handler) while it WAITS for a
// contended layer mutex inside a guarded call. With the umutex.h types the lock call keeps a call-site entry: the unwind runs
// the guard's frame and the RAII locks the thread already holds are released.
namespace {

wdb::UMutex g_contended;            // held by the main thread: the worker blocks in its lock()
wdb::UTimedMutex g_contended_timed;  // ... or in try_lock_for (pthread_mutex_clocklock)
std::mutex g_std_contended;          // control: std::mutex (no call-site entry for pthread_mutex_lock)
wdb::UMutex g_held_by_worker;        // taken by the worker before it blocks: must be free after the unwind
std::atomic<int> g_about_to_block{0};

void quit_handler(int) { pthread_exit(nullptr); }  // as Wine's ntdll quit_handler / abort_thread

enum class Lock { Plain, Timed, Std };

void* contended_worker(void* arg) {
    const Lock which = *static_cast<Lock*>(arg);
    (void)wdb::mirror::guard_ret<int>("test::contended", -1, [&] {
        std::lock_guard<wdb::UMutex> held(g_held_by_worker);
        g_about_to_block.store(1);
        switch (which) {
            case Lock::Plain: {
                std::unique_lock<wdb::UMutex> lk(g_contended);
                return 1;
            }
            case Lock::Timed: {
                std::unique_lock<wdb::UTimedMutex> lk(g_contended_timed, std::defer_lock);
                while (!lk.try_lock_for(std::chrono::seconds(5))) {
                }
                return 2;
            }
            case Lock::Std: {
                std::unique_lock<std::mutex> lk(g_std_contended);
                return 3;
            }
        }
        return 0;
    });
    return reinterpret_cast<void*>(42);
}

int contended_child(Lock which) {
    struct sigaction sa{};
    sa.sa_handler = quit_handler;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGUSR2, &sa, nullptr) != 0) return 20;
    g_contended.lock();
    g_contended_timed.lock();
    g_std_contended.lock();
    pthread_t t;
    if (pthread_create(&t, nullptr, contended_worker, &which) != 0) return 21;
    while (!g_about_to_block.load()) usleep(1000);
    usleep(50000);  // inside the futex wait of the contended lock
    pthread_kill(t, SIGUSR2);
    void* rv = reinterpret_cast<void*>(1);
    if (pthread_join(t, &rv) != 0) return 22;
    if (rv != nullptr) return 23;                // pthread_exit(nullptr), not a normal return
    if (!g_held_by_worker.try_lock()) return 24;  // the unwind released the worker's RAII lock
    g_held_by_worker.unlock();
    return 0;
}

int run_contended(Lock which) {
    const pid_t pid = fork();
    if (pid == 0) _exit(contended_child(which));
    int st = 0;
    if (pid < 0 || waitpid(pid, &st, 0) != pid) return -1;
    if (WIFSIGNALED(st)) return 100 + WTERMSIG(st);  // 106: SIGABRT (std::terminate)
    return WIFEXITED(st) ? WEXITSTATUS(st) : -2;
}

}  // namespace

// ThreadSanitizer delivers an asynchronous signal only at its own synchronisation points, not to a thread blocked inside
// its pthread_mutex_lock interceptor: the worker never receives SIGUSR2, the main thread waits in pthread_join and the
// child hangs (mirror_unit stopped there under TSan on w8-base 6a4eb5f and join-h alike, 2026-11-18). These three cases
// therefore do not run in a TSan build; the ASan + UBSan build and the normal build run them.
#if defined(__SANITIZE_THREAD__)
constexpr bool kTsanBuild = true;
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
constexpr bool kTsanBuild = true;
#else
constexpr bool kTsanBuild = false;
#endif
#else
constexpr bool kTsanBuild = false;
#endif
#define WDB_SKIP_CONTENDED_UNDER_TSAN()                                                                          \
    do {                                                                                                         \
        if (kTsanBuild) {                                                                                        \
            MESSAGE("not run under ThreadSanitizer (a signal never reaches a thread blocked in a mutex lock)");  \
            return;                                                                                              \
        }                                                                                                        \
    } while (0)
TEST_CASE("forced unwind: a thread ended while it waits for a contended wdb::UMutex (ruling 33)") {
    WDB_SKIP_CONTENDED_UNDER_TSAN();
    CHECK(run_contended(Lock::Plain) == 0);
}
TEST_CASE("forced unwind: ... a contended wdb::UTimedMutex in try_lock_for") {
    WDB_SKIP_CONTENDED_UNDER_TSAN();
    CHECK(run_contended(Lock::Timed) == 0);
}
TEST_CASE("forced unwind: control, std::mutex (reported, not required)") {
    WDB_SKIP_CONTENDED_UNDER_TSAN();
    const int r = run_contended(Lock::Std);
    MESSAGE("std::mutex contended-lock forced unwind: child result " << r << " (106 = std::terminate, the case umutex.h closes)");
}

#endif
