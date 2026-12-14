// qoder-exec: Bionic executable that launches the musl dynamic loader in-process.
//
// Needed on Termux builds where W^X blocks kernel execve() of app-data files
// (targetSdk >= 29). Normal Termux binaries work because termux-exec redirects
// them through /system/bin/linker64, but that only handles Android ELFs; the
// musl loader is a bare ET_DYN with no interpreter. This trampoline is a normal
// Android ELF (so it launches fine), maps the musl loader itself, builds the
// kernel-style initial stack/auxv the loader expects when invoked as a command,
// and jumps to its entry point.
//
// usage: qoder-exec <loader> [loader args...]
//   e.g. qoder-exec ld-musl-aarch64.so.1 --library-path DIR qodercli args...

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <stdint.h>
#include <elf.h>
#include <sys/mman.h>
#include <sys/auxv.h>

extern char **environ;
extern void qjump(unsigned long sp, void *entry);

__asm__(
".text\n"
".global qjump\n"
".type qjump, %function\n"
"qjump:\n"
"    mov sp, x0\n"
"    br x1\n"
".size qjump, .-qjump\n");

#ifndef AT_MINSIGSTKSZ
#define AT_MINSIGSTKSZ 51
#endif

static int map_loader(const char *path, void **out_base, void **out_entry,
                      uintptr_t *out_phdr, int *out_phnum, int *out_phent) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        fprintf(stderr, "qoder-exec: open %s: %s\n", path, strerror(errno));
        return -1;
    }
    Elf64_Ehdr eh;
    if (pread(fd, &eh, sizeof eh, 0) != (ssize_t)sizeof eh ||
        memcmp(eh.e_ident, ELFMAG, SELFMAG) != 0 ||
        eh.e_ident[EI_CLASS] != ELFCLASS64 ||
        eh.e_machine != EM_AARCH64 ||
        eh.e_type != ET_DYN || eh.e_phnum < 1 || eh.e_phnum > 32 ||
        eh.e_phentsize != sizeof(Elf64_Phdr)) {
        fprintf(stderr, "qoder-exec: %s is not a musl-like ld.so ELF\n", path);
        close(fd);
        return -1;
    }
    int phnum = eh.e_phnum;
    Elf64_Phdr ph[32];
    if (pread(fd, ph, (size_t)phnum * sizeof(Elf64_Phdr), eh.e_phoff) !=
        (ssize_t)((size_t)phnum * sizeof(Elf64_Phdr))) {
        close(fd);
        return -1;
    }
    uintptr_t vmin = UINTPTR_MAX, vmax = 0;
    uintptr_t phdr_vaddr = 0;
    for (int i = 0; i < phnum; i++) {
        if (ph[i].p_type == PT_LOAD) {
            uintptr_t a = ph[i].p_vaddr & ~0xfffUL;
            uintptr_t b = (ph[i].p_vaddr + ph[i].p_memsz + 0xfffUL) & ~0xfffUL;
            if (a < vmin) vmin = a;
            if (b > vmax) vmax = b;
            if (eh.e_phoff >= ph[i].p_offset &&
                eh.e_phoff < ph[i].p_offset + ph[i].p_filesz) {
                phdr_vaddr = ph[i].p_vaddr + (eh.e_phoff - ph[i].p_offset);
            }
        }
    }
    if (vmin > vmax || vmax - vmin == 0 || phdr_vaddr == 0) {
        close(fd);
        return -1;
    }
    size_t span = vmax - vmin;
    void *base = mmap(NULL, span, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (base == MAP_FAILED) {
        close(fd);
        return -1;
    }
    for (int i = 0; i < phnum; i++) {
        if (ph[i].p_type != PT_LOAD || ph[i].p_filesz == 0) continue;
        if (pread(fd, (char *)base + (ph[i].p_vaddr - vmin),
                  ph[i].p_filesz, ph[i].p_offset) != (ssize_t)ph[i].p_filesz) {
            close(fd);
            return -1;
        }
    }
    close(fd);
    for (int i = 0; i < phnum; i++) {
        if (ph[i].p_type != PT_LOAD) continue;
        int prot = 0;
        if (ph[i].p_flags & PF_R) prot |= PROT_READ;
        if (ph[i].p_flags & PF_W) prot |= PROT_WRITE;
        if (ph[i].p_flags & PF_X) prot |= PROT_EXEC;
        uintptr_t a = ((ph[i].p_vaddr - vmin) & ~0xfffUL);
        uintptr_t b = ((ph[i].p_vaddr + ph[i].p_memsz - vmin + 0xfffUL) & ~0xfffUL);
        size_t len = b - a;
        if (mprotect((char *)base + a, len, prot) != 0) {
            perror("qoder-exec: mprotect");
            return -1;
        }
    }
    *out_base = base;
    *out_entry = (char *)base + (eh.e_entry - vmin);
    *out_phdr = (uintptr_t)((char *)base + (phdr_vaddr - vmin));
    *out_phnum = phnum;
    *out_phent = (int)eh.e_phentsize;
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: %s <loader> [args...]\n", argv[0]);
        return 2;
    }
    void *base, *entry;
    uintptr_t phdr;
    int phnum, phent;
    if (map_loader(argv[1], &base, &entry, &phdr, &phnum, &phent) != 0)
        return 1;

    int new_argc = argc - 1;
    char **new_argv = &argv[1];
    int envc = 0;
    while (environ[envc]) envc++;

    size_t stksz = 1 << 20;
    char *stk = mmap(NULL, stksz, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_STACK, -1, 0);
    if (stk == MAP_FAILED) {
        perror("qoder-exec: stack");
        return 1;
    }
    uintptr_t top = ((uintptr_t)(stk + stksz)) & ~15UL;

    // strings/random blob placed at the top of the scratch stack
    unsigned char *rnd = (unsigned char *)(top - 32);
    for (int i = 0; i < 16; i++) rnd[i] = (unsigned char)(i * 37 + 11);
    int rfd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (rfd >= 0) { (void)!read(rfd, rnd, 16); close(rfd); }
    top -= 32;
    char *plat = (char *)top;
    strcpy(plat, "aarch64");
    top -= 16;

    struct { unsigned long tag, val; } auxv[32];
    int na = 0;
