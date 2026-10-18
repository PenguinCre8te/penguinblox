/* P4 input: window events -> engine JNI entry points.
 *
 * The real client forwards android.view.MotionEvent / KeyEvent data from Java
 * (Lmk/e;.onTouch -> NativeInputInterface.nativePassInput). We skip the Java
 * layer and drive the same exported natives directly.
 *
 * nativePassInput's argument order was recovered by decompiling the Java caller
 * (classes2.dex, Lmk/e;->onTouch):
 *
 *   invoke-static/range {v8..v13}, nativePassInput(I F F I I I)V
 *     v8  = SparseArray.keyAt(i)   -> touch pointer id
 *     v9  = Lmk/e$h;->b()F         -> x  (already divided by q(), the density)
 *     v10 = Lmk/e$h;->c()F         -> y  (already divided by q())
 *     v11 = Lmk/e$h;->a()I         -> input state, NOT the MotionEvent action
 *     v12 = view.getWidth()  / q() -> scaled view width
 *     v13 = view.getHeight() / q() -> scaled view height
 *
 * so the Java signature reads (I pointerId, F x, F y, I state, I viewW,
 * I viewH) - *not* (action, x, y, pointerId) as the raw native disassembly
 * alone suggested. Two further facts recovered from the same method:
 * the state is the engine's own enum (0 Begin / 1 Change / 2 End, with the
 * handler dropping pointers whose state is 2), and the units are logical, i.e.
 * physical pixels divided by the reported display density. Feeding raw
 * MotionEvent codes or raw pixels makes presses latch or miss entirely; see
 * g.act[]/g.scale in pbx_input_attach(). The other natives keep their obvious
 * orders:
 *
 *   nativePassMouseMove  (F x, F y, F dx, F dy)V
 *   nativePassMouseButton(F x, F y, Z down, I button)V
 *   nativePassMouseWheel (F x, F y, F delta)V
 *   nativePassKeyEvent   (Z down, I keyCode, I meta, Z repeat)V
 *
 * $PBX_INPUT_MODE=touch|mouse|both (default touch) picks the translation;
 * $PBX_INPUT_KEYS=1 enables keyboard events; $PBX_ACTION_MAP overrides the
 * state mapping; $PBX_INPUT_SCALE overrides the density scale; $PBX_TRACE_INPUT
 * logs. */
#define _GNU_SOURCE
#include "input.h"

#include "fake_jvm.h"
#include "window.h"

#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

typedef void (*fn_pass_input)(JNIEnv *, jclass, jint, jfloat, jfloat, jint, jint, jint);
typedef void (*fn_mouse_move)(JNIEnv *, jclass, jfloat, jfloat, jfloat, jfloat);
typedef void (*fn_mouse_button)(JNIEnv *, jclass, jfloat, jfloat, jint, jint);
typedef void (*fn_mouse_wheel)(JNIEnv *, jclass, jfloat, jfloat, jfloat);
typedef void (*fn_pass_key)(JNIEnv *, jclass, jint, jint, jint, jint);

static struct {
    jclass input_cls, gl_cls;
    fn_pass_input pass_input;
    fn_mouse_move mouse_move;
    fn_mouse_button mouse_button;
    fn_mouse_wheel mouse_wheel;
    fn_pass_key pass_key;
    int mode;       /* 0 = touch, 1 = mouse, 2 = both */
    int keys_on;
    int trace;
    int active;     /* any engine native resolved */
    int pointer_down;
    int touch_id;   /* last touch id seen from a real wl_touch device */
    float x, y;
    int vw, vh;     /* view size handed to nativePassInput (it ignores them) */
    /* Android MotionEvent action -> engine input state (Begin/Change/End/...).
     * The Java client does not forward MotionEvent codes verbatim; it rewrites
     * them (Lmk/e;->onTouch assigns 0 on ACTION_DOWN, 1 on move batches and 2 on
     * release). The engine's internal dispatcher only understands that second
     * encoding, so the raw codes are remapped here. $PBX_ACTION_MAP="a=b,.."
     * overrides individual entries. */
    int act[8];
    float scale;    /* window px -> engine logical units ($PBX_INPUT_SCALE) */
    /* auto-tap self test (up to 4 taps) */
    struct {
        float x, y;
        double at;
        int fired, stage;
    } taps[4];
    int ntaps;
    struct timespec t0;
    unsigned long *swap;   /* eglwrap's swap counter, for timing diagnostics */
} g;

