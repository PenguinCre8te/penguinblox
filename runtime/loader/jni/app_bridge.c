/* Java-side app-bridge surface expected by the engine.
 *
 * Roblox's Android client drives the engine from Java:
 *
 *   MainGameActivity / app-bridge params object
 *     baseURL(), userAgent(), platformParams(), isTablet(), isPotato(),
 *     isVrDevice(), isTouchDevice(), assetFolderPath(), dpiScale(),
 *     buildVariant(), surface(), vrContext()
 *
 *   NativeGLInterface.nativeAppBridgeV2InitWithParams(params)
 *   NativeGLInterface.nativeAppBridgeV2StartAppWithParams(params)
 *
 * The engine reads those getters back through JNI (GetObjectClass + GetMethodID
 * on the object we pass) and, via params.surface(), obtains an
 * android.view.Surface which it converts with ANativeWindow_fromSurface().
 * Our libandroid shim maps that to the window the loader created, so
 * implementing these getters is what connects the engine to EGL/Wayland.
 */
#define _GNU_SOURCE
#include "anw_contract.h"
#include "fake_jvm.h"

#include <arpa/inet.h>
#include <ifaddrs.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>

/* class the engine introspects for the app-bridge parameters */
#define ACTIVITY "com/roblox/client/startup/MainGameActivity"

static PbxObject *g_surface;

/* ---- string / scalar getters ---- */

static jobject mkstr(const char *s) { return (jobject)pbx_obj_new_string(s ? s : ""); }

static jobject impl_baseURL(JNIEnv *e, jobject self, const jvalue *a) {
    (void)e; (void)self; (void)a;
    const char *v = getenv("PBX_BASE_URL");
    return mkstr(v && *v ? v : "https://www.roblox.com");
}

static jobject impl_userAgent(JNIEnv *e, jobject self, const jvalue *a) {
    (void)e; (void)self; (void)a;
    const char *v = getenv("PBX_ROBLOX_VERSION");
    char buf[128];
    snprintf(buf, sizeof buf, "Roblox/Android/%s", v ? v : "2.742.1059");
    return mkstr(buf);
}

static jobject impl_assetFolderPath(JNIEnv *e, jobject self, const jvalue *a) {
    (void)e; (void)self; (void)a;
    const char *v = getenv("PBX_CONTENT_DIR");
    if (!v) v = getenv("PBX_ASSETS_DIR");
    return mkstr(v ? v : "");
}

static jobject impl_buildVariant(JNIEnv *e, jobject self, const jvalue *a) {
    (void)e; (void)self; (void)a;
    return mkstr("production");
}

static jboolean impl_false(JNIEnv *e, jobject self, const jvalue *a) {
    (void)e; (void)self; (void)a;
    return 0;
}

/* The Java-visible Activity methods must agree with the PlatformParams fields
 * the engine also reads (isTouchDevice / dpiScale); in the desktop profile the
 * old hardcoded 1 / 2.0 left TouchEnabled true and halved every pointer
 * coordinate. */
static jboolean impl_isTouchDevice(JNIEnv *e, jobject self, const jvalue *a) {
    (void)e; (void)self; (void)a;
    return pbx_desktop_profile() ? 0 : 1;
}

static jfloat impl_dpiScale(JNIEnv *e, jobject self, const jvalue *a) {
    (void)e; (void)self; (void)a;
    return pbx_default_dpi_scale();
}

/* ---- object getters ---- */

/* params.surface() -> android.view.Surface. The shim ignores the value; the
 * engine only needs a non-NULL Surface to call ANativeWindow_fromSurface(). */
static jobject impl_surface(JNIEnv *e, jobject self, const jvalue *a) {
    (void)e; (void)self; (void)a;
    static int logged;
    if (!g_surface) g_surface = pbx_obj_new("android/view/Surface");
    if (!logged++) fprintf(stderr, "[boot] engine requested Surface -> handing it our window\n");
    return (jobject)g_surface;
}

