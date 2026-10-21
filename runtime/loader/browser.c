/* Embedded browser plumbing (loader side).
 *
 * The Android client's in-app pages and the login verification challenge are
 * WebViews; the Java layer hosts one and shares its cookie store with the app's
 * HTTP client. The loader therefore spawns `pbx-browser` (a GTK4/WebKitGTK
 * window, see runtime/browser/main.c) and talks to it over a socketpair:
 *
 *   READY / NAV <url> / COOKIES <url> <list> / DONE <url>
 *
 * Cookies are the important part: finishing the challenge sets session cookies
 * inside the browser, and the engine only sees a successful login once those
 * cookies reach its CookieJar. The Java side does that with
 * NativeSettingsInterface.nativeSetMultipleCookies(url, "a=b; c=d"), so we call
 * the same native at runtime, and persist .ROBLOSECURITY for the next boot.
 *
 * If the helper is missing (or PBX_WEBVIEW=external) the loader falls back to
 * handing the URL to the desktop browser with xdg-open. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/prctl.h>
#include <time.h>
#include <unistd.h>

#include "browser.h"
#include "fake_jvm.h"

#define BL(...) fprintf(stderr, "[browser] " __VA_ARGS__)

static int g_fd = -1;
static pid_t g_pid;
static pthread_t g_reader;
static volatile int g_running;
static void *g_engine;
static char g_last_url[4096];
static time_t g_opened_at;
static long g_opened_frac;

/* Engine calls must happen on the loader's main thread: MessageBus.getMessageId
 * (and the rest of the JNI surface) is not safe from our reader thread, and
 * calling it there took a fatal signal inside libroblox. The reader only queues
 * work; the main loop drains it through pbx_browser_tick(). */
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static char *g_pend_cookie_url;
static char *g_pend_cookie_list;
static int g_pend_close;
static double g_autoclose_at;   /* monotonic deadline for a finished challenge */
/* JS callbacks to hand to the engine, in arrival order: the challenge page
 * sends several in a burst (page-loaded, parsed, initialized, completed) and
 * dropping any of them breaks the shell's state machine. */
#define SIGQ 64
typedef struct { char *s; int mem; } PbxSignal;
static PbxSignal g_sigq[SIGQ];
static int g_sigq_head, g_sigq_count;
static char g_cb_name[256];

static void queue_signal(const char *s, int mem) {
    if (!s) return;
    pthread_mutex_lock(&g_lock);
    if (g_sigq_count == SIGQ) {
        free(g_sigq[g_sigq_head].s);
        g_sigq[g_sigq_head].s = NULL;
        g_sigq_head = (g_sigq_head + 1) % SIGQ;
        g_sigq_count--;
    }
    g_sigq[(g_sigq_head + g_sigq_count) % SIGQ].s = strdup(s);
    g_sigq[(g_sigq_head + g_sigq_count) % SIGQ].mem = mem;
    g_sigq_count++;
    pthread_mutex_unlock(&g_lock);
}

void pbx_browser_attach_engine(void *handle) { g_engine = handle; }

int pbx_browser_running(void) { return g_running; }

/* Hand a URL to the desktop's handler. Used for the xdg-open fallback and for
 * schemes the page cannot navigate (roblox://, mailto:, …). */
void pbx_open_external(const char *url) {
    if (!url || !*url) return;
    pid_t pid = fork();
    if (pid == 0) {
        execlp("xdg-open", "xdg-open", url, (char *)NULL);
        _exit(127);
    }
}

static char *app_dir_binary(void) {
    char exe[4096];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
    if (n <= 0) return NULL;
    exe[n] = 0;
    char *slash = strrchr(exe, '/');
    if (!slash) return NULL;
    *slash = 0;
    char *out = malloc(strlen(exe) + 32);
    if (!out) return NULL;
    sprintf(out, "%s/pbx-browser", exe);
    return out;
}

