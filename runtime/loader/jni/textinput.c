#define _GNU_SOURCE

/* TextBox input: the Android client's IME.
 *
 * On Android the engine does not read TextBox characters from key events. When
 * a TextBox gains focus it calls Java
 *
 *     NativeGLJavaInterface.showKeyboard(long id, boolean multiline,
 *                                        byte[] utf8Text, NativeTextBoxInfo)
 *
 * and the Java side (com.roblox.client.RbxKeyboard, an EditText subclass) takes
 * over: it shows the soft keyboard, and every edit is pushed back into the
 * engine with
 *
 *     NativeGLInterface.syncTextboxTextAndCursorPosition2(String text, int cursor)
 *     NativeGLInterface.nativePassText(long id, String text, boolean, int cursor)
 *
 * (and NativeGLInterface.nativeReturnPressedFromOnScreenKeyboard(id) for Enter).
 * That is why typing worked in-game (movement keys) but not in a text field:
 * with no Java the engine asked for an IME that never answered.
 *
 * The loader plays Java, so it owns the IME: showKeyboard() records the focused
 * id, the current text and the cursor, and input.c walks host key presses
 * through a small US-layout editor that calls the two engine natives above.
 * hideKeyboard() releases the focus. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <dlfcn.h>

#include "fake_jvm.h"

typedef void (*fn_pass_text)(JNIEnv *, jclass, jlong, jstring, jboolean, jint);
typedef void (*fn_sync_text)(JNIEnv *, jclass, jstring, jint);
typedef void (*fn_return_pressed)(JNIEnv *, jclass, jlong);

static struct {
    int active;         /* a TextBox has focus */
    int multiline;
    jlong id;
    char *text;         /* UTF-8, NUL terminated */
    size_t len, cap;
    size_t cursor;      /* byte offset into text */
    int shift_l, shift_r;
    int caps;
    unsigned char consumed[128];  /* scancodes we turned into text (down seen) */
    int trace;
    JNIEnv *env;
    jclass gl_cls;
    fn_pass_text pass_text;
    fn_sync_text sync_text;
    fn_return_pressed return_pressed;
    int ime_off;        /* PBX_TEXT_IME=0: leave text boxes to the engine */
    double commit_delay;/* seconds of idle before the paint commit */
} t;

/* ---- scancode -> character (US layout) ---------------------------------- */

/* The three letter rows are physical (evdev) order, not alphabetical:
 * 16..25 = qwertyuiop, 30..38 = asdfghjkl, 44..50 = zxcvbnm. */
static char unshift_of(int k) {
    if (k >= 16 && k <= 25) return "qwertyuiop"[k - 16];
    if (k >= 30 && k <= 38) return "asdfghjkl"[k - 30];
    if (k >= 44 && k <= 50) return "zxcvbnm"[k - 44];
    if (k >= 2 && k <= 10) return (char)('1' + (k - 2));
    if (k == 11) return '0';
    switch (k) {
    case 12: return '-';
    case 13: return '=';
    case 26: return '[';
    case 27: return ']';
    case 39: return ';';
    case 40: return '\'';
    case 41: return '`';
    case 43: return '\\';
    case 51: return ',';
    case 52: return '.';
    case 53: return '/';
    case 57: return ' ';
    default: return 0;
    }
}

static char shift_of(int k) {
    if (k >= 16 && k <= 25) return "QWERTYUIOP"[k - 16];
    if (k >= 30 && k <= 38) return "ASDFGHJKL"[k - 30];
    if (k >= 44 && k <= 50) return "ZXCVBNM"[k - 44];
    if (k >= 2 && k <= 10) return (char)("!@#$%^&*("[k - 2]);
    if (k == 11) return ')';
    switch (k) {
    case 12: return '_';
    case 13: return '+';
    case 26: return '{';
    case 27: return '}';
    case 39: return ':';
    case 40: return '"';
    case 41: return '~';
    case 43: return '|';
    case 51: return '<';
    case 52: return '>';
    case 53: return '?';
    case 57: return ' ';
    default: return 0;
    }
}

static int is_letter(int k) {
    return (k >= 16 && k <= 25) || (k >= 30 && k <= 38) || (k >= 44 && k <= 50);
}

static int pending_push;

/* nativePassText()'s commit path is the only thing that makes the engine paint
 * the TextBox text (sync alone updates the value but the engine keeps its own
 * glyphs hidden while it believes the IME overlay is up). The commit also ends
 * the IME session, so the client releases/refocuses the box -- doing that per
 * keystroke is what made the field blur after every letter. So sync every key
 * (no blur) and commit once the typing pauses. */
