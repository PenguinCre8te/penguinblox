/* PenguinBlox loader: brings up display + fake JVM, dlopen()s the patched
 * libroblox.so, runs the bootstrap native sequence, then pumps the event loop. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <execinfo.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "anw_contract.h"
#include "android_abi.h"
#include "browser.h"
#include "fake_jvm.h"
#include "input.h"
#include "window.h"

volatile int pbx_want_quit = 0;

int pbx_bootstrap(void *handle, int level, const char *version);
int pbx_bootstrap_notify_surface(void *handle);
int pbx_patch_engine_mallinfo(void *handle);
/* libEGL shim: on-demand frame capture for `./pbx shot`. The utility drops
 * "<PBX_DUMP_FRAME>.request"; we hand the request to the shim and nudge the
 * pointer so the (otherwise idle) shell repaints. The shim is dlopen'd
 * globally, not linked into the loader, so resolve it at runtime like input.c
 * does for pbx_egl_swap_count. */
static void (*shot_request)(void);
static int (*shot_pending)(void);

static void poll_shot_request(void) {
    static char req[4200];
    static int inited;
    if (!inited) {
        inited = 1;
        const char *base = getenv("PBX_DUMP_FRAME");
        if (base && *base) snprintf(req, sizeof req, "%s.request", base);
        shot_request = (void (*)(void))dlsym(RTLD_DEFAULT, "pbx_egl_request_shot");
        shot_pending = (int (*)(void))dlsym(RTLD_DEFAULT, "pbx_egl_shot_pending");
    }
    if (!req[0] || !shot_request) return;
    if (access(req, F_OK) != 0) return;
    unlink(req);
    shot_request();
}

/* `./pbx type TEXT`: synthetic typing into the focused TextBox. */
static void poll_type_request(void) {
    static char req[4200];
    static int inited;
    if (!inited) {
        inited = 1;
        const char *base = getenv("PBX_DUMP_FRAME");
        if (base && *base) snprintf(req, sizeof req, "%s.type", base);
    }
    if (!req[0]) return;
    FILE *f = fopen(req, "r");
    if (!f) return;
    char text[512];
    size_t n = fread(text, 1, sizeof text - 1, f);
    fclose(f);
    unlink(req);
    text[n] = 0;
    while (n && (text[n - 1] == '\n' || text[n - 1] == '\r')) text[--n] = 0;
    if (n) pbx_input_type(text);
}

/* `./pbx wheel DY`: scroll request. */
static void poll_wheel_request(void) {
    static char req[4200];
    static int inited;
    if (!inited) {
        inited = 1;
        const char *base = getenv("PBX_DUMP_FRAME");
        if (base && *base) snprintf(req, sizeof req, "%s.wheel", base);
    }
    if (!req[0]) return;
    FILE *f = fopen(req, "r");
    if (!f) return;
    float d = 0;
    int n = fscanf(f, "%f", &d);
    fclose(f);
    unlink(req);
    if (n == 1) pbx_input_wheel(d);
}

/* `./pbx tap X,Y`: the CLI drops a request file; the next loop iteration
 * injects the click (the same path PBX_AUTO_TAP uses, but on demand). */
static void poll_tap_request(void) {
    static char req[4200];
    static int inited;
    if (!inited) {
        inited = 1;
        const char *base = getenv("PBX_DUMP_FRAME");
        if (base && *base) snprintf(req, sizeof req, "%s.tap", base);
    }
    if (!req[0]) return;
    FILE *f = fopen(req, "r");
    if (!f) return;
    float x = 0, y = 0;
    int n = fscanf(f, "%f,%f", &x, &y);
    fclose(f);
    unlink(req);
    if (n == 2) pbx_input_click(x, y);
}

/* `./pbx scan TEXT`: dump memory around TEXT (debug aid). */
static void poll_scan_request(void) {
    static char req[4200];
    static int inited;
    if (!inited) {
        inited = 1;
        const char *base = getenv("PBX_DUMP_FRAME");
        if (base && *base) snprintf(req, sizeof req, "%s.scan", base);
    }
    if (!req[0]) return;
    FILE *f = fopen(req, "r");
    if (!f) return;
    char text[300];
    size_t n = fread(text, 1, sizeof text - 1, f);
    fclose(f);
    unlink(req);
    text[n] = 0;
    while (n && (text[n - 1] == '\n' || text[n - 1] == '\r')) text[--n] = 0;
    if (n) pbx_debug_scan(text);
}

