/* Bootstrap: run JNI_OnLoad then the minimal native call sequence the engine
 * expects before it can start rendering. Signatures verified by disassembly:
 *   SetFilesDirectory/SetExternalDirectory/SetRobloxVersion/SetRobloxChannel/
 *   SetAssetPath/NativeInitClientSettings(3 strs)/nativeOnCreated(jstring).
 * Levels: 1=JNI_OnLoad  2=settings+assets+client  3=lifecycle  4=bridge obj
 *         5=app-bridge V2 (surface handoff -> render view) */
#include <alloca.h>
#include <dlfcn.h>
#include <jni.h>
#include <stdio.h>
#include <stdlib.h>
#include <pthread.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "fake_jvm.h"

typedef void (*StrFn)(JNIEnv *, jclass, jstring);
typedef void (*Str3Fn)(JNIEnv *, jclass, jstring, jstring, jstring);
typedef void (*ObjFn)(JNIEnv *, jclass, jobject);
typedef jobject (*ArrFn)(JNIEnv *, jclass, jobjectArray);
typedef void (*VoidFn)(JNIEnv *, jclass);

static void *req_sym(void *handle, const char *name, int quiet) {
    void *p = dlsym(handle, name);
    if (!p && !quiet) fprintf(stderr, "[boot] missing native: %s\n", name);
    return p;
}

static jclass boot_class(JNIEnv *env, const char *slash) {
    jclass c = (*env)->FindClass(env, slash);
    if (!c) {
        fprintf(stderr, "[boot] FindClass failed: %s\n", slash);
        if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    }
    return c;
}

/* Provision the trust store the engine's HTTP client expects.
 *
 * On a device the Java layer unpacks assets/ssl/cacert.pem to
 * <filesDir>/exe/cacert.pem and the engine passes that path to libcurl as
 * CURLOPT_CAINFO. Without it every HTTPS request dies with curl error 12
 * (CURLE_SSL_CACERT_BADFILE), which the engine reports as "HttpError: Unknown".
 * We emulate that unpack step here: prefer the bundle shipped in the APK, fall
 * back to the host trust store. */
static void provision_ca_bundle(const char *files, const char *assets) {
    char dst[4096], dir[4096], from_assets[4096];
    snprintf(dst, sizeof dst, "%s/exe/cacert.pem", files);
    if (access(dst, R_OK) == 0) return;
    snprintf(dir, sizeof dir, "%s/exe", files);
    mkdir(dir, 0755);
    snprintf(from_assets, sizeof from_assets, "%s/ssl/cacert.pem", assets);
    const char *cands[2] = {from_assets, "/etc/ssl/certs/ca-certificates.crt"};
    for (int i = 0; i < 2; i++) {
        FILE *in = fopen(cands[i], "rb");
        if (!in) continue;
        FILE *out = fopen(dst, "wb");
        if (!out) {
            fclose(in);
            continue;
        }
        char buf[65536];
        size_t n;
        while ((n = fread(buf, 1, sizeof buf, in)) > 0) fwrite(buf, 1, n, out);
        fclose(in);
        fclose(out);
        fprintf(stderr, "[boot] provisioned CA bundle %s (from %s)\n", dst, cands[i]);
        return;
    }
    fprintf(stderr, "[boot] WARNING: no CA bundle source for %s\n", dst);
}

static void call_str(void *handle, JNIEnv *env, jclass cls, const char *sym,
                     const char *arg) {
    StrFn fn = (StrFn)req_sym(handle, sym, 0);
    if (!fn || !cls) return;
    jstring s = (*env)->NewStringUTF(env, arg);
    fn(env, cls, s);
    fprintf(stderr, "[boot] %s ok\n", sym);
}

typedef void (*Str2Fn)(JNIEnv *, jclass, jstring, jstring);

static void call_str2(void *handle, JNIEnv *env, jclass cls, const char *sym, const char *a,
                      const char *b) {
    Str2Fn fn = (Str2Fn)req_sym(handle, sym, 0);
    if (!fn || !cls) return;
    fn(env, cls, (*env)->NewStringUTF(env, a), (*env)->NewStringUTF(env, b));
    fprintf(stderr, "[boot] %s(%s, %s) ok\n", sym, a, b);
}

typedef void (*StrLongFn)(JNIEnv *, jclass, jstring, jlong);

static void call_str_long(void *handle, JNIEnv *env, jclass cls, const char *sym, const char *a,
                          jlong b) {
    StrLongFn fn = (StrLongFn)req_sym(handle, sym, 0);
    if (!fn || !cls) return;
    fn(env, cls, (*env)->NewStringUTF(env, a), b);
    fprintf(stderr, "[boot] %s(%s, %ld) ok\n", sym, a, (long)b);
}

