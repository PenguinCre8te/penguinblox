/* Wayland backend: wl_surface + xdg-shell + wl_egl_window (EGLNativeWindowType). */
#include "window.h"
#include "anw_contract.h"
#include "fake_jvm.h"   /* pbx_default_dpi_scale() */

#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>
#include <wayland-egl.h>

#include "xdg-shell-client-protocol.h"
#include "xdg-decoration-unstable-v1-client-protocol.h"
#include "viewporter-client-protocol.h"
#include "fractional-scale-v1-client-protocol.h"
#include "relative-pointer-unstable-v1-client-protocol.h"
#include "pointer-constraints-unstable-v1-client-protocol.h"
#include <math.h>

typedef struct {
    PbxWindowBackend *self;   /* back-pointer for size updates */
    struct wl_display *dpy;
    struct wl_registry *reg;
    struct wl_compositor *compositor;
    struct xdg_wm_base *wm_base;
    struct zxdg_decoration_manager_v1 *deco_mgr;
    struct wp_viewporter *viewporter;
    struct wp_fractional_scale_manager_v1 *frac_mgr;
    struct wl_seat *seat;
    struct wl_pointer *pointer;
    struct zwp_relative_pointer_manager_v1 *relative_mgr;
    struct zwp_pointer_constraints_v1 *constraints;
    struct zwp_relative_pointer_v1 *relative;
    struct zwp_locked_pointer_v1 *locked;
    int lock_active;
    int keyboard_focused;
    struct wl_keyboard *keyboard;
    struct wl_touch *touch;
    struct wl_surface *surface;
    struct xdg_surface *xdg_surface;
    struct xdg_toplevel *toplevel;
    struct zxdg_toplevel_decoration_v1 *deco;
    struct wp_viewport *viewport;
    struct wp_fractional_scale_v1 *frac;
    struct wl_egl_window *egl_win;
    int configured;
    int closed;
    int hide_cursor;   /* PBX_HIDE_OS_CURSOR: the engine draws its own cursor */
    int pending_w, pending_h;   /* pending logical (surface-local) size */
    /* current pointer state */
    float px, py;
    int p_pressed;
    int p_in_surface;
    int f_mods;
    /* scaling: the EGL buffer is logical * buf_scale; input coordinates arrive
     * in logical surface units and are multiplied by in_scale to match the
     * engine's (physical / density) convention. */
    float dpi;          /* PBX_DPI_SCALE, default pbx_default_dpi_scale() */
    float in_scale;     /* incoming logical px -> engine units */
    float in_scale_override; /* PBX_INPUT_SCALE (0 = derive from dpi) */
    float buf_scale;    /* effective buffer scale (logical -> buffer px) */
    float frac_scale;   /* fractional-scale preferred (0 = unset) */
    int32_t int_scale;  /* wl_surface preferred_buffer_scale, default 1 */
    int scale_locked;   /* PBX_TEST_SCALE override: ignore compositor hints */
    int logical_w, logical_h;
    /* PBX_TEST_RESIZE="<sec>:<W>x<H>": force a compositor-driven resize for
     * testing the resize path without a mouse. Debug hook only. */
    double t0;
    double dbg_resize_at;
    int dbg_w, dbg_h, dbg_done;
} WlPriv;

static void apply_scale(WlPriv *p);

static uint32_t bind_version(uint32_t advertised, const struct wl_interface *known) {
    return advertised < (uint32_t)known->version ? advertised : (uint32_t)known->version;
}

/* ---- input (wl_seat) ------------------------------------------------------
 * The engine is touch-first (the fake JVM reports isTouchDevice=1/dpiScale=2),
 * so pointer events are the primary source. We forward *raw* events and let
 * loader/jni/input.c decide whether to translate them into the engine's touch
 * or mouse entry points ($PBX_INPUT_MODE). */

static const struct wl_seat_listener seat_listener;

static int g_trace_input;

static void trace_ev(const char *what, float x, float y, float dx, float dy,
                     int id, int extra) {
    if (g_trace_input)
        fprintf(stderr, "[input] %s x=%.1f y=%.1f dx=%.1f dy=%.1f id=%d extra=%d\n",
                what, x, y, dx, dy, id, extra);
}

/* Linux/evdev button codes (linux/input-event-codes.h, kept local to avoid a
 * kernel-header dependency). */
#define PBX_BTN_LEFT 0x110u
#define PBX_BTN_RIGHT 0x111u
#define PBX_BTN_MIDDLE 0x112u

static void end_pointer_lock(WlPriv *p) {
    if (p->relative) zwp_relative_pointer_v1_destroy(p->relative);
    if (p->locked) zwp_locked_pointer_v1_destroy(p->locked);
    p->relative = NULL;
    p->locked = NULL;
    p->lock_active = 0;
}

static void relative_motion(void *data, struct zwp_relative_pointer_v1 *rel,
                            uint32_t hi, uint32_t lo, wl_fixed_t dx, wl_fixed_t dy,
                            wl_fixed_t raw_dx, wl_fixed_t raw_dy) {
    (void)rel; (void)hi; (void)lo; (void)raw_dx; (void)raw_dy;
    WlPriv *p = data;
    if (!p->lock_active) return;
    float x = (float)wl_fixed_to_double(dx) * p->in_scale;
    float y = (float)wl_fixed_to_double(dy) * p->in_scale;
    trace_ev("pointer.relative", p->px, p->py, x, y, 0, 0);
    pbx_input_emit(&(PbxInputEvent){.kind = PBX_EV_POINTER_MOTION,
                                    .x = p->px, .y = p->py, .dx = x, .dy = y});
}

