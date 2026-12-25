/* Bionic libc leftovers that glibc does not export (or exports differently).
 * Linked into the loader with --export-dynamic so the global scope of every
 * dlopen()ed library can bind against them.
 *
 * Signatures were derived from actual call sites in the APK's binaries
 * (objdump), since bionic fortify helpers are not stable API. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <execinfo.h>
#include <fcntl.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/syscall.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

/* --- errno accessor (bionic exposes __errno(), glibc uses TLS errno) --- */
int *__errno(void) { return &errno; }

/* --- stack canary guard --------------------------------------------------
 * Bionic exports __stack_chk_guard and the x86_64 engine references it
 * directly. aarch64 glibc exports it too, but x86_64 glibc does not (its
 * stack protector reads the canary from %fs:40), so on x86_64 the symbol
 * is unresolved at dlopen time. Provide it from the loader (exported via
 * --export-dynamic); the exact value does not matter as long as it is
 * stable for the life of the process, but randomise it like bionic does. */
#if defined(__x86_64__)
uintptr_t __stack_chk_guard = 0x9e3779b97f4a7c15ULL;

__attribute__((constructor)) static void pbx_init_stack_chk_guard(void) {
    uintptr_t v = 0;
    if (getrandom(&v, sizeof(v), 0) == (ssize_t)sizeof(v) && v)
        __stack_chk_guard = v;
}
#endif

/* --- bionic stderr/stdout/stdin array ------------------------------------
 * bionic: `stdin == &__sF[0]`, `stdout == &__sF[1]`, `stderr == &__sF[2]`,
 * and sizeof(bionic FILE) == 152 on aarch64 (measured: use sites compute
 * `base + 0x98` / `base + 0x130` = 1*152 / 2*152).
 *
 * glibc FILE objects are 216+8 bytes, so three of them cannot be packed at a
 * 152-byte stride without overlapping: slot 0's vtable would land inside
 * slot 1, etc. The __sF slots therefore cannot hold real glibc FILE objects.
 * We keep __sF only as addressable storage and instead translate any FILE*
 * that lands on a bionic slot into the matching glibc stream, inside every
 * FILE-taking libc entry point libroblox imports. */
#define PBX_BIONIC_FILE_SIZE 152
#define PBX_SERR_OFF (2 * PBX_BIONIC_FILE_SIZE)

unsigned char __sF[PBX_SERR_OFF + 256 + 64];

/* glibc's real stderr object (struct _IO_FILE_plus, 224 bytes incl. vtable);
 * copied into the (unused-by-translation) stderr slot as a last-resort safety
 * net for any entry point we did not interpose. */
struct pbx_io_file_plus {
    char file[216];
    void *vtable;
};
extern struct pbx_io_file_plus _IO_2_1_stderr_;

__attribute__((constructor)) static void pbx_init_sF(void) {
    memcpy(__sF + PBX_SERR_OFF, &_IO_2_1_stderr_, sizeof(struct pbx_io_file_plus));
}

static FILE *pbx_xlate(FILE *f) {
    if (f == (FILE *)(void *)__sF) return stdin;
    if (f == (FILE *)(void *)(__sF + PBX_BIONIC_FILE_SIZE)) return stdout;
    if (f == (FILE *)(void *)(__sF + 2 * PBX_BIONIC_FILE_SIZE)) return stderr;
    return f;
}

/* stdio entry points that may receive a bionic `&__sF[i]` FILE*.
 * The exported names are set with assembler labels (pbx_* internally) so they
 * never collide with glibc's fortify inline definitions in <stdio.h>. */
#define PBX_EXPORT(n) __asm__(n)

int pbx_fflush(FILE *f) PBX_EXPORT("fflush");
int pbx_fflush(FILE *f) {
    static int (*real)(FILE *);
    if (!real) real = dlsym(RTLD_NEXT, "fflush");
    return real ? real(pbx_xlate(f)) : 0;
}

size_t pbx_fwrite(const void *p, size_t size, size_t n, FILE *f) PBX_EXPORT("fwrite");
size_t pbx_fwrite(const void *p, size_t size, size_t n, FILE *f) {
    static size_t (*real)(const void *, size_t, size_t, FILE *);
    if (!real) real = dlsym(RTLD_NEXT, "fwrite");
    return real ? real(p, size, n, pbx_xlate(f)) : 0;
}

size_t pbx_fread(void *p, size_t size, size_t n, FILE *f) PBX_EXPORT("fread");
size_t pbx_fread(void *p, size_t size, size_t n, FILE *f) {
    static size_t (*real)(void *, size_t, size_t, FILE *);
    if (!real) real = dlsym(RTLD_NEXT, "fread");
    return real ? real(p, size, n, pbx_xlate(f)) : 0;
}

int pbx_fprintf(FILE *f, const char *fmt, ...) PBX_EXPORT("fprintf");
int pbx_fprintf(FILE *f, const char *fmt, ...) {
    static int (*real)(FILE *, const char *, va_list);
    if (!real) real = dlsym(RTLD_NEXT, "vfprintf");
    va_list ap;
    va_start(ap, fmt);
    int r = real ? real(pbx_xlate(f), fmt, ap) : -1;
    va_end(ap);
    return r;
}

int pbx_vfprintf(FILE *f, const char *fmt, va_list ap) PBX_EXPORT("vfprintf");
int pbx_vfprintf(FILE *f, const char *fmt, va_list ap) {
    static int (*real)(FILE *, const char *, va_list);
    if (!real) real = dlsym(RTLD_NEXT, "vfprintf");
    return real ? real(pbx_xlate(f), fmt, ap) : -1;
}

