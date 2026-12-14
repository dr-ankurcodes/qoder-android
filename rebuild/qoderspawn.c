// qoderspawn.so - LD_PRELOAD-style shim (loaded into qodercli via musl
// --preload) that makes child-process execution work on Android 10+ devices
// where the kernel blocks execve() of app-data files (W^X, targetSdk >= 29,
// e.g. Play-store Termux).
//
// Strategy: call the real exec/spawn first (works on classic Termux). If the
// kernel refuses (EACCES / ENOEXEC, or ENOENT with a shebang whose interpreter
// path doesn't exist on Android), reroute through /system/bin/linker64 - the
// same trick termux-exec uses for Bionic processes:
//   * ET_DYN (PIE) target:      linker64 <target> [args...]
//   * static ET_EXEC target:    linker64 <bin/qoder-runelf> <target> [args...]
//     (e.g. qodercli's bundled ripgrep: static non-PIE)
//   * #! script: parse the shebang, map common interpreter paths
//     (/bin/x, /usr/bin/x -> $PREFIX/bin/x), run interpreter on the script.
//
// Freestanding musl-targeted C, built with:
//   clang --target=aarch64-linux-musl -O2 -fPIC -shared -nostdlib \
//         -fno-builtin -fno-stack-protector -o libqoderspawn.so qoderspawn.c

typedef unsigned long size_t;
typedef long ssize_t;
typedef unsigned short u16;
typedef unsigned int u32;

extern void *dlsym(void *, const char *);
extern int open(const char *, int, ...);
extern long read(int, void *, size_t);
extern long lseek(int, long, int);
extern int close(int);
extern void *malloc(size_t);
extern void free(void *);
extern size_t strlen(const char *);
extern int strcmp(const char *, const char *);
extern int strncmp(const char *, const char *, size_t);
extern void *memcpy(void *, const void *, size_t);
extern int snprintf(char *, size_t, const char *, ...);
extern char **environ;

#ifdef BIONIC_SHIM
extern int *__errno(void);
static int *my_errno(void) { return __errno(); }
#else
extern int *__errno_location(void);
static int *my_errno(void) { return __errno_location(); }
#endif

static const char *env_get(const char *key) {
    size_t kl = strlen(key);
    for (int i = 0; environ && environ[i]; i++) {
        if (!strncmp(environ[i], key, kl) && environ[i][kl] == '=')
            return environ[i] + kl + 1;
    }
    return 0;
}

#define RTLD_NEXT ((void *)-1L)
#define O_RDONLY 0
#define ENOENT 2
#define ENOEXEC 8
#define EACCES 13

#define LINKER "/system/bin/linker64"
#define MAX_PATH 1024

typedef int (*real_spawn_fn)(int *, const char *, const void *, const void *,
                             char *const[], char *const[]);
typedef int (*real_execve_fn)(const char *, char *const[], char *const[]);

static const char *strchr_p(const char *s, int c);

static void *sym(void **slot, const char *name) {
    if (!*slot) *slot = dlsym(RTLD_NEXT, name);
    return *slot;
}

static char *dup_str(const char *s) {
    size_t n = strlen(s) + 1;
    char *p = (char *)malloc(n);
    if (p) memcpy(p, s, n);
    return p;
}

static int path_exists(const char *p) {
    int fd = open(p, O_RDONLY);
    if (fd < 0) return 0;
    close(fd);
    return 1;
}

static const char *prefix_dir(void) {
    const char *p = env_get("PREFIX");
    return (p && *p) ? p : "/data/data/com.termux/files/usr";
}

static int read_head(const char *path, unsigned char *buf, int cap) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    long r = read(fd, buf, (size_t)cap);
    close(fd);
    return (int)r;
}

// map a shebang interpreter path that doesn't exist on Android into Termux's
static int resolve_interp(const char *in, char *out, size_t outsz) {
    if (path_exists(in)) {
        snprintf(out, outsz, "%s", in);
        return 1;
    }
    const char *pfx = prefix_dir();
    const char *rest = 0;
    if (!strncmp(in, "/usr/bin/", 9)) rest = in + 9;
    else if (!strncmp(in, "/bin/", 5)) rest = in + 5;
    else if (!strncmp(in, "/usr/local/bin/", 15)) rest = in + 15;
    if (rest) {
        snprintf(out, outsz, "%s/bin/%s", pfx, rest);
        if (path_exists(out)) return 1;
    }
    return 0;
}

// Build a "linker64 ..." argv.
//   prog      : the program the linker should run (path)
//   x1, x2    : optional fixed arguments placed after prog (e.g. shebang
//               interpreter optional-arg and script path)
//   orig      : caller's argv; orig[1..] become trailing args
//   use_runner: insert bin/qoder-runelf before prog
static char **make_plan(const char *prog, const char *x1, const char *x2,
                        char *const *orig, int use_runner) {
    int n = 0;
    while (orig && orig[n]) n++;
    char **out = (char **)malloc(sizeof(char *) * (size_t)(n + 6));
    if (!out) return 0;
    int k = 0;
    out[k++] = (char *)LINKER;
    if (use_runner) {
        char *rp = (char *)malloc(256);
        if (!rp) { free(out); return 0; }
        snprintf(rp, 256, "%s/lib/qoder-android/bin/qoder-runelf", prefix_dir());
        out[k++] = rp;
    }
    out[k++] = (char *)prog;
    if (x1) out[k++] = (char *)x1;
    if (x2) out[k++] = (char *)x2;
    for (int i = 1; i < n; i++) out[k++] = orig[i];
    out[k] = 0;
    return out;
}