static double commit_at;

static double mono_now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

/* ---- text buffer -------------------------------------------------------- */

static void tb_reserve(size_t need) {
    if (need + 1 <= t.cap) return;
    size_t cap = t.cap ? t.cap : 64;
    while (cap < need + 1) cap *= 2;
    char *p = realloc(t.text, cap);
    if (!p) return;
    t.text = p;
    t.cap = cap;
}

static void tb_set(const char *s) {
    size_t n = s ? strlen(s) : 0;
    tb_reserve(n);
    if (!t.text) return;
    if (n) memcpy(t.text, s, n);
    t.text[n] = 0;
    t.len = n;
    t.cursor = n;
}

static void tb_insert(const char *s, size_t n) {
    if (t.cursor > t.len) t.cursor = t.len;
    tb_reserve(t.len + n);
    if (!t.text) return;
    memmove(t.text + t.cursor + n, t.text + t.cursor, t.len - t.cursor + 1);
    memcpy(t.text + t.cursor, s, n);
    t.len += n;
    t.cursor += n;
}

static void tb_backspace(void) {
    if (!t.cursor || !t.len) return;
    size_t start = t.cursor - 1;
    while (start > 0 && ((unsigned char)t.text[start] & 0xC0) == 0x80) start--;
    memmove(t.text + start, t.text + t.cursor, t.len - t.cursor + 1);
    t.len -= t.cursor - start;
    t.cursor = start;
}

/* Diagnostic: the engine's TextBox focus slot (ctx+2472) is what
 * syncTextboxTextAndCursorPosition2 checks before touching the text. */
static void dbg_focus(const char *tag) {
    Dl_info di;
    if (!t.pass_text || !dladdr((void *)t.pass_text, &di) || !di.dli_fbase) return;
    unsigned char *base = (unsigned char *)di.dli_fbase;
    void *v = *(void **)(base + 0x6d7a850 + 2472);
    void *inner = v ? *(void **)((unsigned char *)v + 8) : NULL;
    fprintf(stderr, "[text] %s ctx+2472=%p [+8]=%p\n", tag, v, inner);
}

/* Push the buffer to the engine exactly as RbxKeyboard does: first the
 * text/cursor sync, then nativePassText. */
static void tb_push(void) {
    if (!t.active || !t.text) return;
    jstring s = (jstring)pbx_obj_new_string(t.text);
    if (t.sync_text)
        t.sync_text(t.env, t.gl_cls, s, (jint)t.cursor);
    commit_at = mono_now() + t.commit_delay;   /* paint once typing pauses */
    if (t.trace) {
        fprintf(stderr, "[text] id=%lld \"%s\" cursor=%zu\n",
                (long long)t.id, t.text, t.cursor);
        dbg_focus("after push");
    }
}

/* showKeyboard runs on the engine's thread (it is a Java call the engine
 * makes), so the initial text is pushed on the loader's next loop tick instead
 * of re-entering the engine from inside that call. */
/* ---- engine -> Java: showKeyboard / hideKeyboard ------------------------ */

void pbx_textinput_show(JNIEnv *env, jobject self, const jvalue *a) {
    (void)self;
    t.env = env;
    t.id = a[0].j;
    t.multiline = a[1].z ? 1 : 0;
    jbyteArray bytes = a[2].l;
    PbxObject *arr = pbx_obj_as(bytes);
    char *text = NULL;
    if (arr && arr->kind == PBXOBJ_ARRAY && arr->data && arr->alen > 0) {
        text = malloc((size_t)arr->alen + 1);
        if (text) {
            memcpy(text, arr->data, (size_t)arr->alen);
            text[arr->alen] = 0;
        }
    }
    t.active = 1;
    t.shift_l = t.shift_r = 0;
    memset(t.consumed, 0, sizeof t.consumed);
    tb_set(text ? text : "");
    free(text);
    pending_push = (t.text && t.text[0]) ? 1 : 0;
    if (t.trace) {
        fprintf(stderr, "[text] showKeyboard id=%lld multiline=%d text=\"%s\"\n",
                (long long)t.id, t.multiline, t.text ? t.text : "");
        dbg_focus("showKeyboard");
    }
}

void pbx_textinput_hide(JNIEnv *env, jobject self, const jvalue *a) {
    (void)env; (void)self; (void)a;
    if (t.trace && t.active)
        fprintf(stderr, "[text] hideKeyboard id=%lld\n", (long long)t.id);
    t.active = 0;
    t.id = 0;
}

int pbx_textinput_active(void) {
    return !t.ime_off && t.active && t.pass_text != NULL;
}

