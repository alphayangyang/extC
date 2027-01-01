#include <stdint.h>
#include <stddef.h>
#include <X11/Xlib.h>
_Static_assert(sizeof(int) == 4 && sizeof(unsigned long) <= 8, "Xlib scalar width");
_Static_assert(_Generic(&XOpenDisplay, Display *(*)(const char *): 1, default: 0), "XOpenDisplay");
_Static_assert(_Generic(&XCloseDisplay, int (*)(Display *): 1, default: 0), "XCloseDisplay");
_Static_assert(_Generic(&XPending, int (*)(Display *): 1, default: 0), "XPending");
_Static_assert(_Generic(&XEventsQueued, int (*)(Display *, int): 1, default: 0), "XEventsQueued");
_Static_assert(_Generic(&XNextEvent, int (*)(Display *, XEvent *): 1, default: 0), "XNextEvent");
_Static_assert(_Generic(DefaultScreen((Display *)0), int: 1, default: 0), "DefaultScreen");
_Static_assert(_Generic(ConnectionNumber((Display *)0), int: 1, default: 0), "ConnectionNumber");

void *extcX11Open(void) { return XOpenDisplay(NULL); }
void extcX11Close(void *d) { (void)XCloseDisplay(d); }
int32_t extcX11Screen(void *d) { return DefaultScreen((Display *)d); }
int32_t extcX11Connection(void *d) { return ConnectionNumber((Display *)d); }
int32_t extcX11Pending(void *d) { return XPending(d); }

int32_t extcX11Poll(void *d, uint64_t *window, int32_t *x, int32_t *y, uint32_t *detail, uint32_t *state, uint64_t *atom) {
    if (XEventsQueued(d, QueuedAlready) <= 0) return 0;
    XEvent e;
    XNextEvent(d, &e);
    switch (e.type) {
    case Expose:
        *window = (uint64_t)e.xexpose.window;
        *x = (int32_t)e.xexpose.count;
        return 1;
    case ConfigureNotify:
        *window = (uint64_t)e.xconfigure.window;
        *x = (int32_t)e.xconfigure.width;
        *y = (int32_t)e.xconfigure.height;
        return 2;
    case MotionNotify:
        *window = (uint64_t)e.xmotion.window;
        *x = (int32_t)e.xmotion.x;
        *y = (int32_t)e.xmotion.y;
        *state = (uint32_t)e.xmotion.state;
        return 3;
    case LeaveNotify:
        *window = (uint64_t)e.xcrossing.window;
        return 4;
    case ButtonPress:
        *window = (uint64_t)e.xbutton.window;
        *x = (int32_t)e.xbutton.x;
        *y = (int32_t)e.xbutton.y;
        *detail = (uint32_t)e.xbutton.button;
        *state = (uint32_t)e.xbutton.state;
        return 5;
    case ButtonRelease:
        *window = (uint64_t)e.xbutton.window;
        *x = (int32_t)e.xbutton.x;
        *y = (int32_t)e.xbutton.y;
        *detail = (uint32_t)e.xbutton.button;
        *state = (uint32_t)e.xbutton.state;
        return 6;
    case KeyPress:
        *window = (uint64_t)e.xkey.window;
        *detail = (uint32_t)e.xkey.keycode;
        *state = (uint32_t)e.xkey.state;
        return 7;
    case KeyRelease:
        *window = (uint64_t)e.xkey.window;
        *detail = (uint32_t)e.xkey.keycode;
        *state = (uint32_t)e.xkey.state;
        return 8;
    case DestroyNotify:
        *window = (uint64_t)e.xdestroywindow.window;
        return 9;
    case ClientMessage:
        if (e.xclient.format != 32) break;
        *window = (uint64_t)e.xclient.window;
        *atom = (uint64_t)e.xclient.message_type;
        *detail = (uint32_t)e.xclient.data.l[0];
        return 10;
    }
    *x = e.type;
    return -1;
}