/* `./pbx eval JS`: run a snippet in the embedded page (debug aid). */
static void poll_js_request(void) {
    static char req[4200];
    static int inited;
    if (!inited) {
        inited = 1;
        const char *base = getenv("PBX_DUMP_FRAME");
        if (base && *base) snprintf(req, sizeof req, "%s.js", base);
    }
    if (!req[0]) return;
    FILE *f = fopen(req, "r");
    if (!f) return;
    static char text[16384];
    size_t n = fread(text, 1, sizeof text - 1, f);
    fclose(f);
    unlink(req);
    text[n] = 0;
    while (n && (text[n - 1] == '\n' || text[n - 1] == '\r')) text[--n] = 0;
    if (n) pbx_browser_eval(text);
}

static char pending_link[4096];

/* `./pbx open URL` / `xdg-open roblox://...`: the CLI drops the URL in a
 * request file; the next loop iteration starts the game through the same path
 * the embedded page's deep link uses. When no loader is running the CLI
 * instead cold-starts one with PBX_JOIN_* (see pbx). */
static void poll_join_request(void) {
    static char req[4200];
    static int inited;
    if (!inited) {
        inited = 1;
        const char *base = getenv("PBX_DUMP_FRAME");
        if (base && *base) snprintf(req, sizeof req, "%s.join", base);
    }
    if (!req[0]) return;
    FILE *f = fopen(req, "r");
    if (!f) return;
    static char url[4096];
    size_t n = fread(url, 1, sizeof url - 1, f);
    fclose(f);
    unlink(req);
    url[n] = 0;
    while (n && (url[n - 1] == '\n' || url[n - 1] == '\r')) url[--n] = 0;
    if (n) {
        fprintf(stderr, "[join] open url: %s\n", url);
        if (!pbx_browser_open_url(url)) {
            if (!strncmp(url, "roblox://", 9) || !strncmp(url, "robloxmobile://", 15)) {
                snprintf(pending_link, sizeof pending_link, "%s", url);
                fprintf(stderr, "[linking] queued app link\n");
            } else {
                fprintf(stderr, "[linking] unsupported URL\n");
            }
        }
    }
}

static void on_fatal(int sig) {
    void *frames[64];
    int n = backtrace(frames, 64);
    static const char hdr[] = "\n[fatal] caught fatal signal — backtrace:\n";
    ssize_t _w = write(2, hdr, sizeof hdr - 1);
    (void)_w;
    backtrace_symbols_fd(frames, n, 2);
    _exit(128 + sig);
}

static void on_int(int sig) {
    (void)sig;
    pbx_want_quit = 1;
}

static void mkdir_p(const char *path) {
    char buf[4096];
    snprintf(buf, sizeof buf, "%s", path);
    for (char *p = buf + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            mkdir(buf, 0755);
            *p = '/';
        }
    }
    mkdir(buf, 0755);
}

/* The engine resolves its platform asset directory as a *sibling* of the asset
 * folder we hand it (it canonicalizes `<assetFolder>/../android`), while the
 * APK keeps those files under `assets/android`. Expose them at the expected
 * sibling location. Idempotent, so it also repairs trees extracted earlier. */
static void ensure_apk_android(const char *root) {
    char apk[4096], src[4096], dst[4096];
    snprintf(apk, sizeof apk, "%s/workspace/apk", root);
    snprintf(src, sizeof src, "%s/assets/android", apk);
    snprintf(dst, sizeof dst, "%s/android", apk);
    if (access(src, F_OK) != 0) return;   /* nothing to link */
    if (access(dst, F_OK) == 0) return;   /* already present */
    if (symlink("assets/android", dst) != 0)
        fprintf(stderr, "[loader] warn: cannot create %s: %s\n", dst, strerror(errno));
}

