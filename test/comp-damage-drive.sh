#!/bin/sh
set -u

ROOT=$(cd "$(dirname "$0")/.." && pwd)
. "$ROOT/test/drive-common.sh"
DPY=${COMP_DAMAGE_DRIVE_DISPLAY:-:$(drive_default_display)}
RUNTIME=$(mktemp -d /tmp/wmaker-comp-damage-test.XXXXXX)
PIDFILE="$RUNTIME/pids"
COMPLOG="$RUNTIME/wmcompd.log"
CLIENTLOG="$RUNTIME/client.log"
WMCOMPD="$ROOT/util/.libs/wmcompd"

: > "$PIDFILE"
cleanup() {
	while read -r p kind; do
		[ -n "$p" ] || continue
		case "$kind" in
		xvfb)
			ps -o args= -p "$p" 2>/dev/null | grep -Fq "Xvfb $DPY -screen 0 640x480x24 -ac -noreset" || continue
			;;
		comp)
			ps -o args= -p "$p" 2>/dev/null | grep -Fq "$WMCOMPD " || continue
			ps eww -p "$p" 2>/dev/null | grep -Fq "DISPLAY=$DPY" || continue
			;;
		esac
		kill "$p" 2>/dev/null || true
		wait "$p" 2>/dev/null || true
	done < "$PIDFILE"
	rm -rf "$RUNTIME"
}
trap cleanup EXIT

skip() { printf 'SKIP: %s\n' "$*"; exit 77; }
fatal() {
	printf 'FAIL: %s\n' "$*"
	[ ! -f "$CLIENTLOG" ] || cat "$CLIENTLOG"
	[ ! -f "$COMPLOG" ] || tail -40 "$COMPLOG"
	exit 1
}
wait_for() {
	n=$1; shift
	while [ "$n" -gt 0 ]; do "$@" && return 0; sleep 0.1; n=$((n - 1)); done
	return 1
}
xvfb_ready() {
	ps -o args= -p "$XVFB_PID" 2>/dev/null \
		| grep -Fq "Xvfb $DPY -screen 0 640x480x24 -ac -noreset" \
		&& DISPLAY=$DPY xdpyinfo >/dev/null 2>&1
}

[ "$(uname -s)" = Linux ] || skip "LD_PRELOAD probe requires Linux"
case "$DPY" in :0|:0.*) skip "refusing to use display :0" ;; esac
for tool in Xvfb xdpyinfo pgrep pkg-config "${CC:-cc}"; do
	command -v "$tool" >/dev/null 2>&1 || skip "$tool not installed"
done
[ -x "$WMCOMPD" ] || skip "wmcompd not built"
pkg-config --exists x11 xcb xcb-xfixes || skip "X11 development libraries not installed"

${CC:-cc} -std=c99 "$ROOT/test/comp-damage-client.c" -o "$RUNTIME/client" \
	$(pkg-config --cflags --libs x11) || fatal "cannot build damage client"
${CC:-cc} -std=c99 -shared -fPIC -DCOMPD_INJECT \
	"$ROOT/test/comp-damage-client.c" -o "$RUNTIME/inject.so" \
	$(pkg-config --cflags --libs xcb xcb-xfixes) -ldl || fatal "cannot build damage injector"

if DISPLAY=$DPY xdpyinfo >/dev/null 2>&1; then
	skip "display $DPY is already in use"
fi
Xvfb "$DPY" -screen 0 640x480x24 -ac -noreset >"$RUNTIME/xvfb.log" 2>&1 &
XVFB_PID=$!
echo "$XVFB_PID xvfb" >> "$PIDFILE"
wait_for 50 xvfb_ready || fatal "Xvfb did not start"

mkdir -p "$RUNTIME/home/Defaults" "$RUNTIME/run"
unset WMAKER_USER_XDG WMAKER_USER_DATA WMAKER_USER_CACHE WMAKER_IPC_SOCKET
cat >"$RUNTIME/home/Defaults/WCompositor" <<'DOMAIN'
{
  UseDamage = YES;
  UnredirectFullscreen = NO;
}
DOMAIN

PRELOAD="$RUNTIME/inject.so"
SWAP_OPTION=--no-present
if [ "${COMP_DAMAGE_FORCE_SWAP:-0}" = 1 ]; then
	SWAP_OPTION=--force-swap
fi
if ldd "$WMCOMPD" 2>/dev/null | grep -q libasan; then
	ASAN_LIB=$(${CC:-cc} -print-file-name=libasan.so)
	[ -f "$ASAN_LIB" ] || fatal "cannot locate AddressSanitizer runtime"
	PRELOAD="$ASAN_LIB:$PRELOAD"
fi
DISPLAY=$DPY HOME="$RUNTIME/home" WMAKER_USER_ROOT="$RUNTIME/home" \
	XDG_RUNTIME_DIR="$RUNTIME/run" \
	LD_LIBRARY_PATH="$ROOT/WINGs/.libs:$ROOT/wrlib/.libs${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
	LD_PRELOAD="$PRELOAD" WMCOMPD_TEST_DAMAGE_MARKER="$RUNTIME/marker" \
	ASAN_OPTIONS="$(drive_asan_options)" \
	"$WMCOMPD" "$SWAP_OPTION" --debug --metrics >"$COMPLOG" 2>&1 < /dev/null &
COMP_PID=$!
echo "$COMP_PID comp" >> "$PIDFILE"
wait_for 50 grep -q 'refresh-limited fallback' "$COMPLOG" || fatal "wmcompd did not start"

DISPLAY=$DPY "$RUNTIME/client" "$RUNTIME/marker" >"$CLIENTLOG" 2>&1 \
	|| fatal "damage client failed"
grep -q 'comp-damage: injection region=fresh' "$COMPLOG" \
	|| fatal "previous damage was not removed from the region"
awk '
	/comp-damage: fragmented count=/ {
		split($3, a, "=")
		count = a[2]
		next
	}
	count && /event=frame / {
		if (count == 32 && $0 ~ /damage_rects=32 full=0/) precise = 1
		if (count == 33 && $0 ~ /damage_rects=1 full=0/) collapsed = 1
		if (count >= 60 && $0 ~ /damage_rects=1 full=0/) burst = 1
		count = 0
	}
	END { exit !(precise && collapsed && burst) }
' "$COMPLOG" || fatal "damage clipping did not honor the fragmentation threshold"
printf 'PASS: fresh, fragmented and queued damage, swap repair and vanished-window repaint\n'
