// Shot X11 overlay: fullscreen override-redirect window over a frozen screenshot.
//
// Event-driven API (driven by Blood):
//   shot_overlay_begin()               capture the root window and open the overlay in phase 0
//   shot_overlay_next()                block until a control event, return:
//                                        1 = ENTER (conclude citation)
//                                        2 = CANCEL (Escape key, 4 no-drag clicks
//                                            in a row, or 30s idle)
//                                        3 = 'n' (finalize group, start next)
//                                        4 = 'r' (reset to group 1)
//                                        5 = region selected (phase 0 -> draw phase)
//   shot_overlay_group_store(out_path) snapshot current group (annotation bounds
//                                       + 20px margin, clamped to the region),
//                                       hold the PNG in memory, clear strokes
//   shot_overlay_finish()              write every held PNG to its path, close
//   shot_overlay_abort()               close, discard everything
//
// Phase 0 (select): crosshair cursor, drag a rectangle (XOR rubber band — no
// full-frame repaint per motion). Enter/Space picks the whole screen.
// Phase 1 (draw): pencil cursor, freehand red lines.
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/keysym.h>
#include <X11/cursorfont.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <sys/select.h>
#include <time.h>

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

#define SHOT_EV_NONE 0
#define SHOT_EV_DONE 1
#define SHOT_EV_CANCEL 2
#define SHOT_EV_NEXT_GROUP 3
#define SHOT_EV_RESET 4
#define SHOT_EV_RECT 5

#define SHOT_ANNOT_MARGIN 20
// Cancel gesture #1 (mouse-only): 4 clicks in a row (no drag between them,
// each within SHOT_CLICK_WINDOW_MS of the previous) cancels the session.
#define SHOT_CLICK_STREAK_MAX 4
#define SHOT_CLICK_WINDOW_MS 2000LL
// Cancel gesture #2 (wall clock): no key press or mouse movement for this long
// cancels the session, so a dead keyboard can never strand the user.
#define SHOT_IDLE_TIMEOUT_MS 30000LL

typedef struct { int x, y, new_stroke; } Pt;
typedef struct { unsigned char *png; int len; char *path; } StoredGroup;

static Display *g_dpy = NULL;
static Window g_win = 0;
static GC g_gc = NULL;
static GC g_xor_gc = NULL;
static Cursor g_cur_cross = 0;
static Cursor g_cur_pencil = 0;
static int g_screen = 0;
static XImage *g_ximg = NULL;
static unsigned char *g_base = NULL; // original screenshot, BGRX (w*h*4)
static unsigned char *g_disp = NULL; // displayed buffer, BGRX (w*h*4)
static int g_w = 0, g_h = 0;

static Pt *g_pts = NULL;
static size_t g_pts_n = 0, g_pts_cap = 0;

static StoredGroup *g_stored = NULL;
static size_t g_stored_n = 0, g_stored_cap = 0;

// Interaction state
static int g_phase = 0; // 0=select, 1=draw
static int g_dragging = 0;
static int g_sel_x = 0, g_sel_y = 0, g_sel_w = 0, g_sel_h = 0;
static int g_drag_x0 = 0, g_drag_y0 = 0, g_drag_x1 = 0, g_drag_y1 = 0;
static int g_rband_on = 0; // XOR rubber band currently painted
static int g_rb_x0 = 0, g_rb_y0 = 0, g_rb_x1 = 0, g_rb_y1 = 0;
static int g_drawing = 0;
static int g_last_x = 0, g_last_y = 0;

// Cancel-gesture state
static long long g_last_activity_ms = 0; // last key press / mouse movement (idle timer)
static int g_click_streak = 0;           // consecutive no-drag clicks
static long long g_last_click_ms = 0;    // time of the last counted click
static int g_press_x = 0, g_press_y = 0; // where the current button went down
static int g_press_moved = 0;            // pointer dragged since that press

// ---- freehand rasterizer (red chalk) ----
static float seg_dist(float px, float py, float ax, float ay, float bx, float by) {
    float vx = bx - ax, vy = by - ay;
    float wx = px - ax, wy = py - ay;
    float len2 = vx * vx + vy * vy;
    float t = (len2 > 0.0001f) ? (wx * vx + wy * vy) / len2 : 0.0f;
    if (t < 0.0f) t = 0.0f;
    if (t > 1.0f) t = 1.0f;
    float dx = px - (ax + t * vx), dy = py - (ay + t * vy);
    return sqrtf(dx * dx + dy * dy);
}

