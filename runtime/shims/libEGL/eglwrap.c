/* libEGL wrapper: passthrough to system Mesa (libEGL.so.1) with one critical
 * adaptation — Android passes an ANativeWindow* to eglCreateWindowSurface,
 * while Mesa wants wl_egl_window* (Wayland) or X11 Window (Xwayland).
 * Uses dlsym indirection (never UND-resolves egl* itself: the wrapper and
 * Mesa both export the same symbol names). */
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "anw_contract.h"
#include "overlay_contract.h"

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
    const char *profile = getenv("PBX_PROFILE_EGL");
    if (profile && *profile && strcmp(profile, "0") && p_eglGetConfigAttrib) {
        EGLint depth = -1, stencil = -1, samples = -1;
        p_eglGetConfigAttrib(dpy, cfg, 0x3025 /* EGL_DEPTH_SIZE */, &depth);
        p_eglGetConfigAttrib(dpy, cfg, 0x3026 /* EGL_STENCIL_SIZE */, &stencil);
        p_eglGetConfigAttrib(dpy, cfg, 0x3031 /* EGL_SAMPLES */, &samples);
        fprintf(stderr, "[profile] window EGL config: depth=%d stencil=%d samples=%d (not offscreen FBOs)\n",
                depth, stencil, samples);
    }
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

/* Optional in-process frame capture. Two ways to get a picture of what the
 * engine actually rendered:
 *
 *   PBX_DUMP_AT=<swap list>   dump at those eglSwapBuffers counts (a series)
 *   pbx_egl_request_shot()    dump the next swapped frame (`./pbx shot`)
 *
 * PBX_DUMP_FRAME is the path prefix (`./pbx run` sets it by default). An
 * on-demand capture goes to "<base>.shot<N>.ppm" and is mirrored to
 * "<base>.latest.ppm" so a helper can pick it up without guessing the number.
 * $PBX_DUMP_CROP="x,y,w,h" (top-left origin) limits either kind to a rectangle.
 * Each dump logs a pixel hash, so a series can be diffed from the log alone.
 *
 * Swap counts alone are not enough: the engine only swaps when something
 * changes, so the signed-in Home page can sit at swap 5 for minutes. The loader
 * polls for "<base>.request" (`./pbx shot` creates it), calls
 * pbx_egl_request_shot() and nudges the pointer, which makes the shell repaint
 * and lands the shot on the next frame. A control file is used instead of a
 * signal: the engine's crash reporter resets signal dispositions, so SIGUSR1
 * killed the process instead of reaching us. */

/* Total eglSwapBuffers calls; the loader reads this to time its synthetic
 * input events against rendered frames. */
unsigned long pbx_egl_swap_count;

#define PBX_DUMP_MAX 1024

static volatile int g_shot_req;
static unsigned g_shot_no;

/* The loader calls this when it sees "<PBX_DUMP_FRAME>.request", then polls
 * pbx_egl_shot_pending() while nudging the pointer. */
void pbx_egl_request_shot(void) { g_shot_req = 1; }

/* True while a requested capture has not been served yet. */
int pbx_egl_shot_pending(void) { return g_shot_req != 0; }

static void dump_surface(EGLDisplay dpy, EGLSurface surf, const char *path,
                         int crop_x, int crop_y, int crop_w, int crop_h,
                         unsigned long label, int shot, int verbose) {
    static void *(*get_proc)(const char *);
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
        if (verbose)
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
    fprintf(stderr, "[EGL] %s%lu %dx%d at %d,%d -> %s (nz=%zu hash=%08x)\n",
            shot ? "shot " : "dumped swap ", label, w, h, x, y, path, nonzero, hash);
}