/* the same Surface object, for the game-join params (join.c) */
jobject pbx_app_surface(void) {
    if (!g_surface) g_surface = pbx_obj_new("android/view/Surface");
    return (jobject)g_surface;
}

/* params.platformParams() -> com.roblox.engine.jni.model.PlatformParams */
static jobject impl_platformParams(JNIEnv *e, jobject self, const jvalue *a) {
    (void)e; (void)self; (void)a;
    return (jobject)pbx_obj_new("com/roblox/engine/jni/model/PlatformParams");
}

/* params.vrContext() -> android.app.Activity (none: no VR) */
static jobject impl_vrContext(JNIEnv *e, jobject self, const jvalue *a) {
    (void)e; (void)self; (void)a;
    return NULL;
}

/* NativeGLJavaInterface.getDeviceStaticParams() -> DeviceStaticParams.
 *
 * The engine reads the device's OS version out of this object and compares it
 * with DFStringAndroidDeprecationMinUpgrade (26) / FIntGraphicsVulkanMinAndroid
 * Version (25).  Returning NULL makes it treat the device as ancient: Vulkan
 * stays off and the app shows the "update your device" takeover. */
static jobject impl_deviceStaticParams(JNIEnv *e, jobject self, const jvalue *a) {
    (void)e; (void)self; (void)a;
    return (jobject)pbx_obj_new("com/roblox/engine/jni/model/DeviceStaticParams");
}

/* ---- NativeUserJavaInterface / NativeLocaleJavaInterface ---- */

static jlong impl_userId(JNIEnv *e, jobject self, const jvalue *a) {
    (void)e; (void)self; (void)a;
    const char *v = getenv("PBX_USER_ID");
    if (v && *v) {
        char *end = NULL;
        long long id = strtoll(v, &end, 10);
        if (end && *end == 0) return (jlong)id;
    }
    return 1;
}

static jint impl_membership(JNIEnv *e, jobject self, const jvalue *a) {
    (void)e; (void)self; (void)a;
    return 0; /* None */
}

static jobject impl_username(JNIEnv *e, jobject self, const jvalue *a) {
    (void)e; (void)self; (void)a;
    const char *v = getenv("PBX_USERNAME");
    return mkstr(v && *v ? v : "PenguinBlox");
}

static jobject impl_displayName(JNIEnv *e, jobject self, const jvalue *a) {
    (void)e; (void)self; (void)a;
    const char *v = getenv("PBX_DISPLAY_NAME");
    if (!v || !*v) v = getenv("PBX_USERNAME");
    return mkstr(v && *v ? v : "PenguinBlox");
}

static jobject impl_theme(JNIEnv *e, jobject self, const jvalue *a) {
    (void)e; (void)self; (void)a;
    return mkstr("dark");
}

static jobject impl_platformName(JNIEnv *e, jobject self, const jvalue *a) {
    (void)e; (void)self; (void)a;
    return mkstr("android");
}

static jobject impl_locale(JNIEnv *e, jobject self, const jvalue *a) {
    (void)e; (void)self; (void)a;
    return mkstr("en-US");
}

static jobject impl_locale_us(JNIEnv *e, jobject self, const jvalue *a) {
    (void)e; (void)self; (void)a;
    return mkstr("en_us");
}

/* SessionReporterJavaInterface.getLastLoggedInUser[Id](): the Java shell keeps
 * a record of the account that is signed in (it survives process death), and
 * the engine folds it into the UserInfo handed to
 * SingleSurfaceAppImpl::initializeLuaAppWithLoggedInUser. Returning NULL left
 * that record empty, so the app shell came up with an empty user. */
static jobject impl_lastUsername(JNIEnv *e, jobject self, const jvalue *a) {
    (void)e; (void)self; (void)a;
    const char *v = getenv("PBX_USERNAME");
    return mkstr(v && *v ? v : "PenguinBlox");
}

static jobject impl_lastUserId(JNIEnv *e, jobject self, const jvalue *a) {
    (void)e; (void)self; (void)a;
    const char *v = getenv("PBX_USER_ID");
    return mkstr(v && *v ? v : "1");
}

