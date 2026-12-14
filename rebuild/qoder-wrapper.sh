#!/data/data/com.termux/files/usr/bin/bash
# qoder CLI launcher for Termux on Android (arm64).
#
# Runs the official Linux arm64 (musl) build of Qoder CLI under an Alpine musl
# loader. The loader is patched to read /etc/resolv.conf from fd 3 (Android has
# no /etc/resolv.conf); a small unprivileged daemon answers DNS by delegating
# to Android's own resolver (netd), so VPN / Private DNS / per-network DNS all
# work. No proot, no root, no node/npm.

P="${PREFIX:-/data/data/com.termux/files/usr}"
RT="$P/lib/qoder-android"
CONF="$RT/etc/resolv.conf"

mkdir -p "$RT/etc" 2>/dev/null
[ -f "$CONF" ] || printf 'nameserver 127.0.0.1\n' > "$CONF"

# Start the resolver daemon (no-op if one is already answering).
"$RT/bin/qoder-dns" >/dev/null 2>&1 &
i=0
while [ "$i" -lt 20 ]; do
  "$RT/bin/qoder-dns" --probe --port 5333 >/dev/null 2>&1 && break
  i=$((i + 1))
  sleep 0.05
done

# Children of qodercli (spawned shells, tools) are Bionic processes; give them
# the exec/spawn fallback shim too so things like the bundled static rg work
# when invoked from inside a shell. musl ignores LD_PRELOAD (patched loader
# reads XD_PRELOAD), so this only affects the children.
if [ -f "$RT/runtime/libqoderspawn-bionic.so" ]; then
  case ":${LD_PRELOAD:-}:" in
    *":$RT/runtime/libqoderspawn-bionic.so:"*) ;;
    *) export LD_PRELOAD="$RT/runtime/libqoderspawn-bionic.so${LD_PRELOAD:+:$LD_PRELOAD}" ;;
  esac
fi

exec 3< "$CONF"
if [ -x "$RT/bin/qoder-exec" ]; then
  # Android 10+ blocks execve() of app-data files (W^X); the Bionic trampoline
  # maps the musl loader itself, which works on every device.
  exec "$RT/bin/qoder-exec" "$RT/runtime/ld-musl-aarch64.so.1" --library-path "$RT/runtime" \
  --preload libqoderspawn.so "$RT/qodercli" "$@"
fi
exec "$RT/runtime/ld-musl-aarch64.so.1" --library-path "$RT/runtime" "$RT/qodercli" "$@"
