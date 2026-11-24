/* Bionic signal ABI over raw Linux syscalls.
 *
 * Android code (and libc++/crashpad inside libbacktrace-native.so) was built
 * against bionic, where:
 *   - struct sigaction is 32 bytes with this LP64 layout:
 *       int sa_flags;            // @0
 *       handler union;           // @8
 *       sigset_t sa_mask;        // @16  (8 bytes: 64 signals)
 *       void (*sa_restorer)();   // @24
 *   - sigset_t is 8 bytes (kernel _NSIG = 64)
 *
 * glibc's sigaction() instead copies a 128-byte sa_mask into oact, which
 * overruns the 32-byte bionic slot and trashes the caller's saved fp/lr
 * (observed: OPENSSL_cpuid_setup in libbacktrace-native.so returned to NULL).
 *
 * Everything here talks to the kernel directly (rt_sigaction takes
 * sigsetsize=8) so both the install and the write-back stay at the bionic
 * sizes. Exported from the loader via --export-dynamic; dlopen()ed Android
 * libs bind to these instead of glibc. glibc internals do not route through
 * the executable's PLT, so the rest of the process is unaffected.
 *
 * Kernel LP64 struct sigaction (aarch64 and x86_64):
 *   void *handler; unsigned long flags; void *restorer; unsigned long mask;
 */
#define _GNU_SOURCE
#include <errno.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

/* Do NOT include <signal.h>: glibc declares sigaction/sigprocmask/... with
 * its own 152-byte struct sigaction and 128-byte sigset_t, which would
 * clash with the bionic-shaped definitions below. */
typedef unsigned long pbx_sigset_t;

#define PBX_SA_RESTORER 0x04000000u
#define PBX_NSIG 64

struct pbx_bionic_sigaction {
    int sa_flags;
    union {
        void (*sa_handler)(int);
        void (*sa_sigaction)(int, void *, void *);
    };
    unsigned long sa_mask;
    void (*sa_restorer)(void);
};

struct pbx_kernel_sigaction {
    void *k_sa_handler;
    unsigned long sa_flags;
    void *sa_restorer;
    unsigned long sa_mask;
};

/* rt_sigreturn restorer: no prologue, so the kernel sees the signal frame. */
extern void pbx_restore_rt(void);
#if defined(__aarch64__)
__asm__(
    ".global pbx_restore_rt\n"
    ".type pbx_restore_rt, %function\n"
    "pbx_restore_rt:\n"
    "    mov x8, #139\n"
    "    svc #0\n"
    ".size pbx_restore_rt, .-pbx_restore_rt\n");
#elif defined(__x86_64__)
__asm__(
    ".global pbx_restore_rt\n"
    ".type pbx_restore_rt, @function\n"
    "pbx_restore_rt:\n"
    "    mov $15, %rax\n"
    "    syscall\n"
    ".size pbx_restore_rt, .-pbx_restore_rt\n");
#else
#error "signal compatibility supports only aarch64 and x86_64 hosts"
#endif

static int pbx_rt_sigaction(int sig, const struct pbx_bionic_sigaction *act,
                            struct pbx_bionic_sigaction *oact) {
    struct pbx_kernel_sigaction kact, koact;
    memset(&kact, 0, sizeof kact);
    memset(&koact, 0, sizeof koact);

    if (act) {
        kact.k_sa_handler = (void *)act->sa_handler;
        kact.sa_flags = (unsigned long)(unsigned)act->sa_flags;
        kact.sa_mask = act->sa_mask;
        if (!(kact.sa_flags & PBX_SA_RESTORER)) {
            kact.sa_flags |= PBX_SA_RESTORER;
            kact.sa_restorer = (void *)pbx_restore_rt;
        } else {
            kact.sa_restorer = (void *)act->sa_restorer;
        }
    }

    long r = syscall(SYS_rt_sigaction, sig, act ? &kact : NULL,
                     oact ? &koact : NULL, (unsigned long)8);
    if (r < 0)
        return (int)r;

    if (oact) {
        memset(oact, 0, sizeof *oact);
        oact->sa_handler = (void (*)(int))koact.k_sa_handler;
        oact->sa_flags = (int)koact.sa_flags;
        oact->sa_mask = koact.sa_mask;
        oact->sa_restorer = (void (*)(void))koact.sa_restorer;
    }
    return (int)r;
}

int sigaction(int sig, const struct pbx_bionic_sigaction *act,
              struct pbx_bionic_sigaction *oact) {
    return pbx_rt_sigaction(sig, act, oact);
}

/* bionic signal(): BSD semantics, handler stays installed (SA_RESTART). */
void (*signal(int sig, void (*handler)(int)))(int) {
    struct pbx_bionic_sigaction act, old;
    memset(&act, 0, sizeof act);
    act.sa_handler = handler;
    act.sa_flags = 0x1000000; /* SA_RESTART */
    if (sigaction(sig, &act, &old) < 0)
        return (void (*)(int))-1;
    return old.sa_handler;
}

static int pbx_rt_sigprocmask(int how, const pbx_sigset_t *set,
                              pbx_sigset_t *oldset) {
    long r = syscall(SYS_rt_sigprocmask, how, set, oldset, (unsigned long)8);
    return (int)r;
}

int sigprocmask(int how, const pbx_sigset_t *set, pbx_sigset_t *oldset) {
    return pbx_rt_sigprocmask(how, (const pbx_sigset_t *)set, oldset);
}

int pthread_sigmask(int how, const pbx_sigset_t *set, pbx_sigset_t *oldset) {
    int r = pbx_rt_sigprocmask(how, (const pbx_sigset_t *)set, oldset);
    return r < 0 ? -errno : 0;
}

int sigemptyset(pbx_sigset_t *set) {
    *set = 0;
    return 0;
}

int sigfillset(pbx_sigset_t *set) {
    *set = ~0UL;
    return 0;
}

static int pbx_set_bit(pbx_sigset_t *set, int sig) {
    if (sig < 1 || sig > PBX_NSIG) {
        errno = EINVAL;
        return -1;
    }
    *set |= 1UL << (sig - 1);
    return 0;
}

static int pbx_clr_bit(pbx_sigset_t *set, int sig) {
    if (sig < 1 || sig > PBX_NSIG) {
        errno = EINVAL;
        return -1;
    }
    *set &= ~(1UL << (sig - 1));
    return 0;
}

int sigaddset(pbx_sigset_t *set, int sig) { return pbx_set_bit(set, sig); }
int sigdelset(pbx_sigset_t *set, int sig) { return pbx_clr_bit(set, sig); }

int sigismember(const pbx_sigset_t *set, int sig) {
    if (sig < 1 || sig > PBX_NSIG) {
        errno = EINVAL;
        return -1;
    }
    return (*set >> (sig - 1)) & 1;
}