int pbx_fscanf(FILE *f, const char *fmt, ...) PBX_EXPORT("fscanf");
int pbx_fscanf(FILE *f, const char *fmt, ...) {
    static int (*real)(FILE *, const char *, va_list);
    if (!real) real = dlsym(RTLD_NEXT, "vfscanf");
    va_list ap;
    va_start(ap, fmt);
    int r = real ? real(pbx_xlate(f), fmt, ap) : -1;
    va_end(ap);
    return r;
}

int pbx_fputs(const char *s, FILE *f) PBX_EXPORT("fputs");
int pbx_fputs(const char *s, FILE *f) {
    static int (*real)(const char *, FILE *);
    if (!real) real = dlsym(RTLD_NEXT, "fputs");
    return real ? real(s, pbx_xlate(f)) : -1;
}

int pbx_fputc(int c, FILE *f) PBX_EXPORT("fputc");
int pbx_fputc(int c, FILE *f) {
    static int (*real)(int, FILE *);
    if (!real) real = dlsym(RTLD_NEXT, "fputc");
    return real ? real(c, pbx_xlate(f)) : -1;
}

int pbx_fgetc(FILE *f) PBX_EXPORT("fgetc");
int pbx_fgetc(FILE *f) {
    static int (*real)(FILE *);
    if (!real) real = dlsym(RTLD_NEXT, "fgetc");
    return real ? real(pbx_xlate(f)) : -1;
}

int pbx_getc(FILE *f) PBX_EXPORT("getc");
int pbx_getc(FILE *f) {
    static int (*real)(FILE *);
    if (!real) real = dlsym(RTLD_NEXT, "getc");
    return real ? real(pbx_xlate(f)) : -1;
}

char *pbx_fgets(char *s, int n, FILE *f) PBX_EXPORT("fgets");
char *pbx_fgets(char *s, int n, FILE *f) {
    static char *(*real)(char *, int, FILE *);
    if (!real) real = dlsym(RTLD_NEXT, "fgets");
    return real ? real(s, n, pbx_xlate(f)) : NULL;
}

int pbx_fclose(FILE *f) PBX_EXPORT("fclose");
int pbx_fclose(FILE *f) {
    static int (*real)(FILE *);
    if (!real) real = dlsym(RTLD_NEXT, "fclose");
    return real ? real(pbx_xlate(f)) : -1;
}

int pbx_fileno(FILE *f) PBX_EXPORT("fileno");
int pbx_fileno(FILE *f) {
    static int (*real)(FILE *);
    if (!real) real = dlsym(RTLD_NEXT, "fileno");
    return real ? real(pbx_xlate(f)) : -1;
}

int pbx_feof(FILE *f) PBX_EXPORT("feof");
int pbx_feof(FILE *f) {
    static int (*real)(FILE *);
    if (!real) real = dlsym(RTLD_NEXT, "feof");
    return real ? real(pbx_xlate(f)) : 0;
}

int pbx_ferror(FILE *f) PBX_EXPORT("ferror");
int pbx_ferror(FILE *f) {
    static int (*real)(FILE *);
    if (!real) real = dlsym(RTLD_NEXT, "ferror");
    return real ? real(pbx_xlate(f)) : 0;
}

void pbx_clearerr(FILE *f) PBX_EXPORT("clearerr");
void pbx_clearerr(FILE *f) {
    static void (*real)(FILE *);
    if (!real) real = dlsym(RTLD_NEXT, "clearerr");
    if (real) real(pbx_xlate(f));
}

int pbx_setvbuf(FILE *f, char *buf, int mode, size_t size) PBX_EXPORT("setvbuf");
int pbx_setvbuf(FILE *f, char *buf, int mode, size_t size) {
    static int (*real)(FILE *, char *, int, size_t);
    if (!real) real = dlsym(RTLD_NEXT, "setvbuf");
    return real ? real(pbx_xlate(f), buf, mode, size) : -1;
}

int pbx_fseek(FILE *f, long off, int whence) PBX_EXPORT("fseek");
int pbx_fseek(FILE *f, long off, int whence) {
    static int (*real)(FILE *, long, int);
    if (!real) real = dlsym(RTLD_NEXT, "fseek");
    return real ? real(pbx_xlate(f), off, whence) : -1;
}

int pbx_fseeko(FILE *f, off_t off, int whence) PBX_EXPORT("fseeko");
int pbx_fseeko(FILE *f, off_t off, int whence) {
    static int (*real)(FILE *, off_t, int);
    if (!real) real = dlsym(RTLD_NEXT, "fseeko");
    return real ? real(pbx_xlate(f), off, whence) : -1;
}

long pbx_ftell(FILE *f) PBX_EXPORT("ftell");
long pbx_ftell(FILE *f) {
    static long (*real)(FILE *);
    if (!real) real = dlsym(RTLD_NEXT, "ftell");
    return real ? real(pbx_xlate(f)) : -1;
}

off_t pbx_ftello(FILE *f) PBX_EXPORT("ftello");
off_t pbx_ftello(FILE *f) {
    static off_t (*real)(FILE *);
    if (!real) real = dlsym(RTLD_NEXT, "ftello");
    return real ? real(pbx_xlate(f)) : -1;
}

void pbx_rewind(FILE *f) PBX_EXPORT("rewind");
void pbx_rewind(FILE *f) {
    static void (*real)(FILE *);
    if (!real) real = dlsym(RTLD_NEXT, "rewind");
    if (real) real(pbx_xlate(f));
}

