/* pbx-browser: the in-app browser window.
 *
 * The Android client's in-app pages (server list, purchases, and the login
 * verification challenge) are WebViews: the Java layer hosts an android.webkit
 * WebView and shares its cookie store with the app's HTTP client. PenguinBlox
 * has no Java, so it has to provide that browser.
 *
 * This helper is a tiny WebKitGTK window. It runs as a separate process because
 * the loader's main loop is a Wayland/EGL client with its own event loop, and
 * GTK wants to own the main loop of whatever process it lives in. The loader
 * spawns it with a socketpair fd and talks a line protocol over it:
 *
 *   browser -> loader   READY
 *                       NAV <url>            every committed navigation
 *                       COOKIES <url> <list> the WebView's cookies, as
 *                                            CookieManager.getCookie() would
 *                                            return them ("a=b; c=d")
 *                       DONE <url>           window closed by the user
 *
 *   loader -> browser   NAV <url>            navigate the open window
 *                       CLOSE                close it (engine closed the page)
 *
 * Cookies matter most: completing the verification challenge sets session
 * cookies inside the browser, and the engine's HTTP client only sees the login
 * succeed once those cookies are pushed into its CookieJar
 * (NativeSettingsInterface.nativeSetMultipleCookies). */
#include <gtk/gtk.h>
#include <webkit/webkit.h>
#include <libsoup/soup.h>
#include <jsc/jsc.h>

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int g_fd = -1;
static GtkWidget *g_window;
static GtkWidget *g_view;
static char *g_start_url;

static void send_line(const char *fmt, ...) {
    if (g_fd < 0) return;
    char buf[8192];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf - 2, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (n > (int)sizeof buf - 3) n = (int)sizeof buf - 3;
    buf[n++] = '\n';
    size_t off = 0;
    while (off < (size_t)n) {
        ssize_t w = write(g_fd, buf + off, (size_t)n - off);
        if (w <= 0) {
            if (errno == EINTR) continue;
            break;
        }
        off += (size_t)w;
    }
}

/* ---- cookies ----------------------------------------------------------- */

static char *cookies_for_soup_result(GObject *src, GAsyncResult *res) {
    GError *err = NULL;
    GList *list = webkit_cookie_manager_get_cookies_finish(
        WEBKIT_COOKIE_MANAGER(src), res, &err);
    if (err) {
        g_clear_error(&err);
        return NULL;
    }
    GString *out = g_string_new(NULL);
    for (GList *l = list; l; l = l->next) {
        SoupCookie *c = l->data;
        const char *name = soup_cookie_get_name(c);
        const char *value = soup_cookie_get_value(c);
        if (!name || !value) continue;
        if (out->len) g_string_append(out, "; ");
        g_string_append_printf(out, "%s=%s", name, value);
    }
    g_list_free_full(list, (GDestroyNotify)soup_cookie_free);
    return g_string_free(out, FALSE);
}

static void cookies_done(GObject *src, GAsyncResult *res, gpointer data) {
    (void)data;
    char *ck = cookies_for_soup_result(src, res);
    if (ck) {
        if (*ck) send_line("COOKIES https://www.roblox.com %s", ck);
        g_free(ck);
    }
}

/* Seed the WebKit jar from $PBX_BROWSER_COOKIES ("k=v; k2=v2"): the loader
 * builds it from the app's boot session plus the engine's CookieJar, so pages
 * opened from the shell (server list, purchases, ...) start signed in instead
 * of showing a login form. All Roblox cookies are scoped to .roblox.com. */
static void seed_cookies(void) {
    const char *list = getenv("PBX_BROWSER_COOKIES");
    if (!list || !*list) return;
    WebKitNetworkSession *session =
        webkit_web_view_get_network_session(WEBKIT_WEB_VIEW(g_view));
    WebKitCookieManager *cm = webkit_network_session_get_cookie_manager(session);
    char *copy = g_strdup(list);
    int n = 0;
    for (char *save = NULL, *tok = strtok_r(copy, ";", &save); tok;
         tok = strtok_r(NULL, ";", &save)) {
        while (*tok == ' ' || *tok == '\t') tok++;
        char *eq = strchr(tok, '=');
        if (!eq || eq == tok) continue;
        *eq = 0;
        SoupCookie *c = soup_cookie_new(tok, eq + 1, ".roblox.com", "/", -1);
        if (!c) continue;
        soup_cookie_set_secure(c, TRUE);
        soup_cookie_set_http_only(c, TRUE);
        webkit_cookie_manager_add_cookie(cm, c, NULL, NULL, NULL);
        soup_cookie_free(c);
        n++;
    }
    g_free(copy);
    fprintf(stderr, "[pbx-browser] seeded %d cookie(s) from the app session\n", n);
}

