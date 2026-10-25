/* Loader-driven game join.
 *
 * On Android the join is a *Java* action: the app shell hands the activity a
 * "start game" request, the activity builds
 *
 *   com.roblox.engine.jni.autovalue.StartGameParams {
 *       Surface surface; PlatformParams platformParams; DeviceParams deviceParams;
 *       long placeId, userId, conversationId, referredByPlayerId;
 *       String accessCode, linkCode, gameId, username, reservedServerAccessCode,
 *              callId, referralPage, launchData, joinAttemptId, joinAttemptOrigin,
 *              isoContext, gameJoinContext, eventId, gameIdToExclude;
 *       boolean isUnder13; int joinRequestType; }
 *
 * (`Lwh/h0;->C(Lwh/k0;)V` at classes2.dex insn 39..224) and calls
 *
 *   NativeGLInterface.nativeAppBridgeV2StartGameWithParam(params) -> int
 *
 * We play Java, so `./pbx join <placeId>` reproduces exactly that call with the
 * same object shape the real client builds.  The engine then swaps the app
 * shell for the experience DataModel, asking Java for a Surface
 * (nativeAppBridgeV2UpdateSurfaceGameWithPlatformParams) and reporting progress
 * through gameLoadedCallback / onDataModelNotificationCallback.
 *
 * Env:
 *   PBX_JOIN_PLACE      place id (required to arm the join)
 *   PBX_JOIN_AT         seconds after the loader starts (default 6)
 *   PBX_JOIN_USER       user id folded into the params (default 0)
 *   PBX_JOIN_USERNAME   username (default: PBX_USERNAME, else empty)
 *   PBX_JOIN_UNIVERSE   universe/game id (default 0)
 *   PBX_JOIN_ACCESS_CODE, PBX_JOIN_JOB_ID   private-server / reserved-server join
 *   PBX_JOIN_LINK_CODE, PBX_JOIN_TYPE       (join request type int)
 *   PBX_JOIN_LAUNCH_DATA
 */
#define _GNU_SOURCE
#include "fake_jvm.h"

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define JOIN_CLS "com/roblox/engine/jni/autovalue/StartGameParams"

static int g_armed;
static int g_done;
/* Dynamic request (deep link from the in-app browser), overriding PBX_JOIN_* */
static PbxJoinRequest g_req;
static int g_req_valid;

/* The engine reads the params by *field*, through GetFieldID/Get*Field on the
 * object we pass.  Only serve these while a join is in flight, and only for
 * the StartGameParams class, so no other Java object can pick them up. */
static int join_cls(const PbxFieldId *f) {
    return f && f->cls && !strcmp(f->cls, JOIN_CLS);
}

static const char *env_or(const char *name, const char *dflt) {
    const char *v = getenv(name);
    return (v && *v) ? v : dflt;
}

static long env_long(const char *name, long dflt) {
    const char *v = getenv(name);
    if (!v || !*v) return dflt;
    char *end = NULL;
    long r = strtol(v, &end, 10);
    return (end && end != v) ? r : dflt;
}

static long join_place(void) {
    if (g_req_valid && g_req.place_id > 0) return g_req.place_id;
    return env_long("PBX_JOIN_PLACE", 0);
}

static long join_universe(void) {
    if (g_req_valid && g_req.universe_id > 0) return g_req.universe_id;
    return env_long("PBX_JOIN_UNIVERSE", 0);
}

int pbx_join_field_obj(JNIEnv *e, PbxFieldId *f, jobject *out) {
    if (!g_armed || !join_cls(f)) return 0;
    const char *n = f->name;
    if (!n) return 0;
    if (!strcmp(n, "surface")) {
        *out = pbx_app_surface();
        return *out ? 1 : 0;
    }
    if (!strcmp(n, "platformParams")) {
        *out = (jobject)pbx_obj_new("com/roblox/engine/jni/model/PlatformParams");
        return 1;
    }
    if (!strcmp(n, "deviceParams")) {
        *out = (jobject)pbx_obj_new("com/roblox/engine/jni/model/DeviceParams");
        return 1;
    }
    if (!strcmp(n, "username")) {
        *out = (jobject)pbx_obj_new_string(env_or("PBX_JOIN_USERNAME",
                                                  env_or("PBX_USERNAME", "")));
        return 1;
    }
    if (!strcmp(n, "accessCode") || !strcmp(n, "linkCode") ||
        !strcmp(n, "reservedServerAccessCode")) {
        *out = (jobject)pbx_obj_new_string(env_or("PBX_JOIN_ACCESS_CODE",
                                                  env_or("PBX_JOIN_LINK_CODE", "")));
        return 1;
    }
    if (!strcmp(n, "launchData")) {
        *out = (jobject)pbx_obj_new_string(env_or("PBX_JOIN_LAUNCH_DATA", ""));
        return 1;
    }
    if (!strcmp(n, "gameId")) {
        /* the universe id; the client sends it as a decimal string */
        long universe = join_universe();
        long place = join_place();
        char buf[32];
        snprintf(buf, sizeof buf, "%ld", universe > 0 ? universe : place);
        *out = (jobject)pbx_obj_new_string(buf);
        return 1;
    }
    /* callId / referralPage / joinAttemptId / joinAttemptOrigin / isoContext /
     * gameJoinContext / eventId / gameIdToExclude / vrContext: the real client
     * passes NULL when it has nothing, and so do we. */
    return 0;
}

