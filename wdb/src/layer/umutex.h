// Ruling 33 (forced unwind), the contended-lock case: mutexes whose blocking lock leaves a call-site entry.
//
// glibc declares pthread_mutex_lock / pthread_mutex_clocklock / pthread_mutex_timedlock __THROWNL (noexcept in C++), so a
// caller frame with cleanups (a unique_lock, a guard) gets no call-site entry for the lock call. When Wine ends a thread
// with pthread_exit from a signal handler while that thread WAITS for a contended layer mutex, the forced unwind leaves
// pthread_mutex_lock's frame, finds no entry in the caller's LSDA and calls std::terminate (abort, core dump at exit).
// The mutexes below call the blocking lock through a volatile pointer to a function type that is not noexcept: the
// compiler cannot prove the call nothrow and emits a call-site entry, so the unwind runs the caller's cleanups and passes
// on (the dirty tracker's ioctl does the same: dirty.cpp unwindable_ioctl). try_lock and unlock never block: unchanged.
// Drop-in for std::mutex / std::timed_mutex with std::lock_guard / std::unique_lock (not std::condition_variable, which
// needs std::mutex: such mutexes wait in pthread_cond_wait, a cancellation point glibc does not declare noexcept).
#pragma once

#include <pthread.h>
#include <time.h>

#include <chrono>
#include <system_error>

namespace wdb {

namespace umx {
using LockFn = int (*)(pthread_mutex_t*);
inline int lock(pthread_mutex_t* m) {
    LockFn volatile f = &pthread_mutex_lock;
    return f(m);
}
// ThreadSanitizer (GCC 14's libtsan) does not intercept pthread_mutex_clocklock: a lock taken through it is invisible to
// TSan, and the unlock that follows is reported as "unlock of an unlocked mutex" in every AFR run of the sanitizer bench.
// Sanitizer builds therefore take the polling path below (try_lock, which TSan sees). Release builds are unchanged.
#if defined(__SANITIZE_THREAD__)
#define WDB_UMX_TSAN 1
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define WDB_UMX_TSAN 1
#endif
#endif
#if defined(__linux__) && !defined(WDB_UMX_TSAN)
#define WDB_UMX_CLOCKLOCK 1
#endif
#if defined(WDB_UMX_CLOCKLOCK)
using ClockLockFn = int (*)(pthread_mutex_t*, clockid_t, const struct timespec*);
// CLOCK_MONOTONIC: the deadline of try_lock_for / steady_clock.
inline int lock_until_mono(pthread_mutex_t* m, const struct timespec* abs) {
    ClockLockFn volatile f = &pthread_mutex_clocklock;
    return f(m, CLOCK_MONOTONIC, abs);
}
#endif
}  // namespace umx

class UMutex {
public:
    UMutex() = default;
    UMutex(const UMutex&) = delete;
    UMutex& operator=(const UMutex&) = delete;
    ~UMutex() { pthread_mutex_destroy(&m_); }
    void lock() {
        if (int r = umx::lock(&m_)) throw std::system_error(r, std::system_category(), "pthread_mutex_lock");
    }
    bool try_lock() noexcept { return pthread_mutex_trylock(&m_) == 0; }
    void unlock() noexcept { pthread_mutex_unlock(&m_); }
    pthread_mutex_t* native_handle() noexcept { return &m_; }

protected:
    pthread_mutex_t m_ = PTHREAD_MUTEX_INITIALIZER;
};

class UTimedMutex : public UMutex {
public:
    template <class Rep, class Period>
    bool try_lock_for(const std::chrono::duration<Rep, Period>& d) {
        return try_lock_until(std::chrono::steady_clock::now() + std::chrono::ceil<std::chrono::steady_clock::duration>(d));
    }
    template <class Clock, class Dur>
    bool try_lock_until(const std::chrono::time_point<Clock, Dur>& t) {
        // Every clock is waited for on the steady clock (the layer only uses durations and steady_clock).
        const auto left = t - Clock::now();
        const auto dl = std::chrono::steady_clock::now() + std::chrono::ceil<std::chrono::steady_clock::duration>(left);
#if defined(WDB_UMX_CLOCKLOCK)
        const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(dl.time_since_epoch()).count();
        struct timespec ts;
        ts.tv_sec = static_cast<time_t>(ns / 1000000000);
        ts.tv_nsec = static_cast<long>(ns % 1000000000);
        if (ts.tv_sec < 0) ts.tv_sec = ts.tv_nsec = 0;
        return umx::lock_until_mono(&m_, &ts) == 0;
#else
        // No clocklock (macOS host builds, ThreadSanitizer builds): poll with try_lock.
        for (;;) {
            if (try_lock()) return true;
            if (std::chrono::steady_clock::now() >= dl) return false;
            struct timespec sl{0, 100000};
            nanosleep(&sl, nullptr);
        }
#endif
    }
};

}  // namespace wdb