static void report_cookies(void) {
    WebKitNetworkSession *session =
        webkit_web_view_get_network_session(WEBKIT_WEB_VIEW(g_view));
    WebKitCookieManager *cm = webkit_network_session_get_cookie_manager(session);
    /* Both hosts the shell talks to; the engine merges what it gets. */
    webkit_cookie_manager_get_cookies(cm, "https://www.roblox.com/", NULL,
                                      cookies_done, NULL);
    webkit_cookie_manager_get_cookies(cm, "https://apis.roblox.com/", NULL,
                                      cookies_done, NULL);
}

/* ---- view signals ------------------------------------------------------ */

/* ---- host shim for the page's hybrid bridge ------------------------------ */

/* Roblox web pages talk to a native shell through the "RobloxHybridV2" bundle.
 * That bundle picks its transport from the user agent: a UA containing both
 * "hybrid" and "android" makes it use Bridge/Android, which is just
 *
 *   window.__globalRobloxAndroidBridge__.executeRoblox(JSON.stringify(
 *       {moduleID, functionName, params, callbackID}))
 *
 * On Android that object is added by the app's WebView (see tk/d in the APK:
 * addJavascriptInterface(..., "__globalRobloxAndroidBridge__")). We define the
 * same object here and forward every command to the engine, which is what
 * WebViewProtocol.signalJavascriptCallback() does with it on device.
 *
 * Older/other hybrids do not use the JS bridge at all: they "click" hidden
 * <input class="navigate-to-feature-callback" id="challenge-completed">. Keep
 * watching those as a fallback. */
static WebKitUserContentManager *g_ucm;

static const char *CALLBACK_SHIM =
    "(function(){"
    "  function post(m){ try { window.webkit.messageHandlers.pbx.postMessage(m); } catch (e) {} }"
    "  window.__globalRobloxAndroidBridge__ = {"
    "    executeRoblox: function(json){ post('bridge:' + json); },"
    "    postMessage: function(json){ post('bridge:' + json); }"
    "  };"
    "  document.addEventListener('callbackInputChanged', function(e){"
    "    var t = e.target;"
    "    if (t && t.classList && t.classList.contains('navigate-to-feature-callback'))"
    "      post('input:' + (t.id || '') + ':' + (t.value || ''));"
    "  }, true);"
    "  document.addEventListener('click', function(e){"
    "    for (var t = e.target; t && t !== document; t = t.parentNode) {"
    "      if (t.classList && t.classList.contains('navigate-to-feature-callback')) {"
    "        post('click:' + (t.id || '')); break;"
    "      }"
    "    }"
    "  }, true);"
    "})();";

static void on_script_message(WebKitUserContentManager *m, JSCValue *value,
                              gpointer data) {
    (void)m; (void)data;
    if (!jsc_value_is_string(value)) return;
    char *s = jsc_value_to_string(value);
    fprintf(stderr, "[pbx-browser] page callback %s\n", s ? s : "");
    if (s) send_line("CALLBACK %s", s);
    g_free(s);
}

static void install_callback_shim(WebKitWebView *view) {
    g_ucm = webkit_web_view_get_user_content_manager(view);
    webkit_user_content_manager_register_script_message_handler(g_ucm, "pbx", NULL);
    g_signal_connect(g_ucm, "script-message-received::pbx",
                     G_CALLBACK(on_script_message), NULL);
    webkit_user_content_manager_add_script(
        g_ucm, webkit_user_script_new(CALLBACK_SHIM,
                                      WEBKIT_USER_CONTENT_INJECT_ALL_FRAMES,
                                      WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_START,
                                      NULL, NULL));
}

/* ---- page snapshots (PBX_BROWSER_SNAPSHOT=<dir>) ------------------------ */

/* Pictures of what the page actually shows, one per finished navigation. The
 * login challenge is a page we cannot script, so screenshots are how we tell
 * "verifying you're not a bot" from "done" or "failed". */
