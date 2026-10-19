/* Object model + method/field/native registries for the fake JNI. */
#include "fake_jvm.h"

#include <inttypes.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---------------- object model ---------------- */

static PbxObject *g_objects; /* linked list (classes & live objects) */
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static long g_stats_findclass, g_stats_newstring, g_stats_newobj;

static PbxObject *obj_alloc(PbxObjKind kind, const char *cls) {
    PbxObject *o = calloc(1, sizeof *o);
    if (!o) abort();
    o->kind = kind;
    o->cls = cls ? strdup(cls) : NULL;
    o->grefs = 1;
    return o;
}

PbxObject *pbx_obj_class_find(const char *cls) {
    if (!cls) return NULL;
    pthread_mutex_lock(&g_lock);
    for (PbxObject *o = g_objects; o; o = o->next) {
        if (o->kind == PBXOBJ_CLASS && o->cls && strcmp(o->cls, cls) == 0) {
            pthread_mutex_unlock(&g_lock);
            return o;
        }
    }
    PbxObject *o = obj_alloc(PBXOBJ_CLASS, cls);
    o->next = g_objects;
    g_objects = o;
    g_stats_findclass++;
    pthread_mutex_unlock(&g_lock);
    return o;
}

PbxObject *pbx_obj_new_string(const char *utf8) {
    PbxObject *o = obj_alloc(PBXOBJ_STRING, "java/lang/String");
    o->utf8 = strdup(utf8 ? utf8 : "");
    o->utf8_len = strlen(o->utf8);
    pthread_mutex_lock(&g_lock);
    g_stats_newstring++;
    pthread_mutex_unlock(&g_lock);
    return o;
}

PbxObject *pbx_obj_new(const char *cls) {
    PbxObject *o = obj_alloc(PBXOBJ_OBJ, cls ? cls : "java/lang/Object");
    pthread_mutex_lock(&g_lock);
    g_stats_newobj++;
    o->next = g_objects;
    g_objects = o;
    pthread_mutex_unlock(&g_lock);
    return o;
}

PbxObject *pbx_obj_new_array(char akind, jsize n) {
    PbxObject *o = obj_alloc(PBXOBJ_ARRAY, NULL);
    o->akind = akind;
    o->alen = n < 0 ? 0 : n;
    size_t esz;
    switch (akind) {
    case 'Z': case 'B': case 'C': case 'S': esz = 1; break;
    case 'I': esz = 4; break;
    case 'J': esz = 8; break;
    case 'F': esz = 4; break;
    case 'D': esz = 8; break;
    default: esz = 1; break;
    }
    o->data = calloc((size_t)(n < 0 ? 0 : n) + 1, esz);
    pthread_mutex_lock(&g_lock);
    o->next = g_objects;
    g_objects = o;
    pthread_mutex_unlock(&g_lock);
    return o;
}

PbxObject *pbx_obj_as(jobject o) {
    /* Our objects are real heap pointers with a kind tag in the first word.
     * Foreign pointers (NULL, small ints) get rejected heuristically. */
    if (!o) return NULL;
    PbxObject *p = (PbxObject *)o;
    /* sanity: kind must be one of ours */
    if ((unsigned)p->kind > (unsigned)PBXOBJ_THROWABLE) return NULL;
    if (!p->cls && p->kind != PBXOBJ_ARRAY) return NULL;
    return p;
}

const char *pbx_obj_classname(jobject o) {
    PbxObject *p = pbx_obj_as(o);
    return p ? p->cls : NULL;
}

char *pbx_jstring_dup(jstring s) {
    PbxObject *p = pbx_obj_as(s);
    if (!p || p->kind != PBXOBJ_STRING) return strdup("");
    return strdup(p->utf8 ? p->utf8 : "");
}

void pbx_obj_dump_stats(void) {
    long n = 0;
    for (PbxObject *o = g_objects; o; o = o->next) n++;
    fprintf(stderr, "[jni] objects live=%ld findclass=%ld newstring=%ld newobj=%ld\n",
            n, g_stats_findclass, g_stats_newstring, g_stats_newobj);
}

/* ---------------- method / field registries ---------------- */

static PbxMethodId *g_methods;
static PbxFieldId *g_fields;
static long g_stats_methodid, g_stats_unimplemented;

static PbxRetKind ret_from_sig(const char *sig) {
    switch (*sig) {
    case 'V': return PBXRET_VOID;
    case 'L': case '[': return PBXRET_OBJ;
    case 'Z': return PBXRET_BOOL;
    case 'B': return PBXRET_BYTE;
    case 'C': return PBXRET_CHAR;
    case 'S': return PBXRET_SHORT;
    case 'I': return PBXRET_INT;
    case 'J': return PBXRET_LONG;
    case 'F': return PBXRET_FLOAT;
    case 'D': return PBXRET_DOUBLE;
    default: return PBXRET_OBJ;
    }
}