static const struct zwp_relative_pointer_v1_listener relative_listener = {
    .relative_motion = relative_motion,
};

static void pointer_locked(void *data, struct zwp_locked_pointer_v1 *lock) {
    (void)lock;
    WlPriv *p = data;
    p->lock_active = 1;
    if (g_trace_input) fprintf(stderr, "[input] pointer locked\n");
}

static void pointer_unlocked(void *data, struct zwp_locked_pointer_v1 *lock) {
    (void)lock;
    WlPriv *p = data;
    p->lock_active = 0;
    if (g_trace_input) fprintf(stderr, "[input] pointer unlocked\n");
}

static const struct zwp_locked_pointer_v1_listener locked_listener = {
    .locked = pointer_locked, .unlocked = pointer_unlocked,
};

static void pointer_enter(void *data, struct wl_pointer *ptr, uint32_t serial,
                          struct wl_surface *surf, wl_fixed_t sx, wl_fixed_t sy) {
    (void)ptr; (void)serial;
    WlPriv *p = data;
    if (surf != p->surface) return;
    p->p_in_surface = 1;
    /* The engine draws its own cursor (a KeyboardMouse sprite) at the position
     * we feed it, so the compositor's arrow is a second, misaligned pointer.
     * A NULL surface unsets the cursor; PBX_HIDE_OS_CURSOR=0 keeps it. */
    if (p->hide_cursor) wl_pointer_set_cursor(ptr, serial, NULL, 0, 0);
    p->px = (float)wl_fixed_to_double(sx) * p->in_scale;
    p->py = (float)wl_fixed_to_double(sy) * p->in_scale;
    trace_ev("pointer.enter", p->px, p->py, 0, 0, 0, 0);
    pbx_input_emit(&(PbxInputEvent){.kind = PBX_EV_POINTER_ENTER, .x = p->px, .y = p->py});
}

static void pointer_leave(void *data, struct wl_pointer *ptr, uint32_t serial,
                          struct wl_surface *surf) {
    (void)ptr; (void)serial;
    WlPriv *p = data;
    if (surf != p->surface) return;
    p->p_in_surface = 0;
    trace_ev("pointer.leave", p->px, p->py, 0, 0, 0, 0);
    pbx_input_emit(&(PbxInputEvent){.kind = PBX_EV_POINTER_LEAVE, .x = p->px, .y = p->py});
}

static void pointer_motion(void *data, struct wl_pointer *ptr, uint32_t time,
                           wl_fixed_t sx, wl_fixed_t sy) {
    (void)ptr; (void)time;
    WlPriv *p = data;
    if (p->lock_active) return;
    float nx = (float)wl_fixed_to_double(sx) * p->in_scale;
    float ny = (float)wl_fixed_to_double(sy) * p->in_scale;
    float dx = nx - p->px, dy = ny - p->py;
    p->px = nx; p->py = ny;
    trace_ev("pointer.motion", nx, ny, dx, dy, 0, p->p_pressed);
    pbx_input_emit(&(PbxInputEvent){.kind = PBX_EV_POINTER_MOTION, .x = nx, .y = ny,
                                    .dx = dx, .dy = dy, .pressed = p->p_pressed});
}

static void pointer_button(void *data, struct wl_pointer *ptr, uint32_t serial,
                           uint32_t time, uint32_t button, uint32_t state) {
    (void)ptr; (void)serial; (void)time;
    WlPriv *p = data;
    int down = (state == WL_POINTER_BUTTON_STATE_PRESSED);
    int btn = 0;
    if (button == PBX_BTN_RIGHT) btn = 1;
    else if (button == PBX_BTN_MIDDLE) btn = 2;
    else if (button != PBX_BTN_LEFT) btn = (int)(button & 0xff);
    p->p_pressed = down;
    trace_ev("pointer.button", p->px, p->py, 0, 0, btn, down);
    pbx_input_emit(&(PbxInputEvent){.kind = PBX_EV_POINTER_BUTTON, .x = p->px, .y = p->py,
                                    .button = btn, .pressed = down});
}

static void pointer_axis(void *data, struct wl_pointer *ptr, uint32_t time,
                         uint32_t axis, wl_fixed_t value) {
    (void)ptr; (void)time;
    WlPriv *p = data;
    float v = (float)wl_fixed_to_double(value);
    float dx = 0, dy = 0;
    if (axis == WL_POINTER_AXIS_HORIZONTAL_SCROLL) dx = v;
    else dy = v;
    trace_ev("pointer.axis", p->px, p->py, dx, dy, 0, 0);
    pbx_input_emit(&(PbxInputEvent){.kind = PBX_EV_POINTER_WHEEL, .x = p->px, .y = p->py,
                                    .dx = dx, .dy = dy});
}

