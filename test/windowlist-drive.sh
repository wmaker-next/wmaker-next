#!/bin/sh
# Drive the F11 window list with windows on one and on multiple workspaces
set -u

ROOT=$(cd "$(dirname "$0")/.." && pwd)
. "$ROOT/test/drive-common.sh"
DPY=${WINDOWLIST_DRIVE_DISPLAY:-:$(drive_default_display)}
RUNTIME=$(mktemp -d /tmp/windowlist-drive.XXXXXX)
WMHOME="$RUNTIME/home"
PIDFILE="$RUNTIME/pids"
LOG=/tmp/windowlist-drive.log
WMLIBS="$ROOT/WINGs/.libs:$ROOT/wrlib/.libs"
WMAKERMSG="$ROOT/util/.libs/wmakermsg"
SOCKET=
: > "$PIDFILE"
: > "$LOG"

PASSED=0
FAILED=0

cleanup() {
	DISPLAY=$DPY xdotool key Escape 2>/dev/null
	while read -r p; do
		[ -n "$p" ] && kill "$p" 2>/dev/null
	done < "$PIDFILE"
	rm -rf "$RUNTIME"
}
trap cleanup EXIT

note() { printf '\n=== %s ===\n' "$*" | tee -a "$LOG"; }
ok()   { PASSED=$((PASSED + 1)); printf 'PASS: %s\n' "$*" | tee -a "$LOG"; }
fail() { FAILED=$((FAILED + 1)); printf 'FAIL: %s\n' "$*" | tee -a "$LOG"; }
fatal() { printf 'FATAL: %s\n' "$*" | tee -a "$LOG"; exit 1; }
skip_all() { printf 'SKIP: %s\n' "$*" | tee -a "$LOG"; exit 77; }

check() {
	cd_desc=$1; shift
	if "$@"; then ok "$cd_desc"; else fail "$cd_desc"; fi
}

wait_for() {
	n=$1; shift
	while [ "$n" -gt 0 ]; do "$@" && return 0; sleep 0.1; n=$((n - 1)); done
	return 1
}
pid_gone() { ! kill -0 "$1" 2>/dev/null; }

xdo() { DISPLAY=$DPY xdotool "$@"; }

msg() {
	LD_LIBRARY_PATH="$WMLIBS${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
		"$WMAKERMSG" -s "$SOCKET" "$@"
}
ipc_ready() { msg -q get_version >/dev/null 2>&1; }

active_window() {
	DISPLAY=$DPY xprop -root _NET_ACTIVE_WINDOW 2>/dev/null \
		| sed -n 's/.*_NET_ACTIVE_WINDOW(WINDOW): window id #//p' \
		| tr -d ' '
}
active_is() { [ "$(active_window)" = "$1" ]; }

current_desktop() {
	DISPLAY=$DPY xprop -root _NET_CURRENT_DESKTOP 2>/dev/null \
		| sed -n 's/.*_NET_CURRENT_DESKTOP(CARDINAL) = \([0-9]*\).*/\1/p'
}
desktop_is() { [ "$(current_desktop)" = "$1" ]; }

visible_or_count() {
	_n=$(xdo search --onlyvisible --name "" 2>/dev/null | wc -l)
	if [ "$_n" -eq 0 ]; then
	_n=$(visible_window_count)
	fi
	echo "$_n"
}
visible_gt() { [ "$(visible_or_count)" -gt "$1" ]; }

win_entry() {
	msg get_windows 2>/dev/null | awk '{gsub(/\}, *\{/, "\n{"); print}' | grep -F "id = $1;"
}
win_mask() {
	win_entry "$1" | sed -n 's/.*workspaces = (\([^)]*\));.*/\1/p' | tr -d ' '
}
mask_is() { [ "$(win_mask "$1")" = "$2" ]; }

is_sticky() {
	DISPLAY=$DPY xprop -id "$1" _NET_WM_STATE 2>/dev/null \
		| grep -q '_NET_WM_STATE_STICKY'
}

