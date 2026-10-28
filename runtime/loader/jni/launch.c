/* The app shell's Play button: the launch request the Java layer would get.
 *
 * The experience page's Play button does not start the game itself. It
 * publishes a launch request on the message bus, under the id returned by the
 * native
 *
 *   Java_com_roblox_universalapp_experience_JNIExperienceProtocol_getLaunchId
 *
 * and *Java* class `cm/a` (ExperienceProtocol) - the only subscriber - parses
 * that JSON (placeId, userId, gameInstanceId, reservedServerAccessCode, ...
 * in `Lsg/p;->b`) and drives
 *
 *   sg/p -> ExperienceSession -> wh/h0.C -> nativeAppBridgeV2StartGameWithParam
 *
 * We run no JVM, so nothing subscribed: the publish landed on an empty bus and
 * the button looked inert (no JNI, no HTTP, no log line). This module plays
 * that Java subscriber. It subscribes under the same message id, claims every
 * payload and queues it as a PbxJoinRequest, which main.c drains on the main
 * thread exactly like the `roblox://experiences/start?...` deep link from the
 * server list (browser.c).
 *
 * Two delivery routes, one handler: the engine may resolve `run` either on our
 * object's own class (`pbx/LaunchCallback`, registered here) or on
 * `com/roblox/universalapp/messagebus/RawCallback` - doSubscribeRaw's declared
 * parameter type - in which case webview.c's handler forwards the payload to
 * pbx_launch_on_payload(). A message reaches exactly one of them.
 *
 * Independent of PBX_WEBVIEW: the launch seam is not a browser page. */
#define _GNU_SOURCE
#include "fake_jvm.h"

#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define LL(...) fprintf(stderr, "[launch] " __VA_ARGS__)

typedef jstring (*GetLaunchIdFn)(JNIEnv *, jclass);
typedef jobject (*DoSubscribeRawFn)(JNIEnv *, jobject, jstring, jobject, jboolean);

/* Queued for the main thread: the bus callback runs on an engine thread, and
 * the engine may only be driven from the loader's main loop. */
static PbxJoinRequest g_pend;
static int g_pending;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;

/* Held for the lifetime of the process (the bus keeps its own reference). */
static jobject g_bus;
static jobject g_cb;

static void payload_str(char *dst, size_t cap, const char *json, const char *key) {
    char *v = pbx_json_get_string(json, key);
    if (!v) return;
    snprintf(dst, cap, "%s", v);
    free(v);
}

int pbx_launch_on_payload(const char *json) {
    /* Claim it before anything else looks at it: a launch payload has no URL,
     * so webview.c's window handler would read it as "close the window". */
    if (!pbx_json_find_value(json, "placeId") &&
        !pbx_json_find_value(json, "conversationId"))
        return 0;

    LL("request: %.600s\n", json);

    PbxJoinRequest jr;
    memset(&jr, 0, sizeof jr);
    jr.place_id = pbx_json_get_long(json, "placeId", 0);
    /* The universe rides under gameId when it is there at all (the deep links
     * use that name); without it join.c falls back to the place id. */
    jr.universe_id = pbx_json_get_long(json, "universeId", 0);
    if (!jr.universe_id) jr.universe_id = pbx_json_get_long(json, "gameId", 0);
    jr.user_id = pbx_json_get_long(json, "userId", 0);
    payload_str(jr.game_instance_id, sizeof jr.game_instance_id, json,
                "gameInstanceId");
    payload_str(jr.game_join_context, sizeof jr.game_join_context, json,
                "gameJoinContext");
    payload_str(jr.join_attempt_id, sizeof jr.join_attempt_id, json,
                "joinAttemptId");
    payload_str(jr.join_attempt_origin, sizeof jr.join_attempt_origin, json,
                "joinAttemptOrigin");
    payload_str(jr.launch_data, sizeof jr.launch_data, json, "launchData");
    payload_str(jr.access_code, sizeof jr.access_code, json, "accessCode");
    payload_str(jr.link_code, sizeof jr.link_code, json, "linkCode");
    payload_str(jr.reserved_code, sizeof jr.reserved_code, json,
                "reservedServerAccessCode");

    if (jr.place_id <= 0) {
        LL("no placeId (conversationId=%ld); not joining\n",
           pbx_json_get_long(json, "conversationId", 0));
        return 1;
    }

    pthread_mutex_lock(&g_lock);
    g_pend = jr;
    g_pending = 1;
    pthread_mutex_unlock(&g_lock);
    LL("queued join: place=%ld user=%ld instance=%s\n", jr.place_id, jr.user_id,
       jr.game_instance_id[0] ? jr.game_instance_id : "(any)");
    return 1;
}

static void impl_launch_run(JNIEnv *env, jobject self, const jvalue *a) {
    (void)env;
    (void)self;
    char *json = pbx_jstring_dup((jstring)a[0].l);
    pbx_launch_on_payload(json);
    free(json);
}

/* Consumed by main.c on the main thread (engine calls are not safe from the
 * bus thread). */
int pbx_launch_take(PbxJoinRequest *out) {
    int r = 0;
    pthread_mutex_lock(&g_lock);
    if (g_pending) {
        *out = g_pend;
        g_pending = 0;
        r = 1;
    }
    pthread_mutex_unlock(&g_lock);
    return r;
}

void pbx_launch_init(void *handle) {
    if (!handle) return;

    static const PbxJniImpl impl = {
        "pbx/LaunchCallback", "run", "(Ljava/lang/String;)V", PBXRET_VOID,
        (void *)impl_launch_run};
    pbx_jni_register(&impl);

    GetLaunchIdFn get_launch = (GetLaunchIdFn)dlsym(
        handle, "Java_com_roblox_universalapp_experience_JNIExperienceProtocol_"
                "getLaunchId");
    DoSubscribeRawFn do_subscribe = (DoSubscribeRawFn)dlsym(
        handle, "Java_com_roblox_universalapp_messagebus_MessageBus_doSubscribeRaw");
    if (!get_launch || !do_subscribe) {
        LL("natives unavailable; the Play button cannot reach the engine\n");
        return;
    }
    JNIEnv *env = pbx_jni_env();
    if (!env) {
        LL("no JNIEnv\n");
        return;
    }

    /* getLaunchId() is a native returning a constant std::string that lives in
     * .bss, so it has to be called - there is no string to read out of the
     * binary. Its result *is* the message id (MessageBus.t() hands it straight
     * to doSubscribeRaw, without getMessageId()). */
    jclass proto = (jclass)pbx_obj_new(
        "com/roblox/universalapp/experience/JNIExperienceProtocol");
    jstring mid = get_launch(env, proto);
    char *key = mid ? pbx_jstring_dup(mid) : NULL;
    if (!key || !*key) {
        LL("empty launch message id; not subscribing\n");
        free(key);
        return;
    }

    /* The Java MessageBus is an empty shell - its natives work against the
     * engine's global bus - so a synthesized object is enough to drive them. */
    g_bus = (jobject)pbx_obj_new("com/roblox/universalapp/messagebus/MessageBus");
    g_cb = (jobject)pbx_obj_new("pbx/LaunchCallback");
    jobject conn = do_subscribe(env, g_bus, mid, g_cb, JNI_FALSE);
    if (!conn) {
        LL("subscription to %s failed\n", key);
    } else {
        LL("subscribed %s (conn=%p)\n", key, (void *)conn);
    }
    free(key);
}
