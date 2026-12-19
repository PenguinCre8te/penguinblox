/* Fake JavaVM/JNIEnv: enough of the JNI tables for libroblox.so to run
 * without a JVM. Object model + registry in stubs.c, tables in fake_jvm.c. */
#pragma once
#include <jni.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- object model ---- */
typedef enum {
    PBXOBJ_CLASS,
    PBXOBJ_STRING,
    PBXOBJ_OBJ,
    PBXOBJ_ARRAY,
    PBXOBJ_THROWABLE,
} PbxObjKind;

struct PbxFieldId;
struct PbxFieldVal;

typedef struct PbxObject {
    PbxObjKind kind;
    char *cls;        /* internal slash name; for arrays "[X" style */
    int grefs;
    char *utf8;       /* PBXOBJ_STRING */
    size_t utf8_len;
    void *data;       /* PBXOBJ_ARRAY element storage */
    jsize alen;
    char akind;       /* array component: Z B C S I J F D */
    struct PbxFieldVal *fields;  /* instance fields the engine stored */
    struct PbxObject *next;
} PbxObject;

/* Instance-field slot. The engine builds Java parameter objects (notably
 * NativeTextBoxInfo) with NewObject + Set*Field and expects the Java side to
 * read the values back, so the setters have to actually store. */
typedef struct PbxFieldVal {
    struct PbxFieldId *id;
    union {
        jboolean z; jbyte b; jchar c; jshort s; jint i;
        jlong j; jfloat f; jdouble d; jobject l;
    } v;
    struct PbxFieldVal *next;
} PbxFieldVal;

PbxFieldVal *pbx_obj_field(PbxObject *o, struct PbxFieldId *id, int create);
/* Value lookups by field name (used to read NativeTextBoxInfo). */
int pbx_obj_field_int(jobject o, const char *name, jint *out);
int pbx_obj_field_float(jobject o, const char *name, jfloat *out);
int pbx_obj_field_bool(jobject o, const char *name, jboolean *out);
int pbx_obj_field_long(jobject o, const char *name, jlong *out);
jstring pbx_obj_field_string(jobject o, const char *name);

PbxObject *pbx_obj_class_find(const char *cls);      /* create-or-get singleton */
PbxObject *pbx_obj_new_string(const char *utf8);
PbxObject *pbx_obj_new(const char *cls);
PbxObject *pbx_obj_new_array(char akind, jsize n);
PbxObject *pbx_obj_as(jobject o);                    /* NULL if not ours */
const char *pbx_obj_classname(jobject o);            /* NULL for NULL */
char *pbx_jstring_dup(jstring s);                    /* malloc'd UTF-8 copy ("" for NULL) */
void pbx_obj_dump_stats(void);

/* ---- method/field registry ---- */
typedef enum {
    PBXRET_VOID, PBXRET_OBJ, PBXRET_BOOL, PBXRET_BYTE, PBXRET_CHAR,
    PBXRET_SHORT, PBXRET_INT, PBXRET_LONG, PBXRET_FLOAT, PBXRET_DOUBLE,
} PbxRetKind;

typedef void        (*PbxHVoid)(JNIEnv *, jobject, const jvalue *);
typedef jobject     (*PbxHObj)(JNIEnv *, jobject, const jvalue *);
typedef jboolean    (*PbxHZ)(JNIEnv *, jobject, const jvalue *);
typedef jbyte       (*PbxHB)(JNIEnv *, jobject, const jvalue *);
typedef jchar       (*PbxHC)(JNIEnv *, jobject, const jvalue *);
typedef jshort      (*PbxHS)(JNIEnv *, jobject, const jvalue *);
typedef jint        (*PbxHI)(JNIEnv *, jobject, const jvalue *);
typedef jlong       (*PbxHJ)(JNIEnv *, jobject, const jvalue *);
typedef jfloat      (*PbxHF)(JNIEnv *, jobject, const jvalue *);
typedef jdouble     (*PbxHD)(JNIEnv *, jobject, const jvalue *);

