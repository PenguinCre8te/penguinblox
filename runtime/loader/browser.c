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
#include <ctype.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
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
/* A `roblox://experiences/start?...` deep link from the page (server-list
 * Join). Parsed on the reader thread, consumed on the loader's main thread. */
static PbxJoinRequest g_pend_join;
static int g_join_pending;
/* Server-list and friend joins navigate the page to a games/start URL that
 * carries the chosen instance; the roblox:// deep link the page hands over
 * next often does not. Remember the navigation (reader thread only) and merge
 * it into that deep link. */
static PbxJoinRequest g_start_link;
static int g_start_link_valid;
static double g_start_link_at;
/* A games/start navigation starts the join itself after a short grace period
 * so the page's richer deep link (if any) can replace the request first.
 * Zero means "no deadline". */
static double g_join_not_before;
/* The join request already handed to the engine, to drop the duplicate that
 * the same page produces moments later. */
static PbxJoinRequest g_last_join;
static double g_last_join_at;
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

/* ---- cookies -> browser ------------------------------------------------- */

/* The Java WebView shares the app's cookie store, so a page opened from the
 * shell (e.g. the server list) starts out signed in. Our helper is a separate
 * process with its own WebKit jar, so hand it the same cookies: the boot
 * session from pbx_session_cookies() plus whatever the engine's CookieJar has
 * accumulated for the URL (after a login the jar is the newest copy). The
 * helper seeds its jar from $PBX_BROWSER_COOKIES before the first load.
 *
 * Everything here runs on the loader's main thread: the JNI surface is not safe
 * from the reader thread, and the env var is set right before fork() so the
 * child inherits a snapshot (no setenv in the forked child). */
typedef struct {
    char **v;
    int n, cap;
} CookieList;

static void cookies_put(CookieList *l, const char *pair, size_t len) {
    while (len && (*pair == ' ' || *pair == '\t')) { pair++; len--; }
    while (len && (pair[len - 1] == ' ' || pair[len - 1] == '\t')) len--;
    const char *eq = memchr(pair, '=', len);
    if (!eq || eq == pair) return;
    size_t nlen = (size_t)(eq - pair);
    for (int i = 0; i < l->n; i++) {
        if (strlen(l->v[i]) > nlen && l->v[i][nlen] == '=' &&
            strncmp(l->v[i], pair, nlen) == 0) {
            free(l->v[i]);                 /* the jar wins over the boot copy */
            l->v[i] = strndup(pair, len);
            return;
        }
    }
    if (l->n == l->cap) {
        l->cap = l->cap ? l->cap * 2 : 16;
        l->v = (char **)realloc(l->v, sizeof(char *) * (size_t)l->cap);
    }
    l->v[l->n++] = strndup(pair, len);
}

static void cookies_add_list(CookieList *l, const char *list) {
    if (!list) return;
    const char *p = list;
    while (*p) {
        const char *end = strchr(p, ';');
        size_t len = end ? (size_t)(end - p) : strlen(p);
        cookies_put(l, p, len);
        if (!end) break;
        p = end + 1;
    }
}

/* The engine's nativeGetCookiesForDomain returns a Netscape cookie file, not
 * "k=v" pairs: one cookie per line, tab separated
 *
 *   domain  tailmatch  path  secure  expiry  name  value
 *
 * (HttpOnly cookies use a "#HttpOnly_" domain prefix). WebKit wants name/value,
 * so convert; the last field is the cookie value. */
static void cookies_add_jar(CookieList *l, const char *jar) {
    if (!jar) return;
    const char *p = jar;
    while (*p) {
        const char *eol = strchr(p, '\n');
        size_t len = eol ? (size_t)(eol - p) : strlen(p);
        char line[8192];
        if (len >= sizeof line) len = sizeof line - 1;
        memcpy(line, p, len);
        line[len] = 0;
        char *f[7];
        int nf = 0;
        char *sp = line;
        while (nf < 7) {
            f[nf++] = sp;
            char *tab = strchr(sp, '\t');
            if (!tab) break;
            *tab = 0;
            sp = tab + 1;
        }
        if (nf == 7 && f[5][0]) {
            char pair[8192];
            snprintf(pair, sizeof pair, "%s=%s", f[5], f[6]);
            cookies_put(l, pair, strlen(pair));
        }
        if (!eol) break;
        p = eol + 1;
    }
}