find_client() {
	DISPLAY=$DPY xdotool search --name "^$1\$" 2>/dev/null | tail -n 1
}
spawn_term() {
	DISPLAY=$DPY xterm -title "$1" -geometry "$2" -e 'sleep 300' >>"$LOG" 2>&1 &
	echo "$!" >> "$PIDFILE"
	wait_for 60 sh -c "DISPLAY=$DPY xdotool search --name '^$1\$' 2>/dev/null | grep -q ." \
		|| fatal "$1 did not map"
	sleep 0.2
}

for tool in Xvfb xdpyinfo xdotool xprop xterm wmctrl xmodmap; do
	command -v "$tool" >/dev/null 2>&1 || skip_all "$tool not found"
done
[ -x "$ROOT/src/.libs/wmaker" ] || skip_all "wmaker not built"
[ -x "$WMAKERMSG" ] || skip_all "wmakermsg not built"

export WMAKER_USER_ROOT="$WMHOME"
unset WMAKER_USER_XDG
export XDG_RUNTIME_DIR="$RUNTIME"
unset WMAKER_IPC_SOCKET
mkdir -p "$WMHOME/Defaults" "$WMHOME/Library/WindowMaker"
cat >"$WMHOME/Defaults/WindowMaker" <<'EOF'
{
  DisableDock = YES;
  DisableClip = YES;
  DisableDrawers = YES;
  DisableSound = YES;
  WindowListKey = "F11";
}
EOF
cat >"$WMHOME/Defaults/WMState" <<'EOF'
{
  Workspaces = (
    { Name = "wsa"; },
    { Name = "wsb"; },
    { Name = "wsc"; }
  );
}
EOF

if DISPLAY=$DPY xdpyinfo >/dev/null 2>&1; then
	echo "display $DPY already in use, set WINDOWLIST_DRIVE_DISPLAY" >&2
	exit 77
fi
note "start Xvfb $DPY"
Xvfb "$DPY" -screen 0 1024x768x24 -ac -noreset >>"$LOG" 2>&1 &
XVFB_PID=$!
echo "$XVFB_PID" >> "$PIDFILE"
xvfb_ready() {
	kill -0 "$XVFB_PID" 2>/dev/null || fatal "Xvfb exited early"
	DISPLAY=$DPY xdpyinfo >/dev/null 2>&1
}
wait_for 40 xvfb_ready || fatal "Xvfb failed to start"

# xdotool by-name F11 never reaches the passive grab here so send the keycode
F11_KEYCODE=$(DISPLAY=$DPY xmodmap -pke 2>/dev/null \
	| awk '$1 == "keycode" && $4 == "F11" { print $2; exit }')
[ -n "$F11_KEYCODE" ] || fatal "could not resolve the F11 keycode"

note "start wmaker"
LD_LIBRARY_PATH="$WMLIBS${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
	ASAN_OPTIONS="$(drive_asan_options)" \
	DISPLAY=$DPY \
	"$ROOT/src/.libs/wmaker" --for-real >>"$LOG" 2>&1 &
WMAKER_PID=$!
echo "$WMAKER_PID" >> "$PIDFILE"
SOCKET=$(LD_LIBRARY_PATH="$WMLIBS${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
	DISPLAY=$DPY XDG_RUNTIME_DIR="$RUNTIME" "$WMAKERMSG" --get-socketpath)
wait_for 120 ipc_ready || fatal "wmaker did not come up"
sleep 0.3
check "baseline desktop is 0" desktop_is 0

spawn_term wl-a 60x8+40+40
spawn_term wl-b 60x8+120+40
spawn_term wl-c 60x8+200+40
spawn_term wl-d 60x8+280+40
A=$(find_client wl-a)
B=$(find_client wl-b)
C=$(find_client wl-c)
D=$(find_client wl-d)
[ -n "$A" ] && [ -n "$B" ] && [ -n "$C" ] && [ -n "$D" ] || fatal "could not resolve client ids"
A_HEX=$(printf '0x%x' "$A")
B_HEX=$(printf '0x%x' "$B")
C_HEX=$(printf '0x%x' "$C")
D_HEX=$(printf '0x%x' "$D")