static void blend_pixel(unsigned char *p, unsigned char r, unsigned char g, unsigned char b, float a) {
    float ia = 1.0f - a;
    p[0] = (unsigned char)(p[0] * ia + b * a + 0.5f); // B
    p[1] = (unsigned char)(p[1] * ia + g * a + 0.5f); // G
    p[2] = (unsigned char)(p[2] * ia + r * a + 0.5f); // R
    p[3] = 0xFF;
}

static void draw_segment(int px0, int py0, int px1, int py1,
                         int *out_x, int *out_y, int *out_w, int *out_h) {
    const float radius = 2.25f;
    const float opacity = 0.95f;
    int minx = (int)floorf((float)(px0 < px1 ? px0 : px1) - radius - 1.0f);
    int maxx = (int)ceilf((float)(px0 > px1 ? px0 : px1) + radius + 1.0f);
    int miny = (int)floorf((float)(py0 < py1 ? py0 : py1) - radius - 1.0f);
    int maxy = (int)ceilf((float)(py0 > py1 ? py0 : py1) + radius + 1.0f);
    if (minx < 0) minx = 0;
    if (miny < 0) miny = 0;
    if (maxx > g_w - 1) maxx = g_w - 1;
    if (maxy > g_h - 1) maxy = g_h - 1;
    for (int y = miny; y <= maxy; y++) {
        for (int x = minx; x <= maxx; x++) {
            float d = seg_dist((float)x + 0.5f, (float)y + 0.5f,
                               (float)px0, (float)py0, (float)px1, (float)py1);
            float a = radius + 0.5f - d;
            if (a <= 0.0f) continue;
            if (a > 1.0f) a = 1.0f;
            blend_pixel(g_disp + (y * g_w + x) * 4, 255, 59, 48, a * opacity);
        }
    }
    if (out_x) *out_x = minx;
    if (out_y) *out_y = miny;
    if (out_w) *out_w = maxx - minx + 1;
    if (out_h) *out_h = maxy - miny + 1;
}

static void put_region(int x, int y, int w, int h) {
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > g_w) w = g_w - x;
    if (y + h > g_h) h = g_h - y;
    if (w <= 0 || h <= 0) return;
    XPutImage(g_dpy, g_win, g_gc, g_ximg, x, y, x, y, (unsigned)w, (unsigned)h);
}

static void put_full(void) {
    XPutImage(g_dpy, g_win, g_gc, g_ximg, 0, 0, 0, 0, (unsigned)g_w, (unsigned)g_h);
}

static void pts_clear(void) { g_pts_n = 0; }

static void pts_push(int x, int y, int new_stroke) {
    if (g_pts_n == g_pts_cap) {
        size_t cap = g_pts_cap ? g_pts_cap * 2 : 1024;
        Pt *np = (Pt *)realloc(g_pts, cap * sizeof(Pt));
        if (np == NULL) return;
        g_pts = np;
        g_pts_cap = cap;
    }
    g_pts[g_pts_n].x = x;
    g_pts[g_pts_n].y = y;
    g_pts[g_pts_n].new_stroke = new_stroke;
    g_pts_n++;
}

static void stored_clear(void) {
    for (size_t i = 0; i < g_stored_n; i++) {
        free(g_stored[i].png);
        free(g_stored[i].path);
    }
    g_stored_n = 0;
}

static void stored_push(unsigned char *png, int len, const char *path) {
    if (g_stored_n == g_stored_cap) {
        size_t cap = g_stored_cap ? g_stored_cap * 2 : 8;
        StoredGroup *ng = (StoredGroup *)realloc(g_stored, cap * sizeof(StoredGroup));
        if (ng == NULL) { free(png); return; }
        g_stored = ng;
        g_stored_cap = cap;
    }
    g_stored[g_stored_n].png = png;
    g_stored[g_stored_n].len = len;
    g_stored[g_stored_n].path = strdup(path);
    g_stored_n++;
}

