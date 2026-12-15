#!/bin/sh
# Headless test: runs a nested niri in the parent Wayland session, then the
# fake Unity player inside it.
#
# Needs niri, wayland-scanner, wayland-protocols, wayland-info, libwayland-dev
# and pkg-config. Run from anywhere; the parent session must be reachable.
set -e
cd "$(dirname "$0")"
[ -n "$WAYLAND_DISPLAY" ] || { echo "no WAYLAND_DISPLAY (not in a Wayland session)" >&2; exit 1; }
command -v niri >/dev/null || { echo "niri is not installed" >&2; exit 1; }
command -v wayland-info >/dev/null || { echo "wayland-info is not installed" >&2; exit 1; }

make -s -C ..
out=$(mktemp -d)
niri_pid=
client_pid=
trap 'kill $client_pid $niri_pid 2>/dev/null; wait $client_pid $niri_pid 2>/dev/null; rm -rf "$out"' EXIT

XML="$(pkg-config --variable=pkgdatadir wayland-protocols)/stable/xdg-shell/xdg-shell.xml"
wayland-scanner client-header "$XML" "$out/xdg-shell-client.h"
wayland-scanner private-code "$XML" "$out/xdg-shell.c"
wayland-scanner client-header wlr-virtual-pointer-unstable-v1.xml "$out/vp.h"
wayland-scanner private-code wlr-virtual-pointer-unstable-v1.xml "$out/vp.c"
gcc -I"$out" vptr.c "$out/vp.c" -o "$out/vptr" -lwayland-client
export VPTR="$out/vptr"
gcc -Wall -I"$out" fake_player.c "$out/xdg-shell.c" -o "$out/UnityPlayerTest" \
    -L.. -lmatelayer -lwayland-client -ldl -Wl,-rpath,"$PWD/.."
gcc -Wall -I"$out" client_window.c "$out/xdg-shell.c" -o "$out/client_window" \
    -lwayland-client

printf '// empty config\n' > "$out/niri.kdl"
before=$(ls "$XDG_RUNTIME_DIR" | grep -E '^wayland-[0-9]+$' | sort || true)
before_niri=$(ls "$XDG_RUNTIME_DIR" | grep -E '^niri\..*\.sock$' | sort || true)
XDG_RUNTIME_DIR="$XDG_RUNTIME_DIR" WAYLAND_DISPLAY="$WAYLAND_DISPLAY" \
    niri --config "$out/niri.kdl" >"$out/niri.log" 2>&1 &
niri_pid=$!

socket=""
niri_socket=""
for _ in $(seq 1 100); do
    for s in $(ls "$XDG_RUNTIME_DIR" | grep -E '^wayland-[0-9]+$'); do
        if ! printf '%s\n' "$before" | grep -qx "$s"; then socket=$s; break; fi
    done
    for s in $(ls "$XDG_RUNTIME_DIR" | grep -E '^niri\..*\.sock$'); do
        if ! printf '%s\n' "$before_niri" | grep -qx "$s"; then niri_socket=$s; break; fi
    done
    [ -n "$socket" ] && [ -n "$niri_socket" ] && break
    sleep 0.1
done
[ -n "$socket" ] || { echo "nested niri did not create a socket" >&2; tail -20 "$out/niri.log" >&2; exit 1; }
[ -n "$niri_socket" ] || { echo "nested niri did not create its IPC socket" >&2; tail -20 "$out/niri.log" >&2; exit 1; }
export NIRI_SOCKET="$XDG_RUNTIME_DIR/$niri_socket"
echo "nested niri on $socket"

info=$(WAYLAND_DISPLAY="$socket" wayland-info 2>/dev/null || true)
w=$(printf '%s\n' "$info" | sed -n 's/.*logical_width: *\([0-9][0-9]*\).*/\1/p' | head -n1)
h=$(printf '%s\n' "$info" | sed -n 's/.*logical_height: *\([0-9][0-9]*\).*/\1/p' | head -n1)
if [ -z "$w" ] || [ -z "$h" ]; then
    w=$(printf '%s\n' "$info" | sed -n 's/.*width: *\([0-9][0-9]*\) px.*/\1/p' | head -n1)
    h=$(printf '%s\n' "$info" | sed -n 's/.*height: *\([0-9][0-9]*\) px.*/\1/p' | head -n1)
fi
[ -n "$w" ] && [ -n "$h" ] || { echo "cannot read the nested output size" >&2; exit 1; }
export VPTR_WIDTH=$w VPTR_HEIGHT=$h TEST_MONITOR_W=$w TEST_MONITOR_H=$h
echo "nested output ${w}x${h}"

WAYLAND_DISPLAY="$socket" "$out/client_window" >"$out/client.log" 2>&1 &
client_pid=$!
for _ in $(seq 1 50); do
    grep -q MAPPED "$out/client.log" && break
    sleep 0.1
done
grep -q MAPPED "$out/client.log" || { echo "test window did not map" >&2; cat "$out/client.log" >&2; exit 1; }

WAYLAND_DISPLAY="$socket" LD_PRELOAD="$PWD/../libmatelayer.so" "$out/UnityPlayerTest"