static char *browser_binary(void) {
    const char *env = getenv("PBX_BROWSER_BIN");
    if (env && *env) return strdup(env);
    char *p = app_dir_binary();
    if (p && access(p, X_OK) == 0) return p;
    free(p);
    const char *fallback = getenv("PBX_ROOT");
    if (fallback && *fallback) {
        char buf[4096];
        snprintf(buf, sizeof buf, "%s/workspace/bin/pbx-browser", fallback);
        if (access(buf, X_OK) == 0) return strdup(buf);
    }
    return NULL;
}

/* ---- cookies -> engine -------------------------------------------------- */

typedef void (*SetMultiFn)(JNIEnv *, jclass, jstring, jstring);

static void persist_roblosecurity(const char *list) {
    const char *p = list ? strstr(list, ".ROBLOSECURITY=") : NULL;
    if (!p) return;
    p += strlen(".ROBLOSECURITY=");
    const char *end = strchr(p, ';');
    size_t n = end ? (size_t)(end - p) : strlen(p);
    if (!n) return;
    const char *root = getenv("PBX_ROOT");
    if (!root || !*root) return;
    char dir[4096], path[4200];
    snprintf(dir, sizeof dir, "%s/workspace/data/auth", root);
    snprintf(path, sizeof path, "%s/roblosecurity.txt", dir);
    mkdir(dir, 0755);
    FILE *f = fopen(path, "wb");
    if (!f) {
        BL("cannot persist session cookie to %s\n", path);
        return;
    }
    fwrite(p, 1, n, f);
    fputc('\n', f);
    fclose(f);
    chmod(path, 0600);
    BL("session cookie updated (%zu bytes) -> %s\n", n, path);
}

static void push_cookies(const char *url, const char *list) {
    if (!list || !*list || !g_engine) return;
    SetMultiFn setmulti = (SetMultiFn)dlsym(
        g_engine,
        "Java_com_roblox_engine_jni_NativeSettingsInterface_nativeSetMultipleCookies");
    JNIEnv *env = pbx_jni_env();
    if (!setmulti || !env) {
        BL("cannot push cookies (setmulti=%p env=%p)\n", (void *)setmulti, (void *)env);
        return;
    }
    jclass cls = (*env)->FindClass(env, "com/roblox/engine/jni/NativeSettingsInterface");
    if (!cls) return;
    setmulti(env, cls, (*env)->NewStringUTF(env, url && *url ? url : "https://www.roblox.com"),
             (*env)->NewStringUTF(env, list));
    if ((*env)->ExceptionCheck(env)) {
        BL("exception in nativeSetMultipleCookies\n");
        (*env)->ExceptionClear(env);
    }
    /* Names only: values are session material. */
    char names[512];
    size_t n = 0;
    names[0] = 0;
    for (const char *p = list; *p;) {
        const char *eq = strchr(p, '=');
        const char *end = strchr(p, ';');
        size_t len = (eq ? (size_t)(eq - p) : (end ? (size_t)(end - p) : strlen(p)));
        if (len && n + len + 2 < sizeof names) {
            if (n) names[n++] = ' ';
            memcpy(names + n, p, len);
            n += len;
            names[n] = 0;
        }
        if (!end) break;
        p = end + 1;
        while (*p == ' ') p++;
    }
    BL("pushed %zuB of cookies into the engine jar: %s\n", strlen(list), names);
}

/* ---- socket reader ------------------------------------------------------ */