static char *cookie_value(const char *list, const char *want) {
    if (!list) return NULL;
    if (strchr(list, '\t')) {              /* Netscape file from the engine jar */
        const char *p = list;
        while (*p) {
            const char *eol = strchr(p, '\n');
            size_t len = eol ? (size_t)(eol - p) : strlen(p);
            char line[8192];
            if (len >= sizeof line) len = sizeof line - 1;
            memcpy(line, p, len);
            line[len] = 0;
            char *f[7];
            int nf = 0;
            char *sp = line;
            while (nf < 7) {
                f[nf++] = sp;
                char *tab = strchr(sp, '\t');
                if (!tab) break;
                *tab = 0;
                sp = tab + 1;
            }
            if (nf == 7 && strcmp(f[5], want) == 0) return strdup(f[6]);
            if (!eol) break;
            p = eol + 1;
        }
        return NULL;
    }
    char needle[160];
    snprintf(needle, sizeof needle, "%s=", want);
    const char *p = list;
    while (*p) {
        while (*p == ' ' || *p == ';') p++;
        if (!strncmp(p, needle, strlen(needle))) {
            p += strlen(needle);
            const char *end = strchr(p, ';');
            size_t n = end ? (size_t)(end - p) : strlen(p);
            while (n && (p[n - 1] == ' ' || p[n - 1] == '\t')) n--;
            return strndup(p, n);
        }
        const char *semi = strchr(p, ';');
        if (!semi) break;
        p = semi + 1;
    }
    return NULL;
}

static jstring jar_cookies(JNIEnv *env, jclass si, const char *url);
static void persist_roblosecurity(const char *list);

static char *cookie_seed(const char *url) {
    CookieList l = {0};
    char *session = pbx_session_cookies();
    cookies_add_list(&l, session);
    free(session);

    if (g_engine) {
        JNIEnv *env = pbx_jni_env();
        jclass si = env ? (*env)->FindClass(
            env, "com/roblox/engine/jni/NativeSettingsInterface") : NULL;
        const char *probe = (url && *url) ? url : "https://www.roblox.com";
        if (si) {
            jstring r = jar_cookies(env, si, probe);
            if (r) {
                const char *s = (*env)->GetStringUTFChars(env, r, NULL);
                cookies_add_jar(&l, s);
                if (s) (*env)->ReleaseStringUTFChars(env, r, s);
            }
            if ((*env)->ExceptionCheck(env)) {
                BL("cookie seed: exception from nativeGetCookiesForDomain\n");
                (*env)->ExceptionClear(env);
            }
        }
    }

    char *out = NULL;
    if (l.n) {
        size_t len = 1;
        for (int i = 0; i < l.n; i++) len += strlen(l.v[i]) + 2;
        out = (char *)malloc(len);
        if (out) {
            out[0] = 0;
            for (int i = 0; i < l.n; i++) {
                if (i) strcat(out, "; ");
                strcat(out, l.v[i]);
            }
            BL("seeding browser with %d cookie(s)%s%s\n", l.n,
               strstr(out, ".ROBLOSECURITY=") ? " incl. .ROBLOSECURITY" : "",
               strstr(out, "RBXEventTrackerV2=") ? " + tracker id" : "");
        }
    }
    for (int i = 0; i < l.n; i++) free(l.v[i]);
    free(l.v);
    return out;
}

/* ---- cookies -> engine -------------------------------------------------- */

typedef void (*SetMultiFn)(JNIEnv *, jclass, jstring, jstring);
typedef jstring (*GetForDomainFn)(JNIEnv *, jclass, jstring);

/* Query the engine's CookieJar for one URL. Caller releases the string. */
static jstring jar_cookies(JNIEnv *env, jclass si, const char *url) {
    GetForDomainFn get = (GetForDomainFn)dlsym(
        g_engine, "Java_com_roblox_engine_jni_NativeSettingsInterface_"
                  "nativeGetCookiesForDomain");
    if (!get || !si || !url || !*url) return NULL;
    return get(env, si, (*env)->NewStringUTF(env, url));
}

