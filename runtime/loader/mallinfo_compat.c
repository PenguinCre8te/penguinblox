/* Android mallinfo returns ten size_t fields. glibc's legacy mallinfo uses
 * ten ints and walks every heap arena. Rebind only the engine's import: other
 * glibc callers must retain their native ABI. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <elf.h>
#include <fcntl.h>
#include <link.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

typedef struct {
    size_t arena, ordblks, smblks, hblks, hblkhd;
    size_t usmblks, fsmblks, uordblks, fordblks, keepcost;
} PbxBionicMallinfo;

/* There is no constant-time glibc allocator-wide accounting API. Use the
 * kernel's anonymous resident pages as an inexpensive process-wide estimate,
 * not an exact allocator statistic. This avoids walking/locking every arena in
 * the engine's once-per-second telemetry job. */
static PbxBionicMallinfo pbx_bionic_mallinfo(void) {
    PbxBionicMallinfo result = {0};
    char buf[256];
    int fd = open("/proc/self/statm", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return result;
    ssize_t n = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (n <= 0) return result;
    buf[n] = 0;
    char *end;
    (void)strtoull(buf, &end, 10); /* virtual pages */
    unsigned long long resident = strtoull(end, &end, 10);
    unsigned long long shared = strtoull(end, NULL, 10);
    unsigned long long pages = resident > shared ? resident - shared : 0;
    size_t page_size = (size_t)getpagesize();
    size_t bytes = pages > SIZE_MAX / page_size ? SIZE_MAX : (size_t)pages * page_size;
    result.arena = bytes;
    result.uordblks = bytes;
    return result;
}

/* Find the actual page protection before changing a RELRO GOT entry. */
static int page_protection(uintptr_t address) {
    FILE *f = fopen("/proc/self/maps", "r");
    if (!f) return -1;
    char line[512], perms[5];
    unsigned long lo, hi;
    int prot = -1;
    while (fgets(line, sizeof line, f)) {
        if (sscanf(line, "%lx-%lx %4s", &lo, &hi, perms) != 3 ||
            address < lo || address >= hi) continue;
        prot = (perms[0] == 'r' ? PROT_READ : 0) |
               (perms[1] == 'w' ? PROT_WRITE : 0) |
               (perms[2] == 'x' ? PROT_EXEC : 0);
        break;
    }
    fclose(f);
    return prot;
}

int pbx_patch_engine_mallinfo(void *handle) {
    struct link_map *map = NULL;
    if (!handle || dlinfo(handle, RTLD_DI_LINKMAP, &map) || !map) return 0;
    const ElfW(Sym) *syms = NULL;
    const char *strs = NULL;
    const ElfW(Rela) *rels = NULL;
    size_t relsz = 0;
    ElfW(Sxword) pltrel = 0;
    for (const ElfW(Dyn) *d = map->l_ld; d->d_tag != DT_NULL; d++) {
        switch (d->d_tag) {
        case DT_SYMTAB: syms = (const ElfW(Sym) *)(uintptr_t)d->d_un.d_ptr; break;
        case DT_STRTAB: strs = (const char *)(uintptr_t)d->d_un.d_ptr; break;
        case DT_JMPREL: rels = (const ElfW(Rela) *)(uintptr_t)d->d_un.d_ptr; break;
        case DT_PLTRELSZ: relsz = (size_t)d->d_un.d_val; break;
        case DT_PLTREL: pltrel = d->d_un.d_val; break;
        }
    }
    if (!syms || !strs || !rels || pltrel != DT_RELA || relsz % sizeof *rels) return 0;
    for (size_t i = 0; i < relsz / sizeof *rels; i++) {
        unsigned type = ELF64_R_TYPE(rels[i].r_info);
#if defined(__aarch64__)
        if (type != R_AARCH64_JUMP_SLOT) continue;
#elif defined(__x86_64__)
        if (type != R_X86_64_JUMP_SLOT) continue;
#else
        return 0;
#endif
        size_t sym = ELF64_R_SYM(rels[i].r_info);
        if (strcmp(strs + syms[sym].st_name, "mallinfo")) continue;
        uintptr_t slot = (uintptr_t)map->l_addr + rels[i].r_offset;
        int prot = page_protection(slot);
        long pagesize = getpagesize();
        uintptr_t page = slot & ~((uintptr_t)pagesize - 1);
        if (prot < 0 || mprotect((void *)page, (size_t)pagesize, prot | PROT_WRITE)) {
            fprintf(stderr, "[mallinfo] cannot make engine GOT writable\n");
            return 0;
        }
        *(void **)slot = (void *)pbx_bionic_mallinfo;
        if (mprotect((void *)page, (size_t)pagesize, prot))
            fprintf(stderr, "[mallinfo] warning: cannot restore GOT protection\n");
        fprintf(stderr, "[mallinfo] engine uses fast approximate anonymous-RSS statistics\n");
        return 1;
    }
    return 0;
}