/* ---- evdev -> android.view.KeyEvent keycodes ------------------------------ */

static int evdev_to_android(unsigned k) {
    if (k >= 2 && k <= 10) return (int)k + 6;      /* KEY_1..KEY_9 -> 8..16 */
    if (k == 11) return 7;                          /* KEY_0 -> KEYCODE_0 */
    if (k >= 16 && k <= 25) return (int)k + 29;     /* Q..P -> 45..54 */
    if (k >= 30 && k <= 38) return (int)k - 1;      /* A..L -> 29..40 */
    if (k >= 44 && k <= 50) return 98 - (int)k;     /* Z..M -> 54..48 */
    switch (k) {
    case 1: return 111;    /* ESC */
    case 14: return 67;    /* BACKSPACE -> KEYCODE_DEL */
    case 15: return 61;    /* TAB */
    case 28: return 66;    /* ENTER */
    case 57: return 62;    /* SPACE */
    case 42: case 54: return 59; /* SHIFT */
    case 29: case 97: return 113; /* CTRL */
    case 56: case 100: return 57; /* ALT */
    case 103: return 19;   /* UP */
    case 108: return 20;   /* DOWN */
    case 105: return 21;   /* LEFT */
    case 106: return 22;   /* RIGHT */
    case 111: return 112;  /* DELETE */
    case 125: return 82;   /* LEFT META -> MENU */
    default: return 0;
    }
}

/* ---- event sink ----------------------------------------------------------- */

/* Map an android.view.MotionEvent action onto the state code the engine's
 * dispatcher expects (see g.act). */
static int A(int action) {
    return (action >= 0 && action < 8) ? g.act[action] : action;
}

static void do_touch(int action, float x, float y, int id) {
    if (!g.pass_input) return;
    if (g.trace)
        fprintf(stderr, "[input] touch id=%d action=%d x=%.1f y=%.1f (view %dx%d)\n",
                id, action, x, y, g.vw, g.vh);
    g.pass_input(pbx_jni_env(), g.input_cls, id, x, y, action, g.vw, g.vh);
}

static void do_mouse_move(float x, float y, float dx, float dy) {
    if (!g.mouse_move) return;
    if (g.trace) fprintf(stderr, "[input] mouse.move x=%.1f y=%.1f dx=%.1f dy=%.1f\n", x, y, dx, dy);
    g.mouse_move(pbx_jni_env(), g.input_cls, x, y, dx, dy);
}

static void do_mouse_button(float x, float y, int down, int button) {
    if (!g.mouse_button) return;
    if (g.trace) fprintf(stderr, "[input] mouse.button x=%.1f y=%.1f down=%d btn=%d\n", x, y, down, button);
    g.mouse_button(pbx_jni_env(), g.input_cls, x, y, down, button);
}

static void do_wheel(float x, float y, float d) {
    if (!g.mouse_wheel) return;
    if (g.trace) fprintf(stderr, "[input] mouse.wheel x=%.1f y=%.1f d=%.1f\n", x, y, d);
    g.mouse_wheel(pbx_jni_env(), g.input_cls, x, y, d);
}

static void do_key(int down, int key, int meta, int repeat) {
    if (!g.keys_on || !g.pass_key) return;
    int ak = evdev_to_android((unsigned)key);
    if (!ak) return;
    if (g.trace) fprintf(stderr, "[input] key down=%d evdev=%d android=%d repeat=%d\n", down, key, ak, repeat);
    g.pass_key(pbx_jni_env(), g.gl_cls, down, ak, meta, repeat);
}

