#!/bin/sh
# Exercise the system control OSD end to end under Xvfb.
#
# scr->control_osd is created and realized at startup but left
# unmapped. osd-* IPC verbs map it at SystemControlOSDPosition with
# the latest frame winning, the hide timer restarts per command, and
# osd-hide plus display-power off unmap it. The test asserts on map
# state, override-redirect, topleft +8+8 placement, bar fill sampling
# at 0/50/100, kind-scoped hide, and timer restart.
set -u

ROOT=$(cd "$(dirname "$0")/.." && pwd)
. "$ROOT/test/drive-common.sh"
DPY=${OSD_CONTROL_DRIVE_DISPLAY:-:$(drive_default_display)}
RUNTIME=$(mktemp -d /tmp/wmaker-osd-control-test.XXXXXX)
WMHOME="$RUNTIME/home"
PIDFILE="$RUNTIME/pids"
LOG=${OSD_CONTROL_DRIVE_LOG:-/tmp/osd-control-drive.log}
WMLIBS="$ROOT/WINGs/.libs:$ROOT/wrlib/.libs"
WMAKERMSG="$ROOT/util/.libs/wmakermsg"
SOCKET=

PASSED=0
FAILED=0
WMAKER_PID=
OSD_XID=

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
fatal() { printf 'FATAL: %s\n' "$*" | tee -a "$LOG"; exit 1; }
skip_all() { printf 'SKIP: %s\n' "$*" | tee -a "$LOG"; exit 77; }

record_pass() { PASSED=$((PASSED + 1)); printf 'PASS: %s\n' "$*" | tee -a "$LOG"; }
record_fail() { FAILED=$((FAILED + 1)); printf 'FAIL: %s\n' "$*" | tee -a "$LOG"; }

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
	wf_n=$1
	shift
	while [ "$wf_n" -gt 0 ]; do
		"$@" && return 0
		sleep 0.1
		wf_n=$((wf_n - 1))
		done
	return 1
}

pid_gone() { ! kill -0 "$1" 2>/dev/null; }

msg() {
	LD_LIBRARY_PATH="$WMLIBS${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
		"$WMAKERMSG" -s "$SOCKET" "$@"
}
ipc_ready() { msg -q get_version >/dev/null 2>&1; }

mapped_children() {
	DISPLAY=$DPY xwininfo -root -children 2>/dev/null \
		| awk '$1 ~ /^0x/ { print $1 }' \
		| while read -r mc_id; do
			DISPLAY=$DPY xwininfo -id "$mc_id" 2>/dev/null \
				| grep -q 'Map State: IsViewable' \
				&& printf '%s\n' "$mc_id"
		done | sort
}

BASEFILE="$RUNTIME/base-mapped"
snapshot_base() { mapped_children > "$BASEFILE"; }
new_since_base() { mapped_children | grep -vxF -f "$BASEFILE"; }
no_new_mapped() { [ -z "$(new_since_base)" ]; }

osd_info() { DISPLAY=$DPY xwininfo -id "$OSD_XID" 2>/dev/null; }
osd_mapped() { osd_info | grep -q 'Map State: IsViewable'; }
osd_unmapped() { osd_info | grep -q 'Map State: IsUnMapped'; }
osd_width() { osd_info | awk '/^ *Width:/ { print $2 }'; }
osd_height() { osd_info | awk '/^ *Height:/ { print $2 }'; }
osd_override_redirect() { osd_info | grep -q 'Override Redirect.*yes'; }
osd_at_8_8() {
	osd_info | grep -q 'Absolute upper-left X: *8$' \
		&& osd_info | grep -q 'Absolute upper-left Y: *8$'
}
osd_wide_enough() {
	ow_now=$(osd_width)
	[ -n "$ow_now" ] && [ "$ow_now" -ge 280 ]
}

dark_count() {
	DISPLAY=$DPY import -window "$OSD_XID" txt:- 2>/dev/null \
		| awk -F'[(,) ]+' '/^[0-9]+,[0-9]+:/ { if ($3 + $4 + $5 < 75000) c++ } END { print c + 0 }'
}

px_dark() {
	DISPLAY=$DPY import -window "$OSD_XID" -crop "4x4+$1+$2" +repage txt:- 2>/dev/null \
		| awk -F'[(,) ]+' '/^0,0:/ { exit !($3 + $4 + $5 < 75000) }'
}

px_light() { ! px_dark "$@"; }

