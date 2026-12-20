#include "window.h"

#include <dlfcn.h>

#include <time.h>

#include <cstdlib>
#include <cstring>

namespace smoke {

namespace {

// The few xcb types and prototypes needed; layouts follow xcb/xproto.h.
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
struct XcbGeometry {  // xcb_get_geometry_reply_t
    uint8_t response_type, depth;
    uint16_t sequence;
    uint32_t length, root;
    int16_t x, y;
    uint16_t width, height, border_width;
};
struct XcbAtomReply {  // xcb_intern_atom_reply_t
    uint8_t response_type, pad0;
    uint16_t sequence;
    uint32_t length, atom;
};

constexpr uint32_t kCwEventMask = 2048, kEvExposure = 0x8000, kEvStructureNotify = 0x20000, kEvFocusChange = 0x200000;
constexpr uint8_t kMapNotify = 19, kConfigureNotify = 22;
// Predefined atoms (xcb/xproto.h).
constexpr uint32_t kAtomAtom = 4, kAtomCardinal = 6, kAtomString = 31, kAtomWmHints = 35, kAtomWmName = 39, kAtomWmNormalHints = 40,
                   kAtomWmClass = 67, kAtomWmSizeHints = 41;

void sleep_ms(long ms) {
    timespec ts{0, ms * 1000000L};
    nanosleep(&ts, nullptr);
}

}  // namespace

bool NativeWindow::open(uint32_t w, uint32_t h, std::string* err, int16_t x, int16_t y) {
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
    auto gen_id = reinterpret_cast<uint32_t (*)(void*)>(sym("xcb_generate_id"));
    auto create_window = reinterpret_cast<XcbCookie (*)(void*, uint8_t, uint32_t, uint32_t, int16_t, int16_t, uint16_t, uint16_t,
                                                        uint16_t, uint16_t, uint32_t, uint32_t, const void*)>(sym("xcb_create_window"));
    auto map_window = reinterpret_cast<XcbCookie (*)(void*, uint32_t)>(sym("xcb_map_window"));
    auto flush = reinterpret_cast<int (*)(void*)>(sym("xcb_flush"));
    auto change_prop = reinterpret_cast<XcbCookie (*)(void*, uint8_t, uint32_t, uint32_t, uint32_t, uint8_t, uint32_t, const void*)>(
        sym("xcb_change_property"));
    auto intern = reinterpret_cast<XcbCookie (*)(void*, uint8_t, uint16_t, const char*)>(sym("xcb_intern_atom"));
    auto intern_reply = reinterpret_cast<XcbAtomReply* (*)(void*, XcbCookie, void*)>(sym("xcb_intern_atom_reply"));
    auto poll_event = reinterpret_cast<XcbEvent* (*)(void*)>(sym("xcb_poll_for_event"));
    auto get_geom = reinterpret_cast<XcbCookie (*)(void*, uint32_t)>(sym("xcb_get_geometry"));
    auto geom_reply = reinterpret_cast<XcbGeometry* (*)(void*, XcbCookie, void*)>(sym("xcb_get_geometry_reply"));
    disconnect_ = reinterpret_cast<void (*)(void*)>(sym("xcb_disconnect"));
    if (!change_prop || !intern || !intern_reply || !poll_event || !get_geom || !geom_reply) {
        *err = "libxcb.so.1 lacks a required entry point";
        close();
        return false;
    }
    if (!connect || !has_error || !get_setup || !roots || !gen_id || !create_window || !map_window || !flush || !disconnect_) {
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
    const XcbScreenIter it = roots(get_setup(conn_));  // the first screen: enough for a smoke test window
    if (!it.data) {
        *err = "X server reports no screen";
        close();
        return false;
    }
    win_ = gen_id(conn_);
    // Events asked for at creation so MapNotify / ConfigureNotify are not missed.
    const uint32_t ev_mask = kEvStructureNotify | kEvExposure | kEvFocusChange;
    create_window(conn_, 0 /*COPY_FROM_PARENT*/, win_, it.data->root, x, y, static_cast<uint16_t>(w), static_cast<uint16_t>(h), 0,
                  1 /*INPUT_OUTPUT*/, 0 /*COPY_FROM_PARENT*/, kCwEventMask, &ev_mask);

    // What a window manager reads before it maps the window. The size hints fix the size (min = max = base = the request), so a
    // tiling or stacking WM leaves the window alone instead of choosing its own (the 2560x2 windows of the first KDE run).
    // Layout: xcb_size_hints_t, 18 CARD32.
    uint32_t sh[18] = {};
    sh[0] = (1u << 0) | (1u << 1) | (1u << 4) | (1u << 5) | (1u << 8);  // USPosition | USSize | PMinSize | PMaxSize | PBaseSize
    sh[1] = static_cast<uint32_t>(static_cast<int32_t>(x));
    sh[2] = static_cast<uint32_t>(static_cast<int32_t>(y));
    sh[3] = w;
    sh[4] = h;
    sh[5] = sh[7] = w;  // min_width, max_width
    sh[6] = sh[8] = h;  // min_height, max_height
    sh[15] = w;         // base_width
    sh[16] = h;         // base_height
    sh[17] = 1;         // win_gravity NorthWest
    change_prop(conn_, 0 /*REPLACE*/, win_, kAtomWmNormalHints, kAtomWmSizeHints, 32, 18, sh);
    // A test window must not take the desktop's focus from the person at the machine (the owner's feedback, 2026-11-19):
    // WM_HINTS input = False, and below _NET_WM_USER_TIME = 0, which EWMH defines as "do not focus this window when it is
    // mapped". WDB_SMOKE_FOCUS=1 gives the old behaviour (a window that asks for the focus).
    const char* focus_env = std::getenv("WDB_SMOKE_FOCUS");
    const bool take_focus = focus_env && focus_env[0] == '1';
    uint32_t wmh[9] = {1u /*InputHint*/, take_focus ? 1u : 0u /*input*/, 1 /*NormalState*/, 0, 0, 0, 0, 0, 0};
    change_prop(conn_, 0, win_, kAtomWmHints, kAtomWmHints, 32, 9, wmh);
    static const char title[] = "wdb_smoke";
    change_prop(conn_, 0, win_, kAtomWmName, kAtomString, 8, sizeof title - 1, title);
    static const char wm_class[] = "wdb_smoke\0wdb_smoke";
    change_prop(conn_, 0, win_, kAtomWmClass, kAtomString, 8, sizeof wm_class, wm_class);  // sizeof counts the final NUL: both parts terminated
    auto atom = [&](const char* name) -> uint32_t {
        XcbAtomReply* r = intern_reply(conn_, intern(conn_, 0, static_cast<uint16_t>(std::strlen(name)), name), nullptr);
        const uint32_t a = r ? r->atom : 0;
        std::free(r);
        return a;
    };
    const uint32_t a_net_name = atom("_NET_WM_NAME"), a_utf8 = atom("UTF8_STRING"), a_type = atom("_NET_WM_WINDOW_TYPE"),
                   a_normal = atom("_NET_WM_WINDOW_TYPE_NORMAL"), a_protocols = atom("WM_PROTOCOLS"), a_delete = atom("WM_DELETE_WINDOW");
    if (a_net_name && a_utf8) change_prop(conn_, 0, win_, a_net_name, a_utf8, 8, sizeof title - 1, title);
    if (a_type && a_normal) change_prop(conn_, 0, win_, a_type, kAtomAtom, 32, 1, &a_normal);
    if (a_protocols && a_delete) change_prop(conn_, 0, win_, a_protocols, kAtomAtom, 32, 1, &a_delete);
    if (!take_focus) {
        const uint32_t a_user_time = atom("_NET_WM_USER_TIME"), zero = 0;
        if (a_user_time) change_prop(conn_, 0, win_, a_user_time, kAtomCardinal, 32, 1, &zero);
    }

    map_window(conn_, win_);
    flush(conn_);

    // Wait for the map (up to 5 s), then let the window manager settle: any ConfigureNotify within 300 ms of the last event is
    // taken as the current size. A bare X server maps at once and sends no resize.
    uint32_t cw = w, ch = h;
    bool mapped = false;
    int quiet_ms = 0;
    for (int waited_ms = 0; waited_ms < 5000 && (!mapped || quiet_ms < 300); waited_ms += 10) {
        bool any = false;
        while (XcbEvent* ev = poll_event(conn_)) {
            any = true;
            const uint8_t t = ev->response_type & 0x7f;
            if (t == kMapNotify) mapped = true;
            if (t == kConfigureNotify) {
                const auto* c = reinterpret_cast<const XcbConfigureNotify*>(ev);
                cw = c->width;
                ch = c->height;
            }
            std::free(ev);
        }
        quiet_ms = any ? 0 : quiet_ms + 10;
        if (mapped && quiet_ms >= 300) break;
        sleep_ms(10);
    }
    mapped_ = mapped;
    requested_width = w;
    requested_height = h;
    // The server's own answer is the truth (the events can be missing when another client reconfigured earlier).
    if (XcbGeometry* g = geom_reply(conn_, get_geom(conn_, win_), nullptr)) {
        cw = g->width;
        ch = g->height;
        std::free(g);
    }
    width = cw;
    height = ch;
    return true;
}

void NativeWindow::close() {
    if (conn_ && disconnect_) disconnect_(conn_);
    conn_ = nullptr;
    win_ = 0;
    if (lib_) dlclose(lib_);
    lib_ = nullptr;
}

}  // namespace smoke