int pbx_join_field_long(PbxFieldId *f, jlong *out) {
    if (!g_armed || !join_cls(f) || !f->name) return 0;
    if (!strcmp(f->name, "placeId")) {
        *out = (jlong)join_place();
        return 1;
    }
    if (!strcmp(f->name, "userId")) {
        *out = (jlong)env_long("PBX_JOIN_USER", 0);
        return 1;
    }
    if (!strcmp(f->name, "conversationId") || !strcmp(f->name, "referredByPlayerId")) {
        *out = 0;
        return 1;
    }
    return 0;
}

int pbx_join_field_int(PbxFieldId *f, jint *out) {
    if (!g_armed || !join_cls(f) || !f->name) return 0;
    if (!strcmp(f->name, "joinRequestType")) {
        *out = (jint)env_long("PBX_JOIN_TYPE", 0);
        return 1;
    }
    return 0;
}

int pbx_join_field_bool(PbxFieldId *f, jboolean *out) {
    if (!g_armed || !join_cls(f) || !f->name) return 0;
    if (!strcmp(f->name, "isUnder13")) {
        *out = 0;
        return 1;
    }
    return 0;
}

static jobject env_str(const char *name, const char *dflt) {
    const char *v = getenv(name);
    return (jobject)pbx_obj_new_string((v && *v) ? v : dflt);
}

/* A dynamic request (the Play button's launch message or a server-list deep
 * link, queued in launch.c / browser.c) wins over the PBX_JOIN_* environment.
 * A getter with no environment to fall back to answers NULL - which is what
 * the real client passes when it has no value. */
static jobject req_or_env(const char *reqval, const char *envname) {
    if (g_req_valid && reqval && *reqval)
        return (jobject)pbx_obj_new_string(reqval);
    return envname ? env_str(envname, "") : NULL;
}

/* ---- StartGameParams getters ----
 * The engine does not read the params object's *fields*: it resolves an
 * autovalue getter per member (GetMethodID + Call*Method), so each one is
 * served here.  Values come from a dynamic request when there is one (the Play
 * button's launch message or a server-list deep link, see launch.c), else from
 * the PBX_JOIN_* environment. */
static jobject jg_surface(JNIEnv *e, jobject s, const jvalue *a) {
    (void)e; (void)s; (void)a;
    return pbx_app_surface();
}

static jobject jg_platformParams(JNIEnv *e, jobject s, const jvalue *a) {
    (void)e; (void)s; (void)a;
    return (jobject)pbx_obj_new("com/roblox/engine/jni/model/PlatformParams");
}

static jobject jg_vrContext(JNIEnv *e, jobject s, const jvalue *a) {
    (void)e; (void)s; (void)a;
    return NULL; /* no VR */
}

static jlong jg_placeId(JNIEnv *e, jobject s, const jvalue *a) {
    (void)e; (void)s; (void)a;
    return (jlong)join_place();
}

static jlong jg_userId(JNIEnv *e, jobject s, const jvalue *a) {
    (void)e; (void)s; (void)a;
    if (g_req_valid && g_req.user_id > 0) return (jlong)g_req.user_id;
    return (jlong)env_long("PBX_JOIN_USER", 0);
}

/* conversationId / referredByPlayerId: not used by a plain join */
static jlong jg_zero(JNIEnv *e, jobject s, const jvalue *a) {
    (void)e; (void)s; (void)a;
    return 0;
}

static jint jg_joinRequestType(JNIEnv *e, jobject s, const jvalue *a) {
    (void)e; (void)s; (void)a;
    return (jint)env_long("PBX_JOIN_TYPE", 0);
}

