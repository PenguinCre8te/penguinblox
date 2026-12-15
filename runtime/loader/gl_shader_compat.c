/* Mesa GLES rejects mixed signed/unsigned arithmetic in shader indices emitted
 * by this Android client. Repair the exact generated unsigned expression at
 * the API boundary; never modify the APK or general shader arithmetic. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef void (*ShaderSourceFn)(unsigned, int, const char *const *, const int *);
static ShaderSourceFn real_shader_source;
static pthread_once_t shader_once = PTHREAD_ONCE_INIT;

static void load_shader_source(void) {
    void *gles = dlopen("libGLESv2.so.2", RTLD_NOW | RTLD_LOCAL);
    if (gles) real_shader_source = (ShaderSourceFn)dlsym(gles, "glShaderSource");
    if (!real_shader_source) fprintf(stderr, "[gl-compat] cannot resolve glShaderSource\n");
}

void glShaderSource(unsigned shader, int count, const char *const *strings,
                    const int *lengths) {
    pthread_once(&shader_once, load_shader_source);
    if (!real_shader_source) return;
    const char *enabled = getenv("PBX_FIX_SHADER_INDICES");
    if ((enabled && !strcmp(enabled, "0")) || count != 1 || !strings || !strings[0]) {
        real_shader_source(shader, count, strings, lengths);
        return;
    }
    size_t n = lengths && lengths[0] >= 0 ? (size_t)lengths[0] : strlen(strings[0]);
    if (n > 4 * 1024 * 1024) {
        real_shader_source(shader, count, strings, lengths);
        return;
    }
    static const char old[] = "u) * 1 + 0]";
    static const char replacement[] = "u) * 1u + 0u]";
    char *input = malloc(n + 1);
    if (!input) { real_shader_source(shader, count, strings, lengths); return; }
    memcpy(input, strings[0], n);
    input[n] = 0;
    /* Embedded NULs cannot be safely searched as C strings; leave them alone. */
    if (memchr(input, 0, n) || !strstr(input, old)) {
        free(input);
        real_shader_source(shader, count, strings, lengths);
        return;
    }
    size_t hits = 0;
    for (const char *p = input; (p = strstr(p, old)); p += sizeof old - 1) hits++;
    size_t size = n + hits * ((sizeof replacement) - (sizeof old));
    char *fixed = malloc(size + 1);
    if (!fixed) { free(input); real_shader_source(shader, count, strings, lengths); return; }
    const char *p = input, *match;
    char *out = fixed;
    while ((match = strstr(p, old))) {
        size_t len = (size_t)(match - p);
        memcpy(out, p, len); out += len;
        memcpy(out, replacement, sizeof replacement - 1); out += sizeof replacement - 1;
        p = match + sizeof old - 1;
    }
    strcpy(out, p);
    const char *one[] = {fixed};
    int fixed_len = (int)size;
    real_shader_source(shader, 1, one, &fixed_len);
    free(fixed);
    free(input);
}
