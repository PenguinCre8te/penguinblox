/* Audio output: org.fmod.AudioDevice over PulseAudio.
 *
 * FMOD ships inside libroblox.so; only a thin Java side lives in the APK.
 * On Android FMOD picks an output backend at init:
 *
 *   FMOD.checkInit()Z       gContext != null  (FMOD.init(Context) ran)
 *   FMOD.supportsAAudio()Z  Build.VERSION.SDK_INT >= 27
 *   AudioDevice.init(IIII)Z builds an android.media.AudioTrack (PCM16)
 *   AudioDevice.write([BI)V mTrack.write(data, 0, size)
 *   AudioDevice.close()V    stop + release
 *
 * AAudio is a platform library (libaaudio.so) that an APK never ships, so the
 * honest answer on this runtime is "no AAudio" and let FMOD take the Java
 * AudioTrack path — the one piece of Android we can replace cheaply. The
 * write() callback is the mixer's pacing clock, exactly like AudioTrack: it
 * blocks once the sink's buffer is full.
 *
 * The fake JVM never runs the Java class, so these six methods are the whole
 * contract. Everything else in org.fmod (getOutputSampleRate, the headset
 * receiver, ...) only runs inside Java code that does not exist here. */
#include <jni.h>
#include <pulse/error.h>
#include <pulse/simple.h>
#include <pulse/sample.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "fake_jvm.h"

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pa_simple *g_pa;
static int g_rate = 48000;
static int g_channels = 2;
static unsigned long long g_bytes;
static int g_write_failures;

static void log_pa(const char *what, int err) {
    fprintf(stderr, "[audio] %s: %s\n", what, pa_strerror(err));
}

/* ---- org/fmod/FMOD ------------------------------------------------------ */

/* FMOD.init(Context) sets gContext; without it FMOD skips Java output. */
static jboolean impl_fmod_checkInit(JNIEnv *e, jobject self, const jvalue *a) {
    (void)e; (void)self; (void)a;
    return JNI_TRUE;
}

/* No libaaudio.so here: force the AudioTrack (Java) backend. */
static jboolean impl_fmod_supportsAAudio(JNIEnv *e, jobject self, const jvalue *a) {
    (void)e; (void)self; (void)a;
    return JNI_FALSE;
}

/* LowLatency needs the platform's fast mixer; the AudioTrack path is enough
 * for game audio and does not depend on it. */
static jboolean impl_fmod_supportsLowLatency(JNIEnv *e, jobject self, const jvalue *a) {
    (void)e; (void)self; (void)a;
    return JNI_FALSE;
}

/* Java-only helpers (AudioManager properties). Native never calls them, but
 * answering sensibly costs nothing if a future engine build does. */
static jint impl_fmod_outputSampleRate(JNIEnv *e, jobject self, const jvalue *a) {
    (void)e; (void)self; (void)a;
    return g_rate;
}

static jint impl_fmod_outputBlockSize(JNIEnv *e, jobject self, const jvalue *a) {
    (void)e; (void)self; (void)a;
    return 512;
}

/* ---- org/fmod/AudioDevice ----------------------------------------------- */

static void device_close_locked(void) {
    if (!g_pa) return;
    pa_simple_free(g_pa);
    g_pa = NULL;
    if (g_bytes)
        fprintf(stderr, "[audio] AudioDevice.close (%llu bytes, %d write errors)\n",
                g_bytes, g_write_failures);
    g_bytes = 0;
    g_write_failures = 0;
}

/* init(channels, sampleRate, framesPerBuffer, bufferCount): the Java side
 * turns the last two into an AudioTrack byte size; for us they are only a
 * latency hint. */