static jboolean jg_false(JNIEnv *e, jobject s, const jvalue *a) {
    (void)e; (void)s; (void)a;
    return 0;
}

/* gameId carries the universe id as a decimal string */
static jobject jg_gameId(JNIEnv *e, jobject s, const jvalue *a) {
    (void)e; (void)s; (void)a;
    long universe = join_universe();
    long place = join_place();
    char buf[32];
    snprintf(buf, sizeof buf, "%ld", universe > 0 ? universe : place);
    return (jobject)pbx_obj_new_string(buf);
}

static jobject jg_accessCode(JNIEnv *e, jobject s, const jvalue *a) {
    (void)e; (void)s; (void)a;
    return req_or_env(g_req.access_code, "PBX_JOIN_ACCESS_CODE");
}

static jobject jg_linkCode(JNIEnv *e, jobject s, const jvalue *a) {
    (void)e; (void)s; (void)a;
    return req_or_env(g_req.link_code, "PBX_JOIN_LINK_CODE");
}

static jobject jg_launchData(JNIEnv *e, jobject s, const jvalue *a) {
    (void)e; (void)s; (void)a;
    return req_or_env(g_req.launch_data, "PBX_JOIN_LAUNCH_DATA");
}

static jobject jg_username(JNIEnv *e, jobject s, const jvalue *a) {
    (void)e; (void)s; (void)a;
    const char *v = getenv("PBX_JOIN_USERNAME");
    if (!v || !*v) v = getenv("PBX_USERNAME");
    return (jobject)pbx_obj_new_string((v && *v) ? v : "PenguinBlox");
}

/* callId / eventId / gameJoinContext / isoContext / referralPage: the client
 * passes NULL when it has no value, and the engine fills in what it needs. */
static jobject jg_null(JNIEnv *e, jobject s, const jvalue *a) {
    (void)e; (void)s; (void)a;
    return NULL;
}

/* Carried by the launch message (launch.c) or the deep link when it has one. */
static jobject jg_joinAttemptId(JNIEnv *e, jobject s, const jvalue *a) {
    (void)e; (void)s; (void)a;
    return req_or_env(g_req.join_attempt_id, NULL);
}

static jobject jg_joinAttemptOrigin(JNIEnv *e, jobject s, const jvalue *a) {
    (void)e; (void)s; (void)a;
    return req_or_env(g_req.join_attempt_origin, NULL);
}

static jobject jg_reservedCode(JNIEnv *e, jobject s, const jvalue *a) {
    (void)e; (void)s; (void)a;
    return req_or_env(g_req.reserved_code, NULL);
}

#define J(N, S, R, F) { JOIN_CLS, N, S, R, (void *)(F) }
static const PbxJniImpl k_join_impls[] = {
    J("surface", "()Landroid/view/Surface;", PBXRET_OBJ, jg_surface),
    J("platformParams", "()Lcom/roblox/engine/jni/model/PlatformParams;",
      PBXRET_OBJ, jg_platformParams),
    J("vrContext", "()Landroid/app/Activity;", PBXRET_OBJ, jg_vrContext),
    J("placeId", "()J", PBXRET_LONG, jg_placeId),
    J("userId", "()J", PBXRET_LONG, jg_userId),
    J("conversationId", "()J", PBXRET_LONG, jg_zero),
    J("referredByPlayerId", "()J", PBXRET_LONG, jg_zero),
    J("joinRequestType", "()I", PBXRET_INT, jg_joinRequestType),
    J("isUnder13", "()Z", PBXRET_BOOL, jg_false),
    J("gameId", "()Ljava/lang/String;", PBXRET_OBJ, jg_gameId),
    J("accessCode", "()Ljava/lang/String;", PBXRET_OBJ, jg_accessCode),
    J("linkCode", "()Ljava/lang/String;", PBXRET_OBJ, jg_linkCode),
    J("launchData", "()Ljava/lang/String;", PBXRET_OBJ, jg_launchData),
    J("username", "()Ljava/lang/String;", PBXRET_OBJ, jg_username),
    J("callId", "()Ljava/lang/String;", PBXRET_OBJ, jg_null),
    J("eventId", "()Ljava/lang/String;", PBXRET_OBJ, jg_null),
    J("gameJoinContext", "()Ljava/lang/String;", PBXRET_OBJ, jg_null),
    J("isoContext", "()Ljava/lang/String;", PBXRET_OBJ, jg_null),
    J("joinAttemptId", "()Ljava/lang/String;", PBXRET_OBJ, jg_joinAttemptId),
    J("joinAttemptOrigin", "()Ljava/lang/String;", PBXRET_OBJ, jg_joinAttemptOrigin),
    J("referralPage", "()Ljava/lang/String;", PBXRET_OBJ, jg_null),
    J("gameIdToExclude", "()Ljava/lang/String;", PBXRET_OBJ, jg_null),
    J("reservedServerAccessCode", "()Ljava/lang/String;", PBXRET_OBJ, jg_reservedCode),
};
#undef J

