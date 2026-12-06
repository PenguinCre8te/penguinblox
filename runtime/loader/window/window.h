/* Display backend interface: Wayland (primary) or X11/Xwayland fallback. */
#pragma once

#include <stdint.h>

/* main.c loop control */
extern volatile int pbx_want_quit;

/* ---- input events ---------------------------------------------------------
 * Backends translate their native events into PbxInputEvent and hand them to
 * the sink installed by main.c. Coordinates are surface-local pixels, which is
 * what the engine's JNI input entry points expect (the Java layer forwards
 * android.view.MotionEvent coordinates verbatim). */

enum {
    PBX_EV_NONE = 0,
    PBX_EV_POINTER_ENTER,
    PBX_EV_POINTER_LEAVE,
    PBX_EV_POINTER_MOTION,
    PBX_EV_POINTER_BUTTON,
    PBX_EV_POINTER_WHEEL,
    PBX_EV_TOUCH,
    PBX_EV_KEY,
    PBX_EV_FOCUS,
};

/* android.view.MotionEvent action codes the engine's nativePassInput expects. */
enum {
    PBX_ACT_DOWN = 0,
    PBX_ACT_UP = 1,
    PBX_ACT_MOVE = 2,
    PBX_ACT_CANCEL = 3,
    PBX_ACT_POINTER_DOWN = 5,
    PBX_ACT_POINTER_UP = 6,
};

typedef struct PbxInputEvent {
    int kind;
    int action;      /* PBX_ACT_* for touch events */
    float x, y;      /* surface-local pixels */
    float dx, dy;    /* motion/wheel deltas */
    int pointer_id;
    int button;      /* backend button code (0 = primary) */
    int pressed;     /* for button/key events */
    unsigned key;    /* evdev keycode for PBX_EV_KEY */
    int repeat;      /* key auto-repeat */
} PbxInputEvent;

typedef void (*PbxInputSink)(const PbxInputEvent *ev, void *user);

void pbx_input_set_sink(PbxInputSink sink, void *user);
void pbx_input_emit(const PbxInputEvent *ev);

/* ---- backend -------------------------------------------------------------- */

typedef struct PbxWindowBackend {
    const char *name;
    int width;
    int height;
    void *native; /* EGLNativeWindowType: wl_egl_window* or X11 Window */
    void *native_display; /* wl_display* or X11 Display* (same connection) */
    void *priv;
    int (*open)(struct PbxWindowBackend *self, int w, int h, const char *title);
    int (*wait_mapped)(struct PbxWindowBackend *self, int timeout_ms);
    /* dispatch events; returns 1 when width/height changed (self updated) */
    int (*dispatch)(struct PbxWindowBackend *self, int timeout_ms);
    void (*set_pointer_lock)(struct PbxWindowBackend *self, int locked);
    void (*resize_egl)(struct PbxWindowBackend *self, int w, int h);
    void (*close)(struct PbxWindowBackend *self);
} PbxWindowBackend;

/* prefer: "wayland" | "x11" | "auto" (or $PBX_BACKEND). NULL on failure. */
PbxWindowBackend *pbx_display_open(const char *prefer, int w, int h, const char *title);
void pbx_display_close(PbxWindowBackend *b);
