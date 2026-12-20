// Mirror mode, WDB_TEST_ISOLATE=got (WP12). See isolate.h for the mechanism and invariant 21.
//
// What is in this file: the thread-local routing flag, the two hook functions the GOT slot(s) point at, dlsym
// resolution, the RAII window that opens/closes around B's vkCreateDevice, run-time verification (drm-client-id via
// fdinfo, then kcmp) and the pure decision helpers.
//
// It also holds the GOT core (docs/WP12_GOT_CORE.md is the contract): scan_got walks the driver's PT_DYNAMIC for the
// JUMP_SLOT / GLOB_DAT relocations of amdgpu_device_initialize(2), and got_store does the single aligned 8-byte atomic
// store into a slot, making a RELRO page writable for just that store.

#include "layer/mirror/isolate.h"

#include "layer/mirror/icd.h"  // snapshot_render_fds / RenderFd for verify_isolation

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>

#include "common/log.h"

#if defined(__linux__)
#include <dlfcn.h>
#include <elf.h>
#include <fcntl.h>
#include <link.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>
#if defined(__has_include)
#if __has_include(<linux/kcmp.h>)
#include <linux/kcmp.h>
#define WDB_HAVE_KCMP 1
#endif
#endif
#endif

namespace wdb::mirror {

const char* to_string(IsoFail f) {
    switch (f) {
        case IsoFail::None: return "none";
        case IsoFail::NoSlot: return "no_slot";
        case IsoFail::NoInit2: return "no_init2";
        case IsoFail::Interposed: return "interposed";
        case IsoFail::Mprotect: return "mprotect";
        case IsoFail::NoCall: return "no_call";
        case IsoFail::Init2Failed: return "init2_failed";
        case IsoFail::MultiCall: return "multi_call";
        case IsoFail::Restore: return "restore";
        case IsoFail::ClientIdShared: return "client_id_shared";
        case IsoFail::Replay: return "replay";
    }
    return "?";
}
const char* to_string(IsoState s) {
    switch (s) {
        case IsoState::Off: return "off";
        case IsoState::TwoCardNoop: return "noop";
        case IsoState::Ran: return "ran";
    }
    return "?";
}
const char* to_string(ClientId c) {
    switch (c) {
        case ClientId::Unknown: return "unknown";
        case ClientId::Unique: return "unique";
        case ClientId::Shared: return "shared";
    }
    return "?";
}

// ---- hook target and routing (invariant 21) ------------------------------------------------------
//
// amdgpu_device_handle is an opaque pointer; we only ever pass it through, so void* is enough and the libdrm headers are
// not needed. The slot(s) point at these hooks for the duration of one window. On a thread without t_isolate set, the
// hook calls the original unchanged, so other threads calling through the slot during the window are unaffected.
//
// The originals are resolved and published ONCE, before the first slot store, and never cleared or changed afterwards:
// whenever any thread can reach a hook through a slot, it finds a valid original. That is also the designed safe state if
// a restore ever fails (reason=restore): the slot keeps pointing at the hook forever, t_isolate is clear on every thread
// from then on, so every call goes straight to the original - behaviour identical to the unpatched slot.

namespace {

using FnInit = int (*)(int, uint32_t*, uint32_t*, void**);
using FnInit2 = int (*)(int, bool, uint32_t*, uint32_t*, void**);
using FnGetFd = int (*)(void*);

thread_local bool t_isolate = false;  // set only on the thread creating device B, inside its window

// One window at a time: the GOT is process-global.
std::mutex g_win_mu;
// Published with release ordering before the first got_store of the first window (the store is itself a release store),
// under g_win_mu; never nulled. The hooks load them with acquire.
std::atomic<FnInit> g_orig_init{nullptr};
std::atomic<FnInit2> g_orig_init2{nullptr};
// Written by the hooks on the window's own thread; read by close() on that same thread, under g_win_mu.
std::atomic<void*> g_b_handle{nullptr};  // the amdgpu_device_handle a routed call returned (for amdgpu_device_get_fd)
std::atomic<int> g_calls{0};
std::atomic<int> g_init2_failures{0};

// Bind the hooks to this libdrm (under g_win_mu). First window: publish; later windows: the same libdrm is required,
// because a slot that could not be restored may still route to the published originals.
bool bind_originals(FnInit init, FnInit2 init2) {
    FnInit2 have2 = g_orig_init2.load(std::memory_order_acquire);
    if (!have2) {
        g_orig_init.store(init, std::memory_order_release);
        g_orig_init2.store(init2, std::memory_order_release);  // init2 last: non-null init2 implies both are published
        return true;
    }
    return have2 == init2 && g_orig_init.load(std::memory_order_acquire) == init;
}

// RADV imports amdgpu_device_initialize; route it through amdgpu_device_initialize2(fd, false, ...) on the flagged thread.
extern "C" int wdb_iso_hook_init(int fd, uint32_t* maj, uint32_t* min, void** dev) {
    if (t_isolate) {
        FnInit2 i2 = g_orig_init2.load(std::memory_order_acquire);
        if (i2) {
            int r = i2(fd, false, maj, min, dev);
            if (r == 0) {
                if (dev) g_b_handle.store(*dev, std::memory_order_release);
                g_calls.fetch_add(1, std::memory_order_relaxed);
                return r;  // isolated handle: do NOT also call the original
            }
            g_init2_failures.fetch_add(1, std::memory_order_relaxed);
            // init2 failed: fall through to the original (close() turns this into reason=init2_failed).
        }
    }
    // Never null once any slot points here (published before the first store, never cleared); -1 is unreachable.
    FnInit o = g_orig_init.load(std::memory_order_acquire);
    return o ? o(fd, maj, min, dev) : -1;
}

// RADV may instead import amdgpu_device_initialize2 directly; force dedup off on the flagged thread.
extern "C" int wdb_iso_hook_init2(int fd, bool dedup, uint32_t* maj, uint32_t* min, void** dev) {
    FnInit2 o = g_orig_init2.load(std::memory_order_acquire);
    if (!o) return -1;
    if (t_isolate) {
        int r = o(fd, false, maj, min, dev);
        if (r == 0) {
            if (dev) g_b_handle.store(*dev, std::memory_order_release);
            g_calls.fetch_add(1, std::memory_order_relaxed);
        } else {
            g_init2_failures.fetch_add(1, std::memory_order_relaxed);
            r = o(fd, dedup, maj, min, dev);  // retry with the caller's dedup choice
        }
        return r;
    }
    return o(fd, dedup, maj, min, dev);
}

void* target_hook(const std::string& sym) {
    if (sym == "amdgpu_device_initialize2") return reinterpret_cast<void*>(&wdb_iso_hook_init2);
    return reinterpret_cast<void*>(&wdb_iso_hook_init);
}

[[maybe_unused]] std::string read_small_file(const std::string& path) {
    std::string out;
#if defined(__linux__)
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return out;
    char buf[4096];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) out.append(buf, n);
    std::fclose(f);
#else
    (void)path;
#endif
    return out;
}

}  // namespace

