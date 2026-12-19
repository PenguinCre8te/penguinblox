/* Fake JavaVM + JNIEnv implementation.
 *
 * All JNIEnv/JavaVM usage inside libroblox.so goes through the vtables (no
 * imported symbols), so every slot must be non-NULL: unimplemented entries
 * point at a logging stub, common entries have real behaviour driven by the
 * registries in stubs.c.
 *
 * Compiled with -fno-strict-aliasing (the vtable is bulk-filled through a
 * pointer-to-pointer view of the struct). */
#define _GNU_SOURCE
#include "fake_jvm.h"
#include "browser.h"
#include "android_abi.h"

#include <time.h>

#include <dlfcn.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define MAXARGS 32

static JavaVM *g_vm;
static JNIEnv *g_env;          /* main-thread env slot (compat) */
static __thread JNIEnv *t_env; /* per-thread env slot */
static struct JNINativeInterface_ g_iface;
static struct JNIInvokeInterface_ g_invoke;

static int g_pending_exception; /* boolean */
static PbxObject *g_pending_throw;

/* A JNIEnv* points at a per-thread slot holding the (shared) function table.
 * libroblox installs per-thread JNI "hook" tables by writing through *env and
 * saving the previous table for delegation; if two threads shared one env slot
 * they would save each other's hook table as the "original" and delegate to
 * themselves forever. Hand out a distinct env slot per thread. */
static JNIEnv *thread_env(void) {
    if (!t_env) {
        if (!g_vm) pbx_jni_init(NULL, NULL);
        t_env = calloc(1, sizeof *t_env);
        if (!t_env) abort();
        *t_env = (const struct JNINativeInterface_ *)&g_iface;
    }
    return t_env;
}

static void jlog(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "[jni] ");
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}