static jobject impl_classLoader(JNIEnv *e, jobject self, const jvalue *a) {
    (void)e; (void)self; (void)a;
    return NULL;
}

/* SessionReporterJavaInterface: the engine resolves the *files directory*
 * through this interface (getFilesDir) and feeds it to RbxStorage. Returning
 * NULL made RbxStorage log "Failed to get cache directory: Path does not exist:
 * \"\"" and disable its whole subsystem (Critical), which the HTTP client
 * depends on for its cookie/cache storage. */
static jobject impl_filesDir(JNIEnv *e, jobject self, const jvalue *a) {
    (void)e; (void)self; (void)a;
    const char *v = getenv("PBX_FILES_DIR");
    if (!v) v = getenv("PBX_EXTERNAL_DIR");
    return mkstr(v ? v : "/tmp");
}

static jobject impl_appVersion(JNIEnv *e, jobject self, const jvalue *a) {
    (void)e; (void)self; (void)a;
    return mkstr(getenv("PBX_ROBLOX_VERSION") ? getenv("PBX_ROBLOX_VERSION") : "2.742.1059");
}

static jobject impl_null(JNIEnv *e, jobject self, const jvalue *a) {
    (void)e; (void)self; (void)a;
    return NULL;
}

static void impl_void(JNIEnv *e, jobject self, const jvalue *a) {
    (void)e; (void)self; (void)a;
}

/* NetworkUtils.getPublicIPv4Addresseses(): the Android client walks every
 * NetworkInterface, drops loopback and IPv6 addresses and joins the rest with
 * " : ". The engine's transport layer treats an empty result as "this device has
 * no usable network", in which case every request fails immediately with
 * `HttpError: DnsResolve` *without* a single connect() — which is exactly what
 * we saw before implementing this. Enumerate the host's addresses for real. */
static jobject impl_publicIPv4(JNIEnv *e, jobject self, const jvalue *a) {
    (void)e; (void)self; (void)a;
    const char *ov = getenv("PBX_PUBLIC_IPV4");
    if (ov && *ov) return mkstr(ov);

    char buf[1024];
    buf[0] = '\0';
    struct ifaddrs *ifa = NULL;
    if (getifaddrs(&ifa) == 0) {
        for (struct ifaddrs *p = ifa; p; p = p->ifa_next) {
            if (!p->ifa_addr || p->ifa_addr->sa_family != AF_INET) continue;
            const struct sockaddr_in *sin = (const struct sockaddr_in *)p->ifa_addr;
            uint32_t h = ntohl(sin->sin_addr.s_addr);
            if ((h >> 24) == 127) continue;                  /* loopback */
            if ((h & 0xffff0000u) == 0xa9fe0000u) continue;  /* link-local */
            char ip[INET_ADDRSTRLEN];
            if (!inet_ntop(AF_INET, &sin->sin_addr, ip, sizeof ip)) continue;
            if (buf[0]) strncat(buf, " : ", sizeof buf - strlen(buf) - 1);
            strncat(buf, ip, sizeof buf - strlen(buf) - 1);
        }
        freeifaddrs(ifa);
    }
    return mkstr(buf);
}

/* ------------------------------------------------------------------ */

/* java.lang.String.getBytes(...) -> byte[]. The engine's TextBox path calls
 * this (seen as an unimplemented call when the login field committed); without
 * it the bytes are null and the text never reaches the Lua side. */
static jobject impl_string_getBytes(JNIEnv *e, jobject self, const jvalue *a) {
    (void)e; (void)a;
    PbxObject *o = pbx_obj_as(self);
    const char *str = (o && o->utf8) ? o->utf8 : "";
    size_t n = strlen(str);
    PbxObject *arr = pbx_obj_new_array('B', (jsize)n);
    if (arr && arr->data && n) memcpy(arr->data, str, n);
    return (jobject)arr;
}