static void handle_line(char *line) {
    while (*line == ' ' || *line == '\t') line++;
    if (strncmp(line, "NAV ", 4) == 0) {
        snprintf(g_last_url, sizeof g_last_url, "%s", line + 4);
        BL("nav %s\n", line + 4);
        /* The login challenge page runs its proof of work, then replaces its
         * URL with the bare challenge path (no query). On Android that
         * navigation is the WebView client's "done" signal: it closes the
         * WebView and the shell retries. Do the same, giving the page a moment
         * to settle first. */
        if (strstr(line + 4, "roblox.com/challenge/") && !strchr(line + 4, '?')) {
            /* PBX_BROWSER_AUTOCLOSE=<s> overrides the delay; 0 keeps the window
             * open (the completion callback is the real signal, and closing the
             * window also tells the engine to take its overlay down). */
            const char *ac = getenv("PBX_BROWSER_AUTOCLOSE");
            double delay = ac ? atof(ac) : 1.5;
            if (delay > 0) {
                BL("challenge submitted; closing the window in %.1fs\n", delay);
                struct timespec ts;
                clock_gettime(CLOCK_MONOTONIC, &ts);
                pthread_mutex_lock(&g_lock);
                g_autoclose_at = (double)ts.tv_sec + (double)ts.tv_nsec / 1e9 + delay;
                pthread_mutex_unlock(&g_lock);
            }
        }
    } else if (strncmp(line, "COOKIES ", 8) == 0) {
        char *url = line + 8;
        char *sp = strchr(url, ' ');
        if (!sp) return;
        *sp = 0;
        char *list = sp + 1;
        BL("cookies for %s: %zuB\n", url, strlen(list));
        pthread_mutex_lock(&g_lock);
        free(g_pend_cookie_url);
        free(g_pend_cookie_list);
        g_pend_cookie_url = strdup(url);
        g_pend_cookie_list = strdup(list);
        pthread_mutex_unlock(&g_lock);
    } else if (strncmp(line, "CALLBACK ", 9) == 0) {
        /* <kind>:<payload> -- the page's hybrid signal. */
        char *cmd = line + 9;
        if (strncmp(cmd, "bridge:", 7) == 0) {
            /* The Android hybrid bridge command, verbatim. The app's WebView
             * client hands this JSON to the engine through the BrowserService
             * memstorage channel (Java_com_roblox_engine_jni_memstorage_
             * MemStorage_fire("BrowserService.JavaScriptCallback", json)),
             * which is the route the universal app's browser pages listen on. */
            BL("bridge command %s\n", cmd + 7);
            queue_signal(cmd + 7, 1);
            return;
        }
        size_t skip = 0;
        if (strncmp(cmd, "feature:", 8) == 0) skip = 8;
        else if (strncmp(cmd, "input:", 6) == 0) skip = 6;
        else if (strncmp(cmd, "click:", 6) == 0) skip = 6;
        const char *rest = cmd + skip;
        const char *colon = strchr(rest, ':');
        size_t nlen = colon ? (size_t)(colon - rest) : strlen(rest);
        if (nlen >= sizeof g_cb_name) nlen = sizeof g_cb_name - 1;
        memcpy(g_cb_name, rest, nlen);
        g_cb_name[nlen] = 0;
        BL("page callback '%s' (data %s)\n", g_cb_name,
           colon ? colon + 1 : "(none)");
        if (g_cb_name[0]) {
            queue_signal(g_cb_name, 0);
            if (strcmp(g_cb_name, "challengeCompleted") == 0) {
                struct timespec ts;
                clock_gettime(CLOCK_MONOTONIC, &ts);
                pthread_mutex_lock(&g_lock);
                g_autoclose_at = (double)ts.tv_sec + (double)ts.tv_nsec / 1e9 + 1.0;
                pthread_mutex_unlock(&g_lock);
            }
        }
    } else if (strncmp(line, "EXTERNAL ", 9) == 0) {
        /* A scheme the page cannot handle (roblox://, mailto:, …): let the
         * desktop decide, through its xdg-open handler. */
        BL("external url -> xdg-open: %s\n", line + 9);
        pbx_open_external(line + 9);
    } else if (strncmp(line, "DONE", 4) == 0) {
        BL("window closed%s%s\n", line[4] ? " at " : "", line[4] ? line + 5 : "");
        g_running = 0;
        /* The engine call happens on the main thread (pbx_browser_tick). */
        pthread_mutex_lock(&g_lock);
        g_pend_close = 1;
        pthread_mutex_unlock(&g_lock);
    } else if (strcmp(line, "READY") == 0) {
        g_running = 1;
    } else if (*line) {
        BL("helper: %s\n", line);
    }
}