static void snapshot_done(GObject *src, GAsyncResult *res, gpointer data) {
    (void)data;
    GError *err = NULL;
    GdkTexture *tex = webkit_web_view_get_snapshot_finish(
        WEBKIT_WEB_VIEW(src), res, &err);
    if (!tex) {
        if (err) {
            fprintf(stderr, "[pbx-browser] snapshot failed: %s\n", err->message);
            g_clear_error(&err);
        }
        return;
    }
    const char *dir = getenv("PBX_BROWSER_SNAPSHOT");
    static int n;
    char path[1200];
    snprintf(path, sizeof path, "%s/page%02d-%lld.png", dir, n++,
             (long long)(g_get_real_time() / 1000000));
    gboolean ok = gdk_texture_save_to_png(tex, path);
    fprintf(stderr, "[pbx-browser] snapshot %s (%s)\n", path, ok ? "ok" : "failed");
    g_object_unref(tex);
}

static void snapshot_page(void);

/* ---- page source (PBX_BROWSER_DUMP_DOM=<dir>) --------------------------- */

/* The challenge page's own script says how it reports back (a JS bridge call, a
 * deep link, a form post). Dumping the DOM at the "done" state is how we read
 * that contract instead of guessing it. */
static void dom_done(GObject *src, GAsyncResult *res, gpointer data) {
    (void)data;
    GError *err = NULL;
    JSCValue *v = webkit_web_view_evaluate_javascript_finish(
        WEBKIT_WEB_VIEW(src), res, &err);
    if (!v) {
        if (err) {
            fprintf(stderr, "[pbx-browser] DOM dump failed: %s\n", err->message);
            g_clear_error(&err);
        }
        return;
    }
    if (jsc_value_is_string(v)) {
        char *s = jsc_value_to_string(v);
        const char *dir = getenv("PBX_BROWSER_DUMP_DOM");
        static int n;
        char path[1200];
        snprintf(path, sizeof path, "%s/dom%02d.html", dir, n++);
        FILE *f = fopen(path, "wb");
        if (f) {
            fwrite(s, 1, strlen(s), f);
            fclose(f);
            fprintf(stderr, "[pbx-browser] DOM %s (%zuB)\n", path, strlen(s));
        }
        g_free(s);
    }
    g_object_unref(v);
}

static void dump_dom(void) {
    const char *dir = getenv("PBX_BROWSER_DUMP_DOM");
    if (!dir || !*dir) return;
    webkit_web_view_evaluate_javascript(
        WEBKIT_WEB_VIEW(g_view), "document.documentElement.outerHTML", -1,
        NULL, NULL, NULL, dom_done, NULL);
}

/* The challenge page finishes loading long before its proof-of-work does, so
 * take a second look a few seconds later (it is the state that matters). */
static gboolean snapshot_later(gpointer data) {
    (void)data;
    snapshot_page();
    dump_dom();
    return G_SOURCE_REMOVE;
}

static void snapshot_page(void) {
    const char *dir = getenv("PBX_BROWSER_SNAPSHOT");
    if (!dir || !*dir) return;
    webkit_web_view_get_snapshot(WEBKIT_WEB_VIEW(g_view),
                                 WEBKIT_SNAPSHOT_REGION_VISIBLE,
                                 WEBKIT_SNAPSHOT_OPTIONS_NONE, NULL,
                                 snapshot_done, NULL);
}

static void on_load_changed(WebKitWebView *view, WebKitLoadEvent ev, gpointer data) {
    (void)data;
    const char *uri = webkit_web_view_get_uri(view);
    const char *tag = ev == WEBKIT_LOAD_STARTED ? "start" :
                      ev == WEBKIT_LOAD_REDIRECTED ? "redirect" :
                      ev == WEBKIT_LOAD_COMMITTED ? "commit" : "finish";
    fprintf(stderr, "[pbx-browser] %s %s\n", tag, uri ? uri : "");
    if (ev == WEBKIT_LOAD_FINISHED) {
        send_line("NAV %s", uri ? uri : "");
        report_cookies();
        snapshot_page();
        g_timeout_add_seconds(4, snapshot_later, NULL);
    }
}

static gboolean on_load_failed(WebKitWebView *view, WebKitLoadEvent ev,
                               const char *uri, GError *error, gpointer data) {
    (void)view; (void)ev; (void)data;
    fprintf(stderr, "[pbx-browser] failed %s: %s\n", uri ? uri : "", error->message);
    return FALSE;
}