static void pointer_frame(void *data, struct wl_pointer *ptr) { (void)data; (void)ptr; }
static void pointer_axis_source(void *data, struct wl_pointer *ptr, uint32_t src) {
    (void)data; (void)ptr; (void)src;
}
static void pointer_axis_stop(void *data, struct wl_pointer *ptr, uint32_t time, uint32_t axis) {
    (void)data; (void)ptr; (void)time; (void)axis;
}
static void pointer_axis_discrete(void *data, struct wl_pointer *ptr, uint32_t axis, int32_t d) {
    (void)data; (void)ptr; (void)axis; (void)d;
}
static void pointer_axis_value120(void *data, struct wl_pointer *ptr, uint32_t axis, int32_t v) {
    (void)data; (void)ptr; (void)axis; (void)v;
}
static void pointer_axis_relative_direction(void *data, struct wl_pointer *ptr, uint32_t axis, uint32_t dir) {
    (void)data; (void)ptr; (void)axis; (void)dir;
}

static const struct wl_pointer_listener pointer_listener = {
    .enter = pointer_enter,
    .leave = pointer_leave,
    .motion = pointer_motion,
    .button = pointer_button,
    .axis = pointer_axis,
    .frame = pointer_frame,
    .axis_source = pointer_axis_source,
    .axis_stop = pointer_axis_stop,
    .axis_discrete = pointer_axis_discrete,
    .axis_value120 = pointer_axis_value120,
    .axis_relative_direction = pointer_axis_relative_direction,
};

static void touch_down(void *data, struct wl_touch *t, uint32_t serial, uint32_t time,
                       struct wl_surface *surf, int32_t id, wl_fixed_t x, wl_fixed_t y) {
    (void)t; (void)serial; (void)time;
    WlPriv *p = data;
    if (surf && surf != p->surface) return;
    float fx = (float)wl_fixed_to_double(x) * p->in_scale;
    float fy = (float)wl_fixed_to_double(y) * p->in_scale;
    trace_ev("touch.down", fx, fy, 0, 0, id, 0);
    pbx_input_emit(&(PbxInputEvent){.kind = PBX_EV_TOUCH, .action = PBX_ACT_DOWN,
                                    .x = fx, .y = fy, .pointer_id = id});
}

static void touch_up(void *data, struct wl_touch *t, uint32_t serial, uint32_t time, int32_t id) {
    (void)t; (void)serial; (void)time;
    WlPriv *p = data;
    trace_ev("touch.up", p->px, p->py, 0, 0, id, 0);
    pbx_input_emit(&(PbxInputEvent){.kind = PBX_EV_TOUCH, .action = PBX_ACT_UP,
                                    .x = p->px, .y = p->py, .pointer_id = id});
}

static void touch_motion(void *data, struct wl_touch *t, uint32_t time, int32_t id,
                         wl_fixed_t x, wl_fixed_t y) {
    (void)t; (void)time;
    WlPriv *p = data;
    float fx = (float)wl_fixed_to_double(x) * p->in_scale;
    float fy = (float)wl_fixed_to_double(y) * p->in_scale;
    trace_ev("touch.motion", fx, fy, 0, 0, id, 0);
    pbx_input_emit(&(PbxInputEvent){.kind = PBX_EV_TOUCH, .action = PBX_ACT_MOVE,
                                    .x = fx, .y = fy, .pointer_id = id});
}

static void touch_frame(void *data, struct wl_touch *t) { (void)data; (void)t; }

static void touch_cancel(void *data, struct wl_touch *t) {
    (void)t;
    WlPriv *p = data;
    trace_ev("touch.cancel", p->px, p->py, 0, 0, 0, 0);
    pbx_input_emit(&(PbxInputEvent){.kind = PBX_EV_TOUCH, .action = PBX_ACT_CANCEL,
                                    .x = p->px, .y = p->py});
}

static void touch_shape(void *data, struct wl_touch *t, int32_t id, wl_fixed_t a, wl_fixed_t b) {
    (void)data; (void)t; (void)id; (void)a; (void)b;
}
static void touch_orientation(void *data, struct wl_touch *t, int32_t id, wl_fixed_t o) {
    (void)data; (void)t; (void)id; (void)o;
}

static const struct wl_touch_listener touch_listener = {
    .down = touch_down,
    .up = touch_up,
    .motion = touch_motion,
    .frame = touch_frame,
    .cancel = touch_cancel,
    .shape = touch_shape,
    .orientation = touch_orientation,
};

static void keyboard_keymap(void *data, struct wl_keyboard *kb, uint32_t format,
                            int32_t fd, uint32_t size) {
    (void)data; (void)kb; (void)format; (void)size;
    /* We never translate keysym->text: the engine needs raw keycodes. */
    if (fd >= 0) close(fd);
}

static void keyboard_enter(void *data, struct wl_keyboard *kb, uint32_t serial,
                           struct wl_surface *surf, struct wl_array *keys) {
    (void)kb; (void)serial; (void)keys;
    WlPriv *p = data;
    if (surf != p->surface) return;
    p->keyboard_focused = 1;
    trace_ev("kb.enter", 0, 0, 0, 0, 0, 0);
    pbx_input_emit(&(PbxInputEvent){.kind = PBX_EV_FOCUS, .pressed = 1});
}

