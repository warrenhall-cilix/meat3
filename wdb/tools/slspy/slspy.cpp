// slspy: a pass-through sl.interposer.dll that logs what a game asks NVIDIA Streamline for and what Streamline answers.
// The real one sits next to it as sl_real.dll. Diagnostic only; writes sl_spy.log in the current folder's slspy target (SLSPY_LOG).
// It changes no call and no answer. Public headers: github.com/NVIDIA-RTX/Streamline (include/), fetched into sl/ for the build.
#include <windows.h>
#include <cstdarg>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <map>
#undef SL_API
#include "sl/sl.h"
#include "sl/sl_consts.h"
#include "sl/sl_dlss.h"
using namespace sl;
static FILE* g_f; static std::mutex g_m; static std::map<std::string, unsigned long long> g_seen; static HMODULE g_real;
static void out(const std::string& s) {
    if (!g_f) { char p[1024]; if (!GetEnvironmentVariableA("SLSPY_LOG", p, sizeof p)) strcpy(p, "sl_spy.log"); g_f = fopen(p, "a"); if (!g_f) return; }
    SYSTEMTIME t; GetLocalTime(&t); fprintf(g_f, "%02d:%02d:%02d.%03d t%lu %s\n", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, GetCurrentThreadId(), s.c_str()); fflush(g_f);
}
// Each distinct line is written on its 1st, 2nd, 10th, 100th, 1000th... occurrence, with the count.
static void say(const char* fmt, ...) {
    char b[1500]; va_list a; va_start(a, fmt); vsnprintf(b, sizeof b, fmt, a); va_end(a);
    std::lock_guard<std::mutex> l(g_m); unsigned long long n = ++g_seen[b], p = 1; while (p < n) p *= 10;
    if (n == 2 || p == n) out(std::string(b) + (n > 1 ? "   [x" + std::to_string(n) + "]" : ""));
}
template <class F> static F real(const char* n) {
    static std::mutex m; { std::lock_guard<std::mutex> l(m); if (!g_real) { g_real = LoadLibraryA("sl_real.dll"); if (!g_real) say("sl_real.dll: error %lu", GetLastError()); } }
    return g_real ? reinterpret_cast<F>(reinterpret_cast<void*>(GetProcAddress(g_real, n))) : nullptr;
}
#define REAL(n) static auto r = real<decltype(&n)>(#n); if (!r) { say(#n ": missing in the real one"); return Result::eErrorNotInitialized; }
static unsigned vp(const ViewportHandle& v) { return (unsigned)v; }
#define X extern "C" __declspec(dllexport) Result