write_domain() {
	cat > "$WMHOME/Defaults/WindowMaker" <<EOF
{
  SystemControlOSDPosition = topleft;
  SystemControlOSDTimeout = 1200;
}
EOF
	cat > "$WMHOME/Defaults/WMRootMenu" <<'EOF'
("osd-control-drive", ("Exit", EXIT))
EOF
}

start_wmaker() {
	LD_LIBRARY_PATH="$WMLIBS${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
	ASAN_OPTIONS="$(drive_asan_options)" \
	DISPLAY=$DPY \
	"$ROOT/src/.libs/wmaker" --for-real >>"$LOG" 2>&1 &
	WMAKER_PID=$!
	echo "$WMAKER_PID" >> "$PIDFILE"
	SOCKET=$(LD_LIBRARY_PATH="$WMLIBS${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
		DISPLAY=$DPY "$WMAKERMSG" --get-socketpath)
	wait_for 120 ipc_ready
}

stop_wmaker() {
	[ -n "$WMAKER_PID" ] || return 0
	kill -TERM "$WMAKER_PID" 2>/dev/null
	wait_for 50 pid_gone "$WMAKER_PID"
	WMAKER_PID=
}

finish() {
	finish_total=$((PASSED + FAILED))
	note "OSD control drive summary"
	printf 'PASS: %d, FAIL: %d\n' "$PASSED" "$FAILED" | tee -a "$LOG"
	[ "$FAILED" -eq 0 ] && [ "$finish_total" -gt 0 ]
}

for tool in Xvfb xdpyinfo xwininfo xprop import; do
	command -v "$tool" >/dev/null 2>&1 || skip_all "$tool not installed"
done
[ -x "$ROOT/src/.libs/wmaker" ] || skip_all "src/.libs/wmaker not built"
[ -x "$WMAKERMSG" ] || skip_all "util/.libs/wmakermsg not built"

mkdir -p "$WMHOME/Defaults" "$WMHOME/Library/WindowMaker"
export WMAKER_USER_ROOT="$WMHOME"
unset WMAKER_USER_XDG
export XDG_RUNTIME_DIR="$RUNTIME"
unset WMAKER_IPC_SOCKET

if DISPLAY=$DPY xdpyinfo >/dev/null 2>&1; then
	echo "display $DPY is already in use, set OSD_CONTROL_DRIVE_DISPLAY to a free one" >&2
	exit 77
fi

note "start Xvfb $DPY"
Xvfb "$DPY" -screen 0 1024x768x24 -noreset -ac >>"$LOG" 2>&1 &
XVFB_PID=$!
echo "$XVFB_PID" >> "$PIDFILE"
xvfb_ready() {
	kill -0 "$XVFB_PID" 2>/dev/null || fatal "Xvfb exited early"
	DISPLAY=$DPY xdpyinfo >/dev/null 2>&1
}
wait_for 40 xvfb_ready || fatal "Xvfb failed to start"

note "control OSD position topleft timeout 1200"
write_domain
start_wmaker || fatal "wmaker did not come up"
sleep 0.5
snapshot_base

note "osd-display maps the frame"
msg -q osd-display 70 - - Brightness >/dev/null 2>&1 \
	|| fatal "osd-display command failed"
new_mapped() {
	NEW=$(new_since_base)
	[ -n "$NEW" ]
}
wait_for 20 new_mapped || fatal "no new top-level mapped after osd-display"
NCOUNT=$(printf '%s\n' "$NEW" | grep -c '^0x')
check "exactly one new mapped top-level" [ "$NCOUNT" -eq 1 ]
OSD_XID=$(printf '%s\n' "$NEW" | head -n 1)

osd_info >> "$LOG"
check "control OSD is override-redirect" osd_override_redirect
check "control OSD at topleft +8+8" osd_at_8_8
check "control OSD at least 280px wide" osd_wide_enough

note "bar fill grows with the value"
msg -q osd-display 0 - - Brightness >/dev/null 2>&1
sleep 0.25
C0=$(dark_count)
msg -q osd-display 50 - - Brightness >/dev/null 2>&1
sleep 0.25
C50=$(dark_count)
msg -q osd-display 100 - - Brightness >/dev/null 2>&1
sleep 0.25
C100=$(dark_count)
printf 'dark counts: 0=%s 50=%s 100=%s\n' "$C0" "$C50" "$C100" >> "$LOG"
check "bar dark samples increase with value" \
	[ "$C0" -lt "$C50" ] && [ "$C50" -lt "$C100" ]

note "media frame reuses the same window and draws no bar"
msg -q osd-media playing Track Artist Album - >/dev/null 2>&1
sleep 0.25
CMEDIA=$(dark_count)
printf 'media dark count: %s\n' "$CMEDIA" >> "$LOG"
check "same OSD still mapped for media" osd_mapped
check "media frame dark count below full bar" [ "$CMEDIA" -lt "$C100" ]

