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
/* Diagnostic: dump the FLog category descriptor array around the well-known
 * HttpTrace slot so new categories can be enabled without guessing. */
/* Engineering helper: the engine keeps its FFlag table (16-byte entries:
 * {u16 value, ..., const char *name}) in .bss and builds it at startup. FLog
 * category levels are driven by the same table, e.g. the FFlag "HttpTrace" at
 * a fixed offset. PBX_FFLAG_POKE=<name>[:<hex value>] finds the entry by name
 * and rewrites its value word, which is how an engine log category is turned
 * on without a debugger. */
static void poke_one_flag(unsigned char *base, const char *spec) {
    char name[128];
    snprintf(name, sizeof name, "%s", spec);
    char *colon = strchr(name, ':');
    unsigned long val = 0x0406;
    if (colon) { *colon = 0; val = strtoul(colon + 1, NULL, 16); }
    size_t nl = strlen(name) + 1;
    /* Find every copy of the string in the read-only image. */
    unsigned long addrs[8];
    int na = 0;
    /* Segment 1 (R E) spans [0, 0x64dbe30); the next one starts at
     * 0x64dfe40, so stop short of the unmapped gap. */
    for (unsigned long off = 0; off + nl < 0x64dbe30 && na < 8; off++) {
        if (memcmp(base + off, name, nl) == 0) addrs[na++] = (unsigned long)(base + off);
    }
    if (!na) { fprintf(stderr, "[fflag] %s: string not found\n", name); return; }
    int hits = 0;
    static const unsigned long k_ranges[][2] = {
        {0x64dfe40, 0x69ee000}, /* RW segment 2 */
        {0x69f1040, 0x7ef17a0}, /* RW segment 3 */
    };
    for (int r = 0; r < 2; r++)
    for (unsigned long off = k_ranges[r][0]; off < k_ranges[r][1]; off += 8) {
        unsigned long v = *(unsigned long *)(base + off);
        for (int i = 0; i < na; i++) {
            if (v != addrs[i]) continue;
            unsigned short *w = (unsigned short *)(base + off - 8);
            fprintf(stderr, "[fflag] %s entry=%#lx value %#lx -> %#lx\n", name,
                    off - 8, (unsigned long)*w, val);
            *w = (unsigned short)val;
            hits++;
        }
    }
    fprintf(stderr, "[fflag] %s: %d entr%s poked\n", name, hits,
            hits == 1 ? "y" : "ies");
}

void pbx_debug_poke_flag(void *handle) {
    const char *spec = getenv("PBX_FFLAG_POKE");
    if (!spec || !*spec) return;
    void *anchor = dlsym(handle, "JNI_OnLoad");
    Dl_info di;
    if (!anchor || !dladdr(anchor, &di) || !di.dli_fbase) return;
    unsigned char *base = (unsigned char *)di.dli_fbase;
    char buf[1024];
    snprintf(buf, sizeof buf, "%s", spec);
    for (char *tok = strtok(buf, ","); tok; tok = strtok(NULL, ","))
        poke_one_flag(base, tok);
}

static int contains_nocase(const char *h, const char *n) {
    for (; *h; h++) {
        const char *a = h, *b = n;
        while (*a && *b && ( ( (*a|0x20) == (*b|0x20) ) )) { a++; b++; }
        if (!*b) return 1;
    }
    return 0;
}

void pbx_debug_dump_cats(void *handle) {
    const char *flt = getenv("PBX_CAT_FILTER");
    if (flt && *flt) {
        void *anchor = dlsym(handle, "JNI_OnLoad");
        Dl_info di;
        if (!anchor || !dladdr(anchor, &di) || !di.dli_fbase) return;
        unsigned char *base = (unsigned char *)di.dli_fbase;
        static const unsigned long k_ranges[][2] = {
            {0x64dfe40, 0x69ee000}, {0x69f1040, 0x7ef17a0},
        };
        int shown = 0;
        for (int r = 0; r < 2; r++)
        for (unsigned long off = k_ranges[r][0]; off + 16 < k_ranges[r][1]; off += 8) {
            unsigned long np = *(unsigned long *)(base + off);
            if (np < (unsigned long)base + 0x1000 || np > (unsigned long)base + 0x8000000) continue;
            const char *nm = (const char *)np;
            if (nm[0] < 0x20 || nm[0] > 0x7e) continue;
            size_t n = 0;
            while (n < 64 && nm[n] >= 0x20 && nm[n] < 0x7f) n++;
            if (n < 3 || nm[n] != 0) continue;
            char tmp[80]; memcpy(tmp, nm, n); tmp[n] = 0;
            if (!contains_nocase(tmp, flt)) continue;
            fprintf(stderr, "[cat] %#lx name=%s\n", off - 8, tmp);
            if (++shown > 80) return;
        }
        return;
    }
    if (!getenv("PBX_DUMP_CATS")) return;
    void *anchor = dlsym(handle, "JNI_OnLoad");
    Dl_info di;
    if (!anchor || !dladdr(anchor, &di) || !di.dli_fbase) return;
    unsigned char *base = (unsigned char *)di.dli_fbase;
    unsigned long centre = 0x6aa7e08;
    for (long off = (long)centre - 0x4000; off <= (long)centre + 0x4000; off += 16) {
        unsigned char *p = base + off;
        unsigned short word = *(unsigned short *)p;
        unsigned long namep = *(unsigned long *)(p + 8);
        /* Only rows that look like a live descriptor: the u16 holds a small
         * level in the low byte; +8 points into the module's rodata. */
        if ((word & 0xff) > 6) continue;
        if (namep < (unsigned long)base || namep > (unsigned long)base + 0x8000000) continue;
        const char *nm = (const char *)namep;
        if (nm[0] < 0x20 || nm[0] > 0x7e) continue;
        size_t n = 0;
        while (n < 48 && nm[n] >= 0x20 && nm[n] < 0x7f) n++;
        if (n < 2) continue;
        fprintf(stderr, "[cats] %#lx word=%04x name=%.*s\n", off, word, (int)n, nm);
    }
}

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