// Decide how to run `path`. On success *out_argv is a malloc'd argv for
// invoking /system/bin/linker64 as a kernel-exec'able program.
// x1/x2 are extra fixed args that precede orig[1..] (used for scripts).
static int plan_for_file(const char *path, const char *x1, const char *x2,
                         char *const *orig, char ***out_argv, int depth) {
    unsigned char hdr[600];
    int n = read_head(path, hdr, (int)sizeof(hdr));
    if (n < 4) return -1;
    if (n >= 64 && hdr[0] == 0x7f && hdr[1] == 'E' && hdr[2] == 'L' && hdr[3] == 'F' &&
        hdr[4] == 2 /*ELFCLASS64*/) {
        u16 e_type = (u16)(hdr[16] | (hdr[17] << 8));
        if (e_type == 3) {                       // ET_DYN (PIE)
            *out_argv = make_plan(path, x1, x2, orig, 0);
            return (*out_argv) ? 0 : -1;
        }
        if (e_type == 2) {                       // ET_EXEC: static => runner
            unsigned long phoff = 0;
            for (int i = 0; i < 8; i++)
                phoff |= ((unsigned long)hdr[0x20 + i]) << (8 * i);
            u16 phent = (u16)(hdr[0x36] | (hdr[0x37] << 8));
            u16 phnum = (u16)(hdr[0x38] | (hdr[0x39] << 8));
            *out_argv = make_plan(path, x1, x2, orig, 1);
            return (*out_argv) ? 0 : -1;
        }
        return -1;
    }
    if (hdr[0] == '#' && hdr[1] == '!' && depth == 0) {
        // parse shebang: "#!" [space] interp [space arg][newline]
        int i = 2;
        while (i < n && (hdr[i] == ' ' || hdr[i] == '\t')) i++;
        char interp[256];
        int k = 0;
        while (i < n && hdr[i] != '\n' && hdr[i] != '\r' && hdr[i] != ' ' &&
               hdr[i] != '\t' && k < (int)sizeof(interp) - 1)
            interp[k++] = (char)hdr[i++];
        interp[k] = 0;
        if (!k) return -1;
        while (i < n && (hdr[i] == ' ' || hdr[i] == '\t')) i++;
        char optarg[256];
        int m = 0;
        while (i < n && hdr[i] != '\n' && hdr[i] != '\r' && m < (int)sizeof(optarg) - 1)
            optarg[m++] = (char)hdr[i++];
        while (m > 0 && (optarg[m - 1] == ' ' || optarg[m - 1] == '\t')) m--;
        optarg[m] = 0;

        char resolved[512];
        if (!resolve_interp(interp, resolved, sizeof resolved)) return -1;
        // interpreter argv: [interp, (optarg), script, orig args...]
        if (m > 0)
            return plan_for_file(resolved, optarg, path, orig, out_argv, 1);
        return plan_for_file(resolved, path, 0, orig, out_argv, 1);
    }
    return -1;
}


// True for a static non-PIE executable (ET_EXEC without PT_INTERP), e.g. the
// bundled ripgrep. These cannot go through termux-exec/linker64 (bionic's
// standalone loader rejects ET_EXEC) so they must be pre-routed via
// qoder-runelf instead of being handed to the next execve hook.
static int is_static_exec_elf(const char *path) {
    unsigned char hdr[64];
    if (read_head(path, hdr, 64) < 64) return 0;
    if (hdr[0] != 0x7f || hdr[1] != 'E' || hdr[2] != 'L' || hdr[3] != 'F' || hdr[4] != 2)
        return 0;
    if ((u16)(hdr[16] | (hdr[17] << 8)) != 2) return 0;   // need ET_EXEC
    unsigned long phoff = 0;
    for (int i = 0; i < 8; i++) phoff |= ((unsigned long)hdr[0x20 + i]) << (8 * i);
    u16 phent = (u16)(hdr[0x36] | (hdr[0x37] << 8));
    u16 phnum = (u16)(hdr[0x38] | (hdr[0x39] << 8));
    if (phent != 56 || phnum < 1 || phnum > 32) return 0;
    int fd = open(path, O_RDONLY);
    if (fd < 0) return 0;
    unsigned char ph[32 * 56];
    long want = (long)phnum * 56;
    if (lseek(fd, (long)phoff, 0) < 0) { close(fd); return 0; }
    long got = read(fd, ph, (size_t)want);
    close(fd);
    if (got < want) return 0;
    for (int i = 0; i < phnum; i++) {
        const unsigned char *e = ph + i * 56;
        u32 pt = (u32)(e[0] | (e[1] << 8) | (e[2] << 16) | ((u32)e[3] << 24));
        if (pt == 3) return 0;                            // has PT_INTERP: dynamic
    }
    return 1;
}

