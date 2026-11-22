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
#include <sys/stat.h>
#include <dirent.h>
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
    /* Desktop wheel -> engine. Both X11 and Wayland report a wheel click with
     * the same sign (positive = wheel down / content up), which is the opposite
     * of what the engine's UI scrolling wants, and one click is ~3x too much
     * travel; $PBX_WHEEL_SIGN / $PBX_WHEEL_SCALE tune both. */
    float wheel_sign;
    float wheel_scale;
    /* auto-tap self test (up to 8 taps): "m:x,y@s<swap>" moves without clicking,
     * "x,y@s<swap>" clicks, "@<seconds>" times it off the wall clock instead. */
    struct {
        float x, y;
        double at;
        long at_swap;   /* fire once the EGL swap counter reaches this (-1: off) */
        double rel_at;  /* when to release a click */
        int click;      /* 0 = move only (cursor probe) */
        int fired, stage;
        float px, py;   /* previous injected position, for dx/dy */
    } taps[8];
    int ntaps;
    /* Synthetic key presses for self tests, so a text field can be exercised
     * without a real keyboard: "h,e,l,l,o@14;28@16" presses the listed
     * scancodes (down+up each) 14 s after start and Enter at 16 s. */
    struct {
        int codes[24];
        int n;
        double at;
        int fired;
    } keyseq[4];
    int nkeyseq;
    /* One on-demand click (`./pbx tap X,Y`), pressed on one frame and released
     * on a later one so the engine sees a real tap. */
    struct {
        int stage;      /* 0 idle, 1 press pending, 2 waiting to release */
        float x, y;     /* engine logical coordinates */
        double up_at;
    } click;
    struct timespec t0;
    unsigned long *swap;   /* eglwrap's swap counter, for timing diagnostics */
} g = { .wheel_sign = -1.0f, .wheel_scale = 1.0f / 3.0f };

/* short-window timestamp to allow cleanup of transient capture files */
static double g_capture_block_until = 0.0;

/* ---- keyboard: the engine wants the *scancode*, not the Android keycode ---- *
 *
 * `nativePassKeyEvent` is entered as
 *     (JNIEnv*, jclass, jint down, jint keycode, jint meta, jint repeat)
 * and does
 *     key  = f(keycode);    // 0x59dddec: if (keycode > 0x7f) 0 else T1[keycode]
 *     ch   = f2(key);       // 0x59dde0c: if (key > 0x1ff) 0 else T2[key]
 *     g(ctx, (down & 0xff) != 0, key, ch, (repeat & 0xff) != 0);
 * with T1 at 0xd2cb28 (128 entries) and T2 at 0xd2d24c (512 entries).
 *
 * T1 is indexed by the **Linux evdev scancode** — the value Android reports as
 * `KeyEvent.getScanCode()` — and maps it to the engine's internal key enum;
 * T2 maps that enum to a character. Proof from the tables themselves:
 *   T1[44] = 29 and T2[29] = 'z'      (evdev 44 = KEY_Z)
 *   T1[57] = 44 and T2[44] = ' '      (evdev 57 = KEY_SPACE; Android 57 = ALT)
 *   T1[1]  = 41 and T2[41] = 0x1b     (evdev 1  = KEY_ESC)
 * So the loader must forward the scancode unchanged. Translating to Android
 * `getKeyCode()` values instead lands every key on an unrelated one: evdev 44
 * (z) becomes 54, and 54 is evdev KEY_RIGHTSHIFT — "z is shift".
 *
 * Anything above 0x7f is dropped by the engine (T1's bounds check), which is
 * the whole standard keyboard: F1-F12 are 59-68/87-88, Home/End/PgUp/PgDn/
 * Insert/Delete 102-111, arrows 103-108, numpad 71-83/96-98, Meta 125/126.
 */

/* ---- event sink ----------------------------------------------------------- */

/* Map an android.view.MotionEvent action onto the state code the engine's
 * dispatcher expects (see g.act). */
static int A(int action) {
    return (action >= 0 && action < 8) ? g.act[action] : action;
}

static int pbx_readable(const void *p);

