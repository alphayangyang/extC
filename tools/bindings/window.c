#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include <stdint.h>
#include <stdlib.h>
#include <time.h>
#include <errno.h>
#include <poll.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/Xatom.h>
#include <cairo-xlib.h>

_Static_assert(sizeof(int) == 4 && sizeof(KeySym) <= 8, "Xlib scalar widths");
_Static_assert(_Generic(DefaultScreen((Display *)0), int: 1, default: 0), "DefaultScreen");
_Static_assert(_Generic(ConnectionNumber((Display *)0), int: 1, default: 0), "ConnectionNumber");
_Static_assert(_Generic(RootWindow((Display *)0, 0), Window: 1, default: 0), "RootWindow");
_Static_assert(_Generic(DefaultVisual((Display *)0, 0), Visual *: 1, default: 0), "DefaultVisual");
_Static_assert(_Generic(&XOpenDisplay, Display * (*)(const char *): 1, default: 0), "ABI mismatch: XOpenDisplay");
_Static_assert(_Generic(&XCloseDisplay, int (*)(Display *): 1, default: 0), "ABI mismatch: XCloseDisplay");
_Static_assert(_Generic(&XMaxRequestSize, long (*)(Display *): 1, default: 0), "ABI mismatch: XMaxRequestSize");
_Static_assert(_Generic(&XCreateSimpleWindow, Window (*)(Display *, Window, int, int, unsigned, unsigned, unsigned, unsigned long, unsigned long): 1, default: 0), "ABI mismatch: XCreateSimpleWindow");
_Static_assert(_Generic(&XSelectInput, int (*)(Display *, Window, long): 1, default: 0), "ABI mismatch: XSelectInput");
_Static_assert(_Generic(&XInternAtom, Atom (*)(Display *, const char *, Bool): 1, default: 0), "ABI mismatch: XInternAtom");
_Static_assert(_Generic(&XSetWMProtocols, Status (*)(Display *, Window, Atom *, int): 1, default: 0), "ABI mismatch: XSetWMProtocols");
_Static_assert(_Generic(&XChangeProperty, int (*)(Display *, Window, Atom, Atom, int, int, const unsigned char *, int): 1, default: 0), "ABI mismatch: XChangeProperty");
_Static_assert(_Generic(&XMapWindow, int (*)(Display *, Window): 1, default: 0), "ABI mismatch: XMapWindow");
_Static_assert(_Generic(&XFlush, int (*)(Display *): 1, default: 0), "ABI mismatch: XFlush");
_Static_assert(_Generic(&XPending, int (*)(Display *): 1, default: 0), "ABI mismatch: XPending");
_Static_assert(_Generic(&XNextEvent, int (*)(Display *, XEvent *): 1, default: 0), "ABI mismatch: XNextEvent");
_Static_assert(_Generic(&XPeekEvent, int (*)(Display *, XEvent *): 1, default: 0), "ABI mismatch: XPeekEvent");
_Static_assert(_Generic(&XLookupString, int (*)(XKeyEvent *, char *, int, KeySym *, XComposeStatus *): 1, default: 0), "ABI mismatch: XLookupString");
_Static_assert(_Generic(&cairo_xlib_surface_create, cairo_surface_t * (*)(Display *, Drawable, Visual *, int, int): 1, default: 0), "ABI mismatch: cairo_xlib_surface_create");
_Static_assert(_Generic(&cairo_xlib_surface_set_size, void (*)(cairo_surface_t *, int, int): 1, default: 0), "ABI mismatch: cairo_xlib_surface_set_size");
_Static_assert(_Generic(&cairo_surface_status, cairo_status_t (*)(cairo_surface_t *): 1, default: 0), "ABI mismatch: cairo_surface_status");
_Static_assert(_Generic(&cairo_surface_flush, void (*)(cairo_surface_t *): 1, default: 0), "ABI mismatch: cairo_surface_flush");
_Static_assert(_Generic(&cairo_surface_destroy, void (*)(cairo_surface_t *): 1, default: 0), "ABI mismatch: cairo_surface_destroy");
_Static_assert(_Generic(&cairo_create, cairo_t * (*)(cairo_surface_t *): 1, default: 0), "ABI mismatch: cairo_create");
_Static_assert(_Generic(&cairo_set_source_surface, void (*)(cairo_t *, cairo_surface_t *, double, double): 1, default: 0), "ABI mismatch: cairo_set_source_surface");
_Static_assert(_Generic(&cairo_paint, void (*)(cairo_t *): 1, default: 0), "ABI mismatch: cairo_paint");
_Static_assert(_Generic(&cairo_status, cairo_status_t (*)(cairo_t *): 1, default: 0), "ABI mismatch: cairo_status");
_Static_assert(_Generic(&cairo_destroy, void (*)(cairo_t *): 1, default: 0), "ABI mismatch: cairo_destroy");
enum { win_timeout = 0, win_expose = 1, win_resize = 2, win_motion = 3, win_leave = 4, win_buttonDown = 5, win_buttonUp = 6, win_wheel = 7, win_key = 8, win_closeRequested = 9, win_destroyed = 10, win_failed = 11 };