// ---- pure helpers (unit-tested) ------------------------------------------------------------------

std::string fdinfo_value(const std::string& text, const char* key) {
    const size_t klen = std::strlen(key);
    size_t i = 0;
    while (i < text.size()) {
        size_t eol = text.find('\n', i);
        if (eol == std::string::npos) eol = text.size();
        // A line "key:\t<value>" or "key: <value>".
        if (eol - i > klen && text.compare(i, klen, key) == 0 && text[i + klen] == ':') {
            size_t v = i + klen + 1;
            while (v < eol && (text[v] == ' ' || text[v] == '\t')) ++v;
            size_t e = eol;
            while (e > v && (text[e - 1] == ' ' || text[e - 1] == '\t' || text[e - 1] == '\r')) --e;
            return text.substr(v, e - v);
        }
        i = eol + 1;
    }
    return "";
}

ClientId judge_client_ids(const std::string& b, const std::vector<std::string>& others) {
    if (b.empty()) return ClientId::Unknown;
    bool any_unknown = others.empty();  // no evidence never means "distinct"
    for (const std::string& o : others) {
        if (o.empty()) any_unknown = true;
        else if (o == b) return ClientId::Shared;
    }
    return any_unknown ? ClientId::Unknown : ClientId::Unique;
}

ClientId judge_file_compare(const std::vector<int>& cmp) {
    bool any_unknown = cmp.empty();  // no evidence never means "distinct"
    for (int c : cmp) {
        if (c == 0) return ClientId::Shared;  // same open file description => same VM
        if (c < 0) any_unknown = true;
    }
    return any_unknown ? ClientId::Unknown : ClientId::Unique;
}

IsoFail judge_window(int calls, int init2_failures, bool restored) {
    if (!restored) return IsoFail::Restore;
    if (init2_failures > 0) return IsoFail::Init2Failed;
    if (calls < 1) return IsoFail::NoCall;
    if (calls > 1) return IsoFail::MultiCall;
    return IsoFail::None;
}

// ---- GOT slots (docs/WP12_GOT_CORE.md) -----------------------------------------------------------