// ---- rubber band (XOR) for fast rect selection ----
static void rband_paint(int x0, int y0, int x1, int y1) {
    if (x1 < x0) { int t = x0; x0 = x1; x1 = t; }
    if (y1 < y0) { int t = y0; y0 = y1; y1 = t; }
    XDrawRectangle(g_dpy, g_win, g_xor_gc, x0, y0, (unsigned)(x1 - x0), (unsigned)(y1 - y0));
    g_rb_x0 = x0; g_rb_y0 = y0; g_rb_x1 = x1; g_rb_y1 = y1;
    g_rband_on = 1;
}

static void rband_erase(void) {
    if (!g_rband_on) return;
    XDrawRectangle(g_dpy, g_win, g_xor_gc, g_rb_x0, g_rb_y0,
                   (unsigned)(g_rb_x1 - g_rb_x0), (unsigned)(g_rb_y1 - g_rb_y0));
    g_rband_on = 0;
}

// ---- display rebuild ----
static inline void halve_row(int y, int x0, int x1) {
    unsigned char *p = g_disp + ((size_t)y * (size_t)g_w + (size_t)x0) * 4;
    for (int x = x0; x < x1; x++, p += 4) {
        p[0] = (unsigned char)(p[0] >> 1);
        p[1] = (unsigned char)(p[1] >> 1);
        p[2] = (unsigned char)(p[2] >> 1);
    }
}

static void dim_outside(int x0, int y0, int x1, int y1) {
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > g_w) x1 = g_w;
    if (y1 > g_h) y1 = g_h;
    for (int y = 0; y < y0 && y < g_h; y++) halve_row(y, 0, g_w);
    for (int y = y1; y < g_h; y++) halve_row(y, 0, g_w);
    for (int y = y0; y < y1 && y < g_h; y++) {
        halve_row(y, 0, x0);
        halve_row(y, x1, g_w);
    }
}

static void rebuild_disp(void) {
    memcpy(g_disp, g_base, (size_t)g_w * (size_t)g_h * 4);
    if (g_phase == 1 && g_sel_w > 0 && g_sel_h > 0) {
        dim_outside(g_sel_x, g_sel_y, g_sel_x + g_sel_w, g_sel_y + g_sel_h);
        int have_prev = 0, lx = 0, ly = 0;
        for (size_t i = 0; i < g_pts_n; i++) {
            Pt *pt = &g_pts[i];
            if (pt->new_stroke) {
                draw_segment(pt->x, pt->y, pt->x, pt->y, NULL, NULL, NULL, NULL);
                have_prev = 1;
            } else if (have_prev) {
                draw_segment(lx, ly, pt->x, pt->y, NULL, NULL, NULL, NULL);
            }
            lx = pt->x;
            ly = pt->y;
        }
    }
    put_full();
}

static void show_plain_base(void) {
    memcpy(g_disp, g_base, (size_t)g_w * (size_t)g_h * 4);
    put_full();
}

static long long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + (long long)ts.tv_nsec / 1000000;
}

// ---- window lifecycle ----
static void overlay_close_window(void) {
    if (g_dpy != NULL) {
        if (g_win != 0) {
            XUngrabPointer(g_dpy, CurrentTime);
            XUngrabKeyboard(g_dpy, CurrentTime);
            if (g_ximg != NULL) { g_ximg->data = NULL; XDestroyImage(g_ximg); g_ximg = NULL; }
            if (g_gc != NULL) { XFreeGC(g_dpy, g_gc); g_gc = NULL; }
            if (g_xor_gc != NULL) { XFreeGC(g_dpy, g_xor_gc); g_xor_gc = NULL; }
            if (g_cur_cross != 0) { XFreeCursor(g_dpy, g_cur_cross); g_cur_cross = 0; }
            if (g_cur_pencil != 0) { XFreeCursor(g_dpy, g_cur_pencil); g_cur_pencil = 0; }
            XDestroyWindow(g_dpy, g_win);
            g_win = 0;
        }
        XCloseDisplay(g_dpy);
        g_dpy = NULL;
    }
    free(g_base); g_base = NULL;
    free(g_disp); g_disp = NULL;
    free(g_pts); g_pts = NULL;
    g_pts_n = 0; g_pts_cap = 0;
    stored_clear();
    free(g_stored); g_stored = NULL;
    g_stored_cap = 0;
    g_phase = 0;
    g_dragging = 0;
    g_drawing = 0;
    g_rband_on = 0;
    g_sel_x = g_sel_y = g_sel_w = g_sel_h = 0;
    g_click_streak = 0;
    g_press_moved = 0;
}

