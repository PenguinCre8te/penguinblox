/* X11 backend (works under Xwayland; simplest EGLNativeWindowType = Window). */
#include "window.h"
#include "anw_contract.h"
#include "fake_jvm.h"   /* pbx_default_dpi_scale() */

#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct {
    Display *dpy;
    Window win;
    Atom wm_delete;
    int mapped;
    int pending_resize;
    /* input: surface px -> engine units (physical / density). X11 has no
     * compositor scale, so this is just 1/PBX_DPI_SCALE. */
    float in_scale;
    float px, py;
    int pressed;
    int trace;
    int camera_grab;
    int keyboard_focused;
    Cursor blank_cursor;   /* hidden-pointer cursor, if PBX_HIDE_OS_CURSOR */
} X11Priv;

/* Linux/evdev button codes (kept local to avoid a kernel-header dependency).
 * X11 core button numbers are 1=left 2=middle 3=right 4/5=vertical wheel
 * 6/7=horizontal wheel. */
#define PBX_BTN_LEFT 0x110
#define PBX_BTN_RIGHT 0x111
#define PBX_BTN_MIDDLE 0x112

static void emit(uint32_t type, float x, float y, float dx, float dy, int button,
                 int pressed, unsigned key) {
    pbx_input_emit(&(PbxInputEvent){.kind = (int)type, .x = x, .y = y, .dx = dx,
                                    .dy = dy, .button = button, .pressed = pressed,
                                    .key = key});
}

/* X11 keycodes are evdev keycodes + 8 on every Xorg/Xwayland keymap, which is
 * exactly what the engine-side mapper (evdev -> android.view.KeyEvent) wants. */
static unsigned keycode_to_evdev(unsigned kc) {
    return kc >= 8 ? kc - 8 : 0;
}

/* Publish the properties a desktop WM/WM_CLASS matcher expects, so the window
 * gets a real titlebar, taskbar entry, icon and sane resize behaviour. */
static void set_wm_props(X11Priv *p, const char *title) {
    Display *d = p->dpy;
    const char *name = (title && *title) ? title : "PenguinBlox";

    XStoreName(d, p->win, name);
    XSetIconName(d, p->win, name);

    Atom utf8 = XInternAtom(d, "UTF8_STRING", False);
    Atom net_name = XInternAtom(d, "_NET_WM_NAME", False);
    XChangeProperty(d, p->win, net_name, utf8, 8, PropModeReplace,
                    (const unsigned char *)name, (int)strlen(name));

    Atom wm_pid = XInternAtom(d, "_NET_WM_PID", False);
    long pid = (long)getpid();
    XChangeProperty(d, p->win, wm_pid, XA_CARDINAL, 32, PropModeReplace,
                    (const unsigned char *)&pid, 1);

    XClassHint cls = {.res_name = (char *)"penguinblox",
                      .res_class = (char *)"PenguinBlox"};
    XSetClassHint(d, p->win, &cls);

    /* Minimum content size + "user can resize" hints: without them some WMs
     * refuse to resize or let the window collapse to nothing. */
    XSizeHints *hints = XAllocSizeHints();
    if (hints) {
        hints->flags = PMinSize;
        hints->min_width = 320;
        hints->min_height = 240;
        XSetWMNormalHints(d, p->win, hints);
        XFree(hints);
    }
}