/* ------------------------------------------------------------------ */
/* generic unimplemented slot                                          */
/* ------------------------------------------------------------------ */
int64_t pbx_jni_unimpl(void) {
    void *addr = __builtin_return_address(0);
    Dl_info info;
    static long count;
    if (__atomic_add_fetch(&count, 1, __ATOMIC_RELAXED) <= 40) {
        if (dladdr(addr, &info) && info.dli_fbase) {
            const char *mod = info.dli_fname ? strrchr(info.dli_fname, '/') : NULL;
            jlog("unimpl vtable call #%ld from %s+0x%llx",
                 count, mod ? mod + 1 : "?",
                 (unsigned long long)((uintptr_t)addr - (uintptr_t)info.dli_fbase));
        } else {
            jlog("unimpl vtable call #%ld from %p", count, addr);
        }
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* helpers                                                             */
/* ------------------------------------------------------------------ */
static void fill_args(const PbxMethodId *m, va_list ap, jvalue *out) {
    for (int i = 0; i < m->n_args && i < MAXARGS; i++) {
        switch (m->arg_types[i]) {
        case 'Z': out[i].z = (jboolean)va_arg(ap, int); break;
        case 'B': out[i].b = (jbyte)va_arg(ap, int); break;
        case 'C': out[i].c = (jchar)va_arg(ap, int); break;
        case 'S': out[i].s = (jshort)va_arg(ap, int); break;
        case 'I': out[i].i = va_arg(ap, jint); break;
        case 'J': out[i].j = va_arg(ap, jlong); break;
        case 'F': out[i].f = (jfloat)va_arg(ap, double); break;
        case 'D': out[i].d = va_arg(ap, jdouble); break;
        case 'L': case '[': default: out[i].l = va_arg(ap, void *); break;
        }
    }
}

typedef union {
    jint i; jlong j; jboolean z; jbyte b; jchar c; jshort s;
    jfloat f; jdouble d; jobject l;
} RVal;

static void trace_call(jobject self, PbxMethodId *m);
static void trace_urls(PbxMethodId *m, const jvalue *a);

static void dispatch(JNIEnv *env, jobject self, PbxMethodId *m, const jvalue *a,
                     RVal *r) {
    memset(r, 0, sizeof *r);
    if (!m) return;
    trace_call(self, m);
    trace_urls(m, a);
    if (m->impl && m->impl->fn) {
        switch (m->impl->ret) {
        case PBXRET_VOID:  ((PbxHVoid)m->impl->fn)(env, self, a); break;
        case PBXRET_OBJ:   r->l = ((PbxHObj)m->impl->fn)(env, self, a); break;
        case PBXRET_BOOL:  r->z = ((PbxHZ)m->impl->fn)(env, self, a); break;
        case PBXRET_BYTE:  r->b = ((PbxHB)m->impl->fn)(env, self, a); break;
        case PBXRET_CHAR:  r->c = ((PbxHC)m->impl->fn)(env, self, a); break;
        case PBXRET_SHORT: r->s = ((PbxHS)m->impl->fn)(env, self, a); break;
        case PBXRET_INT:   r->i = ((PbxHI)m->impl->fn)(env, self, a); break;
        case PBXRET_LONG:  r->j = ((PbxHJ)m->impl->fn)(env, self, a); break;
        case PBXRET_FLOAT: r->f = ((PbxHF)m->impl->fn)(env, self, a); break;
        case PBXRET_DOUBLE:r->d = ((PbxHD)m->impl->fn)(env, self, a); break;
        }
        return;
    }
    if (!m->logged) {
        m->logged = 1;
        pbx_jni_note_unimpl();
        jlog("call -> unimplemented %s.%s %s", m->cls, m->name, m->sig);
        return;
    }
    if (getenv("PBX_TRACE_JNI"))
        jlog("call (unimpl repeat) %s.%s %s", m->cls, m->name, m->sig);
}

/* PBX_TRACE_JNI: log every Java method call (implemented or not). */
static void trace_call(jobject self, PbxMethodId *m) {
    if (!m || !getenv("PBX_TRACE_JNI")) return;
    jlog("call %s.%s %s  self=%s", m->cls, m->name, m->sig,
         self && pbx_obj_as(self) ? pbx_obj_as(self)->cls : "(null)");
}

/* PBX_TRACE_URLS: log any call whose string argument looks like a URL.
 *
 * The Java/WebView layer is the platform seam for every in-app browser page
 * (server lists, purchases, settings). This runtime has no Java, so the URL the
 * app hands over would otherwise vanish silently. Tracing it here shows exactly
 * which method carries it, which is what the shim needs to intercept. */
static int looks_like_url(const char *s) {
    return s && (*s) && (strstr(s, "://") || strstr(s, "roblox.com"));
}

static void trace_urls(PbxMethodId *m, const jvalue *a) {
    if (!m || !a || !getenv("PBX_TRACE_URLS")) return;
    for (int i = 0; i < m->n_args && i < 16; i++) {
        if (m->arg_types[i] != 'L') continue;
        PbxObject *o = pbx_obj_as(a[i].l);
        if (!o || o->kind != PBXOBJ_STRING || !o->utf8) continue;
        if (looks_like_url(o->utf8))
            jlog("URL %s.%s arg%d = %s", m->cls, m->name, i, o->utf8);
    }
}

/* ------------------------------------------------------------------ */
/* core JNIEnv functions                                               */
/* ------------------------------------------------------------------ */
static jint pbx_GetVersion(JNIEnv *e) { (void)e; return JNI_VERSION_1_6; }

static jclass pbx_FindClass(JNIEnv *e, const char *name) {
    (void)e;
    static long dbg;
    if (getenv("PBX_DEBUG_JNI") && __atomic_add_fetch(&dbg, 1, __ATOMIC_RELAXED) <= 30) {
        void *ra = __builtin_return_address(0);
        Dl_info di;
        unsigned long off = 0;
        if (dladdr(ra, &di) && di.dli_fbase) off = (unsigned long)ra - (unsigned long)di.dli_fbase;
        fprintf(stderr, "[jni] FindClass#%ld %s ret=+0x%lx\n", dbg, name ? name : "(null)", off);
    }
    PbxObject *o = pbx_obj_class_find(name);
    return (jclass)o;
}

static jclass pbx_GetSuperclass(JNIEnv *e, jclass cls) {
    (void)e;
    PbxObject *c = pbx_obj_as(cls);
    if (!c || strcmp(c->cls, "java/lang/Object") == 0) return NULL;
    return (jclass)pbx_obj_class_find("java/lang/Object");
}

static jboolean pbx_IsAssignableFrom(JNIEnv *e, jclass a, jclass b) {
    (void)e; (void)a; (void)b; return JNI_TRUE; /* optimistic */
}

static jboolean pbx_IsInstanceOf(JNIEnv *e, jobject o, jclass c) {
    (void)e; (void)c; return o ? JNI_TRUE : JNI_FALSE;
}

static jboolean pbx_IsSameObject(JNIEnv *e, jobject a, jobject b) {
    (void)e; return a == b ? JNI_TRUE : JNI_FALSE;
}

static jobject pbx_NewGlobalRef(JNIEnv *e, jobject o) {
    (void)e;
    PbxObject *p = pbx_obj_as(o);
    if (p) p->grefs++;
    return o;
}

static void pbx_DeleteGlobalRef(JNIEnv *e, jobject o) {
    (void)e;
    PbxObject *p = pbx_obj_as(o);
    if (p && p->grefs > 0) p->grefs--;
}

static void pbx_DeleteLocalRef(JNIEnv *e, jobject o) { (void)e; (void)o; }
static jobject pbx_NewLocalRef(JNIEnv *e, jobject o) { (void)e; return o; }
static jint pbx_EnsureLocalCapacity(JNIEnv *e, jint n) { (void)e; (void)n; return 0; }
static jint pbx_PushLocalFrame(JNIEnv *e, jint n) { (void)e; (void)n; return 0; }
static jobject pbx_PopLocalFrame(JNIEnv *e, jobject r) { (void)e; return r; }

static jobject pbx_AllocObject(JNIEnv *e, jclass cls) {
    (void)e;
    PbxObject *c = pbx_obj_as(cls);
    return (jobject)pbx_obj_new(c ? c->cls : "java/lang/Object");
}

/* Some engine -> Java model objects (NativeTextBoxInfo) are built with a
 * positional constructor and read back by Java, so the constructor values have
 * to land in the object's field store like setter calls would. Table-driven:
 * the layout is the class's field declaration order, which is also the ctor
 * parameter order for these generated model classes. */
typedef struct {
    const char *cls, *sig;
    const char *names[24];
} CtorLayout;

/* Constructor order, read off the class's <init> bytecode (the dex field list
 * is alphabetical, so it cannot be used for this). */
#define TBINFO_FIELDS \
    "x", "y", "width", "height", "fontSize", "multiline", \
    "xAlignment", "yAlignment", "textColor", "font", "textInputType", \
    "returnKeyType", "manualFocusRelease", "textWrapped", "editable"

static const CtorLayout g_ctor_layouts[] = {
    { "com/roblox/engine/jni/model/NativeTextBoxInfo",
      "(FFFFFZIIIIIIZZZ)V", { TBINFO_FIELDS } },
    { "com/roblox/engine/jni/model/NativeTextBoxInfo",
      "(FFFFFZIIIIIIZZZFFFF)V",
      { TBINFO_FIELDS, "paddingBottom", "paddingLeft", "paddingRight", "paddingTop" } },
};

static void capture_ctor(jobject obj, PbxMethodId *m, const jvalue *a) {
    PbxObject *o = pbx_obj_as(obj);
    if (!o || !m || !m->cls || !m->sig) return;
    if (!m->name || strcmp(m->name, "<init>") != 0) return;
    for (size_t k = 0; k < sizeof g_ctor_layouts / sizeof g_ctor_layouts[0]; k++) {
        const CtorLayout *L = &g_ctor_layouts[k];
        if (strcmp(L->cls, m->cls) || strcmp(L->sig, m->sig)) continue;
        for (int i = 0; i < m->n_args && i < 24; i++) {
            const char *name = L->names[i];
            if (!name) break;
            char sig[2] = { m->arg_types[i], 0 };
            if (!sig[0] || sig[0] == 'L' || sig[0] == '[') break;
            PbxFieldVal *v = pbx_obj_field(o, pbx_field_get(m->cls, name, sig, 0), 1);
            if (!v) continue;
            switch (sig[0]) {
            case 'Z': v->v.z = a[i].z; break;
            case 'B': v->v.b = a[i].b; break;
            case 'C': v->v.c = a[i].c; break;
            case 'S': v->v.s = a[i].s; break;
            case 'I': v->v.i = a[i].i; break;
            case 'J': v->v.j = a[i].j; break;
            case 'F': v->v.f = a[i].f; break;
            case 'D': v->v.d = a[i].d; break;
            }
        }
        if (getenv("PBX_TRACE_FIELDS"))
            fprintf(stderr, "[jni] ctor %s %s -> %d fields\n", m->cls, m->sig, m->n_args);
        return;
    }
}

static jobject pbx_NewObject(JNIEnv *e, jclass cls, jmethodID mid, ...) {
    jobject obj = pbx_AllocObject(e, cls);
    PbxMethodId *m = (PbxMethodId *)mid;
    jvalue a[MAXARGS] = {{0}};
    if (m) {
        va_list ap;
        va_start(ap, mid);
        fill_args(m, ap, a);
        va_end(ap);
        RVal r;
        capture_ctor(obj, m, a);
        dispatch(e, obj, m, a, &r);
    }
    return obj;
}

static jobject pbx_NewObjectV(JNIEnv *e, jclass cls, jmethodID mid, va_list vl) {
    jobject obj = pbx_AllocObject(e, cls);
    PbxMethodId *m = (PbxMethodId *)mid;
    jvalue a[MAXARGS] = {{0}};
    if (m) {
        fill_args(m, vl, a);
        RVal r;
        capture_ctor(obj, m, a);
        dispatch(e, obj, m, a, &r);
    }
    return obj;
}

static jobject pbx_NewObjectA(JNIEnv *e, jclass cls, jmethodID mid, const jvalue *a) {
    jobject obj = pbx_AllocObject(e, cls);
    PbxMethodId *m = (PbxMethodId *)mid;
    if (m) {
        RVal r;
        capture_ctor(obj, m, a);
        dispatch(e, obj, m, a, &r);
    }
    return obj;
}

static jclass pbx_GetObjectClass(JNIEnv *e, jobject o) {
    (void)e;
    PbxObject *p = pbx_obj_as(o);
    if (!p) return (jclass)pbx_obj_class_find("java/lang/Object");
    if (p->kind == PBXOBJ_CLASS) return (jclass)pbx_obj_class_find("java/lang/Class");
    return (jclass)pbx_obj_class_find(p->cls ? p->cls : "java/lang/Object");
}

static jmethodID pbx_GetMethodID(JNIEnv *e, jclass cls, const char *name,
                                 const char *sig) {
    (void)e;
    PbxObject *c = pbx_obj_as(cls);
    if (getenv("PBX_TRACE_JNI"))
        jlog("GetMethodID %s.%s %s", c ? c->cls : "?", name ? name : "?", sig ? sig : "?");
    return (jmethodID)pbx_method_get(c ? c->cls : "?", name, sig);
}

static jfieldID pbx_GetFieldID(JNIEnv *e, jclass cls, const char *name,
                               const char *sig) {
    (void)e;
    PbxObject *c = pbx_obj_as(cls);
    if (getenv("PBX_TRACE_JNI"))
        jlog("GetFieldID %s.%s %s", c ? c->cls : "?", name ? name : "?", sig ? sig : "?");
    return (jfieldID)pbx_field_get(c ? c->cls : "?", name, sig, 0);
}

static jfieldID pbx_GetStaticFieldID(JNIEnv *e, jclass cls, const char *name,
                                     const char *sig) {
    (void)e;
    PbxObject *c = pbx_obj_as(cls);
    return (jfieldID)pbx_field_get(c ? c->cls : "?", name, sig, 1);
}

/* ---- field getters/setters: instance fields live on the object (the engine
 * fills Java param objects such as NativeTextBoxInfo with setters and the Java
 * side reads them back); the tables below still serve the objects the loader
 * itself hands to the engine. ---- */
static void log_field_read(const PbxFieldId *f) {
    if (f && !f->logged) {
        PbxFieldId *m = (PbxFieldId *)f;
        m->logged = 1;
        jlog("GetField %s.%s (default 0/NULL)", f->cls, f->name);
    }
}

PbxFieldVal *pbx_obj_field(PbxObject *o, PbxFieldId *id, int create) {
    if (!o || !id) return NULL;
    for (PbxFieldVal *v = o->fields; v; v = v->next)
        if (v->id == id) return v;
    if (!create) return NULL;
    PbxFieldVal *v = calloc(1, sizeof *v);
    if (!v) return NULL;
    v->id = id;
    v->next = o->fields;
    o->fields = v;
    if (getenv("PBX_TRACE_FIELDS"))
        fprintf(stderr, "[jni] field %s.%s created\n", id->cls, id->name);
    return v;
}

static const char *field_base(const char *n) {
    /* Kotlin generates `getX()`/`isX()`; the engine's field names are the
     * property names. Compare on the bare name. */
    return n ? n : "";
}

static PbxFieldVal *field_by_name(PbxObject *o, const char *name) {
    if (!o || !name) return NULL;
    const char *want = field_base(name);
    for (PbxFieldVal *v = o->fields; v; v = v->next)
        if (v->id && v->id->name && strcmp(v->id->name, want) == 0)
            return v;
    return NULL;
}

int pbx_obj_field_int(jobject o, const char *name, jint *out) {
    PbxFieldVal *v = field_by_name(pbx_obj_as(o), name);
    if (!v) return 0;
    if (out) *out = v->v.i;
    return 1;
}

int pbx_obj_field_float(jobject o, const char *name, jfloat *out) {
    PbxFieldVal *v = field_by_name(pbx_obj_as(o), name);
    if (!v) return 0;
    if (out) *out = v->v.f;
    return 1;
}

int pbx_obj_field_bool(jobject o, const char *name, jboolean *out) {
    PbxFieldVal *v = field_by_name(pbx_obj_as(o), name);
    if (!v) return 0;
    if (out) *out = v->v.z;
    return 1;
}

int pbx_obj_field_long(jobject o, const char *name, jlong *out) {
    PbxFieldVal *v = field_by_name(pbx_obj_as(o), name);
    if (!v) return 0;
    if (out) *out = v->v.j;
    return 1;
}

jstring pbx_obj_field_string(jobject o, const char *name) {
    PbxFieldVal *v = field_by_name(pbx_obj_as(o), name);
    return (v && v->id->sig && v->id->sig[0] == 'L') ? (jstring)v->v.l : NULL;
}

static void trace_field_set(PbxFieldId *f, const char *what) {
    if (!f || f->logged) return;
    f->logged = 1;
    if (getenv("PBX_TRACE_FIELDS"))
        fprintf(stderr, "[jni] Set%sField %s.%s %s\n", what, f->cls, f->name, f->sig);
}

#define PBX_SETTER(T, Name, Member) \
static void pbx_Set##Name##Field(JNIEnv *e, jobject o, jfieldID f, T v) { \
    (void)e; \
    PbxFieldId *fid = (PbxFieldId *)f; \
    PbxFieldVal *fv = pbx_obj_field(pbx_obj_as(o), fid, 1); \
    if (fv) fv->v.Member = v; \
    trace_field_set(fid, #Name); \
}
PBX_SETTER(jboolean, Boolean, z)
PBX_SETTER(jbyte, Byte, b)
PBX_SETTER(jchar, Char, c)
PBX_SETTER(jshort, Short, s)
PBX_SETTER(jint, Int, i)
PBX_SETTER(jlong, Long, j)
PBX_SETTER(jfloat, Float, f)
PBX_SETTER(jdouble, Double, d)
#undef PBX_SETTER

static void pbx_SetObjectField(JNIEnv *e, jobject o, jfieldID f, jobject v) {
    (void)e;
    PbxFieldId *fid = (PbxFieldId *)f;
    PbxFieldVal *fv = pbx_obj_field(pbx_obj_as(o), fid, 1);
    if (fv) fv->v.l = v;
    trace_field_set(fid, "Object");
}

/* Stored first: the engine fills Java param objects (NativeTextBoxInfo) with
 * setters before passing them to Java, and the Java side reads them back. */
static PbxFieldVal *stored(jobject o, jfieldID f) {
    return pbx_obj_field(pbx_obj_as(o), (PbxFieldId *)f, 0);
}

#define PBX_GETZERO(T, Name, Member) \
static T pbx_Get##Name##Field(JNIEnv *e, jobject o, jfieldID f) { \
    (void)e; PbxFieldVal *fv = stored(o, f); if (fv) return fv->v.Member; \
    log_field_read((PbxFieldId *)f); return (T)0; }
PBX_GETZERO(jbyte, Byte, b)
PBX_GETZERO(jchar, Char, c)
PBX_GETZERO(jshort, Short, s)
PBX_GETZERO(jdouble, Double, d)
#undef PBX_GETZERO

static jlong pbx_GetLongField(JNIEnv *e, jobject o, jfieldID f) {
    (void)e;
    jlong v;
    PbxFieldVal *fv = stored(o, f);
    if (fv) return fv->v.j;
    if (pbx_join_field_long((PbxFieldId *)f, &v)) return v;
    log_field_read((PbxFieldId *)f);
    return 0;
}

static jboolean pbx_GetBooleanField(JNIEnv *e, jobject o, jfieldID f) {
    (void)e;
    jboolean v;
    PbxFieldVal *fv = stored(o, f);
    if (fv) return fv->v.z;
    if (pbx_join_field_bool((PbxFieldId *)f, &v)) return v;
    if (pbx_known_field_bool((PbxFieldId *)f, &v)) return v;
    log_field_read((PbxFieldId *)f);
    return 0;
}

static jint pbx_GetIntField(JNIEnv *e, jobject o, jfieldID f) {
    (void)e;
    jint v;
    PbxFieldVal *fv = stored(o, f);
    if (fv) return fv->v.i;
    if (pbx_join_field_int((PbxFieldId *)f, &v)) return v;
    if (pbx_known_field_int((PbxFieldId *)f, &v)) return v;
    log_field_read((PbxFieldId *)f);
    return 0;
}

static jfloat pbx_GetFloatField(JNIEnv *e, jobject o, jfieldID f) {
    (void)e;
    jfloat v;
    PbxFieldVal *fv = stored(o, f);
    if (fv) return fv->v.f;
    if (pbx_known_field_float((PbxFieldId *)f, &v)) return v;
    log_field_read((PbxFieldId *)f);
    return 0.0f;
}

static jobject pbx_GetObjectField(JNIEnv *e, jobject o, jfieldID f) {
    PbxFieldVal *fv = stored(o, f);
    if (fv) return fv->v.l;
    jobject v;
    if (pbx_join_field_obj(e, (PbxFieldId *)f, &v)) return v;
    v = pbx_known_field_obj(e, (PbxFieldId *)f);
    if (v) return v;
    log_field_read((PbxFieldId *)f);
    return NULL;
}

static jint pbx_GetStaticIntField(JNIEnv *e, jclass cls, jfieldID fid) {
    (void)e;
    PbxObject *c = pbx_obj_as(cls);
    PbxFieldId *f = (PbxFieldId *)fid;
    jint v;
    if (c && pbx_static_field_int(c->cls, f ? f->name : "?", &v)) return v;
    if (f && !f->logged) { f->logged = 1; jlog("GetStaticIntField %s.%s -> 0",
                                               f->cls, f->name); }
    return 0;
}

static jobject pbx_GetStaticObjectField(JNIEnv *e, jclass cls, jfieldID fid) {
    (void)e;
    PbxObject *c = pbx_obj_as(cls);
    PbxFieldId *f = (PbxFieldId *)fid;
    jobject out = NULL;
    if (c && pbx_static_field_obj(c->cls, f ? f->name : "?", &out, e)) return out;
    if (f && !f->logged) { f->logged = 1; jlog("GetStaticObjectField %s.%s -> NULL",
                                               f->cls, f->name); }
    return NULL;
}

#define PBX_GETSTATIC_ZERO(T, Name) \
static T pbx_GetStatic##Name##Field(JNIEnv *e, jclass cls, jfieldID f) { \
    (void)e; (void)cls; (void)f; return (T)0; }
