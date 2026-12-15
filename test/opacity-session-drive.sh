#!/bin/sh
# Drive the per-window opacity override session behaviour:
#   1. Alt+Shift+wheel-down on a managed xterm lowers the frame
#      _NET_WM_WINDOW_OPACITY to the stepped-down percent,
#   2. the override is written to the WMState Applications entry when the
#      session is saved (SaveSessionOnExit = YES),
#   3. a warm restart (wmaker exit + restart, xterm kept alive) restores
#      the frame opacity from _WINDOWMAKER_STATE, and
#   4. a second restart re-adopts with the same value (an idempotent
#      consume/rewrite cycle).
# wmaker is restarted between phases on the same display so the saved
# WMState and the client-owned _WINDOWMAKER_STATE are consumed again.
set -u

ROOT=$(cd "$(dirname "$0")/.." && pwd)
. "$ROOT/test/drive-common.sh"
DPY=${OPACITY_SESSION_DRIVE_DISPLAY:-:$(drive_default_display)}
RUNTIME=$(mktemp -d /tmp/wmaker-opacity-session-test.XXXXXX)
WMHOME="$RUNTIME/home"
PIDFILE="$RUNTIME/pids"
LOG=/tmp/opacity-session-drive.log
WMLIBS="$ROOT/WINGs/.libs:$ROOT/wrlib/.libs"
WMAKERMSG="$ROOT/util/.libs/wmakermsg"
WMSTATE="$WMHOME/Defaults/WMState"
PASSED=0
FAILED=0
SOCKET=
: > "$PIDFILE"
: > "$LOG"

cleanup() {
	while read -r p; do
		[ -n "$p" ] && kill "$p" 2>/dev/null
	done < "$PIDFILE"
	rm -rf "$RUNTIME"
}
trap cleanup EXIT

note() { printf '\n=== %s ===\n' "$*" | tee -a "$LOG"; }
record_pass() { PASSED=$((PASSED + 1)); printf 'PASS: %s\n' "$*" | tee -a "$LOG"; }
record_fail() { FAILED=$((FAILED + 1)); printf 'FAIL: %s\n' "$*" | tee -a "$LOG"; }
fatal() { printf 'FATAL: %s\n' "$*" | tee -a "$LOG"; exit 1; }
skip_all() { printf 'SKIP: %s\n' "$*" | tee -a "$LOG"; exit 77; }

check() {
	check_desc=$1
	shift
	if "$@"; then
		record_pass "$check_desc"
	else
		record_fail "$check_desc"
	fi
}

wait_for() {
	_wf=$1; shift
	while [ "$_wf" -gt 0 ]; do
		"$@" && return 0
		sleep 0.1
		_wf=$((_wf - 1))
	done
	return 1
}

pid_gone() { ! kill -0 "$1" 2>/dev/null; }

for tool in Xvfb xdpyinfo xterm wmctrl xdotool python3 wmakermsg; do
	command -v "$tool" >/dev/null 2>&1 || skip_all "$tool not installed"
done
python3 -c 'import Xlib' 2>/dev/null || skip_all "python3-xlib not installed"
[ -x "$ROOT/src/.libs/wmaker" ] || skip_all "wmaker not built"
[ -x "$WMAKERMSG" ] || skip_all "util/.libs/wmakermsg not built"

msg() {
	LD_LIBRARY_PATH="$WMLIBS${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
		"$WMAKERMSG" -s "$SOCKET" "$@"
}
ipc_ready() { msg -q get_version >/dev/null 2>&1; }

xterm_xid() {
	msg get_windows 2>/dev/null | awk '{gsub(/\}, *\{/, "\n{"); print}' \
		| sed -n '/class = XTerm/{s/.*id = \(0x[0-9a-fA-F]*\);.*/\1/p;}' \
		| head -1
}

wmaker_alive() {
	kill -0 "$WMAKER_PID" 2>/dev/null
}

frame_opacity() {
	DISPLAY=$DPY XID="$1" python3 - 2>>"$LOG" <<'EOF'
import os
from Xlib import display, Xatom

d = display.Display()
client = d.create_resource_object('window', int(os.environ['XID'], 0))
parent = client.query_tree().parent.id
frame = d.create_resource_object('window', parent)
atom = d.intern_atom('_NET_WM_WINDOW_OPACITY')
p = frame.get_property(atom, Xatom.CARDINAL, 0, 1, False)
print(p.value[0] if p else -1)
EOF
}

wait_frame_opacity() {
	_xf=$1; _want=$2
	[ "$(frame_opacity "$_xf" 2>/dev/null | tail -1)" = "$_want" ]
}

wheel_down() {
	_wingeo=$(DISPLAY=$DPY xdotool getwindowgeometry --shell "$1" 2>>"$LOG")
	_wx=$(printf '%s\n' "$_wingeo" | sed -n 's/^X=//p')
	_wy=$(printf '%s\n' "$_wingeo" | sed -n 's/^Y=//p')
	[ -n "$_wx" ] && [ -n "$_wy" ] || fatal "cannot get window geometry"
	DISPLAY=$DPY xdotool mousemove $((_wx + 40)) $((_wy + 40)) >>"$LOG" 2>&1
	DISPLAY=$DPY xdotool keydown Alt_L keydown Shift_L >>"$LOG" 2>&1
	DISPLAY=$DPY xdotool click --repeat 3 --delay 100 5 >>"$LOG" 2>&1
	DISPLAY=$DPY xdotool keyup Shift_L keyup Alt_L >>"$LOG" 2>&1
}