static int x11_open(PbxWindowBackend *self, int w, int h, const char *title) {
    X11Priv *p = calloc(1, sizeof *p);
    if (!p) return -1;
    p->dpy = XOpenDisplay(NULL);
    if (!p->dpy) {
        fprintf(stderr, "[x11] XOpenDisplay failed (DISPLAY=%s)\n",
                getenv("DISPLAY") ? getenv("DISPLAY") : "(unset)");
        free(p);
        return -1;
    }
    int scr = DefaultScreen(p->dpy);
    Window root = RootWindow(p->dpy, scr);

    /* The engine's natives want coordinates in logical units (physical divided
     * by the reported density), so pointer positions are scaled on the way in. */
    const char *isc = getenv("PBX_INPUT_SCALE");
    if (isc && *isc) {
        p->in_scale = (float)atof(isc);
    } else {
        const char *ds = getenv("PBX_DPI_SCALE");
        float dpi = ds && *ds ? (float)atof(ds) : pbx_default_dpi_scale();
        p->in_scale = dpi > 0 ? 1.0f / dpi : 1.0f;
    }
    if (p->in_scale <= 0) p->in_scale = 1.0f;
    p->trace = getenv("PBX_TRACE_INPUT") != NULL;

    XSetWindowAttributes attrs = {
        .event_mask = ExposureMask | StructureNotifyMask | KeyPressMask |
                      KeyReleaseMask | ButtonPressMask | ButtonReleaseMask |
                      PointerMotionMask | EnterWindowMask | LeaveWindowMask |
                      FocusChangeMask,
    };
    p->win = XCreateWindow(p->dpy, root, 0, 0, (unsigned)w, (unsigned)h, 0,
                           CopyFromParent, InputOutput, CopyFromParent,
                           CWEventMask, &attrs);
    p->wm_delete = XInternAtom(p->dpy, "WM_DELETE_WINDOW", False);
    XSetWMProtocols(p->dpy, p->win, &p->wm_delete, 1);
    /* The engine draws its own cursor, so hide X's (a 1x1 fully transparent
     * pixmap cursor); PBX_HIDE_OS_CURSOR=0 keeps the default pointer. */
    {
        const char *hc = getenv("PBX_HIDE_OS_CURSOR");
        /* Desktop profile: the engine draws its own cursor, so hide X's (a 1x1
         * fully transparent pixmap cursor). Touch profile: no engine cursor, so
         * keep the default pointer. PBX_HIDE_OS_CURSOR=1/0 forces either way. */
        int hide = hc && *hc ? (atoi(hc) != 0) : pbx_desktop_profile();
        if (hide) {
            static const char blank[1] = { 0 };
            Pixmap pm = XCreateBitmapFromData(p->dpy, p->win, blank, 1, 1);
            if (pm != None) {
                XColor none = { 0 };
                Cursor c = XCreatePixmapCursor(p->dpy, pm, pm, &none, &none, 0, 0);
                XFreePixmap(p->dpy, pm);
                if (c != None) {
                    XDefineCursor(p->dpy, p->win, c);
                    p->blank_cursor = c;
                }
            }
        }
    }
    set_wm_props(p, title);
    XMapWindow(p->dpy, p->win);
    XFlush(p->dpy);

    self->priv = p;
    self->native = (void *)(uintptr_t)p->win;
    self->native_display = p->dpy;
    self->width = w;
    self->height = h;
    /* X11 is used in device pixels; no compositor scale to fold in, but keep the
     * shared density contract consistent. */
    pbx_anw_set_buffer_scale(1.0f);
    return 0;
}

static int x11_wait_mapped(PbxWindowBackend *self, int timeout_ms) {
    X11Priv *p = self->priv;
    int elapsed = 0;
    while (!p->mapped && elapsed < timeout_ms) {
        struct pollfd pfd = {.fd = ConnectionNumber(p->dpy), .events = POLLIN};
        int r = poll(&pfd, 1, 50);
        elapsed += 50;
        if (r > 0) {
            while (XPending(p->dpy)) {
                XEvent ev;
                XNextEvent(p->dpy, &ev);
                if (ev.type == MapNotify || ev.type == Expose) p->mapped = 1;
                if (ev.type == ConfigureNotify) {
                    self->width = ev.xconfigure.width;
                    self->height = ev.xconfigure.height;
                    p->pending_resize = 1;
                }
            }
        }
    }
    return p->mapped ? 0 : -1;
}