static void on_uri_changed(GObject *obj, GParamSpec *ps, gpointer data) {
    (void)obj; (void)ps; (void)data;
    static char last[4096];
    const char *uri = webkit_web_view_get_uri(WEBKIT_WEB_VIEW(g_view));
    if (!uri || !*uri || g_strcmp0(uri, last) == 0) return;
    snprintf(last, sizeof last, "%s", uri);
    send_line("NAV %s", uri);
    dump_dom();
    snapshot_page();
}

static gboolean on_decide_policy(WebKitWebView *view, WebKitPolicyDecision *dec,
                                WebKitPolicyDecisionType type, gpointer data) {
    (void)view; (void)data;
    if (type != WEBKIT_POLICY_DECISION_TYPE_NAVIGATION_ACTION) return FALSE;
    WebKitNavigationAction *act =
        webkit_navigation_policy_decision_get_navigation_action(
            WEBKIT_NAVIGATION_POLICY_DECISION(dec));
    WebKitURIRequest *req = webkit_navigation_action_get_request(act);
    const char *uri = req ? webkit_uri_request_get_uri(req) : NULL;
    if (uri && (g_str_has_prefix(uri, "roblox://") ||
                g_str_has_prefix(uri, "rbx://") ||
                g_str_has_prefix(uri, "penguinblox://"))) {
        /* A deep link belongs to the app (or the desktop), not the page. */
        send_line("EXTERNAL %s", uri);
        webkit_policy_decision_ignore(dec);
        return TRUE;
    }
    return FALSE;
}

/* window.open()/target=_blank: keep everything in this one window, otherwise
 * the challenge can wander off into a window we do not track. */
static WebKitWebView *on_create(WebKitWebView *view, WebKitNavigationAction *act,
                                gpointer data) {
    (void)data;
    WebKitURIRequest *req = webkit_navigation_action_get_request(act);
    const char *uri = req ? webkit_uri_request_get_uri(req) : NULL;
    if (uri && *uri) {
        if (g_view == (GtkWidget *)view) webkit_web_view_load_uri(WEBKIT_WEB_VIEW(g_view), uri);
    }
    return NULL;
}

static gboolean on_close_request(GtkWindow *win, gpointer data) {
    (void)win; (void)data;
    const char *uri = g_view ? webkit_web_view_get_uri(WEBKIT_WEB_VIEW(g_view)) : "";
    send_line("DONE %s", uri ? uri : "");
    gtk_window_destroy(GTK_WINDOW(g_window));
    return TRUE;
}

static void js_done(GObject *src, GAsyncResult *res, gpointer data);

/* ---- loader -> browser -------------------------------------------------- */

/* The channel is binary (WebKit's own fds share this process), so read raw
 * bytes and split lines here rather than relying on g_io_channel_read_line. */
static gboolean on_socket_input(GIOChannel *ch, GIOCondition cond, gpointer data) {
    (void)ch; (void)data;
    static char buf[8192];
    static size_t used;

    if (cond & (G_IO_HUP | G_IO_ERR)) {
        if (g_window) gtk_window_destroy(GTK_WINDOW(g_window));
        return FALSE;
    }
    ssize_t n = read(g_fd, buf + used, sizeof buf - used - 1);
    if (n <= 0) return TRUE;
    used += (size_t)n;
    buf[used] = 0;
    char *start = buf;
    for (char *nl; (nl = strchr(start, '\n')) != NULL;) {
        *nl = 0;
        if (g_str_has_prefix(start, "NAV ") && g_view)
            webkit_web_view_load_uri(WEBKIT_WEB_VIEW(g_view), start + 4);
        else if (g_str_has_prefix(start, "JS ") && g_view)
            webkit_web_view_evaluate_javascript(WEBKIT_WEB_VIEW(g_view), start + 3,
                                                -1, NULL, NULL, NULL, js_done, NULL);
        else if (g_strcmp0(start, "CLOSE") == 0 && g_window)
            gtk_window_close(GTK_WINDOW(g_window));
        start = nl + 1;
    }
    used = strlen(start);
    if (start != buf) memmove(buf, start, used + 1);
    return TRUE;
}