static void set_cursor_pencil(void) {
    if (g_dpy != NULL && g_win != 0 && g_cur_pencil != 0)
        XDefineCursor(g_dpy, g_win, g_cur_pencil);
}

static void set_cursor_cross(void) {
    if (g_dpy != NULL && g_win != 0 && g_cur_cross != 0)
        XDefineCursor(g_dpy, g_win, g_cur_cross);
}

// Grab the whole root window straight from the X server (no external tool).
// Returns a BGRX buffer (w*h*4) in *out_base.
static int capture_root(unsigned char **out_base, int *out_w, int *out_h) {
    int rw = DisplayWidth(g_dpy, g_screen);
    int rh = DisplayHeight(g_dpy, g_screen);
    if (rw <= 0 || rh <= 0) return 0;
    Window root = RootWindow(g_dpy, g_screen);
    XImage *img = XGetImage(g_dpy, root, 0, 0, (unsigned)rw, (unsigned)rh, AllPlanes, ZPixmap);
    if (img == NULL) return 0;

    unsigned char *base = (unsigned char *)malloc((size_t)rw * (size_t)rh * 4);
    if (base == NULL) { XDestroyImage(img); return 0; }

    // Fast path: 32bpp LSB-first TrueColor with standard BGRX masks — the
    // server's own layout; copy rows straight across.
    int fast = (img->bits_per_pixel == 32 && img->byte_order == LSBFirst &&
                img->red_mask == 0x00ff0000UL && img->green_mask == 0x0000ff00UL &&
                img->blue_mask == 0x000000ffUL);
    if (fast) {
        for (int y = 0; y < rh; y++) {
            memcpy(base + (size_t)y * (size_t)rw * 4,
                   img->data + (size_t)y * (size_t)img->bytes_per_line,
                   (size_t)rw * 4);
            // keep the alpha byte opaque
            unsigned char *row = base + (size_t)y * (size_t)rw * 4;
            for (int x = 0; x < rw; x++) row[x * 4 + 3] = 0xFF;
        }
    } else {
        for (int y = 0; y < rh; y++) {
            unsigned char *row = base + (size_t)y * (size_t)rw * 4;
            for (int x = 0; x < rw; x++) {
                unsigned long px = XGetPixel(img, x, y);
                row[x * 4 + 0] = (unsigned char)(px & 0xff);         // B
                row[x * 4 + 1] = (unsigned char)((px >> 8) & 0xff);  // G
                row[x * 4 + 2] = (unsigned char)((px >> 16) & 0xff); // R
                row[x * 4 + 3] = 0xFF;
            }
        }
    }
    XDestroyImage(img);
    *out_base = base;
    *out_w = rw;
    *out_h = rh;
    return 1;
}