typedef struct {
    const char *cls;
    const char *name;
    const char *sig;
    PbxRetKind ret;
    void *fn;
} PbxJniImpl;

void pbx_jni_register(const PbxJniImpl *impl);
const PbxJniImpl *pbx_jni_find(const char *cls, const char *name, const char *sig);

typedef struct PbxMethodId {
    char *cls, *name, *sig;
    PbxRetKind ret;
    char n_args;       /* decoded argument count */
    char arg_types[16];/* JNI letters per arg (V not included) */
    const PbxJniImpl *impl;
    int logged;
    struct PbxMethodId *next;
} PbxMethodId;

typedef struct PbxFieldId {
    char *cls, *name, *sig;
    int is_static;
    int logged;
    struct PbxFieldId *next;
} PbxFieldId;

PbxMethodId *pbx_method_get(const char *cls, const char *name, const char *sig);
PbxFieldId *pbx_field_get(const char *cls, const char *name, const char *sig, int is_static);

/* static field values (Build.* etc.) */
bool pbx_static_field_int(const char *cls, const char *name, jint *out);
bool pbx_static_field_obj(const char *cls, const char *name, jobject *out, JNIEnv *env);

/* instance-field values for Java param objects (see app_bridge.c) */
int pbx_known_field_int(PbxFieldId *f, jint *out);
int pbx_known_field_float(PbxFieldId *f, jfloat *out);
int pbx_known_field_bool(PbxFieldId *f, jboolean *out);
jobject pbx_known_field_obj(JNIEnv *env, PbxFieldId *f);

/* ---- game join (join.c) ----
 * StartGameParams fields the loader fills in for `./pbx join <placeId>`; the
 * engine reads them off the (fake) Java params object it is handed. */
int pbx_join_field_obj(JNIEnv *env, PbxFieldId *f, jobject *out);
int pbx_join_field_long(PbxFieldId *f, jlong *out);
int pbx_join_field_int(PbxFieldId *f, jint *out);
int pbx_join_field_bool(PbxFieldId *f, jboolean *out);
int pbx_join_armed(void);
int pbx_join_start(void *handle);

/* A join request from the app shell (the Play button's launch message, see
 * launch.c) or from the in-app browser (a `roblox://experiences/start?...`
 * deep link, browser.c). The loader starts the game as soon as one arrives. */
typedef struct PbxJoinRequest {
    long place_id;
    long universe_id;
    long user_id;
    char game_instance_id[128];
    char game_join_context[1024];
    char join_attempt_id[128];
    char join_attempt_origin[64];
    char launch_data[256];
    char access_code[64];
    char link_code[64];
    char reserved_code[128];
} PbxJoinRequest;

int pbx_join_start_request(void *handle, const PbxJoinRequest *req);
void pbx_join_register(void);
jobject pbx_app_surface(void);

/* bootstrap.c: remember the libroblox handle at dlopen so engine-thread
 * callbacks (fake_jvm.c's gameDidLeave) can queue work, and replay the
 * PauseGame + app-surface handoff the Android framework would do after a
 * game tears down (drained from the loader's main loop). */
void pbx_bootstrap_set_lib(void *handle);
void pbx_bootstrap_game_did_leave(void);
int pbx_bootstrap_game_did_leave_tick(void);

/* The app shell's Play button (launch.c): subscribe to the launch message the
 * Java ExperienceProtocol would have received, and queue its payload as a join
 * request. pbx_launch_on_payload() is the entry point webview.c's RawCallback
 * handler forwards to; it returns 1 when it claims the payload. */
void pbx_launch_init(void *handle);

/* Audio output: the org.fmod.AudioDevice half of the engine's audio path,
 * backed by PulseAudio (audio.c). Register the fake methods before boot. */
void pbx_audio_init(void);