#define P1(C, N, S, R, F) { C, N, S, R, (void *)(F) }
#define ACT(N, S, R, F) P1(ACTIVITY, N, S, R, F)

static const PbxJniImpl k_impls[] = {
    /* java.lang.String helpers the engine calls directly */
    P1("java/lang/String", "getBytes", "(Ljava/lang/String;)[B", PBXRET_OBJ,
       impl_string_getBytes),
    P1("java/lang/String", "getBytes", "()[B", PBXRET_OBJ,
       impl_string_getBytes),

    /* app-bridge params (queried off the object we hand the engine) */
    ACT("baseURL", "()Ljava/lang/String;", PBXRET_OBJ, impl_baseURL),
    ACT("userAgent", "()Ljava/lang/String;", PBXRET_OBJ, impl_userAgent),
    ACT("platformParams", "()Lcom/roblox/engine/jni/model/PlatformParams;",
        PBXRET_OBJ, impl_platformParams),
    ACT("isTablet", "()Z", PBXRET_BOOL, impl_false),
    ACT("isPotato", "()Z", PBXRET_BOOL, impl_false),
    ACT("isVrDevice", "()Z", PBXRET_BOOL, impl_false),
    ACT("isTouchDevice", "()Z", PBXRET_BOOL, impl_isTouchDevice),
    ACT("assetFolderPath", "()Ljava/lang/String;", PBXRET_OBJ, impl_assetFolderPath),
    ACT("dpiScale", "()F", PBXRET_FLOAT, impl_dpiScale),
    ACT("buildVariant", "()Ljava/lang/String;", PBXRET_OBJ, impl_buildVariant),
    ACT("surface", "()Landroid/view/Surface;", PBXRET_OBJ, impl_surface),
    ACT("vrContext", "()Landroid/app/Activity;", PBXRET_OBJ, impl_vrContext),

    /* device info: OS version, GPU, ... (the engine's OS-deprecation checks) */
    P1("com/roblox/engine/jni/NativeGLJavaInterface", "getDeviceStaticParams",
       "()Lcom/roblox/engine/jni/model/DeviceStaticParams;", PBXRET_OBJ,
       impl_deviceStaticParams),

    /* user / locale interfaces the engine calls back into Java */
    P1("com/roblox/engine/jni/user/NativeUserJavaInterface", "getUserId", "()J",
       PBXRET_LONG, impl_userId),
    P1("com/roblox/engine/jni/user/NativeUserJavaInterface", "getMembershipType",
       "()I", PBXRET_INT, impl_membership),
    P1("com/roblox/engine/jni/user/NativeUserJavaInterface", "getHasRobloxSubscription",
       "()Z", PBXRET_BOOL, impl_false),
    P1("com/roblox/engine/jni/user/NativeUserJavaInterface", "getIsUnder13", "()Z",
       PBXRET_BOOL, impl_false),
    P1("com/roblox/engine/jni/user/NativeUserJavaInterface", "getUsername",
       "()Ljava/lang/String;", PBXRET_OBJ, impl_username),
    P1("com/roblox/engine/jni/user/NativeUserJavaInterface", "getDisplayName",
       "()Ljava/lang/String;", PBXRET_OBJ, impl_displayName),
    P1("com/roblox/engine/jni/user/NativeUserJavaInterface", "getAlternateName",
       "()Ljava/lang/String;", PBXRET_OBJ, impl_username),
    P1("com/roblox/engine/jni/user/NativeUserJavaInterface", "getPlatformName",
       "()Ljava/lang/String;", PBXRET_OBJ, impl_platformName),
    P1("com/roblox/engine/jni/user/NativeUserJavaInterface", "getTheme",
       "()Ljava/lang/String;", PBXRET_OBJ, impl_theme),
    P1("com/roblox/engine/jni/locale/NativeLocaleJavaInterface", "getLocale",
       "()Ljava/lang/String;", PBXRET_OBJ, impl_locale),
    P1("com/roblox/engine/jni/locale/NativeLocaleJavaInterface", "getRobloxLocale",
       "()Ljava/lang/String;", PBXRET_OBJ, impl_locale),
    P1("com/roblox/engine/jni/locale/NativeLocaleJavaInterface", "getGameLocale",
       "()Ljava/lang/String;", PBXRET_OBJ, impl_locale_us),
    P1("java/lang/Class", "getClassLoader", "()Ljava/lang/ClassLoader;",
       PBXRET_OBJ, impl_classLoader),

    /* the engine's transport layer asks Java for the device's IPv4 addresses */
    P1("com/roblox/engine/jni/util/NetworkUtils", "getPublicIPv4Addresseses",
       "()Ljava/lang/String;", PBXRET_OBJ, impl_publicIPv4),

    /* session reporter: storage paths + app version */
    P1("com/roblox/engine/jni/reporter/SessionReporterJavaInterface", "getFilesDir",
       "()Ljava/lang/String;", PBXRET_OBJ, impl_filesDir),
    P1("com/roblox/engine/jni/reporter/SessionReporterJavaInterface", "getAppVersion",
       "()Ljava/lang/String;", PBXRET_OBJ, impl_appVersion),
    P1("com/roblox/engine/jni/reporter/SessionReporterJavaInterface",
       "getLastLoggedInUser", "()Ljava/lang/String;", PBXRET_OBJ, impl_lastUsername),
    P1("com/roblox/engine/jni/reporter/SessionReporterJavaInterface",
       "getLastLoggedInUserId", "()Ljava/lang/String;", PBXRET_OBJ, impl_lastUserId),
    P1("com/roblox/engine/jni/reporter/SessionReporterJavaInterface",
       "sendSessionReport", "(Ljava/lang/String;Ljava/lang/String;)V",
       PBXRET_VOID, impl_void),
    P1("com/roblox/engine/jni/reporter/SessionReporterJavaInterface",
       "setEventTrackingGoogleAnalytics",
       "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;J)V",
       PBXRET_VOID, impl_void),
};