PBX_GETSTATIC_ZERO(jboolean, Boolean)
PBX_GETSTATIC_ZERO(jbyte, Byte)
PBX_GETSTATIC_ZERO(jchar, Char)
PBX_GETSTATIC_ZERO(jshort, Short)
PBX_GETSTATIC_ZERO(jlong, Long)
PBX_GETSTATIC_ZERO(jfloat, Float)
PBX_GETSTATIC_ZERO(jdouble, Double)
#undef PBX_GETSTATIC_ZERO

#define PBX_SETSTATIC_NOOP(T, Name) \
static void pbx_SetStatic##Name##Field(JNIEnv *e, jclass cls, jfieldID f, T v) { \
    (void)e; (void)cls; (void)f; (void)v; }
PBX_SETSTATIC_NOOP(jboolean, Boolean)
PBX_SETSTATIC_NOOP(jbyte, Byte)
PBX_SETSTATIC_NOOP(jchar, Char)
PBX_SETSTATIC_NOOP(jshort, Short)
PBX_SETSTATIC_NOOP(jint, Int)
PBX_SETSTATIC_NOOP(jlong, Long)
PBX_SETSTATIC_NOOP(jfloat, Float)
PBX_SETSTATIC_NOOP(jdouble, Double)
PBX_SETSTATIC_NOOP(jobject, Object)
#undef PBX_SETSTATIC_NOOP

