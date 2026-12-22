/* ALooper: per-thread epoll event loop (subset used by the engine).
 * pollOnce dispatches registered fd callbacks like Android's looper. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <unistd.h>

/* android/looper.h ABI */
#define ALOOPER_POLL_WAKE   (-1)
#define ALOOPER_POLL_CALLBACK (-2)
#define ALOOPER_POLL_TIMEOUT (-3)
#define ALOOPER_POLL_ERROR   (-4)

#define ALOOPER_EVENT_INPUT  0x01
#define ALOOPER_EVENT_OUTPUT 0x02
#define ALOOPER_EVENT_ERROR  0x04
#define ALOOPER_EVENT_HANGUP 0x08
#define ALOOPER_EVENT_INVALID 0x10

typedef struct ALooper ALooper;
typedef int (*ALooper_callbackFunc)(int fd, int events, void *data);

#define PBX_MAX_FDS 128

struct fd_entry {
    int fd;
    int ident;
    uint32_t events;
    ALooper_callbackFunc callback;
    void *data;
    int active;
};

struct ALooper {
    int refcount;
    int epfd;
    int wake_fd;
    int ident;
    struct fd_entry entries[PBX_MAX_FDS];
};

static pthread_key_t g_looper_key;
static pthread_once_t g_key_once = PTHREAD_ONCE_INIT;
static void *g_main_looper;

static void looper_destroy(void *ptr) {
    ALooper *l = ptr;
    if (l && --l->refcount <= 0) {
        if (l->epfd >= 0) close(l->epfd);
        if (l->wake_fd >= 0) close(l->wake_fd);
        free(l);
    }
}

static void make_key(void) { pthread_key_create(&g_looper_key, looper_destroy); }

static ALooper *looper_create(int ident) {
    ALooper *l = calloc(1, sizeof *l);
    if (!l) return NULL;
    l->refcount = 1;
    l->ident = ident;
    l->epfd = epoll_create1(EPOLL_CLOEXEC);
    l->wake_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (l->epfd < 0 || l->wake_fd < 0) {
        if (l->epfd >= 0) close(l->epfd);
        if (l->wake_fd >= 0) close(l->wake_fd);
        free(l);
        return NULL;
    }
    struct epoll_event ev = {.events = EPOLLIN, .data.fd = l->wake_fd};
    epoll_ctl(l->epfd, EPOLL_CTL_ADD, l->wake_fd, &ev);
    return l;
}

ALooper *ALooper_prepare(int ident) {
    pthread_once(&g_key_once, make_key);
    ALooper *l = pthread_getspecific(g_looper_key);
    if (!l) {
        l = looper_create(ident);
        if (l) pthread_setspecific(g_looper_key, l);
    }
    return l;
}

ALooper *ALooper_forThread(void) {
    pthread_once(&g_key_once, make_key);
    return pthread_getspecific(g_looper_key);
}

void ALooper_acquire(ALooper *l) {
    if (l) __atomic_add_fetch(&l->refcount, 1, __ATOMIC_RELAXED);
}

void ALooper_release(ALooper *l) {
    if (l && __atomic_sub_fetch(&l->refcount, 1, __ATOMIC_RELAXED) <= 0) {
        pthread_once(&g_key_once, make_key);
        if (pthread_getspecific(g_looper_key) == l) {
            pthread_setspecific(g_looper_key, NULL); /* triggers destroy */
        } else {
            if (l->epfd >= 0) close(l->epfd);
            if (l->wake_fd >= 0) close(l->wake_fd);
            free(l);
        }
    }
}

static int epoll_events_from(uint32_t events) {
    int ev = 0;
    if (events & ALOOPER_EVENT_INPUT) ev |= EPOLLIN;
    if (events & ALOOPER_EVENT_OUTPUT) ev |= EPOLLOUT;
    return ev ? ev : EPOLLIN;
}

static uint32_t looper_events_from(uint32_t ev) {
    uint32_t out = 0;
    if (ev & EPOLLIN) out |= ALOOPER_EVENT_INPUT;
    if (ev & EPOLLOUT) out |= ALOOPER_EVENT_OUTPUT;
    if (ev & EPOLLERR) out |= ALOOPER_EVENT_ERROR;
    if (ev & EPOLLHUP) out |= ALOOPER_EVENT_HANGUP;
    return out;
}

