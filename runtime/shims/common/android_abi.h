#ifndef PBX_ANDROID_ABI_H
#define PBX_ANDROID_ABI_H

/* Keep the Android ABI we report and the APK split we load in sync with the
 * native host ABI. The engine library must match the loader architecture. */
#if defined(__x86_64__)
#define PBX_ANDROID_ABI "x86_64"
#define PBX_ANDROID_ABILIST "x86_64,x86,armeabi-v7a,armeabi"
#define PBX_ANDROID_ABILIST64 "x86_64"
#define PBX_ANDROID_ABILIST32 "x86,armeabi-v7a,armeabi"
#define PBX_JAVA_OS_ARCH "x86_64"
#elif defined(__aarch64__)
#define PBX_ANDROID_ABI "arm64-v8a"
#define PBX_ANDROID_ABILIST "arm64-v8a,armeabi-v7a,armeabi"
#define PBX_ANDROID_ABILIST64 "arm64-v8a"
#define PBX_ANDROID_ABILIST32 "armeabi-v7a,armeabi"
#define PBX_JAVA_OS_ARCH "aarch64"
#else
#error "PenguinBlox supports x86_64 and aarch64 hosts"
#endif

#endif