/* ---- Call* family ---- */
#define PBX_CALLS(T, Name, member) \
static T JNICALL pbx_Call##Name##Method(JNIEnv *e, jobject self, jmethodID mid, ...) { \
    PbxMethodId *m = (PbxMethodId *)mid; jvalue a[MAXARGS] = {{0}}; RVal r; \
    va_list ap; va_start(ap, mid); if (m) fill_args(m, ap, a); va_end(ap); \
    dispatch(e, self, m, a, &r); return r.member; } \
static T JNICALL pbx_Call##Name##MethodV(JNIEnv *e, jobject self, jmethodID mid, va_list vl) { \
    PbxMethodId *m = (PbxMethodId *)mid; jvalue a[MAXARGS] = {{0}}; RVal r; \
    if (m) fill_args(m, vl, a); dispatch(e, self, m, a, &r); return r.member; } \
static T JNICALL pbx_Call##Name##MethodA(JNIEnv *e, jobject self, jmethodID mid, \
                                         const jvalue *a) { \
    PbxMethodId *m = (PbxMethodId *)mid; RVal r; \
    dispatch(e, self, m, a, &r); return r.member; } \
static T JNICALL pbx_CallStatic##Name##Method(JNIEnv *e, jclass cls, jmethodID mid, ...) { \
    PbxMethodId *m = (PbxMethodId *)mid; jvalue a[MAXARGS] = {{0}}; RVal r; \
    va_list ap; va_start(ap, mid); if (m) fill_args(m, ap, a); va_end(ap); \
    dispatch(e, cls, m, a, &r); return r.member; } \
static T JNICALL pbx_CallStatic##Name##MethodV(JNIEnv *e, jclass cls, jmethodID mid, \
                                               va_list vl) { \
    PbxMethodId *m = (PbxMethodId *)mid; jvalue a[MAXARGS] = {{0}}; RVal r; \
    if (m) fill_args(m, vl, a); dispatch(e, cls, m, a, &r); return r.member; } \
static T JNICALL pbx_CallStatic##Name##MethodA(JNIEnv *e, jclass cls, jmethodID mid, \
                                               const jvalue *a) { \
    PbxMethodId *m = (PbxMethodId *)mid; RVal r; \
    dispatch(e, cls, m, a, &r); return r.member; }

#define PBX_CALLSV(Name) \
static void JNICALL pbx_Call##Name##Method(JNIEnv *e, jobject self, jmethodID mid, ...) { \
    PbxMethodId *m = (PbxMethodId *)mid; jvalue a[MAXARGS] = {{0}}; RVal r; \
    va_list ap; va_start(ap, mid); if (m) fill_args(m, ap, a); va_end(ap); \
    dispatch(e, self, m, a, &r); } \
static void JNICALL pbx_Call##Name##MethodV(JNIEnv *e, jobject self, jmethodID mid, \
                                            va_list vl) { \
    PbxMethodId *m = (PbxMethodId *)mid; jvalue a[MAXARGS] = {{0}}; RVal r; \
    if (m) fill_args(m, vl, a); dispatch(e, self, m, a, &r); } \
static void JNICALL pbx_Call##Name##MethodA(JNIEnv *e, jobject self, jmethodID mid, \
                                            const jvalue *a) { \
    PbxMethodId *m = (PbxMethodId *)mid; RVal r; dispatch(e, self, m, a, &r); } \
static void JNICALL pbx_CallStatic##Name##Method(JNIEnv *e, jclass cls, jmethodID mid, ...) { \
    PbxMethodId *m = (PbxMethodId *)mid; jvalue a[MAXARGS] = {{0}}; RVal r; \
    va_list ap; va_start(ap, mid); if (m) fill_args(m, ap, a); va_end(ap); \
    dispatch(e, cls, m, a, &r); } \
static void JNICALL pbx_CallStatic##Name##MethodV(JNIEnv *e, jclass cls, jmethodID mid, \
                                                  va_list vl) { \
    PbxMethodId *m = (PbxMethodId *)mid; jvalue a[MAXARGS] = {{0}}; RVal r; \
    if (m) fill_args(m, vl, a); dispatch(e, cls, m, a, &r); } \
static void JNICALL pbx_CallStatic##Name##MethodA(JNIEnv *e, jclass cls, jmethodID mid, \
                                                  const jvalue *a) { \
    PbxMethodId *m = (PbxMethodId *)mid; RVal r; dispatch(e, cls, m, a, &r); }

PBX_CALLS(jobject, Object, l)
PBX_CALLS(jboolean, Boolean, z)
PBX_CALLS(jbyte, Byte, b)
PBX_CALLS(jchar, Char, c)
PBX_CALLS(jshort, Short, s)
PBX_CALLS(jint, Int, i)
PBX_CALLS(jlong, Long, j)
PBX_CALLS(jfloat, Float, f)
PBX_CALLS(jdouble, Double, d)
PBX_CALLSV(Void)
#undef PBX_CALLS
#undef PBX_CALLSV

