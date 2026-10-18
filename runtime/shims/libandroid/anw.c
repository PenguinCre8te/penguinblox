/* ANativeWindow: wraps the loader-created display surface.
 * The loader calls pbx_anw_bind() once its Wayland/X11 window exists;
 * JNI stubs hand this singleton to the engine via ANativeWindow_fromSurface. */
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../common/anw_contract.h"

/* android/native_window.h constants */
#define WINDOW_FORMAT_RGBA_8888 1
#define WINDOW_FORMAT_RGBX_8888 2
#define WINDOW_FORMAT_RGB_565   4

/* android/window.h / native_window.h ABI */
typedef struct ANativeWindow ANativeWindow;
typedef struct ANativeWindowBuffer ANativeWindowBuffer;

static PbxWindow g_window;
static int g_bound;
static void *g_native_display;

void pbx_anw_bind_display(void *native_display) {
    g_native_display = native_display;
}

void *pbx_anw_native_display(void) { return g_native_display; }

void pbx_anw_bind(void *egl_native, int width, int height) {
    g_window.egl_native = egl_native;
    g_window.width = width;
    g_window.height = height;
    g_window.format = WINDOW_FORMAT_RGBA_8888;
    if (g_window.refcount <= 0) g_window.refcount = 1;
    g_bound = 1;
}

void pbx_anw_resize(int width, int height) {
    g_window.width = width;
    g_window.height = height;
}

static float g_buf_scale = 1.0f;

void pbx_anw_set_buffer_scale(float scale) {
    g_buf_scale = (scale > 0.f) ? scale : 1.0f;
}

float pbx_anw_buffer_scale(void) { return g_buf_scale; }

void pbx_anw_get_singleton(PbxWindow **out_window) { *out_window = &g_window; }

void *pbx_anw_egl_native(void *anative_window) {
    PbxWindow *w = (PbxWindow *)anative_window;
    return w ? w->egl_native : NULL;
}

/* ---- ANativeWindow API ---- */

ANativeWindow *ANativeWindow_fromSurface(void *env, void *surface) {
    (void)env;
    (void)surface;
    static int logged;
    if (!logged++) {
        fprintf(stderr, "[anw] ANativeWindow_fromSurface(surface=%p) -> engine wants the display window\n",
                surface);
    }
    if (!g_bound) {
        /* Engine asked before the loader bound a window (headless path). */
        g_window.width = g_window.width ? g_window.width : 1;
        g_window.height = g_window.height ? g_window.height : 1;
        g_window.format = WINDOW_FORMAT_RGBA_8888;
        g_window.refcount = 1;
        g_bound = 1;
    }
    g_window.refcount++;
    return (ANativeWindow *)&g_window;
}

void ANativeWindow_acquire(ANativeWindow *w) {
    if (w) ((PbxWindow *)w)->refcount++;
}

void ANativeWindow_release(ANativeWindow *w) {
    if (!w) return;
    PbxWindow *pw = (PbxWindow *)w;
    if (--pw->refcount <= 0) {
        /* The singleton never dies; floor at 1 so late calls still work. */
        pw->refcount = 1;
    }
}

/* PBX_TRACE_ANW=1: log who asks for the window geometry. Tells us whether the
 * engine polls the size every frame (resize is then automatic) or only once at
 * startup (resize needs an explicit surface-changed notification). */
static long g_n_getw;
static int anw_trace(void) {
    static int t = -1;
    if (t < 0) t = getenv("PBX_TRACE_ANW") != NULL;
    return t;
}

int32_t ANativeWindow_getWidth(ANativeWindow *w) {
    int32_t v = w ? ((PbxWindow *)w)->width : 0;
    long n = ++g_n_getw;
    if (anw_trace() && (n <= 4 || (n % 600) == 0))
        fprintf(stderr, "[anw] getWidth -> %d (#%ld)\n", v, n);
    return v;
}

int32_t ANativeWindow_getHeight(ANativeWindow *w) {
    int32_t v = w ? ((PbxWindow *)w)->height : 0;
    if (anw_trace() && (g_n_getw <= 4 || (g_n_getw % 600) == 0))
        fprintf(stderr, "[anw] getHeight -> %d\n", v);
    return v;
}

int32_t ANativeWindow_getFormat(ANativeWindow *w) {
    return w ? ((PbxWindow *)w)->format : WINDOW_FORMAT_RGBA_8888;
}

int32_t ANativeWindow_setBuffersGeometry(ANativeWindow *w, int32_t width,
                                          int32_t height, int32_t format) {
    if (!w) return -EINVAL;
    PbxWindow *pw = (PbxWindow *)w;
    pw->req_width = width;
    pw->req_height = height;
    if (format > 0) pw->format = format;
    /* Size changes are driven by the display backend; store the request. */
    return 0;
}

typedef struct {
    ANativeWindow *common;
    void *bits;
    int32_t width;
    int32_t height;
    int32_t stride;
    int32_t format;
    int32_t reserved[6];
} ANativeWindowBuffer_impl;

int32_t ANativeWindow_lock(ANativeWindow *w, void *outBuffer, void *inOutDirtyBounds) {
    (void)w; (void)outBuffer; (void)inOutDirtyBounds;
    /* CPU-render path (image processing helpers). Not supported: callers treat
     * a negative return as "cannot lock" and fall back. */
    return -ENOSYS;
}

int32_t ANativeWindow_unlockAndPost(ANativeWindow *w) {
    (void)w;
    return -ENOSYS;
}
