// present_probe's window: xcb via dlopen("libxcb.so.1") with hand-declared prototypes (no xcb headers, no link-time
// dependency), with the same window-manager properties as wdb_smoke's window.cpp (fixed-size WM_NORMAL_HINTS, WM_HINTS,
// WM_CLASS, a NORMAL window type) and the same wait for the map: with less, KWin on XWayland gave a 2560x2 surface.
// There is no Wayland path (no tool here has one); on a Wayland session the window goes through XWayland.
#pragma once

#include <cstdint>
#include <string>

namespace ppwin {

class XWindow {
public:
    XWindow() = default;
    ~XWindow() { close(); }
    XWindow(const XWindow&) = delete;
    XWindow& operator=(const XWindow&) = delete;

    // Connects to $DISPLAY and maps a w x h window. False + *err on failure (no display, no libxcb, ...).
    bool open(uint32_t w, uint32_t h, const char* title, std::string* err);
    void close();
    // Drains pending events (none are needed; this keeps the connection's queue short during long runs).
    void pump();
    void* connection() const { return conn_; }
    uint32_t window() const { return win_; }
    bool mapped() const { return mapped_; }
    // Size from the last ConfigureNotify before open() returned (the request when none came).
    uint32_t width = 0, height = 0;

private:
    void* lib_ = nullptr;
    void* conn_ = nullptr;
    uint32_t win_ = 0;
    bool mapped_ = false;
    void (*disconnect_)(void*) = nullptr;
    void* (*poll_)(void*) = nullptr;
};

}  // namespace ppwin