static void keyboard_leave(void *data, struct wl_keyboard *kb, uint32_t serial,
                           struct wl_surface *surf) {
    (void)kb; (void)serial;
    WlPriv *p = data;
    if (surf != p->surface) return;
    p->keyboard_focused = 0;
    end_pointer_lock(p);
    trace_ev("kb.leave", 0, 0, 0, 0, 0, 0);
    pbx_input_emit(&(PbxInputEvent){.kind = PBX_EV_FOCUS, .pressed = 0});
}

static void keyboard_key(void *data, struct wl_keyboard *kb, uint32_t serial, uint32_t time,
                         uint32_t key, uint32_t state) {
    (void)kb; (void)serial; (void)time;
    WlPriv *p = data;
    int down = (state == WL_KEYBOARD_KEY_STATE_PRESSED);
    /* Wayland sends only pressed/released; clients synthesize repeats from
     * wl_keyboard.repeat_info. */
    int repeat = 0;
    trace_ev("kb.key", 0, 0, 0, 0, (int)key, down);
    pbx_input_emit(&(PbxInputEvent){.kind = PBX_EV_KEY, .key = key,
                                    .pressed = down, .repeat = repeat});
    p->f_mods = p->f_mods; /* modifiers arrive separately */
}

static void keyboard_modifiers(void *data, struct wl_keyboard *kb, uint32_t serial,
                               uint32_t depressed, uint32_t latched,
                               uint32_t locked, uint32_t group) {
    (void)kb; (void)serial; (void)latched; (void)locked; (void)group;
    WlPriv *p = data;
    p->f_mods = (int)depressed;
}

static void keyboard_repeat_info(void *data, struct wl_keyboard *kb, int32_t rate, int32_t delay) {
    (void)data; (void)kb; (void)rate; (void)delay;
}

static const struct wl_keyboard_listener keyboard_listener = {
    .keymap = keyboard_keymap,
    .enter = keyboard_enter,
    .leave = keyboard_leave,
    .key = keyboard_key,
    .modifiers = keyboard_modifiers,
    .repeat_info = keyboard_repeat_info,
};

static void seat_capabilities(void *data, struct wl_seat *seat, uint32_t caps) {
    WlPriv *p = data;
    if ((caps & WL_SEAT_CAPABILITY_POINTER) && !p->pointer) {
        p->pointer = wl_seat_get_pointer(seat);
        wl_pointer_add_listener(p->pointer, &pointer_listener, p);
    } else if (!(caps & WL_SEAT_CAPABILITY_POINTER) && p->pointer) {
        end_pointer_lock(p);
        wl_pointer_release(p->pointer);
        p->pointer = NULL;
    }
    if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !p->keyboard) {
        p->keyboard = wl_seat_get_keyboard(seat);
        wl_keyboard_add_listener(p->keyboard, &keyboard_listener, p);
    } else if (!(caps & WL_SEAT_CAPABILITY_KEYBOARD) && p->keyboard) {
        wl_keyboard_release(p->keyboard);
        p->keyboard = NULL;
    }
    if ((caps & WL_SEAT_CAPABILITY_TOUCH) && !p->touch) {
        p->touch = wl_seat_get_touch(seat);
        wl_touch_add_listener(p->touch, &touch_listener, p);
    } else if (!(caps & WL_SEAT_CAPABILITY_TOUCH) && p->touch) {
        wl_touch_release(p->touch);
        p->touch = NULL;
    }
}

static void seat_name(void *data, struct wl_seat *seat, const char *name) {
    (void)data; (void)seat;
    fprintf(stderr, "[wayland] seat: %s\n", name ? name : "(unnamed)");
}

static const struct wl_seat_listener seat_listener = {
    .capabilities = seat_capabilities,
    .name = seat_name,
};

/* ---- scaling --------------------------------------------------------------
 * The compositor says how many physical pixels one logical pixel maps to:
 * wl_surface.preferred_buffer_scale (integer, wl_compositor v6) and/or
 * wp_fractional_scale_v1.preferred_scale (120ths). We render the EGL buffer at
 * logical*scale and, for fractional scale, map it back to the logical size with
 * wp_viewport. Input arrives in logical surface units, so the multiplier folds
 * in the scale as well as the engine density. */

static void apply_scale(WlPriv *p) {
    float s = p->frac_scale > 0.f ? p->frac_scale : (float)p->int_scale;
    if (s <= 0.f) s = 1.f;
    p->buf_scale = s;
    int lw = p->logical_w > 0 ? p->logical_w : 1;
    int lh = p->logical_h > 0 ? p->logical_h : 1;
    int bw = (int)lroundf((float)lw * s);
    int bh = (int)lroundf((float)lh * s);
    if (bw < 1) bw = 1;
    if (bh < 1) bh = 1;
    if (p->viewport) {
        wl_surface_set_buffer_scale(p->surface, 1);
        wp_viewport_set_destination(p->viewport, lw, lh);
    } else {
        wl_surface_set_buffer_scale(p->surface, (int32_t)(s + 0.5f));
    }
    if (p->egl_win) wl_egl_window_resize(p->egl_win, bw, bh, 0, 0);
    if (p->self) { p->self->width = bw; p->self->height = bh; }
    pbx_anw_resize(bw, bh);
    pbx_anw_set_buffer_scale(s);
    /* Pointer events arrive in logical units; the engine wants
     * viewportPixels / effectiveDensity, and effectiveDensity already carries
     * the buffer scale, so the mapping is just 1/baseDensity. */
    p->in_scale = p->in_scale_override > 0.f ? p->in_scale_override
                                            : (p->dpi > 0.f ? 1.f / p->dpi : 1.f);
}

