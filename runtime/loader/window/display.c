/* Backend selection: PBX_BACKEND / --backend, wayland preferred. */
#include "window.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

PbxWindowBackend *pbx_wayland_backend(void);
PbxWindowBackend *pbx_x11_backend(void);

static PbxWindowBackend *try_open(PbxWindowBackend *b, int w, int h,
                                  const char *title) {
    if (!b) return NULL;
    if (b->open(b, w, h, title) == 0) return b;
    return NULL;
}

PbxWindowBackend *pbx_display_open(const char *prefer, int w, int h,
                                   const char *title) {
    const char *pref = (prefer && *prefer) ? prefer : getenv("PBX_BACKEND");
    if (!pref || !*pref) pref = "auto";

    int try_wayland = (strcmp(pref, "wayland") == 0 || strcmp(pref, "auto") == 0);
    int try_x11 = (strcmp(pref, "x11") == 0 || strcmp(pref, "auto") == 0);

    PbxWindowBackend *b = NULL;
    if (try_wayland && getenv("WAYLAND_DISPLAY"))
        b = try_open(pbx_wayland_backend(), w, h, title);
    if (!b && try_x11 && getenv("DISPLAY"))
        b = try_open(pbx_x11_backend(), w, h, title);

    if (b) {
        fprintf(stderr, "[display] using %s backend (%dx%d)\n", b->name,
                b->width, b->height);
        /* Publish for the EGL wrapper's platform choice. */
        setenv("PBX_BACKEND", b->name, 1);
    } else {
        fprintf(stderr, "[display] no backend available (pref=%s, WAYLAND_DISPLAY=%s, DISPLAY=%s)\n",
                pref,
                getenv("WAYLAND_DISPLAY") ? "set" : "unset",
                getenv("DISPLAY") ? "set" : "unset");
    }
    return b;
}

void pbx_display_close(PbxWindowBackend *b) {
    if (b && b->close) b->close(b);
}
