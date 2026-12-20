// Scenario thread_exit (ruling 33): threads ended inside layer calls, the way Wine ends them at process exit.
//
// Wine's ntdll quit_handler / abort_thread end every Wine thread with pthread_exit from a signal handler (SIGQUIT), a forced
// unwind that starts wherever the thread is: blocked in a driver wait inside a layer entry point, or waiting for a layer
// queue lock another thread holds. A layer frame that stops the unwind (noexcept, catch-all, no call-site entry) makes the
// C++ runtime call std::terminate: the process aborts. This scenario loads the real layer through the loader (as every
// scenario does) and requires that the process goes on and exits cleanly after:
//   1. a thread blocked in vkWaitForFences on a fence nothing will signal, ended by pthread_exit from a SIGQUIT handler;
//   2. a thread blocked in vkWaitSemaphores on a timeline value nothing will signal, ended by pthread_cancel (or, where the
//      driver's wait is not a cancellation point and the cancel does not land within 5 s, by the signal as in 1);
//   3. (ruling 47) rounds of threads ended by the signal after a random delay (so it lands on arbitrary instructions inside and
//      between layer calls): up to two threads each submitting to its own queue and waiting for it idle (inside the layer they
//      meet on B's queue-lock stripes and the device's queue registry), one thread creating and destroying objects and
//      waiting 50 us on an unsignalled fence (the layer's registries and the blocking-call window, entered and left
//      continuously), and with --windowed one thread presenting frames (acquire / submit / present: the present path);
//      the threads are ended in a random order with random gaps. WDB_SMOKE_THREAD_EXIT_ROUNDS (default 32) and
//      WDB_SMOKE_THREAD_EXIT_MAX_US (default 4000) set the number of rounds and the longest delay; --seed varies the delays;
// then the process ends with exit(), as Wine's does; an abort there (std::terminate) or a hang fails the scenario.
// The SIGQUIT handler is installed the way Wine installs it (SA_SIGINFO | SA_RESTART | SA_ONSTACK, every thread on an
// alternate signal stack) and before the layer loads (install_wine_style_quit_handler, called by main.cpp).
#include <pthread.h>
#include <signal.h>
#include <time.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <cxxabi.h>

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <algorithm>
#include <string>

#include "scenarios.h"
#include "smoke_logic.h"