static void surface_enter(void *data, struct wl_surface *s, struct wl_output *o) {
    (void)data; (void)s; (void)o;
}
static void surface_leave(void *data, struct wl_surface *s, struct wl_output *o) {
    (void)data; (void)s; (void)o;
}
static void surface_preferred_buffer_scale(void *data, struct wl_surface *s, int32_t factor) {
    (void)s;
    WlPriv *p = data;
    if (p->scale_locked) return;
    if (factor > 0) p->int_scale = factor;
    apply_scale(p);
}
static void surface_preferred_buffer_transform(void *data, struct wl_surface *s, uint32_t t) {
    (void)data; (void)s; (void)t;
}
static const struct wl_surface_listener surface_listener = {
    .enter = surface_enter,
    .leave = surface_leave,
    .preferred_buffer_scale = surface_preferred_buffer_scale,
    .preferred_buffer_transform = surface_preferred_buffer_transform,
};

/* ---- decorations ----------------------------------------------------------
 * Ask for server-side decorations so the compositor draws a real titlebar
 * (close/min/max, drag, resize). If only client-side is available we log it and
 * stay borderless rather than drawing our own. */
static void deco_configure(void *data, struct zxdg_toplevel_decoration_v1 *d, uint32_t mode) {
    (void)data; (void)d;
    const char *name = mode == ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE ? "server-side"
                     : mode == ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE ? "client-side"
                     : "none";
    fprintf(stderr, "[wayland] decoration mode: %s\n", name);
}
static const struct zxdg_toplevel_decoration_v1_listener deco_listener = {
    .configure = deco_configure,
};

/* ---- fractional scale ----------------------------------------------------- */
static void frac_preferred_scale(void *data, struct wp_fractional_scale_v1 *fs, uint32_t scale) {
    (void)fs;
    WlPriv *p = data;
    if (p->scale_locked) return;
    if (scale > 0) p->frac_scale = (float)scale / 120.0f;
    apply_scale(p);
}
static const struct wp_fractional_scale_v1_listener frac_listener = {
    .preferred_scale = frac_preferred_scale,
};

/* ---- listeners ---- */

static void registry_global(void *data, struct wl_registry *reg, uint32_t name,
                            const char *iface, uint32_t version) {
    WlPriv *p = data;
    if (strcmp(iface, wl_compositor_interface.name) == 0 && !p->compositor) {
        p->compositor = wl_registry_bind(reg, name, &wl_compositor_interface,
                                         bind_version(version, &wl_compositor_interface));
    } else if (strcmp(iface, xdg_wm_base_interface.name) == 0 && !p->wm_base) {
        p->wm_base = wl_registry_bind(reg, name, &xdg_wm_base_interface,
                                      bind_version(version, &xdg_wm_base_interface));
    } else if (strcmp(iface, wl_seat_interface.name) == 0 && !p->seat) {
        p->seat = wl_registry_bind(reg, name, &wl_seat_interface,
                                   bind_version(version, &wl_seat_interface));
        wl_seat_add_listener(p->seat, &seat_listener, p);
    } else if (strcmp(iface, zxdg_decoration_manager_v1_interface.name) == 0 && !p->deco_mgr) {
        p->deco_mgr = wl_registry_bind(reg, name, &zxdg_decoration_manager_v1_interface,
                                       bind_version(version, &zxdg_decoration_manager_v1_interface));
    } else if (strcmp(iface, wp_viewporter_interface.name) == 0 && !p->viewporter) {
        p->viewporter = wl_registry_bind(reg, name, &wp_viewporter_interface,
                                         bind_version(version, &wp_viewporter_interface));
    } else if (strcmp(iface, wp_fractional_scale_manager_v1_interface.name) == 0 && !p->frac_mgr) {
        p->frac_mgr = wl_registry_bind(reg, name, &wp_fractional_scale_manager_v1_interface,
                                       bind_version(version, &wp_fractional_scale_manager_v1_interface));
    } else if (strcmp(iface, zwp_relative_pointer_manager_v1_interface.name) == 0 && !p->relative_mgr) {
        p->relative_mgr = wl_registry_bind(reg, name, &zwp_relative_pointer_manager_v1_interface, 1);
    } else if (strcmp(iface, zwp_pointer_constraints_v1_interface.name) == 0 && !p->constraints) {
        p->constraints = wl_registry_bind(reg, name, &zwp_pointer_constraints_v1_interface, 1);
    }
}

static void registry_global_remove(void *data, struct wl_registry *reg,
                                   uint32_t name) {
    (void)data; (void)reg; (void)name;
}

static const struct wl_registry_listener registry_listener = {
    .global = registry_global,
    .global_remove = registry_global_remove,
};

static void wm_base_ping(void *data, struct xdg_wm_base *wm, uint32_t serial) {
    (void)data;
    xdg_wm_base_pong(wm, serial);
}

static const struct xdg_wm_base_listener wm_base_listener = {
    .ping = wm_base_ping,
};