/* ---- strings ---- */
static jstring pbx_NewString(JNIEnv *e, const jchar *chars, jsize len) {
    (void)e;
    /* UTF-16 -> UTF-8 (BMP; surrogate pairs handled crudely) */
    size_t cap = (size_t)len * 3 + 1;
    char *buf = malloc(cap);
    size_t o = 0;
    for (jsize i = 0; i < len; i++) {
        unsigned cp = chars[i];
        if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < len &&
            chars[i + 1] >= 0xDC00 && chars[i + 1] <= 0xDFFF) {
            cp = 0x10000 + ((cp - 0xD800) << 10) + (chars[i + 1] - 0xDC00);
            i++;
        }
        if (cp < 0x80) buf[o++] = (char)cp;
        else if (cp < 0x800) {
            buf[o++] = (char)(0xC0 | (cp >> 6));
            buf[o++] = (char)(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            buf[o++] = (char)(0xE0 | (cp >> 12));
            buf[o++] = (char)(0x80 | ((cp >> 6) & 0x3F));
            buf[o++] = (char)(0x80 | (cp & 0x3F));
        } else {
            buf[o++] = (char)(0xF0 | (cp >> 18));
            buf[o++] = (char)(0x80 | ((cp >> 12) & 0x3F));
            buf[o++] = (char)(0x80 | ((cp >> 6) & 0x3F));
            buf[o++] = (char)(0x80 | (cp & 0x3F));
        }
    }
    buf[o] = 0;
    PbxObject *s = pbx_obj_new_string(buf);
    free(buf);
    return (jstring)s;
}

static jstring pbx_NewStringUTF(JNIEnv *e, const char *s) {
    (void)e;
    return (jstring)pbx_obj_new_string(s);
}

static const char *pbx_GetStringUTFChars(JNIEnv *e, jstring s, jboolean *isCopy) {
    (void)e;
    if (isCopy) *isCopy = JNI_FALSE;
    PbxObject *p = pbx_obj_as(s);
    if (!p || p->kind != PBXOBJ_STRING) return "";
    return p->utf8 ? p->utf8 : "";
}

static void pbx_ReleaseStringUTFChars(JNIEnv *e, jstring s, const char *c) {
    (void)e; (void)s; (void)c;
}

static jsize pbx_GetStringUTFLength(JNIEnv *e, jstring s) {
    (void)e;
    PbxObject *p = pbx_obj_as(s);
    return p && p->kind == PBXOBJ_STRING ? (jsize)p->utf8_len : 0;
}

static jsize pbx_GetStringLength(JNIEnv *e, jstring s) {
    (void)e;
    PbxObject *p = pbx_obj_as(s);
    return p && p->kind == PBXOBJ_STRING ? (jsize)p->utf8_len : 0; /* approx */
}

static const jchar *pbx_GetStringChars(JNIEnv *e, jstring s, jboolean *isCopy) {
    (void)e;
    if (isCopy) *isCopy = JNI_TRUE;
    PbxObject *p = pbx_obj_as(s);
    const char *u8 = (p && p->kind == PBXOBJ_STRING && p->utf8) ? p->utf8 : "";
    size_t n = strlen(u8);
    jchar *out = malloc((n + 1) * sizeof(jchar));
    size_t o = 0;
    for (size_t i = 0; i < n;) {
        unsigned char c = (unsigned char)u8[i];
        unsigned cp;
        if (c < 0x80) { cp = c; i += 1; }
        else if ((c >> 5) == 6) {
            cp = ((c & 0x1F) << 6) | ((unsigned char)u8[i + 1] & 0x3F); i += 2;
        } else if ((c >> 4) == 14) {
            cp = ((c & 0xF) << 12) | (((unsigned char)u8[i + 1] & 0x3F) << 6) |
                 ((unsigned char)u8[i + 2] & 0x3F);
            i += 3;
        } else { cp = '?'; i += 1; }
        if (cp >= 0x10000) {
            cp -= 0x10000;
            out[o++] = (jchar)(0xD800 | (cp >> 10));
            out[o++] = (jchar)(0xDC00 | (cp & 0x3FF));
        } else {
            out[o++] = (jchar)cp;
        }
    }
    out[o] = 0;
    return out;
}

static void pbx_ReleaseStringChars(JNIEnv *e, jstring s, const jchar *c) {
    (void)e; (void)s;
    free((void *)c);
}

static void pbx_GetStringRegion(JNIEnv *e, jstring s, jsize start, jsize len, jchar *buf) {
    (void)e;
    PbxObject *p = pbx_obj_as(s);
    const char *u8 = (p && p->kind == PBXOBJ_STRING && p->utf8) ? p->utf8 : "";
    /* decode to UTF-16 then copy the region */
    const jchar *chars = pbx_GetStringChars(e, s, NULL);
    size_t total = 0;
    for (const unsigned char *c = (const unsigned char *)u8; *c;) {
        if (*c < 0x80) { c += 1; total += 1; }
        else if ((*c >> 5) == 6) { c += 2; total += 1; }
        else if ((*c >> 4) == 14) { c += 3; total += 1; }
        else { c += 1; total += 1; }
    }
    for (jsize i = 0; i < len; i++) {
        jsize idx = start + i;
        buf[i] = ((size_t)idx < total) ? chars[idx] : 0;
    }
    free((void *)chars);
}

static void pbx_GetStringUTFRegion(JNIEnv *e, jstring s, jsize start, jsize len, char *buf) {
    (void)e;
    PbxObject *p = pbx_obj_as(s);
    const char *u8 = (p && p->kind == PBXOBJ_STRING && p->utf8) ? p->utf8 : "";
    size_t n = strlen(u8);
    if ((size_t)start > n) { buf[0] = 0; return; }
    size_t avail = n - (size_t)start;
    if ((size_t)len > avail) len = (jsize)avail;
    memcpy(buf, u8 + start, (size_t)len);
    buf[len] = 0;
}

/* ---- arrays ---- */
static jsize pbx_GetArrayLength(JNIEnv *e, jarray arr) {
    (void)e;
    PbxObject *p = pbx_obj_as(arr);
    return p && p->kind == PBXOBJ_ARRAY ? p->alen : 0;
}

#define PBX_NEWARR(Name, kindcode) \
static jarray pbx_New##Name##Array(JNIEnv *e, jsize n) { \
    (void)e; return (jarray)pbx_obj_new_array(kindcode, n); }
PBX_NEWARR(Boolean, 'Z')
PBX_NEWARR(Byte, 'B')
PBX_NEWARR(Char, 'C')
PBX_NEWARR(Short, 'S')
PBX_NEWARR(Int, 'I')
PBX_NEWARR(Long, 'J')
PBX_NEWARR(Float, 'F')
PBX_NEWARR(Double, 'D')
#undef PBX_NEWARR

static jarray pbx_NewObjectArray(JNIEnv *e, jsize n, jclass cls, jobject init) {
    (void)e; (void)cls;
    PbxObject *o = pbx_obj_new_array('L', n);
    jobject *data = o->data;
    for (jsize i = 0; i < n; i++) data[i] = init;
    return (jarray)o;
}

static jobject pbx_GetObjectArrayElement(JNIEnv *e, jarray arr, jsize i) {
    (void)e;
    PbxObject *p = pbx_obj_as(arr);
    if (!p || p->kind != PBXOBJ_ARRAY || i < 0 || i >= p->alen) return NULL;
    return ((jobject *)p->data)[i];
}

static void pbx_SetObjectArrayElement(JNIEnv *e, jarray arr, jsize i, jobject v) {
    (void)e;
    PbxObject *p = pbx_obj_as(arr);
    if (!p || p->kind != PBXOBJ_ARRAY || i < 0 || i >= p->alen) return;
    ((jobject *)p->data)[i] = v;
}

#define PBX_ARRACC(T, Name) \
static T *pbx_Get##Name##ArrayElements(JNIEnv *e, jarray arr, jboolean *isCopy) { \
    (void)e; if (isCopy) *isCopy = JNI_FALSE; \
    PbxObject *p = pbx_obj_as(arr); \
    return (p && p->kind == PBXOBJ_ARRAY) ? (T *)p->data : NULL; } \
static void pbx_Release##Name##ArrayElements(JNIEnv *e, jarray arr, T *elems, jint mode) { \
    (void)e; (void)arr; (void)elems; (void)mode; }
