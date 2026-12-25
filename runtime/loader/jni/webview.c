/* Java-side platform for the engine's WebView protocol.
 *
 * The client's in-app browser pages (server list, purchases, some settings) are
 * not drawn by the engine. They are a *message-bus protocol*: the native
 * WebViewService publishes "open window / mutate window / close window"
 * messages, and the Java platform is expected to host an Android WebView, feed
 * it the URL, and answer "is a webview available?".
 *
 * The Android client wires this up in Java (verified against the APK's dex):
 *
 *   MessageBus.f().p(getProtocolName(), getIsAvailableId(), cb);            // setRequestHandlerRaw
 *   doSubscribeRaw(getMessageId(proto, getOpenWindowId()),   cb, false);
 *   doSubscribeRaw(getMessageId(proto, getMutateWindowId()), cb, false);
 *   doSubscribeRaw(getMessageId(proto, getCloseWindowId()),  cb, false);
 *   initializeAndroidWebViewProtocol();
 *
 * The handlers are plain JSON over the bus: an open-window payload carries the
 * page URL under getUrlKey() (plus title / windowType / searchParams /
 * isVisible / showDomainAsTitle). The is-available reply is
 * {"<getAvailableKey()>":1}.
 *
 * The bus is keyed by getMessageId(protocol, method), not by the method name:
 * subscribing under "openWindow" registers a key the engine never publishes to
 * and every message is dropped without a trace. When the page is done, the Java
 * side publishes {} on getHandleWindowCloseId() so the engine takes its (empty)
 * overlay down and the shell can navigate back.
 *
 * PenguinBlox has no Java, so none of that happens and the page renders blank.
 * This file plays the Java side: the natives above are exported symbols on
 * libroblox.so, so we dlsym and call them directly, register fake-JVM handlers
 * for the callbacks the bus then invokes on us, and hand the URL to the
 * embedded browser (loader/browser.c, the default).
 *
 * The embedded window matters for the login verification challenge: the
 * challenge sets cookies *inside* the WebView, and the app's HTTP client only
 * sees them if the Java side copies them into the engine's CookieJar
 * (nativeSetMultipleCookies). An external browser cannot do that, which is why
 * finishing the challenge there never called back. PBX_WEBVIEW=external keeps
 * the old xdg-open behaviour, "log" only records URLs, "off" disables it.
 *
 * Nothing here patches libroblox; we only drive its public JNI entry points.
 */
#define _GNU_SOURCE
#include "fake_jvm.h"
#include "browser.h"

#include <dlfcn.h>
#include <link.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>

#define WL(...) fprintf(stderr, "[webview] " __VA_ARGS__)

/* ---- engine natives (Java_com_roblox_*), by JNI convention ---- */
typedef jstring (*NoArgStrFn)(JNIEnv *, jclass);
typedef void (*NoArgVoidFn)(JNIEnv *, jclass);
typedef jstring (*GetMessageIdFn)(JNIEnv *, jclass, jstring, jstring);
typedef jobject (*DoSubscribeRawFn)(JNIEnv *, jobject, jstring, jobject, jboolean);
typedef void (*SetRequestHandlerRawFn)(JNIEnv *, jobject, jstring, jstring, jobject);
typedef void (*PublishRawFn)(JNIEnv *, jobject, jstring, jstring);

static GetMessageIdFn g_get_message_id;
static DoSubscribeRawFn g_do_subscribe_raw;
static SetRequestHandlerRawFn g_set_request_handler_raw;
static PublishRawFn g_publish_raw;

static char *g_protocol;      /* getProtocolName()          */
static char *g_url_key;       /* getUrlKey()    -> "url"    */
static char *g_available_key; /* getAvailableKey() -> ...   */
static char *g_open_id, *g_mutate_id, *g_close_id, *g_is_available_id;
static char *g_close_handle_id; /* getHandleWindowCloseId()  */

/* The bus and env captured at boot: the window callbacks arrive on the engine's
 * own threads, so the close report has to reuse the same handles. */
static JNIEnv *g_env;
static jobject g_bus;
static NoArgVoidFn g_init_android;
static int g_late_inited;
static void (*g_sig_fn)(JNIEnv *, jclass, jstring);
static volatile unsigned char *g_flag_a, *g_flag_b;
static unsigned char *g_base;
static uintptr_t g_protocol_getter_offset;

/* Handle on RBX::Subsystem<RBX::IWebViewProtocol> (see pbx_keep_protocol). */
static void *g_protocol_handle;

/* Call `fn` with the AAPCS64 indirect-result register (x8) pointing at `sret`.
 * The engine's subsystem getter returns a handle through x8, not x0. */