// Returns a linker64 argv for a static ET_EXEC target, else 0.
static char **plan_static_exec(const char *path, char *const *orig) {
    if (!is_static_exec_elf(path)) return 0;
    char **plan = 0;
    if (plan_for_file(path, 0, 0, orig, &plan, 0) != 0) return 0;
    return plan;
}

static int find_in_path(const char *file, char *const envp[], char *out, size_t outsz) {
    if (strchr_p(file, '/')) {
        snprintf(out, outsz, "%s", file);
        return path_exists(file);
    }
    const char *path = 0;
    if (envp) {
        for (int i = 0; envp[i]; i++) {
            if (!strncmp(envp[i], "PATH=", 5)) { path = envp[i] + 5; break; }
        }
    }
    if (!path) path = env_get("PATH");
    if (!path || !*path) return 0;
    const char *s = path;
    while (*s) {
        const char *colon = s;
        while (*colon && *colon != ':') colon++;
        size_t dl = (size_t)(colon - s);
        if (dl == 0) {
            snprintf(out, outsz, "./%s", file);
        } else if (dl + strlen(file) + 2 < outsz) {
            memcpy(out, s, dl);
            out[dl] = '/';
            memcpy(out + dl + 1, file, strlen(file) + 1);
        } else {
            out[0] = 0;
        }
        if (out[0] && path_exists(out)) return 1;
        s = (*colon) ? colon + 1 : colon;
    }
    return 0;
}

static int need_fallback_err(int err, const char *path) {
    if (err == EACCES || err == ENOEXEC) return 1;
    if (err == ENOENT && path_exists(path)) return 1;
    return 0;
}

static int try_respawn(real_spawn_fn real, int *pid, const char *target,
                       const void *fa, const void *attr,
                       char *const argv[], char *const envp[]) {
    char **plan = 0;
    if (plan_for_file(target, 0, 0, argv, &plan, 0) != 0 || !plan) return -1;
    int rc = real(pid, LINKER, fa, attr, plan, envp);
    free(plan);
    return rc;
}

int posix_spawn(int *pid, const char *path, const void *fa, const void *attr,
                char *const argv[], char *const envp[]) {
    static real_spawn_fn real = 0;
    sym((void **)&real, "posix_spawn");
    char **plan = plan_static_exec(path, argv);
    if (plan) {
        int rc = real(pid, LINKER, fa, attr, plan, envp);
        free(plan);
        return rc;
    }
    int rc = real(pid, path, fa, attr, argv, envp);
    if (need_fallback_err(rc, path)) {
        int rc2 = try_respawn(real, pid, path, fa, attr, argv, envp);
        if (rc2 == 0) return 0;
    }
    return rc;
}

int posix_spawnp(int *pid, const char *file, const void *fa, const void *attr,
                 char *const argv[], char *const envp[]) {
    static real_spawn_fn real = 0;
    sym((void **)&real, "posix_spawnp");
    if (!strchr_p(file, '/')) {
        char rp[MAX_PATH];
        if (find_in_path(file, envp, rp, sizeof rp) && is_static_exec_elf(rp)) {
            char **plan = plan_static_exec(rp, argv);
            if (plan) {
                int rc = real(pid, LINKER, fa, attr, plan, envp);
                free(plan);
                return rc;
            }
        }
    }
    int rc = real(pid, file, fa, attr, argv, envp);
    if (rc == EACCES || rc == ENOEXEC || rc == ENOENT) {
        char resolved[MAX_PATH];
        if (find_in_path(file, envp, resolved, sizeof resolved)) {
            int rc2 = try_respawn(real, pid, resolved, fa, attr, argv, envp);
            if (rc2 == 0) return 0;
        }
    }
    return rc;
}

int execve(const char *path, char *const argv[], char *const envp[]) {
    static real_execve_fn real = 0;
    sym((void **)&real, "execve");
    char **spe = plan_static_exec(path, argv);
    if (spe) {
        real(LINKER, spe, envp);
        free(spe);
        return -1;
    }
    real(path, argv, envp);
    int e = *my_errno();
    if (need_fallback_err(e, path)) {
        char **plan = 0;
        if (plan_for_file(path, 0, 0, argv, &plan, 0) == 0 && plan) {
            real(LINKER, plan, envp);
        }
    }
    *my_errno() = e;
    return -1;
}

int execv(const char *path, char *const argv[]) {
    return execve(path, argv, environ);
}

int execvpe(const char *file, char *const argv[], char *const envp[]) {
    if (strchr_p(file, '/')) return execve(file, argv, envp);
    char resolved[MAX_PATH];
    if (find_in_path(file, envp, resolved, sizeof resolved))
        return execve(resolved, argv, envp);
    *my_errno() = ENOENT;
    return -1;
}

int execvp(const char *file, char *const argv[]) {
    return execvpe(file, argv, environ);
}

// tiny strchr replacement (avoid pulling another symbol)
static const char *strchr_p(const char *s, int c) {
    while (*s) {
        if (*s == (char)c) return s;
        s++;
    }
    return (c == 0) ? s : 0;
}
