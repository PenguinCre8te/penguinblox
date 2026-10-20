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

static void on_load_changed(WebKitWebView *view, WebKitLoadEvent ev, gpointer data) {
    (void)data;
    if (ev == WEBKIT_LOAD_FINISHED) {
        const char *uri = webkit_web_view_get_uri(view);
        send_line("NAV %s", uri ? uri : "");
        report_cookies();
    }
}

static void on_uri_changed(GObject *obj, GParamSpec *ps, gpointer data) {
    (void)obj; (void)ps; (void)data;
    const char *uri = webkit_web_view_get_uri(WEBKIT_WEB_VIEW(g_view));
    if (uri && *uri) send_line("NAV %s", uri);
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

/* ---- loader -> browser -------------------------------------------------- */

static gboolean on_socket_input(GIOChannel *ch, GIOCondition cond, gpointer data) {
    (void)data;
    if (cond & (G_IO_HUP | G_IO_ERR)) {
        gtk_window_destroy(GTK_WINDOW(g_window));
        return FALSE;
    }
    gchar *line = NULL;
    gsize len = 0;
    GError *err = NULL;
    while (g_io_channel_read_line(ch, &line, &len, NULL, &err) == G_IO_STATUS_NORMAL) {
        if (line) {
            g_strchomp(line);
            if (g_str_has_prefix(line, "NAV ") && g_view)
                webkit_web_view_load_uri(WEBKIT_WEB_VIEW(g_view), line + 4);
            else if (g_strcmp0(line, "CLOSE") == 0)
                gtk_window_destroy(GTK_WINDOW(g_window));
            g_free(line);
            line = NULL;
        }
    }
    if (err) g_clear_error(&err);
    return TRUE;
}

static void activate(GtkApplication *app, gpointer data) {
    (void)data;
    g_window = gtk_application_window_new(app);
    gtk_window_set_title(GTK_WINDOW(g_window), "PenguinBlox");
    gtk_window_set_default_size(GTK_WINDOW(g_window), 980, 760);
    g_signal_connect(g_window, "close-request", G_CALLBACK(on_close_request), NULL);

    g_view = webkit_web_view_new();
    webkit_web_view_set_settings(
        WEBKIT_WEB_VIEW(g_view),
        webkit_settings_new_with_settings("enable-developer-extras", TRUE,
                                          "javascript-can-open-windows-automatically",
                                          TRUE, NULL));
    g_signal_connect(g_view, "load-changed", G_CALLBACK(on_load_changed), NULL);
    g_signal_connect(g_view, "notify::uri", G_CALLBACK(on_uri_changed), NULL);
    g_signal_connect(g_view, "decide-policy", G_CALLBACK(on_decide_policy), NULL);
    g_signal_connect(g_view, "create", G_CALLBACK(on_create), NULL);
    gtk_window_set_child(GTK_WINDOW(g_window), g_view);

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