static void engine_sink(const PbxInputEvent *ev, void *user) {
    (void)user;
    if (!g.active) return;

    switch (ev->kind) {
    case PBX_EV_POINTER_ENTER:
        g.x = ev->x; g.y = ev->y;
        break;

    case PBX_EV_POINTER_LEAVE:
        /* Don't leave a finger stuck on the UI when the pointer exits. */
        if (g.pointer_down) {
            g.pointer_down = 0;
            if (g.mode & 1) do_touch(A(PBX_ACT_UP), g.x, g.y, 0);
            if (g.mode & 2) do_mouse_button(g.x, g.y, 0, 0);
        }
        break;

    case PBX_EV_POINTER_MOTION:
        g.x = ev->x; g.y = ev->y;
        if (g.mode & 2) do_mouse_move(ev->x, ev->y, ev->dx, ev->dy);
        if ((g.mode & 1) && g.pointer_down) do_touch(A(PBX_ACT_MOVE), ev->x, ev->y, 0);
        break;

    case PBX_EV_POINTER_BUTTON:
        g.x = ev->x; g.y = ev->y;
        g.pointer_down = ev->pressed;
        if (g.mode & 1) do_touch(A(ev->pressed ? PBX_ACT_DOWN : PBX_ACT_UP), ev->x, ev->y, 0);
        if (g.mode & 2) do_mouse_button(ev->x, ev->y, ev->pressed, ev->button);
        break;

    case PBX_EV_POINTER_WHEEL:
        if (g.mode & 2) do_wheel(ev->x, ev->y, ev->dy);
        break;

    case PBX_EV_TOUCH:
        g.x = ev->x; g.y = ev->y;
        g.touch_id = ev->pointer_id;
        if (g.mode & 1) {
            int act = ev->action;
            if (act == PBX_ACT_POINTER_DOWN) act = PBX_ACT_DOWN;
            else if (act == PBX_ACT_POINTER_UP) act = PBX_ACT_UP;
            do_touch(A(act), ev->x, ev->y, ev->pointer_id);
        }
        break;

    case PBX_EV_KEY:
        do_key(ev->pressed, (int)ev->key, 0, ev->repeat);
        break;

    case PBX_EV_FOCUS:
        if (g.trace) fprintf(stderr, "[input] focus %d\n", ev->pressed);
        break;

    default:
        break;
    }
}

/* ---- attach --------------------------------------------------------------- */

static void *sym(void *h, const char *name) {
    void *p = dlsym(h, name);
    if (!p && g.trace) fprintf(stderr, "[input] missing symbol %s\n", name);
    return p;
}