static int overlay_open_window(void) {
    if (g_dpy != NULL) return 0;
    g_dpy = XOpenDisplay(NULL);
    if (g_dpy == NULL) return 0;
    g_screen = DefaultScreen(g_dpy);
    Window root = RootWindow(g_dpy, g_screen);

    if (!capture_root(&g_base, &g_w, &g_h)) {
        free(g_base); g_base = NULL;
        XCloseDisplay(g_dpy); g_dpy = NULL;
        return 0;
    }
    g_disp = (unsigned char *)malloc((size_t)g_w * (size_t)g_h * 4);
    if (g_disp == NULL) {
        free(g_base); g_base = NULL;
        XCloseDisplay(g_dpy); g_dpy = NULL;
        return 0;
    }
    memcpy(g_disp, g_base, (size_t)g_w * (size_t)g_h * 4);

    XSetWindowAttributes attrs;
    attrs.override_redirect = True;
    attrs.event_mask = KeyPressMask | ButtonPressMask | ButtonReleaseMask |
                       PointerMotionMask | ExposureMask;
    attrs.background_pixel = BlackPixel(g_dpy, g_screen);
    attrs.border_pixel = BlackPixel(g_dpy, g_screen);

    g_win = XCreateWindow(g_dpy, root, 0, 0, (unsigned)g_w, (unsigned)g_h, 0,
                          DefaultDepth(g_dpy, g_screen), InputOutput,
                          DefaultVisual(g_dpy, g_screen),
                          CWOverrideRedirect | CWEventMask | CWBackPixel | CWBorderPixel,
                          &attrs);
    if (g_win == 0) {
        free(g_base); free(g_disp); g_base = NULL; g_disp = NULL;
        XCloseDisplay(g_dpy); g_dpy = NULL;
        return 0;
    }

    g_gc = XCreateGC(g_dpy, g_win, 0, NULL);
    g_xor_gc = XCreateGC(g_dpy, g_win, 0, NULL);
    XSetFunction(g_dpy, g_xor_gc, GXinvert);
    XSetForeground(g_dpy, g_xor_gc, ~0UL);
    XSetSubwindowMode(g_dpy, g_xor_gc, IncludeInferiors);

    g_cur_cross = XCreateFontCursor(g_dpy, XC_crosshair);
    g_cur_pencil = XCreateFontCursor(g_dpy, XC_pencil);

    g_ximg = XCreateImage(g_dpy, DefaultVisual(g_dpy, g_screen),
                          DefaultDepth(g_dpy, g_screen), ZPixmap, 0,
                          (char *)g_disp, (unsigned)g_w, (unsigned)g_h, 32, g_w * 4);
    if (g_ximg == NULL) {
        overlay_close_window();
        return 0;
    }

    g_phase = 0;
    g_last_activity_ms = now_ms();
    g_click_streak = 0;
    g_last_click_ms = 0;
    g_press_moved = 0;
    XMapWindow(g_dpy, g_win);
    // XMapWindow is async: the window is not viewable until the server has
    // processed the map. Grabbing a non-viewable window fails (GrabNotViewable),
    // and the old code ignored the return codes — so a grab that did not take
    // left the keyboard going to the focused window (e.g. the terminal) instead
    // of the overlay, and ESC/Enter never reached us. XSync forces the map to
    // be processed first; retry briefly in case the WM is still settling.
    XSync(g_dpy, False);
    for (int attempt = 0;; attempt++) {
        int pr = XGrabPointer(g_dpy, g_win, True,
                              ButtonPressMask | ButtonReleaseMask | PointerMotionMask,
                              GrabModeAsync, GrabModeAsync, g_win, None, CurrentTime);
        int kr = XGrabKeyboard(g_dpy, g_win, True,
                               GrabModeAsync, GrabModeAsync, CurrentTime);
        if (pr == GrabSuccess && kr == GrabSuccess) break;
        if (attempt >= 10) break; // give up; idle/4-click escapes still work
        XUngrabPointer(g_dpy, CurrentTime);
        XUngrabKeyboard(g_dpy, CurrentTime);
        XSync(g_dpy, False);
        struct timespec ts = { 0, 10000000 }; // 10ms
        nanosleep(&ts, NULL);
    }
    set_cursor_cross();
    put_full();
    XFlush(g_dpy);
    return 1;
}

// ---- group snapshot ----
static void compute_group_bounds(int *bx, int *by, int *bw, int *bh) {
    int rx0 = g_sel_x, ry0 = g_sel_y;
    int rx1 = g_sel_x + g_sel_w, ry1 = g_sel_y + g_sel_h;
    if (g_sel_w <= 0 || g_sel_h <= 0) { rx0 = 0; ry0 = 0; rx1 = g_w; ry1 = g_h; }
    if (rx0 < 0) rx0 = 0;
    if (ry0 < 0) ry0 = 0;
    if (rx1 > g_w) rx1 = g_w;
    if (ry1 > g_h) ry1 = g_h;

    int x0 = rx0, y0 = ry0, x1 = rx1, y1 = ry1;
    if (g_pts_n > 0) {
        int minx = g_pts[0].x, maxx = g_pts[0].x;
        int miny = g_pts[0].y, maxy = g_pts[0].y;
        for (size_t i = 1; i < g_pts_n; i++) {
            if (g_pts[i].x < minx) minx = g_pts[i].x;
            if (g_pts[i].x > maxx) maxx = g_pts[i].x;
            if (g_pts[i].y < miny) miny = g_pts[i].y;
            if (g_pts[i].y > maxy) maxy = g_pts[i].y;
        }
        const int pad = SHOT_ANNOT_MARGIN + 3; // +20px margin plus the pen radius
        x0 = minx - pad; y0 = miny - pad;
        x1 = maxx + pad + 1; y1 = maxy + pad + 1;
        if (x0 < rx0) x0 = rx0;
        if (y0 < ry0) y0 = ry0;
        if (x1 > rx1) x1 = rx1;
        if (y1 > ry1) y1 = ry1;
    }
    if (x1 <= x0) x1 = x0 + 1;
    if (y1 <= y0) y1 = y0 + 1;
    if (x1 > g_w) x1 = g_w;
    if (y1 > g_h) y1 = g_h;
    if (x0 >= x1) x0 = x1 - 1;
    if (y0 >= y1) y0 = y1 - 1;
    *bx = x0; *by = y0; *bw = x1 - x0; *bh = y1 - y0;
}

