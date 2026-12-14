#!/usr/bin/env bash
# update-release.sh - fetch a qodercli release and build the Android artifacts.
#
# Usage:  ./update-release.sh [version]      (default: latest from the manifest)
# Env:    PATCHELF=/path/to/patchelf        (needs a patchelf >= 0.14)
#
# Produces in this directory:
#   qodercli-android-aarch64.run          single self-extracting file
#   qoder-android-bundle-aarch64.tar.gz   offline bundle
#
# Host requirements: bash, curl, tar, python3, sha256sum, patchelf, gzip.
# Everything except patchelf is standard on Linux/macOS; patchelf static build:
#   https://github.com/NixOS/patchelf/releases/download/0.18.0/patchelf-0.18.0-x86_64.tar.gz
#
# The small device helpers are version-independent and reused from this
# directory: qoder-dns.bin, qoder-exec.bin, qoder-runelf.bin,
# libqoderspawn.bin (musl) and libqoderspawn-bionic.bin (Bionic) - the last
# two are the same qoderspawn.c built for the two targets:
#   clang --target=aarch64-linux-musl -O2 -fPIC -shared -nostdlib \
#         -fno-builtin -fno-stack-protector -o libqoderspawn.so qoderspawn.c
#   clang -O2 -fPIC -shared -DBIONIC_SHIM -o libqoderspawn-bionic.so qoderspawn.c
# Bionic helpers (qoder-dns/exec/runelf): clang -O2 -o out file.c (Termux)

set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
BASE="https://qoder-ide.oss-accelerate.aliyuncs.com/qodercli"
ALPINE="https://dl-cdn.alpinelinux.org/alpine/v3.20/main/aarch64"
WANT_VERSION="${1:-}"
PATCHELF="${PATCHELF:-patchelf}"

command -v "$PATCHELF" >/dev/null 2>&1 || {
  echo "patchelf not found (set PATCHELF=/path/to/patchelf)" >&2; exit 1; }
command -v python3 >/dev/null || { echo "python3 required" >&2; exit 1; }

WORK="$(mktemp -d "${TMPDIR:-/tmp}/qoder-release.XXXXXX")"
trap 'rm -rf "$WORK"' EXIT
cd "$WORK"
say() { printf '==> %s\n' "$*"; }

# ---- 1. resolve version + fetch the official linux/arm64-musl build ----------
say "Fetching release manifest"
curl -fsSL --retry 3 -o manifest.json "$BASE/channels/manifest.json"
latest=$(sed -n 's/.*"latest"[[:space:]]*:[[:space:]]*"\([^"]*\)".*/\1/p' manifest.json)
VERSION="${WANT_VERSION:-$latest}"
if [ "$VERSION" != "$latest" ]; then
  curl -fsSL --retry 3 -o manifest.json "$BASE/channels/$VERSION/manifest.json"
fi
entry=$(tr -d '\n\r\t ' < manifest.json | sed 's/},{/}\n{/g' \
  | grep -F '"os":"linux"' | grep -F '"arch":"arm64-musl"' | head -n1)
[ -n "$entry" ] || { echo "no linux/arm64-musl entry in manifest" >&2; exit 1; }
url=$(printf '%s' "$entry" | sed -n 's/.*"url"[[:space:]]*:[[:space:]]*"\([^"]*\)".*/\1/p')
sha=$(printf '%s' "$entry" | sed -n 's/.*"sha256"[[:space:]]*:[[:space:]]*"\([^"]*\)".*/\1/p')
say "Downloading qodercli $VERSION (linux/arm64-musl)"
curl -fsSL --retry 3 -o qodercli.tar.gz "$url"
actual=$(sha256sum qodercli.tar.gz | cut -d' ' -f1)
[ "$actual" = "$sha" ] || { echo "checksum mismatch: $actual != $sha" >&2; exit 1; }
mkdir -p x && tar -xzf qodercli.tar.gz -C x
[ -f x/qodercli ] || { echo "qodercli missing from archive" >&2; exit 1; }
chmod 755 x/qodercli

