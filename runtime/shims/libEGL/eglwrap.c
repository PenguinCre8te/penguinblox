/* libEGL wrapper: passthrough to system Mesa (libEGL.so.1) with one critical
 * adaptation — Android passes an ANativeWindow* to eglCreateWindowSurface,
 * while Mesa wants wl_egl_window* (Wayland) or X11 Window (Xwayland).
 * Uses dlsym indirection (never UND-resolves egl* itself: the wrapper and
 * Mesa both export the same symbol names). */
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "anw_contract.h"

/* Khronos EGL types (1.5) */
typedef void *EGLDisplay;
typedef void *EGLConfig;
typedef void *EGLSurface;
typedef void *EGLContext;
typedef void *EGLNativeDisplayType;
typedef void *EGLNativeWindowType; /* = ANativeWindow* on Android */
typedef int EGLint;
typedef unsigned int EGLBoolean;
typedef unsigned int EGLenum;
typedef void *EGLNativePixmapType;

#define EGL_DEFAULT_DISPLAY ((EGLNativeDisplayType)0)
#define EGL_NO_CONTEXT ((EGLContext)0)
#define EGL_NO_SURFACE ((EGLSurface)0)
#define EGL_NO_DISPLAY ((EGLDisplay)0)

#define PBX_FN(ret, name, ...) \
    static ret (*p_##name)(__VA_ARGS__)
#define PBX_LOAD(name)                                                     \
    do {                                                                   \
        *(void **)(&p_##name) = dlsym(g_egl, #name);                       \
        if (!p_##name) fprintf(stderr, "[EGL] missing %s: %s\n", #name, dlerror()); \
    } while (0)

static void *g_egl;

/* Like PBX_LOAD but tolerates a missing entry point (older EGL). */
#define PBX_LOAD_OPT(name)                                                 \
    do {                                                                   \
        *(void **)(&p_##name) = dlsym(g_egl, #name);                       \
    } while (0)

PBX_FN(EGLDisplay, eglGetDisplay, EGLNativeDisplayType dpy);
PBX_FN(EGLDisplay, eglGetPlatformDisplay, EGLenum platform, void *native,
       const EGLint *attribs);
PBX_FN(EGLBoolean, eglInitialize, EGLDisplay dpy, EGLint *major, EGLint *minor);
PBX_FN(EGLBoolean, eglTerminate, EGLDisplay dpy);
PBX_FN(EGLBoolean, eglChooseConfig, EGLDisplay dpy, const EGLint *attribs,
       EGLConfig *configs, EGLint config_size, EGLint *num);
PBX_FN(EGLContext, eglCreateContext, EGLDisplay dpy, EGLConfig cfg,
       EGLContext share, const EGLint *attribs);
PBX_FN(EGLBoolean, eglDestroyContext, EGLDisplay dpy, EGLContext ctx);
PBX_FN(EGLContext, eglGetCurrentContext, void);
PBX_FN(EGLSurface, eglCreatePbufferSurface, EGLDisplay dpy, EGLConfig cfg,
       const EGLint *attribs);
PBX_FN(EGLSurface, eglCreateWindowSurface, EGLDisplay dpy, EGLConfig cfg,
       EGLNativeWindowType win, const EGLint *attribs);
PBX_FN(EGLBoolean, eglDestroySurface, EGLDisplay dpy, EGLSurface surf);
PBX_FN(EGLBoolean, eglGetConfigAttrib, EGLDisplay dpy, EGLConfig cfg,
       EGLint attr, EGLint *val);
PBX_FN(EGLBoolean, eglMakeCurrent, EGLDisplay dpy, EGLSurface draw,
       EGLSurface read, EGLContext ctx);
PBX_FN(EGLBoolean, eglQuerySurface, EGLDisplay dpy, EGLSurface surf,
       EGLint attr, EGLint *val);
PBX_FN(EGLBoolean, eglSwapBuffers, EGLDisplay dpy, EGLSurface surf);
PBX_FN(EGLBoolean, eglSwapInterval, EGLDisplay dpy, EGLint interval);
PBX_FN(EGLint, eglGetError, void);
PBX_FN(void *, eglGetProcAddress, const char *name);

__attribute__((constructor)) static void pbx_egl_init(void) {
    const char *backend = getenv("PBX_BACKEND");
    if (backend && !strcmp(backend, "wayland"))
        setenv("EGL_PLATFORM", "wayland", 0);
    else if (backend && !strcmp(backend, "x11"))
        setenv("EGL_PLATFORM", "x11", 0);
    /* force=0: an explicit EGL_PLATFORM from the user wins */

    g_egl = dlopen("libEGL.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!g_egl) {
        fprintf(stderr, "[EGL] cannot open libEGL.so.1: %s\n", dlerror());
        return;
    }
    PBX_LOAD(eglGetDisplay);
    PBX_LOAD_OPT(eglGetPlatformDisplay);
    PBX_LOAD(eglInitialize);
    PBX_LOAD(eglTerminate);
    PBX_LOAD(eglChooseConfig);
    PBX_LOAD(eglCreateContext);
    PBX_LOAD(eglDestroyContext);
    PBX_LOAD(eglGetCurrentContext);
    PBX_LOAD(eglCreatePbufferSurface);
    PBX_LOAD(eglCreateWindowSurface);
    PBX_LOAD(eglDestroySurface);
    PBX_LOAD(eglGetConfigAttrib);
    PBX_LOAD(eglMakeCurrent);
    PBX_LOAD(eglQuerySurface);
    PBX_LOAD(eglSwapBuffers);
    PBX_LOAD(eglSwapInterval);
    PBX_LOAD(eglGetError);
    PBX_LOAD(eglGetProcAddress);
    fprintf(stderr, "[EGL] wrapper ready (platform=%s)\n",
            getenv("EGL_PLATFORM") ? getenv("EGL_PLATFORM") : "auto");
}

/* Per-call EGL chatter is off by default: the engine calls eglMakeCurrent /
 * eglSwapBuffers thousands of times per run. PBX_TRACE_EGL=1 turns it back on. */
int pbx_trace_egl(void) {
    static int inited, on;
    if (!inited) {
        inited = 1;
        on = getenv("PBX_TRACE_EGL") != NULL;
    }
    return on;
}

EGLDisplay eglGetDisplay(EGLNativeDisplayType dpy) {
    if (!p_eglGetDisplay) return EGL_NO_DISPLAY;
    /* The engine passes EGL_DEFAULT_DISPLAY (every Android app does), which
     * would make Mesa open its own display-server connection. Our wl_egl_window
     * was created on the loader's connection, so hand Mesa *that* one — libwayland
     * aborts with "Proxy and queue point to different wl_displays" otherwise. */
    if (!dpy) {
        void *nd = pbx_anw_native_display();
        if (nd) {
            dpy = (EGLNativeDisplayType)nd;
            fprintf(stderr, "[EGL] eglGetDisplay(EGL_DEFAULT_DISPLAY) -> loader's native display %p\n",
                    nd);
        }
    }
    return p_eglGetDisplay(dpy);
}

EGLDisplay eglGetPlatformDisplay(EGLenum platform, void *native,
                                 const EGLint *attribs) {
    if (!p_eglGetPlatformDisplay) {
        /* Fall back to eglGetDisplay when the loader lacks the PLATFORM entry. */
        void *nd = pbx_anw_native_display();
        return eglGetDisplay(nd ? (EGLNativeDisplayType)nd : (EGLNativeDisplayType)0);
    }
    if ((!native || native == (void *)0) && pbx_anw_native_display())
        native = pbx_anw_native_display();
    return p_eglGetPlatformDisplay(platform, native, attribs);
}

EGLBoolean eglInitialize(EGLDisplay dpy, EGLint *major, EGLint *minor) {
    if (!p_eglInitialize) return 0;
    EGLBoolean r = p_eglInitialize(dpy, major, minor);
    fprintf(stderr, "[EGL] eglInitialize -> %u (%d.%d)\n", (unsigned)r,
            major ? *major : -1, minor ? *minor : -1);
    return r;
}

EGLBoolean eglTerminate(EGLDisplay dpy) {
    return p_eglTerminate ? p_eglTerminate(dpy) : 0;
}

EGLBoolean eglChooseConfig(EGLDisplay dpy, const EGLint *attribs,
                           EGLConfig *configs, EGLint config_size,
                           EGLint *num) {
    if (!p_eglChooseConfig) return 0;
    return p_eglChooseConfig(dpy, attribs, configs, config_size, num);
}

EGLContext eglCreateContext(EGLDisplay dpy, EGLConfig cfg, EGLContext share,
                            const EGLint *attribs) {
    if (!p_eglCreateContext) return EGL_NO_CONTEXT;
    EGLContext c = p_eglCreateContext(dpy, cfg, share, attribs);
    fprintf(stderr, "[EGL] eglCreateContext -> %p\n", c);
    return c;
}

EGLBoolean eglDestroyContext(EGLDisplay dpy, EGLContext ctx) {
    return p_eglDestroyContext ? p_eglDestroyContext(dpy, ctx) : 0;
}

EGLContext eglGetCurrentContext(void) {
    return p_eglGetCurrentContext ? p_eglGetCurrentContext() : EGL_NO_CONTEXT;
}

EGLSurface eglCreatePbufferSurface(EGLDisplay dpy, EGLConfig cfg,
                                   const EGLint *attribs) {
    if (!p_eglCreatePbufferSurface) return EGL_NO_SURFACE;
    return p_eglCreatePbufferSurface(dpy, cfg, attribs);
}

EGLSurface eglCreateWindowSurface(EGLDisplay dpy, EGLConfig cfg,
                                  EGLNativeWindowType win,
                                  const EGLint *attribs) {
    if (!p_eglCreateWindowSurface) return EGL_NO_SURFACE;
    EGLNativeWindowType real = win;
    if (win) {
        real = (EGLNativeWindowType)pbx_anw_egl_native(win);
        if (!real) {
            /* Not an ANativeWindow (already unwrapped by caller?). Use as-is. */
            real = win;
        }
        fprintf(stderr, "[EGL] eglCreateWindowSurface(anw=%p -> native=%p)\n",
                (void *)win, (void *)real);
    }
    EGLSurface s = p_eglCreateWindowSurface(dpy, cfg, real, attribs);
    fprintf(stderr, "[EGL] eglCreateWindowSurface -> %p\n", (void *)s);
    return s;
}

EGLBoolean eglDestroySurface(EGLDisplay dpy, EGLSurface surf) {
    return p_eglDestroySurface ? p_eglDestroySurface(dpy, surf) : 0;
}

EGLBoolean eglGetConfigAttrib(EGLDisplay dpy, EGLConfig cfg, EGLint attr,
                              EGLint *val) {
    if (!p_eglGetConfigAttrib) return 0;
    return p_eglGetConfigAttrib(dpy, cfg, attr, val);
}

EGLBoolean eglMakeCurrent(EGLDisplay dpy, EGLSurface draw, EGLSurface read,
                          EGLContext ctx) {
    if (!p_eglMakeCurrent) return 0;
    EGLBoolean r = p_eglMakeCurrent(dpy, draw, read, ctx);
    if (pbx_trace_egl())
        fprintf(stderr, "[EGL] eglMakeCurrent(dpy=%p draw=%p ctx=%p) -> %u\n",
                (void *)dpy, (void *)draw, (void *)ctx, (unsigned)r);
    return r;
}

EGLBoolean eglQuerySurface(EGLDisplay dpy, EGLSurface surf, EGLint attr,
                           EGLint *val) {
    if (!p_eglQuerySurface) return 0;
    EGLBoolean r = p_eglQuerySurface(dpy, surf, attr, val);
    /* EGL_WIDTH (0x3057) / EGL_HEIGHT (0x3056): log when the engine sees a new
     * surface size, so a resize can be told apart from "engine never asked". */
    if ((attr == 0x3057 || attr == 0x3056) && getenv("PBX_TRACE_ANW")) {
        static EGLint last_w, last_h;
        static long n;
        n++;
        EGLint v = val ? *val : -1;
        EGLint *last = (attr == 0x3057) ? &last_w : &last_h;
        if (n <= 8 || *last != v)
            fprintf(stderr, "[EGL] querySurface %s -> %d (call #%ld)\n",
                    attr == 0x3057 ? "W" : "H", v, n);
        *last = v;
    }
    return r;
}

/* Optional in-process frame capture: with PBX_DUMP_FRAME=/path/frame.ppm the
 * wrapper grabs the back buffer right before a swap. Dump swap counts come from
 * $PBX_DUMP_AT (comma separated numbers and/or "from-to" ranges; default
 * "120,500,1000"). $PBX_DUMP_CROP="x,y,w,h" (top-left origin) dumps just one
 * rectangle, which makes per-frame series cheap. Each dump logs a pixel hash so
 * a series can be diffed straight from the log. This exists because the window
 * lives on a Wayland compositor we cannot always screenshot. */

/* Total eglSwapBuffers calls; the loader reads this to time its synthetic
 * input events against rendered frames. */
unsigned long pbx_egl_swap_count;

#define PBX_DUMP_MAX 1024

static void maybe_dump_frame(EGLDisplay dpy, EGLSurface surf) {
    static const char *base;
    static int done;
    static void *(*get_proc)(const char *);
    static unsigned long when[PBX_DUMP_MAX];
    static int n_when;
    static int next;
    static int crop_x, crop_y, crop_w, crop_h;   /* 0,0,0,0 = full surface */
    if (done) return;
    if (!base) {
        base = getenv("PBX_DUMP_FRAME");
        if (!base || !*base) { done = 1; return; }
        const char *at = getenv("PBX_DUMP_AT");
        if (at && *at) {
            char buf[4096];
            snprintf(buf, sizeof buf, "%s", at);
            for (char *tok = strtok(buf, ","); tok && n_when < PBX_DUMP_MAX;
                 tok = strtok(NULL, ",")) {
                char *dash = strchr(tok, '-');
                if (dash) {
                    unsigned long a = strtoul(tok, NULL, 10);
                    unsigned long b = strtoul(dash + 1, NULL, 10);
                    for (unsigned long v = a; v <= b && n_when < PBX_DUMP_MAX; v++)
                        when[n_when++] = v;
                } else {
                    when[n_when++] = strtoul(tok, NULL, 10);
                }
            }
        }
        if (n_when == 0) {
            when[0] = 120; when[1] = 500; when[2] = 1000; n_when = 3;
        }
        const char *cr = getenv("PBX_DUMP_CROP");
        if (cr && *cr)
            sscanf(cr, "%d,%d,%d,%d", &crop_x, &crop_y, &crop_w, &crop_h);
    }
    if (next >= n_when) { done = 1; return; }
    unsigned long n = pbx_egl_swap_count;
    while (next < n_when && when[next] < n) next++;
    if (next >= n_when) { done = 1; return; }
    if (when[next] != n) return;
    unsigned long this = when[next];
    next++;
    if (next >= n_when) done = 1;

    static char path[4200];
    snprintf(path, sizeof path, "%s.%lu.ppm", base, this);

    if (!get_proc) get_proc = dlsym(RTLD_DEFAULT, "eglGetProcAddress");
    if (!get_proc) return;
    typedef void (*ReadPixelsFn)(int, int, int, int, unsigned, unsigned, void *);
    typedef void (*GetIntFn)(unsigned, int *);
    typedef unsigned (*GetErrFn)(void);
    typedef const unsigned char *(*GetStrFn)(unsigned);
    typedef void (*VoidFn)(void);
    ReadPixelsFn read_pixels = (ReadPixelsFn)p_eglGetProcAddress("glReadPixels");
    GetIntFn get_int = (GetIntFn)p_eglGetProcAddress("glGetIntegerv");
    GetErrFn get_err = (GetErrFn)p_eglGetProcAddress("glGetError");
    GetStrFn get_str = (GetStrFn)p_eglGetProcAddress("glGetString");
    VoidFn finish = (VoidFn)p_eglGetProcAddress("glFinish");
    if (!read_pixels) { fprintf(stderr, "[EGL] dump: no glReadPixels\n"); return; }
    if (get_str) {
        const unsigned char *v = get_str(0x1F02 /*GL_VERSION*/);
        const unsigned char *r = get_str(0x1F01 /*GL_RENDERER*/);
        fprintf(stderr, "[EGL] dump gl: version=%s renderer=%s\n",
                v ? (const char *)v : "?", r ? (const char *)r : "?");
    }
    int fbo = -1;
    if (get_int) {
        int samples = -1, rbuf = -1;
        get_int(0x80A9 /*GL_SAMPLES*/, &samples);
        get_int(0x8CA6 /*GL_FRAMEBUFFER_BINDING*/, &fbo);
        get_int(0x0C02 /*GL_READ_BUFFER*/, &rbuf);
        if (n_when <= 4)
            fprintf(stderr, "[EGL] dump state: samples=%d fbo=%d read_buffer=0x%x err=0x%x\n",
                    samples, fbo, rbuf, get_err ? get_err() : 0);
    }

    EGLint W = 0, H = 0;
    if (p_eglQuerySurface) {
        p_eglQuerySurface(dpy, surf, 0x3057 /*EGL_WIDTH*/, &W);
        p_eglQuerySurface(dpy, surf, 0x3056 /*EGL_HEIGHT*/, &H);
    }
    if (W <= 0 || H <= 0) { fprintf(stderr, "[EGL] dump: bad size %dx%d\n", W, H); return; }

    int x = 0, y = 0, w = W, h = H;
    if (crop_w > 0 && crop_h > 0) {
        x = crop_x; y = crop_y; w = crop_w; h = crop_h;
        if (x < 0 || y < 0 || x + w > W || y + h > H) {
            fprintf(stderr, "[EGL] dump: crop %d,%d %dx%d outside %dx%d\n", x, y, w, h, W, H);
            return;
        }
    }

    /* Flip to top-down and drop alpha. The engine's rendering thread owns the
     * context here, so this is a valid place to read; glFinish() first in case
     * the draw calls are still queued. GLES3 only guarantees
     * GL_RGBA/GL_UNSIGNED_BYTE for glReadPixels (GL_RGB returns
     * GL_INVALID_OPERATION), so read RGBA. */
    if (finish) finish();
    int stride = w * 4;
    unsigned char *px = malloc((size_t)stride * h);
    if (!px) return;
    read_pixels(x, H - (y + h), w, h, 0x1908 /*GL_RGBA*/, 0x1401 /*GL_UNSIGNED_BYTE*/, px);
    if (get_err) {
        unsigned e = get_err();
        if (e) fprintf(stderr, "[EGL] dump: glReadPixels err=0x%x (fbo=%d)\n", e, fbo);
    }

    FILE *f = fopen(path, "wb");
    if (!f) { free(px); return; }
    fprintf(f, "P6\n%d %d\n255\n", w, h);
    unsigned char *row = malloc((size_t)w * 3);
    unsigned hash = 2166136261u;
    size_t nonzero = 0;
    if (!row) { fclose(f); free(px); return; }
    for (int yy = h - 1; yy >= 0; yy--) {
        const unsigned char *src = px + (size_t)yy * stride;
        for (int xx = 0; xx < w; xx++) {
            unsigned char r = src[xx * 4], g = src[xx * 4 + 1], b = src[xx * 4 + 2];
            row[xx * 3 + 0] = r;
            row[xx * 3 + 1] = g;
            row[xx * 3 + 2] = b;
            if (r || g || b) nonzero++;
            hash = (hash ^ r) * 16777619u;
            hash = (hash ^ g) * 16777619u;
            hash = (hash ^ b) * 16777619u;
        }
        fwrite(row, 1, (size_t)w * 3, f);
    }
    free(row);
    fclose(f);
    free(px);
    fprintf(stderr, "[EGL] dumped swap %lu %dx%d at %d,%d -> %s (nz=%zu hash=%08x)\n",
            this, w, h, x, y, path, nonzero, hash);
}

/* --- optional GL call tracing (PBX_TRACE_GL=1) --------------------------
 * The engine fetches GL entry points through eglGetProcAddress, so we can wrap
 * them and count real draw/clear traffic. Distinguishes "engine draws into the
 * back buffer and our readback is wrong" from "engine never draws". */
static int g_trace_gl;
static long g_n_clear, g_n_clearcolor, g_n_draw, g_n_viewport;
static void (*rp_glClear)(unsigned);
static void (*rp_glClearColor)(float, float, float, float);
static void (*rp_glDrawElements)(unsigned, int, unsigned, const void *);
static void (*rp_glDrawArrays)(unsigned, int, int);
static void (*rp_glViewport)(int, int, int, int);

static void my_glClear(unsigned m) {
    g_n_clear++;
    if (rp_glClear) rp_glClear(m);
}
static void my_glClearColor(float r, float g, float b, float a) {
    if (g_n_clearcolor++ < 4)
        fprintf(stderr, "[GL] glClearColor(%g,%g,%g,%g)\n", r, g, b, a);
    if (rp_glClearColor) rp_glClearColor(r, g, b, a);
}
static void my_glDrawElements(unsigned mode, int count, unsigned type,
                              const void *idx) {
    if (g_n_draw++ < 4)
        fprintf(stderr, "[GL] glDrawElements(mode=0x%x count=%d)\n", mode, count);
    if (rp_glDrawElements) rp_glDrawElements(mode, count, type, idx);
}
static void my_glDrawArrays(unsigned mode, int first, int count) {
    if (g_n_draw++ < 4)
        fprintf(stderr, "[GL] glDrawArrays(mode=0x%x first=%d count=%d)\n", mode,
                first, count);
    if (rp_glDrawArrays) rp_glDrawArrays(mode, first, count);
}
static void my_glViewport(int x, int y, int w, int h) {
    static int lw, lh;
    if (g_n_viewport++ < 4 || w != lw || h != lh) {
        fprintf(stderr, "[GL] glViewport(%d,%d,%d,%d)\n", x, y, w, h);
        lw = w;
        lh = h;
    }
    if (rp_glViewport) rp_glViewport(x, y, w, h);
}

static void trace_gl_summary(void) {
    static unsigned long last;
    if (!g_trace_gl) return;
    if (g_n_clear == last) return;
    last = g_n_clear;
    fprintf(stderr, "[GL] totals: clears=%ld clearset=%ld draws=%ld viewports=%ld\n",
            g_n_clear, g_n_clearcolor, g_n_draw, g_n_viewport);
}

/* Returns a wrapped pointer for the traced names, else NULL. */
static void *trace_gl_lookup(const char *name, void *real) {
    if (!getenv("PBX_TRACE_GL")) return NULL;
    g_trace_gl = 1;
    if (!strcmp(name, "glClear")) { rp_glClear = real; return (void *)my_glClear; }
    if (!strcmp(name, "glClearColor")) { rp_glClearColor = real; return (void *)my_glClearColor; }
    if (!strcmp(name, "glDrawElements")) { rp_glDrawElements = real; return (void *)my_glDrawElements; }
    if (!strcmp(name, "glDrawArrays")) { rp_glDrawArrays = real; return (void *)my_glDrawArrays; }
    if (!strcmp(name, "glViewport")) { rp_glViewport = real; return (void *)my_glViewport; }
    return NULL;
}

EGLBoolean eglSwapBuffers(EGLDisplay dpy, EGLSurface surf) {
    unsigned long n = ++pbx_egl_swap_count;
    maybe_dump_frame(dpy, surf);
    trace_gl_summary();
    EGLBoolean r = p_eglSwapBuffers ? p_eglSwapBuffers(dpy, surf) : 0;
    /* Render-health line: first swap, then one per ~10s (60 fps assumption is
     * ~23s here; keep the line rare). Full per-swap logging: PBX_TRACE_EGL=1. */
    if (n == 1 || (n % 600) == 0 || pbx_trace_egl())
        fprintf(stderr, "[EGL] eglSwapBuffers #%lu -> %u\n", n, (unsigned)r);
    return r;
}

EGLBoolean eglSwapInterval(EGLDisplay dpy, EGLint interval) {
    if (pbx_trace_egl()) fprintf(stderr, "[EGL] eglSwapInterval(%d)\n", interval);
    return p_eglSwapInterval ? p_eglSwapInterval(dpy, interval) : 0;
}

EGLint eglGetError(void) { return p_eglGetError ? p_eglGetError() : 0x3001; }

void *eglGetProcAddress(const char *name) {
    if (!p_eglGetProcAddress) return NULL;
    void *r = p_eglGetProcAddress(name);
    if (name) {
        void *wrapped = trace_gl_lookup(name, r);
        if (wrapped) return wrapped;
    }
    static int seen;
    if (name && pbx_trace_egl() && seen < 40 &&
        (strstr(name, "Swap") || strstr(name, "swap") || strncmp(name, "egl", 3) == 0)) {
        seen++;
        fprintf(stderr, "[EGL] eglGetProcAddress(%s) -> %p\n", name, r);
    }
    return r;
}
