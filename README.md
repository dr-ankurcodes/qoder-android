# Qoder CLI for Android (arm64) — portable, no root, no proot, no npm/node

Bundle that runs Qoder CLI's official `linux-arm64-musl` build inside Termux on
any arm64 Android device — rooted or not, F-Droid/GitHub or Play-store Termux.

Tested matrix (all **verified in the real Termux UI**):

| Device | Android | Termux flavor | Root | Verified |
|---|---|---|---|---|
| Device A | 10 (SDK 29) | F-Droid 0.118.3 (targetSdk 28) | yes (unused by qoder) | install, TUI, `qoder`/`qodercli`, fetch 200, spawn probes, raw bundled `rg` in spawned shells (r6) |
| Device B | 14 (SDK 34) | Play googleplay.2026.10.09 (targetSdk 37) | no | install, TUI, `qoder`/`qodercli`, fetch 200, **real logged-in `qoder -p` session with Bash + Grep tools**, raw bundled `rg` works in spawned bash/mksh (r6) |
| Device C | 15 (SDK 35) | Play googleplay.2026.10.09 (targetSdk 37) | no | install, TUI, `qoder`/`qodercli`, fetch 200, child-spawn, **real logged-in `qoder -p` session with Bash + Grep tools**, raw bundled `rg` in spawned shells (r6), RSS/CPU measured |

Bundle pins **qodercli 1.1.111**. (Upstream latest at test time was 1.1.112.)
Artifacts in this folder are revision **r6** (see `rebuild/REV`).

## Artifacts

```
qodercli-android-aarch64.run         single file (~92 MB) — self-extracting installer + launcher
qoder-android-bundle-aarch64.tar.gz  bundle: install.sh + payload.tar.gz (offline install)
rebuild/                             everything needed to rebuild for a newer qodercli release
  update-release.sh                  one-command release fetcher + builder
  patch-loader.py                    loader byte-patcher (pattern-based, verified reproduces shipped loader)
  build-dist.py                      packager: pkg/ -> .run (16KB header + tar.gz) + bundle
  qoder-wrapper.sh                   launcher script (embedded into artifacts)
  qoder-dns.c / qoder-dns.bin        DNS daemon (Bionic, version-independent)
  qoder-exec.c / qoder-exec.bin      W^X trampoline (Bionic, version-independent)
  qoder-runelf.c / qoder-runelf.bin  static-ET_EXEC runner, for bundled rg (Bionic)
  qoderspawn.c / libqoderspawn.bin   musl preload shim: exec/spawn fallback via linker64
  libqoderspawn-bionic.bin           same shim built for Bionic (loaded into child shells)
  REV                                revision counter (baked into payload marker)
```

## Install (new non-rooted device)

1. Install **Termux** (F-Droid/GitHub recommended; Play build also works).
2. Put `qodercli-android-aarch64.run` on the phone:
   `adb push qodercli-android-aarch64.run /sdcard/Download/` (or any transfer, or `curl` inside Termux).
3. In Termux:
   ```sh
   termux-setup-storage        # accept storage / "All files access" prompt (needed to read /sdcard)
   cp /sdcard/Download/qodercli-android-aarch64.run ~/
   bash ~/qodercli-android-aarch64.run --version
   ```
   First run extracts (~10–20 s) into `$PREFIX/lib/qoder-android`, installs
   `$PREFIX/bin/qoder` (+ `qodercli` symlink), prints `1.1.111`. Delete the `.run` afterwards.
4. Run:
   ```sh
   qoder            # TUI; first run walks through /login
   qoder -p "..."   # non-interactive
   qodercli ...     # same binary; $PREFIX/bin/qodercli is a symlink to $PREFIX/bin/qoder
   ```
Bundle variant: unpack the `.tar.gz`, run `bash ./install.sh` inside the unpacked directory.

**Updates**: run a newer `.run` the same way (marker `.payload-<version>-r<rev>` triggers re-extraction).
**Uninstall**: `rm -rf $PREFIX/lib/qoder-android $PREFIX/bin/qoder $PREFIX/bin/qodercli ~/.qoder`.

Not supported: `qoder update` (it would install a glibc build). Upstream auto-update stays inert
(no official install marker present).

## Runtime layout & process model