int ALooper_addFd(ALooper *l, int fd, int ident, uint32_t events,
                  ALooper_callbackFunc callback, void *data) {
    /* Android allows a NULL callback: the fd is then reported back to the
     * caller by ALooper_pollOnce/pollAll via outFd instead of being dispatched. */
    if (!l || fd < 0) return 0;
    struct fd_entry *slot = NULL;
    for (int i = 0; i < PBX_MAX_FDS; i++) {
        if (l->entries[i].active && l->entries[i].fd == fd) {
            slot = &l->entries[i];
            break;
        }
        if (!slot && !l->entries[i].active) slot = &l->entries[i];
    }
    if (!slot) return 0;
    *slot = (struct fd_entry){
        .fd = fd, .ident = ident, .events = events,
        .callback = callback, .data = data, .active = 1,
    };
    struct epoll_event ev = {.events = epoll_events_from(events), .data.fd = fd};
    if (epoll_ctl(l->epfd, EPOLL_CTL_ADD, fd, &ev) < 0) {
        if (errno == EEXIST) epoll_ctl(l->epfd, EPOLL_CTL_MOD, fd, &ev);
        else return 0;
    }
    if (getenv("PBX_TRACE_LOOPER"))
        fprintf(stderr, "[looper] addFd fd=%d ident=%d events=0x%x cb=%p\n", fd, ident, events,
                (void *)callback);
    return 1;
}

int ALooper_removeFd(ALooper *l, int fd) {
    if (!l || fd < 0) return 0;
    int found = 0;
    for (int i = 0; i < PBX_MAX_FDS; i++) {
        if (l->entries[i].active && l->entries[i].fd == fd) {
            l->entries[i].active = 0;
            found = 1;
        }
    }
    epoll_ctl(l->epfd, EPOLL_CTL_DEL, fd, NULL);
    return found;
}

int ALooper_pollOnce(int timeoutMillis, int *outFd, int *outEvents, void **outData) {
    ALooper *l = ALooper_forThread();
    if (!l) {
        if (timeoutMillis > 0) usleep((useconds_t)timeoutMillis * 1000);
        return ALOOPER_POLL_TIMEOUT;
    }

    struct epoll_event evs[PBX_MAX_FDS];
    int n = epoll_wait(l->epfd, evs, PBX_MAX_FDS, timeoutMillis);
    if (n == 0) return ALOOPER_POLL_TIMEOUT;
    if (n < 0) {
        if (errno == EINTR) return ALOOPER_POLL_WAKE;
        return ALOOPER_POLL_ERROR;
    }

    for (int i = 0; i < n; i++) {
        int fd = evs[i].data.fd;
        if (fd == l->wake_fd) {
            uint64_t val;
            while (read(l->wake_fd, &val, sizeof val) > 0) {}
            if (outFd) *outFd = -1;
            if (outEvents) *outEvents = 0;
            if (outData) *outData = NULL;
            continue;
        }
        struct fd_entry *entry = NULL;
        int idx = -1;
        for (int j = 0; j < PBX_MAX_FDS; j++) {
            if (l->entries[j].active && l->entries[j].fd == fd) {
                entry = &l->entries[j];
                idx = j;
                break;
            }
        }
        if (!entry) continue;

        uint32_t events = looper_events_from(evs[i].events);
        if (outFd) *outFd = fd;
        if (outEvents) *outEvents = (int)events;
        if (outData) *outData = entry->data;

        /* NULL callback: report the fd to the caller, don't dispatch. */
        if (!entry->callback) return entry->ident == ALOOPER_POLL_CALLBACK ? ALOOPER_POLL_CALLBACK
                                                                          : entry->ident;

        int cb_ret = entry->callback(fd, (int)events, entry->data);
        /* Android removes the fd when the callback returns <= 0. */
        if (cb_ret <= 0) {
            l->entries[idx].active = 0;
            epoll_ctl(l->epfd, EPOLL_CTL_DEL, fd, NULL);
        }
        return entry->ident == ALOOPER_POLL_CALLBACK ? ALOOPER_POLL_CALLBACK : entry->ident;
    }
    return ALOOPER_POLL_WAKE;
}

/* Android NDK: wake a looper blocked in pollOnce/pollAll. The engine
 * (2.750+) references this directly; it is the same eventfd poke the
 * loader uses for its own main loop. */
void ALooper_wake(ALooper *l) {
    if (!l || l->wake_fd < 0) return;
    uint64_t one = 1;
    ssize_t ignore = write(l->wake_fd, &one, sizeof one);
    (void)ignore;
}

/* Exported for the loader's main loop. */
void pbx_looper_wake_main(void) {
    ALooper *l = ALooper_forThread();
    if (!l) return;
    uint64_t one = 1;
    ssize_t ignore = write(l->wake_fd, &one, sizeof one);
    (void)ignore;
}