// ---- exported API ----

uint64_t shot_overlay_begin(void) {
    return (uint64_t)overlay_open_window();
}

uint64_t shot_overlay_next(void) {
    if (g_dpy == NULL || g_win == 0) return SHOT_EV_NONE;
    for (;;) {
        // Wait for the next X event, waking at the 30s idle deadline so the
        // wall-clock cancel can fire even while the overlay sits untouched.
        if (XPending(g_dpy) == 0) {
            long long now = now_ms();
            long long elapsed = now - g_last_activity_ms;
            if (elapsed >= SHOT_IDLE_TIMEOUT_MS) return SHOT_EV_CANCEL;
            int x11fd = ConnectionNumber(g_dpy);
            fd_set fds;
            FD_ZERO(&fds);
            FD_SET(x11fd, &fds);
            struct timeval tv;
            long long remaining = SHOT_IDLE_TIMEOUT_MS - elapsed;
            tv.tv_sec = (time_t)(remaining / 1000);
            tv.tv_usec = (suseconds_t)((remaining % 1000) * 1000);
            if (select(x11fd + 1, &fds, NULL, NULL, &tv) <= 0) continue;
        }
        XEvent ev;
        XNextEvent(g_dpy, &ev);

        // ---- cancel gestures ----
        // Wall clock: a key press or mouse movement is activity.
        // Mouse-only: 4 no-drag clicks in a row cancel (a drag or a key press
        // breaks the streak, so deliberate work is never mistaken for it).
        if (ev.type == KeyPress) {
            g_last_activity_ms = now_ms();
            g_click_streak = 0;
        } else if (ev.type == ButtonPress && ev.xbutton.button == Button1) {
            g_last_activity_ms = now_ms();
            g_press_x = ev.xbutton.x;
            g_press_y = ev.xbutton.y;
            g_press_moved = 0;
        } else if (ev.type == MotionNotify) {
            g_last_activity_ms = now_ms();
            if (g_dragging || g_drawing) {
                int dx = abs(ev.xmotion.x - g_press_x);
                int dy = abs(ev.xmotion.y - g_press_y);
                if (dx >= 5 || dy >= 5) {
                    g_press_moved = 1;
                    g_click_streak = 0;
                }
            }
        } else if (ev.type == ButtonRelease && ev.xbutton.button == Button1) {
            if (g_press_moved) {
                g_click_streak = 0;
            } else {
                long long t = now_ms();
                g_click_streak = (t - g_last_click_ms <= SHOT_CLICK_WINDOW_MS)
                                   ? g_click_streak + 1 : 1;
                g_last_click_ms = t;
                if (g_click_streak >= SHOT_CLICK_STREAK_MAX) return SHOT_EV_CANCEL;
            }
        }

        if (ev.type == Expose) {
            if (g_phase == 0) {
                show_plain_base();
                if (g_rband_on) {
                    int x0 = g_rb_x0, y0 = g_rb_y0, x1 = g_rb_x1, y1 = g_rb_y1;
                    g_rband_on = 0;
                    rband_paint(x0, y0, x1, y1);
                }
            } else {
                rebuild_disp();
            }
            XFlush(g_dpy);
            continue;
        }
        if (g_phase == 0) {
            // ---- region selection (fast XOR rubber band) ----
            if (ev.type == ButtonPress && ev.xbutton.button == Button1) {
                rband_erase();
                g_dragging = 1;
                g_drag_x0 = g_drag_x1 = ev.xbutton.x;
                g_drag_y0 = g_drag_y1 = ev.xbutton.y;
                XFlush(g_dpy);
            } else if (ev.type == MotionNotify && g_dragging) {
                int x = ev.xmotion.x, y = ev.xmotion.y;
                if (x != g_drag_x1 || y != g_drag_y1) {
                    g_drag_x1 = x;
                    g_drag_y1 = y;
                    rband_erase();
                    rband_paint(g_drag_x0, g_drag_y0, g_drag_x1, g_drag_y1);
                    XFlush(g_dpy);
                }
            } else if (ev.type == ButtonRelease && ev.xbutton.button == Button1 && g_dragging) {
                g_dragging = 0;
                g_drag_x1 = ev.xbutton.x;
                g_drag_y1 = ev.xbutton.y;
                rband_erase();
                XFlush(g_dpy);
                int sx = g_drag_x0 < g_drag_x1 ? g_drag_x0 : g_drag_x1;
                int sy = g_drag_y0 < g_drag_y1 ? g_drag_y0 : g_drag_y1;
                int sw = abs(g_drag_x1 - g_drag_x0);
                int sh = abs(g_drag_y1 - g_drag_y0);
                if (sw < 5 || sh < 5) { sx = 0; sy = 0; sw = g_w; sh = g_h; }
                if (sx < 0) sx = 0;
                if (sy < 0) sy = 0;
                if (sx + sw > g_w) sw = g_w - sx;
                if (sy + sh > g_h) sh = g_h - sy;
                g_sel_x = sx; g_sel_y = sy; g_sel_w = sw; g_sel_h = sh;
                g_phase = 1;
                set_cursor_pencil();
                rebuild_disp();
                XFlush(g_dpy);
                return SHOT_EV_RECT;
            } else if (ev.type == KeyPress) {
                KeySym ks = XLookupKeysym(&ev.xkey, 0);
                if (ks == XK_Escape) return SHOT_EV_CANCEL;
                else if (ks == XK_Return || ks == XK_KP_Enter || ks == XK_space) {
                    rband_erase();
                    g_sel_x = 0; g_sel_y = 0; g_sel_w = g_w; g_sel_h = g_h;
                    g_phase = 1;
                    set_cursor_pencil();
                    rebuild_disp();
                    XFlush(g_dpy);
                    return SHOT_EV_RECT;
                } else if (ks == XK_r || ks == XK_R) {
                    return SHOT_EV_RESET;
                }
            }
        } else {
            // ---- draw phase: red freehand lines ----
            if (ev.type == ButtonPress && ev.xbutton.button == Button1) {
                g_drawing = 1;
                g_last_x = ev.xbutton.x;
                g_last_y = ev.xbutton.y;
                pts_push(g_last_x, g_last_y, 1);
                int dx, dy, dw, dh;
                draw_segment(g_last_x, g_last_y, g_last_x, g_last_y, &dx, &dy, &dw, &dh);
                put_region(dx, dy, dw, dh);
                XFlush(g_dpy);
            } else if (ev.type == MotionNotify && g_drawing) {
                int x = ev.xmotion.x, y = ev.xmotion.y;
                if (x != g_last_x || y != g_last_y) {
                    pts_push(x, y, 0);
                    int dx, dy, dw, dh;
                    draw_segment(g_last_x, g_last_y, x, y, &dx, &dy, &dw, &dh);
                    put_region(dx, dy, dw, dh);
                    g_last_x = x;
                    g_last_y = y;
                }
            } else if (ev.type == ButtonRelease && ev.xbutton.button == Button1) {
                g_drawing = 0;
            } else if (ev.type == KeyPress) {
                KeySym ks = XLookupKeysym(&ev.xkey, 0);
                if (ks == XK_Escape) return SHOT_EV_CANCEL;
                else if (ks == XK_Return || ks == XK_KP_Enter || ks == XK_space)
                    return SHOT_EV_DONE;
                else if (ks == XK_n || ks == XK_N) return SHOT_EV_NEXT_GROUP;
                else if (ks == XK_r || ks == XK_R) {
                    // reset: discard held groups + strokes, back to region select
                    stored_clear();
                    pts_clear();
                    g_phase = 0;
                    g_dragging = 0;
                    g_drawing = 0;
                    g_sel_x = g_sel_y = g_sel_w = g_sel_h = 0;
                    set_cursor_cross();
                    show_plain_base();
                    XFlush(g_dpy);
                    return SHOT_EV_RESET;
                }
            }
        }
    }
}