#if defined(__linux__)
namespace {

// One /proc/self/maps entry.
struct MapEntry {
    uintptr_t lo = 0, hi = 0;
    int prot = 0;  // PROT_* from the "rwx" field
};

std::vector<MapEntry> read_maps() {
    std::vector<MapEntry> out;
    const std::string maps = read_small_file("/proc/self/maps");
    size_t i = 0;
    while (i < maps.size()) {
        size_t eol = maps.find('\n', i);
        if (eol == std::string::npos) eol = maps.size();
        unsigned long long lo = 0, hi = 0;
        char perms[8] = {0};
        if (std::sscanf(maps.c_str() + i, "%llx-%llx %7s", &lo, &hi, perms) == 3) {
            MapEntry e;
            e.lo = static_cast<uintptr_t>(lo);
            e.hi = static_cast<uintptr_t>(hi);
            if (perms[0] == 'r') e.prot |= PROT_READ;
            if (perms[1] == 'w') e.prot |= PROT_WRITE;
            if (perms[2] == 'x') e.prot |= PROT_EXEC;
            out.push_back(e);
        }
        i = eol + 1;
    }
    return out;
}

// One pass of range_prot over one read of /proc/self/maps.
bool range_prot_once(uintptr_t lo, uintptr_t hi, int* prot, std::string* why) {
    const std::vector<MapEntry> maps = read_maps();
    bool first = true;
    for (uintptr_t p = lo; p < hi;) {
        const MapEntry* hit = nullptr;
        for (const MapEntry& e : maps)
            if (p >= e.lo && p < e.hi) { hit = &e; break; }
        if (!hit) {
            char b[96];
            snprintf(b, sizeof b, "slot VMA not found in /proc/self/maps (0x%llx)", static_cast<unsigned long long>(p));
            *why = b;
            return false;
        }
        if (first) *prot = hit->prot;
        else if (hit->prot != *prot) {
            *why = "the slot's pages have different protections";
            return false;
        }
        first = false;
        p = hit->hi;
    }
    return !first;
}

// The protection of [lo, hi): every byte mapped, with one protection. False (with `why`) otherwise. The kernel gives no
// consistent snapshot across the read() calls of one /proc/self/maps read, so in a process whose other threads mmap and
// munmap (a game) a line can be skipped; a miss is read again twice before it counts.
bool range_prot(uintptr_t lo, uintptr_t hi, int* prot, std::string* why) {
    for (int attempt = 0; attempt < 3; ++attempt)
        if (range_prot_once(lo, hi, prot, why)) return true;
    return false;
}

#if defined(__x86_64__)
constexpr uint32_t kRelJumpSlot = R_X86_64_JUMP_SLOT;  // 7
constexpr uint32_t kRelGlobDat = R_X86_64_GLOB_DAT;    // 6
#define WDB_GOT_ARCH 1
#elif defined(__aarch64__)
constexpr uint32_t kRelJumpSlot = R_AARCH64_JUMP_SLOT;  // 1026
constexpr uint32_t kRelGlobDat = R_AARCH64_GLOB_DAT;    // 1025
#define WDB_GOT_ARCH 1
#endif

#if defined(WDB_GOT_ARCH)
// The dl_iterate_phdr entry of one object: matched by its PT_DYNAMIC address (l_ld), else by name. Load biases are not
// unique (a non-PIE executable and the vDSO can both have bias 0), so the bias is never the key.
struct PhdrFind {
    uintptr_t ld = 0;
    const char* name = nullptr;
    bool by_ld = false, by_name = false;
    uintptr_t bias = 0, name_bias = 0;
    std::vector<std::pair<uintptr_t, uintptr_t>> relro, name_relro;  // PT_GNU_RELRO, as the loader protected it
    std::vector<std::pair<uintptr_t, uintptr_t>> exec, name_exec;    // executable PT_LOAD segments
};

int phdr_cb(dl_phdr_info* info, size_t, void* arg) {
    auto* f = static_cast<PhdrFind*>(arg);
    bool ld_match = false;
    for (int i = 0; i < info->dlpi_phnum; ++i) {
        const ElfW(Phdr)& ph = info->dlpi_phdr[i];
        if (ph.p_type == PT_DYNAMIC && info->dlpi_addr + ph.p_vaddr == f->ld) ld_match = true;
    }
    const bool name_match = !ld_match && !f->by_name && f->name && *f->name && info->dlpi_name &&
                            std::strcmp(info->dlpi_name, f->name) == 0;
    if (!ld_match && !name_match) return 0;
    const uintptr_t page = static_cast<uintptr_t>(sysconf(_SC_PAGESIZE));
    std::vector<std::pair<uintptr_t, uintptr_t>> relro, exec;
    for (int i = 0; i < info->dlpi_phnum; ++i) {
        const ElfW(Phdr)& ph = info->dlpi_phdr[i];
        const uintptr_t lo = info->dlpi_addr + ph.p_vaddr;
        if (ph.p_type == PT_GNU_RELRO) {
            // The loader makes [start, end) read-only with both ends rounded DOWN to a page (_dl_protect_relro): a slot in
            // the segment's last partial page stays writable, so it is not "relro" for got_store's purposes.
            const uintptr_t s = lo & ~(page - 1), e = (lo + ph.p_memsz) & ~(page - 1);
            if (e > s) relro.emplace_back(s, e);
        } else if (ph.p_type == PT_LOAD && (ph.p_flags & PF_X)) {
            exec.emplace_back(lo, lo + ph.p_memsz);
        }
    }
    if (ld_match) {
        f->by_ld = true;
        f->bias = info->dlpi_addr;
        f->relro = std::move(relro);
        f->exec = std::move(exec);
        return 1;  // the definitive match
    }
    f->by_name = true;
    f->name_bias = info->dlpi_addr;
    f->name_relro = std::move(relro);
    f->name_exec = std::move(exec);
    return 0;  // keep looking for an l_ld match
}

// .plt and .plt.sec of the object's file, from its section headers: [lo, hi) at run time. False when the file cannot be
// read or has no section headers (the caller then falls back to the executable segment). `found` is false when the file
// was read but has neither section (no PLT: no lazy stub can exist).
bool plt_from_sections(const char* path, uintptr_t bias, uintptr_t* lo, uintptr_t* hi, bool* found) {
    *found = false;
    if (!path || !*path) return false;
    const int fd = ::open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    auto rd = [fd](void* buf, size_t n, off_t at) { return ::pread(fd, buf, n, at) == static_cast<ssize_t>(n); };
    bool ok = false;
    ElfW(Ehdr) eh;
    if (rd(&eh, sizeof eh, 0) && std::memcmp(eh.e_ident, ELFMAG, SELFMAG) == 0 && eh.e_ident[EI_CLASS] == ELFCLASS64 &&
        eh.e_shoff != 0 && eh.e_shnum != 0 && eh.e_shnum < 0xff00 && eh.e_shentsize == sizeof(ElfW(Shdr)) &&
        eh.e_shstrndx != SHN_UNDEF && eh.e_shstrndx < eh.e_shnum) {
        std::vector<ElfW(Shdr)> sh(eh.e_shnum);
        if (rd(sh.data(), sh.size() * sizeof(ElfW(Shdr)), static_cast<off_t>(eh.e_shoff))) {
            const ElfW(Shdr)& ss = sh[eh.e_shstrndx];
            if (ss.sh_size > 0 && ss.sh_size < (1u << 20)) {
                std::string names(ss.sh_size, '\0');
                if (rd(names.data(), names.size(), static_cast<off_t>(ss.sh_offset))) {
                    ok = true;
                    names.push_back('\0');
                    for (const ElfW(Shdr)& s : sh) {
                        if (s.sh_name >= ss.sh_size || s.sh_addr == 0 || s.sh_size == 0) continue;
                        const char* n = names.c_str() + s.sh_name;
                        if (std::strcmp(n, ".plt") != 0 && std::strcmp(n, ".plt.sec") != 0) continue;
                        const uintptr_t a = bias + s.sh_addr, b = a + s.sh_size;
                        if (!*found || a < *lo) *lo = a;
                        if (!*found || b > *hi) *hi = b;
                        *found = true;
                    }
                }
            }
        }
    }
    ::close(fd);
    return ok;
}
#endif  // WDB_GOT_ARCH

}  // namespace
#endif  // __linux__