static int x11_dispatch(PbxWindowBackend *self, int timeout_ms) {
    X11Priv *p = self->priv;
    if (!p) return 0;
    int resized = 0;

    if (!XPending(p->dpy)) {
        struct pollfd pfd = {.fd = ConnectionNumber(p->dpy), .events = POLLIN};
        poll(&pfd, 1, timeout_ms);
    }
    while (XPending(p->dpy)) {
        XEvent ev;
        XNextEvent(p->dpy, &ev);
        switch (ev.type) {
        case ConfigureNotify:
            if (ev.xconfigure.width != self->width ||
                ev.xconfigure.height != self->height) {
                self->width = ev.xconfigure.width;
                self->height = ev.xconfigure.height;
                pbx_anw_resize(self->width, self->height);
                fprintf(stderr, "[x11] resize -> %dx%d\n", self->width, self->height);
                resized = 1;
            }
            break;

        case EnterNotify: {
            p->px = (float)ev.xcrossing.x * p->in_scale;
            p->py = (float)ev.xcrossing.y * p->in_scale;
            if (p->trace) fprintf(stderr, "[input] enter x=%.1f y=%.1f\n", p->px, p->py);
            emit(PBX_EV_POINTER_ENTER, p->px, p->py, 0, 0, 0, 0, 0);
            break;
        }
        case LeaveNotify:
            if (p->trace) fprintf(stderr, "[input] leave\n");
            emit(PBX_EV_POINTER_LEAVE, p->px, p->py, 0, 0, 0, 0, 0);
            break;

        case MotionNotify: {
            if (p->camera_grab) {
                int cx = self->width / 2, cy = self->height / 2;
                float dx = (ev.xmotion.x - cx) * p->in_scale;
                float dy = (ev.xmotion.y - cy) * p->in_scale;
                if (dx || dy) {
                    emit(PBX_EV_POINTER_MOTION, p->px, p->py, dx, dy, 0, p->pressed, 0);
                    XWarpPointer(p->dpy, None, p->win, 0, 0, 0, 0, cx, cy);
                    XFlush(p->dpy);
                }
                break;
            }
            float nx = (float)ev.xmotion.x * p->in_scale;
            float ny = (float)ev.xmotion.y * p->in_scale;
            float dx = nx - p->px, dy = ny - p->py;
            p->px = nx;
            p->py = ny;
            if (p->trace)
                fprintf(stderr, "[input] motion x=%.1f y=%.1f dx=%.1f dy=%.1f\n", nx, ny, dx, dy);
            emit(PBX_EV_POINTER_MOTION, nx, ny, dx, dy, 0, p->pressed, 0);
            break;
        }

        case ButtonPress:
        case ButtonRelease: {
            int down = (ev.type == ButtonPress);
            unsigned b = ev.xbutton.button;
            if (!p->camera_grab) {
                p->px = (float)ev.xbutton.x * p->in_scale;
                p->py = (float)ev.xbutton.y * p->in_scale;
            }
            if (b == 4 || b == 5 || b == 6 || b == 7) {
                /* wheel: X reports it as button 4/5 (vertical) or 6/7 (horizontal) */
                float dx = (b == 6) ? -1.f : (b == 7) ? 1.f : 0.f;
                float dy = (b == 4) ? -1.f : (b == 5) ? 1.f : 0.f;
                if (p->trace)
                    fprintf(stderr, "[input] wheel x=%.1f y=%.1f dx=%.1f dy=%.1f\n",
                            p->px, p->py, dx, dy);
                emit(PBX_EV_POINTER_WHEEL, p->px, p->py, dx, dy, 0, 0, 0);
                break;
            }
            int btn = (b == 3) ? 1 : (b == 2) ? 2 : 0; /* 0 = primary */
            p->pressed = down;
            if (p->trace)
                fprintf(stderr, "[input] button x=%.1f y=%.1f btn=%d down=%d\n",
                        p->px, p->py, btn, down);
            emit(PBX_EV_POINTER_BUTTON, p->px, p->py, 0, 0, btn, down, 0);
            break;
        }

        case KeyPress:
        case KeyRelease: {
            unsigned ev_kc = keycode_to_evdev(ev.xkey.keycode);
            if (p->trace)
                fprintf(stderr, "[input] key xcode=%u down=%d\n", ev.xkey.keycode,
                        ev.type == KeyPress);
            emit(PBX_EV_KEY, p->px, p->py, 0, 0, 0, ev.type == KeyPress, ev_kc);
            break;
        }

        case FocusIn:
        case FocusOut:
            p->keyboard_focused = ev.type == FocusIn;
            if (ev.type == FocusOut && p->camera_grab) {
                p->camera_grab = 0;
                XUngrabPointer(p->dpy, CurrentTime);
            }
            emit(PBX_EV_FOCUS, p->px, p->py, 0, 0, 0, ev.type == FocusIn, 0);
            break;

        case ClientMessage:
            if ((Atom)ev.xclient.data.l[0] == p->wm_delete) {
                fprintf(stderr, "[x11] window close requested\n");
                pbx_want_quit = 1;
            }
            break;
        default:
            break;
        }
    }
    return resized;
}

static void x11_resize_egl(PbxWindowBackend *self, int w, int h) {
    X11Priv *p = self->priv;
    if (p && p->dpy) {
        XResizeWindow(p->dpy, p->win, (unsigned)w, (unsigned)h);
        XFlush(p->dpy);
    }
}

static void x11_set_pointer_lock(PbxWindowBackend *self, int locked) {
    X11Priv *p = self->priv;
    if (!p) return;
    if ((!locked || !p->keyboard_focused) && p->camera_grab) {
        p->camera_grab = 0;
        XWarpPointer(p->dpy, None, p->win, 0, 0, 0, 0,
                     (int)(p->px / p->in_scale), (int)(p->py / p->in_scale));
        XUngrabPointer(p->dpy, CurrentTime);
        XFlush(p->dpy);
    } else if (locked && p->keyboard_focused && !p->camera_grab) {
        int r = XGrabPointer(p->dpy, p->win, False,
            PointerMotionMask | ButtonPressMask | ButtonReleaseMask,
            GrabModeAsync, GrabModeAsync, p->win, None, CurrentTime);
        if (r == GrabSuccess) {
            p->camera_grab = 1;
            XWarpPointer(p->dpy, None, p->win, 0, 0, 0, 0,
                         self->width / 2, self->height / 2);
            XFlush(p->dpy);
        }
    }
}

static void x11_close(PbxWindowBackend *self) {
    X11Priv *p = self->priv;
    if (!p) return;
    if (p->dpy) {
        if (p->blank_cursor != None) XFreeCursor(p->dpy, p->blank_cursor);
        XDestroyWindow(p->dpy, p->win);
        XCloseDisplay(p->dpy);
    }
    free(p);
    self->priv = NULL;
}

static PbxWindowBackend g_x11 = {
    .name = "x11",
    .open = x11_open,
    .wait_mapped = x11_wait_mapped,
    .dispatch = x11_dispatch,
    .set_pointer_lock = x11_set_pointer_lock,
    .resize_egl = x11_resize_egl,
    .close = x11_close,
};

PbxWindowBackend *pbx_x11_backend(void) { return &g_x11; }
