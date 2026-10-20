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
    BL("pushed %zuB of cookies into the engine jar\n", strlen(list));
}

/* ---- socket reader ------------------------------------------------------ */

static void handle_line(char *line) {
    while (*line == ' ' || *line == '\t') line++;
    if (strncmp(line, "NAV ", 4) == 0) {
        snprintf(g_last_url, sizeof g_last_url, "%s", line + 4);
        BL("nav %s\n", line + 4);
    } else if (strncmp(line, "COOKIES ", 8) == 0) {
        char *url = line + 8;
        char *sp = strchr(url, ' ');
        if (!sp) return;
        *sp = 0;
        char *list = sp + 1;
        BL("cookies for %s: %zuB\n", url, strlen(list));
        persist_roblosecurity(list);
        push_cookies(url, list);
    } else if (strncmp(line, "EXTERNAL ", 9) == 0) {
        /* A scheme the page cannot handle (roblox://, mailto:, …): let the
         * desktop decide, through its xdg-open handler. */
        BL("external url -> xdg-open: %s\n", line + 9);
        pbx_open_external(line + 9);
    } else if (strncmp(line, "DONE", 4) == 0) {
        BL("window closed%s%s\n", line[4] ? " at " : "", line[4] ? line + 5 : "");
        g_running = 0;
        /* The user is done with the page: let the engine take its overlay down
         * and the shell navigate back (it re-checks auth with the cookies we
         * pushed while the page was open). */
        pbx_webview_report_closed();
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
        ssize_t w = write(g_fd, line, (size_t)n);
        (void)w;
    }
    BL("navigate -> %s\n", url);
}

void pbx_browser_close(void) {
    if (g_fd >= 0) {
        const char *msg = "CLOSE\n";
        ssize_t w = write(g_fd, msg, strlen(msg));
        (void)w;
    }
    g_running = 0;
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