PBX_ARRACC(jboolean, Boolean)
PBX_ARRACC(jbyte, Byte)
PBX_ARRACC(jchar, Char)
PBX_ARRACC(jshort, Short)
PBX_ARRACC(jint, Int)
PBX_ARRACC(jlong, Long)
PBX_ARRACC(jfloat, Float)
PBX_ARRACC(jdouble, Double)
#undef PBX_ARRACC

#define PBX_ARRREGION(T, Name) \
static void pbx_Get##Name##ArrayRegion(JNIEnv *e, jarray arr, jsize start, jsize len, \
                                       T *buf) { \
    (void)e; PbxObject *p = pbx_obj_as(arr); \
    if (!p || p->kind != PBXOBJ_ARRAY) return; \
    if (start < 0 || start + len > p->alen) return; \
    memcpy(buf, (char *)p->data + (size_t)start * sizeof(T), (size_t)len * sizeof(T)); } \
static void pbx_Set##Name##ArrayRegion(JNIEnv *e, jarray arr, jsize start, jsize len, \
                                       const T *buf) { \
    (void)e; PbxObject *p = pbx_obj_as(arr); \
    if (!p || p->kind != PBXOBJ_ARRAY) return; \
    if (start < 0 || start + len > p->alen) return; \
    memcpy((char *)p->data + (size_t)start * sizeof(T), buf, (size_t)len * sizeof(T)); }
PBX_ARRREGION(jboolean, Boolean)
PBX_ARRREGION(jbyte, Byte)
PBX_ARRREGION(jchar, Char)
PBX_ARRREGION(jshort, Short)
PBX_ARRREGION(jint, Int)
PBX_ARRREGION(jlong, Long)
PBX_ARRREGION(jfloat, Float)
PBX_ARRREGION(jdouble, Double)
#undef PBX_ARRREGION

/* ---- exceptions ---- */
static jthrowable pbx_ExceptionOccurred(JNIEnv *e) {
    (void)e;
    return g_pending_exception ? (jthrowable)g_pending_throw : NULL;
}

static void pbx_ExceptionClear(JNIEnv *e) {
    (void)e;
    g_pending_exception = 0;
    g_pending_throw = NULL;
}

static void pbx_ExceptionDescribe(JNIEnv *e) {
    (void)e;
    if (g_pending_exception) fprintf(stderr, "[jni] pending exception present\n");
}

static jboolean pbx_ExceptionCheck(JNIEnv *e) {
    (void)e;
    return g_pending_exception ? JNI_TRUE : JNI_FALSE;
}

static jint pbx_Throw(JNIEnv *e, jthrowable t) {
    (void)e;
    g_pending_exception = 1;
    g_pending_throw = (PbxObject *)t;
    PbxObject *p = pbx_obj_as(t);
    jlog("Throw: %s", p && p->cls ? p->cls : "?");
    return 0;
}

static jint pbx_ThrowNew(JNIEnv *e, jclass cls, const char *msg) {
    (void)e;
    PbxObject *c = pbx_obj_as(cls);
    g_pending_throw = pbx_obj_new(c ? c->cls : "java/lang/Exception");
    g_pending_exception = 1;
    jlog("ThrowNew: %s: %s", c ? c->cls : "?", msg ? msg : "");
    return 0;
}

static jint pbx_GetJavaVM(JNIEnv *e, JavaVM **vm) {
    (void)e;
    *vm = g_vm;
    return 0;
}

static jint pbx_RegisterNatives(JNIEnv *e, jclass cls, const JNINativeMethod *m,
                                jint n) {
    (void)e;
    PbxObject *c = pbx_obj_as(cls);
    for (jint i = 0; i < n; i++) {
        pbx_native_register(c ? c->cls : "?", m[i].name, m[i].signature, m[i].fnPtr);
    }
    return 0;
}

static jint pbx_UnregisterNatives(JNIEnv *e, jclass cls) { (void)e; (void)cls; return 0; }

static jint pbx_MonitorEnter(JNIEnv *e, jobject o) { (void)e; (void)o; return 0; }
static jint pbx_MonitorExit(JNIEnv *e, jobject o) { (void)e; (void)o; return 0; }

static jobjectRefType pbx_GetObjectRefType(JNIEnv *e, jobject o) {
    (void)e;
    return o ? JNILocalRefType : JNIInvalidRefType;
}

/* Weak globals: our object model has no reference kinds, so a weak ref is just
 * the object. NewWeakGlobalRef is JNIEnv slot 226 and was the first slot the
 * app-bridge path hit before the RSL panic. */
static jweak pbx_NewWeakGlobalRef(JNIEnv *e, jobject o) { (void)e; return o; }
static void pbx_DeleteWeakGlobalRef(JNIEnv *e, jweak w) { (void)e; (void)w; }

/* NIO direct buffers: unused by the engine so far, but must answer sanely
 * rather than returning the unimpl filler's 0. */
static jobject pbx_NewDirectByteBuffer(JNIEnv *e, void *addr, jlong cap) {
    (void)e; (void)addr; (void)cap; return NULL;
}
static void *pbx_GetDirectBufferAddress(JNIEnv *e, jobject b) {
    (void)e; (void)b; return NULL;
}
static jlong pbx_GetDirectBufferCapacity(JNIEnv *e, jobject b) {
    (void)e; (void)b; return -1;
}

/* reflection bridges: treat our PbxMethodId/PbxFieldId as the object */
static jmethodID pbx_FromReflectedMethod(JNIEnv *e, jobject method) {
    (void)e;
    return (jmethodID)method;
}

static jfieldID pbx_FromReflectedField(JNIEnv *e, jobject field) {
    (void)e;
    return (jfieldID)field;
}

static jobject pbx_ToReflectedMethod(JNIEnv *e, jclass cls, jmethodID mid,
                                     jboolean isStatic) {
    (void)e; (void)cls; (void)isStatic;
    return (jobject)mid;
}

/* ---- registered common implementations ---- */
static jobject impl_System_getProperty(JNIEnv *e, jobject self, const jvalue *a) {
    (void)self;
    char *key = pbx_jstring_dup(a[0].l);
    const char *val = NULL;
    if (!key) key = strdup("");
    if (strcmp(key, "os.name") == 0) val = "Linux";
    else if (strcmp(key, "os.arch") == 0) val = PBX_JAVA_OS_ARCH;
    else if (strcmp(key, "os.version") == 0) val = "7.1";
    else if (strcmp(key, "file.separator") == 0) val = "/";
    else if (strcmp(key, "path.separator") == 0) val = ":";
    else if (strcmp(key, "line.separator") == 0) val = "\n";
    else if (strcmp(key, "file.encoding") == 0) val = "UTF-8";
    else if (strcmp(key, "user.home") == 0) val = getenv("HOME") ? getenv("HOME") : "/";
    else if (strcmp(key, "user.dir") == 0) val = ".";
    else if (strcmp(key, "java.version") == 0) val = "1.8.0";
    else if (strcmp(key, "java.vendor") == 0) val = "PenguinBlox";
    else if (strcmp(key, "http.agent") == 0) val = "Mozilla/5.0";
    jobject out = NULL;
    if (val) {
        out = (jobject)pbx_obj_new_string(val);
    } else if (a[1].l) {
        out = a[1].l; /* caller-provided default */
    }
    free(key);
    return out;
}

static jobject impl_Class_getName(JNIEnv *e, jobject self, const jvalue *a) {
    (void)e; (void)a;
    PbxObject *cls = pbx_obj_as(self);
    if (!cls) return (jobject)pbx_obj_new_string("java.lang.Object");
    /* internal slashes -> dots */
    char buf[512];
    snprintf(buf, sizeof buf, "%s", cls->cls ? cls->cls : "?");
    for (char *p = buf; *p; p++) if (*p == '/') *p = '.';
    return (jobject)pbx_obj_new_string(buf);
}

/* NativeGLJavaInterface.onAppBridgeNotification / onDataModelNotificationCallback
 * (kind, payload)
 *
 * The app shell uses these two channels to ask the platform to do things -
 * including opening an in-app browser page. There is no platform, so the
 * request is otherwise silent; logging both halves is what makes it visible. */
