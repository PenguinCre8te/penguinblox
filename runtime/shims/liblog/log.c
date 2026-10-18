/* liblog shim: Android logger -> stderr (captured in logs/ by the runner). */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* Android priorities. */
#define PBX_LOG_UNKNOWN 0
#define PBX_LOG_DEFAULT 1
#define PBX_LOG_VERBOSE 2
#define PBX_LOG_DEBUG   3
#define PBX_LOG_INFO    4
#define PBX_LOG_WARN    5
#define PBX_LOG_ERROR   6
#define PBX_LOG_FATAL   7
#define PBX_LOG_SILENT  8

static char prio_char(int prio) {
    switch (prio) {
    case PBX_LOG_VERBOSE: return 'V';
    case PBX_LOG_DEBUG:   return 'D';
    case PBX_LOG_INFO:    return 'I';
    case PBX_LOG_WARN:    return 'W';
    case PBX_LOG_ERROR:   return 'E';
    case PBX_LOG_FATAL:   return 'F';
    default:              return '?';
    }
}

static void vlog_to_stderr(int prio, const char *tag, const char *fmt, va_list ap) {
    char stamp[32] = "";
    time_t now = time(NULL);
    struct tm tm_now;
    localtime_r(&now, &tm_now);
    strftime(stamp, sizeof stamp, "%H:%M:%S", &tm_now);

    flockfile(stderr);
    fprintf(stderr, "%s %c/%s: ", stamp, prio_char(prio), tag ? tag : "?");
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    funlockfile(stderr);
    if (prio >= PBX_LOG_FATAL) {
        fflush(stderr);
    }
}

int __android_log_write(int prio, const char *tag, const char *text) {
    flockfile(stderr);
    fprintf(stderr, "%c/%s: %s\n", prio_char(prio), tag ? tag : "?", text ? text : "");
    funlockfile(stderr);
    return 1;
}

int __android_log_print(int prio, const char *tag, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vlog_to_stderr(prio, tag, fmt, ap);
    va_end(ap);
    return 1;
}

int __android_log_vprint(int prio, const char *tag, const char *fmt, va_list ap) {
    vlog_to_stderr(prio, tag, fmt, ap);
    return 1;
}

int __android_log_buf_write(int bufID, int prio, const char *tag, const char *text) {
    (void)bufID;
    return __android_log_write(prio, tag, text);
}

int __android_log_buf_print(int bufID, int prio, const char *tag, const char *fmt, ...) {
    (void)bufID;
    va_list ap;
    va_start(ap, fmt);
    vlog_to_stderr(prio, tag, fmt, ap);
    va_end(ap);
    return 1;
}

void __android_log_assert(const char *cond, const char *tag, const char *fmt, ...) {
    flockfile(stderr);
    fprintf(stderr, "F/%s: assertion failed: %s\n", tag ? tag : "?", cond ? cond : "?");
    if (fmt) {
        va_list ap;
        va_start(ap, fmt);
        vfprintf(stderr, fmt, ap);
        va_end(ap);
        fputc('\n', stderr);
    }
    funlockfile(stderr);
    fflush(stderr);
    abort();
}
