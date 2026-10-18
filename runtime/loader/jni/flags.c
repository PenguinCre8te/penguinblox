/* Fast-flag (FFlag) system glue.
 *
 * The engine asserts "Can't initialize the TaskScheduler before flags have been
 * loaded" as soon as the app-bridge V2 path builds its TaskScheduler. The check
 * is a byte in .bss and the only code that writes it is the engine's own
 * MarkFlagsLoaded() notification (which also fires the onFlagsLoaded telemetry
 * callbacks). In the real client that notification is issued from inside the
 * flag-loading path -- an internal function with no exported symbol and no
 * static caller table entry we can hook -- so the loader issues it itself once
 * the Java-side flag interface is up.
 *
 * The entry point is found by fingerprinting its instructions rather than by a
 * version-pinned offset: a rebuilt libroblox of the same generation keeps
 * working as long as the compiler emits the same three-instruction sequence.
 * Match:   mov w19, #1 ; ldrb w8, [x8, #a] ; strb w19, [x9, #b]
 */
#define _GNU_SOURCE
#include "fake_jvm.h"

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Engineering/debug helper: patch 16-bit words inside libroblox at runtime.
 *
 * The engine's FLog category descriptors live in .bss as {u8 level, u8 flags,
 * ...}, and every log site reloads the word and skips the message unless
 * level >= 6. Categories the engine wants quiet at retail (e.g. HttpTrace)
 * default to 0x0300; the ones it ships verbose (e.g. RbxTransportTls) default
 * to 0x0406. PBX_POKE="<offset>:<value>[,<offset>:<value>...]" (hex, relative
 * to the ELF load base) lets us flip a category on without touching the
 * shipped bytes. Example: PBX_POKE=6aa7e08:306,6aa7df8:306
 */
void pbx_debug_poke(void *handle) {
    const char *spec = getenv("PBX_POKE");
    if (!spec || !*spec) return;
    void *anchor = dlsym(handle, "JNI_OnLoad");
    Dl_info di;
    if (!anchor || !dladdr(anchor, &di) || !di.dli_fbase) {
        fprintf(stderr, "[poke] no ELF base\n");
        return;
    }
    unsigned char *base = (unsigned char *)di.dli_fbase;
    const char *p = spec;
    while (*p) {
        char *end = NULL;
        unsigned long off = strtoul(p, &end, 16);
        if (!end || *end != ':') break;
        unsigned long val = strtoul(end + 1, &end, 16);
        *(volatile unsigned short *)(base + off) = (unsigned short)val;
        fprintf(stderr, "[poke] [%p+%#lx] = %#lx\n", (void *)base, off, val);
        p = end;
        while (*p == ',' || *p == ' ') p++;
    }
}

static unsigned char *exec_segment(void *handle, size_t *len) {
    void *anchor = dlsym(handle, "JNI_OnLoad");
    Dl_info di;
    if (!anchor || !dladdr(anchor, &di) || !di.dli_fbase) return NULL;

    unsigned char *base = (unsigned char *)di.dli_fbase;
    if (memcmp(base, "\177ELF", 4) != 0) return NULL;

    unsigned long phoff;
    unsigned short phentsize, phnum;
    memcpy(&phoff, base + 0x20, 8);
    memcpy(&phentsize, base + 0x36, 2);
    memcpy(&phnum, base + 0x38, 2);

    for (unsigned i = 0; i < phnum; i++) {
        unsigned char *p = base + phoff + (size_t)i * phentsize;
        unsigned type, flags;
        memcpy(&type, p, 4);
        if (type != 1) continue; /* PT_LOAD */
        memcpy(&flags, p + 4, 4);
        if (!(flags & 1)) continue; /* PF_X */
        unsigned long vaddr, filesz;
        memcpy(&vaddr, p + 0x10, 8);
        memcpy(&filesz, p + 0x20, 8);
        *len = (size_t)filesz;
        return base + vaddr;
    }
    return NULL;
}

/* Returns the address of MarkFlagsLoaded(), or NULL. */
static void *find_mark_flags_loaded(unsigned char *seg, size_t len) {
    for (size_t i = 0; i + 4 * 8 <= len; i += 4) {
        unsigned ins;
        memcpy(&ins, seg + i, 4);
        if (ins != 0x52800033u) continue; /* mov w19, #1 */
        int seq = 0;
        for (size_t j = i + 4, k = 0; k < 8 && j + 4 <= i + 4 * 8; j += 4, k++) {
            memcpy(&ins, seg + j, 4);
            if ((ins & 0xFFC00000) == 0x39400000 && ((ins >> 5) & 0x1F) == 8 &&
                (ins & 0x1F) == 8) {
                seq |= 1; /* ldrb w8, [x8, #imm] */
                continue;
            }
            if ((ins & 0xFFC00000) == 0x39000000 && ((ins >> 5) & 0x1F) == 9 &&
                (ins & 0x1F) == 19) {
                seq |= 2; /* strb w19, [x9, #imm] */
                if (seq == 3) {
                    /* step back to the function prologue */
                    size_t fn = i;
                    for (size_t b = i; b >= 4 && b > i - 64; b -= 4) {
                        unsigned pi;
                        memcpy(&pi, seg + b - 4, 4);
                        /* stp x29, x30, [sp, #-N]! */
                        if ((pi & 0xFFC07FFF) == 0xA9807BFD) {
                            fn = b - 4;
                            break;
                        }
                    }
                    return seg + fn;
                }
                continue;
            }
        }
    }
    return NULL;
}

void pbx_flags_mark_loaded(void *handle) {
    size_t len = 0;
    unsigned char *seg = exec_segment(handle, &len);
    if (!seg) {
        fprintf(stderr, "[flags] cannot locate executable segment\n");
        return;
    }
    void (*mark)(void) = (void (*)(void))find_mark_flags_loaded(seg, len);
    if (!mark) {
        fprintf(stderr, "[flags] MarkFlagsLoaded fingerprint not found\n");
        return;
    }
    fprintf(stderr, "[flags] notifying engine that fast flags are loaded\n");
    mark();
}