static void *reader_main(void *arg) {
    (void)arg;
    char buf[16384];
    size_t used = 0;
    for (;;) {
        ssize_t n = read(g_fd, buf + used, sizeof buf - used - 1);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            break;
        }
        used += (size_t)n;
        buf[used] = 0;
        char *start = buf;
        for (char *nl; (nl = strchr(start, '\n')) != NULL;) {
            *nl = 0;
            handle_line(start);
            start = nl + 1;
        }
        used = strlen(start);
        if (start != buf) memmove(buf, start, used + 1);
        if (used >= sizeof buf - 1) used = 0;
    }
    g_running = 0;
    if (g_pid > 0) {
        int st = 0;
        waitpid(g_pid, &st, 0);
        g_pid = 0;
    }
    BL("helper connection closed\n");
    return NULL;
}

/* ---- main-thread drain -------------------------------------------------- */

/* Tell the engine a WebView JavaScript callback fired. This is the native the
 * Java WebView client calls from its injected shim when the page's hidden
 * feature-callback inputs fire; on Android it is what completes the login
 * challenge (and can arrive as "challenge-completed" long before the window
 * closes). */
static void signal_js_callback(const char *name) {
    if (!g_engine || !name || !*name) return;
    typedef void (*SigFn)(JNIEnv *, jclass, jstring);
    SigFn fn = (SigFn)dlsym(
        g_engine,
        "Java_com_roblox_protocols_webview_WebViewProtocol_signalJavascriptCallback");
    JNIEnv *env = pbx_jni_env();
    if (!fn || !env) {
        BL("cannot signal JS callback '%s' (fn=%p env=%p)\n", name,
           (void *)fn, (void *)env);
        return;
    }
    jclass cls = (*env)->FindClass(env, "com/roblox/protocols/webview/WebViewProtocol");
    if (!cls) {
        BL("cannot signal JS callback '%s': no class\n", name);
        return;
    }
    fn(env, cls, (*env)->NewStringUTF(env, name));
    if ((*env)->ExceptionCheck(env)) {
        BL("exception in signalJavascriptCallback\n");
        (*env)->ExceptionClear(env);
    }
    BL("signalled JS callback '%s'\n", name);
}