int pbx_ungetc(int c, FILE *f) PBX_EXPORT("ungetc");
int pbx_ungetc(int c, FILE *f) {
    static int (*real)(int, FILE *);
    if (!real) real = dlsym(RTLD_NEXT, "ungetc");
    return real ? real(c, pbx_xlate(f)) : -1;
}

/* --- fortify wrappers (bionic) ------------------------------------------ */
size_t __strlen_chk(const char *s, size_t buflen) { (void)buflen; return strlen(s); }

char *__strchr_chk(const char *s, int c, size_t buflen) {
    (void)buflen;
    return strchr(s, c);
}

/* manual copy: glibc's fortified strncpy() would route back into __strncpy_chk */
char *__strncpy_chk(char *dst, const char *src, size_t n, size_t dstlen) {
    (void)dstlen;
    size_t i;
    for (i = 0; i < n && src[i]; i++) dst[i] = src[i];
    for (; i < n; i++) dst[i] = '\0';
    return dst;
}

/* call site passes 5 args: (dst, src, n, dst_bounded, src_bounded) */
char *__strncpy_chk2(char *dst, const char *src, size_t n, size_t dstlen,
                     size_t srclen) {
    (void)dstlen;
    (void)srclen;
    size_t i;
    for (i = 0; i < n && src[i]; i++) dst[i] = src[i];
    for (; i < n; i++) dst[i] = '\0';
    return dst;
}

/* Fortified fread/fwrite.
 *
 * Two incompatible ABIs share the symbol name, and *both* are live in this
 * process:
 *   bionic  __fread_chk(buf, size, count, FILE *stream, size_t buf_size)
 *   glibc   __fread_chk(void *buf, size_t buf_len, size_t size,
 *                       size_t count, FILE *stream)
 * libroblox (bionic-built) wants the first; glvnd/Mesa (glibc-built, pulled in
 * by the EGL wrapper) call the second through their own PLT, which binds to us
 * because the executable's symbols win in the global scope. Using one order
 * for both made glvnd read a *.json* vendor file with the count (1) as the
 * FILE* and crash inside _IO_fread.
 *
 * Disambiguate on where the FILE* sits: glibc always puts it in the last
 * argument, bionic in the fourth. A FILE* is a heap/static pointer (>= 64K)
 * while size/count/buf_size are small.
 *
 * The real stream call goes through dlsym so a fortified fread()/fwrite()
 * inline never rewrites back into these wrappers, and the export uses an
 * assembler label to dodge glibc's prototype.
 */
#define PBX_PTRISH(v) ((size_t)(v) >= 0x10000u)

size_t pbx_fread_chk(void *ptr, size_t a1, size_t a2, size_t a3,
                     size_t a4) __asm__("__fread_chk");
size_t pbx_fread_chk(void *ptr, size_t a1, size_t a2, size_t a3, size_t a4) {
    static size_t (*real)(void *, size_t, size_t, FILE *);
    static size_t (*real_chk)(void *, size_t, size_t, size_t, FILE *);
    if (!PBX_PTRISH(a4) && PBX_PTRISH(a3)) {
        /* bionic: a1=size a2=count a3=stream a4=buf_size */
        if (!real) real = dlsym(RTLD_NEXT, "fread");
        return real ? real(ptr, a1, a2, pbx_xlate((FILE *)a3)) : 0;
    }
    /* glibc: a1=buf_len a2=size a3=count a4=stream */
    if (!real_chk) real_chk = dlsym(RTLD_NEXT, "__fread_chk");
    if (real_chk) return real_chk(ptr, a1, a2, a3, (FILE *)a4);
    if (!real) real = dlsym(RTLD_NEXT, "fread");
    return real ? real(ptr, a2, a3, (FILE *)a4) : 0;
}

size_t pbx_fwrite_chk(const void *ptr, size_t a1, size_t a2, size_t a3,
                      size_t a4) __asm__("__fwrite_chk");
size_t pbx_fwrite_chk(const void *ptr, size_t a1, size_t a2, size_t a3,
                      size_t a4) {
    static size_t (*real)(const void *, size_t, size_t, FILE *);
    static size_t (*real_chk)(const void *, size_t, size_t, size_t, FILE *);
    if (!PBX_PTRISH(a4) && PBX_PTRISH(a3)) {
        /* bionic: a1=size a2=count a3=stream a4=buf_size */
        if (!real) real = dlsym(RTLD_NEXT, "fwrite");
        return real ? real(ptr, a1, a2, pbx_xlate((FILE *)a3)) : 0;
    }
    /* glibc: a1=buf_len a2=size a3=count a4=stream */
    if (!real_chk) real_chk = dlsym(RTLD_NEXT, "__fwrite_chk");
    if (real_chk) return real_chk(ptr, a1, a2, a3, (FILE *)a4);
    if (!real) real = dlsym(RTLD_NEXT, "fwrite");
    return real ? real(ptr, a2, a3, (FILE *)a4) : 0;
}

ssize_t __write_chk(int fd, const void *buf, size_t count, size_t buflen) {
    (void)buflen;
    return write(fd, buf, count);
}

ssize_t __sendto_chk(int fd, const void *buf, size_t len, int flags,
                     const struct sockaddr *dest, socklen_t addrlen,
                     size_t buflen) {
    (void)buflen;
    return sendto(fd, buf, len, flags, dest, addrlen);
}

mode_t __umask_chk(mode_t mode) { return umask(mode); }