static void pbx_call_sret(void *sret, void (*fn)(void)) {
#if defined(__aarch64__)
    register void *a0 __asm__("x0") = sret;
    register void *a1 __asm__("x1") = (void *)fn;
    __asm__ volatile(
        "stp x29, x30, [sp, #-16]!\n"
        "mov x29, sp\n"
        "mov x8, x0\n"
        "mov x9, x1\n"
        "blr x9\n"
        "ldp x29, x30, [sp], #16\n"
        : "+r"(a0), "+r"(a1)
        :
        : "x2", "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11",
          "x12", "x13", "x14", "x15", "x16", "x17", "cc", "memory");
#else
    (void)sret;
    (void)fn;
#endif
}

/* initializeAndroidWebViewProtocol() gets a Subsystem<IWebViewProtocol> handle,
 * fills in the platform object on the WebViewProtocolCore that the subsystem
 * creates lazily, and then releases the handle again. The subsystem only keeps
 * its instance while a handle is alive, so the core - and with it the
 * WebView.handleJavascriptCallback / handleWindowClose bus subscriptions it made
 * in its constructor - is destroyed before the call returns. The app shell's
 * Lua never learns that the challenge finished and stays on its blank overlay.
 *
 * In the Android client some Java object keeps the handle; we have no Java, so
 * grab one here and never release it. That keeps the core (and its platform)
 * alive for the lifetime of the process. */
static void pbx_keep_protocol(void) {
    if (g_protocol_handle || !g_base || !g_protocol_getter_offset) return;
    pbx_call_sret(&g_protocol_handle, (void (*)(void))(g_base + g_protocol_getter_offset));
    WL("holding Subsystem<IWebViewProtocol> handle %p\n", g_protocol_handle);
}

/* ------------------------------------------------------------------ */
/* tiny JSON reader: the bus payloads are engine-produced, and all we  */
/* need is one member at a time - the URL of a window message, the     */
/* placeId of a launch request (launch.c shares the reader). (Nested   */
/* lookups work: the scan matches any `"key":` member, at any depth.)  */
/* ------------------------------------------------------------------ */

static const char *json_skip_ws(const char *p) {
    while (p && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) p++;
    return p;
}

const char *pbx_json_find_value(const char *json, const char *key) {
    if (!json || !key || !*key) return NULL;
    size_t klen = strlen(key);
    for (const char *p = json; (p = strchr(p, '"')) != NULL;) {
        const char *k = p + 1, *e = k;
        while (*e && *e != '"') {
            if (*e == '\\' && e[1]) e++;
            e++;
        }
        if (!*e) return NULL;
        const char *after = json_skip_ws(e + 1);
        if ((size_t)(e - k) == klen && strncmp(k, key, klen) == 0 && *after == ':')
            return json_skip_ws(after + 1);
        p = e + 1;
    }
    return NULL;
}

char *pbx_json_get_string(const char *json, const char *key) {
    const char *v = pbx_json_find_value(json, key);
    if (!v || *v != '"') return NULL;
    v++;
    char *out = calloc(1, strlen(v) + 1);
    if (!out) return NULL;
    size_t n = 0;
    while (*v && *v != '"') {
        if (*v == '\\' && v[1]) {
            v++;
            switch (*v) {
            case 'n': out[n++] = '\n'; break;
            case 't': out[n++] = '\t'; break;
            case 'r': out[n++] = '\r'; break;
            case 'b': out[n++] = '\b'; break;
            case 'f': out[n++] = '\f'; break;
            case 'u': {
                unsigned cp = 0;
                for (int i = 0; i < 4 && v[1]; i++) {
                    v++;
                    char c = *v;
                    cp <<= 4;
                    if (c >= '0' && c <= '9') cp |= (unsigned)(c - '0');
                    else if (c >= 'a' && c <= 'f') cp |= (unsigned)(c - 'a' + 10);
                    else if (c >= 'A' && c <= 'F') cp |= (unsigned)(c - 'A' + 10);
                }
                if (cp < 0x80) {
                    out[n++] = (char)cp;
                } else if (cp < 0x800) {
                    out[n++] = (char)(0xC0 | (cp >> 6));
                    out[n++] = (char)(0x80 | (cp & 0x3F));
                } else {
                    out[n++] = (char)(0xE0 | (cp >> 12));
                    out[n++] = (char)(0x80 | ((cp >> 6) & 0x3F));
                    out[n++] = (char)(0x80 | (cp & 0x3F));
                }
                break;
            }
            default: out[n++] = *v; break;
            }
        } else {
            out[n++] = *v;
        }
        v++;
    }
    return out;
}

/* Number member (the launch payloads carry placeId/userId as numbers). Quoted
 * digits are accepted too - the bus payloads are engine-produced, but the cost
 * of being liberal is one branch. */
long pbx_json_get_long(const char *json, const char *key, long dflt) {
    const char *v = pbx_json_find_value(json, key);
    if (!v) return dflt;
    if (*v == '"') v++;
    if (*v != '-' && (*v < '0' || *v > '9')) return dflt;
    char *end = NULL;
    long r = strtol(v, &end, 10);
    return (end && end != v) ? r : dflt;
}

