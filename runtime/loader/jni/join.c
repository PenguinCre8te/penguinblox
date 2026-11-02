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

static jint join_request_type(void);

/* The particular server to join.  The launch payload and the deep link call
 * it gameInstanceId; the Java client hands it to StartGameParams.gameId. */
static const char *join_instance(void) {
    if (g_req_valid && g_req.game_instance_id[0]) return g_req.game_instance_id;
    return env_or("PBX_JOIN_GAME_INSTANCE", NULL);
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
        /* the universe id, unless the request names a specific server */
        const char *instance = join_instance();
        if (instance && *instance) {
            *out = (jobject)pbx_obj_new_string(instance);
            return *out ? 1 : 0;
        }
        long universe = join_universe();
        long place = join_place();
        char buf[32];
        snprintf(buf, sizeof buf, "%ld", universe > 0 ? universe : place);
        *out = (jobject)pbx_obj_new_string(buf);
        return 1;
    }
    /* callId / referralPage / joinAttemptId / joinAttemptOrigin / isoContext /
     * eventId / gameIdToExclude / vrContext: the real client passes NULL when
     * it has nothing, and so do we. */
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
        *out = join_request_type();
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
    if (!v || !*v) v = dflt;
    return v ? (jobject)pbx_obj_new_string(v) : NULL;
}

/* A dynamic request (the Play button's launch message or a server-list deep
 * link, queued in launch.c / browser.c) wins over the PBX_JOIN_* environment.
 * A getter with no environment to fall back to answers NULL - which is what
 * the real client passes when it has no value. */
