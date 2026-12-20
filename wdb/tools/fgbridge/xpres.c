// xpres CLASS SECONDS : frames of that window (or its children) that reached the screen, per second, from the X Present extension. Read-only.
#include <xcb/xcb.h>
#include <xcb/present.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
static xcb_connection_t* c; static const char* cls; static int nsel; static uint8_t op; static xcb_window_t seen[256];
static double now() { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static int is_cls(xcb_window_t w) { xcb_get_property_reply_t* r = xcb_get_property_reply(c, xcb_get_property(c, 0, w, XCB_ATOM_WM_CLASS, XCB_ATOM_STRING, 0, 64), 0); int ok = 0; if (r) { int n = xcb_get_property_value_length(r); char b[300] = {0}; memcpy(b, xcb_get_property_value(r), n < 299 ? n : 299); for (int i = 0; i < n; i++) if (!b[i]) b[i] = ' '; ok = strcasestr(b, cls) != 0; free(r); } return ok; }
static void walk(xcb_window_t w, int in, int depth) { if (depth > 5) return; in = in || is_cls(w);
 if (in) { int k = 0; for (int i = 0; i < nsel; i++) k |= seen[i] == w; if (!k && nsel < 256) { xcb_get_geometry_reply_t* g = xcb_get_geometry_reply(c, xcb_get_geometry(c, w), 0); if (g && g->width > 1000) { seen[nsel++] = w; xcb_present_select_input(c, xcb_generate_id(c), w, XCB_PRESENT_EVENT_MASK_COMPLETE_NOTIFY); } free(g); } }
 xcb_query_tree_reply_t* t = xcb_query_tree_reply(c, xcb_query_tree(c, w), 0); if (!t) return; for (int i = 0; i < xcb_query_tree_children_length(t); i++) walk(xcb_query_tree_children(t)[i], in, depth + 1); free(t); }
int main(int a, char** v) { cls = v[1]; c = xcb_connect(0, 0); const xcb_query_extension_reply_t* e = xcb_get_extension_data(c, &xcb_present_id); if (!e || !e->present) return 1; op = e->major_opcode; free(xcb_present_query_version_reply(c, xcb_present_query_version(c, 1, 2), 0));
 xcb_window_t root = xcb_setup_roots_iterator(xcb_get_setup(c)).data->root; double end = now() + atoi(v[2]), t0 = now(); int shown = 0, skip = 0; unsigned long long last = 0; int dis = 0;
 walk(root, 0, 0); xcb_flush(c); while (now() < end) { xcb_generic_event_t* ev; while ((ev = xcb_poll_for_event(c))) { if ((ev->response_type & 127) == XCB_GE_GENERIC) { xcb_present_complete_notify_event_t* p = (void*)ev; if (p->extension == op && p->event_type == XCB_PRESENT_COMPLETE_NOTIFY && p->kind == XCB_PRESENT_COMPLETE_KIND_PIXMAP) { if (p->mode == XCB_PRESENT_COMPLETE_MODE_SKIP) skip++; else { shown++; if (p->ust != last) dis++; last = p->ust; } } } free(ev); }
  if (now() - t0 >= 2) { printf("shown %.0f/s (distinct times %.0f/s) skipped %.0f/s windows %d\n", shown / (now() - t0), dis / (now() - t0), skip / (now() - t0), nsel); fflush(stdout); shown = skip = dis = 0; t0 = now(); walk(root, 0, 0); xcb_flush(c); } usleep(1000); } }