int pbx_launch_take(PbxJoinRequest *out);
int pbx_launch_on_payload(const char *json);

/* Tiny JSON reader over the engine's bus payloads (webview.c), shared with
 * launch.c. String members are malloc'd; nested lookups work. */
const char *pbx_json_find_value(const char *json, const char *key);
char *pbx_json_get_string(const char *json, const char *key);
long pbx_json_get_long(const char *json, const char *key, long dflt);

/* ---- native method registry (RegisterNatives + bootstrap dlsym) ---- */
typedef struct PbxNative {
    char *cls, *name, *sig;
    void *fn;
    struct PbxNative *next;
} PbxNative;

void pbx_native_register(const char *cls, const char *name, const char *sig, void *fn);
void *pbx_native_find(const char *cls, const char *name, const char *sig);
void pbx_native_dump(void);

/* ---- VM ---- */
void pbx_jni_init(JavaVM **out_vm, JNIEnv **out_env);
JNIEnv *pbx_jni_env(void);
JavaVM *pbx_jni_vm(void);
void pbx_jni_report(void);
void pbx_jni_register_impl(const PbxJniImpl *impl);
void pbx_jni_note_unimpl(void);

/* app-bridge / activity Java API (impls registered in app_bridge.c) */
void pbx_app_params_register(void);

/* Session cookies for a URL: the seeded .ROBLOSECURITY / PBX_COOKIES list plus
 * the browser tracker id (bootstrap.c). Returns a malloc'd "k=v; k2=v2" list
 * or NULL; the caller must not log or keep it longer than needed. */
char *pbx_session_cookies(void);

/* fast-flag glue: notify the engine its flag system is ready (flags.c) */
void pbx_flags_mark_loaded(void *handle);
void pbx_debug_poke(void *handle);
void pbx_debug_dump_cats(void *handle);
void pbx_debug_poke_flag(void *handle);

/* Java-side platform for the engine's WebView message-bus protocol
 * (webview.c) - server list, purchases and other in-app browser pages. */
void pbx_webview_init(void *handle);
void pbx_linking_attach(void *handle);
void pbx_linking_home_ready(void);
int pbx_linking_open(const char *url);

/* The "open it in the host browser" half of the WebView platform, shared with
 * the openNativeOverlay handler. PBX_WEBVIEW=embedded|external|log|off selects
 * it (embedded is the in-app WebKitGTK window, see browser.h). */
int pbx_webview_external(void);
void pbx_webview_open(const char *url);
/* Tell the engine the page is finished (WebViewProtocol's window-closed
 * message). Deferred until the embedded browser window closes. */
void pbx_webview_report_closed(void);

/* Deliver a JavaScript bridge command (the JSON the page handed to the
 * Android hybrid bridge) to the engine, through the channel the app's browser
 * pages listen on. Must run on the loader's main thread. */
void pbx_webview_js_callback(const char *json);
void pbx_webview_probe_tick(void);

/* Re-run the WebView platform handshake now that the DataModel exists (the app
 * calls it from the WebViewProtocol constructor, which happens after boot). */
void pbx_webview_late_init(void);

/* Device profile (app_bridge.c): PBX_PLATFORM=desktop|mobile. The engine asks
 * the platform whether it is a touch device; that answer is what makes the
 * universal app pick its mobile UI. */
int pbx_desktop_profile(void);
float pbx_default_dpi_scale(void);

/* TextBox input (textinput.c): on Android the engine's TextBoxes are driven by
 * the Java IME, not by key events — showKeyboard()/nativePassText. The loader
 * plays the IME; input.c routes keys through pbx_textinput_key() while a box
 * has focus. */
void pbx_textinput_attach(void *handle);
int pbx_textinput_active(void);
int pbx_textinput_key(int down, int scancode);
void pbx_textinput_tick(void);

/* generic unimplemented vtable slot */
int64_t pbx_jni_unimpl(void);

#ifdef __cplusplus
}
#endif