GotScan scan_got(void* handle, const std::vector<std::string>& names) {
    GotScan out;
#if !defined(__linux__)
    (void)handle;
    (void)names;
    out.detail = "scan_got: Linux only";
    return out;
#elif !defined(WDB_GOT_ARCH)
    (void)handle;
    (void)names;
    out.detail = "scan_got: unsupported architecture";  // never guess relocation numbers
    return out;
#else
    struct link_map* lm = nullptr;
    if (!handle || dlinfo(handle, RTLD_DI_LINKMAP, &lm) != 0 || !lm || !lm->l_ld) {
        out.detail = "scan_got: dlinfo(RTLD_DI_LINKMAP) failed";
        return out;
    }
    out.path = lm->l_name ? lm->l_name : "";
    PhdrFind pf;
    pf.ld = reinterpret_cast<uintptr_t>(lm->l_ld);
    pf.name = lm->l_name;
    dl_iterate_phdr(phdr_cb, &pf);
    if (!pf.by_ld && pf.by_name) {
        pf.bias = pf.name_bias;
        pf.relro = std::move(pf.name_relro);
        pf.exec = std::move(pf.name_exec);
    } else if (!pf.by_ld) {
        out.detail = "scan_got: the object's program headers were not found (dl_iterate_phdr)";
        return out;
    }
    const uintptr_t lbias = lm->l_addr;
    // glibc relocates some d_ptr values in place (DT_SYMTAB, DT_STRTAB, DT_JMPREL, DT_RELA, DT_VERSYM) but not others
    // (DT_VERNEED); a link-time address in a shared object is below its load bias, a relocated one is not.
    auto rt = [lbias](ElfW(Addr) v) -> uintptr_t { return v < lbias ? lbias + v : static_cast<uintptr_t>(v); };

    uintptr_t symtab = 0, strtab = 0, jmprel = 0, rela = 0, versym = 0, verneed = 0;
    size_t pltrelsz = 0, relasz = 0, strsz = 0, verneednum = 0;
    long pltrel = -1;
    size_t syment = sizeof(ElfW(Sym)), relaent = sizeof(ElfW(Rela));
    int n = 0;
    for (const ElfW(Dyn)* d = lm->l_ld; d->d_tag != DT_NULL && n < 4096; ++d, ++n) {
        switch (d->d_tag) {
            case DT_SYMTAB: symtab = rt(d->d_un.d_ptr); break;
            case DT_STRTAB: strtab = rt(d->d_un.d_ptr); break;
            case DT_STRSZ: strsz = d->d_un.d_val; break;
            case DT_SYMENT: syment = d->d_un.d_val; break;
            case DT_JMPREL: jmprel = rt(d->d_un.d_ptr); break;
            case DT_PLTRELSZ: pltrelsz = d->d_un.d_val; break;
            case DT_PLTREL: pltrel = static_cast<long>(d->d_un.d_val); break;
            case DT_RELA: rela = rt(d->d_un.d_ptr); break;
            case DT_RELASZ: relasz = d->d_un.d_val; break;
            case DT_RELAENT: relaent = d->d_un.d_val; break;
            case DT_VERSYM: versym = rt(d->d_un.d_ptr); break;
            case DT_VERNEED: verneed = rt(d->d_un.d_ptr); break;
            case DT_VERNEEDNUM: verneednum = d->d_un.d_val; break;
            default: break;
        }
    }
    if (!symtab || !strtab) {
        out.detail = "scan_got: no DT_SYMTAB / DT_STRTAB";
        return out;
    }
    if (syment != sizeof(ElfW(Sym)) || relaent != sizeof(ElfW(Rela))) {
        out.detail = "scan_got: unexpected DT_SYMENT / DT_RELAENT";
        return out;
    }
    if (jmprel && pltrelsz && pltrel != DT_RELA) {
        out.detail = "scan_got: DT_PLTREL is not DT_RELA";  // never on x86_64 / aarch64
        return out;
    }

    // The .plt range for the lazy-stub test: section headers first, else the executable segment (weaker: any value inside
    // the driver's own code then counts as "lazy", so an interposer inside the driver object would go unnoticed).
    bool plt_found = false;
    const char* plt_how;
    if (plt_from_sections(lm->l_name, pf.bias, &out.plt_lo, &out.plt_hi, &plt_found)) {
        plt_how = plt_found ? "plt=shdr" : "plt=none (shdr)";
        if (!plt_found) out.plt_lo = out.plt_hi = 0;
    } else if (pf.exec.size() == 1) {
        out.plt_lo = pf.exec[0].first;
        out.plt_hi = pf.exec[0].second;
        plt_how = "plt=exec_segment (no section headers)";
    } else {
        plt_how = "plt=unknown (no section headers, not one executable segment)";
    }

    auto version_of = [&](uint32_t symidx) -> std::string {
        if (!versym) return "unversioned";
        const uint16_t v = reinterpret_cast<const ElfW(Half)*>(versym)[symidx] & 0x7fff;
        if (v <= 1) return "unversioned";
        auto* vn = reinterpret_cast<const ElfW(Verneed)*>(verneed);
        for (size_t i = 0; vn && i < verneednum && i < 1024; ++i) {
            auto* aux = reinterpret_cast<const ElfW(Vernaux)*>(reinterpret_cast<const char*>(vn) + vn->vn_aux);
            for (unsigned j = 0; j < vn->vn_cnt && j < 1024; ++j) {
                if (aux->vna_other == v)
                    return std::string(reinterpret_cast<const char*>(strtab) + aux->vna_name) + "@" +
                           (reinterpret_cast<const char*>(strtab) + vn->vn_file);
                if (!aux->vna_next) break;
                aux = reinterpret_cast<const ElfW(Vernaux)*>(reinterpret_cast<const char*>(aux) + aux->vna_next);
            }
            if (!vn->vn_next) break;
            vn = reinterpret_cast<const ElfW(Verneed)*>(reinterpret_cast<const char*>(vn) + vn->vn_next);
        }
        return "unknown";
    };

    auto scan_table = [&](uintptr_t table, size_t size) {
        if (!table || !size) return;
        auto* r = reinterpret_cast<const ElfW(Rela)*>(table);
        const size_t cnt = size / sizeof(ElfW(Rela));
        for (size_t i = 0; i < cnt; ++i) {
            const uint32_t type = static_cast<uint32_t>(ELF64_R_TYPE(r[i].r_info));
            const uint32_t symidx = static_cast<uint32_t>(ELF64_R_SYM(r[i].r_info));
            if ((type != kRelJumpSlot && type != kRelGlobDat) || symidx == 0) continue;
            const ElfW(Sym)& sym = reinterpret_cast<const ElfW(Sym)*>(symtab)[symidx];
            if (strsz && sym.st_name >= strsz) continue;
            const char* nm = reinterpret_cast<const char*>(strtab) + sym.st_name;
            bool want = false;
            for (const std::string& w : names)
                if (w == nm) { want = true; break; }
            if (!want) continue;
            const uintptr_t addr = pf.bias + r[i].r_offset;
            bool dup = false;  // DT_RELASZ may also cover .rela.plt: one slot per address
            for (const GotSlot& s : out.slots)
                if (s.addr == addr) { dup = true; break; }
            if (dup) continue;
            GotSlot s;
            s.addr = addr;
            s.saved = __atomic_load_n(reinterpret_cast<const uintptr_t*>(addr), __ATOMIC_ACQUIRE);
            s.sym = nm;
            s.glob_dat = type == kRelGlobDat;
            for (const auto& rr : pf.relro)
                if (addr >= rr.first && addr < rr.second) s.relro = true;
            s.lazy = out.plt_hi > out.plt_lo && s.saved >= out.plt_lo && s.saved < out.plt_hi;
            s.version = version_of(symidx);
            out.slots.push_back(std::move(s));
        }
    };
    scan_table(jmprel, pltrelsz);  // .rela.plt first: JUMP_SLOTs
    scan_table(rela, relasz);      // then .rela.dyn: GLOB_DAT (-fno-plt)

    out.ok = true;  // an empty slot list is not an error (static libdrm, not RADV): the caller maps it to no_slot
    std::string nl;
    for (const std::string& w : names) nl += (nl.empty() ? "" : "|") + w;
    out.detail = out.slots.empty()
                     ? "no JUMP_SLOT/GLOB_DAT relocation for " + nl + " in " + (out.path.empty() ? "?" : out.path) + " (" +
                           plt_how + ")"
                     : std::string(plt_how);
    return out;
#endif
}