/* Session cookies for a real login.
 *
 * On a device the Java shell pushes the WebView's cookies into the engine with
 *   NativeSettingsInterface.nativeSetMultipleCookies(url, cookies)
 * where `cookies` is exactly what android.webkit.CookieManager.getCookie(url)
 * returns, i.e. "name=value; name2=value2" (the only caller is Lsg/y0;->S0(),
 * and its argument 1 is "https://" + the configured cookie domain). The engine
 * parses that into its CookieJar, which is what the HTTP client then attaches
 * to requests -- without it every authenticated endpoint answers 401 and the
 * app shell routes to its (Java-side) LoginNative page and idles there.
 *
 * We have no WebView, so the session is taken from the environment:
 *   PBX_ROBLOSECURITY=<.ROBLOSECURITY value>  -> ".ROBLOSECURITY=<value>"
 *   PBX_COOKIES="a=b; c=d"                    -> passed through verbatim
 *   PBX_COOKIE_FILE=<path>                    -> read the value from a file
 *                                                (keeps it off the command line)
 *   PBX_COOKIE_URL=<url>                      -> engine argument 1
 *                                               (default https://www.roblox.com)
 *   PBX_BROWSER_TRACKER_ID=<digits>           -> adds the RBXEventTrackerV2
 *                                                cookie (see below)
 * Returns a malloc'd "k=v; ..." string, or NULL when no session was given. */
char *pbx_session_cookies(void) {
    const char *ro = getenv("PBX_ROBLOSECURITY");   /* always the bare value */
    const char *list = getenv("PBX_COOKIES");       /* always "k=v; k2=v2" */
    const char *file = getenv("PBX_COOKIE_FILE");   /* bare value or a full list */
    /* The engine builds its HTTP "request context" from the RBXEventTrackerV2
     * cookie (its browserid field) or from Java app storage; with neither, the
     * BrowserTrackerID is absent and apis.roblox.com/user-settings-api answers
     * 400 ("Request Context BrowserTrackerID is missing or invalid"). We have no
     * WebView and no Java app storage, so the id is generated host-side and
     * injected as that cookie. */
    const char *btid = getenv("PBX_BROWSER_TRACKER_ID");
    char *fromfile = NULL;
    int file_explicit = (file && *file);
    char default_path[4096];

    if (!file_explicit) {
        /* Conventional location, so `./pbx run` works once the session has been
         * dropped there (see implementation.md "Logging in"); absent is not an error. */
        const char *dd = getenv("PBX_DATA_DIR");
        const char *root = getenv("PBX_ROOT");
        if (dd && *dd) {
            snprintf(default_path, sizeof default_path,
                     "%s/auth/roblosecurity.txt", dd);
            if (access(default_path, R_OK) == 0) file = default_path;
        } else if (root && *root) {
            snprintf(default_path, sizeof default_path,
                     "%s/workspace/data/auth/roblosecurity.txt", root);
            if (access(default_path, R_OK) == 0) file = default_path;
        }
    }

    if (file && *file) {
        FILE *f = fopen(file, "rb");
        if (!f) {
            if (file_explicit)
                fprintf(stderr, "[boot] PBX_COOKIE_FILE: cannot open %s\n", file);
        } else {
            size_t cap = 16384, n = 0;
            fromfile = (char *)malloc(cap);
            if (fromfile) {
                n = fread(fromfile, 1, cap - 1, f);
                fromfile[n] = 0;
                while (n > 0 && (fromfile[n - 1] == '\n' || fromfile[n - 1] == '\r' ||
                                 fromfile[n - 1] == ' ' || fromfile[n - 1] == '\t'))
                    fromfile[--n] = 0;
            }
            fclose(f);
        }
    }
    if ((!ro || !*ro) && (!list || !*list) && (!fromfile || !*fromfile)) {
        free(fromfile);
        return NULL;
    }

    size_t cap = (ro ? strlen(ro) : 0) + (list ? strlen(list) : 0) +
                 (fromfile ? strlen(fromfile) : 0) +
                 (btid && *btid ? strlen(btid) : 0) + 96;
    char *ck = (char *)malloc(cap);
    if (ck) {
        /* Two accepted forms: a bare cookie value (wrapped as
         * ".ROBLOSECURITY=...") or a ready-made "k=v; k2=v2" list. */
        const char *bare = (ro && *ro) ? ro : NULL;
        const char *lst = (list && *list) ? list : NULL;
        if (!bare && fromfile && *fromfile) {
            if (strchr(fromfile, '='))
                lst = fromfile;
            else
                bare = fromfile;
        }
        ck[0] = 0;
        if (bare) snprintf(ck, cap, ".ROBLOSECURITY=%s", bare);
        if (lst) {
            size_t used = strlen(ck);
            if (used && used + 2 < cap) {
                ck[used++] = ';';
                ck[used++] = ' ';
                ck[used] = 0;
            }
            snprintf(ck + strlen(ck), cap - strlen(ck), "%s", lst);
        }
        /* Browser tracker id: only when the caller did not supply one itself. */
        if (btid && *btid && !strstr(ck, "RBXEventTrackerV2")) {
            size_t used = strlen(ck);
            if (used && used + 2 < cap) {
                ck[used++] = ';';
                ck[used++] = ' ';
                ck[used] = 0;
            }
            snprintf(ck + strlen(ck), cap - strlen(ck),
                     "RBXEventTrackerV2=browserid=%s", btid);
        }
    }
    free(fromfile);
    return ck;
}

