/* X11 backend (works under Xwayland; simplest EGLNativeWindowType = Window). */
#include "window.h"

#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    Display *dpy;
    Window win;
    Atom wm_delete;
    int mapped;
    int pending_resize;
} X11Priv;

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

    XSetWindowAttributes attrs = {
        .event_mask = ExposureMask | StructureNotifyMask | KeyPressMask |
                      KeyReleaseMask | ButtonPressMask | ButtonReleaseMask |
                      PointerMotionMask | FocusChangeMask,
    };
    p->win = XCreateWindow(p->dpy, root, 0, 0, (unsigned)w, (unsigned)h, 0,
                           CopyFromParent, InputOutput, CopyFromParent,
                           CWEventMask, &attrs);
    XStoreName(p->dpy, p->win, title ? title : "PenguinBlox");
    p->wm_delete = XInternAtom(p->dpy, "WM_DELETE_WINDOW", False);
    XSetWMProtocols(p->dpy, p->win, &p->wm_delete, 1);
    XMapWindow(p->dpy, p->win);
    XFlush(p->dpy);

    self->priv = p;
    self->native = (void *)(uintptr_t)p->win;
    self->native_display = p->dpy;
    self->width = w;
    self->height = h;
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
                resized = 1;
            }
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

static void x11_close(PbxWindowBackend *self) {
    X11Priv *p = self->priv;
    if (!p) return;
    if (p->dpy) {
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
    .resize_egl = x11_resize_egl,
    .close = x11_close,
};

PbxWindowBackend *pbx_x11_backend(void) { return &g_x11; }