bool got_store(const GotSlot& s, uintptr_t value, std::string* err) {
#if defined(__linux__)
    auto fail = [err](const std::string& why) {
        if (err) *err = why;
        return false;
    };
    if (s.addr == 0 || s.addr % sizeof(uintptr_t) != 0) return fail("got_store: slot address 0 or not 8-byte aligned");
    const uintptr_t page = static_cast<uintptr_t>(sysconf(_SC_PAGESIZE));
    const uintptr_t lo = s.addr & ~(page - 1);
    const uintptr_t hi = (s.addr + sizeof(uintptr_t) + page - 1) & ~(page - 1);
    int prot = 0;
    std::string why;
    if (!range_prot(lo, hi, &prot, &why)) return fail("got_store: " + why);  // nothing written
    const bool change = (prot & PROT_WRITE) == 0;  // a relro slot; a non-relro .got.plt is already writable
    if (change && mprotect(reinterpret_cast<void*>(lo), hi - lo, prot | PROT_WRITE) != 0)
        return fail(std::string("got_store: mprotect(+w) failed: ") + std::strerror(errno));
    // One aligned 8-byte release store: a concurrent caller or _dl_fixup never sees a torn pointer.
    __atomic_store_n(reinterpret_cast<uintptr_t*>(s.addr), value, __ATOMIC_RELEASE);
    if (change && mprotect(reinterpret_cast<void*>(lo), hi - lo, prot) != 0) {
        // The value is stored and stays stored; the page is merely left writable. Reported, never undone.
        if (err) *err = std::string("got_store: stored, but restoring the page protection failed: ") + std::strerror(errno);
    }
    return true;
#else
    (void)s;
    (void)value;
    if (err) *err = "got_store: Linux only";
    return false;
#endif
}