/* The per-swap hook: serve a signalled request, then the PBX_DUMP_AT series. */
static void maybe_dump_frame(EGLDisplay dpy, EGLSurface surf) {
    static const char *base;
    static int inited, done;
    static unsigned long when[PBX_DUMP_MAX];
    static int n_when, next;
    static int crop_x, crop_y, crop_w, crop_h;   /* 0,0,0,0 = full surface */

    if (!inited) {
        inited = 1;
        base = getenv("PBX_DUMP_FRAME");
        if (!base || !*base) done = 1;
        const char *at = getenv("PBX_DUMP_AT");
        if (at) {
            /* Set but empty: no automatic dumps (the loader does exactly this
             * so `./pbx shot` is the only thing that writes frames). */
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
        } else {
            when[0] = 120; when[1] = 500; when[2] = 1000; n_when = 3;
        }
        const char *cr = getenv("PBX_DUMP_CROP");
        if (cr && *cr)
            sscanf(cr, "%d,%d,%d,%d", &crop_x, &crop_y, &crop_w, &crop_h);
    }

    if (g_shot_req) {
        g_shot_req = 0;
        if (base && *base) {
            char path[4200];
            unsigned n = ++g_shot_no;
            snprintf(path, sizeof path, "%s.shot%u.ppm", base, n);
            dump_surface(dpy, surf, path, crop_x, crop_y, crop_w, crop_h, n, 1, 1);
            /* Same frame under a stable name: `./pbx shot` watches this. */
            snprintf(path, sizeof path, "%s.latest.ppm", base);
            dump_surface(dpy, surf, path, crop_x, crop_y, crop_w, crop_h, n, 1, 0);
        }
    }

    if (done || n_when == 0) return;
    unsigned long n = pbx_egl_swap_count;
    while (next < n_when && when[next] < n) next++;
    if (next >= n_when) { done = 1; return; }
    if (when[next] != n) return;
    unsigned long this = when[next];
    next++;
    if (next >= n_when) done = 1;

    char path[4200];
    snprintf(path, sizeof path, "%s.%lu.ppm", base, this);
    dump_surface(dpy, surf, path, crop_x, crop_y, crop_w, crop_h, this, 0,
                 n_when <= 4);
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

/* ---- text overlay ---------------------------------------------------------
 * The loader plays the platform, so it owns the text of a focused TextBox (the
 * engine draws none while such a box has focus -- see overlay_contract.h). It
 * publishes a coverage tile; we composite it into the engine's back buffer here,
 * after the engine's frame is complete and before the swap, so the text sits on
 * the field with no extra surface, on Wayland and X11 alike. */
typedef struct {
    int ready, failed;
    unsigned prog, tex, vao;
    int u_tex, u_color;
    unsigned long serial;
    int tex_w, tex_h;
    void (*use_program)(unsigned);
    int (*get_uniform_location)(unsigned, const char *);
    void (*uniform_1i)(int, int);
    void (*uniform_4f)(int, float, float, float, float);
    unsigned (*create_shader)(unsigned);
    void (*shader_source)(unsigned, int, const char *const *, const int *);
    void (*compile_shader)(unsigned);
    unsigned (*create_program)(void);
    void (*attach_shader)(unsigned, unsigned);
    void (*link_program)(unsigned);
    void (*gen_textures)(int, unsigned *);
    void (*bind_texture)(unsigned, unsigned);
    void (*active_texture)(unsigned);
    void (*tex_image_2d)(unsigned, int, int, int, int, int, unsigned, unsigned, const void *);
    void (*tex_parameter_i)(unsigned, unsigned, int);
    void (*pixel_store_i)(unsigned, int);
    void (*enable)(unsigned);
    void (*disable)(unsigned);
    void (*blend_func)(unsigned, unsigned);
    void (*viewport)(int, int, int, int);
    int (*get_attrib_location)(unsigned, const char *);
    void (*enable_vertex_attrib_array)(unsigned);
    void (*vertex_attrib_pointer)(unsigned, int, unsigned, unsigned char, int, const void *);
    void (*draw_arrays)(unsigned, int, int);
    unsigned (*get_error)(void);
    void (*gen_vertex_arrays)(int, unsigned *);
    void (*bind_vertex_array)(unsigned);
    void (*gen_buffers)(int, unsigned *);
    void (*bind_buffer)(unsigned, unsigned);
    void (*buffer_data)(unsigned, long, const void *, unsigned);
    unsigned vbo;
    void (*color_mask)(unsigned char, unsigned char, unsigned char, unsigned char);
    void (*read_pixels)(int, int, int, int, unsigned, unsigned, void *);
    void (*get_integer_v)(unsigned, int *);
    void (*get_shader_iv)(unsigned, unsigned, int *);
    void (*get_program_iv)(unsigned, unsigned, int *);
    void (*get_shader_log)(unsigned, int, int *, char *);
    void (*get_program_log)(unsigned, int, int *, char *);
    int error_slot;
} OvGl;

static OvGl g_ov;

#define OV_LOAD(field, glname) (*(void **)(&g_ov.field) = p_eglGetProcAddress(glname))

static int ov_init(void) {
    if (g_ov.ready) return 1;
    if (g_ov.failed) return 0;
    if (!p_eglGetProcAddress) { g_ov.failed = 1; return 0; }
    OV_LOAD(use_program, "glUseProgram");
    OV_LOAD(get_uniform_location, "glGetUniformLocation");
    OV_LOAD(uniform_1i, "glUniform1i");
    OV_LOAD(uniform_4f, "glUniform4f");
    OV_LOAD(create_shader, "glCreateShader");
    OV_LOAD(shader_source, "glShaderSource");
    OV_LOAD(compile_shader, "glCompileShader");
    OV_LOAD(create_program, "glCreateProgram");
    OV_LOAD(attach_shader, "glAttachShader");
    OV_LOAD(link_program, "glLinkProgram");
    OV_LOAD(gen_textures, "glGenTextures");
    OV_LOAD(bind_texture, "glBindTexture");
    OV_LOAD(active_texture, "glActiveTexture");
    OV_LOAD(tex_image_2d, "glTexImage2D");
    OV_LOAD(tex_parameter_i, "glTexParameteri");
    OV_LOAD(pixel_store_i, "glPixelStorei");
    OV_LOAD(enable, "glEnable");
    OV_LOAD(disable, "glDisable");
    OV_LOAD(blend_func, "glBlendFunc");
    OV_LOAD(viewport, "glViewport");
    OV_LOAD(get_attrib_location, "glGetAttribLocation");
    OV_LOAD(enable_vertex_attrib_array, "glEnableVertexAttribArray");
    OV_LOAD(vertex_attrib_pointer, "glVertexAttribPointer");
    OV_LOAD(draw_arrays, "glDrawArrays");
    OV_LOAD(get_error, "glGetError");
    OV_LOAD(gen_vertex_arrays, "glGenVertexArrays");
    OV_LOAD(bind_vertex_array, "glBindVertexArray");
    OV_LOAD(gen_buffers, "glGenBuffers");
    OV_LOAD(bind_buffer, "glBindBuffer");
    OV_LOAD(buffer_data, "glBufferData");
    OV_LOAD(color_mask, "glColorMask");
    OV_LOAD(read_pixels, "glReadPixels");
    OV_LOAD(get_integer_v, "glGetIntegerv");
    OV_LOAD(get_shader_iv, "glGetShaderiv");
    OV_LOAD(get_program_iv, "glGetProgramiv");
    OV_LOAD(get_shader_log, "glGetShaderInfoLog");
    OV_LOAD(get_program_log, "glGetProgramInfoLog");
    if (!g_ov.create_shader || !g_ov.create_program || !g_ov.draw_arrays ||
        !g_ov.tex_image_2d || !g_ov.use_program) {
        if (getenv("PBX_TRACE_OVERLAY"))
            fprintf(stderr, "[overlay] missing GL: shader=%p program=%p draw=%p "
                    "teximage=%p useprog=%p viewport=%p\n",
                    (void *)g_ov.create_shader, (void *)g_ov.create_program,
                    (void *)g_ov.draw_arrays, (void *)g_ov.tex_image_2d,
                    (void *)g_ov.use_program, (void *)g_ov.viewport);
        g_ov.failed = 1;
        return 0;
    }

    static const char *vs =
        "attribute vec2 a_pos;\n"
        "attribute vec2 a_uv;\n"
        "varying vec2 v_uv;\n"
        "void main() { v_uv = a_uv; gl_Position = vec4(a_pos, 0.0, 1.0); }\n";
    static const char *fs =
        "precision mediump float;\n"
        "varying vec2 v_uv;\n"
        "uniform sampler2D u_tex;\n"
        "uniform vec4 u_color;\n"
        "void main() {\n"
        "  float a = texture2D(u_tex, v_uv).a;\n"
        "  gl_FragColor = vec4(u_color.rgb, u_color.a * a);\n"
        "}\n";
    unsigned v = g_ov.create_shader(0x8B31 /*GL_VERTEX_SHADER*/);
    unsigned f = g_ov.create_shader(0x8B30 /*GL_FRAGMENT_SHADER*/);
    g_ov.shader_source(v, 1, &vs, NULL);
    g_ov.shader_source(f, 1, &fs, NULL);
    g_ov.compile_shader(v);
    g_ov.compile_shader(f);
    if (getenv("PBX_TRACE_OVERLAY")) {
        char log[512] = {0};
        int ok = 0, len = 0, okf = 0;
        if (g_ov.get_shader_iv) {
            g_ov.get_shader_iv(v, 0x8B81 /*COMPILE_STATUS*/, &ok);
            g_ov.get_shader_iv(f, 0x8B81, &okf);
            if (g_ov.get_shader_log) {
                g_ov.get_shader_log(v, sizeof log - 1, &len, log);
                if (len && log[0]) fprintf(stderr, "[overlay] vs log: %s\n", log);
                log[0] = 0; len = 0;
                g_ov.get_shader_log(f, sizeof log - 1, &len, log);
                if (len && log[0]) fprintf(stderr, "[overlay] fs log: %s\n", log);
            }
        }
        fprintf(stderr, "[overlay] compile vs=%d fs=%d\n", ok, okf);
    }
    g_ov.prog = g_ov.create_program();
    g_ov.attach_shader(g_ov.prog, v);
    g_ov.attach_shader(g_ov.prog, f);
    g_ov.link_program(g_ov.prog);
    if (getenv("PBX_TRACE_OVERLAY") && g_ov.get_program_iv) {
        int ok = 0;
        g_ov.get_program_iv(g_ov.prog, 0x8B82 /*LINK_STATUS*/, &ok);
        fprintf(stderr, "[overlay] link=%d\n", ok);
    }
    g_ov.u_tex = g_ov.get_uniform_location(g_ov.prog, "u_tex");
    g_ov.u_color = g_ov.get_uniform_location(g_ov.prog, "u_color");
    g_ov.gen_textures(1, &g_ov.tex);
    if (g_ov.gen_buffers) g_ov.gen_buffers(1, &g_ov.vbo);
    if (g_ov.gen_vertex_arrays && g_ov.bind_vertex_array)
        g_ov.gen_vertex_arrays(1, &g_ov.vao);
    g_ov.ready = 1;
    return 1;
}

static void draw_overlay(EGLDisplay dpy, EGLSurface surf) {
    static int (*ov_begin)(PbxOverlayBox *);
    static void (*ov_end)(void);
    static int looked, dbg;
    if (!looked) {
        looked = 1;
        dbg = getenv("PBX_TRACE_OVERLAY") != NULL;
        *(void **)(&ov_begin) = dlsym(RTLD_DEFAULT, "pbx_overlay_begin");
        *(void **)(&ov_end) = dlsym(RTLD_DEFAULT, "pbx_overlay_end");
        if (dbg)
            fprintf(stderr, "[overlay] symbols begin=%p end=%p\n",
                    (void *)ov_begin, (void *)ov_end);
    }
    if (!ov_begin || !ov_end) return;
    PbxOverlayBox box;
    if (!ov_begin(&box)) { if (dbg) fprintf(stderr, "[overlay] inactive\n"); return; }
    if (dbg)
        fprintf(stderr, "[overlay] box %d,%d %dx%d tile %dx%d color=0x%06x serial=%lu\n",
                box.x, box.y, box.w, box.h, box.tile_w, box.tile_h, box.color,
                box.serial);
    if (!ov_init()) {
        if (dbg) fprintf(stderr, "[overlay] ov_init failed\n");
        ov_end();
        return;
    }

    EGLint W = 0, H = 0;
    if (!p_eglQuerySurface ||
        !p_eglQuerySurface(dpy, surf, 0x3057 /*EGL_WIDTH*/, &W) ||
        !p_eglQuerySurface(dpy, surf, 0x3056 /*EGL_HEIGHT*/, &H) || W <= 0 || H <= 0) {
        ov_end();
        return;
    }

    if (g_ov.serial != box.serial) {
        g_ov.active_texture(0x84C0 /*GL_TEXTURE0*/);
        g_ov.bind_texture(0x0DE1 /*GL_TEXTURE_2D*/, g_ov.tex);
        g_ov.pixel_store_i(0x0CF5 /*GL_UNPACK_ALIGNMENT*/, 1);
        g_ov.tex_image_2d(0x0DE1, 0, 0x1908 /*GL_RGBA*/, box.tile_w, box.tile_h, 0,
                          0x1908, 0x1401 /*GL_UNSIGNED_BYTE*/, box.rgba);
        g_ov.tex_parameter_i(0x0DE1, 0x2801 /*MIN_FILTER*/, 0x2601 /*LINEAR*/);
        g_ov.tex_parameter_i(0x0DE1, 0x2800 /*MAG_FILTER*/, 0x2601);
        g_ov.tex_parameter_i(0x0DE1, 0x2802 /*WRAP_S*/, 0x812F /*CLAMP_TO_EDGE*/);
        g_ov.tex_parameter_i(0x0DE1, 0x2803 /*WRAP_T*/, 0x812F);
        g_ov.serial = box.serial;
        g_ov.tex_w = box.tile_w;
        g_ov.tex_h = box.tile_h;
    }

    float x0 = 2.f * (float)box.x / (float)W - 1.f;
    float y0 = 1.f - 2.f * (float)box.y / (float)H;
    float x1 = 2.f * (float)(box.x + box.w) / (float)W - 1.f;
    float y1 = 1.f - 2.f * (float)(box.y + box.h) / (float)H;
    float verts[] = {
        x0, y0, 0.f, 0.f,  x1, y0, 1.f, 0.f,  x0, y1, 0.f, 1.f,
        x1, y0, 1.f, 0.f,  x1, y1, 1.f, 1.f,  x0, y1, 0.f, 1.f,
    };

    g_ov.disable(0x0B71 /*GL_DEPTH_TEST*/);
    g_ov.disable(0x0C11 /*GL_SCISSOR_TEST*/);
    g_ov.disable(0x0B44 /*GL_CULL_FACE*/);
    g_ov.disable(0x0B90 /*GL_STENCIL_TEST*/);
    g_ov.disable(0x8C89 /*GL_RASTERIZER_DISCARD*/);
    if (g_ov.color_mask) g_ov.color_mask(1, 1, 1, 1);
    g_ov.enable(0x0BE2 /*GL_BLEND*/);
    g_ov.blend_func(0x0302 /*GL_SRC_ALPHA*/, 0x0303 /*GL_ONE_MINUS_SRC_ALPHA*/);
    g_ov.viewport(0, 0, W, H);
    g_ov.use_program(g_ov.prog);
    if (g_ov.vao && g_ov.bind_vertex_array) g_ov.bind_vertex_array(g_ov.vao);
    g_ov.active_texture(0x84C0);
    g_ov.bind_texture(0x0DE1, g_ov.tex);
    if (g_ov.u_tex >= 0) g_ov.uniform_1i(g_ov.u_tex, 0);
    if (g_ov.uniform_4f) {
        float r = ((box.color >> 16) & 0xff) / 255.f;
        float g = ((box.color >> 8) & 0xff) / 255.f;
        float b = (box.color & 0xff) / 255.f;
        g_ov.uniform_4f(g_ov.u_color, r, g, b, 1.f);
    }
    int a_pos = g_ov.get_attrib_location(g_ov.prog, "a_pos");
    int a_uv = g_ov.get_attrib_location(g_ov.prog, "a_uv");
    /* A VBO keeps this valid on GLES 3 core, where client-side vertex arrays
     * are not guaranteed (the engine runs on a 3.2 context here). */
    if (g_ov.vbo && g_ov.bind_buffer && g_ov.buffer_data) {
        g_ov.bind_buffer(0x8892 /*GL_ARRAY_BUFFER*/, g_ov.vbo);
        g_ov.buffer_data(0x8892, (long)sizeof verts, verts, 0x88E8 /*DYNAMIC_DRAW*/);
    }
    if (dbg && g_ov.error_slot < 3)
        fprintf(stderr, "[overlay] locations pos=%d uv=%d tex=%d color=%d "
                "err=0x%x\n", a_pos, a_uv, g_ov.u_tex, g_ov.u_color,
                g_ov.get_error ? (int)g_ov.get_error() : 0);
    if (a_pos >= 0) {
        g_ov.enable_vertex_attrib_array(a_pos);
        g_ov.vertex_attrib_pointer(a_pos, 2, 0x1406 /*GL_FLOAT*/, 0, 16, NULL);
    }
    if (a_uv >= 0) {
        g_ov.enable_vertex_attrib_array(a_uv);
        g_ov.vertex_attrib_pointer(a_uv, 2, 0x1406, 0, 16, (const void *)(2 * sizeof(float)));
    }
    g_ov.draw_arrays(0x0004 /*GL_TRIANGLES*/, 0, 6);
    if (dbg && g_ov.error_slot < 3)
        fprintf(stderr, "[overlay] post-draw err=0x%x\n",
                g_ov.get_error ? (int)g_ov.get_error() : 0);
    if (dbg) {
        int err = g_ov.get_error ? (int)g_ov.get_error() : 0;
        if (g_ov.error_slot < 3 && g_ov.read_pixels) {
            unsigned char px[4] = {0, 0, 0, 0};
            int fbo = -1, vp[4] = {0};
            if (g_ov.get_integer_v) {
                g_ov.get_integer_v(0x8CA6, &fbo);
                g_ov.get_integer_v(0x0BA2, vp);
            }
            float fx = (float)(box.x + box.w / 2);
            float fy = (float)H - (float)(box.y + box.h / 2);
            g_ov.read_pixels((int)fx, (int)fy, 1, 1, 0x1908 /*RGBA*/,
                             0x1401 /*UBYTE*/, px);
            fprintf(stderr, "[overlay] probe at %d,%d fbo=%d vp=%d,%d,%d,%d -> "
                    "%02x%02x%02x%02x\n", (int)fx, (int)fy, fbo, vp[0], vp[1],
                    vp[2], vp[3], px[0], px[1], px[2], px[3]);
        }
        if (g_ov.error_slot < 3) {
            g_ov.error_slot++;
            fprintf(stderr, "[overlay] drew at %dx%d err=0x%x vao=%u tex=%u\n",
                    W, H, err, g_ov.vao, g_ov.tex);
        }
    }
    ov_end();
}

static double profile_now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec * 1000.0 + (double)t.tv_nsec / 1000000.0;
}