int pbx_bootstrap(void *handle, int level, const char *version) {
    if (level < 1) return 0;
    JavaVM *vm = pbx_jni_vm();
    JNIEnv *env = pbx_jni_env();

    jint (*onload)(JavaVM *, void *) =
        (jint (*)(JavaVM *, void *))req_sym(handle, "JNI_OnLoad", 0);
    if (onload) {
        jint ver = onload(vm, NULL);
        fprintf(stderr, "[boot] JNI_OnLoad -> 0x%x\n", (unsigned)ver);
    } else {
        fprintf(stderr, "[boot] FATAL: no JNI_OnLoad\n");
        return -1;
    }
    if ((*env)->ExceptionCheck(env)) {
        fprintf(stderr, "[boot] exception pending after JNI_OnLoad\n");
        (*env)->ExceptionDescribe(env);
        (*env)->ExceptionClear(env);
    }
    if (level < 2) return 0;

    const char *files = getenv("PBX_FILES_DIR");
    const char *external = getenv("PBX_EXTERNAL_DIR");
    const char *assets = getenv("PBX_ASSETS_DIR");
    if (!files || !external || !assets) {
        fprintf(stderr, "[boot] missing PBX_*_DIR env (files=%p external=%p assets=%p)\n",
                (const void *)files, (const void *)external, (const void *)assets);
        return -1;
    }
    if (!version) version = "0.0.0.0";

    provision_ca_bundle(files, assets);

    jclass settings = boot_class(env, "com/roblox/engine/jni/NativeSettingsInterface");
    call_str(handle, env, settings,
             "Java_com_roblox_engine_jni_NativeSettingsInterface_nativeSetFilesDirectory",
             files);
    call_str(handle, env, settings,
             "Java_com_roblox_engine_jni_NativeSettingsInterface_nativeSetExternalDirectory",
             external);
    /* The Java client pushes the cache/preferences paths here (Lsg/y0;.T0/.W0).
     * RbxStorage derives its database location from the cache directory. */
    const char *cache = getenv("PBX_CACHE_DIR");
    if (cache)
        call_str(handle, env, settings,
                 "Java_com_roblox_engine_jni_NativeSettingsInterface_nativeSetCacheDirectory",
                 cache);
    const char *prefs = getenv("PBX_PREFERENCES_FILE");
    if (prefs)
        call_str(handle, env, settings,
                 "Java_com_roblox_engine_jni_NativeSettingsInterface_nativeSetPreferencesFile",
                 prefs);
    call_str2(handle, env, settings,
              "Java_com_roblox_engine_jni_NativeSettingsInterface_nativeSetBaseDataDirectories",
              files, external);
    /* The client also hands the engine its web and API base URLs here; without
     * the API base the HTTP layer derives API hosts as a bare label. */
    const char *baseurl = getenv("PBX_BASE_URL");
    const char *apibase = getenv("PBX_API_BASE_URL");
    call_str2(handle, env, settings,
              "Java_com_roblox_engine_jni_NativeSettingsInterface_nativeSetBaseUrl",
              baseurl && *baseurl ? baseurl : "https://www.roblox.com",
              apibase && *apibase ? apibase : "https://apis.roblox.com");
    /* On a device this comes from the Java system properties http.proxyHost /
     * http.proxyPort and defaults to "no proxy". Leaving it unset leaves the
     * engine's HTTP client pointing at whatever the field happened to hold. */
    const char *proxy = getenv("PBX_HTTP_PROXY_HOST");
    const char *proxyport = getenv("PBX_HTTP_PROXY_PORT");
    call_str_long(handle, env, settings,
                  "Java_com_roblox_engine_jni_NativeSettingsInterface_nativeSetHttpClientProxy",
                  proxy ? proxy : "", proxyport ? strtol(proxyport, NULL, 10) : 0);
    call_str(handle, env, settings,
             "Java_com_roblox_engine_jni_NativeSettingsInterface_nativeSetRobloxVersion",
             version);
    call_str(handle, env, settings,
             "Java_com_roblox_engine_jni_NativeSettingsInterface_nativeSetRobloxChannel",
             "production");

    jclass activity = boot_class(env, "com/roblox/client/startup/MainGameActivity");
    /* The engine resolves `rbxasset://...` against this path directly, so it has
     * to be the APK's content root (assets/content), not the assets root. */
    const char *assetpath = getenv("PBX_CONTENT_DIR");
    call_str(handle, env, activity,
             "Java_com_roblox_client_startup_MainGameActivity_nativeSetAssetPath",
             assetpath ? assetpath : assets);

    /* Client settings. The client-settings initialiser does NOT take
     * directory paths: the Java side calls
     *   nativeInitClientSettings(settingsJson, overridesJson, signature)
     * (Lwh/e$f;->a, backed by the "ClientSettingsRequest" response plus the
     * X-Signature-Ed25519 header) and the engine parses both strings as JSON,
     * looking for the "applicationSettings" member of the first. Feeding it
     * paths therefore fails the parse, every FFlag stays at its compiled-in
     * default and nothing in [FLog::ClientSettings] is ever logged.
     *
     * It is applied *after* PBX_POKE (further down) so the [ClientSettings] /
     * [AndroidGLView] diagnostics -- whose categories are otherwise compiled
     * out -- are visible while it runs. */
    jclass gl = boot_class(env, "com/roblox/engine/jni/NativeGLInterface");
    if (level < 3) return 0;

    jclass cbs = boot_class(
        env, "com/roblox/universalapp/activitylifecyclecallbacks/JNIActivityLifecycleCallbacks");
    call_str(handle, env, cbs,
             "Java_com_roblox_universalapp_activitylifecyclecallbacks_"
             "JNIActivityLifecycleCallbacks_nativeOnCreated",
             "{}");
    if (level < 4) return 0;

    ObjFn set_init = (ObjFn)req_sym(
        handle, "Java_com_roblox_client_startup_MainGameActivity_nativeAppBridgeSetInitParams", 0);
    if (set_init && activity) {
        jobject o = (*env)->AllocObject(env, activity);
        set_init(env, activity, o);
        fprintf(stderr, "[boot] nativeAppBridgeSetInitParams(fake activity) ok\n");
    }
    if (level < 5) return 0;

    /* FFlags. The Java layer calls this before starting the app; the engine's
     * TaskScheduler refuses to come up until the flag system reports itself
     * loaded ("Can't initialize the TaskScheduler before flags have been
     * loaded"). We pass an empty override list, so the engine's built-in
     * defaults apply. */
    ArrFn flags_init = (ArrFn)req_sym(
        handle,
        "Java_com_roblox_client_flags_FlagJniInterface_nativeInitializeNativeFlags", 0);
    if (flags_init) {
        jclass flagcls = boot_class(env, "com/roblox/client/flags/FlagJniInterface");
        jclass strcls = boot_class(env, "java/lang/String");
        /* Debug hook: PBX_FLAG_NAMES is a comma-separated list of flag names to
         * ask the engine to resolve and register (the engine reads each value
         * back through the Java flag provider). Useful for turning on engine
         * diagnostics such as DFLog::HttpTrace. Defaults to an empty list so
         * the engine's built-in defaults apply. */
        const char *spec = getenv("PBX_FLAG_NAMES");
        int n = 0;
        if (spec && *spec) {
            for (const char *p = spec; *p; p++) n += (*p == ',');
            n += 1;
        }
        jobjectArray names =
            strcls ? (*env)->NewObjectArray(env, n, strcls, NULL) : NULL;
        if (names && n > 0) {
            const char *p = spec;
            for (int i = 0; i < n; i++) {
                const char *comma = strchr(p, ',');
                size_t len = comma ? (size_t)(comma - p) : strlen(p);
                char *one = (char *)alloca(len + 1);
                memcpy(one, p, len);
                one[len] = 0;
                (*env)->SetObjectArrayElement(env, names, i,
                                              (*env)->NewStringUTF(env, one));
                p = comma ? comma + 1 : p + len;
            }
        }
        if (flagcls && names) {
            jobject r = flags_init(env, flagcls, names);
            fprintf(stderr, "[boot] nativeInitializeNativeFlags ok (n=%d result=%p)\n",
                    n, (void *)r);
        }
    }
    /* ...and tell the engine the flag system is ready to be used. */
    pbx_flags_mark_loaded(handle);
    pbx_debug_poke(handle);
    pbx_debug_dump_cats(handle);
    pbx_debug_poke_flag(handle);

    /* Client settings: hand the engine the settings document it would normally
     * have fetched over HTTP. Done here (after PBX_POKE) so the
     * [FLog::ClientSettings] / [AndroidGLView] diagnostics are live. */
    {
        Str3Fn init3 = (Str3Fn)req_sym(
            handle, "Java_com_roblox_engine_jni_NativeGLInterface_nativeInitClientSettings", 0);
        if (init3 && gl) {
            /* PBX_CLIENT_SETTINGS_FILE points at the ClientSettingsRequest
             * response (workspace/cache/clientsettings.json, fetched by ./pbx).
             * It is ~1.4MB of applicationSettings -- too big for an env var --
             * and the engine picks everything from the join transport to
             * prefetch limits out of it. PBX_CLIENT_SETTINGS (inline JSON) stays
             * as a debug hook and wins when set. */
            char *cs = NULL;
            const char *inline_cs = getenv("PBX_CLIENT_SETTINGS");
            if (inline_cs && *inline_cs) {
                cs = strdup(inline_cs);
            } else {
                const char *file = getenv("PBX_CLIENT_SETTINGS_FILE");
                if (file && *file) {
                    FILE *f = fopen(file, "rb");
                    if (f) {
                        fseek(f, 0, SEEK_END);
                        long n = ftell(f);
                        fseek(f, 0, SEEK_SET);
                        if (n > 0) {
                            cs = (char *)malloc((size_t)n + 1);
                            if (cs && fread(cs, 1, (size_t)n, f) == (size_t)n)
                                cs[n] = 0;
                            else {
                                free(cs);
                                cs = NULL;
                            }
                        }
                        fclose(f);
                    }
                    if (!cs)
                        fprintf(stderr, "[boot] client settings file unreadable: %s\n", file);
                }
            }
            if (!cs) cs = strdup("{\"applicationSettings\":{}}");
            const char *ov = getenv("PBX_CLIENT_FLAGS");
            if (!ov || !*ov) ov = "{}";
            /* The Java layer forwards the X-Signature-Ed25519 response header. */
            const char *sig = getenv("PBX_CLIENT_SETTINGS_SIG");
            if (!sig) sig = "";
            init3(env, gl, (*env)->NewStringUTF(env, cs),
                  (*env)->NewStringUTF(env, ov), (*env)->NewStringUTF(env, sig));
            fprintf(stderr,
                    "[boot] nativeInitClientSettings(settings=%zuB, overrides=%zuB, sig=%zuB) ok\n",
                    strlen(cs), strlen(ov), strlen(sig));
            free(cs);
        }
    }

    /* Session cookies: see pbx_session_cookies(). Done here, before global init
     * and the app-bridge start, so the CookieJar is populated before the app
     * shell issues its first authenticated request (app-launch-info). */
    {
        char *ck = pbx_session_cookies();
        if (ck) {
            jclass si = boot_class(env, "com/roblox/engine/jni/NativeSettingsInterface");
            const char *url = getenv("PBX_COOKIE_URL");
            if (!url || !*url) url = "https://www.roblox.com";
            Str2Fn setmulti = (Str2Fn)req_sym(
                handle,
                "Java_com_roblox_engine_jni_NativeSettingsInterface_nativeSetMultipleCookies",
                0);
            if (setmulti && si) {
                setmulti(env, si, (*env)->NewStringUTF(env, url),
                         (*env)->NewStringUTF(env, ck));
                fprintf(stderr, "[boot] nativeSetMultipleCookies(%s, %zuB) ok\n", url,
                        strlen(ck));
                if ((*env)->ExceptionCheck(env)) {
                    fprintf(stderr, "[boot] exception after nativeSetMultipleCookies\n");
                    (*env)->ExceptionClear(env);
                }
                /* Read the jar back: if the injected domain does not cover the
                 * hosts the engine actually talks to, this shows it at once.
                 * The cookie value itself is never printed. */
                typedef jstring (*GetForDomainFn)(JNIEnv *, jclass, jstring);
                GetForDomainFn get_for_domain = (GetForDomainFn)req_sym(
                    handle,
                    "Java_com_roblox_engine_jni_NativeSettingsInterface_"
                    "nativeGetCookiesForDomain",
                    1);
                if (get_for_domain) {
                    const char *probe = getenv("PBX_COOKIE_PROBE");
                    if (!probe || !*probe)
                        probe = "https://users.roblox.com/v1/users/authenticated/"
                                "app-launch-info";
                    jstring r = get_for_domain(env, si, (*env)->NewStringUTF(env, probe));
                    if (r) {
                        const char *s = (*env)->GetStringUTFChars(env, r, NULL);
                        size_t n = s ? strlen(s) : 0;
                        fprintf(stderr,
                                "[boot] jar readback for %s: %zuB, has .ROBLOSECURITY=%s, "
                                "format=%s\n",
                                probe, n,
                                (s && strstr(s, ".ROBLOSECURITY")) ? "yes" : "no",
                                (s && strchr(s, '\t')) ? "netscape" :
                                (s && strchr(s, '=')) ? "pairs" : "empty");
                        if (s) (*env)->ReleaseStringUTFChars(env, r, s);
                    } else {
                        fprintf(stderr, "[boot] jar readback for %s: (null)\n", probe);
                    }
                    if ((*env)->ExceptionCheck(env)) {
                        fprintf(stderr, "[boot] exception during jar readback\n");
                        (*env)->ExceptionClear(env);
                    }
                }
            }
            memset(ck, 0, strlen(ck));   /* keep the session out of a core dump */
            free(ck);
        }
    }

    /* Engine global init. The Java app runs `wh.e.E(Context)` before the
     * app-bridge V2 calls; it is `LoggingProtocol(update_native_settings_begin)
     * -> nativeGameGlobalInit() -> nativeUpdateAdapterInit()`. Skipping it
     * leaves engine globals default-constructed and the later DataModel /
     * ContentProvider setup walks a null intrusive pointer (RSL panic). */
    VoidFn global_init = (VoidFn)req_sym(
        handle, "Java_com_roblox_engine_jni_NativeGLInterface_nativeGameGlobalInit", 0);
    if (global_init) {
        global_init(env, gl);
        fprintf(stderr, "[boot] nativeGameGlobalInit ok\n");
        if ((*env)->ExceptionCheck(env)) {
            fprintf(stderr, "[boot] exception after nativeGameGlobalInit\n");
            (*env)->ExceptionClear(env);
        }
    }

    /* App-bridge V2: the engine reads its parameters back off the Java object
     * we pass (see app_bridge.c) and, through params.surface(), picks up the
     * ANativeWindow the loader bound. Starting the app is what creates the
     * render view and drives EGL, i.e. the first frame. */
    ObjFn v2_init = (ObjFn)req_sym(
        handle,
        "Java_com_roblox_engine_jni_NativeGLInterface_nativeAppBridgeV2InitWithParams", 0);
    ObjFn v2_start = (ObjFn)req_sym(
        handle,
        "Java_com_roblox_engine_jni_NativeGLInterface_nativeAppBridgeV2StartAppWithParams", 0);
    if (activity && (v2_init || v2_start)) {
        jobject params = (*env)->AllocObject(env, activity);
        if (v2_init && params) {
            v2_init(env, gl, params);
            fprintf(stderr, "[boot] nativeAppBridgeV2InitWithParams ok\n");
            if ((*env)->ExceptionCheck(env)) {
                fprintf(stderr, "[boot] exception after V2InitWithParams\n");
                (*env)->ExceptionClear(env);
            }
        }
        if (v2_start && params) {
            v2_start(env, gl, params);
            fprintf(stderr, "[boot] nativeAppBridgeV2StartAppWithParams ok\n");
            if ((*env)->ExceptionCheck(env)) {
                fprintf(stderr, "[boot] exception after V2StartAppWithParams\n");
                (*env)->ExceptionClear(env);
            }
        }
    }

    /* The Java app shell hands its Android Surface to the engine before the
     * DataModel exists (Lwh/e;->H(Surface, F dpiScale, I wMm, I hMm) ->
     * NativeGLInterface.nativeAppBridgeV2UpdateSurfaceAppWithPlatformParams).
     * With no Surface the engine never creates the window/input context, so
     * every later nativePassInput is dropped on the `[ctx+2464] == NULL`
     * check. We pass the fake android.view.Surface (ANativeWindow_fromSurface
     * maps it back to the window the loader bound) plus a PlatformParams object
     * whose fields the fake JVM serves from its value table. */
    {
        typedef void (*SurfaceParamsFn)(JNIEnv *, jclass, jobject, jobject);
        SurfaceParamsFn upd = (SurfaceParamsFn)req_sym(
            handle,
            "Java_com_roblox_engine_jni_NativeGLInterface_"
            "nativeAppBridgeV2UpdateSurfaceAppWithPlatformParams",
            1);
        if (upd) {
            jobject surface = (jobject)pbx_obj_new("android/view/Surface");
            jobject pp = (jobject)pbx_obj_new("com/roblox/engine/jni/model/PlatformParams");
            upd(env, gl, surface, pp);
            fprintf(stderr, "[boot] nativeAppBridgeV2UpdateSurfaceAppWithPlatformParams ok\n");
            if ((*env)->ExceptionCheck(env)) {
                fprintf(stderr, "[boot] exception after UpdateSurfaceApp\n");
                (*env)->ExceptionClear(env);
            }
        }
    }

    /* Stand up the Java half of the engine's WebView message-bus protocol
     * before the Lua app starts: the app asks whether a webview platform is
     * available while it boots, and in-app browser pages (server list, ...)
     * are routed through this protocol. See jni/webview.c. */
    pbx_webview_init(handle);

    /* Same story for the experience Play button: the app shell publishes its
     * launch request on the message bus, and the Java ExperienceProtocol that
     * would have received it does not exist here. Subscribe in its place. */
    pbx_launch_init(handle);

    /* `wh.e.F(surface)` returning into `ActivityNativeMain.loadDataModel()`,
     * which then calls `nativeAppBridgeStartLuaAppDM()` to create the
     * DataModel/AppShell the renderer paints. */
    VoidFn start_lua = (VoidFn)req_sym(
        handle, "Java_com_roblox_engine_jni_NativeGLInterface_nativeAppBridgeStartLuaAppDM", 0);
    if (start_lua) {
        start_lua(env, gl);
        fprintf(stderr, "[boot] nativeAppBridgeStartLuaAppDM ok\n");
        if ((*env)->ExceptionCheck(env)) {
            fprintf(stderr, "[boot] exception after nativeAppBridgeStartLuaAppDM\n");
            (*env)->ExceptionClear(env);
        }
    }

    /* `./pbx join <placeId>`: drive the engine's own start-game entry point.
     * The real client calls it from the activity's surfaceCreated — i.e. as
     * soon as a Surface exists, before the app-shell DataModel is ready — so
     * that is where it belongs for a cold-start join (PBX_JOIN_AT=0, the
     * default).  A positive PBX_JOIN_AT defers it to the main loop instead. */
    if (pbx_join_armed()) {
        const char *ja = getenv("PBX_JOIN_AT");
        double at = (ja && *ja) ? atof(ja) : 0.0;
        if (at <= 0) pbx_join_start(handle);
    }

    /* Escape hatch: call further engine natives by short name, e.g.
     * PBX_EXTRA_CALLS="NativeReportingInterface_applicationForegrounded,
     * NativeGLInterface_nativeOnFragmentStart". Used to bisect which lifecycle
     * notifications the engine needs (the Java app drives these itself).
     * Up to four string arguments may be supplied after a ':', separated by
     * '|', e.g. "NativeGLInterface_nativeAppBridgeV2SendAppEventOnAppReady:a|b". */
    {
        const char *extra = getenv("PBX_EXTRA_CALLS");
        if (extra && *extra) {
            char buf[1024];
            snprintf(buf, sizeof buf, "%s", extra);
            for (char *tok = strtok(buf, ","); tok; tok = strtok(NULL, ",")) {
                while (*tok == ' ') tok++;
                char *args = strchr(tok, ':');
                if (args) *args++ = '\0';
                char shortname[256], clsname[300];
                snprintf(shortname, sizeof shortname, "%s", tok);
                char *us = strchr(shortname, '_');
                if (!us) { fprintf(stderr, "[boot] extra: bad name %s\n", tok); continue; }
                *us = '\0';
                snprintf(clsname, sizeof clsname, "com/roblox/engine/jni/%s", shortname);
                char sym[512];
                snprintf(sym, sizeof sym, "Java_com_roblox_engine_jni_%s", tok);
                void *fn = req_sym(handle, sym, 1);
                if (!fn) { fprintf(stderr, "[boot] extra: no native %s\n", sym); continue; }
                jclass k = boot_class(env, clsname);
                if (!k) continue;
                jstring a[4] = {NULL, NULL, NULL, NULL};
                int nargs = 0;
                if (args) {
                    /* split on '|'; empty fields become empty strings (the
                     * engine's app events carry several possibly-empty slots) */
                    for (char *v = args; v && nargs < 4;) {
                        char *bar = strchr(v, '|');
                        if (bar) *bar = '\0';
                        a[nargs++] = (*env)->NewStringUTF(env, v);
                        v = bar ? bar + 1 : NULL;
                    }
                }
                typedef void (*Str4Fn)(JNIEnv *, jclass, jstring, jstring, jstring, jstring);
                ((Str4Fn)fn)(env, k, a[0], a[1], a[2], a[3]);
                fprintf(stderr, "[boot] extra call %s ok (%d args)\n", tok, nargs);
                if ((*env)->ExceptionCheck(env)) {
                    fprintf(stderr, "[boot] extra call %s threw\n", tok);
                    (*env)->ExceptionClear(env);
                }
            }
        }
    }
    return 0;
}

