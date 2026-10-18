/* AAssetManager / AAsset backed by the extracted APK assets directory. */
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../common/anw_contract.h"

/* Opaque Android types; only ever passed around as pointers. */
typedef struct AAssetManager AAssetManager;
typedef struct AAsset AAsset;

struct AAssetManager {
    int magic;
};

struct AAsset {
    FILE *f;
    long length;
    char *buffer; /* lazily filled by AAsset_getBuffer */
};

#define PBX_ASSET_MAGIC 0x50425841 /* 'PBXA' */

static struct AAssetManager g_mgr = {PBX_ASSET_MAGIC};
static char g_assets_dir[4096];

void pbx_set_assets_dir(const char *path) {
    if (!path) return;
    snprintf(g_assets_dir, sizeof g_assets_dir, "%s", path);
}

const char *pbx_get_assets_dir(void) {
    if (!g_assets_dir[0]) {
        const char *env = getenv("PBX_ASSETS_DIR");
        if (env && env[0]) {
            snprintf(g_assets_dir, sizeof g_assets_dir, "%s", env);
        } else {
            snprintf(g_assets_dir, sizeof g_assets_dir, "workspace/apk/assets");
        }
    }
    return g_assets_dir;
}

AAssetManager *AAssetManager_fromJava(void *env, void *assetManager) {
    (void)env;
    (void)assetManager;
    pbx_get_assets_dir(); /* resolve from env */
    return &g_mgr;
}

/* Android AMode values. */
#define AASSET_MODE_UNKNOWN      0
#define AASSET_MODE_RANDOM       1
#define AASSET_MODE_STREAMING    2
#define AASSET_MODE_BUFFER       3

static int trace_assets(void) {
    static int on = -1;
    if (on < 0) {
        const char *v = getenv("PBX_TRACE_ASSETS");
        on = v && v[0] && v[0] != '0';
    }
    return on;
}

static AAsset *asset_open(const char *filename, int mode) {
    (void)mode;
    const char *root = pbx_get_assets_dir();
    const char *content = getenv("PBX_CONTENT_DIR");
    char path[4608];
    FILE *f = NULL;
    /* Some callers use absolute-ish names ("images/foo.png"). */
    if (filename[0] == '/') {
        snprintf(path, sizeof path, "%s", filename);
        f = fopen(path, "rb");
    } else {
        /* `rbxasset://x` lives under <assets>/content/x on Android, but callers
         * that mirror the raw APK layout ask for `content/x` directly. Try both. */
        if (content) {
            snprintf(path, sizeof path, "%s/%s", content, filename);
            f = fopen(path, "rb");
        }
        if (!f) {
            snprintf(path, sizeof path, "%s/%s", root, filename);
            f = fopen(path, "rb");
        }
    }
    if (trace_assets())
        fprintf(stderr, "[assets] %-64s %s\n", filename, f ? path : "MISS");
    if (!f) return NULL;
    AAsset *a = calloc(1, sizeof *a);
    if (!a) {
        fclose(f);
        return NULL;
    }
    a->f = f;
    fseek(f, 0, SEEK_END);
    a->length = ftell(f);
    fseek(f, 0, SEEK_SET);
    return a;
}

AAsset *AAssetManager_open(AAssetManager *mgr, const char *filename, int mode) {
    (void)mgr;
    return asset_open(filename, mode);
}

AAsset *AAsset_open(AAssetManager *mgr, const char *filename, int mode) {
    return asset_open(filename, mode);
}

int AAsset_read(AAsset *a, void *buf, size_t count) {
    if (!a || !a->f) return -1;
    size_t n = fread(buf, 1, count, a->f);
    if (n == 0 && ferror(a->f)) return -1;
    return (int)n;
}

long AAsset_seek(AAsset *a, long offset, int whence) {
    if (!a || !a->f) return -1;
    return fseek(a->f, offset, whence);
}

const void *AAsset_getBuffer(AAsset *a) {
    if (!a || !a->f) return NULL;
    if (a->buffer) return a->buffer;
    a->buffer = malloc((size_t)a->length + 1);
    if (!a->buffer) return NULL;
    fseek(a->f, 0, SEEK_SET);
    size_t n = fread(a->buffer, 1, (size_t)a->length, a->f);
    a->buffer[n] = '\0';
    fseek(a->f, 0, SEEK_SET);
    return a->buffer;
}

long AAsset_getLength(AAsset *a) { return a ? a->length : -1; }
long AAsset_getLength64(AAsset *a) { return a ? a->length : -1; }
long AAsset_getRemainingLength(AAsset *a) {
    if (!a || !a->f) return -1;
    return a->length - ftell(a->f);
}
long AAsset_getRemainingLength64(AAsset *a) { return AAsset_getRemainingLength(a); }

int AAsset_close(AAsset *a) {
    if (!a) return 0;
    if (a->f) fclose(a->f);
    free(a->buffer);
    free(a);
    return 0;
}

int AAsset_openFileDescriptor(AAsset *a, long *outStart, size_t *outLength) {
    (void)a;
    (void)outStart;
    (void)outLength;
    return -1; /* not supported: assets are plain files, not zip entries */
}