static void dump_notification(const char *what, const jvalue *a) {
    static unsigned long *swap_ctr;
    static struct timespec t0;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    if (t0.tv_sec == 0) t0 = now;
    if (!swap_ctr) swap_ctr = (unsigned long *)dlsym(RTLD_DEFAULT, "pbx_egl_swap_count");
    double t = (double)(now.tv_sec - t0.tv_sec) +
               (double)(now.tv_nsec - t0.tv_nsec) / 1e9;
    char *kind = pbx_jstring_dup((jstring)a[0].l);
    char *body = pbx_jstring_dup((jstring)a[1].l);
    fprintf(stderr, "[app] %s t=%.2f swaps=%lu kind=%s payload=%.600s\n", what,
            t, swap_ctr ? *swap_ctr : 0, kind ? kind : "", body ? body : "");
    free((void *)kind);
    free((void *)body);
}

static void impl_onAppBridgeNotification(JNIEnv *e, jobject self, const jvalue *a) {
    (void)e;
    (void)self;
    dump_notification("onAppBridgeNotification", a);
}

static void impl_onDataModelNotification(JNIEnv *e, jobject self, const jvalue *a) {
    (void)e;
    (void)self;
    dump_notification("onDataModelNotificationCallback", a);
    pbx_webview_late_init();
    /* The login retry stores the fresh session in the engine's CookieJar (the
     * challenge page itself never sees it). Persist it at DID_LOG_IN so the
     * next boot is signed in; HOME_PAGE_INTERACTIVE repeats it in case the jar
     * is filled slightly later. */
    char *kind = pbx_jstring_dup((jstring)a[0].l);
    if (kind && strcmp(kind, "HOME_PAGE_INTERACTIVE") == 0)
        pbx_linking_home_ready();
    if (kind && (strcmp(kind, "DID_LOG_IN") == 0 ||
                 strcmp(kind, "HOME_PAGE_INTERACTIVE") == 0))
        pbx_browser_request_persist();
    free(kind);
}

/* NativeGLJavaInterface.gameDidLeave()
 *
 * The engine calls this (via EngineExitJavaCallback2 on the real client) right
 * after a game session ends - the signal the Java shell uses to tear the game
 * down and bring the app UI back. Without a handler the app-shell context the
 * input natives guard against is left null after a join, and every tap is
 * silently dropped. The Java-side follow-up is the activity's surfaceChanged
 * re-handoff; we replay just that engine-facing half. */
static void impl_gameDidLeave(JNIEnv *e, jobject self, const jvalue *a) {
    (void)e; (void)self; (void)a;
    fprintf(stderr, "[app] gameDidLeave -> queueing app restore\n");
    pbx_bootstrap_game_did_leave();
}

/* NativeGLJavaInterface.openNativeOverlay(url, params)
 *
 * The Java shell opens its in-app browser here. With no JVM we surface the URL:
 * always logged, and handed to the host browser under the same PBX_WEBVIEW
 * policy the message-bus path uses (jni/webview.c). */
static void impl_openNativeOverlay(JNIEnv *e, jobject self, const jvalue *a) {
    (void)e;
    (void)self;
    char *url = pbx_jstring_dup((jstring)a[0].l);
    char *params = pbx_jstring_dup((jstring)a[1].l);
    jlog("openNativeOverlay url=%s params=%.160s", url ? url : "",
         params ? params : "");
    if (pbx_webview_external()) pbx_webview_open(url);
    free(url);
    free(params);
}

static void register_common_impls(void) {
    static const PbxJniImpl impls[] = {
        {"java/lang/System", "getProperty",
         "(Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;",
         PBXRET_OBJ, (void *)impl_System_getProperty},
        {"java/lang/System", "getProperty", "(Ljava/lang/String;)Ljava/lang/String;",
         PBXRET_OBJ, (void *)impl_System_getProperty},
        {"java/lang/Class", "getName", "()Ljava/lang/String;", PBXRET_OBJ,
         (void *)impl_Class_getName},
        {"com/roblox/engine/jni/NativeGLJavaInterface", "openNativeOverlay",
         "(Ljava/lang/String;Ljava/lang/String;)V", PBXRET_VOID,
         (void *)impl_openNativeOverlay},
        {"com/roblox/engine/jni/NativeGLJavaInterface", "onAppBridgeNotification",
         "(Ljava/lang/String;Ljava/lang/String;)V", PBXRET_VOID,
         (void *)impl_onAppBridgeNotification},
        {"com/roblox/engine/jni/NativeGLJavaInterface", "onDataModelNotificationCallback",
         "(Ljava/lang/String;Ljava/lang/String;)V", PBXRET_VOID,
         (void *)impl_onDataModelNotification},
        {"com/roblox/engine/jni/NativeGLJavaInterface", "gameDidLeave",
         "()V", PBXRET_VOID, (void *)impl_gameDidLeave},
    };
    for (size_t i = 0; i < sizeof impls / sizeof impls[0]; i++)
        pbx_jni_register(&impls[i]);
}

/* ------------------------------------------------------------------ */
/* vtable assembly                                                     */
/* ------------------------------------------------------------------ */
static void fill_all(void *tbl, size_t bytes, void *fn) {
    void **p = (void **)tbl;
    for (size_t i = 0; i < bytes / sizeof(void *); i++) p[i] = fn;
}