/* ---- surface (re)notification on window resize ---------------------------
 *
 * The engine caches the surface geometry: it calls ANativeWindow_getWidth/Height
 * and eglQuerySurface(EGL_WIDTH/HEIGHT) exactly once, when the Java app shell
 * hands it the Surface (nativeAppBridgeV2UpdateSurface*WithPlatformParams). After
 * a compositor-driven resize the cached size is stale, so the renderer keeps its
 * old viewport/FBOs and the freshly grown buffer shows stale rows.
 *
 * The Java activity re-runs that same surface handoff from its
 * SurfaceHolder.Callback.surfaceChanged, so re-issuing the call with the same
 * (fake) Surface — whose ANativeWindow now reports the new size — is the
 * faithful equivalent. Costs a few microseconds and only runs on resize. */
static int update_surface(void *handle, const char *variant) {
    if (!handle) return -1;
    JNIEnv *env = pbx_jni_env();
    jclass gl = boot_class(env, "com/roblox/engine/jni/NativeGLInterface");
    if (!gl) return -1;

    typedef void (*Fn)(JNIEnv *, jclass, jobject, jobject);
    char name[160];
    snprintf(name, sizeof name,
             "Java_com_roblox_engine_jni_NativeGLInterface_native"
             "AppBridgeV2UpdateSurface%sWithPlatformParams", variant);
    Fn fn = (Fn)req_sym(handle, name, 1);
    if (!fn) return -1;

    jobject surface = pbx_app_surface();
    jobject pp = (jobject)pbx_obj_new("com/roblox/engine/jni/model/PlatformParams");
    fn(env, gl, surface, pp);
    if ((*env)->ExceptionCheck(env)) {
        fprintf(stderr, "[boot] exception after %s surface update\n", variant);
        (*env)->ExceptionClear(env);
    }
    return 0;
}