typedef struct {
    Display *display;
    Window window;
    Atom protocols, delete_window;
    cairo_surface_t *screen;
    int width, height;
} ExtcWindow;

/* Cairo's Xlib surface dimensions must fit signed 16-bit coordinates. */
static int extcWindowSize(int w, int h) {
    return w > 0 && h > 0 && w <= INT16_MAX && h <= INT16_MAX;
}

/* Validate the byte slice before declaring its property UTF8_STRING.
 * Reject NUL, overlong encodings, surrogates and values above U+10FFFF. */
static int extcWindowTitle(const uint8_t *s, int64_t len) {
    if (len < 0 || len > 4 * UINT16_MAX || (!s && len)) return 0;
    for (int64_t i = 0; i < len;) {
        unsigned c = s[i++];
        if (!c) return 0;
        if (c < 0x80) continue;
        if (c < 0xc2 || c > 0xf4) return 0;
        int n = c < 0xe0 ? 1 : c < 0xf0 ? 2 : 3;
        if (len - i < n || (c == 0xe0 && s[i] < 0xa0) || (c == 0xed && s[i] >= 0xa0) ||
            (c == 0xf0 && s[i] < 0x90) || (c == 0xf4 && s[i] >= 0x90)) return 0;
        while (n--) if ((s[i++] & 0xc0) != 0x80) return 0;
    }
    return 1;
}

void extcWindowClose(void *p) {
    ExtcWindow *x = p;
    if (!x) return;
    if (x->screen) cairo_surface_destroy(x->screen);
    /* The private connection's default DestroyAll also reclaims a partially
     * built window. Never issue XDestroyWindow for a possibly stale XID. */
    if (x->display) XCloseDisplay(x->display);
    free(x);
}

void *extcWindowOpen(int32_t w, int32_t h, const uint8_t *title, int64_t len) {
    if (!extcWindowSize(w, h) || !extcWindowTitle(title, len)) return NULL;
    ExtcWindow *x = calloc(1, sizeof *x);
    if (!x) return NULL;
    Display *d = x->display = XOpenDisplay(NULL);
    /* One core ChangeProperty request has six 4-byte words before the data. */
    if (!d || (len + 3) / 4 + 6 > XMaxRequestSize(d)) goto fail;
    int screen = DefaultScreen(d);
    Window win = x->window = XCreateSimpleWindow(d, RootWindow(d, screen), 0, 0, w, h, 0, 0, 0);
    if (!win || !XSelectInput(d, win, ExposureMask | StructureNotifyMask | KeyPressMask |
                             ButtonPressMask | ButtonReleaseMask | PointerMotionMask | LeaveWindowMask))
        goto fail;
    x->protocols = XInternAtom(d, "WM_PROTOCOLS", False);
    x->delete_window = XInternAtom(d, "WM_DELETE_WINDOW", False);
    Atom name = XInternAtom(d, "_NET_WM_NAME", False);
    Atom utf8 = XInternAtom(d, "UTF8_STRING", False);
    if (!title) title = (const uint8_t *)"";
    if (!x->protocols || !x->delete_window || !name || !utf8 ||
        !XSetWMProtocols(d, win, &x->delete_window, 1) ||
        !XChangeProperty(d, win, XA_WM_NAME, XA_STRING, 8, PropModeReplace, title, (int)len) ||
        !XChangeProperty(d, win, name, utf8, 8, PropModeReplace, title, (int)len)) goto fail;
    x->width = w;
    x->height = h;
    x->screen = cairo_xlib_surface_create(d, win, DefaultVisual(d, screen), w, h);
    if (!x->screen || cairo_surface_status(x->screen) || !XMapWindow(d, win)) goto fail;
    XFlush(d);
    return x;
fail:
    extcWindowClose(x);
    return NULL;
}

int32_t extcWindowFd(void *p) {
    ExtcWindow *x = p;
    return x && x->window ? ConnectionNumber(x->display) : -1;
}

int32_t extcWindowPresent(void *p, void *surface) {
    ExtcWindow *x = p;
    if (!x || !x->window || !surface || cairo_surface_status(surface)) return 0;
    cairo_t *cr = cairo_create(x->screen);
    cairo_set_source_surface(cr, surface, 0, 0);
    cairo_paint(cr);
    cairo_status_t status = cairo_status(cr);
    cairo_destroy(cr);
    cairo_surface_flush(x->screen);
    XFlush(x->display);
    return !status && !cairo_surface_status(x->screen);
}

