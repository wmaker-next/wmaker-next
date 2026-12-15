#!/bin/sh
# Drive wmcompd's buffer-swap staleness bookkeeping (the Present
# valid=None contract) with --force-swap, which emulates a flip-style
# driver on the fallback path: only the frame damage leaves the buffer,
# the rest of the root keeps the previous buffer's content. A shadowed
# window is alternated between two positions over a white window and
# every vacated shadow ring must repaint to the white backdrop.
#
# Xvfb Present capabilities are empty, so without this knob the swap
# path is never exercised by any drive; see PLAN-picom-improvements.md
# 11a. The live display is untouched.
set -u

ROOT=$(cd "$(dirname "$0")/.." && pwd)
. "$ROOT/test/drive-common.sh"
DPY=${COMP_SWAP_DRIVE_DISPLAY:-:$(drive_default_display)}
RUNTIME=$(mktemp -d /tmp/wmaker-comp-swap-test.XXXXXX)
WMHOME="$RUNTIME/home"
PIDFILE="$RUNTIME/pids"
LOG=${COMP_SWAP_DRIVE_LOG:-/tmp/comp-swap-drive.log}
COMPLOG="$RUNTIME/wmcompd.log"
SHOTS="$RUNTIME/shots"
WMLIBS="$ROOT/WINGs/.libs:$ROOT/wrlib/.libs"
WMCOMPD="$ROOT/util/.libs/wmcompd"
SCR_W=1024
SCR_H=768
PASSED=0
FAILED=0

: > "$PIDFILE"
: > "$LOG"
: > "$COMPLOG"
mkdir -p "$SHOTS"

cleanup() {
	while read -r p; do
		[ -n "$p" ] && kill "$p" 2>/dev/null
	done < "$PIDFILE"
	rm -rf "$RUNTIME"
}
trap cleanup EXIT

note() { printf '\n=== %s ===\n' "$*" | tee -a "$LOG"; }
ok()   { PASSED=$((PASSED + 1)); printf 'PASS: %s\n' "$*" | tee -a "$LOG"; }
fail() { FAILED=$((FAILED + 1)); printf 'FAIL: %s\n' "$*" | tee -a "$LOG"; }
fatal() { printf 'FATAL: %s\n' "$*" | tee -a "$LOG"; [ -f "$COMPLOG" ] && tail -40 "$COMPLOG" | tee -a "$LOG"; exit 1; }
skip_all() { printf 'SKIP: %s\n' "$*" | tee -a "$LOG"; exit 77; }
wait_for() {
	n=$1; shift
	while [ "$n" -gt 0 ]; do "$@" && return 0; sleep 0.1; n=$((n - 1)); done
	return 1
}

# brightness 0..255 of a small root band, guarding against sample
# windows or glyphs by averaging the whole band
band_mean() {
	DISPLAY=$DPY xwd -root -silent 2>>"$LOG" \
		| convert xwd:- -crop "$1" +repage -colorspace Gray \
			-format "%[fx:int(mean*255)]" info: 2>>"$LOG"
}

ring_check() { # old_x old_y label
	_ox=$1
	_oy=$2
	_rl=$(band_mean "18x100+$((_ox - 18))+$((_oy + 10))")
	_rt=$(band_mean "100x18+$((_ox + 60))+$((_oy - 18))")
	_rr=$(band_mean "18x100+$((_ox + 254 + 4))+$((_oy + 10))")
	_rb=$(band_mean "100x18+$((_ox + 60))+$((_oy + 178 + 4))")
	_rc=0
	for _v in $_rl $_rt $_rr $_rb; do
		[ "${_v:-0}" -ge 245 ] || _rc=1
	done
	if [ "$_rc" = 0 ]; then
		ok "vacated shadow ring repainted ($2: L=$_rl T=$_rt R=$_rr B=$_rb)"
	else
		fail "vacated shadow ring repainted ($2: L=$_rl T=$_rt R=$_rr B=$_rb, want >= 245)"
	fi
}

for tool in Xvfb xsetroot xterm wmctrl xdotool xwd convert xwininfo; do
	command -v "$tool" >/dev/null 2>&1 || skip_all "$tool not installed"
done
[ -x "$WMCOMPD" ] || skip_all "util/.libs/wmcompd not built (--disable-wmcompd?)"
[ -x "$ROOT/src/.libs/wmaker" ] || skip_all "src/.libs/wmaker not built"