static jboolean impl_device_init(JNIEnv *e, jobject self, const jvalue *a) {
    (void)e; (void)self;
    int channels = a[0].i;
    int rate = a[1].i;
    int frames = a[2].i;
    int count = a[3].i;
    if (channels < 1 || channels > 8) channels = 2;
    if (rate < 8000 || rate > 192000) rate = 48000;

    pthread_mutex_lock(&g_lock);
    device_close_locked();

    pa_sample_spec ss = {
        .format = PA_SAMPLE_S16LE, /* FMOD's Java output is PCM16 */
        .rate = (uint32_t)rate,
        .channels = (uint8_t)channels,
    };
    pa_buffer_attr attr = {
        .maxlength = (uint32_t)-1,
        .tlength = pa_usec_to_bytes(60000, &ss), /* 60 ms: enough to absorb a
                                                  * scheduling hiccup, small
                                                  * enough to stay in sync */
        .prebuf = (uint32_t)-1,
        .minreq = (uint32_t)-1,
        .fragsize = (uint32_t)-1,
    };
    int err = 0;
    g_pa = pa_simple_new(NULL, "PenguinBlox", PA_STREAM_PLAYBACK, NULL,
                         "game audio", &ss, NULL, &attr, &err);
    if (!g_pa) {
        log_pa("pa_simple_new failed, audio will be silent", err);
        pthread_mutex_unlock(&g_lock);
        return JNI_FALSE;
    }
    g_rate = rate;
    g_channels = channels;
    fprintf(stderr,
            "[audio] AudioDevice.init channels=%d rate=%d frames=%d count=%d "
            "-> pulseaudio %s (%u bytes buffered)\n",
            channels, rate, frames, count, pa_get_library_version(),
            attr.tlength);
    pthread_mutex_unlock(&g_lock);
    return JNI_TRUE;
}

static void impl_device_write(JNIEnv *e, jobject self, const jvalue *a) {
    (void)e; (void)self;
    PbxObject *arr = pbx_obj_as(a[0].l);
    if (!arr || arr->kind != PBXOBJ_ARRAY || !arr->data) return;
    jint size = a[1].i;
    if (size <= 0) return;
    if (size > arr->alen) size = (jint)arr->alen;

    pthread_mutex_lock(&g_lock);
    if (g_pa) {
        int err = 0;
        if (pa_simple_write(g_pa, arr->data, (size_t)size, &err) < 0) {
            /* One line per failure burst; the mixer retries forever and a
             * dead sink should not fill the log. */
            if (g_write_failures++ < 3) log_pa("pa_simple_write failed", err);
        } else {
            g_bytes += (unsigned long long)size;
        }
    }
    pthread_mutex_unlock(&g_lock);
}

static void impl_device_close(JNIEnv *e, jobject self, const jvalue *a) {
    (void)e; (void)self; (void)a;
    pthread_mutex_lock(&g_lock);
    device_close_locked();
    pthread_mutex_unlock(&g_lock);
}

static void impl_device_noop(JNIEnv *e, jobject self, const jvalue *a) {
    (void)e; (void)self; (void)a;
}

static const PbxJniImpl k_audio_impls[] = {
    {"org/fmod/FMOD", "checkInit", "()Z", PBXRET_BOOL,
     (void *)impl_fmod_checkInit},
    {"org/fmod/FMOD", "supportsAAudio", "()Z", PBXRET_BOOL,
     (void *)impl_fmod_supportsAAudio},
    {"org/fmod/FMOD", "supportsLowLatency", "()Z", PBXRET_BOOL,
     (void *)impl_fmod_supportsLowLatency},
    {"org/fmod/FMOD", "getOutputSampleRate", "()I", PBXRET_INT,
     (void *)impl_fmod_outputSampleRate},
    {"org/fmod/FMOD", "getOutputBlockSize", "()I", PBXRET_INT,
     (void *)impl_fmod_outputBlockSize},
    {"org/fmod/AudioDevice", "<init>", "()V", PBXRET_VOID,
     (void *)impl_device_noop},
    {"org/fmod/AudioDevice", "init", "(IIII)Z", PBXRET_BOOL,
     (void *)impl_device_init},
    {"org/fmod/AudioDevice", "write", "([BI)V", PBXRET_VOID,
     (void *)impl_device_write},
    {"org/fmod/AudioDevice", "close", "()V", PBXRET_VOID,
     (void *)impl_device_close},
};

void pbx_audio_init(void) {
    for (size_t i = 0; i < sizeof k_audio_impls / sizeof k_audio_impls[0]; i++)
        pbx_jni_register(&k_audio_impls[i]);
}