EGLBoolean eglSwapBuffers(EGLDisplay dpy, EGLSurface surf) {
    static int profile = -1;
    static double prev, gap_sum, gap_max, swap_sum, swap_max;
    static unsigned count, slow_33, slow_50;
    if (profile < 0) {
        const char *v = getenv("PBX_PROFILE_EGL");
        profile = v && *v && strcmp(v, "0");
    }
    double start = profile ? profile_now_ms() : 0;
    unsigned long n = ++pbx_egl_swap_count;
    draw_overlay(dpy, surf);
    maybe_dump_frame(dpy, surf);
    trace_gl_summary();
    EGLBoolean r = p_eglSwapBuffers ? p_eglSwapBuffers(dpy, surf) : 0;
    if (profile) {
        double end = profile_now_ms(), wait = end - start;
        if (prev > 0) {
            double gap = start - prev;
            gap_sum += gap;
            if (gap > gap_max) gap_max = gap;
            slow_33 += gap > 33.333;
            slow_50 += gap > 50.0;
            swap_sum += wait;
            if (wait > swap_max) swap_max = wait;
            if (++count == 120) {
                fprintf(stderr, "[profile] 120 swaps: interval avg=%.2f max=%.2f ms >33ms=%u >50ms=%u; swap-call avg=%.2f max=%.2f ms\n",
                        gap_sum / count, gap_max, slow_33, slow_50,
                        swap_sum / count, swap_max);
                count = slow_33 = slow_50 = 0;
                gap_sum = gap_max = swap_sum = swap_max = 0;
            }
        }
        prev = start;
    }
    /* Render-health line: first swap, then one per ~10s (60 fps assumption is
     * ~23s here; keep the line rare). Full per-swap logging: PBX_TRACE_EGL=1. */
    if (n == 1 || (n % 600) == 0 || pbx_trace_egl())
        fprintf(stderr, "[EGL] eglSwapBuffers #%lu -> %u\n", n, (unsigned)r);
    return r;
}

EGLBoolean eglSwapInterval(EGLDisplay dpy, EGLint interval) {
    const char *profile = getenv("PBX_PROFILE_EGL");
    if (pbx_trace_egl() || (profile && *profile && strcmp(profile, "0")))
        fprintf(stderr, "[EGL] eglSwapInterval(%d)\n", interval);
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