void pbx_browser_tick(void) {
    char *url = NULL, *list = NULL;
    PbxSignal sigs[SIGQ];
    int nsigs = 0, close = 0;
    double autoclose_at = 0;
    pthread_mutex_lock(&g_lock);
    url = g_pend_cookie_url;
    list = g_pend_cookie_list;
    g_pend_cookie_url = g_pend_cookie_list = NULL;
    close = g_pend_close;
    g_pend_close = 0;
    autoclose_at = g_autoclose_at;
    while (nsigs < SIGQ && g_sigq_count > 0) {
        sigs[nsigs++] = g_sigq[g_sigq_head];
        g_sigq[g_sigq_head].s = NULL;
        g_sigq_head = (g_sigq_head + 1) % SIGQ;
        g_sigq_count--;
    }
    pthread_mutex_unlock(&g_lock);

    for (int i = 0; i < nsigs; i++) {
        if (sigs[i].mem) pbx_webview_js_callback(sigs[i].s);
        else signal_js_callback(sigs[i].s);
        free(sigs[i].s);
    }

    if (autoclose_at > 0) {
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        double now = (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
        if (now >= autoclose_at) {
            pthread_mutex_lock(&g_lock);
            g_autoclose_at = 0;
            pthread_mutex_unlock(&g_lock);
            BL("challenge finished; closing the embedded window\n");
            pbx_browser_close();
        }
    }

    if (list) {
        persist_roblosecurity(list);
        push_cookies(url, list);
    }
    free(url);
    free(list);
    if (close) {
        /* The user is done with the page: let the engine take its overlay down
         * and the shell retry (with the cookies pushed above). */
        pbx_webview_report_closed();
    }

    /* PBX_BROWSER_CLOSE_AFTER=<seconds>: self-test hook that closes the window
     * for us (the real path is the user clicking the close button). */
    static double close_after = -2.0;
    if (close_after == -2.0) {
        const char *ca = getenv("PBX_BROWSER_CLOSE_AFTER");
        close_after = (ca && *ca) ? atof(ca) : -1.0;
    }
    if (close_after > 0 && g_running && g_opened_at > 0) {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        double el = (double)(now.tv_sec - g_opened_at) +
                    (double)(now.tv_nsec - g_opened_frac) / 1e9;
        if (el >= close_after) {
            BL("PBX_BROWSER_CLOSE_AFTER: closing the window\n");
            pbx_browser_close();
        }
    }
}

/* ---- API ---------------------------------------------------------------- */

int pbx_browser_open(const char *url) {
    if (!url || !*url) return 0;
    char *bin = browser_binary();
    if (!bin) {
        BL("pbx-browser not found; falling back to xdg-open\n");
        return 0;
    }
    if (g_running) {
        pbx_browser_navigate(url);
        free(bin);
        return 1;
    }

    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) {
        BL("socketpair: %s\n", strerror(errno));
        free(bin);
        return 0;
    }
    pid_t pid = fork();
    if (pid == 0) {
        /* Do not outlive the loader: a stray browser window after the game
         * exits is confusing, and the loader shuts down with _exit(). */
        prctl(PR_SET_PDEATHSIG, SIGTERM);
        if (getppid() == 1) _exit(0);
        dup2(sv[1], 3);
        close(sv[0]);
        close(sv[1]);
        execl(bin, "pbx-browser", "--fd", "3", "--url", url, (char *)NULL);
        _exit(127);
    }
    if (pid < 0) {
        BL("fork: %s\n", strerror(errno));
        close(sv[0]);
        close(sv[1]);
        free(bin);
        return 0;
    }
    free(bin);
    close(sv[1]);
    g_fd = sv[0];
    g_pid = pid;
    g_running = 1;
    {
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        g_opened_at = ts.tv_sec;
        g_opened_frac = ts.tv_nsec;
    }
    snprintf(g_last_url, sizeof g_last_url, "%s", url);
    if (pthread_create(&g_reader, NULL, reader_main, NULL) != 0) {
        BL("cannot start reader thread\n");
        close(g_fd);
        g_fd = -1;
        g_running = 0;
        return 0;
    }
    pthread_detach(g_reader);
    BL("opened embedded window for %s (pid %d)\n", url, (int)pid);
    return 1;
}

void pbx_browser_navigate(const char *url) {
    if (!url || !*url) return;
    if (g_fd < 0) {
        pbx_browser_open(url);
        return;
    }
    char line[4200];
    int n = snprintf(line, sizeof line, "NAV %s\n", url);
    if (n > 0) {
        ssize_t w = send(g_fd, line, (size_t)n, MSG_NOSIGNAL);
        (void)w;
    }
    BL("navigate -> %s\n", url);
}

void pbx_browser_close(void) {
    if (g_fd >= 0 && g_running) {
        const char *msg = "CLOSE\n";
        ssize_t w = send(g_fd, msg, strlen(msg), MSG_NOSIGNAL);
        (void)w;
    }
    g_running = 0;
}

/* Run JavaScript in the helper's page. The protocol is line based, so fold
 * newlines into spaces; the snippets we get are one-liners anyway. */
void pbx_browser_eval(const char *js) {
    if (!js || !*js || g_fd < 0 || !g_running) return;
    size_t n = strlen(js);
    char *line = malloc(n + 8);
    if (!line) return;
    memcpy(line, "JS ", 3);
    for (size_t i = 0; i < n; i++)
        line[3 + i] = (js[i] == '\n' || js[i] == '\r') ? ' ' : js[i];
    line[3 + n] = '\n';
    line[4 + n] = 0;
    ssize_t w = send(g_fd, line, n + 4, MSG_NOSIGNAL);
    (void)w;
    BL("evaluating in page: %.200s\n", js);
    free(line);
}

void pbx_browser_shutdown(void) {
    pbx_browser_close();
    if (g_fd >= 0) {
        close(g_fd);
        g_fd = -1;
    }
    if (g_pid > 0) {
        kill(g_pid, SIGTERM);
        g_pid = 0;
    }
}