static void xdg_surface_configure(void *data, struct xdg_surface *xs,
                                  uint32_t serial) {
    WlPriv *p = data;
    xdg_surface_ack_configure(xs, serial);
    p->configured = 1;
}

static const struct xdg_surface_listener xdg_surface_listener = {
    .configure = xdg_surface_configure,
};

static void toplevel_configure(void *data, struct xdg_toplevel *tl,
                               int32_t width, int32_t height,
                               struct wl_array *states) {
    (void)tl; (void)states;
    WlPriv *p = data;
    if (width > 0 && height > 0 && (width != p->pending_w || height != p->pending_h))
        fprintf(stderr, "[wayland] toplevel configure %dx%d\n", width, height);
    if (width > 0 && height > 0) {
        p->pending_w = width;
        p->pending_h = height;
    }
}

static void toplevel_close(void *data, struct xdg_toplevel *tl) {
    (void)tl;
    WlPriv *p = data;
    p->closed = 1;
    fprintf(stderr, "[wayland] toplevel close requested\n");
    pbx_want_quit = 1;
}

static void toplevel_configure_bounds(void *data, struct xdg_toplevel *tl,
                                      int32_t width, int32_t height) {
    (void)data; (void)tl; (void)width; (void)height;
}

static void toplevel_wm_capabilities(void *data, struct xdg_toplevel *tl,
                                     struct wl_array *caps) {
    (void)data; (void)tl; (void)caps;
}

static const struct xdg_toplevel_listener toplevel_listener = {
    .configure = toplevel_configure,
    .close = toplevel_close,
    .configure_bounds = toplevel_configure_bounds,
    .wm_capabilities = toplevel_wm_capabilities,
};

/* ---- backend ops ---- */

