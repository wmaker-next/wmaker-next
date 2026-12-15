#!/bin/sh
# Drive the wmcompd pause/resume control paths on a two-screen Zaphod
# display: an explicit --pause must stay in effect across reconnect
# intervals while wmaker is active on both screens, and only an
# explicit --resume may lift it. A wmaker shutdown pause must still
# auto-resume once wmaker answers again (covered separately by the
# shutdown path review; this fixture pins the manual-pause rule).
set -u

ROOT=$(cd "$(dirname "$0")/.." && pwd)
. "$ROOT/test/drive-common.sh"
DPY=${COMP_PAUSE_DRIVE_DISPLAY:-:$(drive_default_display)}
RUNTIME=$(mktemp -d /tmp/wmaker-comp-pause-test.XXXXXX)
WMHOME="$RUNTIME/home"
PIDFILE="$RUNTIME/pids"
LOG=${COMP_PAUSE_DRIVE_LOG:-$(mktemp /tmp/comp-pause-drive.XXXXXX)}
COMPLOG="$RUNTIME/wmcompd.log"
COMPPID="$RUNTIME/comp.pid"

PASSED=0
FAILED=0

: > "$PIDFILE"
: > "$LOG"
: > "$COMPLOG"

cleanup() {
	if [ "$FAILED" -ne 0 ]; then
		cp "$COMPLOG" /tmp/comp-pause-drive-wmcompd.log 2>/dev/null
	fi
	while read -r p; do
		[ -n "$p" ] && kill "$p" 2>/dev/null
	done < "$PIDFILE"
	rm -rf "$RUNTIME"
}
trap cleanup EXIT

note() { printf '\n=== %s ===\n' "$*" | tee -a "$LOG"; }
ok()   { PASSED=$((PASSED + 1)); printf 'PASS: %s\n' "$*" | tee -a "$LOG"; }
fail() { FAILED=$((FAILED + 1)); printf 'FAIL: %s\n' "$*" | tee -a "$LOG"; }
fatal() { printf 'FATAL: %s\n' "$*" | tee -a "$LOG"; [ -f "$COMPLOG" ] && { printf '%s\n' '--- wmcompd log ---' | tee -a "$LOG"; tail -60 "$COMPLOG" | tee -a "$LOG"; }; exit 1; }
check() {
	cd_desc=$1; shift
	if "$@"; then ok "$cd_desc"; else fail "$cd_desc"; fi
}
wait_for() {
	n=$1; shift
	while [ "$n" -gt 0 ]; do "$@" && return 0; sleep 0.1; n=$((n - 1)); done
	return 1
}

compid_log() {
	grep -c "$1" "$COMPLOG" 2>/dev/null
}
screen_paused_logged() {
	[ "$(compid_log "screen $1: compositing paused")" -ge 1 ]
}
paused_logged() {
	[ "$(compid_log '^wmcompd: compositing paused')" -ge 1 ]
}
resumed_logged() {
	[ "$(compid_log '^wmcompd: compositing resumed')" -ge 1 ]
}
compd_running() {
	kill -0 "$(cat "$COMPPID" 2>/dev/null)" 2>/dev/null
}
send_ctrl() {
	DISPLAY="$DPY.0" LD_LIBRARY_PATH="$WMLIBS${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
		"$WMCOMPD" "$1" >>"$LOG" 2>&1
}

WMLIBS="$ROOT/WINGs/.libs:$ROOT/wrlib/.libs"
WMCOMPD="$ROOT/util/.libs/wmcompd"
WMAKERMSG="$ROOT/util/.libs/wmakermsg"

for tool in Xvfb xdpyinfo xsetroot grep awk; do
	command -v "$tool" >/dev/null 2>&1 || { printf 'SKIP: %s not installed\n' "$tool"; exit 77; }
done
[ -x "$WMCOMPD" ] || { printf 'SKIP: util/.libs/wmcompd not built (--disable-wmcompd?)\n'; exit 77; }
[ -x "$WMAKERMSG" ] || { printf 'SKIP: util/.libs/wmakermsg not built\n'; exit 77; }
[ -x "$ROOT/src/.libs/wmaker" ] || { printf 'SKIP: src/.libs/wmaker not built\n'; exit 77; }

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
  OpaqueMove = NO;
  MoveDisplay = None;
  MinWorkspaceCount = 1;
}
DOMAIN
cat >"$WMHOME/Defaults/WCompositor" <<'DOMAIN'
{
  ShowFrameShadow = NO;
  ShowDockShadow = NO;
  ShowPopupShadow = NO;
  InactiveOpacity = 100;
}
DOMAIN