void pbx_app_params_register(void) {
    for (size_t i = 0; i < sizeof k_impls / sizeof k_impls[0]; i++)
        pbx_jni_register(&k_impls[i]);
    pbx_join_register();
}

/* ------------------------------------------------------------------ *
 * Instance-field values the engine reads straight off Java objects.
 *
 * `com.roblox.engine.jni.model.PlatformParams` is a plain ValueClass whose
 * fields the native side pulls with GetFieldID/Get*Field (not getters):
 *   String assetFolderPath; float dpiScale; boolean isKeyboardDevice;
 *   boolean isMouseDevice; boolean isTouchDevice;
 *   int viewportHeightMm; int viewportWidthMm;
 * Returning zeros for these made the engine's viewport/DPI setup degenerate
 * (and an all-NULL assetFolderPath). Serve sane desktop-ish values instead.
 * ------------------------------------------------------------------ */

/* ------------------------------------------------------------------ *
 * Device profile.
 *
 * The engine asks the platform what kind of device it is and reports it to
 * Lua as UserInputService.TouchEnabled / .MouseEnabled / .KeyboardEnabled.
 * The universal app picks its *mobile* UI from that, so the desktop UI needs
 * the desktop answer. PBX_PLATFORM=desktop|mobile selects it.
 * ------------------------------------------------------------------ */

int pbx_desktop_profile(void) {
    /* Desktop is the default: this is a desktop port. `./pbx` maps the
     * [runtime] platform config key onto PBX_PLATFORM; PBX_PLATFORM=mobile
     * (config: platform = "mobile") selects the phone UI instead. */
    const char *p = getenv("PBX_PLATFORM");
    if (!p || !*p) p = "desktop";
    return strcmp(p, "desktop") == 0;
}

/* UI density: the mobile shell is laid out for a ~2x phone density, a desktop
 * window wants 1 logical pixel per physical pixel. */
float pbx_default_dpi_scale(void) { return pbx_desktop_profile() ? 1.0f : 2.0f; }