/* ------------------------------------------------------------------ */
/* handing the page to the host                                        */
/* ------------------------------------------------------------------ */

/* PBX_WEBVIEW: "embedded" (default) opens the page in the in-app WebKitGTK
 * window, "external" hands it to the desktop browser (xdg-open), "log" only
 * records it, "off" disables the platform entirely. Shared with the
 * openNativeOverlay handler in fake_jvm.c. */
int pbx_webview_external(void) {
    const char *m = getenv("PBX_WEBVIEW");
    return !(m && (strcmp(m, "off") == 0 || strcmp(m, "log") == 0));
}

static int webview_embedded(void) {
    const char *m = getenv("PBX_WEBVIEW");
    if (m && (strcmp(m, "external") == 0 || strcmp(m, "log") == 0 ||
              strcmp(m, "off") == 0))
        return 0;
    /* The helper is built next to the loader when WebKitGTK is available; if it
     * is not there, pbx_browser_open falls back to xdg-open for us. */
    return 1;
}

void pbx_webview_open(const char *url) {
    if (!url || !*url) return;
    if (webview_embedded() && pbx_browser_open(url)) return;
    pbx_open_external(url);
}

/* WebViewProtocol.v() tells the engine the page is finished:
 *
 *     publishRaw(getMessageId(getProtocolName(), getHandleWindowCloseId()), {})
 *
 * The engine keeps its (empty, white) webview overlay up until this arrives, so
 * the app would otherwise sit on a blank screen after we hand the URL off. With
 * it, the shell navigates back to whatever the link was on.
 *
 * With the embedded browser this is deferred until our window closes: the user
 * is still on the page (completing the verification challenge), and the shell
 * should not navigate back underneath them. */
void pbx_webview_report_closed(void) {
    if (!g_publish_raw || !g_bus || !g_env || !g_close_handle_id) return;
    if (getenv("PBX_WEBVIEW_KEEP")) {
        WL("leaving the engine's webview overlay up (PBX_WEBVIEW_KEEP)\n");
        return;
    }
    jstring p = (jstring)pbx_obj_new_string(g_protocol);
    jstring m = (jstring)pbx_obj_new_string(g_close_handle_id);
    jstring mid = g_get_message_id ? g_get_message_id(g_env, (jclass)g_bus, p, m) : NULL;
    if (!mid) return;
    char *k = pbx_jstring_dup(mid);
    WL("reporting window closed (messageId=%s)\n", k ? k : "?");
    free(k);
    g_publish_raw(g_env, g_bus, mid, (jstring)pbx_obj_new_string("{}"));
}

/* The bus delivers the open/mutate/close payloads here: one callback class for
 * all three, so classify by shape. An open-window message always carries the
 * URL key (WebViewProtocol$b logs "Attempted to open WebView window with no
 * URL" when it is missing); a close-window message is an empty object. */
static void handle_window_message(const char *json) {
    char *url = pbx_json_get_string(json, g_url_key);
    if (url && *url) {
        char *title = pbx_json_get_string(json, "title");
        WL("open window url=%s%s%s\n", url, title ? " title=" : "", title ? title : "");
        if (pbx_webview_external()) {
            if (webview_embedded()) {
                WL("opening %s in the embedded browser\n", url);
                pbx_webview_open(url);
            } else {
                WL("handing %s to the desktop browser (xdg-open)\n", url);
                pbx_webview_open(url);
                pbx_webview_report_closed();
            }
        } else {
            pbx_webview_report_closed();
        }
        free(title);
    } else if (json && *json) {
        WL("window message: %.300s\n", json);
        /* An empty payload is the engine's close-window message. */
        if (pbx_browser_running()) pbx_browser_close();
    }
    free(url);
}

/* Debug subscription: log every message published on an id (PBX_TRACE_BUS).
 * Used to check that a platform call really lands on the engine bus. */
static void impl_trace_run(JNIEnv *env, jobject self, const jvalue *a) {
    (void)env; (void)self;
    char *json = pbx_jstring_dup((jstring)a[0].l);
    WL("trace: %.400s\n", json ? json : "");
    free(json);
}

static void impl_raw_run(JNIEnv *env, jobject self, const jvalue *a) {
    (void)env;
    (void)self;
    char *json = pbx_jstring_dup((jstring)a[0].l);
    if (json) {
        /* The Play button's launch request reaches this handler whenever the
         * engine resolves `run` on RawCallback (its declared callback type)
         * instead of on our object's own class - see jni/launch.c. Claim it
         * first: a payload with no URL would otherwise read as the engine's
         * close-window message and shut the browser. */
        if (pbx_launch_on_payload(json)) {
            free(json);
            return;
        }
        WL("bus callback: %.400s\n", json);
        handle_window_message(json);
        free(json);
    }
}

/* ---- BrowserService memstorage channel ---------------------------------- */