static void usage(void) {
    fprintf(stderr,
            "usage: penguinblox-loader [options]\n"
            "  --probe            dlopen + JNI_OnLoad + settings, then exit (no window)\n"
            "  --backend NAME     wayland | x11 | auto      (default: $PBX_BACKEND or auto)\n"
            "  --size WxH         window size               (default 1280x720)\n"
            "  --boot N           bootstrap level 1..5      (default: $PBX_BOOT_LEVEL or 5)\n"
            "  --version VER      roblox version string     (default: $PBX_ROBLOX_VERSION)\n"
            "  --title TXT        window title\n"
            "  --help\n");
}

int main(int argc, char **argv) {
    int probe = 0, width = 1280, height = 720;
    const char *backend = NULL, *title = "PenguinBlox", *version = NULL;
    int boot_level = -1;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--probe")) probe = 1;
        else if (!strcmp(argv[i], "--backend") && i + 1 < argc) backend = argv[++i];
        else if (!strcmp(argv[i], "--size") && i + 1 < argc) {
            if (sscanf(argv[++i], "%dx%d", &width, &height) != 2) { usage(); return 2; }
        } else if (!strcmp(argv[i], "--boot") && i + 1 < argc) boot_level = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--version") && i + 1 < argc) version = argv[++i];
        else if (!strcmp(argv[i], "--title") && i + 1 < argc) title = argv[++i];
        else if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) { usage(); return 0; }
        else { fprintf(stderr, "unknown arg: %s\n", argv[i]); usage(); return 2; }
    }

    signal(SIGSEGV, on_fatal);
    signal(SIGBUS, on_fatal);
    signal(SIGILL, on_fatal);
    signal(SIGABRT, on_fatal);
    signal(SIGINT, on_int);

    const char *root = getenv("PBX_ROOT");
    if (!root || !*root) {
        if (access("config/config.toml", R_OK) == 0) root = ".";
        else { fprintf(stderr, "[loader] PBX_ROOT not set and cwd is not the repo\n"); return 2; }
    }

    char assets[4096], files[4096], external[4096], libpath[4096], datadir[4096];
    char contentdir[4200], cachedir[4200], prefspath[4200];
    snprintf(assets, sizeof assets, "%s/workspace/apk/assets", root);
    snprintf(contentdir, sizeof contentdir, "%s/workspace/apk/assets/content", root);
    /* Writable data root: an installed layout (see install.sh) keeps the app
     * itself read-only under /opt and points every mutable byte here
     * ($XDG_DATA_HOME/penguinblox) through PBX_DATA_DIR; the dev tree falls
     * back to <root>/workspace/data. */
    const char *dataroot = getenv("PBX_DATA_DIR");
    if (!dataroot || !*dataroot) dataroot = NULL;
    if (dataroot) {
        snprintf(datadir, sizeof datadir, "%s", dataroot);
        snprintf(files, sizeof files, "%s/files", dataroot);
        snprintf(external, sizeof external, "%s/external", dataroot);
        snprintf(cachedir, sizeof cachedir, "%s/cache", dataroot);
        snprintf(prefspath, sizeof prefspath, "%s/files/preferences.json", dataroot);
    } else {
        snprintf(datadir, sizeof datadir, "%s/workspace/data", root);
        snprintf(files, sizeof files, "%s/workspace/data/files", root);
        snprintf(external, sizeof external, "%s/workspace/data/external", root);
        /* RbxStorage (the engine's asset/cache database) refuses to start unless it
         * is handed a real cache directory; without it the whole subsystem goes
         * Critical and the HTTP client never gets to open a socket. */
        snprintf(cachedir, sizeof cachedir, "%s/workspace/data/cache", root);
        snprintf(prefspath, sizeof prefspath, "%s/workspace/data/files/preferences.json", root);
    }
    snprintf(libpath, sizeof libpath, "%s/workspace/patched/lib/%s/libroblox.so",
             root, PBX_ANDROID_ABI);

    mkdir_p(files);
    mkdir_p(external);
    mkdir_p(cachedir);

    /* P2: asset/config dirs the engine expects. */
    mkdir_p(assets);
    ensure_apk_android(root);

    setenv("PBX_ASSETS_DIR", assets, 1);
    setenv("PBX_CONTENT_DIR", contentdir, 1);
    setenv("PBX_FILES_DIR", files, 1);
    setenv("PBX_EXTERNAL_DIR", external, 1);
    setenv("PBX_CACHE_DIR", cachedir, 1);
    setenv("PBX_PREFERENCES_FILE", prefspath, 1);
    pbx_set_assets_dir(assets);

    if (boot_level < 0) {
        const char *e = getenv("PBX_BOOT_LEVEL");
        /* Default to the full sequence: the app only renders from level 5. */
        boot_level = e ? atoi(e) : 5;
    }
    if (!version) {
        version = getenv("PBX_ROBLOX_VERSION");
        if (!version) version = "2.742.1059";
    }

    fprintf(stderr, "[loader] root=%s boot_level=%d version=%s\n", root, boot_level, version);
    fprintf(stderr, "[loader] platform=%s (dpiScale x%.2f, os cursor %s)\n",
            pbx_desktop_profile() ? "desktop" : "mobile", (double)pbx_default_dpi_scale(),
            pbx_desktop_profile() ? "hidden" : "visible");

    /* --- display (skipped for --probe) --- */
    PbxWindowBackend *display = NULL;
    if (!probe) {
        display = pbx_display_open(backend, width, height, title);
        if (!display) { fprintf(stderr, "[loader] display open failed\n"); return 3; }
        if (display->wait_mapped(display, 3000) != 0)
            fprintf(stderr, "[loader] window not confirmed mapped (continuing)\n");
        pbx_anw_bind(display->native, display->width, display->height);
        pbx_anw_bind_display(display->native_display);
    } else {
        pbx_anw_bind(NULL, 1, 1);
        pbx_anw_bind_display(NULL);
    }

    /* --- patched libs --- */
    /* Load the EGL shim globally so its bookkeeping (pbx_egl_swap_count) is
     * visible to us; the engine dlopens the very same mapping later. */
    if (!probe && dlopen("libEGL.so", RTLD_NOW | RTLD_GLOBAL) == NULL)
        fprintf(stderr, "[loader] note: libEGL.so not preloaded: %s\n", dlerror());
    /* Sibling libs first (RTLD_GLOBAL): libroblox's DT_NEEDED resolve fast and
     * any cross-lib references between patched objects bind immediately. */
    static const char *k_siblings[] = {
        "libbacktrace-native.so", "libdatastore_shared_counter.so",
        "libimage_processing_util_jni.so", "librenderscript-toolkit.so",
        "libsurface_util_jni.so", "libtrampoline.so", "libzstd-jni-1.5.7-6.so",
        NULL,
    };
    char sib[4096];
    for (int i = 0; k_siblings[i]; i++) {
        snprintf(sib, sizeof sib, "%s/workspace/patched/lib/%s/%s", root,
                 PBX_ANDROID_ABI, k_siblings[i]);
        if (dlopen(sib, RTLD_NOW | RTLD_GLOBAL) == NULL)
            fprintf(stderr, "[loader] sibling dlopen failed %s: %s\n", k_siblings[i], dlerror());
    }

    void *handle = dlopen(libpath, RTLD_NOW | RTLD_LOCAL);
    if (!handle) {
        fprintf(stderr, "[loader] dlopen(libroblox.so) FAILED:\n  %s\n", dlerror());
        return 4;
    }
    fprintf(stderr, "[loader] libroblox.so loaded\n");
    if (!pbx_patch_engine_mallinfo(handle))
        fprintf(stderr, "[mallinfo] engine import not patched; allocator telemetry may stall\n");
    pbx_bootstrap_set_lib(handle);
    if (getenv("PBX_PRINT_BASE")) {
        Dl_info di;
        void *anchor = dlsym(handle, "JNI_OnLoad");
        if (anchor && dladdr(anchor, &di))
            fprintf(stderr, "[loader] libroblox base=%p\n", di.dli_fbase);
    }
    /* --- fake JVM + bootstrap --- */
    pbx_jni_init(NULL, NULL);
    if (pbx_bootstrap(handle, boot_level, version) != 0) {
        fprintf(stderr, "[loader] bootstrap failed\n");
        pbx_jni_report();
        return 5;
    }
    pbx_linking_attach(handle);
    const char *cold_link = getenv("PBX_OPEN_URL");
    if (cold_link && *cold_link && strlen(cold_link) < sizeof pending_link)
        snprintf(pending_link, sizeof pending_link, "%s", cold_link);
    pbx_jni_report();

    if (probe) {
        fprintf(stderr, "[loader] probe complete\n");
        return 0;
    }

    /* --- input (P4): bind the engine's JNI input entry points to window events --- */
    pbx_input_attach(handle);
    pbx_textinput_attach(handle);
    pbx_input_set_viewport(display->width, display->height);

    /* --- main loop --- */
    fprintf(stderr, "[loader] entering event loop\n");
    unsigned long tick = 0;
    struct timespec t_start, t_now;
    clock_gettime(CLOCK_MONOTONIC, &t_start);
    double join_at = 0.0;
    const char *ja = getenv("PBX_JOIN_AT");
    if (ja && *ja) join_at = atof(ja);
    while (!pbx_want_quit) {
        if (display->dispatch(display, 8)) {
            pbx_input_set_viewport(display->width, display->height);
            /* The engine caches the surface geometry at handoff time; re-issue
             * the surface update so the renderer picks up the new size. */
            pbx_bootstrap_notify_surface(handle);
        }
        if (display->set_pointer_lock)
            display->set_pointer_lock(display, pbx_input_mouse_locked());
        pbx_input_auto_tap_tick((int)tick);
        pbx_browser_tick();
        {
            /* Server-list Join in the embedded browser: the page emits a
             * roblox:// deep link; start the game the same way the Java shell
             * would when the user presses Join. */
            PbxJoinRequest jr;
            if (pbx_browser_take_join(&jr)) {
                pbx_join_start_request(handle, &jr);
                /* The page handed the join over; its window has done its job. */
                pbx_browser_close();
            }
            /* Play button in the app shell: the launch request it published on
             * the message bus (jni/launch.c). Same join path, no window to
             * close - the browser never saw it. One request per tick wins. */
            else if (pbx_launch_take(&jr)) pbx_join_start_request(handle, &jr);
        }
        /* After the engine reports gameDidLeave, replay the framework's
         * surfaceDestroyed(PauseGame) + app surfaceChanged so the app shell
         * gets its input context back (jni/bootstrap.c). */
        pbx_bootstrap_game_did_leave_tick();
        pbx_webview_probe_tick();
        /* `./pbx shot`: make the shell repaint so the next swap can be
         * captured — a pointer nudge each loop, plus one surface re-issue in
         * case the app is fully idle. */
        {
            static int shot_seen;
            poll_shot_request();
            poll_tap_request();
            poll_type_request();
            poll_wheel_request();
            poll_js_request();
            poll_scan_request();
            poll_join_request();
            if (pending_link[0] && pbx_linking_open(pending_link)) pending_link[0] = 0;
            int shot = shot_pending ? shot_pending() : 0;
            if (shot) {
                pbx_input_nudge();
                if (!shot_seen) pbx_bootstrap_notify_surface(handle);
            }
            shot_seen = shot;
        }
        if ((++tick % 60) == 0) {
            clock_gettime(CLOCK_MONOTONIC, &t_now);
            double el = (double)(t_now.tv_sec - t_start.tv_sec) +
                        (double)(t_now.tv_nsec - t_start.tv_nsec) / 1e9;
            if ((tick % 1500) == 0)
                fprintf(stderr, "[loader] alive %.0fs (loop %lu)\n", el, tick);
            /* `./pbx join <placeId>`: once the app shell is up, drive the
             * engine's own start-game entry point — the same call the Java
             * client makes when the user presses Join. */
            if (join_at > 0 && pbx_join_armed() && el >= join_at)
                pbx_join_start(handle);
        }
    }
    fprintf(stderr, "[loader] shutting down\n");
    pbx_jni_report();
    /* Deliberately do NOT tear the display down here. When we get control back
     * the engine's render threads are still inside Mesa/EGL, and the EGL driver
     * owns a Wayland queue: destroying our proxies (wl_proxy_destroy) while it
     * sits in wl_display_dispatch_queue_pending() is a use-after-free that shows
     * up as a `[fatal] caught fatal signal` backtrace through
     * libwayland/libffi/libEGL_mesa on every Ctrl-C, with live libroblox frames
     * on the stack. Nothing is left to flush (the JNI report above is out) and
     * the kernel reclaims the fd, the shm pool and the engine's data-dir lock
     * when the process dies, so exiting immediately is both safe and the only
     * ordering that does not race the renderer. */
    fflush(NULL);
    _exit(0);
}