export WMAKER_USER_ROOT="$WMHOME"
unset WMAKER_USER_XDG
unset WMAKER_USER_DATA WMAKER_USER_CACHE
export XDG_RUNTIME_DIR="$RUNTIME"
export XDG_DATA_HOME="$WMHOME/xdg-data"
export XDG_CONFIG_HOME="$WMHOME/xdg-config"
export HOME="$WMHOME"
unset WMAKER_IPC_SOCKET
mkdir -p "$WMHOME/Defaults" "$WMHOME/Library/WindowMaker" \
	"$XDG_DATA_HOME/WindowMaker" "$XDG_CONFIG_HOME"
cat >"$WMHOME/Defaults/WindowMaker" <<'DOMAIN'
{
  DisableDock = YES;
  DisableClip = YES;
  DisableDrawers = YES;
  DisableSound = YES;
  NewStyle = new;
  MoveDisplay = None;
  OpaqueMove = NO;
}
DOMAIN
# the reporter's dim settings are irrelevant here; keep the backdrop
# undimmed so the ring assertions are simple white thresholds
cat >"$WMHOME/Defaults/WCompositor" <<'DOMAIN'
{
  ShowFrameShadow = YES;
  ShadowOpacity = 60;
  UnredirectFullscreen = NO;
  UnredirectDelayMs = 0;
  UseDamage = YES;
  InactiveOpacity = 100;
  InactiveDim = 0;
}
DOMAIN

if DISPLAY=$DPY xdpyinfo >/dev/null 2>&1; then
	echo "display $DPY is already in use, set COMP_SWAP_DRIVE_DISPLAY" >&2
	exit 77
fi

note "start Xvfb $DPY"
Xvfb "$DPY" -screen 0 ${SCR_W}x${SCR_H}x24 -ac -noreset >>"$LOG" 2>&1 &
XVFB_PID=$!
echo "$XVFB_PID" >> "$PIDFILE"
wait_for 40 sh -c "kill -0 $XVFB_PID 2>/dev/null && DISPLAY=$DPY xdpyinfo >/dev/null 2>&1" \
	|| fatal "Xvfb failed to start"

DISPLAY=$DPY xsetroot -solid 'rgb:20/60/a0' >>"$LOG" 2>&1 || fatal "xsetroot failed"

note "start wmaker"
LD_LIBRARY_PATH="$WMLIBS${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
	ASAN_OPTIONS="$(drive_asan_options)" \
	DISPLAY=$DPY \
	"$ROOT/src/.libs/wmaker" --for-real >>"$LOG" 2>&1 &
WMAKER_PID=$!
echo "$WMAKER_PID" >> "$PIDFILE"
wait_for 80 sh -c "DISPLAY=$DPY xprop -root _NET_SUPPORTING_WM_CHECK >/dev/null 2>&1" \
	|| fatal "wmaker did not come up"
sleep 1

note "start wmcompd with --force-swap"
LD_LIBRARY_PATH="$WMLIBS${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
	DISPLAY=$DPY "$WMCOMPD" --debug --metrics --force-swap >"$COMPLOG" 2>&1 < /dev/null &
COMP_PID=$!
echo "$COMP_PID" >> "$PIDFILE"
wait_for 50 sh -c "kill -0 $COMP_PID 2>/dev/null && grep -q 'refresh-limited fallback' '$COMPLOG'" \
	|| fatal "wmcompd did not come up on the fallback path, see $COMPLOG"

DISPLAY=$DPY xterm -title SWAP_WHITEBG -geometry 140x60+60+60 -bg white -fg white \
	-xrm 'XTerm*cursorBlink: false' -e 'sleep 600' >>"$LOG" 2>&1 &
echo "$!" >> "$PIDFILE"
wait_for 50 sh -c "DISPLAY=$DPY wmctrl -l | grep -q SWAP_WHITEBG" \
	|| fatal "white backdrop xterm did not map"
DISPLAY=$DPY xterm -title SWAP_MOVER -geometry 40x12+420+320 -bg lightgray -fg black \
	-xrm 'XTerm*cursorBlink: false' -e 'sleep 600' >>"$LOG" 2>&1 &
echo "$!" >> "$PIDFILE"
wait_for 50 sh -c "DISPLAY=$DPY wmctrl -l | grep -q SWAP_MOVER" \
	|| fatal "mover xterm did not map"
MOVER_CID=$(DISPLAY=$DPY wmctrl -l | awk '$NF == "SWAP_MOVER" { print $1; exit }')
[ -n "$MOVER_CID" ] || fatal "mover client was not listed by the WM"
DISPLAY=$DPY xdotool windowactivate --sync "$MOVER_CID" >>"$LOG" 2>&1
sleep 0.5