void pbx_join_register(void) {
    for (size_t i = 0; i < sizeof k_join_impls / sizeof k_join_impls[0]; i++)
        pbx_jni_register(&k_join_impls[i]);
}

int pbx_join_armed(void) { return !g_armed && !g_done && env_or("PBX_JOIN_PLACE", NULL) != NULL; }

int pbx_join_start(void *handle) {
    long place = join_place();
    if (place <= 0) return 0;
    if (g_done) return 0;
    g_done = 1;

    void *fn = dlsym(handle, "Java_com_roblox_engine_jni_NativeGLInterface_"
                             "nativeAppBridgeV2StartGameWithParam");
    if (!fn) {
        fprintf(stderr, "[join] no nativeAppBridgeV2StartGameWithParam in the engine\n");
        return -1;
    }
    JNIEnv *env = pbx_jni_env();
    jclass gl = (*env)->FindClass(env, "com/roblox/engine/jni/NativeGLInterface");
    if (!gl) {
        fprintf(stderr, "[join] FindClass(NativeGLInterface) failed\n");
        return -1;
    }
    jobject params = (jobject)pbx_obj_new(JOIN_CLS);
    if (!params) {
        fprintf(stderr, "[join] could not build StartGameParams\n");
        return -1;
    }

    /* The app shell is a fragment; starting a game covers it and the framework
     * destroys its surface, which the client answers with
     * wh/e.G() = nativeAppBridgeV2PauseApp() + setTaskSchedulerBackgroundMode.
     * Replaying that matters after the game ends: the un-hide path
     * (wh/a.P0(false) -> wh/e.F) re-issues StartAppWithParams, and StartApp
     * only re-arms the app's input when the app was paused first. Leave both
     * out and Home renders but ignores every tap. */
    {
        typedef void (*VoidFn)(JNIEnv *, jclass);
        VoidFn pause_app = (VoidFn)dlsym(handle,
            "Java_com_roblox_engine_jni_NativeGLInterface_"
            "nativeAppBridgeV2PauseApp");
        if (pause_app) {
            pause_app(env, gl);
            fprintf(stderr, "[join] nativeAppBridgeV2PauseApp ok\n");
            if ((*env)->ExceptionCheck(env)) {
                fprintf(stderr, "[join] exception from PauseApp\n");
                (*env)->ExceptionClear(env);
            }
        }
    }

    g_armed = 1;
    typedef jint (*StartGameFn)(JNIEnv *, jclass, jobject);
    jint r = ((StartGameFn)fn)(env, gl, params);
    g_armed = 0;
    fprintf(stderr, "[join] nativeAppBridgeV2StartGameWithParam(placeId=%ld, userId=%ld, "
                    "universe=%ld) -> %d\n",
            place, env_long("PBX_JOIN_USER", 0), join_universe(), (int)r);
    if ((*env)->ExceptionCheck(env)) {
        fprintf(stderr, "[join] exception from StartGameWithParam\n");
        (*env)->ExceptionDescribe(env);
        (*env)->ExceptionClear(env);
        return -1;
    }
    return (int)r;
}

/* Browser-driven join: a `roblox://experiences/start?placeId=...` deep link
 * from the server list. The engine joins the place (matchmaking picks a
 * server); the deep link's gameInstanceId is kept for diagnostics. */
int pbx_join_start_request(void *handle, const PbxJoinRequest *req) {
    if (!req || req->place_id <= 0) return 0;
    g_req = *req;
    g_req_valid = 1;
    g_done = 0;
    fprintf(stderr, "[join] deep link: place=%ld instance=%s origin=%s\n",
            req->place_id, req->game_instance_id[0] ? req->game_instance_id : "(any)",
            req->join_attempt_origin[0] ? req->join_attempt_origin : "(none)");
    int r = pbx_join_start(handle);
    g_req_valid = 0;
    return r;
}