```
$PREFIX/bin/qoder                     bash launcher (installed by .run/install.sh)
$PREFIX/bin/qodercli -> qoder
$PREFIX/lib/qoder-android/
  qodercli                            official linux/arm64-musl Bun binary (patchelf'd interp RUNPATH)
  runtime/ld-musl-aarch64.so.1        Alpine musl 1.2.5 ld.so, 3 byte patches (below)
  runtime/libc.musl-aarch64.so.1 -> ld-musl-aarch64.so.1
  runtime/libstdc++.so.6(.0.32), libgcc_s.so.1   Alpine 3.20 arm64
  bin/qoder-exec                      Bionic trampoline: maps the loader & jumps to its entry
  bin/qoder-runelf                    Bionic runner for static non-PIE ELFs (bundled rg)
  bin/qoder-dns                       Bionic DNS daemon (127.0.0.1:5333)
  runtime/libqoderspawn.so            musl preload shim (exec/spawn W^X fallback, CLI process)
  runtime/libqoderspawn-bionic.so     same shim, Bionic build -> prepended to child LD_PRELOAD
  etc/resolv.conf                     user-editable: "nameserver 127.0.0.1"
  .payload-<version>-r<rev>           extraction marker
```

What runs when you start a session:

| Process | Identity | RSS (measured) | CPU | Lifetime |
|---|---|---|---|---|
| `qoder-exec` (name) | ONE process: trampoline `exec`s→ jumps into musl loader → loads `qodercli` (the official Bun binary). No extra process. | ~229 MB idle TUI (its own JSC heap; unchanged official binary) | 0 ticks / 5 s idle | your session |
| `qoder-dns` | unprivileged DNS daemon, single-threaded `poll()` loop | ~2.5–4 MB | 0 ticks / 5 s idle | spawned per `qoder` launch; exits ~30 s after the last session that used it ends; concurrent sessions share it via bind-probe |
| wrapper `bash` | transient (execs away) | – | – | < 1 s |
| `qoder-runelf` | transient helper when a tool spawns the bundled static `rg` (Glob/Grep) | ~a few MB | negligible | ms–s, exits with `rg` |

- `libqoderspawn.so` (the exec/spawn shim) is loaded inside the main process
  (`ld-musl --preload`), not a process of its own; `qoder-exec` likewise
  replaced itself with the CLI (one process). Child shells/rg appear only
  while a tool runs them.
- Measured r6 overhead (Device B, TUI idle): main process (`qoder-exec` comm)
  232 MB RSS — the official Bun binary's own heap; `qoder-dns` 2.5 MB (up to
  ~4 MB on Device C); musl shim inside the main process 20 kB; the Bionic shim
  in each spawned child shell ~16 kB (file 12 kB; a `bash` child itself is
  ~4.7 MB, as any bash is); `qoder-runelf` is not a second process — the
  runner process maps `rg` and jumps into it. So the bundle adds ≈ a few MB
  (DNS daemon) + tens of kB of shim pages, nothing per-tool that persists.
- Measured CPU (r6): daemon 0 ticks while idle; 12 uncached DNS lookups cost
  40 ms total daemon CPU (sys; ~3 ms each, cached lookups ≈ 0); shim work is a
  64-byte ELF-header read per spawn plus delegation (µs), `qoder-runelf` maps
  `rg` once (~ms) then the same machine code runs natively; `qoder --version`
  startup is ~1.5 s user+sys — that is the official Bun binary's own init.
- The official musl build is a *dynamic* executable: on any Linux host it also
  needs musl libc + libstdc++ + libgcc. The bundle simply ships those same libs.
  So steady-state memory/CPU ≈ official binary + ~3–4 MB for the daemon.
- Bounded resources: DNS cache is 64 entries (60 s TTL); each uncached lookup
  forks a short-lived helper child that is reaped (`SIGCHLD` ignored); nothing
  grows over a long session. After a session ends the daemon self-exits
  (verified: no `qoder` processes remain ~35 s after quit).
- Caveats: the daemon is single-threaded, so a sick network can serialize
  lookups (each is bounded: 0.8 s netd guard + up to 3×0.7 s UDP fallback).
  On Android 12+ OEM phantom-process killers may kill the daemon mid-session;
  DNS errors then persist until the next `qoder` start re-spawns it (fallback
  UDP servers are also tried from inside the daemon while it lives).

## How it works — every piece and every gotcha

### 1. Why the musl build + Alpine libs

The official `linux-arm64` build links glibc (`/lib/ld-linux-aarch64.so.1`) and
cannot run on Bionic. The manifest also ships `linux-arm64-musl`:
it needs `/lib/ld-musl-aarch64.so.1` (Alpine's musl loader, which doubles as
libc), plus `libstdc++.so.6` and `libgcc_s.so.1`. All three are bundled in
`runtime/` and supplied explicitly with `ld-musl --library-path`.

### 2. The three loader byte patches (`patch-loader.py`)

All length-preserving, applied to Alpine `musl-1.2.5-r4` arm64
(`ld-musl-aarch64.so.1`, 723408 bytes):