note "kind-scoped hide"
msg -q osd-hide display >/dev/null 2>&1
sleep 0.3
check "mismatched kind hide leaves media frame mapped" osd_mapped
msg -q osd-hide media >/dev/null 2>&1
wait_for 20 osd_unmapped
check "matching kind hide unmaps" osd_unmapped

note "hide timer restarts per command"
msg -q osd-audio 40 NO Volume >/dev/null 2>&1
wait_for 20 osd_mapped || fatal "audio frame did not map"
sleep 0.8
msg -q osd-audio 41 NO Volume >/dev/null 2>&1
sleep 0.8
check "still mapped 0.8s after the second command" osd_mapped
wait_for 30 osd_unmapped
check "unmapped after the restarted timeout" osd_unmapped

note "rapid replacement keeps one window"
for i in 1 2 3 4 5; do
	msg -q osd-display $((i * 10)) - - Brightness >/dev/null 2>&1
done
sleep 0.3
NCOUNT=$(new_since_base | grep -c '^0x')
check "exactly one mapped control OSD after rapid commands" [ "$NCOUNT" -eq 1 ]
check "still mapped after rapid commands" osd_mapped

note "display off hides and suppresses mapping"
msg -q display-power off >/dev/null 2>&1
wait_for 20 osd_unmapped
check "display-power off unmaps the control OSD" osd_unmapped
msg -q osd-display 70 - - Brightness >/dev/null 2>&1
check "osd-display while off still replies success" [ $? -eq 0 ]
sleep 0.3
check "nothing mapped while display is off" osd_unmapped
msg -q display-power on >/dev/null 2>&1

note "vertical bar orientation"
stop_wmaker
cat > "$WMHOME/Defaults/WindowMaker" <<EOF
{
  SystemControlOSDPosition = topleft;
  SystemControlOSDTimeout = 1200;
  SystemControlOSDBarOrientation = vertical;
}
EOF
start_wmaker || fatal "wmaker did not come up"
sleep 0.5
snapshot_base
msg -q osd-audio 0 NO Volume >/dev/null 2>&1
wait_for 20 new_mapped || fatal "no mapped OSD in vertical mode"
OSD_XID=$(printf '%s\n' "$NEW" | head -n 1)
VW=$(osd_width)
VH=$(osd_height)
C0=$(dark_count)
msg -q osd-audio 50 NO Volume >/dev/null 2>&1
sleep 0.25
C50=$(dark_count)
msg -q osd-audio 100 NO Volume >/dev/null 2>&1
sleep 0.25
C100=$(dark_count)
printf 'vertical dark counts: 0=%s 50=%s 100=%s\n' "$C0" "$C50" "$C100" >> "$LOG"
check "vertical bar dark samples increase with value" \
	[ "$C0" -lt "$C50" ] && [ "$C50" -lt "$C100" ]
msg -q osd-audio 20 NO Volume >/dev/null 2>&1
sleep 0.25
check "vertical bar bottom dark at 20" px_dark $((VW / 2 - 2)) $((VH - 80))
check "vertical bar top light at 20" px_light $((VW / 2 - 2)) 10
msg -q osd-audio 100 NO Volume >/dev/null 2>&1
sleep 0.25
check "vertical bar top dark at 100" px_dark $((VW / 2 - 2)) 10

note "media OSD disabled keeps other frames"
stop_wmaker
cat > "$WMHOME/Defaults/WindowMaker" <<EOF
{
  SystemControlOSDPosition = topleft;
  SystemControlOSDTimeout = 1200;
  SystemControlMediaOSD = NO;
}
EOF
start_wmaker || fatal "wmaker did not come up"
sleep 0.5
snapshot_base
msg -q osd-media playing Track Artist Album - >/dev/null 2>&1
mrc=$?
check "media verb still replies success while disabled" [ "$mrc" -eq 0 ]
sleep 0.3
check "no frame mapped for disabled media OSD" no_new_mapped
msg -q osd-audio 40 NO Volume >/dev/null 2>&1
wait_for 20 new_mapped || fatal "no mapped OSD with media OSD disabled"
OSD_XID=$(printf '%s\n' "$NEW" | head -n 1)
check "audio frame still maps while media OSD disabled" osd_mapped
msg -q osd-media paused Other Artist Album - >/dev/null 2>&1
sleep 0.3
check "disabled media verb leaves audio frame mapped" osd_mapped

stop_wmaker
finish
