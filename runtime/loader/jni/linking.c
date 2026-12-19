/* Android's LinkingProtocol receives an intent and publishes detectURL with
 * {"url": ...}. The app's registered handlers then route the link. */
#define _GNU_SOURCE
#include "fake_jvm.h"
#include <dlfcn.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef jstring (*GetIdFn)(JNIEnv *, jclass);
typedef void (*PublishFn)(JNIEnv *, jobject, jstring, jstring);
static atomic_int ready;
static void *engine;

void pbx_linking_attach(void *handle) { engine = handle; }
void pbx_linking_home_ready(void) { atomic_store(&ready, 1); }

int pbx_linking_open(const char *url) {
    if (!engine || !url || !*url || !atomic_load(&ready)) return 0;
    GetIdFn get_id = (GetIdFn)dlsym(engine,
        "Java_com_roblox_universalapp_linking_JNILinkingProtocol_getDetectURLId");
    PublishFn publish = (PublishFn)dlsym(engine,
        "Java_com_roblox_universalapp_messagebus_MessageBus_publishRaw");
    JNIEnv *env = pbx_jni_env();
    if (!get_id || !publish || !env) return 0;
    jclass cls = (*env)->FindClass(env, "com/roblox/universalapp/linking/JNILinkingProtocol");
    jstring id = cls ? get_id(env, cls) : NULL;
    if (!id || (*env)->ExceptionCheck(env)) {
        if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
        return 0;
    }
    size_t n = strlen(url);
    if (n > 4095) return 0;
    char *json = malloc(n * 6 + 16);
    if (!json) return 0;
    char *out = json;
    memcpy(out, "{\"url\":\"", 8); out += 8;
    static const char hex[] = "0123456789abcdef";
    for (const unsigned char *p = (const unsigned char *)url; *p; p++) {
        if (*p == '"' || *p == '\\') { *out++ = '\\'; *out++ = (char)*p; }
        else if (*p < 0x20) {
            *out++ = '\\'; *out++ = 'u'; *out++ = '0'; *out++ = '0';
            *out++ = hex[*p >> 4]; *out++ = hex[*p & 15];
        } else *out++ = (char)*p;
    }
    *out++ = '"'; *out++ = '}'; *out = 0;
    jobject bus = (jobject)pbx_obj_new("com/roblox/universalapp/messagebus/MessageBus");
    publish(env, bus, id, (jstring)pbx_obj_new_string(json));
    free(json);
    if ((*env)->ExceptionCheck(env)) {
        fprintf(stderr, "[linking] exception publishing detectURL\n");
        (*env)->ExceptionClear(env);
        return 0;
    }
    fprintf(stderr, "[linking] published detectURL: %s\n", url);
    return 1;
}
