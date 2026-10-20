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
#include "fake_jvm.h"
#include "browser.h"

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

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

/* ------------------------------------------------------------------ */
/* tiny JSON reader: the bus payloads are engine-produced, and all we  */
/* need is the string member carrying the URL. (Nested lookups work:   */
/* the scan matches any `"key":` member, at any depth.)                */
/* ------------------------------------------------------------------ */

static const char *json_skip_ws(const char *p) {
    while (p && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) p++;
    return p;
}

static const char *json_find_value(const char *json, const char *key) {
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

static char *json_get_string(const char *json, const char *key) {
    const char *v = json_find_value(json, key);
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
    char *url = json_get_string(json, g_url_key);
    if (url && *url) {
        char *title = json_get_string(json, "title");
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

static void impl_raw_run(JNIEnv *env, jobject self, const jvalue *a) {
    (void)env;
    (void)self;
    char *json = pbx_jstring_dup((jstring)a[0].l);
    if (json) {
        WL("bus callback: %.400s\n", json);
        handle_window_message(json);
        free(json);
    }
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
    if (getenv("PBX_WEBVIEW") && strcmp(getenv("PBX_WEBVIEW"), "off") == 0) {
        WL("disabled (PBX_WEBVIEW=off)\n");
        return;
    }
    JNIEnv *env = pbx_jni_env();
    if (!env) {
        WL("no JNIEnv; platform disabled\n");
        return;
    }

    /* Handlers the bus will invoke on the objects we register below. */
    static const PbxJniImpl impls[] = {
        {"com/roblox/universalapp/messagebus/MessageBus$a", "run",
         "(Ljava/lang/String;)V", PBXRET_VOID, (void *)impl_raw_run},
        {"com/roblox/universalapp/messagebus/RawCallback", "run",
         "(Ljava/lang/String;)V", PBXRET_VOID, (void *)impl_raw_run},
        {"com/roblox/universalapp/messagebus/MessageBus$b", "run",
         "(Ljava/lang/String;)Ljava/lang/String;", PBXRET_OBJ, (void *)impl_request_run},
        {"com/roblox/universalapp/messagebus/RequestHandlerRaw", "run",
         "(Ljava/lang/String;)Ljava/lang/String;", PBXRET_OBJ, (void *)impl_request_run},
    };
    for (size_t i = 0; i < sizeof impls / sizeof impls[0]; i++)
        pbx_jni_register(&impls[i]);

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

    if (g_set_request_handler_raw && g_is_available_id) {
        g_set_request_handler_raw(env, bus, (jstring)pbx_obj_new_string(g_protocol),
                                  (jstring)pbx_obj_new_string(g_is_available_id), req_cb);
        WL("registered is-available responder\n");
    }
    jstring open_key = NULL;
    subscribe(env, bus, g_protocol, g_open_id, raw_cb, &open_key);
    subscribe(env, bus, g_protocol, g_mutate_id, raw_cb, NULL);
    subscribe(env, bus, g_protocol, g_close_id, raw_cb, NULL);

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

    if (init_android) {
        init_android(env, proto);
        WL("initializeAndroidWebViewProtocol ok\n");
    }
    if ((*env)->ExceptionCheck(env)) {
        WL("exception during platform setup\n");
        (*env)->ExceptionClear(env);
    }
}
