// curfix.exe [LOG] : gives a game that runs on Wine's Wayland driver its own cursor instead of the desktop's arrow.
// Runs inside the game's Wine session (meat3/core/winecursor.py starts it) and ends by itself.
//
// Wine has its driver set the cursor when the window under Wine's own pointer position changes, or the cursor does. One that was set
// before the Wayland surface had the pointer is lost, and nothing repeats it while the position stays inside the same window
// (measured 2026-12-19: focus change, and pointer leave/enter at the same position, do not help; a real trip to another monitor does).
// So Wine's position is put outside the game for 60 ms and back. The real pointer does not move and the focus does not change.
// The game confines the pointer to its window, so that is lifted for the trip and put back.
#include <windows.h>
#include <stdio.h>
static FILE* g_log;

static HWND game(RECT& r) {      // the window the player is in, if it is a game-sized one
    HWND h = GetForegroundWindow();
    return h && IsWindowVisible(h) && GetWindowRect(h, &r) && r.right - r.left >= 1000 ? h : nullptr;
}
static bool cursor_shown() {     // hidden: the game steers with the mouse, which must be left alone
    CURSORINFO ci{};
    ci.cbSize = sizeof ci;
    return GetCursorInfo(&ci) && (ci.flags & CURSOR_SHOWING) && ci.hCursor;
}
static bool trip() {
    RECT r{}, clip{};
    POINT p{}, q{};
    if (!game(r) || !cursor_shown() || !GetCursorPos(&p) || !PtInRect(&r, p) || (GetAsyncKeyState(VK_LBUTTON) & 0x8000)) return false;
    GetClipCursor(&clip);
    ClipCursor(nullptr);
    SetCursorPos(r.left - 40, p.y);
    GetCursorPos(&q);
    if (PtInRect(&r, q)) { SetCursorPos(r.right + 40, p.y); GetCursorPos(&q); }
    const bool out = !PtInRect(&r, q);
    Sleep(60);
    SetCursorPos(p.x, p.y);
    ClipCursor(&clip);
    if (g_log) { fprintf(g_log, "curfix: t=%lu pointer %ld,%ld out %ld,%ld %s\n", GetTickCount(), p.x, p.y, q.x, q.y, out ? "ok" : "STILL INSIDE"); fflush(g_log); }
    return out;
}
int WINAPI WinMain(HINSTANCE, HINSTANCE, LPSTR cmd, int) {
    g_log = cmd && *cmd ? fopen(cmd, "a") : nullptr;
    // Every 5 s while a cursor is shown, 8 times: the early ones come before the game has set its own (seen: 3 s was too early, 18 s
    // was not). Never longer than three minutes.
    const DWORD t0 = GetTickCount();
    int done = 0, steady = 0;
    while (done < 8 && GetTickCount() - t0 < 180000) {
        Sleep(500);
        RECT r;
        steady = game(r) && cursor_shown() ? steady + 1 : 0;
        if (steady >= (done ? 10 : 6)) { if (trip()) { ++done; steady = 0; } }
    }
    if (g_log) { fprintf(g_log, "curfix: end, %d trips\n", done); fclose(g_log); }
    return done ? 0 : 1;
}