/* The universal app's in-app browser talks to the shell through MemStorage
 * keys rather than the WebView protocol:
 *
 *   Java -> engine   fire("BrowserService.JavaScriptCallback", <bridge JSON>)
 *   engine -> Java   bind("BrowserService.ExecuteJavaScript", cb)
 *
 * The Java side does exactly this in ii/a (the RBHybridWebView subclass the
 * app uses for browser pages). The second half is how the engine answers a
 * page's callback: it hands us the
 *
 *   Roblox.Hybrid.Bridge.nativeCallback('<id>', <status>, <params>)
 *
 * snippet, which has to be evaluated inside the page. */
typedef void (*MemFireFn)(JNIEnv *, jclass, jstring, jstring);
typedef jobject (*MemBindFn)(JNIEnv *, jclass, jstring, jobject);

static MemFireFn g_mem_fire;
static MemBindFn g_mem_bind;
static jobject g_mem_cb;

static void impl_mem_onitem(JNIEnv *env, jobject self, const jvalue *a) {
    (void)self;
    char *js = pbx_jstring_dup((jstring)a[0].l);
    (void)env;
    if (js && *js) {
        WL("executeJavaScript: %.300s\n", js);
        pbx_browser_eval(js);
    }
    free(js);
}

/* The Java side calls initializeAndroidWebViewProtocol() from the
 * WebViewProtocol constructor. We do the same at boot (the is-available
 * provider is needed from the start) and repeat it on the first app
 * notification: the platform object lives on the core we keep alive, so the
 * second call is a no-op, but it preserves the Android ordering for anything
 * that is only wired once the DataModel exists. */
void pbx_webview_late_init(void) {
    if (g_late_inited || !g_init_android || !g_env) return;
    g_late_inited = 1;
    jobject proto = (jobject)pbx_obj_new("com/roblox/protocols/webview/WebViewProtocol");
    g_init_android(g_env, (jclass)proto);
    WL("initializeAndroidWebViewProtocol (late, DataModel up) ok\n");
    if ((*g_env)->ExceptionCheck(g_env)) {
        WL("exception in late webview init\n");
        (*g_env)->ExceptionClear(g_env);
    }
}

/* Fallback route, selected with PBX_JS_ROUTE=dms: clear the two FFlag bytes
 * that pick the message bus for the duration of one call, so
 * signalJavascriptCallback() hands the string to DataModelServices instead.
 * The bus route is the one Android uses and the one that works now that the
 * WebViewProtocolCore is kept alive, so this is only a debugging aid. */
static void signal_via_datamodel(const char *json) {
    if (!g_sig_fn || !g_flag_a || !g_flag_b || !g_env || !json || !*json) return;
    if (getenv("PBX_TRACE_JS") && g_base) {
        void *(*get_dms)(int) = (void *(*)(int))(g_base + 0x237df6c);
        unsigned char *p = (unsigned char *)get_dms(4);
        WL("datamodel-services=%p +8=%p +16=%p +24=%p\n", (void *)p,
           p ? *(void **)(p + 8) : NULL, p ? *(void **)(p + 16) : NULL,
           p ? *(void **)(p + 24) : NULL);
    }
    unsigned char a = *g_flag_a, b = *g_flag_b;
    *g_flag_a = 0;
    *g_flag_b = 0;
    jclass cls = (jclass)pbx_obj_new("com/roblox/protocols/webview/WebViewProtocol");
    g_sig_fn(g_env, cls, (jstring)pbx_obj_new_string(json));
    *g_flag_a = a;
    *g_flag_b = b;
    if ((*g_env)->ExceptionCheck(g_env)) {
        WL("exception in signalJavascriptCallback (datamodel)\n");
        (*g_env)->ExceptionClear(g_env);
    }
}

/* Debug probe: fire a fixed payload at a fixed time so each channel can be
 * tested without a real page. SPEC is "mem:<json>", "bus:<json>" (bus publish
 * of {"command": <json>}, exactly what the native builds) or "dms:<json>"
 * (DataModelServices route). PBX_JS_PROBE_AT=<seconds> defaults to 13. */