void pbx_textinput_tick(void) {
    if (pending_push) {
        pending_push = 0;
        tb_push();
    }
    if (t.active && commit_at && mono_now() >= commit_at) {
        commit_at = 0;
        jstring s = (jstring)pbx_obj_new_string(t.text ? t.text : "");
        if (t.pass_text) {
            if (t.trace)
                fprintf(stderr, "[text] commit id=%lld \"%s\" cursor=%zu\n",
                        (long long)t.id, t.text ? t.text : "", t.cursor);
            t.pass_text(t.env, t.gl_cls, t.id, s, JNI_TRUE, (jint)t.cursor);
        }
    }
}

/* ---- host keys -> the text buffer -------------------------------------- */

/* Returns 1 if the key belongs to the text field (and therefore must not also
 * be forwarded as a key event). */
int pbx_textinput_key(int down, int scancode) {
    if (!pbx_textinput_active()) return 0;
    if (scancode < 0 || scancode > 127) return 0;

    /* Releases: mirror whatever we did on the way down, so the engine never
     * sees half a pair. */
    if (!down) {
        int c = t.consumed[scancode];
        t.consumed[scancode] = 0;
        if (scancode == 42) { t.shift_l = 0; c = 1; }
        if (scancode == 54) { t.shift_r = 0; c = 1; }
        return c;
    }

    int shift = t.shift_l || t.shift_r;

    if (scancode == 42) { t.shift_l = 1; return 1; }
    if (scancode == 54) { t.shift_r = 1; return 1; }
    if (scancode == 58) { t.caps = !t.caps; return 1; }

    if (scancode == 14) {           /* backspace */
        tb_backspace();
        tb_push();
        return 1;
    }
    if (scancode == 28 || scancode == 96) {   /* enter / kp-enter */
        if (t.return_pressed) t.return_pressed(t.env, t.gl_cls, t.id);
        if (t.multiline) {
            tb_insert("\n", 1);
            tb_push();
        } else {
            tb_push();              /* keep the engine's copy in sync */
        }
        return 1;
    }
    if (scancode == 1) {            /* escape: drop focus, let the engine see it */
        pbx_textinput_hide(t.env, NULL, NULL);
        return 0;
    }

    char c;
    if (is_letter(scancode)) {
        int up = shift ^ t.caps;
        c = up ? shift_of(scancode) : unshift_of(scancode);
    } else {
        c = shift ? shift_of(scancode) : unshift_of(scancode);
    }
    if (!c) return 0;               /* not a text key: let the engine see it */

    tb_insert(&c, 1);
    tb_push();
    t.consumed[scancode] = 1;
    return 1;
}

/* ---- attach ------------------------------------------------------------- */

void pbx_textinput_attach(void *handle) {
    if (!handle) return;
    t.trace = getenv("PBX_TRACE_TEXT") != NULL;
    {
        const char *io = getenv("PBX_TEXT_IME");
        if (io && *io) t.ime_off = atoi(io) == 0;
    }
    t.commit_delay = 1.5;
    {
        const char *cd = getenv("PBX_TEXT_COMMIT_MS");
        if (cd && *cd) t.commit_delay = atof(cd) / 1000.0;
    }
    t.env = pbx_jni_env();
    t.gl_cls = (*t.env)->FindClass(t.env, "com/roblox/engine/jni/NativeGLInterface");

    t.pass_text = (fn_pass_text)dlsym(handle,
        "Java_com_roblox_engine_jni_NativeGLInterface_nativePassText");
    t.sync_text = (fn_sync_text)dlsym(handle,
        "Java_com_roblox_engine_jni_NativeGLInterface_syncTextboxTextAndCursorPosition2");
    t.return_pressed = (fn_return_pressed)dlsym(handle,
        "Java_com_roblox_engine_jni_NativeGLInterface_nativeReturnPressedFromOnScreenKeyboard");

    static const PbxJniImpl impls[] = {
        { "com/roblox/engine/jni/NativeGLJavaInterface", "showKeyboard",
          "(JZ[BLcom/roblox/engine/jni/model/NativeTextBoxInfo;)V",
          PBXRET_VOID, (void *)pbx_textinput_show },
        { "com/roblox/engine/jni/NativeGLJavaInterface", "hideKeyboard",
          "()V", PBXRET_VOID, (void *)pbx_textinput_hide },
    };
    for (size_t i = 0; i < sizeof impls / sizeof impls[0]; i++)
        pbx_jni_register(&impls[i]);

    fprintf(stderr, "[text] IME attached: passText=%p sync=%p return=%p\n",
            (void *)t.pass_text, (void *)t.sync_text, (void *)t.return_pressed);
}