# the mover is 254x178 (40 cols x 12 rows); the shadow mask reaches
# WMC_SHADOW_RADIUS + offset beyond each window edge
note "single move over the white window"
DISPLAY=$DPY xdotool windowmove "$MOVER_CID" 600 540 >>"$LOG" 2>&1
sleep 0.6
ring_check 420 320 "single move"

note "alternating moves under flip emulation"
i=0
while [ "$i" -lt 6 ]; do
	i=$((i + 1))
	if [ $((i % 2)) = 1 ]; then
		DISPLAY=$DPY xdotool windowmove "$MOVER_CID" 420 320 >>"$LOG" 2>&1
		sleep 0.4
		ring_check 600 540 "alternating move $i"
	else
		DISPLAY=$DPY xdotool windowmove "$MOVER_CID" 600 540 >>"$LOG" 2>&1
		sleep 0.4
		ring_check 420 320 "alternating move $i"
	fi
done

# a slow catch-up would show up as a late repair; re-check the first
# vacated position after everything settled
DISPLAY=$DPY xdotool windowmove "$MOVER_CID" 40 40 >>"$LOG" 2>&1
sleep 1.2
ring_check 420 320 "settled"

# wireframe drag (OpaqueMove = NO): WMaker maps its shaped ARGB
# full-screen wireframe while dragging; its background-None pixmap has
# undefined pixels outside the shape bands, which the compositor must
# never paint. Drag the mover from P1 to P2 by the titlebar and check
# the vacated ring at P1
note "wireframe drag leaves the vacated ring clean"
DISPLAY=$DPY xdotool windowmove "$MOVER_CID" 420 320 >>"$LOG" 2>&1
sleep 0.6
# xdotool getwindowgeometry reports parent-relative coordinates here;
# use xwininfo like the wireframe_drag helper in comp-drive.sh
set -- $(DISPLAY=$DPY xwininfo -id "$MOVER_CID" | awk \
	'/Absolute upper-left X/{x=$NF} /Absolute upper-left Y/{y=$NF} /Width:/{w=$NF} /Height:/{h=$NF} END{print x,y,w,h}')
MCX=$1; MCY=$2; MCW=$3
EXT=$(DISPLAY=$DPY xprop -id "$MOVER_CID" _NET_FRAME_EXTENTS \
	| sed 's/.*= //; s/,//g')
set -- $EXT
MTOP=${3:-26}
[ "$MCY" = "$((320 + MTOP))" ] || fatal "mover did not settle at the drag start position ($MCY)"
WBX=$((MCX + MCW / 2))
WBY=$((MCY - MTOP / 2))
DISPLAY=$DPY xdotool mousemove $WBX $WBY >>"$LOG" 2>&1
sleep 0.3
DISPLAY=$DPY xdotool mousedown 1 >>"$LOG" 2>&1
sleep 0.3
k=0
while [ "$k" -lt 8 ]; do
	k=$((k + 1))
	DISPLAY=$DPY xdotool mousemove_relative 23 28 >>"$LOG" 2>&1
	sleep 0.08
done
sleep 0.4
DISPLAY=$DPY xdotool mouseup 1 >>"$LOG" 2>&1
sleep 1
set -- $(DISPLAY=$DPY xdotool getmouselocation 2>/dev/null | sed 's/x:\([0-9]*\) y:\([0-9]*\).*/\1 \2/')
set -- $1 $2 $(DISPLAY=$DPY xwininfo -id "$MOVER_CID" | awk \
	'/Absolute upper-left X/{x=$NF} /Absolute upper-left Y/{y=$NF} END{print x,y}')
if [ "${1:-0}" -ge 500 ] && [ "${3:-0}" -ge 500 ] && [ "${4:-0}" -ge 500 ]; then
	ok "wireframe drag moved the window (client at $3,$4, pointer at $1,$2)"
	ring_check 420 320 "wireframe drag"
else
	fail "wireframe drag moved the window (client at ${3:-?},${4:-?}, pointer at ${1:-?},${2:-?})"
fi

if [ "$FAILED" -eq 0 ]; then
	printf 'comp-swap-drive: %d checks passed\n' "$PASSED" | tee -a "$LOG"
	exit 0
fi
printf 'comp-swap-drive: %d passed, %d FAILED\n' "$PASSED" "$FAILED" | tee -a "$LOG"
exit 1