/* Diagnostic (trace only): how the engine re-scales our mouse coordinates.
 *
 * nativePassMouseMove/Button/Wheel do not use the coordinates as given. They
 * call 0x59db550(ctx) and, when the float at +1200 of the returned object is
 * > 0 and != 1.0, multiply x, y, dx and dy by its reciprocal (the button path
 * does the same to its two ints). ctx is the singleton GetSingleton(4) returns
 * (0x23437d8), i.e. the static at 0x6d7a850, and the natives are entered from
 * *this* thread, so calling the same getter here is as safe as the engine's own
 * call. Prints the factor so "the cursor does not line up" has a number. */
static float pbx_input_engine_scale(void) {
    if (!g.pass_input) return -1.0f;
    Dl_info di;
    if (!dladdr((void *)g.pass_input, &di) || !di.dli_fbase) return -1.0f;
    unsigned char *base = (unsigned char *)di.dli_fbase;
    void *(*get_obj)(void *) = (void *(*)(void *))(void *)(base + 0x59db550);
    void *obj = get_obj((void *)(base + 0x6d7a850));
    if (!obj) return 0.0f;
    float v = 1.0f;
    memcpy(&v, (unsigned char *)obj + 1200, sizeof v);
    return v;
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
    if (g.trace) {
        float s = pbx_input_engine_scale();
        fprintf(stderr, "[input] mouse.move x=%.1f y=%.1f dx=%.1f dy=%.1f  scale=%.4f "
                        "-> engine (%.1f,%.1f)\n",
                x, y, dx, dy, s, s > 0 ? x / s : x, s > 0 ? y / s : y);
    }
    g.mouse_move(pbx_jni_env(), g.input_cls, x, y, dx, dy);
}

static void do_mouse_button(float x, float y, int down, int button) {
    if (!g.mouse_button) return;
    if (g.trace) fprintf(stderr, "[input] mouse.button x=%.1f y=%.1f down=%d btn=%d\n", x, y, down, button);
    g.mouse_button(pbx_jni_env(), g.input_cls, x, y, down, button);
}

static void do_wheel(float x, float y, float d) {
    if (!g.mouse_wheel) return;
    d *= g.wheel_sign * g.wheel_scale;
    if (g.trace) fprintf(stderr, "[input] mouse.wheel x=%.1f y=%.1f d=%.2f\n", x, y, d);
    g.mouse_wheel(pbx_jni_env(), g.input_cls, x, y, d);
}

static void do_key(int down, int key, int meta, int repeat) {
    if (!g.keys_on || !g.pass_key) return;
    /* While a TextBox has focus the engine takes characters from the IME
     * (nativePassText), not from key events; route them there first. */
    if (pbx_textinput_active() && pbx_textinput_key(down, key)) {
        if (g.trace)
            fprintf(stderr, "[input] key down=%d scancode=%d -> text field\n", down, key);
        return;
    }

    /* Optional: when PBX_BLOCK_CAPTURE=1, note the time of a plain '1' press
     * (scancode 2) so a short window afterward can be used to remove any
     * transient capture files the engine writes. We still forward the key to
     * the engine so typing/game controls work; the cleanup routine deletes the
     * produced PNGs. This avoids losing typed characters while preventing
     * accidental captures. */
    if (!pbx_textinput_active()) {
        const char *blk = getenv("PBX_BLOCK_CAPTURE");
        if (blk && blk[0] != '\0') {
            if (key == 2 && down) { /* evdev scancode for '1' on our mapping */
                struct timespec tv;
                clock_gettime(CLOCK_MONOTONIC, &tv);
                double now = (double)tv.tv_sec + (double)tv.tv_nsec / 1e9;
                /* keep a short cleanup window (600 ms) */
                g_capture_block_until = now + 0.6;
                if (g.trace) fprintf(stderr, "[input] noted plain '1' at %.3f -> block until %.3f\n", now, g_capture_block_until);
            }
        }
    }
    /* `key` is the Linux scancode; the engine's table wants exactly that (see
     * the comment above) — forwarding it unchanged is the whole translation. */
    if (g.trace) {
        fprintf(stderr, "[input] key down=%d scancode=%d meta=%d repeat=%d", down, key, meta, repeat);
        /* Resolve the engine's own lookup so "key X does Y" is self-diagnosing:
         * T1[scancode] -> engine key enum, T2[that] -> character. */
        Dl_info di;
        if (dladdr((void *)g.pass_key, &di) && di.dli_fbase) {
            const unsigned char *b = di.dli_fbase;
            if (key < 0 || key > 0x7f) {
                fprintf(stderr, "  engine: dropped (scancode > 0x7f)");
            } else {
                unsigned ek, ch;
                memcpy(&ek, b + 0xd2cb28 + 4u * (unsigned)key, 4);
                memcpy(&ch, b + 0xd2d24c + 4u * (ek & 0x1ff), 4);
                fprintf(stderr, "  engine: key=%u%s", ek,
                        (ch >= 32 && ch < 127) ? "" : " (non-printing)");
                if (ch >= 32 && ch < 127) fprintf(stderr, " char='%c'", (int)ch);
            }
        }
        fprintf(stderr, "\n");
    }
    g.pass_key(pbx_jni_env(), g.gl_cls, down, key, meta, repeat);
}

