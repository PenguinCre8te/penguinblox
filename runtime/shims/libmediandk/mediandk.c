/* libmediandk shim: AMediaFormat is real (used for metadata plumbing);
 * AMediaCodec always fails gracefully so the engine falls back to no-video. */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef int32_t media_status_t;
typedef struct AMediaFormat AMediaFormat;
typedef struct AMediaCodec AMediaCodec;
typedef struct AMediaCrypto AMediaCrypto;
typedef struct ANativeWindow ANativeWindow;
typedef struct AMediaCodecBufferInfo {
    int32_t offset;
    int32_t size;
    int64_t presentationTimeUs;
    uint32_t flags;
} AMediaCodecBufferInfo;

#define AMEDIA_OK 0
#define AMEDIA_ERROR_UNKNOWN 0x80000000
#define AMEDIA_ERROR_UNSUPPORTED 0x80000001
#define AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM 4
#define AMEDIACODEC_CONFIGURE_FLAG_ENCODE 1
#define AMEDIACODEC_INFO_OUTPUT_BUFFERS_CHANGED (-3)
#define AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED (-2)
#define AMEDIACODEC_INFO_TRY_AGAIN_LATER (-1)
#define AMEDIACODEC_BUFFER_INDEX_INVALID (-1)

/* ---- exported format key objects (real char* pointers) ---- */
const char *AMEDIAFORMAT_KEY_BIT_RATE = "bit-rate";
const char *AMEDIAFORMAT_KEY_CHANNEL_COUNT = "channel-count";
const char *AMEDIAFORMAT_KEY_COLOR_FORMAT = "color-format";
const char *AMEDIAFORMAT_KEY_FRAME_RATE = "frame-rate";
const char *AMEDIAFORMAT_KEY_HEIGHT = "height";
const char *AMEDIAFORMAT_KEY_I_FRAME_INTERVAL = "i-frame-interval";
const char *AMEDIAFORMAT_KEY_MIME = "mime";
const char *AMEDIAFORMAT_KEY_SAMPLE_RATE = "sample-rate";
const char *AMEDIAFORMAT_KEY_STRIDE = "stride";
const char *AMEDIAFORMAT_KEY_WIDTH = "width";

/* ---- AMediaFormat: simple key/value store ---- */
#define PBX_FMT_MAX_ENTRIES 48

struct AMediaFormat {
    struct {
        char key[64];
        int type; /* 1=int32 2=float 3=string 4=buffer */
        int64_t i;
        float f;
        char *s;
        void *buf;
        size_t buf_size;
    } e[PBX_FMT_MAX_ENTRIES];
    int count;
};

static int fmt_index(AMediaFormat *f, const char *name) {
    for (int i = 0; i < f->count; i++) {
        if (strcmp(f->e[i].key, name) == 0) return i;
    }
    return -1;
}

AMediaFormat *AMediaFormat_new(void) {
    return calloc(1, sizeof(AMediaFormat));
}

void AMediaFormat_delete(AMediaFormat *f) {
    if (!f) return;
    for (int i = 0; i < f->count; i++) {
        free(f->e[i].s);
        free(f->e[i].buf);
    }
    free(f);
}

void AMediaFormat_setInt32(AMediaFormat *f, const char *name, int32_t value) {
    if (!f || !name || f->count >= PBX_FMT_MAX_ENTRIES) return;
    int idx = fmt_index(f, name);
    if (idx < 0) {
        idx = f->count++;
        snprintf(f->e[idx].key, sizeof f->e[idx].key, "%s", name);
    }
    f->e[idx].type = 1;
    f->e[idx].i = value;
}

bool AMediaFormat_getInt32(AMediaFormat *f, const char *name, int32_t *out) {
    if (!f || !name || !out) return false;
    int idx = fmt_index(f, name);
    if (idx < 0 || f->e[idx].type != 1) return false;
    *out = (int32_t)f->e[idx].i;
    return true;
}

void AMediaFormat_setFloat(AMediaFormat *f, const char *name, float value) {
    if (!f || !name || f->count >= PBX_FMT_MAX_ENTRIES) return;
    int idx = fmt_index(f, name);
    if (idx < 0) {
        idx = f->count++;
        snprintf(f->e[idx].key, sizeof f->e[idx].key, "%s", name);
    }
    f->e[idx].type = 2;
    f->e[idx].f = value;
}