static int parse_args(const char *sig, char *out, int max) {
    /* sig points at '(' */
    int n = 0;
    const char *p = sig;
    if (*p == '(') p++;
    while (*p && *p != ')' && n < max) {
        int arr = 0;
        while (*p == '[') { arr = 1; p++; }
        if (*p == 'L') {
            while (*p && *p != ';') p++;
            if (*p == ';') p++;
            out[n++] = 'L';
        } else if (*p) {
            out[n++] = arr ? '[' : *p;
            p++;
        }
    }
    return n;
}

PbxMethodId *pbx_method_get(const char *cls, const char *name, const char *sig) {
    pthread_mutex_lock(&g_lock);
    for (PbxMethodId *m = g_methods; m; m = m->next) {
        if (strcmp(m->cls, cls) == 0 && strcmp(m->name, name) == 0 &&
            strcmp(m->sig, sig) == 0) {
            pthread_mutex_unlock(&g_lock);
            return m;
        }
    }
    PbxMethodId *m = calloc(1, sizeof *m);
    m->cls = strdup(cls);
    m->name = strdup(name);
    m->sig = strdup(sig);
    const char *r = strchr(sig, ')');
    m->ret = r ? ret_from_sig(r + 1) : PBXRET_VOID;
    m->n_args = (char)parse_args(sig, m->arg_types, sizeof m->arg_types);
    m->impl = pbx_jni_find(cls, name, sig);
    m->next = g_methods;
    g_methods = m;
    g_stats_methodid++;
    pthread_mutex_unlock(&g_lock);
    return m;
}

PbxFieldId *pbx_field_get(const char *cls, const char *name, const char *sig,
                          int is_static) {
    pthread_mutex_lock(&g_lock);
    for (PbxFieldId *f = g_fields; f; f = f->next) {
        if (f->is_static == is_static && strcmp(f->cls, cls) == 0 &&
            strcmp(f->name, name) == 0) {
            pthread_mutex_unlock(&g_lock);
            return f;
        }
    }
    PbxFieldId *f = calloc(1, sizeof *f);
    f->cls = strdup(cls);
    f->name = strdup(name);
    f->sig = sig ? strdup(sig) : NULL;
    f->is_static = is_static;
    f->next = g_fields;
    g_fields = f;
    pthread_mutex_unlock(&g_lock);
    return f;
}

/* registry storage: dynamic array of static impl descriptors */
static const PbxJniImpl **g_impls;
static int g_nimpls;
static pthread_mutex_t g_impl_lock = PTHREAD_MUTEX_INITIALIZER;

void pbx_jni_register_impl(const PbxJniImpl *impl) {
    pthread_mutex_lock(&g_impl_lock);
    g_impls = realloc(g_impls, (size_t)(g_nimpls + 1) * sizeof *g_impls);
    g_impls[g_nimpls++] = impl;
    pthread_mutex_unlock(&g_impl_lock);

    /* The engine can resolve (and cache) a Java method before its implementation
     * is registered -- e.g. it looks up NativeGLJavaInterface.showKeyboard
     * during bootstrap, while the IME shim registers it after the display is up.
     * A cached PbxMethodId keeps the impl pointer it found the first time, so
     * refresh any unbound entry that this registration now covers. */
    pthread_mutex_lock(&g_lock);
    for (PbxMethodId *m = g_methods; m; m = m->next) {
        if (m->impl) continue;
        if (impl->name && strcmp(impl->name, m->name) != 0) continue;
        if (impl->sig && strcmp(impl->sig, m->sig) != 0) continue;
        if (impl->cls && strcmp(impl->cls, m->cls) != 0) continue;
        m->impl = impl;
        m->logged = 0;
    }
    pthread_mutex_unlock(&g_lock);
}

void pbx_jni_register(const PbxJniImpl *impl) { pbx_jni_register_impl(impl); }

const PbxJniImpl *pbx_jni_find(const char *cls, const char *name, const char *sig) {
    pthread_mutex_lock(&g_impl_lock);
    const PbxJniImpl *found = NULL;
    for (int i = 0; i < g_nimpls; i++) {
        const PbxJniImpl *im = g_impls[i];
        if (strcmp(im->name, name) == 0 &&
            (!im->sig || strcmp(im->sig, sig) == 0) &&
            (!im->cls || strcmp(im->cls, cls) == 0)) {
            found = im;
            break;
        }
    }
    pthread_mutex_unlock(&g_impl_lock);
    return found;
}

/* ---------------- static fields ---------------- */