static volatile int g_persist_req;
static double g_persist_until;
static double g_persist_next;

/* Called from the engine's notification thread (not a JNI-safe context for
 * calling back into the engine), so only set a flag for pbx_browser_tick(). */
static double g_scan_at;

void pbx_browser_request_persist(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    double now = (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
    g_persist_until = now + 10.0;
    g_scan_at = now + 3.0;
    g_persist_req = 1;
}

int pbx_browser_persist_session(void) {
    if (!g_engine) return 0;
    JNIEnv *env = pbx_jni_env();
    if (!env) return 0;
    jclass si = (*env)->FindClass(env, "com/roblox/engine/jni/NativeSettingsInterface");
    if (!si) return 0;
    int wrote = 0;
    /* Probe a few URLs: the jar is keyed by domain/path, and the login retry
     * may have been stored against a path-specific entry. */
    jstring r = jar_cookies(env, si, "https://www.roblox.com");
    if (r) {
        const char *s = (*env)->GetStringUTFChars(env, r, NULL);
        if (s) {
            char *val = cookie_value(s, ".ROBLOSECURITY");
            BL("jar after login: %zuB, .ROBLOSECURITY=%s\n", strlen(s),
               val ? "yes" : "no");
            if (val) {
                persist_roblosecurity(s);
                wrote = 1;
            }
            free(val);
            (*env)->ReleaseStringUTFChars(env, r, s);
        }
    }
    if ((*env)->ExceptionCheck(env)) {
        BL("jar persistence: exception\n");
        (*env)->ExceptionClear(env);
    }
    return wrote;
}

/* Match bootstrap.c's default session location, including installed XDG data. */
static int session_path(char *dir, size_t dircap, char *path, size_t pathcap) {
    const char *data = getenv("PBX_DATA_DIR");
    const char *root = getenv("PBX_ROOT");
    int n;
    if (data && *data)
        n = snprintf(dir, dircap, "%s/auth", data);
    else if (root && *root)
        n = snprintf(dir, dircap, "%s/workspace/data/auth", root);
    else
        return 0;
    if (n < 0 || (size_t)n >= dircap) return 0;
    n = snprintf(path, pathcap, "%s/roblosecurity.txt", dir);
    return n >= 0 && (size_t)n < pathcap;
}

static void persist_value(const char *p, size_t n) {
    if (!p || n < 32) return;
    char dir[4096], path[4200];
    if (!session_path(dir, sizeof dir, path, sizeof path)) return;
    if (mkdir(dir, 0700) != 0 && errno != EEXIST) {
        BL("cannot create session directory %s: %s\n", dir, strerror(errno));
        return;
    }
    char tmp[4200];
    if (snprintf(tmp, sizeof tmp, "%s/.session-XXXXXX", dir) >= (int)sizeof tmp) return;
    int fd = mkstemp(tmp);
    if (fd < 0) {
        BL("cannot persist session cookie to %s: %s\n", path, strerror(errno));
        return;
    }
    FILE *f = fdopen(fd, "wb");
    if (!f) {
        close(fd);
        unlink(tmp);
        return;
    }
    int ok = fwrite(p, 1, n, f) == n && fputc('\n', f) != EOF;
    if (fclose(f) != 0) ok = 0;
    if (!ok || rename(tmp, path) != 0) {
        BL("cannot persist session cookie to %s: %s\n", path, strerror(errno));
        unlink(tmp);
        return;
    }
    BL("session cookie updated (%zu bytes) -> %s\n", n, path);
}

static void persist_roblosecurity(const char *list) {
    char *val = cookie_value(list, ".ROBLOSECURITY");
    if (!val) return;
    size_t n = strlen(val);
    persist_value(val, n);
    memset(val, 0, n);   /* keep the session out of any core dump */
    free(val);
}

/* The engine keeps the freshly issued .ROBLOSECURITY in its HTTP client's
 * in-memory cookie list, which nativeGetCookiesForDomain does not expose (that
 * call only returns the WebView-facing jar). The Java shell copies the cookie
 * from the browser into the engine; we have no such Java layer, so recover the
 * pair from our own address space instead: /proc/self/mem reads are safe even
 * across mappings that vanish underneath us (pread just fails). One scan per
 * login, ~3 s after the notification, and only while the auth file still holds
 * a different (usually expired) value. */

static int cookie_value_ok(const char *v, size_t n) {
    if (n < 200 || n > 5000) return 0;
    int bars = 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)v[i];
        if (c == '|') { bars++; continue; }
        if (isalnum(c) || c == '_' || c == '-' || c == '.' || c == '~' ||
            c == '+' || c == '/' || c == '=' || c == ':')
            continue;
        return 0;
    }
    return bars > 0;
}