void pbx_input_attach(void *handle) {
    if (!handle) return;

    const char *mode = getenv("PBX_INPUT_MODE");
    if (!mode || !*mode) mode = "touch";
    if (strcmp(mode, "mouse") == 0) g.mode = 2;
    else if (strcmp(mode, "both") == 0) g.mode = 3;
    else g.mode = 1; /* touch (default: the client reports isTouchDevice=1) */
    g.keys_on = getenv("PBX_INPUT_KEYS") != NULL;
    g.trace = getenv("PBX_TRACE_INPUT") != NULL;

    /* The Java client rewrites MotionEvent actions into the engine's own input
     * states before it calls the natives (Lmk/e;->onTouch: 0 when an entry is
     * created on ACTION_DOWN, 1 for the ACTION_MOVE history batch, 2 for the
     * pointer-removal branch that handles ACTION_UP/POINTER_UP; entries whose
     * state is 2 are dropped from its pointer map). Forwarding the raw
     * MotionEvent codes therefore turns a press/release into Begin/Change and
     * leaves the GUI button latched. */
    for (int i = 0; i < 8; i++) g.act[i] = i;
    g.act[PBX_ACT_UP] = 2;    /* End    */
    g.act[PBX_ACT_MOVE] = 1;  /* Change */

    const char *am = getenv("PBX_ACTION_MAP");
    if (am && *am) {
        char buf[256];
        snprintf(buf, sizeof buf, "%s", am);
        for (char *tok = strtok(buf, ","); tok; tok = strtok(NULL, ",")) {
            int a = -1, b = -1;
            if (sscanf(tok, "%d=%d", &a, &b) == 2 && a >= 0 && a < 8 && b >= 0 && b < 8)
                g.act[a] = b;
        }
    }

    /* The engine's UI works in logical units: the client divides every
     * coordinate by the display density (Lmk/e->q()) before handing it over,
     * and forwards the view size the same way. Our window coordinates are
     * physical pixels, so the default scale is 1/dpiScale. */
    {
        const char *sc = getenv("PBX_INPUT_SCALE");
        if (sc && *sc) {
            g.scale = (float)atof(sc);
        } else {
            const char *ds = getenv("PBX_DPI_SCALE");
            float dpi = ds && *ds ? (float)atof(ds) : 2.0f;
            g.scale = dpi > 0 ? 1.0f / dpi : 1.0f;
        }
        if (g.scale <= 0) g.scale = 1.0f;
    }

    const char *nm = getenv("PBX_AUTO_TAP");
    if (nm && *nm) {
        char buf[512];
        snprintf(buf, sizeof buf, "%s", nm);
        for (char *tok = strtok(buf, ";"); tok && g.ntaps < 4; tok = strtok(NULL, ";")) {
            float x = 0, y = 0, t = 12.0f;
            /* "x,y@t" (seconds) or legacy "x,y,t" */
            int n = sscanf(tok, "%f,%f@%f", &x, &y, &t);
            if (n < 2) n = sscanf(tok, "%f,%f,%f", &x, &y, &t);
            if (n >= 2) {
                g.taps[g.ntaps].x = x * g.scale;
                g.taps[g.ntaps].y = y * g.scale;
                g.taps[g.ntaps].at = t > 0 ? (double)t : 12.0;
                g.ntaps++;
            }
        }
        if (g.ntaps) clock_gettime(CLOCK_MONOTONIC, &g.t0);
    }

    JNIEnv *env = pbx_jni_env();
    g.input_cls = (*env)->FindClass(env, "com/roblox/engine/jni/NativeInputInterface");
    g.gl_cls = (*env)->FindClass(env, "com/roblox/engine/jni/NativeGLInterface");
    g.swap = dlsym(RTLD_DEFAULT, "pbx_egl_swap_count");

    g.pass_input = (fn_pass_input)sym(handle,
        "Java_com_roblox_engine_jni_NativeInputInterface_nativePassInput");
    g.mouse_move = (fn_mouse_move)sym(handle,
        "Java_com_roblox_engine_jni_NativeInputInterface_nativePassMouseMove");
    g.mouse_button = (fn_mouse_button)sym(handle,
        "Java_com_roblox_engine_jni_NativeInputInterface_nativePassMouseButton");
    g.mouse_wheel = (fn_mouse_wheel)sym(handle,
        "Java_com_roblox_engine_jni_NativeInputInterface_nativePassMouseWheel");
    g.pass_key = (fn_pass_key)sym(handle,
        "Java_com_roblox_engine_jni_NativeGLInterface_nativePassKeyEvent");

    g.active = (g.pass_input || g.mouse_move || g.mouse_button || g.pass_key) ? 1 : 0;
    pbx_input_set_sink(engine_sink, NULL);

    fprintf(stderr, "[input] attached (mode=%s keys=%d taps=%d) passInput=%p mouseMove=%p "
                    "mouseButton=%p key=%p\n",
            mode, g.keys_on, g.ntaps, (void *)g.pass_input, (void *)g.mouse_move,
            (void *)g.mouse_button, (void *)g.pass_key);
}

void pbx_input_set_viewport(int w, int h) {
    if (w > 0) g.vw = w;
    if (h > 0) g.vh = h;
}