void __FD_SET_chk(int fd, fd_set *set, size_t size) { (void)size; FD_SET(fd, set); }
void __FD_CLR_chk(int fd, fd_set *set, size_t size) { (void)size; FD_CLR(fd, set); }
int __FD_ISSET_chk(int fd, fd_set *set, size_t size) {
    (void)size;
    return FD_ISSET(fd, set);
}

/* --- strerror (bionic has GNU-style __gnu_strerror_r) ------------------- */
char *__gnu_strerror_r(int errnum, char *buf, size_t buflen) {
    /* glibc's strerror_r is GNU-flavored: returns char* (buf or static). */
    return strerror_r(errnum, buf, buflen);
}

/* --- assert: bionic prints (file, line, func, message) ------------------ */
void __assert2(const char *file, int line, const char *func, const char *message) {
    fprintf(stderr, "Assertion failed: %s (%s:%d in %s)\n",
            message ? message : "?", file ? file : "?", line, func ? func : "?");
    fflush(stderr);
    abort();
}

/* --- fork handlers: aarch64 glibc only exports __register_atfork -------- */
typedef void (*pbx_atfork_fn)(void);
extern int __register_atfork(pbx_atfork_fn prepare, pbx_atfork_fn parent,
                             pbx_atfork_fn child, void *dso_handle);

int pthread_atfork(pbx_atfork_fn prepare, pbx_atfork_fn parent, pbx_atfork_fn child) {
    static void *dso;
    if (!dso) {
        dso = dlopen(NULL, RTLD_NOW | RTLD_LOCAL); /* our own image */
    }
    return __register_atfork(prepare, parent, child, dso);
}

/* --- sigsetjmp: bionic exports `sigsetjmp`, glibc exports only `__sigsetjmp`
 *     (glibc's setjmp.h even #defines sigsetjmp -> __sigsetjmp, which would
 *     rename this definition into a self-recursive __sigsetjmp). Undo the
 *     macro and forward to glibc's real __sigsetjmp. --- */
#undef sigsetjmp

int sigsetjmp(sigjmp_buf env, int savemask) {
    extern int __sigsetjmp(sigjmp_buf env, int savemask);
    return __sigsetjmp(env, savemask);
}

/* --- bionic program bootstrap (imported by libtrampoline.so; never
 *     actually invoked in our process, but must resolve) ------------------ */
void __libc_init(void *raw_stack, void *on_exit, int argc, char **argv, void *fini) {
    (void)raw_stack;
    (void)on_exit;
    (void)argc;
    (void)argv;
    (void)fini;
    /* no-op: the loader already brought the process up */
}

/* --- abort interposer: libroblox.so's abort@plt binds to this via -rdynamic.
 * glibc's backtrace() cannot walk PAC-signed frame pointers, so walk the
 * AArch64 FP chain manually (x29 -> [x29], [x29+8] = saved LR) and print
 * raw return addresses with library-relative offsets. */
static void pbx_walk_fp(void) {
#if defined(__aarch64__)
    uint64_t fp;
    __asm__ volatile("mov %0, x29" : "=r"(fp));
    fprintf(stderr, "[abort] FP chain:\n");
    for (int i = 0; i < 64 && fp; i++) {
        uint64_t *frame = (uint64_t *)fp;
        uint64_t next_fp, ret;
        /* probe readable memory before deref */
        if (msync((void *)(fp & ~0xfffUL), 0x1000, MS_ASYNC) != 0) break;
        next_fp = frame[0];
        ret     = frame[1];
        /* strip PAC bits (top byte + possible auth bits) — keep low 48 bits */
        uint64_t ret_clean = ret & 0x0000ffffffffffffULL;
        uint64_t fp_clean  = next_fp & 0x0000ffffffffffffULL;
        fprintf(stderr, "  #%d fp=%p ret=%p\n", i, (void *)fp_clean, (void *)ret_clean);
        if (fp_clean <= fp && i > 0) break; /* frame didn't advance — corrupt */
        fp = fp_clean;
    }
#else
    void *frames[64];
    int count = backtrace(frames, (int)(sizeof frames / sizeof frames[0]));
    fprintf(stderr, "[abort] host backtrace:\n");
    backtrace_symbols_fd(frames, count, STDERR_FILENO);
#endif
}

/* --- pthread TLS interposer: trace allocator key state (PBX_DEBUG_TLS=1) --- */
static int pbx_trace_tls;

__attribute__((constructor)) static void pbx_init_tls_trace(void) {
    pbx_trace_tls = getenv("PBX_DEBUG_TLS") != NULL;
}

void *pthread_getspecific(pthread_key_t key) {
    static void *(*real_pgs)(pthread_key_t);
    if (!real_pgs) real_pgs = dlsym(RTLD_NEXT, "pthread_getspecific");
    void *v = real_pgs(key);
    if (pbx_trace_tls) {
        void *lr = __builtin_extract_return_addr(__builtin_return_address(0));
        fprintf(stderr, "[tls] pthread_getspecific(%u) = %p  (lr=%p)\n",
                (unsigned)key, v, lr);
    }
    return v;
}
int pthread_setspecific(pthread_key_t key, const void *value) {
    static int (*real_pss)(pthread_key_t, const void *);
    if (!real_pss) real_pss = dlsym(RTLD_NEXT, "pthread_setspecific");
    int r = real_pss(key, value);
    if (pbx_trace_tls)
        fprintf(stderr, "[tls] pthread_setspecific(%u, %p) = %d\n", (unsigned)key, value, r);
    return r;
}
int pthread_key_create(pthread_key_t *key, void (*destructor)(void *)) {
    static int (*real_pkc)(pthread_key_t *, void (*)(void *));
    if (!real_pkc) real_pkc = dlsym(RTLD_NEXT, "pthread_key_create");
    int r = real_pkc(key, destructor);
    if (pbx_trace_tls && r == 0)
        fprintf(stderr, "[tls] pthread_key_create -> %u\n", (unsigned)*key);
    return r;
}

