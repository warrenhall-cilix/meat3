// Native window for the windowed scenarios: xcb via dlopen("libxcb.so.1") with hand-declared prototypes (no xcb
// headers, no link-time dependency). Wayland is not supported; without an X display the caller falls back to
// VK_EXT_headless_surface.
#pragma once

#include <cstdint>
#include <string>

namespace smoke {

class NativeWindow {
public:
    NativeWindow() = default;
    ~NativeWindow() { close(); }
    NativeWindow(const NativeWindow&) = delete;
    NativeWindow& operator=(const NativeWindow&) = delete;

    // Connects to $DISPLAY, sets the properties a window manager reads (fixed size hints, name, class, type), maps a w x h window
    // at (x, y) and waits for the map and the window manager's first configure. False + *err on failure (no display, no libxcb, ...).
    bool open(uint32_t w, uint32_t h, std::string* err, int16_t x = 0, int16_t y = 0);
    void close();
    void* connection() const { return conn_; }
    uint32_t window() const { return win_; }
    // width / height: the size the server reports after the map (the window manager may have changed it); requested_*: what was asked.
    uint32_t width = 0, height = 0, requested_width = 0, requested_height = 0;
    bool mapped() const { return mapped_; }

private:
    void* lib_ = nullptr;
    void* conn_ = nullptr;
    uint32_t win_ = 0;
    bool mapped_ = false;
    void (*disconnect_)(void*) = nullptr;
};

}  // namespace smoke