/* Diagnostic: the engine's nativePassInput bails out early when a field of its
 * "app context" singleton is null:
 *     ldr x8, [ctx, #2464] ; cbz x8 -> return   (input silently dropped)
 *     ldr x8, [x8, #8]     ; cbz x8 -> return
 * ctx is a function-local static at a fixed link-time offset from the library
 * base, so we can read the gate from here (offset is for the pinned 2.742.1059
 * arm64 build). Only called while tracing. */
/* Cheap "is this page mapped?" check so the diagnostic cannot fault. */
static int pbx_readable(const void *p) {
    long ps = sysconf(_SC_PAGESIZE);
    unsigned char vec;
    void *page = (void *)((uintptr_t)p & ~((uintptr_t)ps - 1));
    return mincore(page, (size_t)ps, &vec) == 0;
}

void pbx_input_probe_gate(void) {
    Dl_info di;
    if (!g.pass_input || !dladdr((void *)g.pass_input, &di) || !di.dli_fbase) return;
    unsigned char *base = (unsigned char *)di.dli_fbase;
    unsigned char *ctx = base + 0x6d7a850;
    void **field = (void **)(ctx + 2464);
    void *v = *field;
    fprintf(stderr, "[input] gate [ctx+2464]=%p", v);
    if (v && pbx_readable(v)) {
        void **inner = (void **)((unsigned char *)v + 8);
        fprintf(stderr, " [[ctx+2464]+8]=%p", *inner);
    }
    /* The context object holds a table of named guards (entry 0 is
     * "WindowInputGuard1"); printing a few entries self-checks the address
     * and names the pointer that gates input dispatch. */
    static const int offs[] = {0, 8, 16, 2456, 2464};
    for (unsigned i = 0; i < sizeof offs / sizeof offs[0]; i++) {
        char **slot = (char **)(ctx + offs[i]);
        char *p = *slot;
        if (p && pbx_readable(p) && pbx_readable(p + 39))
            fprintf(stderr, " [ctx+%d]=%p\"%.40s\"", offs[i], (void *)p, p);
        else
            fprintf(stderr, " [ctx+%d]=%p", offs[i], (void *)p);
    }
    fprintf(stderr, "\n");
}
void pbx_input_auto_tap_tick(int frame) {
    (void)frame;
    if (!g.ntaps || !g.active) return;

    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    double t = (double)(now.tv_sec - g.t0.tv_sec) +
               (double)(now.tv_nsec - g.t0.tv_nsec) / 1e9;

    for (int i = 0; i < g.ntaps; i++) {
        float x = g.taps[i].x, y = g.taps[i].y;
        unsigned long sw = g.swap ? *g.swap : 0;
        if (!g.taps[i].fired && t >= g.taps[i].at) {
            g.taps[i].fired = 1;
            g.taps[i].stage = 1;
            fprintf(stderr, "[input] auto-tap[%d] DOWN at (%.1f,%.1f) win / (%.1f,%.1f) logical t=%.1fs swap=%lu\n",
                    i, x / g.scale, y / g.scale, x, y, t, sw);
            if (g.trace) pbx_input_probe_gate();
            if (g.mode & 1) do_touch(A(PBX_ACT_DOWN), x, y, 0);
            if (g.mode & 2) {
                do_mouse_move(x, y, 0, 0);
                do_mouse_button(x, y, 1, 0);
            }
            continue;
        }
        /* Release 150 ms later so the engine sees a real press/release pair. */
        if (g.taps[i].stage == 1 && t >= g.taps[i].at + 0.15) {
            g.taps[i].stage = 2;
            fprintf(stderr, "[input] auto-tap[%d] UP at (%.1f,%.1f) win / (%.1f,%.1f) logical t=%.1fs swap=%lu\n",
                    i, x / g.scale, y / g.scale, x, y, t, sw);
            if (g.mode & 1) do_touch(A(PBX_ACT_UP), x, y, 0);
            if (g.mode & 2) do_mouse_button(x, y, 0, 0);
        }
    }
}