/* --- mmap interposer: log allocator memory mappings (PBX_DEBUG_MMAP=1) --- */
static __thread int mmap_reent;
void *mmap(void *addr, size_t length, int prot, int flags, int fd, off_t offset) {
    static void *(*real_mmap)(void *, size_t, int, int, int, off_t);
    if (mmap_reent) {
        /* recursion during dlsym init: raw syscall */
        return (void *)syscall(SYS_mmap, addr, length, prot, flags, fd, offset);
    }
    mmap_reent = 1;
    if (!real_mmap) real_mmap = dlsym(RTLD_NEXT, "mmap");
    void *r = real_mmap(addr, length, prot, flags, fd, offset);
    mmap_reent = 0;
    if (getenv("PBX_DEBUG_MMAP")) {
        fprintf(stderr, "[mmap] addr=%p len=%zu prot=%x flags=%x fd=%d -> %p (%s)\n",
                addr, length, prot, flags, fd, r,
                r == MAP_FAILED ? "FAIL" : "ok");
        fflush(stderr);
    }
    return r;
}

/* --- sysconf interposer -------------------------------------------------
 * libroblox is compiled against bionic, whose _SC_* numbering differs from
 * glibc's. The most damaging case: bionic _SC_PAGESIZE == 39, but glibc's
 * sysconf(39) is _SC_BC_STRING_MAX and returns 1000. libroblox stores that
 * result as its allocator's page granularity (libroblox+0x1e40770 ->
 * globals at +0x6a472e0/+0x6a472e8); the allocator requires a power of two,
 * so malloc() returns NULL and the engine aborts during dlopen. Translate
 * every bionic constant libroblox is observed to pass (derived from the
 * sysconf@plt call sites in libroblox.so). Values outside this set pass
 * through untouched so glibc-ABI callers (mesa, wayland, our shims) are
 * unaffected. */
long sysconf(int name) {
    static long (*real_sysconf)(int);
    if (!real_sysconf) real_sysconf = dlsym(RTLD_NEXT, "sysconf");

    int glibc_name = name;
    switch (name) {
    case 0x06: glibc_name = _SC_CLK_TCK;         break; /* bionic _SC_CLK_TCK       */
    case 0x0b: glibc_name = _SC_OPEN_MAX;        break; /* bionic _SC_OPEN_MAX      */
    case 0x26: glibc_name = _SC_IOV_MAX;         break; /* bionic _SC_IOV_MAX       */
    case 0x27: glibc_name = _SC_PAGESIZE;        break; /* bionic _SC_PAGESIZE      */
    case 0x28: glibc_name = _SC_PAGE_SIZE;       break; /* bionic _SC_PAGE_SIZE     */
    case 0x60: glibc_name = _SC_NPROCESSORS_CONF; break;/* bionic _SC_NPROCESSORS_CONF */
    case 0x61: glibc_name = _SC_NPROCESSORS_ONLN; break;/* bionic _SC_NPROCESSORS_ONLN */
    case 0x62: glibc_name = _SC_PHYS_PAGES;      break; /* bionic _SC_PHYS_PAGES    */
    case 0x63: glibc_name = _SC_AVPHYS_PAGES;    break; /* bionic _SC_AVPHYS_PAGES  */
    default: break;
    }

    long r = real_sysconf ? real_sysconf(glibc_name) : -1;
    if (getenv("PBX_DEBUG_SYSCONF"))
        fprintf(stderr, "[sysconf] bionic %d -> glibc %d = %ld\n", name, glibc_name, r);
    return r;
}

