// win_rt.cpp: the runtime d3d11_tri, d3d12_clear and d3d12_tri share instead of a C runtime (they link no CRT: the test machine has
// clang and lld-link but no MinGW or Windows SDK libraries). Output through WriteFile so a console run under Wine shows it.
#include "win_min.h"

extern "C" {
int _fltused = 0;  // the MSVC ABI marks floating-point use with this symbol; normally the CRT defines it
void* memset(void* d, int c, SIZE_T n) {
    volatile BYTE* p = static_cast<volatile BYTE*>(d);  // volatile: clang would turn the loop back into a memset call
    while (n--) *p++ = static_cast<BYTE>(c);
    return d;
}
void* memcpy(void* d, const void* s, SIZE_T n) {
    volatile BYTE* p = static_cast<volatile BYTE*>(d);
    const BYTE* q = static_cast<const BYTE*>(s);
    while (n--) *p++ = *q++;
    return d;
}
}

namespace wm {

void out(const char* fmt, ...) {
    char buf[1100];
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    int n = wvsprintfA(buf, fmt, ap);
    __builtin_va_end(ap);
    if (n < 0) return;
    buf[n++] = '\n';
    DWORD w = 0;
    WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), buf, static_cast<DWORD>(n), &w, nullptr);
}

static bool same(const char* a, const char* b, int n) {
    for (int i = 0; i < n; ++i)
        if (a[i] != b[i]) return false;
    return true;
}

int arg_int(const char* name, int def) {
    const char* c = GetCommandLineA();
    int len = 0;
    while (name[len]) ++len;
    for (; *c; ++c) {
        if (c[0] == '-' && c[1] == '-' && same(c + 2, name, len) && c[2 + len] == ' ') {
            const char* v = c + 3 + len;
            while (*v == ' ') ++v;
            int x = 0;
            bool neg = *v == '-';
            if (neg) ++v;
            if (*v < '0' || *v > '9') return def;
            while (*v >= '0' && *v <= '9') x = x * 10 + (*v++ - '0');
            return neg ? -x : x;
        }
    }
    return def;
}

bool arg_on(const char* name, bool def) {
    const char* c = GetCommandLineA();
    int len = 0;
    while (name[len]) ++len;
    for (; *c; ++c) {
        if (c[0] == '-' && c[1] == '-' && same(c + 2, name, len) && c[2 + len] == ' ') {
            const char* v = c + 3 + len;
            while (*v == ' ') ++v;
            if (same(v, "on", 2) || *v == '1') return true;
            if (same(v, "off", 3) || *v == '0') return false;
            return def;
        }
    }
    return def;
}

static bool g_closed = false;

static LRESULT WINAPI wnd_proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == 0x0010 /* WM_CLOSE */ || m == 0x0002 /* WM_DESTROY */) g_closed = true;
    return DefWindowProcA(h, m, w, l);
}

HWND make_window(const char* title, int w, int h) {
    WNDCLASSEXA wc = {};
    wc.cbSize = sizeof wc;
    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = GetModuleHandleA(nullptr);
    wc.lpszClassName = "wdb_d3d_win";
    RegisterClassExA(&wc);
    // The client area is a little smaller than w x h (frame); the swapchain is sized explicitly, so it does not matter.
    // A test run must not take the desktop's focus from the person at the machine. The window is created hidden, disabled
    // and WS_EX_NOACTIVATE, and shown without activation. WS_EX_NOACTIVATE and SW_SHOWNOACTIVATE alone are not enough under
    // Proton 9 on KDE (KWin, XWayland; checked 2026-11-19): _NET_ACTIVE_WINDOW moved to the test window when it was mapped.
    // With WS_DISABLED added it stayed on the previous window (Proton 9 and Experimental). The likely reason: Wine's X11
    // driver offers WM_TAKE_FOCUS and its handler does not take the focus for a disabled window. The programs read no
    // input, and rendering is unaffected.
    HWND hw = CreateWindowExA(WS_EX_NOACTIVATE, "wdb_d3d_win", title, WS_OVERLAPPEDWINDOW | WS_DISABLED, 40, 40, w, h,
                              nullptr, nullptr, wc.hInstance, nullptr);
    if (hw) ShowWindow(hw, SW_SHOWNOACTIVATE);
    return hw;
}

bool pump() {
    MSG m;
    while (PeekMessageA(&m, nullptr, 0, 0, PM_REMOVE)) {
        TranslateMessage(&m);
        DispatchMessageA(&m);
    }
    return !g_closed;
}

}  // namespace wm
