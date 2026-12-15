#!/bin/sh
# Drive the per-window opacity IPC actions:
#   1. two `OpacityDown` IPC actions more than 100 ms apart both step
#      the override down,
#   2. an action issued immediately after another is throttled and does
#      not move the override,
#   3. `OpacityUp` steps back up, and `OpacityReset` clears the override
#      along with the frame _NET_WM_WINDOW_OPACITY property.
# wmaker is started under an isolated WMAKER_USER_ROOT; the live desktop
# is untouched.
set -u

ROOT=$(cd "$(dirname "$0")/.." && pwd)
. "$ROOT/test/drive-common.sh"
DPY=${OPACITY_STEP_DRIVE_DISPLAY:-:$(drive_default_display)}
RUNTIME=$(mktemp -d /tmp/wmaker-opacity-step-test.XXXXXX)
WMHOME="$RUNTIME/home"
PIDFILE="$RUNTIME/pids"
LOG=/tmp/opacity-step-drive.log
WMLIBS="$ROOT/WINGs/.libs:$ROOT/wrlib/.libs"
WMAKERMSG="$ROOT/util/.libs/wmakermsg"
SOCKET=
: > "$PIDFILE"
: > "$LOG"

PASSED=0
FAILED=0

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

# send two identical actions in one IPC command, they are dispatched
# back-to-back so the second lands well inside the 50 ms throttle window
ipc_double_action() {
	DISPLAY=$DPY XID="$1" SOCKET="$SOCKET" ACTION="$2" python3 - >>"$LOG" 2>&1 <<'EOF'
import os, socket, struct

sock_path = os.environ['SOCKET']
action = os.environ['ACTION']
xid = os.environ['XID']
body = ('(("action", "%s", "%s"), ("action", "%s", "%s"))'
        % (action, xid, action, xid)).encode()
hdr = b'wmaker0\n' + struct.pack('<II', len(body), 0)

s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
s.connect(sock_path)
s.sendall(hdr + body)
hdr = b''
while len(hdr) < 16:
    chunk = s.recv(16 - len(hdr))
    if not chunk:
        break
    hdr += chunk
if len(hdr) == 16:
    _magic, length, _type = struct.unpack('<8sII', hdr)
    payload = b''
    remaining = length
    while remaining > 0:
        chunk = s.recv(remaining)
        if not chunk:
            break
        payload += chunk
        remaining -= len(chunk)
else:
    pass
s.close()
EOF
}

wait_frame_opacity() {
	_xf=$1; _want=$2
	[ "$(frame_opacity "$_xf" 2>/dev/null | tail -1)" = "$_want" ]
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

for tool in Xvfb xdpyinfo xterm python3 wmakermsg; do
	command -v "$tool" >/dev/null 2>&1 || skip_all "$tool not installed"
done
python3 -c 'import Xlib' 2>/dev/null || skip_all "python3-xlib not installed"
[ -x "$ROOT/src/.libs/wmaker" ] || skip_all "wmaker not built"
[ -x "$WMAKERMSG" ] || skip_all "util/.libs/wmakermsg not built"

if DISPLAY=$DPY xdpyinfo >/dev/null 2>&1; then
	echo "display $DPY is already in use, set OPACITY_STEP_DRIVE_DISPLAY" >&2
	exit 77
fi

mkdir -p "$WMHOME/Defaults" "$WMHOME/Library/WindowMaker"
cat >"$WMHOME/Defaults/WindowMaker" <<'EOF'
{
  DisableDock = YES;
  DisableClip = YES;
  DisableDrawers = YES;
}
EOF

export WMAKER_USER_ROOT="$WMHOME"
unset WMAKER_USER_XDG
export XDG_RUNTIME_DIR="$RUNTIME"
unset WMAKER_IPC_SOCKET

EXP_85=$(python3 -c "print((85 * 4294967295 + 50) // 100)")
EXP_90=$(python3 -c "print((90 * 4294967295 + 50) // 100)")
EXP_95=$(python3 -c "print((95 * 4294967295 + 50) // 100)")
EXP_100=$(python3 -c "print((100 * 4294967295 + 50) // 100)")

note "start Xvfb $DPY"
Xvfb "$DPY" -screen 0 1024x768x24 -ac -noreset >>"$LOG" 2>&1 &
XVFB_PID=$!
echo "$XVFB_PID" >> "$PIDFILE"
xvfb_ready() {
	kill -0 "$XVFB_PID" 2>/dev/null || return 1
	DISPLAY=$DPY xdpyinfo >/dev/null 2>&1
}
wait_for 40 xvfb_ready || fatal "Xvfb failed to start"

note "IPC opacity actions step and throttle"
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

msg action OpacityDown "$XID"
if wait_for 40 wait_frame_opacity "$XID" "$EXP_95"; then
	record_pass "first OpacityDown steps to 95%"
else
	record_fail "first OpacityDown steps to 95% (got $(frame_opacity "$XID" | tail -1))"
fi

sleep 0.15
ipc_double_action "$XID" OpacityDown
sleep 0.3
if [ "$(frame_opacity "$XID" | tail -1)" = "$EXP_90" ]; then
	record_pass "back-to-back actions in one command: only the first steps"
else
	record_fail "back-to-back actions in one command: only the first steps (got $(frame_opacity "$XID" | tail -1))"
fi

sleep 0.15
msg action OpacityDown "$XID"
if wait_for 40 wait_frame_opacity "$XID" "$EXP_85"; then
	record_pass "OpacityDown 150ms later steps to 85%"
else
	record_fail "OpacityDown 150ms later steps to 85% (got $(frame_opacity "$XID" | tail -1))"
fi

sleep 0.15
msg action OpacityUp "$XID"
if wait_for 40 wait_frame_opacity "$XID" "$EXP_90"; then
	record_pass "OpacityUp steps back to 90%"
else
	record_fail "OpacityUp steps back to 90% (got $(frame_opacity "$XID" | tail -1))"
fi

sleep 0.15
msg action OpacityUp "$XID"
if wait_for 40 wait_frame_opacity "$XID" "$EXP_95"; then
	record_pass "OpacityUp steps to 95%"
else
	record_fail "OpacityUp steps to 95% (got $(frame_opacity "$XID" | tail -1))"
fi

sleep 0.15
msg action OpacityUp "$XID"
if wait_for 40 wait_frame_opacity "$XID" "$EXP_100"; then
	record_pass "OpacityUp steps to 100%"
else
	record_fail "OpacityUp steps to 100% (got $(frame_opacity "$XID" | tail -1))"
fi

msg action OpacityReset "$XID"
if wait_for 40 [ "$(frame_opacity "$XID" | tail -1)" = "-1" ]; then
	record_pass "OpacityReset clears the frame opacity property"
else
	record_fail "OpacityReset clears the frame opacity property (got $(frame_opacity "$XID" | tail -1))"
fi

stop_wmaker

if [ "$FAILED" -ne 0 ]; then
	printf '%d failure(s), see %s\n' "$FAILED" "$LOG" >&2
	exit 1
fi
printf 'PASS - opacity IPC drive (%d checks)\n' "$PASSED"
exit 0