bool page_writable(uintptr_t addr) {
    // Read-only helper: is `addr`'s page already writable (so no mprotect is needed)? From /proc/self/maps.
#if defined(__linux__)
    std::string maps = read_small_file("/proc/self/maps");
    size_t i = 0;
    while (i < maps.size()) {
        size_t eol = maps.find('\n', i);
        if (eol == std::string::npos) eol = maps.size();
        unsigned long long lo = 0, hi = 0;
        char perms[8] = {0};
        // "<lo>-<hi> rwxp ..."
        if (std::sscanf(maps.c_str() + i, "%llx-%llx %7s", &lo, &hi, perms) == 3) {
            if (addr >= lo && addr < hi) return std::strchr(perms, 'w') != nullptr;
        }
        i = eol + 1;
    }
#else
    (void)addr;
#endif
    return false;
}

// ---- the isolation window -------------------------------------------------------------------------

struct IsoWindow::Impl {
    std::unique_lock<std::mutex> lock;
    void* icd = nullptr;
    bool opened = false;           // open() patched every slot and set t_isolate
    std::vector<GotSlot> patched;  // the slots written, for restore (an entry is added BEFORE its store)
    FnGetFd get_fd = nullptr;      // amdgpu_device_get_fd of this window's libdrm
};

namespace {

// Write every patched slot back to its saved value. False when any restore failed: that slot keeps pointing at the hook,
// which is the designed safe state (the originals are never cleared and t_isolate is clear, so the hook calls the
// original on every thread). Logs an ERROR per failed slot.
bool restore_all(std::vector<GotSlot>* patched) {
    bool all = true;
    for (const GotSlot& s : *patched) {
        std::string err;
        const bool stored = got_store(s, s.saved, &err);
        if (stored && !err.empty()) WDB_LOG_WARN("MIRROR_ISOLATE restore of %s: %s", s.sym.c_str(), err.c_str());
        if (!stored) {
            all = false;
            WDB_LOG_ERROR(
                "MIRROR_ISOLATE restore failed: the GOT slot for %s at 0x%llx still points at the WDB hook (safe: the hook "
                "calls the original on every thread from now on): %s",
                s.sym.c_str(), static_cast<unsigned long long>(s.addr), err.empty() ? "-" : err.c_str());
        }
    }
    patched->clear();
    return all;
}

constexpr const char* kRestoreDetail =
    "a GOT slot could not be restored; it keeps pointing at the hook, which calls the original on every thread";

}  // namespace

IsoWindow::IsoWindow(IsoEvidence* ev) : impl_(new Impl), ev_(ev) {}
IsoWindow::~IsoWindow() { close(false); }
bool IsoWindow::is_open() const { return impl_ && impl_->opened; }