1. **`/etc/resolv.conf` → `/proc/self/fd/3`** (string at file offset 0x9f598).
   Android has no `/etc/resolv.conf` (`/etc` → `/system/etc`, read-only) and a
   non-root app cannot create one. The wrapper opens a real config file on
   fd 3 before exec; musl `fopen("/proc/self/fd/3")` re-opens it fine.
2. **DNS port 53 → 5333** in the resolver's server-address setup:
   `mov wN, #0x35` (word `0x528006a0|Rd`) followed by `BL htons` — there are
   exactly two sites (IPv4/IPv6), offsets 0x44d40 and 0x44d88, patched to
   `mov wN, #0x14d5` (word `0x52829aa0|Rd`). Needed because Android sets
   `net.ipv4.ip_unprivileged_port_start=1024` (binding 53 fails EACCES).
   `patch-loader.py` finds the sites structurally via `.dynsym` `htons` and BL
   targets, so it survives offset shifts in another musl build (it aborts if
   the count is not exactly 2).
3. **`LD_PRELOAD` → `XD_PRELOAD`** (string at file offset 0x9fd18).
   Termux exports `LD_PRELOAD=$PREFIX/lib/libtermux-exec*.so` (a Bionic lib).
   musl must not try to dlopen it (relocation-error spam, and a wasted load).
   Renaming the *looked-up env var* makes musl ignore it while the real
   `LD_PRELOAD` stays in the environment for children — critical on Play-store
   Termux, where children (e.g. the CLI's Bash tool) need termux-exec to exec
   Termux binaries at all (see §5).

`patch-loader.py` output on the pristine Alpine loader is byte-identical to the
shipped `runtime/ld-musl-aarch64.so.1` (verified with `cmp`).

`qodercli` itself is patched with patchelf only for robustness:
`--set-interpreter $PREFIX/lib/qoder-android/runtime/ld-musl-aarch64.so.1`
and `--set-rpath '$ORIGIN/runtime'` (only matters if something re-execs the
binary directly; the wrapper always goes through the trampoline).

### 3. DNS: `qoder-dns` daemon (`qoder-dns.c`)

musl resolves by sending normal DNS wire queries to `nameserver 127.0.0.1`
(port 5333 thanks to patch 2), i.e. to this daemon:

- Parses A(1)/AAAA(28)/IN queries, answers with A/AAAA records (TTL 60).
- **First attempts Android's own resolver**: a forked child calls Bionic
  `getaddrinfo()` → netd → honours per-network DNS, VPN, Private DNS. Parent
  waits max 800 ms (`NETD_GUARD_MS`), then SIGKILLs the child if stuck.
  The child reports status: `1`=answers, `0`=resolver succeeded with zero
  records (**definitive empty**, negative-cached, NOERROR/0 answers),
  `-1`=resolver **error** → fall through to UDP fallback (an earlier bug
  treated errors as definitive-empty; fixed in r3).
- **UDP fallback**: queries in order: router gateway from `/proc/net/route`
  (readable on some devices), `$QODER_DNS_FALLBACK` (comma list), then
  `1.1.1.1`, `8.8.8.8`, `9.9.9.9`; 700 ms timeout each, stops on first
  answer. `NOERROR` with zero records or NXDOMAIN = definitive (negative cache).
  Parses ANSWER + ADDITIONAL sections (CNAME + A/AAAA layouts).
- **Cache**: 64 entries, 60 s TTL (positive and negative), per process.
- **Lifecycle**: binds 127.0.0.1:5333; if `EADDRINUSE`, probes the existing
  instance (localhost A query) and exits 0 if healthy. `prctl(PDEATHSIG,
  SIGTERM)`: on parent death it keeps serving while queries keep arriving,
  then exits after 30 s idle. Single-threaded on purpose.
- **Test/debug flags**: `--port N`, `--pidfile P`, `--probe`,
  `--test-resolve host` (netd+UDP), `--test-udp host` (UDP only),
  `--test-client host` (what musl does), env `QODER_DNS_LOG=file` logs each
  query path, `QODER_DNS_FALLBACK=ip,ip`.

If you change the port, change it in all three places: `patch-loader.py
--port N`, `qoder-dns.c` `DEF_PORT` (+ rebuild `.bin`), and the wrapper's
`--port 5333` probe.

### 4. The W^X problem and `qoder-exec` trampoline (`qoder-exec.c`)

Android 10+ apps targeting SDK ≥ 29 run under W^X: the kernel refuses
`execve()` of files in app-writable data (`EACCES`). Play-store Termux
(targetSdk 37) works around this with **termux-exec**: an `LD_PRELOAD` library
that intercepts `execve()` and re-executes through `/system/bin/linker64
<program>`, which bionic's linker accepts. That works for Android ELFs, not
for our musl loader:

- `execve(ld-musl)` directly from a Termux shell → intercepted by termux-exec
  → `linker64 ld-musl …` → bionic linker rejects it:
  `Could not find a PHDR: broken executable?` (musl's loader is a bare ET_DYN
  with no `PT_PHDR`).
- Patching a `PT_PHDR` header into the loader gets past bionic's header check
  (replace the PT_NOTE entry, swap it first) but bionic linker then treats it
  as an Android executable and aborts/segfaults (DT_INIT/auxv semantics don't
  match a musl ldso). **Dead end — do not retry.**
- Unsetting `LD_PRELOAD` to bypass termux-exec gives plain kernel `EACCES`.

**Solution**: a tiny normal Android ELF (`bin/qoder-exec`, built with Termux
clang against Bionic, ~9.6 KB). Normal ELFs exec fine on all Termux flavors
(kernel allows it on F-Droid targetSdk 28; on Play, termux-exec's linker64
redirect handles it). It then does in-process what the kernel would do for
musl's loader:

1. `mmap`s the loader's `PT_LOAD` segments from `$RT/runtime/ld-musl-aarch64.so.1`,
   copies file data, `mprotect`s per segment flags.
2. Builds a kernel-style initial stack on a fresh `mmap`: `argc/argv/envp` and
   an auxv crafted for musl 1.2.5's `__dls3` **"ldso invoked as command"** mode
   (from `ldso/dlstart.c`, `dynlink.c` in musl; see `arch/aarch64/crt_arch.h`):
   - `AT_PHDR` = the loader's own mapped phdr address. musl compares
     `aux[AT_PHDR] != ldso.phdr`: equality ⇒ "ldso is the main program" ⇒
     treats `argv` as `ld-musl [opts] program [args]` (our argv is exactly
     `ld-musl --library-path DIR qodercli args…`) — this is what makes the CLI
     mode trigger.
   - **no `AT_BASE`**: so `_dlstart_c` computes its own base from
     `&_DYNAMIC − PT_DYNAMIC.p_vaddr` (searches the phdrs at AT_PHDR).
   - `AT_PHENT`, `AT_PHNUM`, `AT_PAGESZ`, `AT_ENTRY`, `AT_CLKTCK(100)`,
     `AT_HWCAP`, `AT_HWCAP2`, `AT_SYSINFO_EHDR` (Android vDSO — musl uses it
     for clock_gettime), `AT_RANDOM`, `AT_PLATFORM("aarch64")`,
     `AT_EXECFN`, `AT_MINSIGSTKSZ` (if present).
   - `AT_UID/EUID/GID/EGID` **all present and equal**: musl's
     `libc.secure = ((aux[0]&0x7800)!=0x7800 || uid!=euid || …)`; missing any
     of the four marks the process secure, which disables env handling.
   - `aux[0]` is a present-tag bitmask in musl's `decode_vec`; vector ends
     with `{0,0}`.
3. `mov sp, new_sp; br entry` (loader entry reads `sp` itself; x0/x1 are set
   by its prologue). From here on it is exactly the stock musl startup.

The process keeps the name `qoder-exec` (comm), which is expected.

### 5. Environment / `LD_PRELOAD` policy (r4 fix)

The wrapper does **not** unset `LD_PRELOAD`/`LD_LIBRARY_PATH` anymore:
- musl ignores `LD_PRELOAD` thanks to loader patch 3 (env var renamed to
  `XD_PRELOAD`), and `--library-path` on the command line overrides
  `LD_LIBRARY_PATH` anyway.
- Keeping `LD_PRELOAD` in the environment matters for **children**: on
  Play-store Termux, when `qodercli` spawns a shell/tool (the CLI's Bash
  tool), the child needs termux-exec loaded to exec Termux binaries under W^X
  (`bash -c 'ls'` from a spawned shell: r3 failed with `bash: Permission
  denied` rc=126; r4 prints CHILD-OK).

### 6. Child processes on W^X devices: `qoderspawn.so` + `qoder-runelf`

On Play-store Termux, **any** app-data ELF that qodercli spawns directly fails
with `EACCES` (the kernel blocks execve of app-writable data; only processes
that carry termux-exec — interactive shells — can redirect). This breaks the
model's tools: the Bash tool (spawns `bash`), Monitor (shell runner), and
Glob/Grep, which posix_spawn qodercli's extracted helper
`$PREFIX/tmp/qodercli-natives-<ver>/vendor/ripgrep/arm64-linux/rg`.
(Bun reports these as `EACCES: permission denied, posix_spawn '<path>'`.)

Note the earlier `spawn.mjs` probe (spawning via `/system/bin/sh -c "bash …"`)
does **not** catch this: `/system/bin/sh` is a system binary (always exec'able)
and it inherits termux-exec from the env, so it hides the problem.

Fix, two pieces loaded with the CLI (musl side):

1. **`runtime/libqoderspawn.so`** — freestanding musl preload shim, loaded via
   `ld-musl --preload libqoderspawn.so` (active only inside the musl qodercli
   process; Bionic children are unaffected and use termux-exec as usual). It interposes `posix_spawn`,
   `posix_spawnp`, `execve`, `execv`, `execvp`, `execvpe`:
   - calls the real function first (classic Termux: succeeds, shim invisible);
   - on `EACCES`/`ENOEXEC` (or `ENOENT` for a script whose `#!` interpreter is
     missing on Android) it reroutes through **`/system/bin/linker64`**, the
     same primitive termux-exec uses for Bionic processes:
     - ELF `ET_DYN` (PIE, e.g. bash/sh/ls): `linker64 <target> [args…]`
       (bionic's standalone mode shifts argv, so the child sees the proper
       `argv[0]`; verified on device);
     - ELF `ET_EXEC` static (bundled `rg` — ripgrep 15 is statically linked,
       non-PIE, bionic's linker64 rejects it: `unexpected e_type: 2`):
       `linker64 <bin/qoder-runelf> <target> [args…]`;
     - `#!` scripts: parse the shebang, map `/bin/x` & `/usr/bin/x` →
       `$PREFIX/bin/x` if the literal interpreter path doesn't exist, then run
       the interpreter on the script as above.
   - `posix_spawnp`/`execvp` fallbacks resolve the name against PATH first.
2. **`bin/qoder-runelf`** — normal Android ELF (executable through linker64),
   maps a static `ET_EXEC` at its fixed `PT_LOAD` vaddrs, copies segments,
   builds a kernel-style stack/auxv (`AT_PHDR`, `AT_ENTRY`, `AT_HWCAP`,
   `AT_SYSINFO_EHDR`, `AT_RANDOM`, `AT_UID/EUID/GID/EGID`, …) and jumps to
   `e_entry`. (Same technique as `qoder-exec`, but no loader indirection.)

Validated on Android 14/15 Play-Termux as the real app user: spawned `bash`,
`rg --version`, a `#!` script and PATH-resolved `bash` all succeed, and a real
logged-in `qoder -p` session returned `Bash output: <echo>` and
`Grep output: 2:echo shebang-ok`.

**r6 — shim also in spawned shells.** Tools that are themselves shell commands
(e.g. an agent running the bundled `rg` *from inside* the Bash tool:
`$TMPDIR/qodercli-natives-.../vendor/ripgrep/arm64-linux/rg …`) are executed
by `bash`, whose exec path goes through termux-exec (which hands ET_EXEC static
binaries to linker64 -> `unexpected e_type: 2`). Fix: the same `qoderspawn.c`
is also built against Bionic (`libqoderspawn-bionic.so`, with `-DBIONIC_SHIM`
for bionic's `__errno`), and the wrapper **prepends it to `LD_PRELOAD`** so all
Bionic children of qodercli load it *before* termux-exec. Its execve/posix_spawn
then pre-route static `ET_EXEC` targets via `linker64 qoder-runelf` before
delegating everything else through `dlsym(RTLD_NEXT)` (termux-exec or libc).
The musl qodercli process ignores `LD_PRELOAD` (patched loader reads
`XD_PRELOAD`), so this only affects children; the user's own interactive Termux
shell is untouched (it still has no `rg` on PATH — `pkg install ripgrep` if you
want a general-purpose `rg` command). Verified on all three devices: raw bundled
`rg` from spawned `bash` and `/system/bin/sh` prints `ripgrep 15.0.0`.

### 7. Wrapper (`qoder-wrapper.sh`)

```sh
P="${PREFIX:-/data/data/com.termux/files/usr}"; RT="$P/lib/qoder-android"
mkdir -p "$RT/etc"; [ -f "$RT/etc/resolv.conf" ] || echo "nameserver 127.0.0.1" > "$RT/etc/resolv.conf"
"$RT/bin/qoder-dns" >/dev/null 2>&1 &                 # start daemon; exits if one is healthy
loop up to 20×50ms: "$RT/bin/qoder-dns" --probe --port 5333 && break
# children are Bionic: prepend the bionic shim (musl itself reads XD_PRELOAD)
export LD_PRELOAD="$RT/runtime/libqoderspawn-bionic.so${LD_PRELOAD:+:$LD_PRELOAD}"
exec 3< "$RT/etc/resolv.conf"                          # fd 3 = what patched musl opens
exec "$RT/bin/qoder-exec" "$RT/runtime/ld-musl-aarch64.so.1" --library-path "$RT/runtime" \
  --preload libqoderspawn.so "$RT/qodercli" "$@"
```
(`qoder-exec` is exec'd by bash; the bash `exec` chain keeps fd 3 open
because it is not CLOEXEC; the trampoline jump keeps everything.)

### 8. Provisioning gotchas (only relevant when pushing files via adb/root)

- **Never place app files into `/data/data/com.termux/...` from adb/root** if
  the app will use them as a normal (non-root) user: files created in the
  magisk/root SELinux domain lack the app's MLS categories
  (`u:object_r:app_data_file:s0` instead of `…:s0:c150,c256,c512,c768`).
  Regular files may still be readable, but **symlinks** (`libstdc++.so.6`,
  `qodercli`) cannot be followed (`readlink: Permission denied`) and show up as
  missing libs (`Error relocating qodercli: _ZNSt18condition_variable…`), and
  root-owned symlinks can't even be replaced from the app (`tar: Cannot create
  symlink … File exists`). Install **from inside Termux** — the `.run`/install
  script creates everything with correct labels. If polluted, `su -c 'rm -rf
  $PREFIX/lib/qoder-android $PREFIX/bin/qoder $PREFIX/bin/qodercli'` then
  re-run the `.run` in Termux.
- **Storage permission to read `/sdcard/Download`**: Play Termux wants
  "All files access" (`MANAGE_EXTERNAL_STORAGE`, via `termux-setup-storage`);
  F-Droid Termux wants READ/WRITE_EXTERNAL_STORAGE. Equivalent adb commands:
  `adb shell appops set com.termux MANAGE_EXTERNAL_STORAGE allow` (Play) /
  `adb shell pm grant com.termux android.permission.READ_EXTERNAL_STORAGE` (F-Droid).
- **Old Qoder installs**: a previous Qoder installer may have left a
  dispatcher at `~/.qoder/entry/qoder` plus a `QODER_DISPATCHER_PATH` block in
  `~/.bashrc`/`~/.profile` that puts it first in PATH (it prints "Qoder IDE is
  not installed" for some args). Remove the PATH block + `~/.qoder/entry`
  (and `~/.qoderwake` if present) or call `qodercli`.
- Android 12+ phantom-process killer: keep the Termux session in the
  foreground while using the TUI.

### 9. Dead ends (don't redo)

- `LD_PRELOAD` getaddrinfo shim (raw UDP DNS in a fork/daemon): worked, but
  Bun's DNS worker threads segfaulted sporadically on the Android 10 kernel;
  abandoned for the native-resolver + localhost-daemon design.
- `su` + private mount namespace to fake `/etc` (bind `resolv.conf`): works
  but needs root; superseded by fd-3 + daemon.
- `PT_PHDR`-patched loader via bionic `linker64` (see §4).
- Binding port 53 unprivileged: blocked by `ip_unprivileged_port_start=1024`.
- `linux-arm64` glibc build: won't run on Bionic at all.

## Rebuilding for a new qodercli release

Everything is scripted; run on any Linux/macOS with `python3`, `curl`, `tar`,
`sha256sum`, and `patchelf` (static build:
`https://github.com/NixOS/patchelf/releases/download/0.18.0/patchelf-0.18.0-x86_64.tar.gz`):

```sh
cd rebuild/
PATCHELF=/path/to/patchelf ./update-release.sh            # latest from manifest
PATCHELF=/path/to/patchelf ./update-release.sh v1.2.3     # or a specific version
# -> ../qodercli-android-aarch64.run and ../qoder-android-bundle-aarch64.tar.gz
```

What the script does (manual equivalent, all steps verified):

1. `curl -fsSL https://qoder-ide.oss-accelerate.aliyuncs.com/qodercli/channels/manifest.json`
   → `latest`, and the entry with `"os":"linux"` + `"arch":"arm64-musl"`
   → `url` + `sha256` (for a specific version:
   `.../qodercli/channels/<version>/manifest.json`). Download, verify sha256,
   `tar xzf` → `qodercli`. (Pinned build 1.1.111 sha256
   `a3aa561c5fc4b0fbd1fe4482056290020a13d38c16800bd186233d45a14f09a4`.)
2. Alpine 3.20 arm64 runtime (stable URLs; these exact packages are the ones
   the loader patches were validated on):
   - `https://dl-cdn.alpinelinux.org/alpine/v3.20/main/aarch64/musl-1.2.5-r4.apk`
     sha256 `71d53cd568d014bf71fa3f76819ddcd68d4f2ec5d9e9203e8ad4dd44667b9e9f`
   - `…/libstdc%2B%2B-13.2.1_git20240309-r1.apk`
     sha256 `ee68ab3af02350f2135b6c0de393a55be88fbb20171e6182cdda6517c38b60a0`
   - `…/libgcc-13.2.1_git20240309-r1.apk`
     sha256 `0d6aabf922c91c8bfc62cf625366a6669d67048c3a4fef2318a1246f152de2c0`
   Their `.apk`s are gzip tars (`tar xzf` works; `APK-TOOLS` header warnings are
   harmless). Files used: `lib/ld-musl-aarch64.so.1`,
   `usr/lib/libstdc++.so.6.0.32`, `usr/lib/libgcc_s.so.1`.
3. `python3 patch-loader.py <pristine ld-musl-aarch64.so.1> <out>` — must print
   the resolv.conf offset, **2** port sites, LD_PRELOAD offset; non-zero exit
   otherwise. (Verified: output is byte-identical to the shipped loader.)
   If Alpine ever ships a different musl build and the port-site count differs,
   pin/use the v3.20 APK above, or locate the `htons(53)` call sites manually
   (pattern: `mov wN,#0x35` + `BL htons` inside `__res_msend`).
4. `patchelf --set-interpreter /data/data/com.termux/files/usr/lib/qoder-android/runtime/ld-musl-aarch64.so.1 --set-rpath '$ORIGIN/runtime' qodercli`
5. The device helpers are version-independent and reused as prebuilt `.bin`
   files: `qoder-dns`, `qoder-exec`, `qoder-runelf` (Bionic: rebuild on any
   arm64 Android with Termux + `clang`: `clang -O2 -o out file.c`) and the two
   qoderspawn builds from the same source:
   `clang --target=aarch64-linux-musl -O2 -fPIC -shared -nostdlib -fno-builtin
   -fno-stack-protector -o libqoderspawn.so qoderspawn.c` (musl) and
   `clang -O2 -fPIC -shared -DBIONIC_SHIM -o libqoderspawn-bionic.so qoderspawn.c`.
6. Stage + build (`build-dist.py` does): payload tar.gz with
   `VERSION, REV, qodercli, bin/{qoder-dns,qoder-exec,qoder-runelf},
   runtime/{ld-musl…, libc.musl… symlink, libstdc++.so.6 symlink+.0.32,
   libgcc_s.so.1, libqoderspawn.so, libqoderspawn-bionic.so}`; header
   script padded to exactly 16384 bytes with the payload appended from byte
   16385 (`tail -c +16385 "$0" | tar xzf - -C "$RT"`); marker
   `.payload-<VERSION>-r<REV>`; wrapper written from `qoder-wrapper.sh`;
   bundle = `install.sh` + `payload.tar.gz`.

### Post-build verification checklist (on a device, from Termux)

```sh
# install via UI (see top) then:
qoder --version && qodercli --version        # both print the version
qoder                                        # TUI renders; exit via 2/Esc
# network probe (save as dt.mjs anywhere readable, e.g. /sdcard/Download):
BUN_BE_BUN=1 qoder /sdcard/Download/dt.mjs   # expect fetch-ok: 200 + fetch2-ok: 200
# child-process exec (Play-Termux W^X check) - direct spawns, not via /system/bin/sh:
BUN_BE_BUN=1 qoder /sdcard/Download/spawn3.mjs
# expect rc 0 for: bash (direct-bash-ok), rg (ripgrep version), shebang
# (shebang-ok), spawnp-bash (via-path-bash-ok); ls runs (rc 2 EACCES on /data is normal)
# raw bundled rg from a spawned shell (r6):
BUN_BE_BUN=1 qoder /sdcard/Download/spawn4.mjs
# expect rc 0 + "ripgrep 15.0.0" for bash-raw-rg and sys-sh-raw-rg
# real CLI check (needs a logged-in device):
qoder -p --dangerously-skip-permissions Use Bash to run echo ok-123 and Grep for
#   <pattern> in <file>; reply with both raw outputs
```
with `dt.mjs`:
```js
for (const u of ["https://qoder-ide.oss-accelerate.aliyuncs.com/qodercli/channels/manifest.json","https://example.com/"]) {
  try { const r = await fetch(u, {signal: AbortSignal.timeout(20000)}); console.log("fetch-ok:", r.status); }
  catch (e) { console.log("fetch err:", e.message); }
}
process.exit(0);
```
and `spawn3.mjs`:
```js
function t(args, label) {
  try {
    const r = Bun.spawnSync(args);
    console.log(label + " rc:", r.exitCode, "| out:", JSON.stringify(r.stdout.toString().trim().slice(0,70)), "| err:", JSON.stringify(r.stderr.toString().trim().slice(0,120)));
  } catch (e) { console.log(label + " THROW:", e.message.slice(0,140)); }
}
const P = "/data/data/com.termux/files/usr";
t([P + "/bin/bash", "-c", "echo direct-bash-ok"], "bash");
t([P + "/bin/ls", "/data"], "ls");
t([P + "/tmp/qodercli-natives-v1.1.111-unknown/vendor/ripgrep/arm64-linux/rg", "--version"], "rg");
await Bun.write(P + "/../home/sb2.sh", "#!/data/data/com.termux/files/usr/bin/bash\necho shebang-ok\n");
t(["/data/data/com.termux/files/home/sb2.sh"], "shebang");
t(["bash", "-c", "echo via-path-bash-ok"], "spawnp-bash");
```
and `spawn4.mjs` (raw bundled rg from a spawned shell — r6):
```js
const P = "/data/data/com.termux/files/usr";
const rg = P + "/tmp/qodercli-natives-v1.1.111-unknown/vendor/ripgrep/arm64-linux/rg";
function t(args, label) {
  try { const r = Bun.spawnSync(args);
    console.log(label + " rc:", r.exitCode, "| out:", JSON.stringify(r.stdout.toString().trim().slice(0,70)), "| err:", JSON.stringify(r.stderr.toString().trim().slice(0,120)));
  } catch (e) { console.log(label + " THROW:", e.message.slice(0,140)); }
}
t([P + "/bin/bash", "-c", rg + " --version"], "bash-raw-rg");
t([P + "/bin/bash", "-c", "echo hello-from-bash2; ls " + P + "/bin/bash >/dev/null && echo ls-ok"], "bash-basic");
t(["/system/bin/sh", "-c", "echo mksh-ok; " + rg + " --version | head -1"], "sys-sh-raw-rg");
```
(`BUN_BE_BUN=1` makes the compiled Bun binary act as a plain `bun` runtime —
handy for these probes; not needed for normal use.)

Troubleshooting: `QODER_DNS_LOG=$PREFIX/tmp/dns.log qoder …` then read the log;
`$RT/bin/qoder-dns --test-resolve example.com`; `$RT/etc/resolv.conf` is user-editable
(`nameserver …`); `QODER_DNS_FALLBACK="192.168.0.1,1.1.1.1"`.

## Environment notes you may see in agent self-checks (normal, not bugs)

When a model runs its own environment check inside a qoder session it may
report some of these — they are expected Android/Termux facts, not bundle
faults:

- **No `node` / `npm` / `npx` on PATH**: Termux does not ship Node; the
  "Node vX" a CLI header reports is the Node-compat version of the **runtime
  embedded in qodercli (Bun)**. Install Node in Termux if needed:
  `pkg install nodejs` (native Bionic build, works fine alongside this bundle).
  The embedded Bun can also run JS/TS directly: `BUN_BE_BUN=1 qoder script.ts`.
- **`/tmp` is not writable / "read-only"**: Android has no app-writable `/tmp`
  (`/` is read-only for apps). Use `$TMPDIR` (`$PREFIX/tmp`), which Termux sets
  and which qodercli itself uses (its extracted helpers live in
  `$TMPDIR/qodercli-natives-...`).
- **`rg` as a plain shell command**: `rg` is not on PATH in Termux unless you
  `pkg install ripgrep`. qodercli's Grep/Glob tools use the bundled static
  ripgrep from `$TMPDIR/qodercli-natives-.../vendor/ripgrep/arm64-linux/rg`.
  Since r6 that bundled binary also works when invoked by full path from inside
  qoder-spawned shells (bash/`/system/bin/sh`); before r6 raw shell invocation
  died with `has unexpected e_type: 2` (static non-PIE binary + termux-exec).
  The user's own terminal shell is not modified by the wrapper.

## Limitations

- arm64 only (Qoder ships no 32-bit build), Termux (any flavor that sets `$PREFIX`), Android 7+.
- The interactive login flow was not driven by the test automation, but real
  logged-in `qoder -p` sessions were used on Android 14/15 (Bash + Grep tools
  verified working). TUI up to the login screen, network, DNS, spawn paths and
  the shim/runner were verified.
- `qoder update` unsupported; `~/.qoder` is created by the CLI on first run.
- `qoder-dns` is single-threaded (see caveats above).