if DISPLAY=$DPY xdpyinfo >/dev/null 2>&1; then
	echo "display $DPY is already in use, set COMP_PAUSE_DRIVE_DISPLAY" >&2
	exit 77
fi

note "start Xvfb $DPY with two screens"
Xvfb "$DPY" -screen 0 800x600x24 -screen 1 640x480x24 -ac -noreset >>"$LOG" 2>&1 &
XVFB_PID=$!
echo "$XVFB_PID" >> "$PIDFILE"
wait_for 40 sh -c "kill -0 $XVFB_PID 2>/dev/null && DISPLAY=$DPY xdpyinfo >/dev/null 2>&1" \
	|| fatal "Xvfb failed to start"

DISPLAY=$DPY.0 xsetroot -solid 'rgb:20/60/a0' >>"$LOG" 2>&1 || fatal "xsetroot screen 0 failed"
DISPLAY=$DPY.1 xsetroot -solid 'rgb:a0/60/20' >>"$LOG" 2>&1 || fatal "xsetroot screen 1 failed"

note "start wmaker on both screens"
LD_LIBRARY_PATH="$WMLIBS${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
	ASAN_OPTIONS="$(drive_asan_options)" \
	DISPLAY=$DPY \
	"$ROOT/src/.libs/wmaker" --for-real >>"$LOG" 2>&1 &
WMAKER_PID=$!
echo "$WMAKER_PID" >> "$PIDFILE"
n=0
while [ "$n" -lt 120 ]; do
	DISPLAY=$DPY.0 LD_LIBRARY_PATH="$WMLIBS${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
		"$WMAKERMSG" -q get_workspaces >/dev/null 2>&1 \
	&& DISPLAY=$DPY.1 LD_LIBRARY_PATH="$WMLIBS${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
		"$WMAKERMSG" -q get_workspaces >/dev/null 2>&1 \
	&& break
	sleep 0.25
	n=$((n + 1))
done
[ "$n" -lt 120 ] || fatal "wmaker IPC did not come up on both screens"

note "start wmcompd"
LD_LIBRARY_PATH="$WMLIBS${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
	DISPLAY=$DPY \
	"$WMCOMPD" --debug >"$COMPLOG" 2>&1 < /dev/null &
COMP_PID=$!
echo "$COMP_PID" > "$COMPPID"
echo "$COMP_PID" >> "$PIDFILE"
wait_for 50 compd_running || fatal "wmcompd died at startup"
wait_for 80 sh -c "grep -q 'screen 0: subscribed to compositor events' '$COMPLOG'" \
	|| fatal "wmcompd did not subscribe on screen 0"
wait_for 80 sh -c "grep -q 'screen 1: subscribed to compositor events' '$COMPLOG'" \
	|| fatal "wmcompd did not subscribe on screen 1"

note "explicit pause stays in effect while wmaker is active"
send_ctrl --pause || fatal "wmcompd --pause returned nonzero"
wait_for 50 paused_logged || fatal "wmcompd did not log the pause"
wait_for 20 screen_paused_logged 0 || fatal "screen 0 was not torn down"
wait_for 20 screen_paused_logged 1 || fatal "screen 1 was not torn down"
before_resumed=$(compid_log '^wmcompd: compositing resumed')

# with wmaker active the IPC stream never drops, so the old code
# resumed on the very next main loop pass; give it many
sleep 3
check "no auto-resume while paused with wmaker active" \
	[ "$(compid_log '^wmcompd: compositing resumed')" -eq "$before_resumed" ]

note "resume is honored on command"
send_ctrl --resume || fatal "wmcompd --resume returned nonzero"
wait_for 50 resumed_logged || fatal "wmcompd did not log the resume"
after_resume=$(compid_log '^wmcompd: compositing resumed')
check "resume logged exactly once" [ "$after_resume" -eq $((before_resumed + 1)) ]

note "second pause/resume cycle behaves the same"
send_ctrl --pause || fatal "second wmcompd --pause returned nonzero"
wait_for 50 paused_logged || fatal "wmcompd did not log the second pause"
sleep 2
check "second pause persists" [ "$(compid_log '^wmcompd: compositing resumed')" -eq "$after_resume" ]
send_ctrl --resume || fatal "second wmcompd --resume returned nonzero"
wait_for 50 sh -c "test \"\$(grep -c '^wmcompd: compositing resumed' '$COMPLOG')\" -eq $((after_resume + 1))" \
	|| fatal "wmcompd did not log the second resume"

note "comp pause drive summary"
printf 'PASS: %s, FAIL: %s\n' "$PASSED" "$FAILED" | tee -a "$LOG"
[ "$FAILED" -eq 0 ]