int pbx_bootstrap_notify_surface(void *handle) {
    /* Prefer the Game variant while a game is running: that is the surface the
     * renderer is actually drawing into after a join. */
    return update_surface(handle, pbx_join_armed() ? "Game" : "App");
}

/* ---- app restoration after leaving a game ---------------------------------
 *
 * When a game session ends the engine calls gameDidLeave (fake_jvm.c). The
 * real client's Java shell answers it with ExperienceSession.finishGame ->
 * wh/h0.j -> wh/y, which posts onto the game shell's executor: stopDataModel
 * (wh/h0.E) + nativeAppBridgeV2LeaveGame; the fragment removal's
 * surfaceDestroyed adds nativeAppBridgeV2PauseGame, and the app view's
 * surfaceChanged re-runs nativeAppBridgeV2UpdateSurfaceAppWithPlatformParams.
 * Skipping the LeaveGame/PauseGame half leaves the app shell without input:
 * taps are forwarded (the per-kind gates stay populated) but go nowhere, while
 * rendering and resize keep working. We replay the sequence here - the
 * LeaveGame/PauseGame pair on a detached worker (the client posts them to an
 * executor; running LeaveGame inline on any single thread deadlocks), the
 * surface re-handoff from the loader's main loop, which owns all object-model
 * work. */