static void init_iface(void) {
    fill_all(&g_iface, sizeof g_iface, (void *)(intptr_t)pbx_jni_unimpl);

    g_iface.GetVersion = pbx_GetVersion;
    g_iface.FindClass = pbx_FindClass;
    g_iface.GetSuperclass = pbx_GetSuperclass;
    g_iface.IsAssignableFrom = pbx_IsAssignableFrom;
    g_iface.IsInstanceOf = pbx_IsInstanceOf;
    g_iface.IsSameObject = pbx_IsSameObject;
    g_iface.NewGlobalRef = pbx_NewGlobalRef;
    g_iface.DeleteGlobalRef = pbx_DeleteGlobalRef;
    g_iface.NewLocalRef = pbx_NewLocalRef;
    g_iface.DeleteLocalRef = pbx_DeleteLocalRef;
    g_iface.EnsureLocalCapacity = pbx_EnsureLocalCapacity;
    g_iface.PushLocalFrame = pbx_PushLocalFrame;
    g_iface.PopLocalFrame = pbx_PopLocalFrame;

    g_iface.AllocObject = pbx_AllocObject;
    g_iface.NewObject = pbx_NewObject;
    g_iface.NewObjectV = pbx_NewObjectV;
    g_iface.NewObjectA = pbx_NewObjectA;

    g_iface.GetObjectClass = pbx_GetObjectClass;
    g_iface.GetMethodID = pbx_GetMethodID;
    g_iface.GetStaticMethodID = pbx_GetMethodID;
    g_iface.GetFieldID = pbx_GetFieldID;
    g_iface.GetStaticFieldID = pbx_GetStaticFieldID;

#define INIT_GETSET(Name) \
    g_iface.Get##Name##Field = pbx_Get##Name##Field; \
    g_iface.Set##Name##Field = pbx_Set##Name##Field; \
    g_iface.GetStatic##Name##Field = pbx_GetStatic##Name##Field; \
    g_iface.SetStatic##Name##Field = pbx_SetStatic##Name##Field;
    INIT_GETSET(Boolean)
    INIT_GETSET(Byte)
    INIT_GETSET(Char)
    INIT_GETSET(Short)
    INIT_GETSET(Int)
    INIT_GETSET(Long)
    INIT_GETSET(Float)
    INIT_GETSET(Double)
    INIT_GETSET(Object)
#undef INIT_GETSET

#define INIT_CALLS(Name) \
    g_iface.Call##Name##Method = pbx_Call##Name##Method; \
    g_iface.Call##Name##MethodV = pbx_Call##Name##MethodV; \
    g_iface.Call##Name##MethodA = pbx_Call##Name##MethodA; \
    g_iface.CallStatic##Name##Method = pbx_CallStatic##Name##Method; \
    g_iface.CallStatic##Name##MethodV = pbx_CallStatic##Name##MethodV; \
    g_iface.CallStatic##Name##MethodA = pbx_CallStatic##Name##MethodA;
    INIT_CALLS(Object)
    INIT_CALLS(Boolean)
    INIT_CALLS(Byte)
    INIT_CALLS(Char)
    INIT_CALLS(Short)
    INIT_CALLS(Int)
    INIT_CALLS(Long)
    INIT_CALLS(Float)
    INIT_CALLS(Double)
    INIT_CALLS(Void)
#undef INIT_CALLS

    g_iface.NewString = pbx_NewString;
    g_iface.NewStringUTF = pbx_NewStringUTF;
    g_iface.GetStringUTFChars = pbx_GetStringUTFChars;
    g_iface.ReleaseStringUTFChars = pbx_ReleaseStringUTFChars;
    g_iface.GetStringUTFLength = pbx_GetStringUTFLength;
    g_iface.GetStringLength = pbx_GetStringLength;
    g_iface.GetStringChars = pbx_GetStringChars;
    g_iface.ReleaseStringChars = pbx_ReleaseStringChars;
    g_iface.GetStringRegion = pbx_GetStringRegion;
    g_iface.GetStringUTFRegion = pbx_GetStringUTFRegion;

    g_iface.GetArrayLength = pbx_GetArrayLength;
    g_iface.NewObjectArray = pbx_NewObjectArray;
    g_iface.GetObjectArrayElement = pbx_GetObjectArrayElement;
    g_iface.SetObjectArrayElement = pbx_SetObjectArrayElement;
#define INIT_NEWARR(Name) g_iface.New##Name##Array = pbx_New##Name##Array;
    INIT_NEWARR(Boolean) INIT_NEWARR(Byte) INIT_NEWARR(Char) INIT_NEWARR(Short)
    INIT_NEWARR(Int) INIT_NEWARR(Long) INIT_NEWARR(Float) INIT_NEWARR(Double)
#undef INIT_NEWARR
#define INIT_ARRACC(Name) \
    g_iface.Get##Name##ArrayElements = pbx_Get##Name##ArrayElements; \
    g_iface.Release##Name##ArrayElements = pbx_Release##Name##ArrayElements; \
    g_iface.Get##Name##ArrayRegion = pbx_Get##Name##ArrayRegion; \
    g_iface.Set##Name##ArrayRegion = pbx_Set##Name##ArrayRegion;
    INIT_ARRACC(Boolean) INIT_ARRACC(Byte) INIT_ARRACC(Char) INIT_ARRACC(Short)
    INIT_ARRACC(Int) INIT_ARRACC(Long) INIT_ARRACC(Float) INIT_ARRACC(Double)
#undef INIT_ARRACC

    g_iface.ExceptionOccurred = pbx_ExceptionOccurred;
    g_iface.ExceptionClear = pbx_ExceptionClear;
    g_iface.ExceptionDescribe = pbx_ExceptionDescribe;
    g_iface.ExceptionCheck = pbx_ExceptionCheck;
    g_iface.Throw = pbx_Throw;
    g_iface.ThrowNew = pbx_ThrowNew;

    g_iface.GetJavaVM = pbx_GetJavaVM;
    g_iface.NewWeakGlobalRef = pbx_NewWeakGlobalRef;
    g_iface.DeleteWeakGlobalRef = pbx_DeleteWeakGlobalRef;
    g_iface.NewDirectByteBuffer = pbx_NewDirectByteBuffer;
    g_iface.GetDirectBufferAddress = pbx_GetDirectBufferAddress;
    g_iface.GetDirectBufferCapacity = pbx_GetDirectBufferCapacity;
    g_iface.RegisterNatives = pbx_RegisterNatives;
    g_iface.UnregisterNatives = pbx_UnregisterNatives;
    g_iface.MonitorEnter = pbx_MonitorEnter;
    g_iface.MonitorExit = pbx_MonitorExit;
    g_iface.GetObjectRefType = pbx_GetObjectRefType;
    g_iface.FromReflectedMethod = pbx_FromReflectedMethod;
    g_iface.FromReflectedField = pbx_FromReflectedField;
    g_iface.ToReflectedMethod = pbx_ToReflectedMethod;
}

static jint JNICALL inv_DestroyJavaVM(JavaVM *vm) { (void)vm; return 0; }

static jint JNICALL inv_AttachCurrentThread(JavaVM *vm, void **penv, void *args) {
    (void)vm; (void)args;
    static long dbg;
    if (getenv("PBX_DEBUG_JNI") && __atomic_add_fetch(&dbg, 1, __ATOMIC_RELAXED) <= 30) {
        void *ra = __builtin_return_address(0);
        Dl_info di;
        unsigned long off = 0;
        if (dladdr(ra, &di) && di.dli_fbase) off = (unsigned long)ra - (unsigned long)di.dli_fbase;
        fprintf(stderr, "[jni] Attach#%ld ret=+0x%lx\n", dbg, off);
    }
    *penv = thread_env();
    return 0;
}

static jint JNICALL inv_DetachCurrentThread(JavaVM *vm) { (void)vm; return 0; }

static jint JNICALL inv_GetEnv(JavaVM *vm, void **penv, jint version) {
    (void)vm;
    static long dbg;
    if (getenv("PBX_DEBUG_JNI") && __atomic_add_fetch(&dbg, 1, __ATOMIC_RELAXED) <= 30) {
        void *ra = __builtin_return_address(0);
        Dl_info di;
        unsigned long off = 0;
        if (dladdr(ra, &di) && di.dli_fbase) off = (unsigned long)ra - (unsigned long)di.dli_fbase;
        fprintf(stderr, "[jni] GetEnv#%ld version=0x%x ret=+0x%lx\n", dbg, (unsigned)version, off);
    }
    if (version > JNI_VERSION_1_8) return -3; /* JNI_EVERSION */
    *penv = thread_env();
    return 0;
}

static jint JNICALL inv_AttachAsDaemon(JavaVM *vm, void **penv, void *args) {
    return inv_AttachCurrentThread(vm, penv, args);
}

static void init_invoke(void) {
    fill_all(&g_invoke, sizeof g_invoke, (void *)(intptr_t)pbx_jni_unimpl);
    g_invoke.DestroyJavaVM = inv_DestroyJavaVM;
    g_invoke.AttachCurrentThread = inv_AttachCurrentThread;
    g_invoke.DetachCurrentThread = inv_DetachCurrentThread;
    g_invoke.GetEnv = inv_GetEnv;
    g_invoke.AttachCurrentThreadAsDaemon = inv_AttachAsDaemon;
}

void pbx_jni_init(JavaVM **out_vm, JNIEnv **out_env) {
    static int done;
    if (!done) {
        done = 1;
        init_iface();
        init_invoke();
        register_common_impls();
        pbx_app_params_register();
        pbx_audio_init();
        /* C mode: JavaVM* points at a JavaVM (which itself points at the
         * invoke table); JNIEnv* points at a JNIEnv (pointer to iface). */
        g_vm = calloc(1, sizeof *g_vm);
        *g_vm = (const struct JNIInvokeInterface_ *)&g_invoke;
        g_env = thread_env();
        fprintf(stderr, "[jni] fake JVM ready (iface=%zu invoke=%zu bytes)\n",
                sizeof g_iface, sizeof g_invoke);
    }
    if (out_vm) *out_vm = g_vm;
    if (out_env) *out_env = thread_env();
}

JNIEnv *pbx_jni_env(void) { return thread_env(); }
JavaVM *pbx_jni_vm(void) { if (!g_vm) pbx_jni_init(NULL, NULL); return g_vm; }
