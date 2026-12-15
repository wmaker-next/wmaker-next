#!/bin/sh
set -u

ROOT=$(cd "$(dirname "$0")/.." && pwd)
. "$ROOT/test/drive-common.sh"
DPY=${COMP_KABOOM_DRIVE_DISPLAY:-:$(drive_default_display)}
RUNTIME=$(mktemp -d /tmp/wmaker-comp-kaboom-test.XXXXXX)
PIDFILE="$RUNTIME/pids"
COMPLOG="$RUNTIME/wmcompd.log"
WMLOG="$RUNTIME/wmaker.log"
WMLIBS="$ROOT/WINGs/.libs:$ROOT/wrlib/.libs"
WMCOMPD="$ROOT/util/.libs/wmcompd"
WMAKER="$ROOT/src/.libs/wmaker"
WMAKERMSG="$ROOT/util/.libs/wmakermsg"

: > "$PIDFILE"
cleanup() {
	for target in comp wm xvfb; do
		while read -r p kind; do
			[ -n "$p" ] && [ "$kind" = "$target" ] || continue
			case "$kind" in
			xvfb)
				ps -o args= -p "$p" 2>/dev/null | grep -Fq "Xvfb $DPY -screen 0 640x480x24 -ac -noreset" || continue
				;;
			wm|comp)
				ps eww -p "$p" 2>/dev/null | grep -Fq "DISPLAY=$DPY" || continue
				case "$kind" in
				wm) ps -o args= -p "$p" 2>/dev/null | grep -Fq "$WMAKER " || continue ;;
				comp) ps -o args= -p "$p" 2>/dev/null | grep -Fq "$WMCOMPD " || continue ;;
				esac
				;;
			esac
			kill "$p" 2>/dev/null || true
			wait "$p" 2>/dev/null || true
		done < "$PIDFILE"
	done
	rm -rf "$RUNTIME"
}
trap cleanup EXIT

skip() { printf 'SKIP: %s\n' "$*"; exit 77; }
fatal() {
	printf 'FAIL: %s\n' "$*"
	[ ! -f "$WMLOG" ] || tail -20 "$WMLOG"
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
ipc_ready() {
	LD_LIBRARY_PATH="$WMLIBS${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
		DISPLAY=$DPY "$WMAKERMSG" -q get_version >/dev/null 2>&1
}

[ "$(uname -s)" = Linux ] || skip "process verification requires Linux"
case "$DPY" in :0|:0.*) skip "refusing to use display :0" ;; esac
for tool in Xvfb xdpyinfo xdotool xwininfo xwd convert pgrep pkg-config "${CC:-cc}"; do
	command -v "$tool" >/dev/null 2>&1 || skip "$tool not installed"
done
[ -x "$WMCOMPD" ] && [ -x "$WMAKER" ] && [ -x "$WMAKERMSG" ] || skip "programs not built"
pkg-config --exists xcb cairo-xcb || skip "XCB or Cairo development libraries not installed"
${CC:-cc} -std=c99 -shared -fPIC "$ROOT/test/comp-kaboom-inject.c" \
	-o "$RUNTIME/inject.so" $(pkg-config --cflags --libs xcb cairo-xcb) -ldl \
	|| fatal "cannot build copy probe"
PRELOAD="$RUNTIME/inject.so"
if ldd "$WMAKER" 2>/dev/null | grep -q libasan; then
	ASAN_LIB=$(${CC:-cc} -print-file-name=libasan.so)
	[ -f "$ASAN_LIB" ] || fatal "cannot locate AddressSanitizer runtime"
	PRELOAD="$ASAN_LIB:$PRELOAD"
fi
if DISPLAY=$DPY xdpyinfo >/dev/null 2>&1; then
	skip "display $DPY is already in use"
fi

Xvfb "$DPY" -screen 0 640x480x24 -ac -noreset >"$RUNTIME/xvfb.log" 2>&1 &
XVFB_PID=$!
echo "$XVFB_PID xvfb" >> "$PIDFILE"
wait_for 50 xvfb_ready || fatal "Xvfb did not start"