bool IsoWindow::open(void* icd) {
    ev_->state = IsoState::Ran;
    impl_->lock = std::unique_lock<std::mutex>(g_win_mu);  // serialise windows (the GOT is process-global)
    impl_->icd = icd;
    g_calls.store(0, std::memory_order_relaxed);
    g_init2_failures.store(0, std::memory_order_relaxed);
    g_b_handle.store(nullptr, std::memory_order_relaxed);

    GotScan scan = scan_got(icd, {"amdgpu_device_initialize", "amdgpu_device_initialize2"});

#if defined(__linux__)
    // Best-effort diagnostics even on the no_slot path: where the driver's libdrm symbol lives.
    if (void* p = dlsym(icd, "amdgpu_device_initialize2")) {
        Dl_info di;
        if (dladdr(p, &di) && di.dli_fname) ev_->libdrm_path = di.dli_fname;
    } else if (void* p2 = dlsym(icd, "amdgpu_device_initialize")) {
        Dl_info di;
        if (dladdr(p2, &di) && di.dli_fname) ev_->libdrm_path = di.dli_fname;
    }
#endif

    if (!scan.ok || scan.slots.empty()) {
        ev_->fail = IsoFail::NoSlot;
        ev_->detail = scan.detail.empty() ? "no amdgpu_device_initialize GOT slot in the driver" : scan.detail;
        return false;  // the lock is held until close()/destructor; nothing was patched
    }
    ev_->slots = static_cast<int>(scan.slots.size());
    ev_->sym_version = scan.slots.front().version;
    {
        std::string r;
        for (const GotSlot& s : scan.slots) {
            if (!r.empty()) r += ",";
            r += s.sym;
            r += s.glob_dat ? ":GLOB_DAT" : ":JUMP_SLOT";
            if (s.lazy) r += ":lazy";
            if (s.relro) r += ":relro";
        }
        ev_->relocs = r.empty() ? "-" : r;
        // Where the slots are and what they held, for the hardware log (the MIRROR_ISOLATE line carries the verdict).
        std::string where;
        char b[96];
        for (const GotSlot& s : scan.slots) {
            snprintf(b, sizeof b, "%s0x%llx=0x%llx", where.empty() ? "" : ",", static_cast<unsigned long long>(s.addr),
                     static_cast<unsigned long long>(s.saved));
            where += b;
        }
        WDB_LOG_INFO("MIRROR_ISOLATE_SCAN path=%s slots=%d relocs=%s at=%s plt=0x%llx-0x%llx how=\"%s\" symver=%s",
                     scan.path.empty() ? "-" : scan.path.c_str(), ev_->slots, ev_->relocs.c_str(), where.c_str(),
                     static_cast<unsigned long long>(scan.plt_lo), static_cast<unsigned long long>(scan.plt_hi),
                     scan.detail.c_str(), ev_->sym_version.c_str());
    }

#if defined(__linux__)
    FnInit init = reinterpret_cast<FnInit>(dlsym(icd, "amdgpu_device_initialize"));
    FnInit2 init2 = reinterpret_cast<FnInit2>(dlsym(icd, "amdgpu_device_initialize2"));
    FnGetFd getfd = reinterpret_cast<FnGetFd>(dlsym(icd, "amdgpu_device_get_fd"));
#else
    FnInit init = nullptr;
    FnInit2 init2 = nullptr;
    FnGetFd getfd = nullptr;
#endif
    if (!init2 || !init) {
        ev_->fail = IsoFail::NoInit2;
        ev_->detail = !init2 ? "libdrm has no amdgpu_device_initialize2 (too old; pressure-vessel runtime?)"
                             : "libdrm amdgpu_device_initialize not resolvable from the driver";
        return false;
    }

    // Interposition / lazy-binding check (read-only): the slot must hold the driver's own function, or a lazy-binding
    // stub inside the object's .plt (scan_got set s.lazy for that). Anything else is a foreign interposer.
    for (const GotSlot& s : scan.slots) {
        uintptr_t want = s.sym == "amdgpu_device_initialize2" ? reinterpret_cast<uintptr_t>(init2)
                                                              : reinterpret_cast<uintptr_t>(init);
        if (s.saved != want && !s.lazy) {
            ev_->fail = IsoFail::Interposed;
            ev_->detail = "GOT slot for " + s.sym + " is neither the driver symbol nor a .plt stub (interposed)";
            return false;
        }
    }

    // Publish the originals before the first slot store (release), never to be cleared; see the hooks above.
    if (!bind_originals(init, init2)) {
        ev_->fail = IsoFail::NoInit2;
        ev_->detail = "the driver's libdrm differs from the one the hooks were first bound to";
        return false;
    }
    impl_->get_fd = getfd;

    // Record each slot before storing into it, into capacity reserved up front: an exception (bad_alloc) can never leave a
    // slot patched without its restore entry, and close() (also from the destructor) restores whatever is recorded.
    impl_->patched.reserve(scan.slots.size());
    for (const GotSlot& s : scan.slots) {
        std::string err;
        impl_->patched.push_back(s);
        const bool stored = got_store(s, reinterpret_cast<uintptr_t>(target_hook(s.sym)), &err);
        if (stored && !err.empty()) WDB_LOG_WARN("MIRROR_ISOLATE install of %s: %s", s.sym.c_str(), err.c_str());
        if (!stored) {
            impl_->patched.pop_back();  // nothing was written to this slot
            const bool restored = restore_all(&impl_->patched);
            ev_->restored = restored;
            ev_->fail = restored ? IsoFail::Mprotect : IsoFail::Restore;
            ev_->detail = restored ? (err.empty() ? std::string("GOT store failed") : err) : std::string(kRestoreDetail);
            return false;
        }
    }

    t_isolate = true;  // from here, this thread's amdgpu_device_initialize calls route through init2(fd, false, ...)
    impl_->opened = true;
    return true;
}