// Crop `src` (BGRX) to (sx,sy,sw,sh), encode PNG, hold it in memory under `path`.
static int store_crop(const unsigned char *src, int sx, int sy, int sw, int sh, const char *path) {
    if (sw <= 0 || sh <= 0) return 0;
    unsigned char *rgba = (unsigned char *)malloc((size_t)sw * (size_t)sh * 4);
    if (rgba == NULL) return 0;
    for (int y = 0; y < sh; y++) {
        for (int x = 0; x < sw; x++) {
            const unsigned char *p = src + ((size_t)(sy + y) * (size_t)g_w + (size_t)(sx + x)) * 4;
            unsigned char *q = rgba + ((size_t)y * (size_t)sw + (size_t)x) * 4;
            q[0] = p[2]; q[1] = p[1]; q[2] = p[0]; q[3] = 0xFF;
        }
    }
    int len = 0;
    unsigned char *png = stbi_write_png_to_mem(rgba, (ptrdiff_t)sw * 4, sw, sh, 4, &len);
    free(rgba);
    if (png == NULL || len <= 0) { if (png) free(png); return 0; }
    stored_push(png, len, path);
    return 1;
}

uint64_t shot_overlay_group_store(const uint8_t *out_path, uint64_t out_len) {
    if (g_dpy == NULL || g_win == 0) return 0;
    // Remember whether this group has any annotation strokes: 1 = annotated,
    // 2 = no annotations (plain screenshot region).
    uint64_t had_annotations = g_pts_n > 0 ? 1u : 2u;
    int bx = 0, by = 0, bw = 0, bh = 0;
    compute_group_bounds(&bx, &by, &bw, &bh);
    if (bw <= 0 || bh <= 0) return 0;

    char *path = (char *)malloc((size_t)out_len + 1);
    if (path == NULL) return 0;
    memcpy(path, out_path, (size_t)out_len);
    path[out_len] = '\0';
    int ok = store_crop(g_disp, bx, by, bw, bh, path);
    free(path);
    if (!ok) return 0;

    // Clear strokes for the next group and refresh the display.
    pts_clear();
    rebuild_disp();
    XFlush(g_dpy);
    return had_annotations;
}