msg -q -- window-workspace "$B_HEX" +1 || fatal "B +1 rejected"
msg -q -- window-workspace "$C_HEX" 1 || fatal "C move to 1 rejected"
DISPLAY=$DPY wmctrl -i -r "$D" -b add,sticky >>"$LOG" 2>&1
wait_for 30 is_sticky "$D" || fatal "D did not become omnipresent"
check "A mask is (0)" wait_for 100 mask_is "$A_HEX" 0
check "B mask is (0,1)" wait_for 100 mask_is "$B_HEX" 0,1
check "C mask is (1)" wait_for 100 mask_is "$C_HEX" 1

for w in "$A" "$B" "$C" "$D"; do
	xdo windowactivate "$w"
	sleep 0.2
done
msg -q workspace 0 || fatal "switch to ws0 rejected"
wait_for 30 desktop_is 0 || fatal "ws0 did not become current"

f11_open() {
	before=$(visible_or_count)
	_i=0
	while [ "$_i" -lt 10 ]; do
		xdo key "$F11_KEYCODE"
		wait_for 20 visible_gt "$before" && break
		_i=$((_i + 1))
	done
	[ "$_i" -lt 10 ] || fatal "F11 did not map the window list"
	sleep 0.2
}

f11_pick() {
	f11_open
	i=0
	while [ "$i" -lt "$1" ]; do
		xdo key Down
		sleep 0.1
		i=$((i + 1))
	done
	xdo key Return
	sleep 0.3
}

pick_and_check() {
	desc=$1
	downs=$2
	target=$3
	desktop=$4
	f11_pick "$downs"
	check "$desc focused" wait_for 30 active_is "$target"
	check "$desc keeps desktop $desktop" wait_for 30 desktop_is "$desktop"
}

note "entries in primary workspace order with the omnipresent window last"
pick_and_check "entry 0 is A" 1 "$A_HEX" 0
pick_and_check "entry 1 is multi-workspace B" 2 "$B_HEX" 0
pick_and_check "entry 2 is C from the other workspace" 3 "$C_HEX" 1
pick_and_check "entry 3 is omnipresent D" 4 "$D_HEX" 1

note "selection from a non-primary member workspace"
msg -q workspace 1 || fatal "switch to ws1 rejected"
wait_for 30 desktop_is 1 || fatal "ws1 did not become current"
pick_and_check "B from ws1 stays on ws1" 2 "$B_HEX" 1
pick_and_check "A from ws1 switches to ws0" 1 "$A_HEX" 0

note "Escape cancels without changing focus or workspace"
msg -q workspace 0 || fatal "switch to ws0 rejected"
wait_for 30 desktop_is 0 || fatal "ws0 did not become current"
xdo windowactivate "$A"
wait_for 30 active_is "$A_HEX" || fatal "A did not focus"
f11_open
xdo key Down
sleep 0.1
xdo key Down
sleep 0.1
xdo key Escape
sleep 0.3
check "Escape kept focus on A" active_is "$A_HEX"
check "Escape kept desktop 0" desktop_is 0

note "membership change re-sorts the entry"
msg -q -- window-workspace "$B_HEX" -0 || fatal "B -0 rejected"
wait_for 100 mask_is "$B_HEX" 1 || fail "B mask is not (1) after -0"
msg -q workspace 0 || fatal "switch to ws0 rejected"
pick_and_check "B now ahead of C on ws1" 2 "$B_HEX" 1
pick_and_check "C follows B" 3 "$C_HEX" 1
msg -q -- window-workspace "$B_HEX" 0 || fatal "B move to 0 rejected"
wait_for 100 mask_is "$B_HEX" 0 || fail "B mask is not (0) after move"
msg -q workspace 1 || fatal "switch to ws1 rejected"
pick_and_check "B moved back to the front" 1 "$B_HEX" 0

check "wmaker alive at the end" ipc_ready

note "window list drive summary"
printf 'PASS: %d, FAIL: %d\n' "$PASSED" "$FAILED" | tee -a "$LOG"
total=$((PASSED + FAILED))

msg -q exit >>"$LOG" 2>&1
wait_for 50 pid_gone "$WMAKER_PID"

[ "$FAILED" -eq 0 ] && [ "$total" -gt 0 ]