void abort(void) {
#if defined(__aarch64__)
    uint64_t x0, x1, x2, x3, x19, x20, x21, x22, x23, x24, lr;
    __asm__ volatile(
        "mov %0, x0\n\tmov %1, x1\n\tmov %2, x2\n\tmov %3, x3\n\t"
        "mov %4, x19\n\tmov %5, x20\n\tmov %6, x21\n\tmov %7, x22\n\t"
        "mov %8, x23\n\tmov %9, x24\n\tmov %10, x30"
        : "=r"(x0), "=r"(x1), "=r"(x2), "=r"(x3), "=r"(x19),
          "=r"(x20), "=r"(x21), "=r"(x22), "=r"(x23), "=r"(x24), "=r"(lr));
    uint64_t lr_clean = lr & 0x0000ffffffffffffULL;
    fprintf(stderr, "\n[abort] abort() called — lr=%p\n", (void *)lr_clean);
    fprintf(stderr, "  x0=%p x1=%p x2=%p x3=%p\n", (void *)x0, (void *)x1, (void *)x2, (void *)x3);
    fprintf(stderr, "  x19=%p x20=%p x21=%p x22=%p x23=%p x24=%p\n",
            (void *)x19, (void *)x20, (void *)x21, (void *)x22, (void *)x23, (void *)x24);
    /* lr is libroblox+0x2b9fffc (the bl-abort return); derive base and dump key state */
    if (lr_clean > 0x2b9fffc) {
        uint64_t base = lr_clean - 0x2b9fffcUL;
        uint32_t alloc_key = *(volatile uint32_t *)(base + 0x6a47300UL);
        uint32_t ga_key    = *(volatile uint32_t *)(base + 0x6a669fcUL);
        fprintf(stderr, "  base=%p alloc_key@0x6a47300=%u ga_key@0x6a669fc=%u\n",
                (void *)base, alloc_key, ga_key);
        /* query both keys */
        void *(*pgs)(pthread_key_t) = dlsym(RTLD_NEXT, "pthread_getspecific");
        if (pgs) {
            fprintf(stderr, "  getspecific(alloc_key=%u)=%p\n", alloc_key, pgs(alloc_key));
            fprintf(stderr, "  getspecific(ga_key=%u)=%p\n", ga_key, pgs(ga_key));
        }
        /* dump static arena base and heap arena key fields */
        fprintf(stderr, "  static arena @0x6a45f00 first qwords: %p %p %p\n",
                *(void **)(base + 0x6a45f00UL), *(void **)(base + 0x6a45f08UL),
                *(void **)(base + 0x6a45f10UL));
        fprintf(stderr, "  arena+0x18 extent @0x6a45f18: %p  (once-flag)\n",
                *(void **)(base + 0x6a45f18UL));
    }
#else
    void *caller = __builtin_extract_return_addr(__builtin_return_address(0));
    fprintf(stderr, "\n[abort] abort() called (return address %p)\n", caller);
#endif
    pbx_walk_fp();
    fflush(stderr);
    static void (*real_abort)(void);
    if (!real_abort) real_abort = dlsym(RTLD_NEXT, "abort");
    if (real_abort) real_abort();
    _exit(134);
}

/* --- pthread_attr_t: bionic vs glibc struct size -------------------------
 * glibc's aarch64 pthread_attr_t is 64 bytes; bionic's is 40, and libroblox
 * allocates exactly the bionic size on the stack (verified: its stack canary
 * sits 0x38 bytes past the attribute). pthread_attr_init()/_getattr_np() zero
 * and fill the whole glibc size, so calling glibc directly writes 24 bytes past
 * the engine's slot and smashes the canary -- which is what killed the
 * TaskScheduler worker threads the first time the app started.
 *
 * Keep the real glibc attribute in a per-thread side table keyed by the bionic
 * pointer; the pointer libroblox holds stays an opaque 40-byte cookie and every
 * accessor (plus pthread_create) resolves through the table. */
#define PBX_ATTR_BIONIC_SIZE 40
#define PBX_ATTR_SLOTS 32

struct pbx_attr_slot {
    const void *key;
    pthread_attr_t g;
};
static __thread struct pbx_attr_slot t_attr_slots[PBX_ATTR_SLOTS];

static pthread_attr_t *pbx_attr_get(const void *key, int create) {
    struct pbx_attr_slot *free_slot = NULL;
    if (!key) return NULL;
    for (int i = 0; i < PBX_ATTR_SLOTS; i++) {
        if (t_attr_slots[i].key == key) return &t_attr_slots[i].g;
        if (!t_attr_slots[i].key && !free_slot) free_slot = &t_attr_slots[i];
    }
    if (create && free_slot) {
        free_slot->key = key;
        memset(&free_slot->g, 0, sizeof free_slot->g);
        return &free_slot->g;
    }
    return NULL;
}

static void pbx_attr_drop(const void *key) {
    for (int i = 0; i < PBX_ATTR_SLOTS; i++)
        if (t_attr_slots[i].key == key) t_attr_slots[i].key = NULL;
}

int pbx_pthread_attr_init(pthread_attr_t *a) PBX_EXPORT("pthread_attr_init");
int pbx_pthread_attr_init(pthread_attr_t *a) {
    static int (*real)(pthread_attr_t *);
    if (!real) real = dlsym(RTLD_NEXT, "pthread_attr_init");
    if (!a) return 22; /* EINVAL */
    memset(a, 0, PBX_ATTR_BIONIC_SIZE); /* bionic-visible fields only */
    pthread_attr_t *g = pbx_attr_get(a, 1);
    return (g && real) ? real(g) : 0;
}

int pbx_pthread_attr_destroy(pthread_attr_t *a) PBX_EXPORT("pthread_attr_destroy");
int pbx_pthread_attr_destroy(pthread_attr_t *a) {
    static int (*real)(pthread_attr_t *);
    if (!real) real = dlsym(RTLD_NEXT, "pthread_attr_destroy");
    pthread_attr_t *g = pbx_attr_get(a, 0);
    int r = (g && real) ? real(g) : 0;
    pbx_attr_drop(a);
    if (a) memset(a, 0, PBX_ATTR_BIONIC_SIZE);
    return r;
}

int pbx_pthread_getattr_np(pthread_t th, pthread_attr_t *a)
    PBX_EXPORT("pthread_getattr_np");
int pbx_pthread_getattr_np(pthread_t th, pthread_attr_t *a) {
    static int (*real)(pthread_t, pthread_attr_t *);
    if (!real) real = dlsym(RTLD_NEXT, "pthread_getattr_np");
    if (!a) return 22;
    memset(a, 0, PBX_ATTR_BIONIC_SIZE);
    pthread_attr_t *g = pbx_attr_get(a, 1);
    return (g && real) ? real(th, g) : 0;
}

int pbx_pthread_attr_getstack(const pthread_attr_t *a, void **addr, size_t *size)
    PBX_EXPORT("pthread_attr_getstack");