# ---- 2. musl runtime from Alpine v3.20 (pinned; patches were validated on it) -
say "Fetching Alpine musl runtime"
fetch_apk() { # <url-name> <local-name>
  curl -fsSL --retry 3 -o "$2" "$ALPINE/$1"
}
fetch_apk "musl-1.2.5-r4.apk" musl.apk
fetch_apk "libstdc%2B%2B-13.2.1_git20240309-r1.apk" libstdcpp.apk
fetch_apk "libgcc-13.2.1_git20240309-r1.apk" libgcc.apk
mkdir -p a1 a2 a3
tar -xzf musl.apk -C a1 2>/dev/null || true
tar -xzf libstdcpp.apk -C a2 2>/dev/null || true
tar -xzf libgcc.apk -C a3 2>/dev/null || true
for f in a1/lib/ld-musl-aarch64.so.1 a2/usr/lib/libstdc++.so.6.0.32 a3/usr/lib/libgcc_s.so.1; do
  [ -f "$f" ] || { echo "missing $f after apk extraction" >&2; exit 1; }
done

# ---- 3. apply the loader byte patches ----------------------------------------
say "Patching musl loader (resolv.conf path, DNS port 5333, LD_PRELOAD alias)"
mkdir -p pkg/runtime pkg/bin pkgbuild
python3 "$HERE/patch-loader.py" a1/lib/ld-musl-aarch64.so.1 pkg/runtime/ld-musl-aarch64.so.1
cp a2/usr/lib/libstdc++.so.6.0.32 pkg/runtime/
cp a3/usr/lib/libgcc_s.so.1 pkg/runtime/
ln -sf libstdc++.so.6.0.32 pkg/runtime/libstdc++.so.6
ln -sf ld-musl-aarch64.so.1 pkg/runtime/libc.musl-aarch64.so.1

# ---- 4. stage the new binary + patchelf its interpreter/runpath --------------
say "Staging package"
cp x/qodercli pkg/qodercli
"$PATCHELF" --set-interpreter /data/data/com.termux/files/usr/lib/qoder-android/runtime/ld-musl-aarch64.so.1 \
            --set-rpath '$ORIGIN/runtime' pkg/qodercli
chmod 755 pkg/qodercli
cp "$HERE/qoder-dns.bin" pkg/bin/qoder-dns
cp "$HERE/qoder-exec.bin" pkg/bin/qoder-exec
cp "$HERE/qoder-runelf.bin" pkg/bin/qoder-runelf
cp "$HERE/libqoderspawn.bin" pkg/runtime/libqoderspawn.so
cp "$HERE/libqoderspawn-bionic.bin" pkg/runtime/libqoderspawn-bionic.so
chmod 755 pkg/bin/qoder-dns pkg/bin/qoder-exec pkg/bin/qoder-runelf
chmod 644 pkg/runtime/libqoderspawn.so pkg/runtime/libqoderspawn-bionic.so
cp "$HERE/qoder-wrapper.sh" pkgbuild/qoder-wrapper.sh
cp "$HERE/build-dist.py" build-dist.py

# ---- 5. bump revision marker + build artifacts --------------------------------
rev=$(( $(cat "$HERE/REV" 2>/dev/null || echo 0) + 1 ))
echo "$rev" > "$HERE/REV"
echo "$VERSION" > pkg/VERSION
echo "$rev" > pkg/REV

say "Building artifacts (qodercli $VERSION, r$rev)"
python3 build-dist.py
cp qodercli-android-aarch64.run qoder-android-bundle-aarch64.tar.gz "$HERE/"

say "Done:"
ls -la "$HERE"/qodercli-android-aarch64.run "$HERE"/qoder-android-bundle-aarch64.tar.gz
echo
echo "Next: install on a device (Termux):"
echo "  cp qodercli-android-aarch64.run /sdcard/Download/   # or adb push"
echo "  # in Termux:"
echo "  cp /sdcard/Download/qodercli-android-aarch64.run ~/ && bash ~/qodercli-android-aarch64.run --version"
echo "Verify: qoder --version / qodercli --version / TUI / network fetch."