static void *g_lib;
static volatile int g_leave_pending;
static volatile int g_leave_worker_done;
static volatile int g_leave_surface_done;
static volatile long g_leave_at_ns;

void pbx_bootstrap_set_lib(void *handle) {
    if (handle) g_lib = handle;
}

void pbx_bootstrap_game_did_leave(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    g_leave_at_ns = now.tv_sec * 1000L + now.tv_nsec / 1000000L;
    g_leave_pending = 1;
}

/* LeaveGame on the real client is posted to the game shell's executor
 * (wh/h0.j -> wh/y -> wh/h0.t = stopDataModel + nativeAppBridgeV2LeaveGame),
 * never run inline on the callback thread - calling it from the loop thread
 * deadlocks (it waits on the main thread, which is us). A detached worker
 * plays that executor. */
static void *leave_worker(void *arg) {
    (void)arg;
    JNIEnv *env = pbx_jni_env();
    jclass gl = boot_class(env, "com/roblox/engine/jni/NativeGLInterface");
    if (gl) {
        typedef void (*Fn)(JNIEnv *, jclass);
        /* Executor order: finishGame (ExperienceSession.D(true)) runs
         * applicationForegrounded + h0(true) = gameBackgrounded +
         * nativeOnExperienceSessionPause before posting LeaveGame; the
         * framework's surfaceDestroyed adds PauseGame (wh/h0.z -> wh/h0.F).
         * Skipping the foreground/pause pair leaves the app shell's input
         * context dead after the game exits. */
        static const char *const k_fns[] = {
            "Java_com_roblox_engine_jni_NativeReportingInterface_"
            "applicationForegrounded",
            "Java_com_roblox_engine_jni_NativeReportingInterface_"
            "gameBackgrounded",
            "Java_com_roblox_engine_jni_NativeGLInterface_"
            "nativeOnExperienceSessionPause",
            "Java_com_roblox_engine_jni_NativeGLInterface_"
            "nativeAppBridgeV2LeaveGame",
            "Java_com_roblox_engine_jni_NativeGLInterface_"
            "nativeAppBridgeV2PauseGame",
        };
        for (unsigned i = 0; i < sizeof k_fns / sizeof k_fns[0]; i++) {
            Fn fn = (Fn)req_sym(g_lib, k_fns[i], 1);
            if (!fn) continue;
            fn(env, gl);
            if ((*env)->ExceptionCheck(env)) {
                fprintf(stderr, "[boot] exception after %s\n",
                        strrchr(k_fns[i], '_') + 1);
                (*env)->ExceptionClear(env);
            }
        }
    }
    g_leave_worker_done = 1;
    return NULL;
}

