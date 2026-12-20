// xpass: give another client's X11 window an empty input shape, so that every pointer event passes through it to the window
// below (the game), and it can never be clicked into focus. The AMD frame-gen helper is a Wine window we do not own, so this
// is done from outside. Usage: xpass --class NAME [--min-width N] [--watch SECONDS] [--place-class GAMECLASS] | --class NAME --report
// With --watch it repeats every 2 s for that long (0 = for ever): Wine may re-create or reshape the window.
// --place-class: also keep the window of that class (the game) exactly over its monitor; see place().
// Build: cc -O2 -D_GNU_SOURCE xpass.c -o xpass -lX11 -lXext -lXrandr
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/shape.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

static int quiet_err(Display* d, XErrorEvent* e) { (void)d; (void)e; return 0; }  // windows vanish under us: not fatal

static int walk(Display* d, Window w, const char* cls, int minw, int depth) {
    int n = 0;
    XClassHint ch = {0};
    XWindowAttributes a;
    if (XGetWindowAttributes(d, w, &a) && a.width >= minw && XGetClassHint(d, w, &ch)) {
        int hit = (ch.res_class && strcasestr(ch.res_class, cls)) || (ch.res_name && strcasestr(ch.res_name, cls));
        if (ch.res_name) XFree(ch.res_name);
        if (ch.res_class) XFree(ch.res_class);
        if (hit) {
            XShapeCombineRectangles(d, w, ShapeInput, 0, 0, NULL, 0, ShapeSet, Unsorted);
            n++;
        }
    }
    if (depth < 3) {
        Window r, p, *kids = NULL;
        unsigned nk = 0;
        if (XQueryTree(d, w, &r, &p, &kids, &nk)) {
            for (unsigned i = 0; i < nk; i++) n += walk(d, kids[i], cls, minw, depth + 1);
            if (kids) XFree(kids);
        }
    }
    return n;
}

// place(): a window of class `cls` is moved and sized exactly over the monitor its centre is on, by an X request, as the
// game's own toolkit would. Moving it from the compositor side instead (KWin script frameGeometry) left Wine with a stale
// idea of where its window is, and the game's pointer lock stopped working (rig, 2026-12-14). KWin answers a move request a
// few pixels off (title-bar bookkeeping), so the error seen is added to the next request.
#include <X11/extensions/Xrandr.h>
static int place(Display* d, Window root, Window w, const char* cls, int depth, int* cx, int* cy) {
    int n = 0;
    XClassHint ch = {0};
    XWindowAttributes a;
    if (XGetWindowAttributes(d, w, &a) && a.map_state == IsViewable && a.width > 100 && XGetClassHint(d, w, &ch)) {
        int hit = (ch.res_class && strcasestr(ch.res_class, cls)) || (ch.res_name && strcasestr(ch.res_name, cls));
        if (ch.res_name) XFree(ch.res_name);
        if (ch.res_class) XFree(ch.res_class);
        if (hit) {
            int x = 0, y = 0, nm = 0; Window ch2;
            XTranslateCoordinates(d, w, root, 0, 0, &x, &y, &ch2);
            XRRMonitorInfo* m = XRRGetMonitors(d, root, True, &nm);
            for (int i = 0; m && i < nm; i++) {
                int mx = x + a.width / 2, my = y + a.height / 2;
                if (mx < m[i].x || mx >= m[i].x + m[i].width || my < m[i].y || my >= m[i].y + m[i].height) continue;
                if (x != m[i].x || y != m[i].y || a.width != m[i].width || a.height != m[i].height) {
                    // borderless from the window's own side (Motif hints: flags=decorations, decorations=0), as the test
                    // launcher did with xprop. KWin's own noBorder together with a size request left the window 32 px short.
                    long hints[5] = { 2, 0, 0, 0, 0 };
                    Atom mh = XInternAtom(d, "_MOTIF_WM_HINTS", False);
                    XChangeProperty(d, w, mh, mh, 32, PropModeReplace, (unsigned char*)hints, 5);
                    // A few tries only: on the rig KWin kept the game 32 px above the monitor whatever was asked, and asking
                    // for ever would only fight it. The helper's window covers the monitor either way.
                    static Window lastW = 0; static int tries = 0;
                    if (w != lastW) { lastW = w; tries = 0; *cx = *cy = 0; }
                    if (++tries > 4) break;
                    XMoveResizeWindow(d, w, m[i].x + *cx, m[i].y + *cy, m[i].width, m[i].height);
                    *cx += m[i].x - x; *cy += m[i].y - y;
                    if (*cx > 64 || *cx < -64) *cx = 0;
                    if (*cy > 64 || *cy < -64) *cy = 0;
                    printf("xpass: %s window at %d,%d %dx%d -> asked %d,%d %dx%d\n", cls, x, y, a.width, a.height, m[i].x + *cx, m[i].y + *cy, m[i].width, m[i].height);
                    fflush(stdout);
                    n++;
                }
                break;
            }
            if (m) XRRFreeMonitors(m);
            return n;
        }
    }
    if (depth < 1) {
        Window r, p, *kids = NULL;
        unsigned nk = 0;
        if (XQueryTree(d, w, &r, &p, &kids, &nk)) {
            for (unsigned i = 0; i < nk; i++) n += place(d, root, kids[i], cls, depth + 1, cx, cy);
            if (kids) XFree(kids);
        }
    }
    return n;
}