void pbx_webview_probe_tick(void) {
    static int done;
    static double t0;
    if (done) return;
    const char *spec = getenv("PBX_JS_PROBE");
    if (!spec || !*spec) return;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    double now = (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
    const char *ats = getenv("PBX_JS_PROBE_AT");
    double at = ats && *ats ? atof(ats) : 13.0;
    if (t0 == 0) t0 = now;
    if (now - t0 < at) return;
    done = 1;
    const char *colon = strchr(spec, ':');
    if (!colon) { WL("probe: no mode:<json>\n"); return; }
    const char *json = colon + 1;
    if (!strncmp(spec, "mem:", 4)) {
        WL("probe mem fire\n");
        pbx_webview_js_callback(json);
    } else if (!strncmp(spec, "dms:", 4)) {
        WL("probe datamodel\n");
        signal_via_datamodel(json);
    } else if (!strncmp(spec, "self:", 5) && g_mem_bind && g_mem_fire && g_env) {
        /* Loopback: bind and fire the same key. If this does not echo back,
         * MemStorage.fire itself is going somewhere else (different service or
         * DataModel) and no delivery channel can work. */
        jclass cls = (jclass)pbx_obj_new("com/roblox/engine/jni/memstorage/MemStorage");
        jobject cb = (jobject)pbx_obj_new("com/roblox/engine/jni/memstorage/Callback");
        jstring key = (jstring)pbx_obj_new_string("PBXProbe.Channel");
        WL("probe self bind\n");
        jobject conn = g_mem_bind(g_env, cls, key, cb);
        WL("probe self bound conn=%p\n", (void *)conn);
        WL("probe self fire\n");
        g_mem_fire(g_env, cls, key, (jstring)pbx_obj_new_string(json));
        if ((*g_env)->ExceptionCheck(g_env)) {
            WL("exception in probe self fire\n");
            (*g_env)->ExceptionClear(g_env);
        }
    } else if (!strncmp(spec, "all:", 4)) {
        WL("probe all (mem+dms+bus)\n");
        pbx_webview_js_callback(json);
        const char *cl = strchr(spec, ':');
        (void)cl;
        if (g_publish_raw && g_bus && g_env) {
            jstring p = (jstring)pbx_obj_new_string(g_protocol);
            jstring m = (jstring)pbx_obj_new_string("handleJavascriptCallback");
            jstring mid = g_get_message_id ? g_get_message_id(g_env, (jclass)g_bus, p, m) : NULL;
            if (mid) {
                size_t n = strlen(json) + 16;
                char *wrapped = malloc(n);
                if (wrapped) {
                    snprintf(wrapped, n, "{\"command\":%s}", json);
                    g_publish_raw(g_env, g_bus, mid, (jstring)pbx_obj_new_string(wrapped));
                    WL("probe bus published %.200s\n", wrapped);
                    free(wrapped);
                }
            }
        }
    } else if (!strncmp(spec, "sig:", 4) && g_sig_fn && g_env) {
        /* The real native entry point with the shipped flags: this is the
         * branch the Android Java layer takes. Whether our own trace
         * subscription on WebView.handleJavascriptCallback sees anything
         * decides if the native publish works at all. */
        WL("probe native signal (flags a=%d b=%d)\n", g_flag_a ? *g_flag_a : -1,
           g_flag_b ? *g_flag_b : -1);
        jclass cls = (jclass)pbx_obj_new("com/roblox/protocols/webview/WebViewProtocol");
        g_sig_fn(g_env, cls, (jstring)pbx_obj_new_string(json));
        if ((*g_env)->ExceptionCheck(g_env)) {
            WL("exception in probe native signal\n");
            (*g_env)->ExceptionClear(g_env);
        }
        WL("probe native signal returned\n");
    } else if (!strncmp(spec, "bus:", 4) && g_publish_raw && g_bus && g_env) {
        WL("probe bus publish\n");
        jstring p = (jstring)pbx_obj_new_string(g_protocol);
        jstring m = (jstring)pbx_obj_new_string("handleJavascriptCallback");
        jstring mid = g_get_message_id ? g_get_message_id(g_env, (jclass)g_bus, p, m) : NULL;
        if (!mid) { WL("probe: no message id\n"); return; }
        size_t n = strlen(json) + 16;
        char *wrapped = malloc(n);
        if (wrapped) {
            snprintf(wrapped, n, "{\"command\":%s}", json);
            g_publish_raw(g_env, g_bus, mid, (jstring)pbx_obj_new_string(wrapped));
            WL("probe bus published %.200s\n", wrapped);
            free(wrapped);
        }
        if ((*g_env)->ExceptionCheck(g_env)) {
            WL("exception in probe bus publish\n");
            (*g_env)->ExceptionClear(g_env);
        }
    } else {
        WL("probe: unknown mode\n");
    }
}

/* A page callback takes the same route the Android Java layer uses:
 *
 *     WebViewProtocol.u(json) -> native signalJavascriptCallback(json)
 *
 * which (with the shipped FFlag bytes) publishes {"command": <json>} on
 * WebView.handleJavascriptCallback. The engine's WebViewProtocolCore subscribes
 * to that id; keeping a Subsystem<IWebViewProtocol> handle alive (see
 * pbx_keep_protocol) is what makes the delivery reach it. PBX_JS_ROUTE can pin
 * an older channel for debugging: bus (default), dms, mem or all. */
void pbx_webview_js_callback(const char *json) {
    if (!g_env || !json || !*json) {
        WL("no JS callback channel for %.120s\n", "?");
        return;
    }
    const char *route = getenv("PBX_JS_ROUTE");
    if (!route || !*route) route = "bus";

    int bus = !strcmp(route, "bus") || !strcmp(route, "all");
    int mem = !strcmp(route, "mem") || !strcmp(route, "all");
    int dms = !strcmp(route, "dms") || !strcmp(route, "all");

    if (bus && g_sig_fn) {
        jclass cls = (jclass)pbx_obj_new("com/roblox/protocols/webview/WebViewProtocol");
        g_sig_fn(g_env, cls, (jstring)pbx_obj_new_string(json));
        if ((*g_env)->ExceptionCheck(g_env)) {
            WL("exception in signalJavascriptCallback (bus)\n");
            (*g_env)->ExceptionClear(g_env);
        }
        WL("published WebView.handleJavascriptCallback\n");
    }
    if (mem && g_mem_fire) {
        jclass cls = (jclass)pbx_obj_new("com/roblox/engine/jni/memstorage/MemStorage");
        jstring k = (jstring)pbx_obj_new_string("BrowserService.JavaScriptCallback");
        jstring v = (jstring)pbx_obj_new_string(json);
        g_mem_fire(g_env, cls, k, v);
        if ((*g_env)->ExceptionCheck(g_env)) {
            WL("exception in MemStorage.fire\n");
            (*g_env)->ExceptionClear(g_env);
        }
        WL("fired BrowserService.JavaScriptCallback\n");
    }
    if (dms) signal_via_datamodel(json);
}

/* The engine asks "is a webview available?" through a request handler and
 * expects the same reply the Java WebViewProtocol$a builds:
 * {"<availableKey>":1}. Answering yes is what makes the app offer its browser
 * pages at all. */
static jobject impl_request_run(JNIEnv *env, jobject self, const jvalue *a) {
    (void)env;
    (void)self;
    char *req = pbx_jstring_dup((jstring)a[0].l);
    WL("request: %.300s\n", req ? req : "");
    free(req);
    char resp[192];
    snprintf(resp, sizeof resp, "{\"%s\":1}", g_available_key ? g_available_key : "available");
    return (jobject)pbx_obj_new_string(resp);
}

/* ------------------------------------------------------------------ */
/* boot: build the Java-side protocol                                  */
/* ------------------------------------------------------------------ */

static char *call_str(NoArgStrFn fn, JNIEnv *env, jclass cls) {
    if (!fn) return NULL;
    return pbx_jstring_dup(fn(env, cls));
}

/* The bus is keyed by MessageBus.getMessageId(protocol, method), *not* by the
 * bare method name: the Java side does
 *
 *     doSubscribeRaw(getMessageId(getProtocolName(), getOpenWindowId()), cb, false)
 *
 * so subscribing to the method name alone registers a key the publisher never
 * uses and every open-window message is silently dropped. */
static void subscribe(JNIEnv *env, jobject bus, const char *proto, const char *method,
                      jobject cb, jstring *out_key) {
    if (!method || !*method) return;
    jstring p = (jstring)pbx_obj_new_string(proto);
    jstring m = (jstring)pbx_obj_new_string(method);
    jstring mid = g_get_message_id ? g_get_message_id(env, (jclass)bus, p, m) : NULL;
    char *key = mid ? pbx_jstring_dup(mid) : NULL;
    jobject conn = g_do_subscribe_raw(env, bus, mid, cb, JNI_FALSE);
    WL("subscribed %s -> messageId=%s (conn=%p)\n", method,
       key ? key : "(null)", (void *)conn);
    if (out_key) *out_key = mid;
    else free(key);
}

void pbx_webview_init(void *handle) {
    if (!handle) return;
    pbx_browser_attach_engine(handle);

    /* Handlers the bus invokes on callback objects. Registered unconditionally
     * - before the PBX_WEBVIEW=off early return - because dispatch picks the
     * first impl per (class, name, signature) and this is the only place that
     * owns the RawCallback class. The launch subscriber (jni/launch.c) is
     * routed through it too, so the Play button works in every webview mode. */
    static const PbxJniImpl impls[] = {
        {"com/roblox/universalapp/messagebus/MessageBus$a", "run",
         "(Ljava/lang/String;)V", PBXRET_VOID, (void *)impl_raw_run},
        {"com/roblox/universalapp/messagebus/RawCallback", "run",
         "(Ljava/lang/String;)V", PBXRET_VOID, (void *)impl_raw_run},
        {"com/roblox/universalapp/messagebus/MessageBus$b", "run",
         "(Ljava/lang/String;)Ljava/lang/String;", PBXRET_OBJ, (void *)impl_request_run},
        {"com/roblox/universalapp/messagebus/RequestHandlerRaw", "run",
         "(Ljava/lang/String;)Ljava/lang/String;", PBXRET_OBJ, (void *)impl_request_run},
        {"com/roblox/engine/jni/memstorage/Callback", "onItemSet",
         "(Ljava/lang/String;)V", PBXRET_VOID, (void *)impl_mem_onitem},
        {"com/roblox/universalapp/messagebus/RawCallback", "runTrace",
         "(Ljava/lang/String;)V", PBXRET_VOID, (void *)impl_trace_run},
        {"pbx/TraceCallback", "run",
         "(Ljava/lang/String;)V", PBXRET_VOID, (void *)impl_trace_run},
    };
    for (size_t i = 0; i < sizeof impls / sizeof impls[0]; i++)
        pbx_jni_register(&impls[i]);

    /* WebViewProtocol.signalJavascriptCallback() has two implementations,
     * selected by two FFlag bytes baked into this build (true by default):
     * with either set it publishes {"command": <json>} on the message bus
     * (WebView.handleJavascriptCallback); with both clear it submits the
     * callback straight to the DataModel/WebViewService. Leave them alone: the
     * bus is what Android uses, and the subscriber (WebViewProtocolCore) is
     * kept alive below. PBX_JS_ROUTE=dms drives the other route explicitly. */
    {
        struct link_map *lm = NULL;
        g_sig_fn = (void (*)(JNIEnv *, jclass, jstring))dlsym(
            handle,
            "Java_com_roblox_protocols_webview_WebViewProtocol_signalJavascriptCallback");
        if (dlinfo(handle, RTLD_DI_LINKMAP, &lm) == 0 && lm) {
            unsigned char *base = (unsigned char *)lm->l_addr;
            g_base = base;
#if defined(__aarch64__)
            void *init = dlsym(handle, "Java_com_roblox_protocols_webview_WebViewProtocol_initializeAndroidWebViewProtocol");
            uintptr_t offset = init ? (uintptr_t)init - (uintptr_t)base : 0;
            if (offset == 0x2bdc9b4) {
                g_protocol_getter_offset = 0x235be7c;
                g_flag_a = base + 0x6c638a8;
                g_flag_b = base + 0x6c638e0;
            } else if (offset == 0x2263748) {
                g_protocol_getter_offset = 0x209b830;
            } else if (offset == 0x22a4a90) {
                g_protocol_getter_offset = 0x20de470;
            } else {
                WL("unknown engine build; version-specific webview hooks disabled\n");
            }
#endif
        }
    }
    if (getenv("PBX_WEBVIEW") && strcmp(getenv("PBX_WEBVIEW"), "off") == 0) {
        WL("disabled (PBX_WEBVIEW=off)\n");
        return;
    }
    JNIEnv *env = pbx_jni_env();
    if (!env) {
        WL("no JNIEnv; platform disabled\n");
        return;
    }

#define SYM(n) dlsym(handle, "Java_com_roblox_protocols_webview_WebViewProtocol_" n)
    NoArgStrFn get_name = (NoArgStrFn)SYM("getProtocolName");
    NoArgStrFn get_open = (NoArgStrFn)SYM("getOpenWindowId");
    NoArgStrFn get_mutate = (NoArgStrFn)SYM("getMutateWindowId");
    NoArgStrFn get_close = (NoArgStrFn)SYM("getCloseWindowId");
    NoArgStrFn get_isavail = (NoArgStrFn)SYM("getIsAvailableId");
    NoArgStrFn get_closeh = (NoArgStrFn)SYM("getHandleWindowCloseId");
    NoArgStrFn get_urlkey = (NoArgStrFn)SYM("getUrlKey");
    NoArgStrFn get_availkey = (NoArgStrFn)SYM("getAvailableKey");
    NoArgVoidFn init_android = (NoArgVoidFn)SYM("initializeAndroidWebViewProtocol");
#undef SYM
    g_get_message_id = (GetMessageIdFn)dlsym(
        handle, "Java_com_roblox_universalapp_messagebus_MessageBus_getMessageId");
    g_do_subscribe_raw = (DoSubscribeRawFn)dlsym(
        handle, "Java_com_roblox_universalapp_messagebus_MessageBus_doSubscribeRaw");
    g_set_request_handler_raw = (SetRequestHandlerRawFn)dlsym(
        handle, "Java_com_roblox_universalapp_messagebus_MessageBus_setRequestHandlerRaw");
    g_publish_raw = (PublishRawFn)dlsym(
        handle, "Java_com_roblox_universalapp_messagebus_MessageBus_publishRaw");
    g_mem_fire = (MemFireFn)dlsym(
        handle, "Java_com_roblox_engine_jni_memstorage_MemStorage_fire");
    g_mem_bind = (MemBindFn)dlsym(
        handle, "Java_com_roblox_engine_jni_memstorage_MemStorage_bind");

    if (!get_name || !get_open || !g_get_message_id || !g_do_subscribe_raw) {
        WL("protocol natives unavailable; platform disabled\n");
        return;
    }

    jclass proto = (jclass)pbx_obj_new("com/roblox/protocols/webview/WebViewProtocol");
    g_protocol = call_str(get_name, env, proto);
    g_url_key = call_str(get_urlkey, env, proto);
    g_available_key = call_str(get_availkey, env, proto);
    g_open_id = call_str(get_open, env, proto);
    g_mutate_id = call_str(get_mutate, env, proto);
    g_close_id = call_str(get_close, env, proto);
    g_is_available_id = call_str(get_isavail, env, proto);
    g_close_handle_id = call_str(get_closeh, env, proto);

    WL("protocol=%s urlKey=%s availableKey=%s\n", g_protocol ? g_protocol : "?",
       g_url_key ? g_url_key : "?", g_available_key ? g_available_key : "?");
    WL("methods open=%s mutate=%s close=%s isAvailable=%s handleClose=%s\n",
       g_open_id ? g_open_id : "?", g_mutate_id ? g_mutate_id : "?",
       g_close_id ? g_close_id : "?", g_is_available_id ? g_is_available_id : "?",
       g_close_handle_id ? g_close_handle_id : "?");
    if (!g_protocol || !*g_protocol) {
        WL("empty protocol name; platform disabled\n");
        return;
    }

    /* The Java MessageBus is an empty shell - its natives work against the
     * engine's global bus - so a synthesized object is enough to drive them. */
    jobject bus = (jobject)pbx_obj_new("com/roblox/universalapp/messagebus/MessageBus");
    jobject raw_cb = (jobject)pbx_obj_new("com/roblox/universalapp/messagebus/MessageBus$a");
    jobject req_cb = (jobject)pbx_obj_new("com/roblox/universalapp/messagebus/MessageBus$b");
    g_bus = bus;
    g_env = env;

    /* Engine -> page: the app's browser pages bind this key and evaluate what
     * they get (normally the nativeCallback(...) snippet that answers a JS
     * bridge command). */
    if (g_mem_bind) {
        jobject cb = (jobject)pbx_obj_new("com/roblox/engine/jni/memstorage/Callback");
        jobject memcls = (jobject)pbx_obj_new("com/roblox/engine/jni/memstorage/MemStorage");
        jobject conn = g_mem_bind(
            env, (jclass)memcls,
            (jstring)pbx_obj_new_string("BrowserService.ExecuteJavaScript"), cb);
        g_mem_cb = cb;
        WL("bound BrowserService.ExecuteJavaScript (conn=%p)\n", (void *)conn);
    } else {
        WL("MemStorage.bind unavailable; page callbacks have no answer path\n");
    }

    if (g_set_request_handler_raw && g_is_available_id) {
        g_set_request_handler_raw(env, bus, (jstring)pbx_obj_new_string(g_protocol),
                                  (jstring)pbx_obj_new_string(g_is_available_id), req_cb);
        WL("registered is-available responder\n");
    }
    jstring open_key = NULL;
    subscribe(env, bus, g_protocol, g_open_id, raw_cb, &open_key);
    subscribe(env, bus, g_protocol, g_mutate_id, raw_cb, NULL);
    subscribe(env, bus, g_protocol, g_close_id, raw_cb, NULL);

    /* PBX_TRACE_BUS=1: prove that engine->platform and platform->engine
     * messages really land, including the JS callback channel. */
    if (getenv("PBX_TRACE_BUS")) {
        jobject tr = (jobject)pbx_obj_new("pbx/TraceCallback");
        if (g_get_message_id) {
            jstring p = (jstring)pbx_obj_new_string(g_protocol);
            jstring m = (jstring)pbx_obj_new_string("handleJavascriptCallback");
            jstring mid = g_get_message_id(env, (jclass)bus, p, m);
            if (mid) {
                char *k = pbx_jstring_dup(mid);
                WL("tracing %s\n", k ? k : "?");
                free(k);
                g_do_subscribe_raw(env, bus, mid, tr, JNI_FALSE);
            }
        }
    }

    /* Self-test: publish an open-window message on the same key the engine would
     * use and see whether our own subscription receives it. This separates "the
     * platform side is wrong" from "the engine never asked" without needing a
     * UI flow. PBX_WEBVIEW_SELFTEST=1. */
    if (getenv("PBX_WEBVIEW_SELFTEST") && open_key && g_publish_raw) {
        const char *url = "https://www.roblox.com/pbx-selftest";
        char payload[256];
        snprintf(payload, sizeof payload, "{\"%s\":\"%s\",\"title\":\"PBX selftest\"}",
                 g_url_key ? g_url_key : "url", url);
        WL("selftest: publishRaw(url=%s) payload=%.160s\n", url, payload);
        g_publish_raw(env, bus, open_key, (jstring)pbx_obj_new_string(payload));
    }

    g_init_android = init_android;
    /* Hold a subsystem handle *before* the init call: it makes the getter
     * return the instance the init fills in instead of constructing (and then
     * dropping) a throwaway one. */
    pbx_keep_protocol();
    if (init_android) {
        init_android(env, proto);
        WL("initializeAndroidWebViewProtocol ok\n");
    }
    if ((*env)->ExceptionCheck(env)) {
        WL("exception during platform setup\n");
        (*env)->ExceptionClear(env);
    }
}