start_wmaker() {
	LD_LIBRARY_PATH="$WMLIBS${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
		DISPLAY=$DPY \
		"$ROOT/src/.libs/wmaker" --for-real >>"$LOG" 2>&1 &
	WMAKER_PID=$!
	echo "$WMAKER_PID" >> "$PIDFILE"
	SOCKET=$(LD_LIBRARY_PATH="$WMLIBS${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
		DISPLAY=$DPY "$WMAKERMSG" --get-socketpath)
	wait_for 120 ipc_ready || fatal "wmaker IPC did not come up"
}

stop_wmaker() {
	msg -q exit >>"$LOG" 2>&1
	wait_for 80 pid_gone "$WMAKER_PID" || fatal "wmaker did not exit"
	sleep 0.5
}

spawn_xterm() {
	DISPLAY=$DPY xterm -geometry 80x24+100+100 -e 'sleep 900' >>"$LOG" 2>&1 &
	XTERM_PID=$!
	echo "$XTERM_PID" >> "$PIDFILE"
}

if DISPLAY=$DPY xdpyinfo >/dev/null 2>&1; then
	echo "display $DPY is already in use, set OPACITY_SESSION_DRIVE_DISPLAY" >&2
	exit 77
fi

mkdir -p "$WMHOME/Defaults" "$WMHOME/Library/WindowMaker"
cat >"$WMHOME/Defaults/WindowMaker" <<'EOF'
{
  DisableDock = YES;
  DisableClip = YES;
  DisableDrawers = YES;
  SaveSessionOnExit = YES;
}
EOF
cat >"$WMHOME/Defaults/WMState" <<'EOF'
{
  Workspaces = (
    { Name = "ws-0"; }
  );
}
EOF

export WMAKER_USER_ROOT="$WMHOME"
unset WMAKER_USER_XDG
export XDG_RUNTIME_DIR="$RUNTIME"
unset WMAKER_IPC_SOCKET

note "start Xvfb $DPY"
Xvfb "$DPY" -screen 0 1024x768x24 -ac -noreset >>"$LOG" 2>&1 &
XVFB_PID=$!
echo "$XVFB_PID" >> "$PIDFILE"
xvfb_ready() {
	kill -0 "$XVFB_PID" 2>/dev/null || return 1
	DISPLAY=$DPY xdpyinfo >/dev/null 2>&1
}
wait_for 40 xvfb_ready || fatal "Xvfb failed to start"

OPACITY_PCT=85
EXPECT=$(python3 -c "print(($OPACITY_PCT * 4294967295 + 50) // 100)")

note "phase 1: wheel down sets a per-window opacity override"
start_wmaker
spawn_xterm
xterm_managed() {
	msg get_windows 2>/dev/null | grep -F 'XTerm' >/dev/null
}
XID=
if wait_for 50 xterm_managed; then
	XID=$(xterm_xid)
fi
[ -n "$XID" ] || fatal "xterm never got managed"

wheel_down "$XID"
if wait_for 40 wait_frame_opacity "$XID" "$EXPECT"; then
	record_pass "frame opacity lowered to $EXPECT"
else
	record_fail "frame opacity lowered to $EXPECT (got $(frame_opacity "$XID" | tail -1))"
fi

stop_wmaker
if grep -F "Opacity = $OPACITY_PCT;" "$WMSTATE" >/dev/null 2>&1; then
	record_pass "WMState entry records the opacity override"
else
	record_fail "WMState entry records the opacity override (contents: $(cat "$WMSTATE" 2>/dev/null))"
fi

note "phase 2: warm restart restores the opacity override"
start_wmaker
if wait_for 50 xterm_managed; then
	record_pass "xterm re-adopted after the restart"
else
	record_fail "xterm re-adopted after the restart"
fi
if wait_for 40 wait_frame_opacity "$XID" "$EXPECT"; then
	record_pass "frame opacity restored from the warm-restart hint"
else
	record_fail "frame opacity restored from the warm-restart hint (got $(frame_opacity "$XID" | tail -1))"
fi
check "wmaker alive after the warm restart" wmaker_alive

note "phase 3: a second restart re-adopts with the same value"
stop_wmaker
start_wmaker
if wait_for 50 xterm_managed; then
	XID=$(xterm_xid)
fi
[ -n "$XID" ] || fatal "xterm never re-adopted after the second restart"
if wait_for 40 wait_frame_opacity "$XID" "$EXPECT"; then
	record_pass "frame opacity survives the second restart"
else
	record_fail "frame opacity survives the second restart (got $(frame_opacity "$XID" | tail -1))"
fi

printf '\n%d passed, %d failed\n' "$PASSED" "$FAILED" | tee -a "$LOG"
[ "$FAILED" -eq 0 ]