// Group 0: the entire unannotated capture region (the original rect draw).
// Held in memory like the other groups and written by shot_overlay_finish().
uint64_t shot_overlay_context_store(const uint8_t *out_path, uint64_t out_len) {
    if (g_dpy == NULL || g_win == 0) return 0;
    int sx = g_sel_x, sy = g_sel_y, sw = g_sel_w, sh = g_sel_h;
    if (sw <= 0 || sh <= 0) { sx = 0; sy = 0; sw = g_w; sh = g_h; }
    if (sx < 0) { sw += sx; sx = 0; }
    if (sy < 0) { sh += sy; sy = 0; }
    if (sx + sw > g_w) sw = g_w - sx;
    if (sy + sh > g_h) sh = g_h - sy;
    if (sw <= 0 || sh <= 0) return 0;

    char *path = (char *)malloc((size_t)out_len + 1);
    if (path == NULL) return 0;
    memcpy(path, out_path, (size_t)out_len);
    path[out_len] = '\0';
    int ok = store_crop(g_base, sx, sy, sw, sh, path);
    free(path);
    return (uint64_t)ok;
}

uint64_t shot_overlay_finish(void) {
    uint64_t written = 0;
    for (size_t i = 0; i < g_stored_n; i++) {
        FILE *f = fopen(g_stored[i].path, "wb");
        if (f == NULL) continue;
        size_t n = fwrite(g_stored[i].png, 1, (size_t)g_stored[i].len, f);
        if (fclose(f) == 0 && n == (size_t)g_stored[i].len) written++;
    }
    overlay_close_window();
    return written;
}

uint64_t shot_overlay_abort(void) {
    overlay_close_window();
    return 0;
}