// report(): for every viewable window whose class matches, print where it sits in the tree and how many rectangles its input
// shape has (0 = pointer events pass through), then the same for each ancestor up to the root. Xwayland builds the Wayland
// input region from the input shape of the window that owns the surface (the child of the root), so a pass-through client
// window under a full-shaped ancestor still takes the compositor's pointer focus. Read-only.
static int report(Display* d, Window root, Window w, const char* cls, int depth) {
    int n = 0;
    XClassHint ch = {0};
    XWindowAttributes a;
    if (XGetWindowAttributes(d, w, &a) && a.map_state == IsViewable && a.width > 100 && XGetClassHint(d, w, &ch)) {
        int hit = (ch.res_class && strcasestr(ch.res_class, cls)) || (ch.res_name && strcasestr(ch.res_name, cls));
        if (hit) {
            printf("xpass report: class=%s name=%s\n", ch.res_class ? ch.res_class : "", ch.res_name ? ch.res_name : "");
            for (Window c = w; c;) {
                Window r, p, *kids = NULL; unsigned nk = 0; int nr = -1, ord = 0, x = 0, y = 0; Window t;
                XWindowAttributes ca;
                if (!XGetWindowAttributes(d, c, &ca)) break;
                XRectangle* rs = XShapeGetRectangles(d, c, ShapeInput, &nr, &ord);
                XTranslateCoordinates(d, c, root, 0, 0, &x, &y, &t);
                printf("xpass report:   0x%lx %dx%d at %d,%d override_redirect=%d input_rects=%d", c, ca.width, ca.height, x, y, ca.override_redirect, nr);
                if (rs && nr > 0) printf(" first=%dx%d+%d+%d", rs[0].width, rs[0].height, rs[0].x, rs[0].y);
                if (rs) XFree(rs);
                if (!XQueryTree(d, c, &r, &p, &kids, &nk)) { printf("\n"); break; }
                if (kids) XFree(kids);
                printf(" children=%u%s\n", nk, p == root ? " (child of the root: owns the Wayland surface)" : "");
                if (p == root || !p) break;
                c = p;
            }
            n++;
        }
        if (ch.res_name) XFree(ch.res_name);
        if (ch.res_class) XFree(ch.res_class);
    }
    if (depth < 3) {
        Window r, p, *kids = NULL;
        unsigned nk = 0;
        if (XQueryTree(d, w, &r, &p, &kids, &nk)) {
            for (unsigned i = 0; i < nk; i++) n += report(d, root, kids[i], cls, depth + 1);
            if (kids) XFree(kids);
        }
    }
    return n;
}

int main(int argc, char** argv) {
    const char* cls = NULL;
    const char* pcls = NULL; int pcx = 0, pcy = 0;
    int minw = 100, watch = -1, rep = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--class") && i + 1 < argc) cls = argv[++i];
        else if (!strcmp(argv[i], "--place-class") && i + 1 < argc) pcls = argv[++i];
        else if (!strcmp(argv[i], "--min-width") && i + 1 < argc) minw = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--watch") && i + 1 < argc) watch = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--report")) rep = 1;
    }
    if (!cls) { fprintf(stderr, "usage: xpass --class NAME [--min-width N] [--watch SECONDS]\n"); return 2; }
    Display* d = XOpenDisplay(NULL);
    if (!d) { fprintf(stderr, "xpass: no X display\n"); return 1; }
    int ev, er;
    if (!XShapeQueryExtension(d, &ev, &er)) { fprintf(stderr, "xpass: no SHAPE extension\n"); return 1; }
    XSetErrorHandler(quiet_err);
    if (rep) {      // read-only: changes nothing
        int n = report(d, DefaultRootWindow(d), DefaultRootWindow(d), cls, 0);
        if (!n) printf("xpass report: no viewable window of class %s\n", cls);
        XCloseDisplay(d);
        return n ? 0 : 3;
    }
    int total = 0, last = -1;
    for (int t = 0;; t += 2) {
        int n = walk(d, DefaultRootWindow(d), cls, minw, 0);
        if (pcls) place(d, DefaultRootWindow(d), DefaultRootWindow(d), pcls, 0, &pcx, &pcy);
        XSync(d, False);
        total += n;
        if (n != last) { printf("xpass: %d window(s) of class %s made click-through\n", n, cls); fflush(stdout); last = n; }
        if (watch < 0 || (watch > 0 && t >= watch)) break;
        sleep(2);
    }
    XCloseDisplay(d);
    return total ? 0 : 3;
}