void AMediaFormat_setString(AMediaFormat *f, const char *name, const char *value) {
    if (!f || !name || f->count >= PBX_FMT_MAX_ENTRIES) return;
    int idx = fmt_index(f, name);
    if (idx < 0) {
        idx = f->count++;
        snprintf(f->e[idx].key, sizeof f->e[idx].key, "%s", name);
    }
    free(f->e[idx].s);
    f->e[idx].type = 3;
    f->e[idx].s = value ? strdup(value) : NULL;
}

void AMediaFormat_setBuffer(AMediaFormat *f, const char *name, const void *buf, size_t size) {
    if (!f || !name || f->count >= PBX_FMT_MAX_ENTRIES) return;
    int idx = fmt_index(f, name);
    if (idx < 0) {
        idx = f->count++;
        snprintf(f->e[idx].key, sizeof f->e[idx].key, "%s", name);
    }
    free(f->e[idx].buf);
    f->e[idx].type = 4;
    f->e[idx].buf = malloc(size ? size : 1);
    if (f->e[idx].buf && buf) memcpy(f->e[idx].buf, buf, size);
    f->e[idx].buf_size = size;
}

bool AMediaFormat_getBuffer(AMediaFormat *f, const char *name, const void **out,
                            size_t *out_size) {
    if (!f || !name || !out) return false;
    int idx = fmt_index(f, name);
    if (idx < 0 || f->e[idx].type != 4) return false;
    *out = f->e[idx].buf;
    if (out_size) *out_size = f->e[idx].buf_size;
    return true;
}

char *AMediaFormat_toString(AMediaFormat *f) {
    if (!f) return NULL;
    char *out = malloc(2048);
    if (!out) return NULL;
    size_t used = 0;
    used += (size_t)snprintf(out + used, 2048 - used, "AMediaFormat(");
    for (int i = 0; i < f->count && used < 2000; i++) {
        used += (size_t)snprintf(out + used, 2048 - used, "%s%s=", i ? ", " : "",
                                 f->e[i].key);
        switch (f->e[i].type) {
        case 1: used += (size_t)snprintf(out + used, 2048 - used, "%lld",
                                         (long long)f->e[i].i); break;
        case 2: used += (size_t)snprintf(out + used, 2048 - used, "%g",
                                         (double)f->e[i].f); break;
        case 3: used += (size_t)snprintf(out + used, 2048 - used, "%s",
                                         f->e[i].s ? f->e[i].s : "(null)"); break;
        case 4: used += (size_t)snprintf(out + used, 2048 - used, "buf[%zu]",
                                         f->e[i].buf_size); break;
        }
    }
    snprintf(out + used, 2048 - used, ")");
    return out;
}

/* ---- AMediaCodec: always unsupported ---- */

static void codec_warn(const char *fn) {
    fprintf(stderr, "[libmediandk] %s: video decode unavailable (stub)\n", fn);
}

AMediaCodec *AMediaCodec_createDecoderByType(const char *mime_type) {
    (void)mime_type;
    codec_warn("createDecoderByType");
    return NULL;
}

AMediaCodec *AMediaCodec_createEncoderByType(const char *mime_type) {
    (void)mime_type;
    codec_warn("createEncoderByType");
    return NULL;
}

media_status_t AMediaCodec_delete(AMediaCodec *c) { (void)c; return AMEDIA_OK; }
media_status_t AMediaCodec_configure(AMediaCodec *c, const AMediaFormat *fmt,
                                     ANativeWindow *window, AMediaCrypto *crypto,
                                     uint32_t flags) {
    (void)c; (void)fmt; (void)window; (void)crypto; (void)flags;
    codec_warn("configure");
    return AMEDIA_ERROR_UNSUPPORTED;
}
media_status_t AMediaCodec_start(AMediaCodec *c) { (void)c; return AMEDIA_ERROR_UNSUPPORTED; }
media_status_t AMediaCodec_stop(AMediaCodec *c) { (void)c; return AMEDIA_OK; }
media_status_t AMediaCodec_flush(AMediaCodec *c) { (void)c; return AMEDIA_OK; }