static char *scan_session_cookie(size_t *out_len) {
    char cur[8192] = {0};
    size_t cur_len = 0;
    char dir[4096], path[4200];
    if (session_path(dir, sizeof dir, path, sizeof path)) {
        FILE *f = fopen(path, "rb");
        if (f) {
            cur_len = fread(cur, 1, sizeof cur - 1, f);
            fclose(f);
            while (cur_len && (cur[cur_len - 1] == '\n' || cur[cur_len - 1] == '\r'))
                cur[--cur_len] = 0;
        }
    }
    FILE *maps = fopen("/proc/self/maps", "r");
    int mem = open("/proc/self/mem", O_RDONLY);
    if (!maps || mem < 0) {
        if (maps) fclose(maps);
        if (mem >= 0) close(mem);
        return NULL;
    }
    const size_t CH = 1u << 20, OV = 8192;
    char *buf = (char *)malloc(CH + OV);
    char line[512], *out = NULL;
    *out_len = 0;
    struct timespec t0, now;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    while (buf && !out && fgets(line, sizeof line, maps)) {
        unsigned long a, b;
        char perms[8];
        if (sscanf(line, "%lx-%lx %7s", &a, &b, perms) != 3) continue;
        if (perms[0] != 'r' || perms[1] != 'w') continue;
        for (unsigned long off = a; off < b && !out; off += CH) {
            clock_gettime(CLOCK_MONOTONIC, &now);
            double dt = (double)(now.tv_sec - t0.tv_sec) +
                        (double)(now.tv_nsec - t0.tv_nsec) / 1e9;
            if (dt > 8.0) {
                BL("session scan: time limit reached\n");
                break;
            }
            size_t want = (size_t)((b - off < CH + OV) ? b - off : CH + OV);
            ssize_t n = pread(mem, buf, want, (off_t)off);
            if (n <= 16) continue;
            for (ssize_t i = 0; i + 16 < n; i++) {
                /* The cookie jar may keep name and value in separate strings, so
                 * match either "name=value" or the value's own warning prefix. */
                const char *p;
                if (!memcmp(buf + i, "_|WARNING:-DO-NOT-SHARE", 24)) {
                    p = buf + i;
                } else if (!memcmp(buf + i, ".ROBLOSECURITY", 14)) {
                    p = buf + i + 14;
                    if (*p == '=' || *p == '\t' || *p == ' ' || *p == ':') p++;
                    while (p < buf + n && (*p == ' ' || *p == '\t')) p++;
                } else {
                    continue;
                }
                const char *start = p;
                while (p < buf + n) {
                    unsigned char c = (unsigned char)*p;
                    if (!(isalnum(c) || c == '_' || c == '-' || c == '.' ||
                          c == '~' || c == '+' || c == '/' || c == '=' ||
                          c == '|' || c == ':'))
                        break;
                    p++;
                }
                size_t len = (size_t)(p - start);
                if (!cookie_value_ok(start, len)) continue;
                if (len == cur_len && !memcmp(start, cur, len)) continue;  /* stale */
                out = (char *)malloc(len + 1);
                if (out) {
                    memcpy(out, start, len);
                    out[len] = 0;
                    *out_len = len;
                }
                break;
            }
        }
        if (out) break;
    }
    free(buf);
    close(mem);
    fclose(maps);
    memset(cur, 0, sizeof cur);
    return out;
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

/* Percent-decode one query parameter into out. */
void url_param(const char *q, const char *name, char *out, size_t cap) {
    out[0] = 0;
    if (!q) return;
    size_t nlen = strlen(name);
    const char *p = q;
    while (*p) {
        const char *amp = strchr(p, '&');
        size_t seg = amp ? (size_t)(amp - p) : strlen(p);
        if (seg > nlen && !strncmp(p, name, nlen) && p[nlen] == '=') {
            const char *v = p + nlen + 1;
            size_t vlen = seg - nlen - 1, o = 0;
            for (size_t i = 0; i < vlen && o + 1 < cap; i++) {
                char c = v[i];
                if (c == '+') c = ' ';
                if (c == '%' && i + 3 <= vlen) {
                    int hi = isdigit((unsigned char)v[i+1]) ? v[i+1]-'0' :
                             (tolower((unsigned char)v[i+1])-'a'+10);
                    int lo = isdigit((unsigned char)v[i+2]) ? v[i+2]-'0' :
                             (tolower((unsigned char)v[i+2])-'a'+10);
                    if (hi >= 0 && hi < 16 && lo >= 0 && lo < 16) {
                        c = (char)(hi * 16 + lo);
                        i += 2;
                    }
                }
                out[o++] = c;
            }
            out[o] = 0;
            return;
        }
        p = amp ? amp + 1 : p + strlen(p);
    }
}

/* roblox://experiences/start?placeId=..&gameInstanceId=.. or the legacy
 * roblox://placeId=.. form. Only a place id makes it a game join. */
static void parse_join_params(const char *q, PbxJoinRequest *r) {
    char tmp[64];
    memset(r, 0, sizeof *r);
    url_param(q, "placeId", tmp, sizeof tmp);
    if (!tmp[0]) url_param(q, "placeid", tmp, sizeof tmp);
    r->place_id = strtol(tmp, NULL, 10);
    url_param(q, "gameId", tmp, sizeof tmp);
    r->universe_id = strtol(tmp, NULL, 10);
    url_param(q, "gameInstanceId", r->game_instance_id, sizeof r->game_instance_id);
    url_param(q, "gameJoinContext", r->game_join_context, sizeof r->game_join_context);
    url_param(q, "joinAttemptId", r->join_attempt_id, sizeof r->join_attempt_id);
    url_param(q, "joinAttemptOrigin", r->join_attempt_origin, sizeof r->join_attempt_origin);
    url_param(q, "launchData", r->launch_data, sizeof r->launch_data);
    url_param(q, "accessCode", r->access_code, sizeof r->access_code);
    url_param(q, "linkCode", r->link_code, sizeof r->link_code);
    url_param(q, "reservedServerAccessCode", r->reserved_code, sizeof r->reserved_code);
}

/* https://www.roblox.com/games/start?placeId=..&gameInstanceId=..
 * The server list and friend rows navigate here before handing over the
 * roblox:// deep link. The redirect that follows may keep only the instance. */
static int parse_start_url(const char *url, PbxJoinRequest *r) {
    if (!strstr(url, "roblox.com/games/start") &&
        !strstr(url, "roblox.com/experiences/start"))
        return 0;
    const char *q = strchr(url, '?');
    if (!q) return 0;
    parse_join_params(q + 1, r);
    return r->place_id > 0 || r->game_instance_id[0];
}

static int parse_join_link(const char *url, PbxJoinRequest *r) {
    const char *target;
    if (!strncmp(url, "roblox://", 9)) target = url + 9;
    else if (!strncmp(url, "robloxmobile://", 15)) target = url + 15;
    else return 0;
    if (!strncmp(target, "experiences/start?", 18)) parse_join_params(target + 18, r);
    else if (!strncmp(target, "games/start?", 12)) parse_join_params(target + 12, r);
    else if (!strncmp(target, "placeId=", 8)) parse_join_params(target, r);
    else return 0;
    return r->place_id > 0;
}

static double mono_now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

/* Caller holds g_lock. A page can report the same join several times (start
 * URL, redirect, deep link); only the first one should reach the engine. */
static int join_was_started(const PbxJoinRequest *jr, double now) {
    return g_last_join_at > 0 && now - g_last_join_at < 5.0 &&
           g_last_join.place_id == jr->place_id &&
           !strcmp(g_last_join.game_instance_id, jr->game_instance_id);
}

static int join_is_queued(const PbxJoinRequest *jr) {
    return g_join_pending && g_pend_join.place_id == jr->place_id &&
           !strcmp(g_pend_join.game_instance_id, jr->game_instance_id);
}

/* Consumed by main.c on the main thread (engine calls are not safe from the
 * browser reader thread). */
int pbx_browser_take_join(PbxJoinRequest *out) {
    int r = 0;
    pthread_mutex_lock(&g_lock);
    if (g_join_pending && (g_join_not_before == 0 || mono_now() >= g_join_not_before)) {
        *out = g_pend_join;
        g_join_pending = 0;
        g_join_not_before = 0;
        g_last_join = g_pend_join;
        g_last_join_at = mono_now();
        r = 1;
    }
    pthread_mutex_unlock(&g_lock);
    return r;
}

/* A roblox:// (or games/start) join link arriving from anywhere: the embedded
 * page (EXTERNAL line) or the desktop itself (`./pbx open` /
 * `xdg-open roblox://...` -> pbx_browser_open_url). Completes the instance
 * from the remembered games/start navigation, drops duplicates and queues the
 * join for the main thread. Returns 1 when the URL was a join link. */
static int queue_deep_link(const char *url) {
    PbxJoinRequest jr;
    if (!parse_join_link(url, &jr)) return 0;
    /* The page's roblox:// deep link often omits the instance it was
     * opened for; complete it from the games/start navigation. */
    if (!jr.game_instance_id[0] && g_start_link_valid &&
        g_start_link.place_id == jr.place_id &&
        mono_now() - g_start_link_at < 60.0) {
        memcpy(jr.game_instance_id, g_start_link.game_instance_id,
               sizeof jr.game_instance_id);
        if (!jr.universe_id) jr.universe_id = g_start_link.universe_id;
        if (!jr.join_attempt_id[0])
            memcpy(jr.join_attempt_id, g_start_link.join_attempt_id,
                   sizeof jr.join_attempt_id);
        if (!jr.join_attempt_origin[0])
            memcpy(jr.join_attempt_origin, g_start_link.join_attempt_origin,
                   sizeof jr.join_attempt_origin);
        if (!jr.game_join_context[0])
            memcpy(jr.game_join_context, g_start_link.game_join_context,
                   sizeof jr.game_join_context);
    }
    /* The same page produced the games/start navigation we already
     * joined a moment ago: ignore the duplicate. */
    int dup;
    pthread_mutex_lock(&g_lock);
    dup = join_was_started(&jr, mono_now()) || join_is_queued(&jr);
    if (!dup) {
        g_pend_join = jr;
        g_join_pending = 1;
        g_join_not_before = 0;
    }
    pthread_mutex_unlock(&g_lock);
    if (dup) {
        BL("duplicate deep link ignored: place=%ld instance=%s\n",
           jr.place_id,
           jr.game_instance_id[0] ? jr.game_instance_id : "(any)");
        return 1;
    }
    /* Server-list Join: the page hands over a roblox:// deep link. Start
     * the game through the engine instead of opening a browser. */
    BL("deep link join: place=%ld instance=%s\n", jr.place_id,
       jr.game_instance_id[0] ? jr.game_instance_id : "(any)");
    return 1;
}

/* Desktop-initiated join: `xdg-open 'roblox://experiences/start?placeId=..'`
 * (the roblox scheme handler, install.sh) lands here through the loader's
 * .join request file. Returns 1 when the URL was a join link. */
int pbx_browser_open_url(const char *url) {
    PbxJoinRequest st;
    if (parse_start_url(url, &st) && st.place_id > 0) {
        /* A games/start URL: remember it like a NAV so the roblox:// link
         * that usually follows can pick the instance up, and join right away
         * with whatever it carries itself. */
        g_start_link = st;
        g_start_link_valid = 1;
        g_start_link_at = mono_now();
        pthread_mutex_lock(&g_lock);
        int dup = join_was_started(&st, mono_now()) || join_is_queued(&st);
        if (!dup) {
            g_pend_join = st;
            g_join_pending = 1;
            g_join_not_before = 0;
        }
        pthread_mutex_unlock(&g_lock);
        BL("open url join: place=%ld instance=%s%s\n", st.place_id,
           st.game_instance_id[0] ? st.game_instance_id : "(any)",
           dup ? " (duplicate ignored)" : "");
        return 1;
    }
    return queue_deep_link(url);
}

static void handle_line(char *line) {
    while (*line == ' ' || *line == '\t') line++;
    if (strncmp(line, "NAV ", 4) == 0) {
        snprintf(g_last_url, sizeof g_last_url, "%s", line + 4);
        BL("nav %s\n", line + 4);
        /* Server list / friend join: remember the instance-carrying start URL
         * and queue the join, with a short grace period so the page's own
         * roblox:// deep link (with joinAttemptId and friends) wins. */
        PbxJoinRequest st;
        if (parse_start_url(line + 4, &st)) {
            if (!st.place_id && g_start_link_valid)
                st.place_id = g_start_link.place_id;
            /* The redirect often drops placeId and keeps the instance. */
            if (g_start_link_valid && g_start_link.place_id == st.place_id) {
                if (!st.game_instance_id[0])
                    memcpy(st.game_instance_id, g_start_link.game_instance_id,
                           sizeof st.game_instance_id);
                if (!st.universe_id) st.universe_id = g_start_link.universe_id;
                if (!st.join_attempt_id[0])
                    memcpy(st.join_attempt_id, g_start_link.join_attempt_id,
                           sizeof st.join_attempt_id);
                if (!st.join_attempt_origin[0])
                    memcpy(st.join_attempt_origin, g_start_link.join_attempt_origin,
                           sizeof st.join_attempt_origin);
                if (!st.game_join_context[0])
                    memcpy(st.game_join_context, g_start_link.game_join_context,
                           sizeof st.game_join_context);
            }
            if (st.place_id > 0) {
                g_start_link = st;
                g_start_link_valid = 1;
                g_start_link_at = mono_now();
                BL("server join url: place=%ld instance=%s\n", st.place_id,
                   st.game_instance_id[0] ? st.game_instance_id : "(any)");
                double now = mono_now();
                pthread_mutex_lock(&g_lock);
                int skip = join_was_started(&st, now) || join_is_queued(&st);
                if (!skip) {
                    g_pend_join = st;
                    g_join_pending = 1;
                    g_join_not_before = now + 1.5;
                }
                pthread_mutex_unlock(&g_lock);
                if (skip)
                    BL("server join url already handled: place=%ld instance=%s\n",
                       st.place_id,
                       st.game_instance_id[0] ? st.game_instance_id : "(any)");
            }
        }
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
        if (!queue_deep_link(line + 9)) {
            /* A scheme the page cannot handle (mailto:, …): let the desktop
             * decide, through its xdg-open handler. */
            BL("external url -> xdg-open: %s\n", line + 9);
            pbx_open_external(line + 9);
        }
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
    if (g_persist_req || g_persist_until > 0) {
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        double now = (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
        if (g_persist_req) {
            g_persist_req = 0;
            g_persist_until = now + 10.0;
            g_persist_next = now;
        }
        if (g_scan_at > 0 && now >= g_scan_at) {
            g_scan_at = 0;
            size_t n = 0;
            char *v = scan_session_cookie(&n);
            if (v) {
                BL("session found in memory (%zu bytes)\n", n);
                persist_value(v, n);
                memset(v, 0, n);
                free(v);
                g_persist_until = 0;   /* done */
            }
        }
        if (g_persist_until > 0 && now >= g_persist_next && now < g_persist_until) {
            if (pbx_browser_persist_session()) {
                g_persist_until = 0;   /* done */
            } else {
                g_persist_next = now + 0.25;
            }
        } else if (g_persist_until > 0 && now >= g_persist_until) {
            BL("session not in the jar after login; keeping the old file\n");
            g_persist_until = 0;
        }
    }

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
    /* Give the helper the app's cookies through the environment: set before
     * fork so the child gets a copy without touching malloc/env after fork. */
    /* Never seed the login/sign-up/challenge pages: they create the session,
     * and a stale .ROBLOSECURITY there makes the proof-of-work challenge fail
     * with "Some errors occurred" (verified: signing in succeeds without the
     * seed and fails with a dead one). PBX_BROWSER_NO_SEED=1 disables seeding
     * everywhere for debugging. */
    const char *no_seed = getenv("PBX_BROWSER_NO_SEED");
    int auth_page = strstr(url, "/login") || strstr(url, "/signup") ||
                    strstr(url, "/challenge/") || strstr(url, "/challenge?");
    char *seed = (auth_page || (no_seed && *no_seed && strcmp(no_seed, "0") != 0))
                     ? NULL : cookie_seed(url);
    if (seed) setenv("PBX_BROWSER_COOKIES", seed, 1);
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
        if (seed) unsetenv("PBX_BROWSER_COOKIES");
        free(seed);
        close(sv[0]);
        close(sv[1]);
        free(bin);
        return 0;
    }
    if (seed) unsetenv("PBX_BROWSER_COOKIES");
    free(seed);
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

/* Debug aid (`./pbx scan <text>`): find a string in the process's heap and
 * log the bytes around it. Handy for inspecting the app shell's SDUI data
 * (e.g. `launch_experience_action`) without a debugger. */
void pbx_debug_scan(const char *needle) {
    size_t nl = strlen(needle);
    if (nl < 4 || nl > 256) {
        BL("scan: needle must be 4..256 bytes\n");
        return;
    }
    FILE *maps = fopen("/proc/self/maps", "r");
    int mem = open("/proc/self/mem", O_RDONLY);
    if (!maps || mem < 0) {
        if (maps) fclose(maps);
        if (mem >= 0) close(mem);
        BL("scan: cannot open maps/mem\n");
        return;
    }
    const size_t CH = 1u << 20, OV = 4096;
    char *buf = (char *)malloc(CH + OV);
    char line[512];
    int hits = 0;
    struct timespec t0, now;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    while (buf && hits < 8 && fgets(line, sizeof line, maps)) {
        unsigned long a, b;
        char perms[8];
        if (sscanf(line, "%lx-%lx %7s", &a, &b, perms) != 3) continue;
        if (perms[0] != 'r') continue;
        for (unsigned long off = a; off < b && hits < 8; off += CH) {
            clock_gettime(CLOCK_MONOTONIC, &now);
            double dt = (double)(now.tv_sec - t0.tv_sec) +
                        (double)(now.tv_nsec - t0.tv_nsec) / 1e9;
            if (dt > 8.0) { BL("scan: time limit reached\n"); goto done; }
            size_t want = (size_t)((b - off < CH + OV) ? b - off : CH + OV);
            ssize_t n = pread(mem, buf, want, (off_t)off);
            if (n < (ssize_t)nl) continue;
            for (ssize_t i = 0; i + (ssize_t)nl <= n; i++) {
                if (memcmp(buf + i, needle, nl)) continue;
                ssize_t s0 = i - 160; if (s0 < 0) s0 = 0;
                ssize_t e0 = i + (ssize_t)nl + 320; if (e0 > n) e0 = n;
                char ctx[520];
                size_t o = 0;
                for (ssize_t k = s0; k < e0 && o + 5 < sizeof ctx; k++) {
                    unsigned char c = (unsigned char)buf[k];
                    ctx[o++] = (c >= 32 && c < 127) ? (char)c : '.';
                }
                ctx[o] = 0;
                BL("scan hit %d: %s\n", ++hits, ctx);
                i += (ssize_t)nl - 1;
                if (hits >= 8) break;
            }
        }
    }
done:
    free(buf);
    close(mem);
    fclose(maps);
    if (!hits) BL("scan: no hits for '%s'\n", needle);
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
