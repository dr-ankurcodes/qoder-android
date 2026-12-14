// qoder-runelf: run a static non-PIE (ET_EXEC) aarch64 ELF in-process.
//
// qodercli bundles ripgrep (rg) as a static ET_EXEC binary. On Android 10+
// non-rooted (Play-store Termux, targetSdk >= 29) the kernel blocks execve()
// of app-data files (W^X), and bionic's `linker64 <prog>` helper only accepts
// ET_DYN (PIE) programs ("has unexpected e_type: 2"). This normal Android ELF
// (executable through linker64) maps the target at its fixed virtual addresses,
// builds a kernel-style initial stack/auxv and jumps to its entry point.
//
// usage: qoder-runelf <static-elf> [args...]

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
#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: %s <static-elf> [args...]\n", argv[0]);
        return 2;
    }
    const char *path = argv[1];
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) { perror(path); return 1; }
    Elf64_Ehdr eh;
    if (pread(fd, &eh, sizeof eh, 0) != (ssize_t)sizeof eh ||
        memcmp(eh.e_ident, ELFMAG, SELFMAG) != 0 ||
        eh.e_ident[EI_CLASS] != ELFCLASS64 ||
        eh.e_machine != EM_AARCH64 || eh.e_type != ET_EXEC ||
        eh.e_phnum < 1 || eh.e_phnum > 32 ||
        eh.e_phentsize != sizeof(Elf64_Phdr)) {
        fprintf(stderr, "qoder-runelf: %s is not a static ET_EXEC aarch64 ELF\n", path);
        close(fd);
        return 1;
    }
    int phnum = eh.e_phnum;
    Elf64_Phdr ph[32];
    if (pread(fd, ph, (size_t)phnum * sizeof(Elf64_Phdr), eh.e_phoff) !=
        (ssize_t)((size_t)phnum * sizeof(Elf64_Phdr))) {
        close(fd);
        return 1;
    }
    uintptr_t vmin = UINTPTR_MAX, vmax = 0, phdr_vaddr = 0;
    for (int i = 0; i < phnum; i++) {
        if (ph[i].p_type == PT_INTERP) {
            fprintf(stderr, "qoder-runelf: %s is dynamically linked (not supported here)\n", path);
            close(fd);
            return 1;
        }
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
        fprintf(stderr, "qoder-runelf: no loadable segments\n");
        close(fd);
        return 1;
    }
    void *base = mmap((void *)vmin, vmax - vmin, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (base == MAP_FAILED) {
        // older kernels lack MAP_FIXED_NOREPLACE
        base = mmap((void *)vmin, vmax - vmin, PROT_READ | PROT_WRITE,
                    MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    }
    if (base == MAP_FAILED) { perror("qoder-runelf: mmap"); close(fd); return 1; }
    for (int i = 0; i < phnum; i++) {
        if (ph[i].p_type != PT_LOAD || ph[i].p_filesz == 0) continue;
        if (pread(fd, (char *)ph[i].p_vaddr, ph[i].p_filesz, ph[i].p_offset) !=
            (ssize_t)ph[i].p_filesz) {
            close(fd);
            return 1;
        }
    }
    close(fd);
    for (int i = 0; i < phnum; i++) {
        if (ph[i].p_type != PT_LOAD) continue;
        int prot = 0;
        if (ph[i].p_flags & PF_R) prot |= PROT_READ;
        if (ph[i].p_flags & PF_W) prot |= PROT_WRITE;
        if (ph[i].p_flags & PF_X) prot |= PROT_EXEC;
        uintptr_t a = ph[i].p_vaddr & ~0xfffUL;
        uintptr_t b = (ph[i].p_vaddr + ph[i].p_memsz + 0xfffUL) & ~0xfffUL;
        if (mprotect((void *)a, b - a, prot) != 0) {
            perror("qoder-runelf: mprotect");
            return 1;
        }
    }

    int new_argc = argc - 1;
    char **new_argv = &argv[1];
    int envc = 0;
    while (environ[envc]) envc++;

    size_t stksz = 1 << 20;
    char *stk = mmap(NULL, stksz, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_STACK, -1, 0);
    if (stk == MAP_FAILED) { perror("qoder-runelf: stack"); return 1; }
    uintptr_t top = ((uintptr_t)(stk + stksz)) & ~15UL;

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
    ADDA(AT_PHDR, phdr_vaddr);
    ADDA(AT_PHENT, (unsigned long)sizeof(Elf64_Phdr));
    ADDA(AT_PHNUM, phnum);
    ADDA(AT_PAGESZ, 4096);
    ADDA(AT_ENTRY, (uintptr_t)eh.e_entry);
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

    qjump(sp, (void *)(uintptr_t)eh.e_entry);
    return 127;
}