int64_t AMediaCodec_dequeueInputBuffer(AMediaCodec *c, int64_t timeout_us) {
    (void)c; (void)timeout_us;
    return AMEDIACODEC_INFO_TRY_AGAIN_LATER;
}

media_status_t AMediaCodec_queueInputBuffer(AMediaCodec *c, size_t idx, off_t offset,
                                            size_t size, uint64_t time, uint32_t flags) {
    (void)c; (void)idx; (void)offset; (void)size; (void)time; (void)flags;
    return AMEDIA_ERROR_UNSUPPORTED;
}

int64_t AMediaCodec_dequeueOutputBuffer(AMediaCodec *c, AMediaCodecBufferInfo *info,
                                        int64_t timeout_us) {
    (void)c; (void)info; (void)timeout_us;
    return AMEDIACODEC_INFO_TRY_AGAIN_LATER;
}

uint8_t *AMediaCodec_getInputBuffer(AMediaCodec *c, size_t idx, size_t *out_size) {
    (void)c; (void)idx;
    if (out_size) *out_size = 0;
    return NULL;
}

uint8_t *AMediaCodec_getOutputBuffer(AMediaCodec *c, size_t idx, size_t *out_size) {
    (void)c; (void)idx;
    if (out_size) *out_size = 0;
    return NULL;
}

AMediaFormat *AMediaCodec_getOutputFormat(AMediaCodec *c) {
    (void)c;
    return AMediaFormat_new();
}

media_status_t AMediaCodec_releaseOutputBuffer(AMediaCodec *c, size_t idx, int render) {
    (void)c; (void)idx; (void)render;
    return AMEDIA_OK;
}

/* ---- 2.750+: codec-by-name + camera image reader surface ----
 * The engine now references these directly. There is no Android codec or
 * camera pipeline on this host, so creation fails gracefully (same policy
 * as AMediaCodec above) and the engine falls back to no-video/no-camera.
 * The acquire/release/delete entry points stay safe no-ops in case a
 * partially constructed object is ever handed back. */

AMediaCodec *AMediaCodec_createCodecByName(const char *name) {
    (void)name;
    codec_warn("createCodecByName");
    return NULL;
}

typedef struct AImageReader AImageReader;
typedef struct AImage AImage;
typedef struct AHardwareBuffer AHardwareBuffer;

media_status_t AImageReader_newWithUsage(int32_t width, int32_t height,
                                         int32_t format, int32_t max_images,
                                         uint64_t usage, AImageReader **reader) {
    (void)width; (void)height; (void)format; (void)max_images; (void)usage;
    if (reader) *reader = NULL;
    codec_warn("AImageReader_newWithUsage");
    return AMEDIA_ERROR_UNSUPPORTED;
}

void AImageReader_delete(AImageReader *reader) { (void)reader; }

media_status_t AImageReader_getWindow(AImageReader *reader,
                                      ANativeWindow **window) {
    (void)reader;
    if (window) *window = NULL;
    return AMEDIA_ERROR_UNSUPPORTED;
}

media_status_t AImageReader_acquireNextImage(AImageReader *reader,
                                             AImage **image) {
    (void)reader;
    if (image) *image = NULL;
    return AMEDIA_ERROR_UNSUPPORTED;
}

void AImage_delete(AImage *image) { (void)image; }

media_status_t AImage_getHardwareBuffer(AImage *image,
                                        AHardwareBuffer **buffer) {
    (void)image;
    if (buffer) *buffer = NULL;
    return AMEDIA_ERROR_UNSUPPORTED;
}

media_status_t AImage_getTimestamp(AImage *image, int64_t *timestamp_ns) {
    (void)image;
    if (timestamp_ns) *timestamp_ns = 0;
    return AMEDIA_ERROR_UNSUPPORTED;
}

void AHardwareBuffer_acquire(AHardwareBuffer *buffer) { (void)buffer; }
void AHardwareBuffer_release(AHardwareBuffer *buffer) { (void)buffer; }