namespace smoke {

namespace {

std::atomic<uint64_t> g_quits{0};
void quit_handler(int, siginfo_t*, void*) {  // as Wine's quit_handler -> abort_thread -> pthread_exit
    g_quits.fetch_add(1, std::memory_order_relaxed);
    pthread_exit(nullptr);
}

// Wine runs every thread's signal handlers on an alternate stack (SA_ONSTACK). Leaked with the thread.
void use_altstack() {
    stack_t ss{};
    ss.ss_size = 64 * 1024;
    ss.ss_sp = std::malloc(ss.ss_size);
    if (ss.ss_sp) sigaltstack(&ss, nullptr);
}

// Where a thread that did not end is: its kernel wait channel and user PC as library+offset (for the failure message).
std::string where_is(long tid) {
    auto rd = [](const std::string& path) {
        std::string out;
        if (FILE* f = std::fopen(path.c_str(), "r")) {
            char buf[512];
            size_t n = std::fread(buf, 1, sizeof buf - 1, f);
            buf[n] = 0;
            out = buf;
            std::fclose(f);
        }
        while (!out.empty() && (out.back() == '\n' || out.back() == ' ')) out.pop_back();
        return out;
    };
    const std::string base = "/proc/self/task/" + std::to_string(tid) + "/";
    std::string sc = rd(base + "syscall");  // "nr arg1..arg6 sp pc" (or "running")
    std::string where = "wchan=" + rd(base + "wchan") + " syscall=" + sc;
    const size_t sp = sc.rfind(' ');
    if (sp != std::string::npos) {
        const unsigned long long pc = std::strtoull(sc.c_str() + sp + 1, nullptr, 16);
        if (FILE* m = std::fopen("/proc/self/maps", "r")) {
            char line[1024];
            while (std::fgets(line, sizeof line, m)) {
                unsigned long long lo = 0, hi = 0, off = 0;
                char path[512] = "";
                if (std::sscanf(line, "%llx-%llx %*s %llx %*s %*s %511s", &lo, &hi, &off, path) >= 3 && pc >= lo && pc < hi) {
                    char b[600];
                    std::snprintf(b, sizeof b, " pc=%s+0x%llx", path, pc - lo + off);
                    where += b;
                    break;
                }
            }
            std::fclose(m);
        }
    }
    return where;
}

uint64_t env_u64(const char* name, uint64_t dflt) {
    const char* v = std::getenv(name);
    if (!v || !*v) return dflt;
    char* end = nullptr;
    const unsigned long long x = std::strtoull(v, &end, 10);
    return end && *end == 0 ? static_cast<uint64_t>(x) : dflt;
}

struct Job {
    Ctx* c = nullptr;
    VkFence fence = VK_NULL_HANDLE;
    VkSemaphore sem = VK_NULL_HANDLE;
    VkQueue q = VK_NULL_HANDLE;
    void* swap = nullptr;
    std::atomic<int> started{0};
    std::atomic<uint64_t> loops{0};
    std::atomic<long> tid{0};
};

void* wait_fence(void* p) {
    auto* j = static_cast<Job*>(p);
    use_altstack();
    j->tid.store(static_cast<long>(syscall(SYS_gettid)));
    j->started.store(1);
    (void)vk.WaitForFences(j->c->dev, 1, &j->fence, VK_TRUE, UINT64_MAX);
    return reinterpret_cast<void*>(1);  // a return means the wait ended: not expected
}

void* wait_sem(void* p) {
    auto* j = static_cast<Job*>(p);
    pthread_setcancelstate(PTHREAD_CANCEL_ENABLE, nullptr);
    j->tid.store(static_cast<long>(syscall(SYS_gettid)));
    j->started.store(1);
    auto wi = sinit<VkSemaphoreWaitInfo>(VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO);
    const uint64_t v = 1;
    wi.semaphoreCount = 1;
    wi.pSemaphores = &j->sem;
    wi.pValues = &v;
    for (;;) (void)vk.WaitSemaphores(j->c->dev, &wi, UINT64_MAX);
    return nullptr;
}

void* hammer(void* p) {
    auto* j = static_cast<Job*>(p);
    use_altstack();
    j->tid.store(static_cast<long>(syscall(SYS_gettid)));
    j->started.store(1);
    for (;;) {
        (void)vk.QueueSubmit(j->q, 0, nullptr, VK_NULL_HANDLE);
        (void)vk.QueueWaitIdle(j->q);
        j->loops.fetch_add(1, std::memory_order_relaxed);
    }
    return nullptr;
}

void* objects(void* p) {
    auto* j = static_cast<Job*>(p);
    use_altstack();
    j->tid.store(static_cast<long>(syscall(SYS_gettid)));
    j->started.store(1);
    for (;;) {
        auto ci = sinit<VkSemaphoreCreateInfo>(VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO);
        VkSemaphore s = VK_NULL_HANDLE;
        if (vk.CreateSemaphore(j->c->dev, &ci, nullptr, &s) == VK_SUCCESS) vk.DestroySemaphore(j->c->dev, s, nullptr);
        (void)vk.GetFenceStatus(j->c->dev, j->fence);
        (void)vk.WaitForFences(j->c->dev, 1, &j->fence, VK_TRUE, 50000);  // unsignalled: times out after 50 us
        j->loops.fetch_add(1, std::memory_order_relaxed);
    }
    return nullptr;
}

void* presenter(void* p) {
    auto* j = static_cast<Job*>(p);
    use_altstack();
    j->tid.store(static_cast<long>(syscall(SYS_gettid)));
    j->started.store(1);
    for (uint32_t f = 0;; ++f) {
        try {
            thread_exit_swap_frame(j->swap, f);
        } catch (abi::__forced_unwind&) {
            throw;  // the thread is being ended: let the unwind go on
        } catch (...) {
            // An earlier round ended a presenter mid-frame (an image acquired and never presented, a fence never
            // signalled): frames may fail from then on. Keep calling into the layer until this thread is ended.
            (void)vk.QueueWaitIdle(j->q);
            usleep(1000);
        }
        j->loops.fetch_add(1, std::memory_order_relaxed);
    }
    return nullptr;
}

void wait_started(const Job& j) {
    for (int i = 0; i < 5000 && !j.started.load(); ++i) usleep(1000);
    usleep(50000);  // inside the call
}

// Joins within `ms`; false if the thread is still running.
bool join_within(pthread_t t, int ms, void** rv) {
    timespec dl{};
    clock_gettime(CLOCK_REALTIME, &dl);
    dl.tv_sec += ms / 1000;
    dl.tv_nsec += static_cast<long>(ms % 1000) * 1000000L;
    if (dl.tv_nsec >= 1000000000L) {
        dl.tv_sec += 1;
        dl.tv_nsec -= 1000000000L;
    }
    return pthread_timedjoin_np(t, rv, &dl) == 0;
}

}  // namespace

void install_wine_style_quit_handler() {
    // wdb_smoke links libgcc statically, like the layer: its private _Unwind_SetGR aborts on another unwinder's context until
    // its own unwinder has run once (guard.h prime_unwinder). The presenter's catch (abi::__forced_unwind&) is reached by a
    // forced unwind the layer's unwinder resumes (seen on RADV, 2026-11-18): prime this copy too.
    try {
        throw 0;
    } catch (int) {
    }
    struct sigaction sa{};
    sa.sa_sigaction = quit_handler;
    sa.sa_flags = SA_SIGINFO | SA_RESTART | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    sigaddset(&sa.sa_mask, SIGINT);  // Wine blocks its server signals (SIGINT, SIGHUP, SIGUSR1, SIGUSR2, ...) in its handlers
    sigaddset(&sa.sa_mask, SIGUSR1);
    sigaddset(&sa.sa_mask, SIGUSR2);
    sigaction(SIGQUIT, &sa, nullptr);
}

void sc_thread_exit(Ctx& c) {
    // Normally installed before the layer loaded (main.cpp); installed here too for --no-fork runs after other scenarios
    // (the layer wraps it again at its next device or swapchain creation).
    struct sigaction cur{};
    sigaction(SIGQUIT, nullptr, &cur);
    if (!(cur.sa_flags & SA_SIGINFO) && cur.sa_handler == SIG_DFL) install_wine_style_quit_handler();
    use_altstack();
    std::printf("THREAD_EXIT handler=%s\n", (cur.sa_flags & SA_SIGINFO) && cur.sa_sigaction != quit_handler ? "wrapped" : "own");

    set_stage("thread_exit: pthread_exit from a signal handler inside vkWaitForFences");
    {
        Res<VkFence> f = c.fence(false);
        Job j;
        j.c = &c;
        j.fence = f;
        pthread_t t;
        if (pthread_create(&t, nullptr, wait_fence, &j) != 0) throw Fail("pthread_create failed");
        wait_started(j);
        pthread_kill(t, SIGQUIT);
        void* rv = reinterpret_cast<void*>(2);
        if (!join_within(t, 10000, &rv)) throw Fail("the fence waiter did not end after SIGQUIT -> pthread_exit");
        if (rv != nullptr) throw Fail("the fence waiter returned instead of ending by pthread_exit");
        std::printf("THREAD_EXIT case=fence_wait how=signal_pthread_exit ok=1\n");
    }

    set_stage("thread_exit: pthread_cancel inside vkWaitSemaphores");
    {
        Res<VkSemaphore> s = c.semaphore(true, 0);
        Job j;
        j.c = &c;
        j.sem = s;
        pthread_t t;
        if (pthread_create(&t, nullptr, wait_sem, &j) != 0) throw Fail("pthread_create failed");
        wait_started(j);
        pthread_cancel(t);
        void* rv = nullptr;
        const char* how = "pthread_cancel";
        if (!join_within(t, 5000, &rv)) {
            how = "pthread_cancel_not_delivered_then_signal";
            pthread_kill(t, SIGQUIT);
            if (!join_within(t, 10000, &rv)) throw Fail("the semaphore waiter did not end after pthread_cancel and SIGQUIT");
        } else if (rv != PTHREAD_CANCELED) {
            throw Fail("the semaphore waiter ended without being cancelled");
        }
        std::printf("THREAD_EXIT case=semaphore_wait how=%s ok=1\n", how);
    }

    set_stage("thread_exit: random rounds");
    {
        const uint64_t rounds = env_u64("WDB_SMOKE_THREAD_EXIT_ROUNDS", 32);
        const uint64_t max_us = env_u64("WDB_SMOKE_THREAD_EXIT_MAX_US", 4000);
        const bool present = c.opt.windowed && c.caps.swapchain;
        void* swap = present ? thread_exit_swap_new(c) : nullptr;  // on the main thread; Q(0) is then the presenter's
        const size_t first_q = present ? 1 : 0;
        const size_t nq = c.queues.size() > first_q ? std::min<size_t>(2, c.queues.size() - first_q) : 0;
        // Never destroyed: a thread that cannot end (below) may still use it, and the process ends with exit() anyway.
        Res<VkFence>* f = new Res<VkFence>(c.fence(false));
        uint64_t submits = 0, objs = 0, frames = 0, kills = 0, done_rounds = 0;
        int stuck = 0;
        std::string stuck_where;
        for (uint64_t round = 0; round < rounds && !stuck; ++round) {
            if ((round & 15) == 0) set_stage("thread_exit: random rounds %llu / %llu", static_cast<unsigned long long>(round), static_cast<unsigned long long>(rounds));
            Job* j = new Job[4];  // leaked when a thread is stuck (it may still read its Job)
            pthread_t t[4];
            void* (*fn[4])(void*) = {nullptr, nullptr, nullptr, nullptr};
            int n = 0;
            for (size_t k = 0; k < nq; ++k) {
                j[n].q = c.Q(first_q + k).q;
                fn[n++] = hammer;
            }
            j[n].fence = f->get();
            fn[n++] = objects;
            if (present) {
                j[n].swap = swap;
                j[n].q = c.Q(0).q;
                fn[n++] = presenter;
            }
            for (int i = 0; i < n; ++i) {
                j[i].c = &c;
                if (pthread_create(&t[i], nullptr, fn[i], &j[i]) != 0) throw Fail("pthread_create failed");
            }
            for (int i = 0; i < n; ++i)
                for (int w = 0; w < 5000 && !j[i].started.load(); ++w) usleep(1000);
            usleep(static_cast<useconds_t>(input_word(c.opt.seed, 7, round) % (max_us + 1)));
            const int first = static_cast<int>(input_word(c.opt.seed, 8, round) % static_cast<uint32_t>(n));
            for (int k = 0; k < n; ++k) {
                const int i = (first + k) % n;
                pthread_kill(t[i], SIGQUIT);
                ++kills;
                if (k + 1 < n) usleep(static_cast<useconds_t>(input_word(c.opt.seed, 9, round * 4 + static_cast<uint64_t>(k)) % 200));
            }
            for (int i = 0; i < n; ++i) {
                void* rv = reinterpret_cast<void*>(2);
                if (!join_within(t[i], 10000, &rv)) {
                    // A thread that cannot end: blocked inside the DRIVER on a driver lock that a thread ended earlier still holds
                    // (seen on lavapipe: vkGetFenceStatus waiting for the device mutex of a thread ended inside vkQueueWaitIdle).
                    // With ruling 47 its SIGQUIT is deferred while it is inside the layer call, so it waits on; without the layer
                    // the signal would end it there and the lock would stay taken all the same. Under Wine the process then ends
                    // with exit() regardless. Recorded (stuck=, stuck_where=), and the scenario goes straight to the exit step,
                    // which must still be clean; a layer-side cause shows in stuck_where (a pc in the layer).
                    ++stuck;
                    if (stuck_where.empty()) stuck_where = "round " + std::to_string(round) + " thread " + std::to_string(i) + " " + where_is(j[i].tid.load());
                    continue;
                }
                if (rv != nullptr) throw Fail("a thread returned instead of ending by pthread_exit (round " + std::to_string(round) + ")");
            }
            for (int i = 0; i < n; ++i) {
                if (fn[i] == hammer) submits += j[i].loops.load();
                else if (fn[i] == objects) objs += j[i].loops.load();
                else frames += j[i].loops.load();
            }
            if (!stuck) delete[] j;
            ++done_rounds;
        }
        std::printf("THREAD_EXIT case=random how=signal_pthread_exit rounds=%llu queue_threads=%zu present=%d kills=%llu handler_runs=%llu "
                    "max_delay_us=%llu seed=%llu submits=%llu object_loops=%llu frames=%llu ok=1 stuck=%d stuck_where=\"%s\"\n",
                    static_cast<unsigned long long>(done_rounds), nq, present ? 1 : 0, static_cast<unsigned long long>(kills),
                    static_cast<unsigned long long>(g_quits.load()), static_cast<unsigned long long>(max_us),
                    static_cast<unsigned long long>(c.opt.seed), static_cast<unsigned long long>(submits),
                    static_cast<unsigned long long>(objs), static_cast<unsigned long long>(frames), stuck, stuck_where.c_str());
    }

    // As Wine: the process ends with exit() (atexit handlers and library destructors run, the layer's included) while the
    // device and the state the ended threads left behind are still there. No device teardown: a driver may keep an internal
    // lock that an ended thread held (seen on NVIDIA: the next vkDestroy* after a thread ended in vkWaitForFences hung).
    // The parent judges the exit: a crash or a non-zero status after this result fails the scenario (main.cpp run_forked).
    set_stage("thread_exit: process exit with the ended threads' state in place");
    std::fflush(stdout);
    if (g_child_result_fd >= 0) {
        const std::string msg = encode_child_result("pass", "", 0);
        ssize_t w = write(g_child_result_fd, msg.data(), msg.size());
        (void)w;
        std::exit(0);
    }
}

}  // namespace smoke