static int wl_open(PbxWindowBackend *self, int w, int h, const char *title) {
    WlPriv *p = calloc(1, sizeof *p);
    if (!p) return -1;
    p->self = self;

    /* The engine's UI hit-tests in logical units: the Java layer divides pointer
     * coordinates by the display density before handing them to the natives.
     * Surface-local events are logical pixels, so the base multiplier is
     * 1/dpiScale (the buffer scale is folded in by apply_scale). */
    const char *isc = getenv("PBX_INPUT_SCALE");
    p->in_scale_override = (isc && *isc) ? (float)atof(isc) : 0.f;
    const char *ds = getenv("PBX_DPI_SCALE");
    p->dpi = ds && *ds ? (float)atof(ds) : pbx_default_dpi_scale();
    if (p->dpi <= 0) p->dpi = 1.0f;
    p->in_scale = p->in_scale_override > 0.f ? p->in_scale_override : 1.0f / p->dpi;
    p->int_scale = 1;
    {
        const char *hc = getenv("PBX_HIDE_OS_CURSOR");
        /* The desktop profile paints its own cursor (the engine's cursor
         * textures), so the compositor arrow would be a double cursor. A touch
         * (mobile) profile has no engine cursor, so keep the OS one. */
        p->hide_cursor = hc && *hc ? (atoi(hc) != 0) : pbx_desktop_profile();
    }
    /* PBX_TEST_SCALE=<s>: pretend the compositor asked for this buffer scale.
     * Lets the HiDPI path be exercised on a scale-1 desktop. Debug hook. */
    {
        const char *ts = getenv("PBX_TEST_SCALE");
        if (ts && *ts) {
            float f = (float)atof(ts);
            if (f > 0.f) {
                p->frac_scale = f;
                p->scale_locked = 1;
                fprintf(stderr, "[wayland] TEST buffer scale %.2f\n", f);
            }
        }
    }
    p->logical_w = w > 0 ? w : 1;
    p->logical_h = h > 0 ? h : 1;
    g_trace_input = getenv("PBX_TRACE_INPUT") != NULL;

    {
        const char *tr = getenv("PBX_TEST_RESIZE");
        double at = 0;
        int tw = 0, th = 0;
        if (tr && sscanf(tr, "%lf:%dx%d", &at, &tw, &th) == 3 && at > 0 &&
            tw > 0 && th > 0) {
            p->dbg_resize_at = at;
            p->dbg_w = tw;
            p->dbg_h = th;
            fprintf(stderr, "[wayland] TEST will resize to %dx%d after %.1fs\n",
                    tw, th, at);
        } else if (tr && sscanf(tr, "%lf:fullscreen", &at) == 1 && at > 0) {
            p->dbg_resize_at = at;
            p->dbg_w = -1;
            fprintf(stderr, "[wayland] TEST will go fullscreen after %.1fs\n", at);
        } else if (tr && sscanf(tr, "%lf:unfullscreen", &at) == 1 && at > 0) {
            p->dbg_resize_at = at;
            p->dbg_w = 0;
            fprintf(stderr, "[wayland] TEST will leave fullscreen after %.1fs\n", at);
        }
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        p->t0 = (double)now.tv_sec + (double)now.tv_nsec / 1e9;
    }

    p->dpy = wl_display_connect(NULL);
    if (!p->dpy) {
        fprintf(stderr, "[wayland] wl_display_connect failed (WAYLAND_DISPLAY=%s)\n",
                getenv("WAYLAND_DISPLAY") ? getenv("WAYLAND_DISPLAY") : "(unset)");
        free(p);
        return -1;
    }
    p->reg = wl_display_get_registry(p->dpy);
    wl_registry_add_listener(p->reg, &registry_listener, p);
    wl_display_roundtrip(p->dpy); /* registry globals */

    if (!p->compositor || !p->wm_base) {
        fprintf(stderr, "[wayland] missing globals (compositor=%p wm_base=%p)\n",
                (void *)p->compositor, (void *)p->wm_base);
        wl_registry_destroy(p->reg);
        wl_display_disconnect(p->dpy);
        free(p);
        return -1;
    }
    xdg_wm_base_add_listener(p->wm_base, &wm_base_listener, p);

    p->surface = wl_compositor_create_surface(p->compositor);
    wl_surface_add_listener(p->surface, &surface_listener, p);
    if (p->viewporter)
        p->viewport = wp_viewporter_get_viewport(p->viewporter, p->surface);
    if (p->frac_mgr) {
        p->frac = wp_fractional_scale_manager_v1_get_fractional_scale(p->frac_mgr, p->surface);
        wp_fractional_scale_v1_add_listener(p->frac, &frac_listener, p);
    }
    p->xdg_surface = xdg_wm_base_get_xdg_surface(p->wm_base, p->surface);
    xdg_surface_add_listener(p->xdg_surface, &xdg_surface_listener, p);
    p->toplevel = xdg_surface_get_toplevel(p->xdg_surface);
    xdg_toplevel_add_listener(p->toplevel, &toplevel_listener, p);
    xdg_toplevel_set_title(p->toplevel, title ? title : "PenguinBlox");
    xdg_toplevel_set_app_id(p->toplevel, "penguinblox");
    xdg_toplevel_set_min_size(p->toplevel, 320, 240);
    if (p->deco_mgr) {
        p->deco = zxdg_decoration_manager_v1_get_toplevel_decoration(p->deco_mgr, p->toplevel);
        zxdg_toplevel_decoration_v1_add_listener(p->deco, &deco_listener, p);
        zxdg_toplevel_decoration_v1_set_mode(p->deco,
                                             ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
    }
    wl_surface_commit(p->surface);

    /* First configure: delivers the initial size, the decoration mode and (on
     * HiDPI) the preferred scale. */
    wl_display_roundtrip(p->dpy);
    if (p->pending_w > 0 && p->pending_h > 0) {
        p->logical_w = p->pending_w;
        p->logical_h = p->pending_h;
    }

    p->egl_win = wl_egl_window_create(p->surface, p->logical_w, p->logical_h);
    if (!p->egl_win) {
        fprintf(stderr, "[wayland] wl_egl_window_create failed\n");
        return -1;
    }

    self->priv = p;
    self->native = p->egl_win;
    self->native_display = p->dpy;
    apply_scale(p); /* sizes the buffer + publishes to the ANativeWindow */
    fprintf(stderr,
            "[wayland] window ready %dx%d logical -> %dx%d buffer "
            "(scale %.2f, input x%.2f, decorations=%s, configured=%d)\n",
            p->logical_w, p->logical_h, self->width, self->height, p->buf_scale,
            p->in_scale, p->deco ? "server-side requested" : "none", p->configured);
    return 0;
}

static int wl_wait_mapped(PbxWindowBackend *self, int timeout_ms) {
    WlPriv *p = self->priv;
    int elapsed = 0;
    while (p && !p->configured && elapsed < timeout_ms) {
        struct pollfd pfd = {.fd = wl_display_get_fd(p->dpy), .events = POLLIN};
        if (poll(&pfd, 1, 50) > 0) wl_display_dispatch(p->dpy);
        else wl_display_flush(p->dpy);
        elapsed += 50;
    }
    return (p && p->configured) ? 0 : -1;
}

static int wl_dispatch(PbxWindowBackend *self, int timeout_ms) {
    WlPriv *p = self->priv;
    if (!p) return 0;

    /* Debug hook: force a compositor resize so the resize path can be tested
     * without dragging the window edge. Sets a pending action string read from
     * PBX_TEST_RESIZE: "<sec>:<W>x<H>" forces a size, "<sec>:full" toggles
     * fullscreen. */
    if (!p->dbg_done && p->dbg_resize_at > 0) {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        if ((double)now.tv_sec + (double)now.tv_nsec / 1e9 - p->t0 >= p->dbg_resize_at) {
            p->dbg_done = 1;
            if (p->toplevel && p->dbg_w > 0 && p->dbg_h > 0) {
                fprintf(stderr, "[wayland] TEST forcing resize to %dx%d\n",
                        p->dbg_w, p->dbg_h);
                xdg_toplevel_set_min_size(p->toplevel, p->dbg_w, p->dbg_h);
                xdg_toplevel_set_max_size(p->toplevel, p->dbg_w, p->dbg_h);
            } else if (p->toplevel && p->dbg_w < 0) {
                fprintf(stderr, "[wayland] TEST forcing fullscreen\n");
                xdg_toplevel_set_fullscreen(p->toplevel, NULL);
            } else if (p->toplevel) {
                fprintf(stderr, "[wayland] TEST forcing un-fullscreen\n");
                xdg_toplevel_unset_fullscreen(p->toplevel);
            }
            wl_surface_commit(p->surface);
        }
    }

    wl_display_flush(p->dpy);

    /* Mesa's EGL (and therefore the engine's render thread) shares this
     * wl_display connection, so plain wl_display_dispatch() can block forever
     * waiting for data that Mesa's read already drained. Use the prepared-read
     * pattern instead: never block inside libwayland, and never read the socket
     * while another thread owns the read token. */
    if (wl_display_prepare_read(p->dpy) == 0) {
        struct pollfd pfd = {.fd = wl_display_get_fd(p->dpy), .events = POLLIN};
        int pr = poll(&pfd, 1, timeout_ms);
        if (pr > 0) {
            if (wl_display_read_events(p->dpy) < 0) {
                fprintf(stderr, "[wayland] read error\n");
                pbx_want_quit = 1;
                return 0;
            }
        } else {
            wl_display_cancel_read(p->dpy);
        }
    } else {
        /* Another thread is the reader: it feeds the default queue for us, so
         * just wait and drain below. */
        struct pollfd none = {.fd = -1, .events = 0};
        poll(&none, 0, timeout_ms);
    }

    if (wl_display_dispatch_pending(p->dpy) < 0) {
        fprintf(stderr, "[wayland] dispatch error\n");
        pbx_want_quit = 1;
        return 0;
    }

    int resized = 0;
    if (p->pending_w > 0 && p->pending_h > 0 &&
        (p->pending_w != p->logical_w || p->pending_h != p->logical_h)) {
        p->logical_w = p->pending_w;
        p->logical_h = p->pending_h;
        apply_scale(p);
        fprintf(stderr, "[wayland] resize -> %dx%d logical, %dx%d buffer\n",
                p->logical_w, p->logical_h, self->width, self->height);
        /* Release the size lock the debug hook took. */
        if (p->dbg_done && p->dbg_w > 0 && p->toplevel) {
            xdg_toplevel_set_min_size(p->toplevel, 320, 240);
            xdg_toplevel_set_max_size(p->toplevel, 0, 0);
        }
        resized = 1;
    }
    return resized;
}

static void wl_resize_egl(PbxWindowBackend *self, int w, int h) {
    WlPriv *p = self->priv;
    if (p && w > 0 && h > 0) {
        p->logical_w = w;
        p->logical_h = h;
        apply_scale(p);
    }
}

static void wl_set_pointer_lock(PbxWindowBackend *self, int locked) {
    WlPriv *p = self->priv;
    if (!p) return;
    if (!locked || !p->keyboard_focused) {
        if (p->locked) end_pointer_lock(p);
        return;
    }
    if (p->locked || !p->pointer || !p->surface || !p->constraints || !p->relative_mgr) return;
    p->relative = zwp_relative_pointer_manager_v1_get_relative_pointer(p->relative_mgr, p->pointer);
    zwp_relative_pointer_v1_add_listener(p->relative, &relative_listener, p);
    p->locked = zwp_pointer_constraints_v1_lock_pointer(
        p->constraints, p->surface, p->pointer, NULL,
        ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_ONESHOT);
    zwp_locked_pointer_v1_add_listener(p->locked, &locked_listener, p);
}

static void wl_close(PbxWindowBackend *self) {
    WlPriv *p = self->priv;
    if (!p) return;
    end_pointer_lock(p);
    if (p->egl_win) wl_egl_window_destroy(p->egl_win);
    if (p->frac) wp_fractional_scale_v1_destroy(p->frac);
    if (p->viewport) wp_viewport_destroy(p->viewport);
    if (p->deco) zxdg_toplevel_decoration_v1_destroy(p->deco);
    if (p->toplevel) xdg_toplevel_destroy(p->toplevel);
    if (p->xdg_surface) xdg_surface_destroy(p->xdg_surface);
    if (p->surface) wl_surface_destroy(p->surface);
    if (p->pointer) wl_pointer_release(p->pointer);
    if (p->keyboard) wl_keyboard_release(p->keyboard);
    if (p->touch) wl_touch_release(p->touch);
    if (p->seat) wl_seat_release(p->seat);
    if (p->relative_mgr) zwp_relative_pointer_manager_v1_destroy(p->relative_mgr);
    if (p->constraints) zwp_pointer_constraints_v1_destroy(p->constraints);
    if (p->frac_mgr) wp_fractional_scale_manager_v1_destroy(p->frac_mgr);
    if (p->viewporter) wp_viewporter_destroy(p->viewporter);
    if (p->deco_mgr) zxdg_decoration_manager_v1_destroy(p->deco_mgr);
    if (p->wm_base) xdg_wm_base_destroy(p->wm_base);
    if (p->compositor) wl_compositor_destroy(p->compositor);
    if (p->reg) wl_registry_destroy(p->reg);
    if (p->dpy) wl_display_disconnect(p->dpy);
    free(p);
    self->priv = NULL;
}

static PbxWindowBackend g_wayland = {
    .name = "wayland",
    .open = wl_open,
    .wait_mapped = wl_wait_mapped,
    .dispatch = wl_dispatch,
    .set_pointer_lock = wl_set_pointer_lock,
    .resize_egl = wl_resize_egl,
    .close = wl_close,
};

PbxWindowBackend *pbx_wayland_backend(void) { return &g_wayland; }