#define ADDA(t, v) do { auxv[na].tag = (unsigned long)(t); auxv[na].val = (unsigned long)(v); na++; } while (0)
    ADDA(AT_PHDR, phdr);
    ADDA(AT_PHENT, phent);
    ADDA(AT_PHNUM, phnum);
    ADDA(AT_PAGESZ, 4096);
    ADDA(AT_ENTRY, (uintptr_t)entry);
    ADDA(AT_UID, getuid());
    ADDA(AT_EUID, geteuid());
    ADDA(AT_GID, getgid());
    ADDA(AT_EGID, getegid());
    ADDA(AT_SECURE, 0);
    unsigned long hw = getauxval(AT_HWCAP);
    if (hw) ADDA(AT_HWCAP, hw);
    unsigned long hw2 = getauxval(AT_HWCAP2);
    if (hw2) ADDA(AT_HWCAP2, hw2);
    unsigned long vdso = getauxval(AT_SYSINFO_EHDR);
    if (vdso) ADDA(AT_SYSINFO_EHDR, vdso);
    ADDA(AT_CLKTCK, 100);
    ADDA(AT_RANDOM, rnd);
    ADDA(AT_PLATFORM, plat);
    ADDA(AT_EXECFN, argv[1]);
    unsigned long mss = getauxval(AT_MINSIGSTKSZ);
    if (mss) ADDA(AT_MINSIGSTKSZ, mss);
    ADDA(AT_NULL, 0);

    size_t words = 1 + (size_t)(new_argc + 1) + (size_t)(envc + 1) + (size_t)na * 2;
    uintptr_t sp = (top - words * 8) & ~15UL;
    unsigned long *p = (unsigned long *)sp;
    *p++ = (unsigned long)new_argc;
    for (int i = 0; i < new_argc; i++) *p++ = (uintptr_t)new_argv[i];
    *p++ = 0;
    for (int i = 0; i < envc; i++) *p++ = (uintptr_t)environ[i];
    *p++ = 0;
    for (int i = 0; i < na; i++) { *p++ = auxv[i].tag; *p++ = auxv[i].val; }

    qjump(sp, entry);
    return 127;
}