static int known_i(const char *name, jint *out) {
    if (!strcmp(name, "viewportWidthMm")) {
        const char *v = getenv("PBX_VIEWPORT_W_MM");
        *out = v ? atoi(v) : 64;
        return 1;
    }
    if (!strcmp(name, "viewportHeightMm")) {
        const char *v = getenv("PBX_VIEWPORT_H_MM");
        *out = v ? atoi(v) : 114;
        return 1;
    }
    return 0;
}

static int known_f(const char *name, jfloat *out) {
    if (!strcmp(name, "dpiScale")) {
        const char *v = getenv("PBX_DPI_SCALE");
        float base = v ? (float)atof(v) : pbx_default_dpi_scale();
        /* Fold in the compositor's buffer scale: the engine lays its UI out in
         * viewport pixels / dpiScale, so multiplying the density by the scale
         * keeps the logical UI size constant across HiDPI outputs. */
        *out = (jfloat)(base * pbx_anw_buffer_scale());
        return 1;
    }
    return 0;
}

static int known_z(const char *name, jboolean *out) {
    /* The app shell chooses mobile vs desktop UI from these. */
    if (!strcmp(name, "isTouchDevice")) { *out = !pbx_desktop_profile(); return 1; }
    if (!strcmp(name, "isMouseDevice")) { *out = pbx_desktop_profile(); return 1; }
    if (!strcmp(name, "isKeyboardDevice")) { *out = 1; return 1; }
    if (!strcmp(name, "isTablet")) { *out = 0; return 1; }
    if (!strcmp(name, "isUnder13")) { *out = 0; return 1; }
    if (!strcmp(name, "cpu64Bit")) { *out = 1; return 1; }
    return 0;
}

static jobject known_l(JNIEnv *e, const char *name) {
    (void)e;
    if (!strcmp(name, "assetFolderPath")) {
        const char *v = getenv("PBX_CONTENT_DIR");
        if (!v) v = getenv("PBX_ASSETS_DIR");
        return mkstr(v ? v : "");
    }
    /* DeviceStaticParams (NativeGLJavaInterface.getDeviceStaticParams).
     *
     * The engine reads the device identity from here and gates features on it:
     * osVersion is compared against DFStringAndroidDeprecationMinUpgrade (26)
     * and FIntGraphicsVulkanMinAndroidVersion (25), so it has to be the numeric
     * API level, not a release name. A NULL value makes the engine treat the
     * host as ancient -- no Vulkan, and the app shows the "Roblox no longer
     * supports Android 6 and 7" takeover. */
    if (!strcmp(name, "osVersion")) {
        const char *v = getenv("PBX_OS_VERSION");
        return mkstr(v && *v ? v : "34");
    }
    if (!strcmp(name, "deviceName") || !strcmp(name, "socModel") ||
        !strcmp(name, "deviceSku")) {
        const char *v = getenv("PBX_DEVICE_MODEL");
        return mkstr(v && *v ? v : "PenguinBlox");
    }
    if (!strcmp(name, "manufacturer")) return mkstr("Google");
    if (!strcmp(name, "appVersion")) {
        const char *v = getenv("PBX_ROBLOX_VERSION");
        return mkstr(v && *v ? v : "0.0.0.0");
    }
    if (!strcmp(name, "appBuildVariant")) return mkstr("production");
    return NULL;
}

int pbx_known_field_int(PbxFieldId *f, jint *out) {
    if (!f || !f->name) return 0;
    return known_i(f->name, out);
}

int pbx_known_field_float(PbxFieldId *f, jfloat *out) {
    if (!f || !f->name) return 0;
    return known_f(f->name, out);
}

int pbx_known_field_bool(PbxFieldId *f, jboolean *out) {
    if (!f || !f->name) return 0;
    return known_z(f->name, out);
}

jobject pbx_known_field_obj(JNIEnv *e, PbxFieldId *f) {
    if (!f || !f->name) return NULL;
    return known_l(e, f->name);
}