int pbx_bootstrap_game_did_leave_tick(void) {
    if (!g_lib) return 0;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    long t = now.tv_sec * 1000L + now.tv_nsec / 1000000L;

    /* The callback fires while the engine is still tearing the game down;
     * give it a beat before the teardown calls, like the real client would
     * (finishGame is not same-frame with the session end either). */
    if (g_leave_pending && t - g_leave_at_ns >= 250) {
        g_leave_pending = 0;
        pthread_t th;
        pthread_attr_t a;
        pthread_attr_init(&a);
        pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
        if (pthread_create(&th, &a, leave_worker, NULL) != 0)
            fprintf(stderr, "[boot] leave worker spawn FAILED\n");
        pthread_attr_destroy(&a);
    }

    /* Once the game is out, replay the app fragment's un-hide: the client's
     * wh/a.P0(false) re-issues StartAppWithParams (wh/e.F) before the app
     * surfaceChanged re-runs UpdateSurfaceApp — StartApp is what re-arms the
     * app shell's input routing, so taps on Home die without it. Both calls
     * go from the loop thread, which owns all object-model work. */
    if (g_leave_worker_done && !g_leave_surface_done) {
        g_leave_surface_done = 1;
        JNIEnv *env = pbx_jni_env();
        jclass gl = boot_class(env, "com/roblox/engine/jni/NativeGLInterface");
        jclass activity = boot_class(env, "com/roblox/client/startup/MainGameActivity");
        if (gl && activity) {
            typedef void (*ObjFn)(JNIEnv *, jclass, jobject);
            ObjFn start = (ObjFn)req_sym(
                g_lib,
                "Java_com_roblox_engine_jni_NativeGLInterface_"
                "nativeAppBridgeV2StartAppWithParams", 1);
            if (start) {
                jobject params = (*env)->AllocObject(env, activity);
                start(env, gl, params);
                fprintf(stderr, "[boot] app restart (StartAppWithParams) after leave\n");
                if ((*env)->ExceptionCheck(env)) {
                    fprintf(stderr, "[boot] exception after app restart\n");
                    (*env)->ExceptionClear(env);
                }
            }
        }
        update_surface(g_lib, "App");
        fprintf(stderr, "[boot] app surface restored after gameDidLeave\n");
        return 1;
    }
    return 0;
}