export HOME="$RUNTIME/home" WMAKER_USER_ROOT="$RUNTIME/home" XDG_RUNTIME_DIR="$RUNTIME/run"
unset WMAKER_USER_XDG WMAKER_USER_DATA WMAKER_USER_CACHE WMAKER_IPC_SOCKET
mkdir -p "$HOME/Defaults" "$HOME/Library/WindowMaker" "$XDG_RUNTIME_DIR"
cat >"$HOME/Defaults/WindowMaker" <<'DOMAIN'
{
  Superfluous = YES;
  DisableAnimations = NO;
  DisableSound = YES;
  DisableClip = YES;
  DisableDrawers = YES;
}
DOMAIN
cat >"$HOME/Defaults/WMState" <<'DOMAIN'
{
  Dock = {
    Applications = (
      { Command = "/bin/true"; Name = "kaboom.Test"; AutoLaunch = No;
        Forced = No; Lock = No; BuggyApplication = No; Position = "0,1"; }
    );
    Position = "576,0";
    Edge = Right;
    Lowered = No;
  };
  Workspaces = ( { Name = Main; } );
}
DOMAIN
cat >"$HOME/Defaults/WCompositor" <<'DOMAIN'
{
  UseDamage = YES;
  UnredirectFullscreen = NO;
}
DOMAIN
LD_LIBRARY_PATH="$WMLIBS${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
	LD_PRELOAD="$PRELOAD" WM_KABOOM_TEST_COPY_LOG="$RUNTIME/copies" \
	ASAN_OPTIONS="$(drive_asan_options)" \
	DISPLAY=$DPY "$WMAKER" --for-real >"$WMLOG" 2>&1 < /dev/null &
WMAKER_PID=$!
echo "$WMAKER_PID wm" >> "$PIDFILE"
wait_for 80 ipc_ready || fatal "wmaker did not start"
LD_LIBRARY_PATH="$WMLIBS${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
	DISPLAY=$DPY "$WMCOMPD" --debug --metrics --force-swap >"$COMPLOG" 2>&1 < /dev/null &
COMP_PID=$!
echo "$COMP_PID comp" >> "$PIDFILE"
wait_for 50 grep -q 'refresh-limited fallback' "$COMPLOG" || fatal "wmcompd did not start"
wait_for 50 sh -c "DISPLAY=$DPY xwininfo -root -children | grep -q '64x64+576+64'" \
	|| fatal "docked icon did not appear"
sleep 1
DISPLAY=$DPY xwd -root -silent | convert xwd:- -crop 300x250+100+100 +repage "$RUNTIME/before.png" \
	|| fatal "could not capture background"
MARK=$(wc -l < "$COMPLOG")
DISPLAY=$DPY xdotool mousemove --sync 608 96 keydown Alt_L mousedown 1 \
	mousemove --sync 590 110 mousemove --sync 520 140 mousemove --sync 420 180 \
	mousemove --sync 300 220 mouseup 1 keyup Alt_L || fatal "undock drag failed"
sleep 2
DISPLAY=$DPY xwd -root -silent | convert xwd:- -crop 300x250+100+100 +repage "$RUNTIME/after.png" \
	|| fatal "could not capture final background"
convert "$RUNTIME/before.png" "$RUNTIME/after.png" -compose difference -composite \
	-format '%[fx:maxima]' info: | grep -qx 0 || fatal "animation left pixels behind"
tail -n "+$((MARK + 1))" "$COMPLOG" > "$RUNTIME/animation.log"
OVERLAY=$(sed -n 's/.*event=surface reason=new .*window=\(0x[0-9a-f]*\).*geo=640x480+0+0.*/\1/p' \
	"$RUNTIME/animation.log" | tail -1)
[ -n "$OVERLAY" ] || fatal "animation overlay did not appear"
DAMAGE=$(grep -c "event=damage .*window=$OVERLAY " "$RUNTIME/animation.log" || true)
[ "$DAMAGE" -ge 5 ] || fatal "animation did not produce enough overlay updates"
COPIES=$(awk -v overlay="$((OVERLAY))" '
	$2 == overlay {
		if ($3 != $5 || $4 != $6 || $7 < 1 || $8 < 1 ||
		    $3 < 0 || $4 < 0 || $3 + $7 > 640 || $4 + $8 > 480 ||
		    (count && $9 - last < 15000) || $10 != 1) bad = 1
		count++
		last = $9
	}
	END { if (bad || count < 5) exit 1; print count }
' "$RUNTIME/copies") || fatal "overlay was not published once per animation frame"
MAX_PAINT=$(awk '
	/event=frame / {
		for (i = 1; i <= NF; i++) {
			if ($i ~ /^paint_us=/) {
				split($i, a, "=")
				if (a[2] > max) max = a[2]
			}
		}
	}
	END { print max + 0 }
' "$RUNTIME/animation.log")
printf 'PASS: %s ghost-free atomic copies, %s damage updates, max paint %s us, background restored\n' \
	"$COPIES" "$DAMAGE" "$MAX_PAINT"