/* Delete transient capture files created by the engine within the recent
 * cleanup window after a plain '1' press. Called from the main loop once per
 * iteration. */
void pbx_capture_cleanup_tick(void) {
    if (g_capture_block_until <= 0) return;
    struct timespec tv;
    clock_gettime(CLOCK_MONOTONIC, &tv);
    double now = (double)tv.tv_sec + (double)tv.tv_nsec / 1e9;
    if (now < g_capture_block_until) {
        const char *files = getenv("PBX_FILES_DIR");
        if (!files || !*files) return;
        char path[4096];
        snprintf(path, sizeof path, "%s/appData/tmp-capture-storage", files);
        DIR *d = opendir(path);
        if (!d) return;
        struct dirent *ent;
        while ((ent = readdir(d))) {
            if (ent->d_type != DT_REG) continue;
            char fn[4600];
            snprintf(fn, sizeof fn, "%s/%s", path, ent->d_name);
            struct stat st;
            if (stat(fn, &st) != 0) continue;
            double m = (double)st.st_mtime;
            if (m >= now - 2.0) {
                if (unlink(fn) == 0) {
                    if (g.trace) fprintf(stderr, "[input] removed transient capture %s\n", fn);
                }
            }
        }
        closedir(d);
    } else {
        /* window expired */
        g_capture_block_until = 0;
    }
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
        if (g.trace) pbx_input_probe_gate();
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
    if (!mode || !*mode) mode = pbx_desktop_profile() ? "mouse" : "touch";
    if (strcmp(mode, "mouse") == 0) g.mode = 2;
    else if (strcmp(mode, "both") == 0) g.mode = 3;
    else g.mode = 1; /* touch (the default when the client reports isTouchDevice=1) */
    /* A desktop window needs the keyboard (text fields, in-game controls);
     * the mobile shell has no keyboard. PBX_INPUT_KEYS=0/1 overrides. */
    {
        const char *k = getenv("PBX_INPUT_KEYS");
        g.keys_on = k && *k ? (atoi(k) != 0) : pbx_desktop_profile();
    }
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
            float dpi = ds && *ds ? (float)atof(ds) : pbx_default_dpi_scale();
            g.scale = dpi > 0 ? 1.0f / dpi : 1.0f;
        }
        if (g.scale <= 0) g.scale = 1.0f;
    }

    {
        const char *ws = getenv("PBX_WHEEL_SIGN");
        const char *wc = getenv("PBX_WHEEL_SCALE");
        if (ws && *ws) g.wheel_sign = (float)atof(ws);
        if (wc && *wc) g.wheel_scale = (float)atof(wc);
    }

    const char *nm = getenv("PBX_AUTO_TAP");
    if (nm && *nm) {
        char buf[512];
        snprintf(buf, sizeof buf, "%s", nm);
        for (char *tok = strtok(buf, ";"); tok && g.ntaps < 8; tok = strtok(NULL, ";")) {
            float x = 0, y = 0, t = 12.0f;
            long at_swap = -1;
            int click = 1;
            char *body = tok;
            if (body[0] == 'm' && body[1] == ':') { click = 0; body += 2; }
            char *at = strchr(body, '@');
            if (at) *at = '\0';
            /* legacy "x,y,t" still works for the plain tap form */
            int n = sscanf(body, "%f,%f,%f", &x, &y, &t);
            if (n < 2) continue;
            if (at) {
                const char *sp = at + 1;
                if (*sp == 's') at_swap = strtol(sp + 1, NULL, 10);   /* swap count */
                else t = (float)atof(*sp == '#' ? sp + 1 : sp);       /* seconds */
            }
            g.taps[g.ntaps].x = x * g.scale;
            g.taps[g.ntaps].y = y * g.scale;
            g.taps[g.ntaps].at = t > 0 ? (double)t : 12.0;
            g.taps[g.ntaps].at_swap = at_swap;
            g.taps[g.ntaps].rel_at = 0;
            g.taps[g.ntaps].click = click;
            g.taps[g.ntaps].fired = g.taps[g.ntaps].stage = 0;
            g.taps[g.ntaps].px = g.taps[g.ntaps].py = 0;
            g.ntaps++;
        }
        if (g.ntaps) clock_gettime(CLOCK_MONOTONIC, &g.t0);
    }

    /* PBX_TEST_KEY="35,38,26,26,32@14;28@16" — synthetic typing (scancodes,
     * down+up each) timed off the same origin as PBX_AUTO_TAP. Self test. */
    {
        const char *ks = getenv("PBX_TEST_KEY");
        if (ks && *ks) {
            char buf[512];
            snprintf(buf, sizeof buf, "%s", ks);
            char *save = NULL;
            for (char *tok = strtok_r(buf, ";", &save); tok && g.nkeyseq < 4;
                 tok = strtok_r(NULL, ";", &save)) {
                char *at = strchr(tok, '@');
                double when = 12.0;
                if (at) {
                    *at = '\0';
                    when = atof(at + 1);
                    if (when < 0) when = 0;
                }
                int n = 0;
                char *csave = NULL;
                for (char *c = strtok_r(tok, ",", &csave); c && n < 24;
                     c = strtok_r(NULL, ",", &csave))
                    g.keyseq[g.nkeyseq].codes[n++] = atoi(c);
                if (!n) continue;
                g.keyseq[g.nkeyseq].n = n;
                g.keyseq[g.nkeyseq].at = when;
                g.keyseq[g.nkeyseq].fired = 0;
                g.nkeyseq++;
            }
            if (g.nkeyseq && !g.ntaps) clock_gettime(CLOCK_MONOTONIC, &g.t0);
        }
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

    fprintf(stderr, "[input] attached (mode=%s keys=%d taps=%d scale=x%.3f) passInput=%p mouseMove=%p "
                    "mouseButton=%p key=%p\n",
            mode, g.keys_on, g.ntaps, g.scale, (void *)g.pass_input, (void *)g.mouse_move,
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

    /* The input natives all start with the same guard:
     *     ldr x8, [ctx, #N] ; cbz x8 -> return
     *     ldr x8, [x8, #8]  ; cbz x8 -> return
     * with a *different* N per input kind:
     *     nativePassInput       -> ctx+2464  (touch)
     *     nativePassMouseMove   -> ctx+2424
     *     nativePassMouseButton -> ctx+2408
     * Dump the neighbourhood so it is obvious which of them are still null
     * (a null guard silently drops that event kind). */
    fprintf(stderr, "[input] ctx=%p", (void *)ctx);
    for (int off = 2384; off <= 2472; off += 8)
        fprintf(stderr, " [+%d]=%p", off, *(void **)(ctx + off));
    fprintf(stderr, "\n");
    /* The mouse paths additionally route through the object at ctx+2656
     * (scale/dispatch context, see pbx_input_engine_scale); dump its
     * neighbourhood too - it is the other candidate that going null after a
     * game would silently drop events. */
    fprintf(stderr, "[input] ctx2");
    for (int off = 2608; off <= 2680; off += 8)
        fprintf(stderr, " [+%d]=%p", off, *(void **)(ctx + off));
    fprintf(stderr, "\n");
    /* Input dispatch routes through the global "conductor" at base+0x71a3100
     * (0x23468fc: the pointer every input native consults after the per-kind
     * gate). If it goes null the event is queued nowhere. */
    fprintf(stderr, "[input] conductor=%p\n", *(void **)(base + 0x71a3100));
    static const int gates[] = {2408, 2424, 2464};
    for (unsigned i = 0; i < sizeof gates / sizeof gates[0]; i++) {
        void *v = *(void **)(ctx + gates[i]);
        if (v && pbx_readable(v)) {
            void *inner = *(void **)((unsigned char *)v + 8);
            fprintf(stderr, "[input] gate ctx+%d = %p  [+8]=%p%s\n", gates[i], v, inner,
                    inner ? "" : "   <-- SECOND CHECK FAILS (events dropped)");
        } else {
            fprintf(stderr, "[input] gate ctx+%d = %p  <-- NULL GATE (events dropped)\n",
                    gates[i], v);
        }
    }
    /* Input dispatch walks a subscriber list off each gate (0x59e4af8:
     * node = {+8 consume fn, +16 next, +32 must-be-non-null}). Dump it so
     * "the app's subscriber vanished/stale after leave" is visible. */
    static const int lgates[] = {2408, 2424, 2464};
    for (unsigned i = 0; i < sizeof lgates / sizeof lgates[0]; i++) {
        void *gate = *(void **)(ctx + lgates[i]);
        if (!gate || !pbx_readable(gate)) continue;
        fprintf(stderr, "[input] subs@+%d:", lgates[i]);
        void *node = *(void **)((unsigned char *)gate + 8);
        int n = 0;
        while (node && pbx_readable(node) && n++ < 12) {
            void *cond = pbx_readable((unsigned char *)node + 32)
                       ? *(void **)((unsigned char *)node + 32) : NULL;
            fprintf(stderr, " %p{fn=%p cond=%p}", node,
                    *(void **)((unsigned char *)node + 8), cond);
            node = *(void **)((unsigned char *)node + 16);
        }
        fprintf(stderr, "\n");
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
/* `./pbx shot`: move the pointer a hair so the shell repaints. The engine only
 * calls eglSwapBuffers when something changes (the signed-in Home page can sit
 * at swap 5 forever), so a screenshot request needs a reason to draw. A hover
 * change is the least invasive one: no click, no state change in the app. */
void pbx_input_nudge(void) {
    if (!g.active) return;
    static int flip;
    float x = g.x, y = g.y;
    if (x < 4 && y < 4) { x = 32; y = 32; }
    x += (flip++ & 1) ? 2.0f : -2.0f;
    if (x < 1) x = 1;
    if (g.mode & 2) do_mouse_move(x, y, x - g.x, y - g.y);
    else if (g.mode & 1) do_touch(A(PBX_ACT_MOVE), x, y, 0);
    g.x = x;
    g.y = y;
}

/* evdev scancode for the characters we can type without a modifier. */
static int scancode_for(char c) {
    static const struct { char c; int code; } map[] = {
        {'1',2},{'2',3},{'3',4},{'4',5},{'5',6},{'6',7},{'7',8},{'8',9},
        {'9',10},{'0',11},{'-',12},{'=',13},{' ',57},{'.',52},{',',51},
        {'q',16},{'w',17},{'e',18},{'r',19},{'t',20},{'y',21},{'u',22},
        {'i',23},{'o',24},{'p',25},{'a',30},{'s',31},{'d',32},{'f',33},
        {'g',34},{'h',35},{'j',36},{'k',37},{'l',38},{'z',44},{'x',45},
        {'c',46},{'v',47},{'b',48},{'n',49},{'m',50},
    };
    if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    for (size_t i = 0; i < sizeof map / sizeof map[0]; i++)
        if (map[i].c == c) return map[i].code;
    return -1;
}

/* `./pbx type TEXT`: type into whatever TextBox has focus, using the same
 * scancode path as PBX_TEST_KEY (no modifiers: lowercase letters, digits,
 * space, '.', ',', '-', '='). */
void pbx_input_type(const char *text) {
    if (!text || !g.active || !g.keys_on) return;
    fprintf(stderr, "[input] type request: %zu char(s)\n", strlen(text));
    for (const char *p = text; *p; p++) {
        int code = scancode_for(*p);
        if (code < 0) continue;
        do_key(1, code, 0, 0);
        do_key(0, code, 0, 0);
    }
}

/* `./pbx wheel DY`: scroll at the current pointer (same path as a real wheel
 * event, so it goes through the configured direction/scale). */
void pbx_input_wheel(float d) {
    if (!g.active || !g.mouse_wheel) return;
    fprintf(stderr, "[input] wheel request d=%.2f at (%.1f,%.1f)\n",
            d, g.x / g.scale, g.y / g.scale);
    do_wheel(g.x, g.y, d);
}

void pbx_input_click(float x, float y) {
    if (!g.active) return;
    if (g.trace) pbx_input_probe_gate();
    g.click.x = x * g.scale;
    g.click.y = y * g.scale;
    g.click.stage = 1;
}

/* Press/release on separate frames (150 ms apart): the shell's buttons only
 * fire on a real down+up pair, and a same-frame tap can be collapsed. */
static void click_tick(void) {
    if (!g.click.stage) return;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    double t = (double)now.tv_sec + (double)now.tv_nsec / 1e9;
    float x = g.click.x, y = g.click.y;
    if (g.click.stage == 1) {
        fprintf(stderr, "[input] tap request at (%.1f,%.1f)\n", x / g.scale, y / g.scale);
        if (g.mode & 2) {
            do_mouse_move(x, y, x - g.x, y - g.y);
            do_mouse_button(x, y, 1, 0);
        }
        if (g.mode & 1) do_touch(A(PBX_ACT_DOWN), x, y, 0);
        g.x = x;
        g.y = y;
        g.click.up_at = t + 0.15;
        g.click.stage = 2;
    } else if (t >= g.click.up_at) {
        if (g.mode & 1) do_touch(A(PBX_ACT_UP), x, y, 0);
        if (g.mode & 2) do_mouse_button(x, y, 0, 0);
        fprintf(stderr, "[input] tap request released at (%.1f,%.1f)\n", x / g.scale, y / g.scale);
        g.click.stage = 0;
    }
}

void pbx_input_auto_tap_tick(int frame) {
    (void)frame;
    click_tick();
    pbx_textinput_tick();   /* deferred initial textbox sync, if any */
    if (!g.ntaps && !g.nkeyseq) return;
    if (!g.active) return;

    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    double t = (double)(now.tv_sec - g.t0.tv_sec) +
               (double)(now.tv_nsec - g.t0.tv_nsec) / 1e9;

    /* PBX_TEST_KEY: type the listed scancodes at the given time. */
    for (int i = 0; i < g.nkeyseq; i++) {
        if (g.keyseq[i].fired || t < g.keyseq[i].at) continue;
        g.keyseq[i].fired = 1;
        fprintf(stderr, "[input] test-key[%d] at t=%.1fs:", i, t);
        for (int k = 0; k < g.keyseq[i].n; k++) {
            fprintf(stderr, " %d", g.keyseq[i].codes[k]);
            do_key(1, g.keyseq[i].codes[k], 0, 0);
            do_key(0, g.keyseq[i].codes[k], 0, 0);
        }
        fprintf(stderr, "\n");
    }

    for (int i = 0; i < g.ntaps; i++) {
        float x = g.taps[i].x, y = g.taps[i].y;
        unsigned long sw = g.swap ? *g.swap : 0;
        int due = (g.taps[i].at_swap >= 0) ? ((long)sw >= g.taps[i].at_swap)
                                          : (t >= g.taps[i].at);
        if (!g.taps[i].fired && due) {
            g.taps[i].fired = 1;
            g.taps[i].stage = 1;
            g.taps[i].rel_at = t + 0.15;
            float dx = x - g.taps[i].px, dy = y - g.taps[i].py;
            g.taps[i].px = x;
            g.taps[i].py = y;
            fprintf(stderr, "[input] probe[%d] %s at (%.1f,%.1f) win / (%.1f,%.1f) logical "
                            "swap=%lu t=%.1fs\n",
                    i, g.taps[i].click ? "CLICK" : "move", x / g.scale, y / g.scale, x, y, sw, t);
            if (g.trace) pbx_input_probe_gate();
            if ((g.mode & 1) && g.taps[i].click) do_touch(A(PBX_ACT_DOWN), x, y, 0);
            if (g.mode & 2) {
                do_mouse_move(x, y, dx, dy);
                if (g.taps[i].click) do_mouse_button(x, y, 1, 0);
            }
            continue;
        }
        /* Release 150 ms later so the engine sees a real press/release pair. */
        if (g.taps[i].click && g.taps[i].stage == 1 && t >= g.taps[i].rel_at) {
            g.taps[i].stage = 2;
            fprintf(stderr, "[input] probe[%d] RELEASE at (%.1f,%.1f) win / (%.1f,%.1f) logical swap=%lu t=%.1fs\n",
                    i, x / g.scale, y / g.scale, x, y, sw, t);
            if (g.mode & 1) do_touch(A(PBX_ACT_UP), x, y, 0);
            if (g.mode & 2) do_mouse_button(x, y, 0, 0);
        }
    }
}
