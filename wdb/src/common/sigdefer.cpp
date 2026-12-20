// Ruling 47: the deferred thread-ending signal (sigdefer.h).
#include "common/sigdefer.h"

#include "common/log.h"

#include <errno.h>
#if defined(__linux__)
#include <dlfcn.h>
#include <link.h>
#endif
#include <pthread.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/syscall.h>
#endif

#include <atomic>
#include <cstring>

namespace wdb::sig {

pthread_key_t g_key;
std::atomic<bool> g_ready{false};

namespace {

std::atomic<bool> g_enabled{true};

// The application's handler the wrapper chains to. A re-wrap writes the next slot and then publishes it, so a delivery that
// is reading the previous one is never torn (slots are reused only after 8 re-wraps).
struct Orig {
    void (*action)(int, siginfo_t*, void*);
    void (*handler)(int);
    bool siginfo;
};
Orig g_slots[8];
std::atomic<int> g_cur{-1};
std::atomic<int> g_next{0};
pthread_mutex_t g_install_mu = PTHREAD_MUTEX_INITIALIZER;  // install_or_rewrap only (never the signal path)

std::atomic<uint64_t> g_deferred{0}, g_reraised{0}, g_chained{0}, g_wraps{0}, g_untracked{0};

// The per-thread slots: static (no allocation on the call path), claimed at a thread's first layer call, released by the key's
// destructor at thread exit. 4096 threads that called the layer at the same time; past that a thread is not tracked
// (counted in stats().untracked).
constexpr int kSlots = 4096;
Tls g_pool[kSlots];
std::atomic<unsigned char> g_used[kSlots];
std::atomic<int> g_hint{0};

void release(void* p) {
    Tls* t = static_cast<Tls*>(p);
    const long i = t - g_pool;
    if (i < 0 || i >= kSlots) return;
    t->depth = t->pending = t->exiting = 0;
    g_used[i].store(0, std::memory_order_release);
}

// The wrapper and the key's destructor must stay mapped for the life of the process: the loader dlcloses the layer at the
// last vkDestroyInstance. RTLD_NODELETE on the object that holds this code (the layer; the main program in unit tests).
bool pin_self() {
#if defined(__linux__)
    Dl_info info;
    if (!dladdr(reinterpret_cast<void*>(&release), &info) || !info.dli_fname) return false;
    struct Main {
        static int cb(struct dl_phdr_info* pi, size_t, void* data) {
            *static_cast<ElfW(Addr)*>(data) = pi->dlpi_addr;
            return 1;  // the first object is the main program
        }
    };
    ElfW(Addr) main_base = 0;
    dl_iterate_phdr(&Main::cb, &main_base);
    if (reinterpret_cast<ElfW(Addr)>(info.dli_fbase) == main_base) return true;
    return dlopen(info.dli_fname, RTLD_NOW | RTLD_NOLOAD | RTLD_NODELETE) != nullptr;
#else
    return true;
#endif
}

// The state of the interrupted thread, for the signal handler: never claims (no slot yet: the thread is outside the layer).
inline Tls* peek() noexcept {
    if (!g_ready.load(std::memory_order_acquire)) return nullptr;
    return static_cast<Tls*>(pthread_getspecific(g_key));
}

void call_orig(int signo, siginfo_t* si, void* uc) {
    const int i = g_cur.load(std::memory_order_acquire);
    if (i < 0) return;
    const Orig& o = g_slots[i];
    if (o.siginfo) {
        if (o.action) o.action(signo, si, uc);
    } else if (o.handler) {
        o.handler(signo);
    }
}

// True when %fs is not glibc's thread pointer: a Wine WoW64 thread interrupted in 32-bit code runs with its 32-bit %fs
// selector loaded (Wine's own init_handler restores the 64-bit one). glibc's threads run with selector 0 and the base set
// through arch_prctl. Such a thread cannot be inside the layer, and its thread-local storage must not be touched.
inline bool foreign_fs() noexcept {
#if defined(__x86_64__)
    unsigned short fs;
    asm volatile("mov %%fs, %0" : "=r"(fs));
    return fs != 0;
#else
    return false;
#endif
}

void wrapper(int signo, siginfo_t* si, void* uc) {
    if (foreign_fs()) {
        g_chained.fetch_add(1, std::memory_order_relaxed);
        call_orig(signo, si, uc);
        return;
    }
    const int saved_errno = errno;
    Tls* const tp = peek();
    if (!tp) {
        g_chained.fetch_add(1, std::memory_order_relaxed);
        call_orig(signo, si, uc);
        errno = saved_errno;
        return;
    }
    Tls& t = *tp;
    if (on_signal(t.depth, g_enabled.load(std::memory_order_relaxed), t.exiting != 0) == Act::Defer) {
        t.pending = 1;
        g_deferred.fetch_add(1, std::memory_order_relaxed);
        errno = saved_errno;
        return;
    }
    t.pending = 0;
    g_chained.fetch_add(1, std::memory_order_relaxed);
    t.exiting = 1;  // the handler may end the thread (pthread_exit): nothing in the unwind defers or re-raises
    std::atomic_signal_fence(std::memory_order_seq_cst);
    call_orig(signo, si, uc);
    std::atomic_signal_fence(std::memory_order_seq_cst);
    t.exiting = 0;  // it returned: the thread lives on
    errno = saved_errno;
}

}  // namespace

Tls* claim() {
    const int h = g_hint.load(std::memory_order_relaxed);
    for (int k = 0; k < kSlots; ++k) {
        const int i = (h + k) % kSlots;
        unsigned char z = 0;
        if (g_used[i].load(std::memory_order_relaxed) == 0 && g_used[i].compare_exchange_strong(z, 1, std::memory_order_acq_rel)) {
            g_pool[i].depth = g_pool[i].pending = g_pool[i].exiting = 0;
            if (pthread_setspecific(g_key, &g_pool[i]) != 0) {
                g_used[i].store(0, std::memory_order_release);
                break;
            }
            g_hint.store((i + 1) % kSlots, std::memory_order_relaxed);
            return &g_pool[i];
        }
    }
    g_untracked.fetch_add(1, std::memory_order_relaxed);
    return nullptr;
}

void set_enabled(bool on) noexcept { g_enabled.store(on, std::memory_order_relaxed); }
bool enabled() noexcept { return g_enabled.load(std::memory_order_relaxed); }

InstallResult install_or_rewrap() noexcept {
    InstallResult r;
    pthread_mutex_lock(&g_install_mu);
    struct sigaction cur;
    std::memset(&cur, 0, sizeof cur);
    if (sigaction(kSigno, nullptr, &cur) != 0) {
        pthread_mutex_unlock(&g_install_mu);
        return r;
    }
    const bool si = (cur.sa_flags & SA_SIGINFO) != 0;
    const bool dfl_ign = !si && (cur.sa_handler == SIG_DFL || cur.sa_handler == SIG_IGN);
    const bool ours = si && cur.sa_sigaction == &wrapper;
    r.prev_flags = static_cast<unsigned long>(cur.sa_flags);
    r.prev_siginfo = si;
    r.prev_onstack = (cur.sa_flags & SA_ONSTACK) != 0;
    r.what = wrap_decision(enabled(), dfl_ign, ours, (cur.sa_flags & SA_RESETHAND) != 0);
    if (r.what == Wrap::Install && !g_ready.load(std::memory_order_acquire)) {
        // First install: pin the code the handler and the key's destructor live in, then create the key.
        if (!pin_self() || pthread_key_create(&g_key, &release) != 0) {
            r.what = Wrap::Refuse;
            r.pin_failed = true;
        } else {
            g_ready.store(true, std::memory_order_release);
        }
    }
    if (r.what == Wrap::Install) {
        const int slot = g_next.fetch_add(1, std::memory_order_relaxed) & 7;
        g_slots[slot].siginfo = si;
        g_slots[slot].action = si ? cur.sa_sigaction : nullptr;
        g_slots[slot].handler = si ? nullptr : cur.sa_handler;
        g_cur.store(slot, std::memory_order_release);
        struct sigaction w = cur;  // the application's flags (SA_ONSTACK: its alternate stack; SA_RESTART) and mask
        w.sa_flags = cur.sa_flags | SA_SIGINFO;
        w.sa_sigaction = &wrapper;
        if (sigaction(kSigno, &w, nullptr) == 0) {
            r.changed = true;
            g_wraps.fetch_add(1, std::memory_order_relaxed);
        }
    }
    pthread_mutex_unlock(&g_install_mu);
    return r;
}

Stats stats() noexcept {
    return Stats{g_deferred.load(std::memory_order_relaxed), g_reraised.load(std::memory_order_relaxed),
                 g_chained.load(std::memory_order_relaxed), g_wraps.load(std::memory_order_relaxed),
                 g_untracked.load(std::memory_order_relaxed)};
}

void reraise_pending() {
    Tls* const tp = peek();
    if (!tp || !tp->pending || tp->exiting) return;
    tp->pending = 0;
    g_reraised.fetch_add(1, std::memory_order_relaxed);
#if defined(__linux__)
    // Delivered to this thread on the syscall's return (unless the application blocks it: then when it unblocks it).
    syscall(SYS_tgkill, static_cast<long>(getpid()), static_cast<long>(syscall(SYS_gettid)), static_cast<long>(kSigno));
#else
    pthread_kill(pthread_self(), kSigno);
#endif
}

// One SIG_DEFER line whenever the wrapper is (re)installed or refused, and at init whatever happened (docs/MIRROR_LOG_FORMAT.md).
void check(const char* where) {
    const InstallResult r = install_or_rewrap();
    const bool init = std::strcmp(where, "init") == 0;
    if (!r.changed && r.what != Wrap::Refuse && !init) return;
    const char* what = r.what == Wrap::Install ? (r.changed ? (init ? "installed" : "rewrapped") : "install_failed")
                       : r.what == Wrap::AlreadyOurs ? "already"
                       : r.pin_failed                ? "refused_pin"
                       : r.what == Wrap::Refuse      ? "refused_resethand"
                       : !enabled()                  ? "off"
                                                     : "no_handler";
    WDB_LOG_INFO("SIG_DEFER result=%s where=%s signo=%d prev_flags=0x%lx siginfo=%d onstack=%d wraps=%llu", what, where, kSigno,
                 r.prev_flags, r.prev_siginfo ? 1 : 0, r.prev_onstack ? 1 : 0, static_cast<unsigned long long>(stats().wraps));
}

}  // namespace wdb::sig