static PFun_slDLSSSetOptions* o_setopt;
static Result my_setopt(const ViewportHandle& v, const DLSSOptions& o) {
    Result x = o_setopt(v, o);
    say("slDLSSSetOptions vp=%u mode=%u out=%ux%u hdr=%d -> %d", vp(v), (unsigned)o.mode, o.outputWidth, o.outputHeight, (int)o.colorBuffersHDR, (int)x); return x;
}
X slInit(const Preferences& p, uint64_t v) {
    REAL(slInit); std::string f; for (uint32_t i = 0; i < p.numFeaturesToLoad; i++) f += std::to_string(p.featuresToLoad[i]) + " ";
    Result x = r(p, v); say("slInit sdk=%llx flags=%llx features=[%s] appId=%u engine=%u api=%u -> %d", (unsigned long long)v, (unsigned long long)p.flags, f.c_str(), p.applicationId, (unsigned)p.engine, (unsigned)p.renderAPI, (int)x); return x;
}
X slShutdown() { REAL(slShutdown); Result x = r(); say("slShutdown -> %d", (int)x); return x; }
X slIsFeatureSupported(Feature f, const AdapterInfo& a) { REAL(slIsFeatureSupported); Result x = r(f, a); say("slIsFeatureSupported %u -> %d", f, (int)x); return x; }
X slIsFeatureLoaded(Feature f, bool& l) { REAL(slIsFeatureLoaded); Result x = r(f, l); say("slIsFeatureLoaded %u loaded=%d -> %d", f, l, (int)x); return x; }
X slSetFeatureLoaded(Feature f, bool l) { REAL(slSetFeatureLoaded); Result x = r(f, l); say("slSetFeatureLoaded %u load=%d -> %d", f, l, (int)x); return x; }
X slSetD3DDevice(void* d) { REAL(slSetD3DDevice); Result x = r(d); say("slSetD3DDevice %p -> %d", d, (int)x); return x; }
X slGetNewFrameToken(FrameToken*& t, const uint32_t* i) { REAL(slGetNewFrameToken); Result x = r(t, i); say("slGetNewFrameToken given=%s -> %d", i ? "index" : "none", (int)x); return x; }
X slSetConstants(const Constants& c, const FrameToken& f, const ViewportHandle& v) {
    REAL(slSetConstants); Result x = r(c, f, v);
    say("slSetConstants vp=%u mvecScale=%.4f,%.4f depthInverted=%d cameraMotion=%d mvJittered=%d reset=%d -> %d", vp(v), c.mvecScale.x, c.mvecScale.y, (int)c.depthInverted, (int)c.cameraMotionIncluded, (int)c.motionVectorsJittered, (int)c.reset, (int)x); return x;
}
static std::string tags(const ResourceTag* t, uint32_t n) {
    std::string s; for (uint32_t i = 0; t && i < n; i++) { char b[120]; snprintf(b, sizeof b, " %u:%s/life%u/%ux%u", t[i].type, t[i].resource && t[i].resource->native ? "set" : "NULL", (unsigned)t[i].lifecycle, t[i].extent.width, t[i].extent.height); s += b; } return s;
}
X slSetTagForFrame(const FrameToken& f, const ViewportHandle& v, const ResourceTag* t, uint32_t n, CommandBuffer* c) {
    REAL(slSetTagForFrame); std::string s = tags(t, n); Result x = r(f, v, t, n, c); say("slSetTagForFrame vp=%u cmd=%d%s -> %d", vp(v), c != nullptr, s.c_str(), (int)x); return x;
}
X slEvaluateFeature(Feature f, const FrameToken& t, const BaseStructure** in, uint32_t n, CommandBuffer* c) {
    REAL(slEvaluateFeature); Result x = r(f, t, in, n, c);
    say("slEvaluateFeature feature=%u inputs=%u cmd=%d -> %d", f, n, c != nullptr, (int)x); return x;
}
X slGetFeatureFunction(Feature f, const char* n, void*& p) {
    REAL(slGetFeatureFunction); Result x = r(f, n, p); say("slGetFeatureFunction %u %s -> %d", f, n, (int)x);
    if (x == Result::eOk && p && !strcmp(n, "slDLSSSetOptions") && p != (void*)&my_setopt) { o_setopt = (PFun_slDLSSSetOptions*)p; p = (void*)&my_setopt; } return x;
}
// The game's own question "is this Wine?": GetProcAddress(ntdll, "wine_get_version") through its import table. Always logged;
// with SLSPY_HIDEWINE=1 the answer is "no such function", as on Windows. Only the game's exe is affected, no other module.
static FARPROC (WINAPI *o_gpa)(HMODULE, LPCSTR);
static FARPROC WINAPI my_gpa(HMODULE m, LPCSTR n) {
    if ((uintptr_t)n > 0xffff && !strncmp(n, "wine_", 5)) {
        char v[8]; bool hide = GetEnvironmentVariableA("SLSPY_HIDEWINE", v, sizeof v) && v[0] == '1';
        say("the game asks for %s: %s", n, hide ? "hidden" : "answered"); if (hide) { SetLastError(ERROR_PROC_NOT_FOUND); return nullptr; }
    }
    return o_gpa(m, n);
}
static void hook_exe() {
    auto b = (BYTE*)GetModuleHandleA(nullptr); auto nt = (IMAGE_NT_HEADERS*)(b + ((IMAGE_DOS_HEADER*)b)->e_lfanew);
    DWORD rva = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress; if (!rva) return;
    for (auto d = (IMAGE_IMPORT_DESCRIPTOR*)(b + rva); d->Name; d++) {
        if (!d->OriginalFirstThunk) continue;
        auto names = (IMAGE_THUNK_DATA*)(b + d->OriginalFirstThunk), fn = (IMAGE_THUNK_DATA*)(b + d->FirstThunk);
        for (; names->u1.AddressOfData; names++, fn++) {
            if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal) || strcmp((char*)((IMAGE_IMPORT_BY_NAME*)(b + names->u1.AddressOfData))->Name, "GetProcAddress")) continue;
            DWORD old; if (!VirtualProtect(&fn->u1.Function, 8, PAGE_READWRITE, &old)) return;
            o_gpa = (decltype(o_gpa))fn->u1.Function; fn->u1.Function = (ULONGLONG)&my_gpa; VirtualProtect(&fn->u1.Function, 8, old, &old); return;
        }
    }
}
BOOL WINAPI DllMain(HINSTANCE h, DWORD why, LPVOID) { if (why == DLL_PROCESS_ATTACH) { DisableThreadLibraryCalls(h); hook_exe(); } return TRUE; }