/* Log the result of an injected snippet (the `./pbx eval` debug aid). */
static void js_done(GObject *src, GAsyncResult *res, gpointer data) {
    (void)data;
    GError *err = NULL;
    JSCValue *v = webkit_web_view_evaluate_javascript_finish(
        WEBKIT_WEB_VIEW(src), res, &err);
    if (err) {
        fprintf(stderr, "[pbx-browser] eval failed: %s\n", err->message);
        g_error_free(err);
        return;
    }
    if (v) {
        char *s = jsc_value_to_string(v);
        fprintf(stderr, "[pbx-browser] eval: %.800s\n", s ? s : "(null)");
        g_free(s);
        g_object_unref(v);
    }
}

static void activate(GtkApplication *app, gpointer data) {
    (void)data;
    g_window = gtk_application_window_new(app);
    gtk_window_set_title(GTK_WINDOW(g_window), "PenguinBlox");
    gtk_window_set_default_size(GTK_WINDOW(g_window), 980, 760);
    g_signal_connect(g_window, "close-request", G_CALLBACK(on_close_request), NULL);

    g_view = webkit_web_view_new();
    install_callback_shim(WEBKIT_WEB_VIEW(g_view));
    WebKitSettings *settings = webkit_settings_new_with_settings(
        "enable-developer-extras", TRUE,
        "javascript-can-open-windows-automatically", TRUE, NULL);
    /* The RobloxHybridV2 bundle attached to the login/challenge pages picks its
     * transport from the user agent: it only defines window.Roblox.Hybrid when
     * the UA contains "hybrid" and "android". Without that the challenge page
     * has no way to report completion (it falls back to hidden inputs that the
     * app's Java WebView client - not the page - is supposed to read). */
    const char *ua = getenv("PBX_BROWSER_UA");
    if (!ua || !*ua)
        ua = "Mozilla/5.0 (2048MB; 900x600; 900x600; 320x320; PenguinBlox; "
             "Roblox/Android/2.742.1059; Phone) Phone (KHTML, like Gecko)  "
             "ROBLOX Android App Android 13 2.742.1059 Hybrid()  "
             "2.742.1059 RobloxApp/2.742.1059 (Android 13; 2.742.1059)";
    webkit_settings_set_user_agent(settings, ua);
    webkit_web_view_set_settings(WEBKIT_WEB_VIEW(g_view), settings);
    g_object_unref(settings);
    g_signal_connect(g_view, "load-changed", G_CALLBACK(on_load_changed), NULL);
    g_signal_connect(g_view, "load-failed", G_CALLBACK(on_load_failed), NULL);
    g_signal_connect(g_view, "notify::uri", G_CALLBACK(on_uri_changed), NULL);
    g_signal_connect(g_view, "decide-policy", G_CALLBACK(on_decide_policy), NULL);
    g_signal_connect(g_view, "create", G_CALLBACK(on_create), NULL);
    gtk_window_set_child(GTK_WINDOW(g_window), g_view);

    /* Share the app's session before the first request. */
    seed_cookies();

    /* Drop the engine's topmost/always-on-top hint: this is a normal window. */
    gtk_window_present(GTK_WINDOW(g_window));
    if (g_start_url && *g_start_url)
        webkit_web_view_load_uri(WEBKIT_WEB_VIEW(g_view), g_start_url);

    if (g_fd >= 0) {
        GIOChannel *ch = g_io_channel_unix_new(g_fd);
        g_io_channel_set_encoding(ch, NULL, NULL);
        g_io_add_watch(ch, G_IO_IN | G_IO_HUP | G_IO_ERR, on_socket_input, NULL);
    }
    send_line("READY");
}

int main(int argc, char **argv) {
    const char *url = NULL;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--fd") && i + 1 < argc) g_fd = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--url") && i + 1 < argc) url = argv[++i];
    }
    if (g_fd < 0) {
        fprintf(stderr, "pbx-browser: --fd is required\n");
        return 2;
    }
    g_start_url = g_strdup(url ? url : "about:blank");

    GtkApplication *app = gtk_application_new("com.penguinblox.browser",
                                              G_APPLICATION_DEFAULT_FLAGS);
    g_signal_connect(app, "activate", G_CALLBACK(activate), NULL);
    int rc = g_application_run(G_APPLICATION(app), 1, argv);
    g_object_unref(app);
    g_free(g_start_url);
    return rc;
}