int pbx_pthread_attr_getstack(const pthread_attr_t *a, void **addr, size_t *size) {
    static int (*real)(const pthread_attr_t *, void **, size_t *);
    if (!real) real = dlsym(RTLD_NEXT, "pthread_attr_getstack");
    pthread_attr_t *g = pbx_attr_get(a, 0);
    return real ? real(g ? g : a, addr, size) : 22;
}

int pbx_pthread_attr_setstacksize(pthread_attr_t *a, size_t n)
    PBX_EXPORT("pthread_attr_setstacksize");
int pbx_pthread_attr_setstacksize(pthread_attr_t *a, size_t n) {
    static int (*real)(pthread_attr_t *, size_t);
    if (!real) real = dlsym(RTLD_NEXT, "pthread_attr_setstacksize");
    pthread_attr_t *g = pbx_attr_get(a, 1);
    return (g && real) ? real(g, n) : 22;
}

int pbx_pthread_attr_setdetachstate(pthread_attr_t *a, int s)
    PBX_EXPORT("pthread_attr_setdetachstate");
int pbx_pthread_attr_setdetachstate(pthread_attr_t *a, int s) {
    static int (*real)(pthread_attr_t *, int);
    if (!real) real = dlsym(RTLD_NEXT, "pthread_attr_setdetachstate");
    pthread_attr_t *g = pbx_attr_get(a, 1);
    return (g && real) ? real(g, s) : 22;
}

int pbx_pthread_attr_setschedparam(pthread_attr_t *a, const struct sched_param *p)
    PBX_EXPORT("pthread_attr_setschedparam");
int pbx_pthread_attr_setschedparam(pthread_attr_t *a, const struct sched_param *p) {
    static int (*real)(pthread_attr_t *, const struct sched_param *);
    if (!real) real = dlsym(RTLD_NEXT, "pthread_attr_setschedparam");
    pthread_attr_t *g = pbx_attr_get(a, 1);
    return (g && real) ? real(g, p) : 22;
}

/* --- DNS tracing -----------------------------------------------------------
 * The engine's transport layer resolves names through the process-wide
 * getaddrinfo/gethostbyname. Interposing them here (executable symbols win over
 * both glibc and dlopened libraries) lets us see exactly which names the engine
 * asks for, which made it obvious that some callers were resolving a bare first
 * label ("users", "apis") instead of the FQDN. */
static int pbx_dns_trace(void) {
    static int on = -1;
    if (on < 0) on = getenv("PBX_TRACE_DNS") ? 1 : 0;
    return on;
}

static void pbx_dns_report(const char *fn, const char *node, const char *svc) {
    void *bt[24];
    int n = backtrace(bt, 24);
    /* pthread_self() truncated to 32 bits matches the engine's own log thread
     * column, so we can tell which engine thread asked for which name. */
    fprintf(stderr, "[dns] tid=0x%08x %s(node=\"%s\", service=\"%s\")\n",
            (unsigned)((uintptr_t)pthread_self() & 0xffffffffu), fn,
            node ? node : "(null)", svc ? svc : "(null)");
    /* For a bare label (no dot) dump the surrounding bytes: if the pointer sits
     * inside a longer URL buffer this shows exactly where it was derived from. */
    if (node && node[0] && !strchr(node, '.')) {
        const char *lo = node - 64;
        fprintf(stderr, "[dns]   context: ");
        for (const char *p = lo; p < node + 512; p++) {
            unsigned char c = (unsigned char)*p;
            fputc((c >= 32 && c < 127) ? c : '.', stderr);
        }
        fprintf(stderr, "\n[dns]   pointer into buffer at +%ld\n", (long)(node - lo));
    }
    backtrace_symbols_fd(bt, n, 2);
}

/* --- struct addrinfo ABI translation ---------------------------------------
 * Bionic and glibc disagree on the layout of `struct addrinfo`:
 *
 *   bionic: ai_addrlen@16, ai_canonname@24, ai_addr@32, ai_next@40
 *   glibc:  ai_addrlen@16, ai_addr@24,      ai_canonname@32, ai_next@40
 *
 * libroblox (and the libcurl linked into it) is compiled against the NDK
 * headers, so its resolver completion code reads the socket address out of
 * +32 and the canonical name out of +24 -- see the engine's own wrapper at
 * libroblox+0x2257e4c, which `strlen`s [ai+24] and requires [ai+32] non-NULL
 * before it accepts an entry (and libroblox+0x2257dd0, which stores the
 * resulting errno). Handing it a glibc-layout list therefore makes every entry
 * look empty (glibc's ai_canonname is normally NULL), so *every* resolved
 * address is dropped and the HTTP stack reports `HttpError: DnsResolve` even
 * though the lookup itself succeeded -- with no TCP connect ever attempted.
 *
 * The two fields are adjacent pointer-sized slots, so swapping their contents
 * converts one layout into the other, and the swap is its own inverse:
 * getaddrinfo() hands bionic-layout nodes to the engine, freeaddrinfo()
 * restores glibc order so the real allocator can release the list. */
static void pbx_addrinfo_swap(struct addrinfo *ai) {
    /* PBX_ADDRINFO_LEGACY=1 restores the old (untranslated) behaviour; only
     * useful for A/B-ing the fix against the DnsResolve failure. */
    static int legacy = -1;
    if (legacy < 0) legacy = getenv("PBX_ADDRINFO_LEGACY") ? 1 : 0;
    if (legacy) return;
    for (; ai; ai = ai->ai_next) {
        void *addr = ai->ai_addr;                        /* offset 24 */
        ai->ai_addr = (struct sockaddr *)ai->ai_canonname; /* offset 24 <- 32 */
        ai->ai_canonname = (char *)addr;                 /* offset 32 <- old 24 */
    }
}

