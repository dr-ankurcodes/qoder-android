#!/usr/bin/env python3
# Builds the portable qodercli-for-Android artifacts from ./pkg:
#   qodercli-android-aarch64.run       single self-extracting executable
#   qoder-android-bundle-aarch64.tar.gz  payload + offline installer
# Requires: tar, gzip (files already staged in ./pkg, see make-pkg.txt).

import io, os, subprocess, sys, tarfile, time

HERE = os.path.dirname(os.path.abspath(__file__))
PKG = os.path.join(HERE, 'pkg')
OUT = HERE
HEADER_ALIGN = 16384   # payload starts at byte 16385

def version():
    return open(os.path.join(PKG, 'VERSION')).read().strip()

def revision():
    try:
        return open(os.path.join(PKG, 'REV')).read().strip()
    except OSError:
        return '1'

def build_payload(path):
    # deterministic-ish tar.gz with symlinks preserved
    with tarfile.open(path, 'w:gz', compresslevel=9) as t:
        def add(rel):
            full = os.path.join(PKG, rel)
            t.add(full, arcname=rel, recursive=False)
        add('VERSION')
        add('qodercli')
        add('bin')
        add('REV')
        for f in ('bin/qoder-dns', 'bin/qoder-exec', 'bin/qoder-runelf'):
            add(f)
        add('runtime')
        for f in ('runtime/ld-musl-aarch64.so.1', 'runtime/libc.musl-aarch64.so.1',
                  'runtime/libstdc++.so.6', 'runtime/libstdc++.so.6.0.32',
                  'runtime/libgcc_s.so.1', 'runtime/libqoderspawn.so',
                  'runtime/libqoderspawn-bionic.so'):
            add(f)

RUN_HEADER = r'''#!/data/data/com.termux/files/usr/bin/bash
# ============================================================================
# qodercli for Android (arm64, Termux) - single-file portable bundle
#
# Runs the official Linux arm64 (musl) build of Qoder CLI under an Alpine musl
# loader; a tiny unprivileged daemon provides DNS via Android's own resolver.
# No proot, no root, no node/npm.  Works on rooted and non-rooted devices.
#
# Usage:
#   bash ./qodercli-android-aarch64.run            # TUI
#   bash ./qodercli-android-aarch64.run --version
#   # afterwards the launcher is installed as:  qoder
#
# Files are extracted once to $PREFIX/lib/qoder-android.
# ============================================================================
P="${PREFIX:-/data/data/com.termux/files/usr}"
RT="$P/lib/qoder-android"
V="__VERSION__-r__REV__"

if [ ! -f "$RT/.payload-$V" ]; then
  echo "Installing qodercli $V into $RT ..."
  mkdir -p "$RT" || { echo "cannot create $RT" >&2; exit 1; }
  command -v tar >/dev/null 2>&1 || { echo "tar is required (pkg install tar)" >&2; exit 1; }
  tail -c +__OFFSET__ "$0" | tar -xzf - -C "$RT" || { echo "extraction failed" >&2; exit 1; }
  : > "$RT/.payload-$V"
  echo "Installed."
fi

mkdir -p "$P/bin" 2>/dev/null
cat > "$P/bin/qoder" <<'QODER_WRAPPER_EOF'
__WRAPPER__
QODER_WRAPPER_EOF
chmod 755 "$P/bin/qoder"
ln -sf qoder "$P/bin/qodercli" 2>/dev/null

exec "$P/bin/qoder" "$@"
'''

INSTALL_SH = r'''#!/data/data/com.termux/files/usr/bin/bash
# Offline installer for the qodercli Android bundle.
# Run from the extracted bundle directory:  bash ./install.sh
set -e
P="${PREFIX:-/data/data/com.termux/files/usr}"
RT="$P/lib/qoder-android"
HERE="$(cd "$(dirname "$0")" && pwd)"
V="__VERSION__-r__REV__"

[ -f "$HERE/payload.tar.gz" ] || { echo "payload.tar.gz missing next to install.sh" >&2; exit 1; }
echo "Installing qodercli $V into $RT ..."
mkdir -p "$RT"
tar -xzf "$HERE/payload.tar.gz" -C "$RT"
: > "$RT/.payload-$V"
mkdir -p "$P/bin"
cat > "$P/bin/qoder" <<'QODER_WRAPPER_EOF'
__WRAPPER__
QODER_WRAPPER_EOF
chmod 755 "$P/bin/qoder"
ln -sf qoder "$P/bin/qodercli"
echo "Installed. Run: qoder"
'''

def main():
    v = version()
    payload = os.path.join(HERE, 'payload.tar.gz')
    build_payload(payload)
    wrapper = open(os.path.join(HERE, 'pkgbuild', 'qoder-wrapper.sh')).read().rstrip('\n')

    header = RUN_HEADER.replace('__VERSION__', v).replace('__REV__', revision()).replace('__WRAPPER__', wrapper)
    header = header.replace('__OFFSET__', str(HEADER_ALIGN + 1))   # tail -c is 1-based
    hb = header.encode()
    if len(hb) > HEADER_ALIGN:
        sys.exit(f'header too large: {len(hb)} > {HEADER_ALIGN}')
    pad = b'#' * 0
    hb = hb + b'\n' * (HEADER_ALIGN - len(hb))
    run_path = os.path.join(OUT, 'qodercli-android-aarch64.run')
    with open(run_path, 'wb') as f:
        f.write(hb)
        with open(payload, 'rb') as p:
            f.write(p.read())
    os.chmod(run_path, 0o755)
    print('wrote', run_path, os.path.getsize(run_path))

    install = INSTALL_SH.replace('__VERSION__', v).replace('__REV__', revision()).replace('__WRAPPER__', wrapper)
    bundle_path = os.path.join(OUT, 'qoder-android-bundle-aarch64.tar.gz')
    with tarfile.open(bundle_path, 'w:gz', compresslevel=9) as t:
        def addstr(name, data, mode=0o755):
            ti = tarfile.TarInfo(name)
            ti.size = len(data)
            ti.mode = mode
            ti.mtime = int(time.time())
            t.addfile(ti, io.BytesIO(data))
        addstr('install.sh', install.encode())
        ti = tarfile.TarInfo('payload.tar.gz')
        ti.size = os.path.getsize(payload)
        ti.mode = 0o644
        ti.mtime = int(time.time())
        with open(payload, 'rb') as p:
            t.addfile(ti, p)
    print('wrote', bundle_path, os.path.getsize(bundle_path))

if __name__ == '__main__':
    main()