bool pbx_static_field_int(const char *cls, const char *name, jint *out) {
    struct { const char *cls, *name; jint v; } table[] = {
        {"android/os/Build$VERSION", "SDK_INT", 34},
        {"android/os/Build$VERSION", "SDK_INT_MIN", 26},
        {"android/os/Build$VERSION", "PREVIEW_SDK_INT", 0},
        {"android/os/Build$VERSION", "CODENAME", 0},
        {"android/os/Build$VERSION", "SECURITY_PATCH", 0},
        {"android/os/Build", "VERSION", 0},
        {NULL, NULL, 0},
    };
    for (int i = 0; table[i].cls; i++) {
        if (strcmp(table[i].cls, cls) == 0 && strcmp(table[i].name, name) == 0) {
            *out = table[i].v;
            return true;
        }
    }
    /* android.os.Build fields that are ints are rare; default not found */
    if (strncmp(cls, "android/os/Build", 16) == 0) {
        *out = 0;
        return true;
    }
    return false;
}

bool pbx_static_field_obj(const char *cls, const char *name, jobject *out, JNIEnv *env) {
    (void)env;
    struct { const char *cls, *name, *val; } table[] = {
        {"android/os/Build", "MANUFACTURER", "Google"},
        {"android/os/Build", "BRAND", "generic"},
        {"android/os/Build", "DEVICE", "penguinblox"},
        {"android/os/Build", "MODEL", "PenguinBlox"},
        {"android/os/Build", "PRODUCT", "penguinblox"},
        {"android/os/Build", "HARDWARE", "penguinblox"},
        {"android/os/Build", "SERIAL", "PBX0000000001"},
        {"android/os/Build", "BOOTLOADER", "unknown"},
        {"android/os/Build", "RADIO", "unknown"},
        {"android/os/Build", "TAGS", "release-keys"},
        {"android/os/Build", "TYPE", "user"},
        {"android/os/Build", "BOARD", "linux"},
        {"android/os/Build$VERSION", "CODENAME", "REL"},
        {"android/os/Build$VERSION", "SECURITY_PATCH", "2024-06-05"},
        {"android/os/Build$VERSION", "BASE_OS", NULL},
        {"android/os/LocaleList", "DEFAULT", NULL},
        {NULL, NULL, NULL},
    };
    for (int i = 0; table[i].cls; i++) {
        if (strcmp(table[i].cls, cls) == 0 && strcmp(table[i].name, name) == 0) {
            *out = table[i].val ? (jobject)pbx_obj_new_string(table[i].val) : NULL;
            return true;
        }
    }
    if (strcmp(cls, "android/os/Build$VERSION") == 0) {
        *out = NULL;
        return true;
    }
    return false;
}

/* ---------------- native registry ---------------- */

static PbxNative *g_natives;
static pthread_mutex_t g_nat_lock = PTHREAD_MUTEX_INITIALIZER;

void pbx_native_register(const char *cls, const char *name, const char *sig, void *fn) {
    pthread_mutex_lock(&g_nat_lock);
    PbxNative *n = calloc(1, sizeof *n);
    n->cls = strdup(cls);
    n->name = strdup(name);
    n->sig = sig ? strdup(sig) : NULL;
    n->fn = fn;
    n->next = g_natives;
    g_natives = n;
    pthread_mutex_unlock(&g_nat_lock);
    fprintf(stderr, "[jni] RegisterNatives: %s.%s %s\n", cls, name, sig ? sig : "");
}

void *pbx_native_find(const char *cls, const char *name, const char *sig) {
    pthread_mutex_lock(&g_nat_lock);
    void *fn = NULL;
    for (PbxNative *n = g_natives; n; n = n->next) {
        if (strcmp(n->cls, cls) == 0 && strcmp(n->name, name) == 0 &&
            (!sig || !n->sig || strcmp(n->sig, sig) == 0)) {
            fn = n->fn;
            break;
        }
    }
    pthread_mutex_unlock(&g_nat_lock);
    return fn;
}

void pbx_native_dump(void) {
    pthread_mutex_lock(&g_nat_lock);
    long c = 0;
    for (PbxNative *n = g_natives; n; n = n->next) c++;
    fprintf(stderr, "[jni] registered natives: %ld\n", c);
    pthread_mutex_unlock(&g_nat_lock);
}

void pbx_jni_note_unimpl(void) { g_stats_unimplemented++; }

void pbx_jni_report(void) {
    pthread_mutex_lock(&g_lock);
    pthread_mutex_lock(&g_impl_lock);
    long nm = 0;
    for (PbxMethodId *m = g_methods; m; m = m->next) nm++;
    fprintf(stderr,
            "[jni] report: methods=%ld unimplemented_calls=%ld impls=%d\n",
            nm, g_stats_unimplemented, g_nimpls);
    /* list top unimplemented methods */
    for (PbxMethodId *m = g_methods; m; m = m->next) {
        if (!m->impl && m->logged) {
            fprintf(stderr, "[jni]   unimplemented: %s.%s %s\n", m->cls, m->name, m->sig);
        }
    }
    pthread_mutex_unlock(&g_impl_lock);
    pthread_mutex_unlock(&g_lock);
    pbx_obj_dump_stats();
}