int getaddrinfo(const char *node, const char *service,
                const struct addrinfo *hints, struct addrinfo **res)
    PBX_EXPORT("getaddrinfo");
int getaddrinfo(const char *node, const char *service,
                const struct addrinfo *hints, struct addrinfo **res) {
    static int (*real)(const char *, const char *, const struct addrinfo *,
                       struct addrinfo **);
    if (!real) real = dlsym(RTLD_NEXT, "getaddrinfo");
    if (pbx_dns_trace() && node && node[0]) pbx_dns_report("getaddrinfo", node, service);
    int rc = real(node, service, hints, res);
    if (pbx_dns_trace() && node && node[0]) {
        unsigned tid = (unsigned)((uintptr_t)pthread_self() & 0xffffffffu);
        if (hints)
            fprintf(stderr, "[dns] tid=0x%08x   hints{flags=0x%x family=%d socktype=%d proto=%d}\n",
                    tid, hints->ai_flags, hints->ai_family, hints->ai_socktype,
                    hints->ai_protocol);
        if (rc != 0) {
            fprintf(stderr, "[dns] tid=0x%08x -> %s FAILED rc=%d (%s)\n", tid, node, rc,
                    gai_strerror(rc));
        } else if (res && *res) {
            /* Dump the whole list (still in glibc order here) so we can see
             * exactly which address families the engine is offered. */
            for (struct addrinfo *ai = *res; ai; ai = ai->ai_next) {
                char host[128] = "?";
                if (ai->ai_addr && ai->ai_family == AF_INET)
                    inet_ntop(AF_INET, &((struct sockaddr_in *)ai->ai_addr)->sin_addr,
                              host, sizeof host);
                else if (ai->ai_addr && ai->ai_family == AF_INET6)
                    inet_ntop(AF_INET6, &((struct sockaddr_in6 *)ai->ai_addr)->sin6_addr,
                              host, sizeof host);
                fprintf(stderr, "[dns] tid=0x%08x   -> %s fam=%d socktype=%d addrlen=%u %s\n",
                        tid, node, ai->ai_family, ai->ai_socktype,
                        (unsigned)ai->ai_addrlen, host);
            }
        } else {
            fprintf(stderr, "[dns] tid=0x%08x -> %s ok but no results\n", tid, node);
        }
    }
    /* Hand the engine bionic-layout nodes; see the ABI comment above. */
    if (rc == 0 && res && *res) pbx_addrinfo_swap(*res);
    return rc;
}

/* Undo the bionic/glibc ai_addr <-> ai_canonname flip so the real allocator can
 * release the list the engine is finished with. Swapping is its own inverse. */
void freeaddrinfo(struct addrinfo *ai) PBX_EXPORT("freeaddrinfo");
void freeaddrinfo(struct addrinfo *ai) {
    static void (*real)(struct addrinfo *);
    if (!real) real = dlsym(RTLD_NEXT, "freeaddrinfo");
    if (ai) pbx_addrinfo_swap(ai);
    if (real) real(ai);
}

struct hostent *gethostbyname(const char *name) PBX_EXPORT("gethostbyname");
struct hostent *gethostbyname(const char *name) {
    static struct hostent *(*real)(const char *);
    if (!real) real = dlsym(RTLD_NEXT, "gethostbyname");
    if (pbx_dns_trace() && name) pbx_dns_report("gethostbyname", name, NULL);
    return real(name);
}

int pbx_pthread_create(pthread_t *t, const pthread_attr_t *a,
                       void *(*fn)(void *), void *arg) PBX_EXPORT("pthread_create");
int pbx_pthread_create(pthread_t *t, const pthread_attr_t *a,
                       void *(*fn)(void *), void *arg) {
    static int (*real)(pthread_t *, const pthread_attr_t *, void *(*)(void *), void *);
    if (!real) real = dlsym(RTLD_NEXT, "pthread_create");
    /* PBX_TRACE_THREADS: report every libroblox thread whose entry point is the
     * internal `{fn, arg}` trampoline used for the engine's DNS work items, so
     * we can see which engine call site creates the resolver request. */
    static int trace = -1;
    if (trace < 0) trace = getenv("PBX_TRACE_THREADS") ? 1 : 0;
    if (trace && fn) {
        Dl_info di;
        if (dladdr((void *)fn, &di) && di.dli_fbase) {
            unsigned long off = (unsigned long)fn - (unsigned long)di.dli_fbase;
            if (off == 0x2d98900UL || off == 0x2d98860UL) {
                void *bt[28];
                int n = backtrace(bt, 28);
                /* The trampoline's argument is a {fn, arg} pair; for the DNS
                 * work item the task object holds the hostname at +8. */
                const char *host = "?";
                if (arg) {
                    void *task = *(void **)((char *)arg + 8);
                    if (task) {
                        const char *h = *(const char **)((char *)task + 8);
                        if (h) host = h;
                    }
                }
                fprintf(stderr, "[thread] spawn fn=libroblox+0x%lx host=\"%s\" arg=%p\n", off,
                        host, arg);
                backtrace_symbols_fd(bt, n, 2);
            }
        }
    }
    pthread_attr_t *g = a ? pbx_attr_get(a, 0) : NULL;
    return real ? real(t, g, fn, arg) : 11;
}