void IsoWindow::close(bool b_created) {
    if (!impl_) return;
    if (impl_->opened || !impl_->patched.empty()) {
        t_isolate = false;
        const bool was_open = impl_->opened;
        impl_->opened = false;
        const bool all = restore_all(&impl_->patched);  // the exact value read at open (invariant 21)
        ev_->restored = all;
        if (was_open) {
            ev_->calls = g_calls.load(std::memory_order_relaxed);
            ev_->init2_failures = g_init2_failures.load(std::memory_order_relaxed);
            const IsoFail f = judge_window(ev_->calls, ev_->init2_failures, all);
            // B's fd, from the one routed handle, while the lock is still held. Only when B exists (b_created: the
            // handle is B's winsys device) and exactly one call was routed (else the handle may be stale).
            void* h = g_b_handle.load(std::memory_order_acquire);
            if (b_created && f == IsoFail::None && impl_->get_fd && h) ev_->b_fd = impl_->get_fd(h);
            if (f == IsoFail::Restore || (ev_->fail == IsoFail::None && f != IsoFail::None)) {
                ev_->fail = f;
                char buf[160];
                switch (f) {
                    case IsoFail::Restore: ev_->detail = kRestoreDetail; break;
                    case IsoFail::Init2Failed:
                        snprintf(buf, sizeof buf, "amdgpu_device_initialize2(fd, false) failed %d time(s); the original ran",
                                 ev_->init2_failures);
                        ev_->detail = buf;
                        break;
                    case IsoFail::NoCall: ev_->detail = "the driver did not call amdgpu_device_initialize during B's vkCreateDevice"; break;
                    case IsoFail::MultiCall:
                        snprintf(buf, sizeof buf, "%d routed calls in one window: the verified handle may not be the winsys's",
                                 ev_->calls);
                        ev_->detail = buf;
                        break;
                    default: break;
                }
            }
        } else if (!all) {
            ev_->fail = IsoFail::Restore;
            ev_->detail = kRestoreDetail;
        }
    }
    if (impl_->lock.owns_lock()) impl_->lock.unlock();
}

// ---- run-time verification ------------------------------------------------------------------------

void verify_isolation(IsoEvidence* ev) {
    auto not_proven = [ev](const char* why) {
        ev->client = ClientId::Unknown;
        ev->fail = IsoFail::ClientIdShared;
        ev->detail = why;
    };
    // ev->b_fd was taken in IsoWindow::close() under the window lock; nothing here reads the hooks' globals.
    if (ev->calls < 1 || ev->b_fd < 0) return not_proven("no routed device fd to verify (no call, or amdgpu_device_get_fd unavailable)");
#if defined(__linux__)
    const int bfd = ev->b_fd;
    auto fdinfo_of = [](int fd) { return read_small_file("/proc/self/fdinfo/" + std::to_string(fd)); };

    // Every other /dev/dri fd of the process (NOT B's own): amdgpu ones, plus any whose driver fdinfo does not name (they
    // are compared too, conservatively). snapshot_render_fds() is in icd.h.
    bool b_present = false;
    int other_amdgpu = 0;
    std::vector<int> others;
    std::vector<std::string> other_ids;
    for (const RenderFd& f : snapshot_render_fds()) {
        if (f.fd == bfd) {
            b_present = true;
            continue;
        }
        const std::string t = fdinfo_of(f.fd);
        const std::string drv = fdinfo_value(t, "drm-driver");
        if (!drv.empty() && drv != "amdgpu") continue;
        if (drv == "amdgpu") ++other_amdgpu;
        others.push_back(f.fd);
        other_ids.push_back(fdinfo_value(t, "drm-client-id"));
    }
    ev->other_drm_fds = static_cast<int>(others.size());
    ev->b_client_id = fdinfo_value(fdinfo_of(bfd), "drm-client-id");
    if (ev->b_client_id.empty()) ev->b_client_id = "-";
    // No evidence never means "distinct": B's fd must be a DRM fd of this process, and there must be another amdgpu one.
    if (!b_present) return not_proven("B's fd is not an open /dev/dri node of this process");
    if (other_amdgpu < 1) return not_proven("no other amdgpu DRM fd to compare B's against");

    // Prefer drm-client-id when B's and every other fd's id is known; never compare node names (the libdrm quirk).
    bool all_ids_known = ev->b_client_id != "-";
    for (const std::string& id : other_ids)
        if (id.empty()) all_ids_known = false;
    ClientId c;
    if (all_ids_known) {
        c = judge_client_ids(ev->b_client_id, other_ids);
        ev->client_how = "fdinfo";
    } else {
#if defined(WDB_HAVE_KCMP)
        std::vector<int> cmp;
        pid_t pid = getpid();
        for (int fd : others) {
            long r = syscall(SYS_kcmp, pid, pid, KCMP_FILE, static_cast<unsigned long>(bfd), static_cast<unsigned long>(fd));
            cmp.push_back(r < 0 ? -1 : static_cast<int>(r > 0 ? 1 : 0));
        }
        c = judge_file_compare(cmp);
        ev->client_how = "kcmp";
#else
        c = ClientId::Unknown;
        ev->client_how = "-";
#endif
    }
    ev->client = c;
    if (c != ClientId::Unique) {
        ev->fail = IsoFail::ClientIdShared;
        ev->detail = c == ClientId::Shared ? "B's DRM file is shared with another device (same VM)"
                                           : "B's DRM-file distinctness could not be proven";
    }
#else
    not_proven("verification is Linux only");
#endif
}
}  // namespace wdb::mirror
