/* libjnigraphics: AndroidBitmap_* for image_processing_util_jni /
 * renderscript-toolkit. We back all bitmaps with a tiny static RGBA buffer
 * (1x1): getInfo reports that size, lockPixels hands out the buffer — self
 * consistent so any w*h-sized access by callers stays in bounds. */
#include <jni.h>
#include <stdint.h>
#include <string.h>

enum {
    ANDROID_BITMAP_RESULT_SUCCESS = 0,
    ANDROID_BITMAP_RESULT_BAD_PARAMETER = -1,
    ANDROID_BITMAP_RESULT_JNI_EXCEPTION = -2,
    ANDROID_BITMAP_RESULT_ALLOCATION_FAILED = -3,
};

enum {
    ANDROID_BITMAP_FORMAT_NONE = 0,
    ANDROID_BITMAP_FORMAT_RGBA_8888 = 1,
    ANDROID_BITMAP_FORMAT_RGB_565 = 4,
    ANDROID_BITMAP_FORMAT_A_8 = 8,
};

typedef struct {
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    int32_t format;
    uint32_t flags;
} AndroidBitmapInfo;

static unsigned char g_pixels[4] = {0, 0, 0, 255};

int AndroidBitmap_getInfo(JNIEnv *env, jobject jbitmap, AndroidBitmapInfo *info) {
    (void)env;
    (void)jbitmap;
    if (!info) return ANDROID_BITMAP_RESULT_BAD_PARAMETER;
    info->width = 1;
    info->height = 1;
    info->stride = 4;
    info->format = ANDROID_BITMAP_FORMAT_RGBA_8888;
    info->flags = 0;
    return ANDROID_BITMAP_RESULT_SUCCESS;
}

int AndroidBitmap_lockPixels(JNIEnv *env, jobject jbitmap, void **addrPtr) {
    (void)env;
    (void)jbitmap;
    if (!addrPtr) return ANDROID_BITMAP_RESULT_BAD_PARAMETER;
    *addrPtr = g_pixels;
    return ANDROID_BITMAP_RESULT_SUCCESS;
}

int AndroidBitmap_unlockPixels(JNIEnv *env, jobject jbitmap) {
    (void)env;
    (void)jbitmap;
    return ANDROID_BITMAP_RESULT_SUCCESS;
}