static int extcWindowEvent(ExtcWindow *x, XEvent *e, int32_t *a, int32_t *b, int32_t *c, uint64_t *sym) {
    if (e->xany.window != x->window) return win_timeout;
    switch (e->type) {
    case DestroyNotify:
        if (e->xdestroywindow.window != x->window) break;
        x->window = None;
        return win_destroyed;
    case ClientMessage:
        if (e->xclient.message_type == x->protocols && e->xclient.format == 32 &&
            (uint32_t)e->xclient.data.l[0] == x->delete_window) return win_closeRequested;
        break;
    case Expose:
        if (!e->xexpose.count) return win_expose;
        break;
    case ConfigureNotify: {
        int w = e->xconfigure.width, h = e->xconfigure.height;
        if (e->xconfigure.window != x->window || (w == x->width && h == x->height)) break;
        if (!extcWindowSize(w, h)) return win_failed;
        cairo_xlib_surface_set_size(x->screen, w, h);
        if (cairo_surface_status(x->screen)) return win_failed;
        *a = x->width = w;
        *b = x->height = h;
        return win_resize;
    }
    case MotionNotify:
        *a = e->xmotion.x;
        *b = e->xmotion.y;
        return win_motion;
    case LeaveNotify:
        return win_leave;
    case ButtonPress: case ButtonRelease:
        *a = e->xbutton.x;
        *b = e->xbutton.y;
        if (e->xbutton.button == Button4 || e->xbutton.button == Button5) {
            if (e->type == ButtonRelease) break;
            *c = e->xbutton.button == Button4 ? 1 : -1;
            return win_wheel;
        }
        *c = (int32_t)e->xbutton.button;
        return e->type == ButtonPress ? win_buttonDown : win_buttonUp;
    case KeyPress: {
        char text[8];
        KeySym key = NoSymbol;
        int n = XLookupString(&e->xkey, text, sizeof text, &key, NULL);
        *sym = key;
        *a = n == 1 && (unsigned char)text[0] < 128 ? text[0] : 0;
        return win_key;
    }
    }
    return win_timeout;
}

static int64_t extcWindowNow(void) {
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t)) return -1;
    return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

static int extcWindowCanMerge(const ExtcWindow *x, const XEvent *e) {
    if (e->xany.window != x->window) return 0;
    return e->type == MotionNotify ||
           (e->type == ConfigureNotify && e->xconfigure.window == x->window &&
            extcWindowSize(e->xconfigure.width, e->xconfigure.height));
}

int32_t extcWindowRead(void *p, int32_t ms, int32_t coalesce,
                       int32_t *a, int32_t *b, int32_t *c, uint64_t *sym) {
    ExtcWindow *x = p;
    if (!x || !a || !b || !c || !sym) return win_failed;
    if (!x->window) return win_destroyed;
    int64_t deadline = 0;
    if (ms > 0) {
        int64_t now = extcWindowNow();
        if (now < 0) return win_failed;
        deadline = now + (int64_t)ms * 1000000;
    }
    /* A zero timeout processes at most one queue snapshot. Positive waits
     * keep one deadline across EINTR, ignored events and unrelated replies. */
    int queued = 0;
    for (;;) {
        if (!queued) queued = XPending(x->display);
        int wait = -1;
        if (ms > 0) {
            int64_t now = extcWindowNow();
            if (now < 0) return win_failed;
            if (now >= deadline) return win_timeout;
            wait = (int)((deadline - now + 999999) / 1000000);
        }
        if (queued > 0) {
            XEvent e = {0};
            XNextEvent(x->display, &e);
            --queued;
            /* Only look within this XPending snapshot. Never wait for a
             * future update or search past an intervening input event. */
            if (coalesce && queued && extcWindowCanMerge(x, &e)) {
                while (queued) {
                    XEvent next;
                    XPeekEvent(x->display, &next);
                    if (next.type != e.type || !extcWindowCanMerge(x, &next)) break;
                    XNextEvent(x->display, &e);
                    --queued;
                }
            }
            int tag = extcWindowEvent(x, &e, a, b, c, sym);
            if (tag != win_timeout) return tag;
            if (!ms && !queued) return win_timeout;
            continue;
        }
        if (!ms) return win_timeout;
        struct pollfd fd = {ConnectionNumber(x->display), POLLIN, 0};
        int ready = poll(&fd, 1, wait);
        if (ready < 0 && errno == EINTR) continue;
        if (ready < 0 || (fd.revents & (POLLERR | POLLHUP | POLLNVAL))) return win_failed;
        if (!ready) return win_timeout;
    }
}