static jobject req_or_env(const char *reqval, const char *envname) {
    if (g_req_valid && reqval && *reqval)
        return (jobject)pbx_obj_new_string(reqval);
    /* The real client passes NULL, not "", for the codes it does not have;
     * an empty string takes the reserved-server path in the engine. */
    return envname ? env_str(envname, NULL) : NULL;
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

static jint join_request_type(void) {
    long t = env_long("PBX_JOIN_TYPE", -1);
    if (t >= 0) return (jint)t;
    /* The app's request type (wh/i0;->a): 1 when the request names a user
     * (play from the people list), 3 when it names a specific server
     * (gameInstanceId -> gameId), 2 for a plain placeId join.  0 ("unknown")
     * makes the engine matchmake and ignore gameId; a mismatched type makes
     * the join fail with the app's "Unknown Status" dialog. */
    long user = (g_req_valid && g_req.user_id > 0) ? g_req.user_id
                                                   : env_long("PBX_JOIN_USER", 0);
    if (user > 0) return 1;
    const char *instance = join_instance();
    return (instance && *instance) ? 3 : 2;
}

static jint jg_joinRequestType(JNIEnv *e, jobject s, const jvalue *a) {
    (void)e; (void)s; (void)a;
    jint t = join_request_type();
    fprintf(stderr, "[join] getter joinRequestType -> %d\n", (int)t);
    return t;
}

static jboolean jg_false(JNIEnv *e, jobject s, const jvalue *a) {
    (void)e; (void)s; (void)a;
    return 0;
}

/* gameId is the *game/server id* slot: the real client fills it with the
 * launch payload's gameInstanceId (Lsg/p;->b passes gameInstanceId as the
 * gameId argument) and only falls back to the universe/place id when the
 * request names no particular server.  Getting this wrong is what made a
 * friend/server-list join land in a random server. */
static jobject jg_gameId(JNIEnv *e, jobject s, const jvalue *a) {
    (void)e; (void)s; (void)a;
    const char *instance = join_instance();
    if (instance && *instance) {
        fprintf(stderr, "[join] getter gameId -> %s\n", instance);
        return (jobject)pbx_obj_new_string(instance);
    }
    long universe = join_universe();
    long place = join_place();
    char buf[32];
    snprintf(buf, sizeof buf, "%ld", universe > 0 ? universe : place);
    fprintf(stderr, "[join] getter gameId -> %s (no instance)\n", buf);
    return (jobject)pbx_obj_new_string(buf);
}

static jobject jg_accessCode(JNIEnv *e, jobject s, const jvalue *a) {
    (void)e; (void)s; (void)a;
    jobject o = req_or_env(g_req.access_code, "PBX_JOIN_ACCESS_CODE");
    fprintf(stderr, "[join] getter accessCode -> %s\n", o ? "set" : "(null)");
    return o;
}

static jobject jg_linkCode(JNIEnv *e, jobject s, const jvalue *a) {
    (void)e; (void)s; (void)a;
    jobject o = req_or_env(g_req.link_code, "PBX_JOIN_LINK_CODE");
    fprintf(stderr, "[join] getter linkCode -> %s\n", o ? "set" : "(null)");
    return o;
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

/* callId / eventId / isoContext / referralPage: the client passes NULL when
 * it has no value, and the engine fills in what it needs. */
static jobject jg_null(JNIEnv *e, jobject s, const jvalue *a) {
    (void)e; (void)s; (void)a;
    return NULL;
}

/* gameJoinContext: the new-style join payload.  Forward the launch request's
 * own value verbatim; when it has none the client passes NULL and the engine
 * falls back to gameId (the instance id), exactly as the real app does. */
static jobject jg_gameJoinContext(JNIEnv *e, jobject s, const jvalue *a) {
    (void)e; (void)s; (void)a;
    if (g_req_valid && g_req.game_join_context[0]) {
        fprintf(stderr, "[join] getter gameJoinContext -> %zu byte(s)\n",
                strlen(g_req.game_join_context));
        return (jobject)pbx_obj_new_string(g_req.game_join_context);
    }
    const char *v = getenv("PBX_JOIN_GAME_JOIN_CONTEXT");
    fprintf(stderr, "[join] getter gameJoinContext -> %s\n",
            (v && *v) ? "env" : "(null)");
    return (v && *v) ? (jobject)pbx_obj_new_string(v) : NULL;
}

/* Carried by the launch message (launch.c) or the deep link when it has one. */
static jobject jg_joinAttemptId(JNIEnv *e, jobject s, const jvalue *a) {
    (void)e; (void)s; (void)a;
    jobject o = req_or_env(g_req.join_attempt_id, NULL);
    fprintf(stderr, "[join] getter joinAttemptId -> %s\n", o ? "set" : "(null)");
    return o;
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
    J("gameJoinContext", "()Ljava/lang/String;", PBXRET_OBJ, jg_gameJoinContext),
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
    const char *instance = join_instance();
    fprintf(stderr, "[join] nativeAppBridgeV2StartGameWithParam(placeId=%ld, userId=%ld, "
                    "universe=%ld, instance=%s, type=%d) -> %d\n",
            place, env_long("PBX_JOIN_USER", 0), join_universe(),
            instance && *instance ? instance : "(any)",
            (int)join_request_type(), (int)r);
    if ((*env)->ExceptionCheck(env)) {
        fprintf(stderr, "[join] exception from StartGameWithParam\n");
        (*env)->ExceptionDescribe(env);
        (*env)->ExceptionClear(env);
        return -1;
    }
    return (int)r;
}

/* ---- public server resolution for a place-only request ----
 * The Play button's launch payload names only a placeId, so the request would
 * be joinRequestType 2 ("matchmake me"), which never completes in this build
 * (see the header comment).  The Servers tab works because it names a server
 * (joinRequestType 3), so ask the CLI — the `pbx` process that started this
 * loader, found through PBX_ROOT — for the same choice.  It prints just the
 * GUID on stdout and its diagnostics on stderr.  Every failure is silent and
 * leaves the request as it was (matchmaking), so this cannot break a join. */
static int is_server_guid(const char *s) {
    if (!s || strlen(s) != 36) return 0;
    for (int i = 0; i < 36; i++) {
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (s[i] != '-') return 0;
        } else if (!((s[i] >= '0' && s[i] <= '9') ||
                     (s[i] >= 'a' && s[i] <= 'f') ||
                     (s[i] >= 'A' && s[i] <= 'F'))) {
            return 0;
        }
    }
    return 1;
}

static int resolve_public_server(long place, char *out, size_t cap) {
    const char *root = getenv("PBX_ROOT");
    if (!root || !*root || strchr(root, '\'')) return 0;
    char cmd[1200];
    snprintf(cmd, sizeof cmd,
             "python3 '%s/pbx' server %ld 2>/dev/null", root, place);
    FILE *p = popen(cmd, "r");
    if (!p) return 0;
    char line[128] = {0};
    int ok = 0;
    if (fgets(line, sizeof line, p)) {
        line[strcspn(line, "\r\n")] = '\0';
        if (is_server_guid(line)) {
            snprintf(out, cap, "%s", line);
            ok = 1;
        }
    }
    pclose(p);
    return ok;
}

/* Browser-driven join: a `roblox://experiences/start?placeId=...` deep link
 * from the server list.  The deep link's gameInstanceId names the server to
 * join and is forwarded to StartGameParams.gameId (see jg_gameId).  A link
 * that names only a place gets one resolved first (resolve_public_server). */
int pbx_join_start_request(void *handle, const PbxJoinRequest *req) {
    if (!req || req->place_id <= 0) return 0;
    g_req = *req;
    /* Only a request that names no server and forces no type would matchmake.
     * Resolving one keeps the engine on the working type-3 path (the Play
     * button, a plain place deep link). */
    if (!g_req.game_instance_id[0] && !getenv("PBX_JOIN_TYPE")) {
        if (resolve_public_server(g_req.place_id, g_req.game_instance_id,
                                  sizeof g_req.game_instance_id)) {
            fprintf(stderr, "[join] resolved server %s for place %ld\n",
                    g_req.game_instance_id, g_req.place_id);
        }
    }
    g_req_valid = 1;
    g_done = 0;
    fprintf(stderr, "[join] deep link: place=%ld instance=%s origin=%s context=%s\n",
            req->place_id, req->game_instance_id[0] ? req->game_instance_id : "(any)",
            req->join_attempt_origin[0] ? req->join_attempt_origin : "(none)",
            req->game_join_context[0] ? req->game_join_context : "(none)");
    int r = pbx_join_start(handle);
    g_req_valid = 0;
    return r;
}
