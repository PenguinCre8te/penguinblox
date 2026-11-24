/* Bionic system-property & abort-message helpers (libc-level Android APIs
 * that glibc does not provide). Owned by libandroid because it is always
 * in the engine's DT_NEEDED list. */
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "android_abi.h"

/* bionic: PROP_NAME_MAX=32, PROP_VALUE_MAX=92 */
#define PBX_PROP_NAME_MAX  32
#define PBX_PROP_VALUE_MAX 92

static const struct {
    const char *name;
    const char *value;
} k_props[] = {
    {"ro.build.version.sdk", "34"},
    {"ro.build.version.release", "14"},
    {"ro.build.version.security_patch", "2024-06-05"},
    {"ro.build.version.codename", "REL"},
    {"ro.build.id", "UP1A.231005.007"},
    {"ro.build.display.id", "penguinblox"},
    {"ro.product.cpu.abi", PBX_ANDROID_ABI},
    {"ro.product.cpu.abilist", PBX_ANDROID_ABILIST},
    {"ro.product.cpu.abilist64", PBX_ANDROID_ABILIST64},
    {"ro.product.cpu.abilist32", PBX_ANDROID_ABILIST32},
    {"ro.product.manufacturer", "Google"},
    {"ro.product.brand", "generic"},
    {"ro.product.model", "PenguinBlox"},
    {"ro.product.name", "penguinblox"},
    {"ro.product.device", "penguinblox"},
    {"ro.hardware", "penguinblox"},
    {"ro.board.platform", "linux"},
    {"ro.serialno", "PBX0000000001"},
    {"ro.debuggable", "0"},
    {"ro.secure", "1"},
    {"ro.zygote", "zygote64"},
    {"ro.kernel.qemu", "0"},
    {"init.svc.adbd", "stopped"},
    {"persist.sys.locale", "en-US"},
    {"persist.sys.language", "en"},
    {"persist.sys.country", "US"},
    {"sys.timezone", "UTC"},
    {"ro.com.google.clientidbase", "android-roblox"},
    {"qemu.sf.lcd_density", "240"},
    {"ro.sf.lcd_density", "240"},
    {"pm.dexopt.first-boot", "quicken"},
    {"persist.sys.dalvik.vm.lib.2", "libart.so"},
    {"ro.build.type", "user"},
    {"ro.build.tags", "release-keys"},
    {"gsm.version.baseband", "1.0.0"},
    {"bluetooth.enabled", "1"},
    {"wifi.interface", "wlan0"},
    {"net.dns1", "1.1.1.1"},
    {NULL, NULL},
};

int __system_property_get(const char *name, char *value) {
    if (!value) return 0;
    value[0] = '\0';
    if (!name) return 0;
    for (int i = 0; k_props[i].name; i++) {
        if (strcmp(k_props[i].name, name) == 0) {
            snprintf(value, PBX_PROP_VALUE_MAX, "%s", k_props[i].value);
            return (int)strlen(value);
        }
    }
    return 0; /* unknown property: empty value */
}

void android_set_abort_message(const char *msg) {
    if (!msg) return;
    fprintf(stderr, "F/abort: %s\n", msg);
    fflush(stderr);
}
