#include "xwindow.h"

#include <dlfcn.h>

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <thread>

namespace ppwin {

namespace {

// The few xcb types needed; layouts follow xcb/xproto.h.
struct XcbScreen {
    uint32_t root, default_colormap, white_pixel, black_pixel, current_input_masks;
    uint16_t width_in_pixels, height_in_pixels, width_in_mm, height_in_mm, min_installed_maps, max_installed_maps;
    uint32_t root_visual;
    uint8_t backing_stores, save_unders, root_depth, allowed_depths_len;
};
static_assert(sizeof(XcbScreen) == 40, "xcb_screen_t layout");
struct XcbScreenIter {
    XcbScreen* data;
    int rem;
    int index;
};
struct XcbCookie {
    unsigned int sequence;
};

struct XcbEvent {  // xcb_generic_event_t, the first bytes only
    uint8_t response_type, pad0;
    uint16_t sequence;
};
struct XcbConfigureNotify {  // xcb_configure_notify_event_t
    uint8_t response_type, pad0;
    uint16_t sequence;
    uint32_t event, window, above_sibling;
    int16_t x, y;
    uint16_t width, height, border_width;
    uint8_t override_redirect;
};
struct XcbAtomReply {  // xcb_intern_atom_reply_t
    uint8_t response_type, pad0;
    uint16_t sequence;
    uint32_t length, atom;
};

// Predefined atoms (X11 protocol, Xatom.h) and ICCCM WM_SIZE_HINTS flags.
constexpr uint32_t kAtomAtom = 4, kAtomCardinal = 6, kAtomString = 31, kAtomWmHints = 35, kAtomWmName = 39, kAtomWmNormalHints = 40,
                   kAtomWmSizeHints = 41, kAtomWmClass = 67;
constexpr uint32_t kUSPosition = 1u << 0, kUSSize = 1u << 1, kPMinSize = 1u << 4, kPMaxSize = 1u << 5, kPBaseSize = 1u << 8;
constexpr uint32_t kCwBackPixel = 2, kCwEventMask = 2048;
constexpr uint32_t kEvExposure = 0x8000, kEvStructureNotify = 0x20000, kEvFocusChange = 0x200000;
constexpr uint8_t kMapNotify = 19, kConfigureNotify = 22;

}  // namespace

bool XWindow::open(uint32_t w, uint32_t h, const char* title, std::string* err) {
    const char* disp = std::getenv("DISPLAY");
    if (!disp || !*disp) {
        *err = "DISPLAY is not set";
        return false;
    }
    lib_ = dlopen("libxcb.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!lib_) {
        *err = std::string("cannot load libxcb.so.1: ") + dlerror();
        return false;
    }
    auto sym = [&](const char* n) { return dlsym(lib_, n); };
    auto connect = reinterpret_cast<void* (*)(const char*, int*)>(sym("xcb_connect"));
    auto has_error = reinterpret_cast<int (*)(void*)>(sym("xcb_connection_has_error"));
    auto get_setup = reinterpret_cast<const void* (*)(void*)>(sym("xcb_get_setup"));
    auto roots = reinterpret_cast<XcbScreenIter (*)(const void*)>(sym("xcb_setup_roots_iterator"));
    auto next_screen = reinterpret_cast<void (*)(XcbScreenIter*)>(sym("xcb_screen_next"));
    auto gen_id = reinterpret_cast<uint32_t (*)(void*)>(sym("xcb_generate_id"));
    auto create_window = reinterpret_cast<XcbCookie (*)(void*, uint8_t, uint32_t, uint32_t, int16_t, int16_t, uint16_t,
                                                        uint16_t, uint16_t, uint16_t, uint32_t, uint32_t, const void*)>(
        sym("xcb_create_window"));
    auto change_property = reinterpret_cast<XcbCookie (*)(void*, uint8_t, uint32_t, uint32_t, uint32_t, uint8_t, uint32_t,
                                                          const void*)>(sym("xcb_change_property"));
    auto map_window = reinterpret_cast<XcbCookie (*)(void*, uint32_t)>(sym("xcb_map_window"));
    auto flush = reinterpret_cast<int (*)(void*)>(sym("xcb_flush"));
    disconnect_ = reinterpret_cast<void (*)(void*)>(sym("xcb_disconnect"));
    poll_ = reinterpret_cast<void* (*)(void*)>(sym("xcb_poll_for_event"));
    auto intern = reinterpret_cast<XcbCookie (*)(void*, uint8_t, uint16_t, const char*)>(sym("xcb_intern_atom"));
    auto intern_reply = reinterpret_cast<XcbAtomReply* (*)(void*, XcbCookie, void*)>(sym("xcb_intern_atom_reply"));
    if (!connect || !has_error || !get_setup || !roots || !next_screen || !gen_id || !create_window || !change_property || !map_window ||
        !flush || !disconnect_ || !poll_ || !intern || !intern_reply) {
        *err = "libxcb.so.1 lacks a required entry point";
        close();
        return false;
    }
    int screen_no = 0;
    conn_ = connect(nullptr, &screen_no);
    if (!conn_ || has_error(conn_)) {
        *err = std::string("cannot connect to X display ") + disp;
        close();
        return false;
    }
    // DISPLAY=:0.1 selects screen 1: xcb_connect reports it, the roots iterator starts at screen 0.
    XcbScreenIter it = roots(get_setup(conn_));
    for (int i = 0; i < screen_no && it.rem > 0; ++i) next_screen(&it);
    if (!it.data || it.rem <= 0) {
        *err = "X server reports no screen " + std::to_string(screen_no);
        close();
        return false;
    }
    win_ = gen_id(conn_);
    // Back pixel and the events asked for at creation (so MapNotify / ConfigureNotify are not missed). Values in bit order.
    const uint32_t vals[2] = {it.data->black_pixel, kEvStructureNotify | kEvExposure | kEvFocusChange};
    create_window(conn_, 0 /*COPY_FROM_PARENT*/, win_, it.data->root, 0, 0, static_cast<uint16_t>(w), static_cast<uint16_t>(h), 0,
                  1 /*INPUT_OUTPUT*/, 0 /*COPY_FROM_PARENT*/, kCwBackPixel | kCwEventMask, vals);
    // What wdb_smoke's window sets (tools/wdb_smoke/window.cpp), all of it: min = max = base = the request plus a user
    // position, WM_HINTS, WM_CLASS and a NORMAL window type. With only USSize | PSize | PMin | PMax, KWin 6.7 on XWayland
    // shrank this window to 2560x2 about a second after the map (RX 9070 XT machine, 2026-11-18: test 1 saw 2560x1440, every
    // swapchain after it 2560x2) while wdb_smoke's 2560x1440 windows kept their size on the same desktop.
    // WM_SIZE_HINTS: 18 CARD32 (flags, x, y, w, h, min w/h, max w/h, inc w/h, min/max aspect, base w/h, gravity).
    uint32_t hints[18] = {};
    hints[0] = kUSPosition | kUSSize | kPMinSize | kPMaxSize | kPBaseSize;
    hints[3] = w;
    hints[4] = h;
    hints[5] = hints[7] = w;
    hints[6] = hints[8] = h;
    hints[15] = w;
    hints[16] = h;
    hints[17] = 1;  // win_gravity NorthWest
    change_property(conn_, 0 /*REPLACE*/, win_, kAtomWmNormalHints, kAtomWmSizeHints, 32, 18, hints);
    // As wdb_smoke's window: no focus taken from the person at the machine unless WDB_SMOKE_FOCUS=1 (WM_HINTS input = False
    // and _NET_WM_USER_TIME = 0 below).
    const char* focus_env = std::getenv("WDB_SMOKE_FOCUS");
    const bool take_focus = focus_env && focus_env[0] == '1';
    const uint32_t wmh[9] = {1u /*InputHint*/, take_focus ? 1u : 0u /*input*/, 1 /*NormalState*/, 0, 0, 0, 0, 0, 0};
    change_property(conn_, 0, win_, kAtomWmHints, kAtomWmHints, 32, 9, wmh);
    change_property(conn_, 0 /*REPLACE*/, win_, kAtomWmName, kAtomString, 8, static_cast<uint32_t>(std::strlen(title)), title);
    static const char wm_class[] = "present_probe\0present_probe";
    change_property(conn_, 0, win_, kAtomWmClass, kAtomString, 8, sizeof wm_class, wm_class);  // both parts NUL-terminated
    auto atom = [&](const char* name) -> uint32_t {
        XcbAtomReply* r = intern_reply(conn_, intern(conn_, 0, static_cast<uint16_t>(std::strlen(name)), name), nullptr);
        const uint32_t a = r ? r->atom : 0;
        std::free(r);
        return a;
    };
    const uint32_t a_net_name = atom("_NET_WM_NAME"), a_utf8 = atom("UTF8_STRING"), a_type = atom("_NET_WM_WINDOW_TYPE"),
                   a_normal = atom("_NET_WM_WINDOW_TYPE_NORMAL");
    if (a_net_name && a_utf8)
        change_property(conn_, 0, win_, a_net_name, a_utf8, 8, static_cast<uint32_t>(std::strlen(title)), title);
    if (a_type && a_normal) change_property(conn_, 0, win_, a_type, kAtomAtom, 32, 1, &a_normal);
    if (!take_focus) {
        const uint32_t a_user_time = atom("_NET_WM_USER_TIME"), zero = 0;
        if (a_user_time) change_property(conn_, 0, win_, a_user_time, kAtomCardinal, 32, 1, &zero);
    }
    map_window(conn_, win_);
    flush(conn_);
    // Wait for the map (up to 5 s), then for the window manager to settle: 300 ms without an event. width / height follow
    // the last ConfigureNotify; the caller still checks the surface's extent, which is what the swapchain gets.
    width = w;
    height = h;
    bool mapped = false;
    int quiet_ms = 0;
    for (int waited_ms = 0; waited_ms < 5000 && (!mapped || quiet_ms < 300); waited_ms += 10) {
        bool any = false;
        while (auto* ev = static_cast<XcbEvent*>(poll_(conn_))) {
            any = true;
            const uint8_t t = ev->response_type & 0x7f;
            if (t == kMapNotify) mapped = true;
            if (t == kConfigureNotify) {
                const auto* c = reinterpret_cast<const XcbConfigureNotify*>(ev);
                width = c->width;
                height = c->height;
            }
            std::free(ev);
        }
        quiet_ms = any ? 0 : quiet_ms + 10;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    mapped_ = mapped;
    return true;
}

void XWindow::pump() {
    if (!conn_ || !poll_) return;
    while (void* e = poll_(conn_)) std::free(e);
}

void XWindow::close() {
    if (conn_ && disconnect_) disconnect_(conn_);
    conn_ = nullptr;
    win_ = 0;
    if (lib_) dlclose(lib_);
    lib_ = nullptr;
}

}  // namespace ppwin
