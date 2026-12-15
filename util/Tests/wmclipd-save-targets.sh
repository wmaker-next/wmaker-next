#!/bin/sh

set -u

top_builddir=${top_builddir:-../..}
builddir=${builddir:-.}

DPY=${WMCLIPD_TEST_DISPLAY:-:95}
RUNTIME=$(mktemp -d /tmp/wmclipd-save-targets.XXXXXX) || exit 99
PIDFILE="$RUNTIME/pids"
LOG="$RUNTIME/log"
SOCKET="$RUNTIME/ipc.sock"
WMCLIPD="$top_builddir/util/wmclipd"
CLIPTEST="$builddir/wmclipd_cliptest"
WMLIBS="$top_builddir/WINGs/.libs:$top_builddir/wrlib/.libs"
XSVR=
DAEMON=
SAVER=
SAVER_WIN=
DAEMON_OWNER=
HAVE_PYTHON=
HAVE_XDOTOOL=

: > "$PIDFILE"
: > "$LOG"

stop_owned()
{
	pid=$1
	[ -n "$pid" ] || return 0
	grep -qx "$pid" "$PIDFILE" || return 1
	name=$(ps -p "$pid" -o comm= 2>/dev/null | tr -d ' ')
	[ -n "$name" ] || return 0
	[ "$(ps -p "$pid" -o comm= 2>/dev/null | tr -d ' ')" = "$name" ] || return 0
	if [ "$name" = Xvfb ]; then
		ps -p "$pid" -o args= 2>/dev/null | awk -v display="$DPY" \
			'{ for (i = 1; i <= NF; i++) if ($i == display) { found = 1; exit } } END { exit !found }' || return 1
	else
		ps eww -p "$pid" 2>/dev/null | grep -Fq "DISPLAY=$DPY" || return 1
	fi
	kill "$pid" 2>/dev/null || return 0
	wait "$pid" 2>/dev/null || true
}

cleanup()
{
	stop_owned "$SAVER" || true
	stop_owned "$DAEMON" || true
	stop_owned "$XSVR" || true
	while read -r pid; do
		stop_owned "$pid" || true
	done < "$PIDFILE"
	rm -rf "$RUNTIME"
}
trap cleanup EXIT

skip_all()
{
	printf 'SKIP: %s\n' "$*"
	exit 77
}

fail()
{
	printf 'FAIL: %s\n' "$*"
	tail -n 80 "$LOG"
	exit 1
}

wait_log()
{
	n=0
	while [ "$n" -lt 150 ]; do
		grep -qF "$1" "$LOG" && return 0
		sleep 0.1
		n=$((n + 1))
	done
	return 1
}

wait_owning_clipboard()
{
	n=0
	while [ "$n" -lt 150 ]; do
		grep -q 'owning CLIPBOARD$' "$LOG" && return 0
		sleep 0.1
		n=$((n + 1))
	done
	return 1
}

wait_count()
{
	pat=$1
	want=$2
	n=0
	while [ "$n" -lt 150 ]; do
		count=$(grep -cF "$pat" "$LOG" || true)
		[ "$count" -ge "$want" ] && return 0
		sleep 0.1
		n=$((n + 1))
	done
	return 1
}

log_count()
{
	grep -cF "$1" "$LOG" || true
}

start_daemon()
{
	: > "$LOG"
	DISPLAY=$DPY HOME="$RUNTIME" XDG_RUNTIME_DIR="$RUNTIME" \
	XDG_DATA_HOME="$RUNTIME/data" XDG_STATE_HOME="$RUNTIME/state" \
	WMAKER_IPC_SOCKET="$SOCKET" \
	LD_LIBRARY_PATH="$WMLIBS${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
		"$WMCLIPD" --clipboard --debug >>"$LOG" 2>&1 &
	DAEMON=$!
	echo "$DAEMON" >> "$PIDFILE"
	wait_log "monitoring CLIPBOARD and PRIMARY" ||
		fail "wmclipd did not start"
	if [ "${1:-}" != "no-manager" ]; then
		wait_log "owning CLIPBOARD_MANAGER" ||
			fail "wmclipd did not claim CLIPBOARD_MANAGER"
	fi
	DAEMON_OWNER=$(sed -n 's/.*owner window=\(0x[0-9a-f]*\).*/\1/p' \
		"$LOG" | head -n 1)
	[ -n "$DAEMON_OWNER" ] || fail "daemon owner window not reported"
}

stop_daemon()
{
	stop_owned "$DAEMON" || true
	DAEMON=
	DAEMON_OWNER=
}

start_saver()
{
	mode=$1
	block=${2:-}
	if [ -n "$block" ]; then
		DISPLAY=$DPY "$CLIPTEST" serve-saver "$mode" "$block" \
			>>"$LOG" 2>&1 &
	else
		DISPLAY=$DPY "$CLIPTEST" serve-saver "$mode" >>"$LOG" 2>&1 &
	fi
	SAVER=$!
	echo "$SAVER" >> "$PIDFILE"
	wait_log "saver ready" || fail "saver $mode did not start"
	SAVER_WIN=$(sed -n 's/.*saver ready win=\(0x[0-9a-f]*\).*/\1/p' \
		"$LOG" | tail -n 1)
	[ -n "$SAVER_WIN" ] || fail "saver window not reported"
}

stop_saver()
{
	stop_owned "$SAVER" || true
	SAVER=
	SAVER_WIN=
}

run_expect()
{
	desc=$1
	want=$2
	shift 2
	"$@" >>"$LOG" 2>&1
	rc=$?
	[ "$rc" -eq "$want" ] || fail "$desc rc=$rc want $want"
}

owner_of()
{
	out=$(DISPLAY=$DPY "$CLIPTEST" selection-owner "$1" 2>>"$LOG")
	rc=$?
	printf '%s' "${out#owner }"
	return $rc
}

assert_owner()
{
	desc=$1
	sel=$2
	want=$3
	got=$(owner_of "$sel") || fail "$desc cannot read owner of $sel"
	[ "$got" = "$want" ] || fail "$desc owner=$got want $want"
}

assert_text()
{
	file=$1
	expected=$2
	printf '%s' "$expected" > "$RUNTIME/expected"
	cmp -s "$file" "$RUNTIME/expected" ||
		fail "unexpected content in $file"
}

gen_pattern()
{
	file=$1
	bytes=$2
	[ -n "$HAVE_PYTHON" ] || return 0
	python3 -c "import sys; sys.stdout.buffer.write(bytes(i & 255 for i in range($bytes)))" > "$file"
}

check_pattern()
{
	file=$1
	bytes=$2
	got=$(wc -c < "$file")
	got=$(printf '%s' "$got" | tr -d ' ')
	[ "$got" = "$bytes" ] || fail "$file size $got want $bytes"
	if [ -n "$HAVE_PYTHON" ]; then
		gen_pattern "$RUNTIME/pattern" "$bytes"
		cmp -s "$file" "$RUNTIME/pattern" || fail "$file pattern mismatch"
	fi
}

read_ok()
{
	DISPLAY=$DPY "$CLIPTEST" read-selection CLIPBOARD "$1" "$2" >>"$LOG" 2>&1 ||
		fail "read-selection $1 failed"
}

read_refused()
{
	DISPLAY=$DPY "$CLIPTEST" read-selection CLIPBOARD "$1" "$RUNTIME/out" >>"$LOG" 2>&1
	rc=$?
	[ "$rc" -eq 10 ] || fail "read-selection $1 rc=$rc want refused"
}

wait_pid_rc()
{
	pid=$1
	want=$2
	desc=$3
	wait "$pid"
	rc=$?
	[ "$rc" -eq "$want" ] || fail "$desc rc=$rc want $want"
}

for tool in Xvfb xdpyinfo awk grep sed cmp wc pgrep ps; do
	command -v "$tool" >/dev/null 2>&1 || skip_all "$tool not installed"
done
command -v python3 >/dev/null 2>&1 && HAVE_PYTHON=1
command -v xdotool >/dev/null 2>&1 && HAVE_XDOTOOL=1
[ -x "$WMCLIPD" ] || skip_all "wmclipd not built"
[ -x "$CLIPTEST" ] || skip_all "wmclipd_cliptest not built"
if DISPLAY=$DPY xdpyinfo >/dev/null 2>&1; then
	skip_all "display $DPY is already in use"
fi

Xvfb "$DPY" -screen 0 800x600x24 -ac -noreset >>"$LOG" 2>&1 &
XSVR=$!
echo "$XSVR" >> "$PIDFILE"
n=0
while ! DISPLAY=$DPY xdpyinfo >/dev/null 2>&1; do
	n=$((n + 1))
	[ "$n" -lt 100 ] || fail "Xvfb did not start"
	sleep 0.1
done

start_daemon
start_saver happy
wait_log "history: added entry" || fail "eager capture did not finish"
assert_owner "cooperative owner kept" CLIPBOARD "$SAVER_WIN"
run_expect "happy save" 0 env DISPLAY=$DPY "$CLIPTEST" \
	request-save "UTF8_STRING,image/png"
grep -qF "saver conversion complete" "$LOG" ||
	fail "saver INCR transfer did not complete"
assert_owner "daemon took over" CLIPBOARD "$DAEMON_OWNER"
read_ok UTF8_STRING "$RUNTIME/utf8"
assert_text "$RUNTIME/utf8" "saved text
"
read_ok image/png "$RUNTIME/png"
check_pattern "$RUNTIME/png" 80000
targets_out=$(DISPLAY=$DPY "$CLIPTEST" read32-selection CLIPBOARD TARGETS 2>>"$LOG") ||
	fail "TARGETS read failed"
printf '%s\n' "$targets_out" >>"$LOG"
printf '%s' "$targets_out" | grep -q "len=3 " ||
	fail "saved TARGETS len is not 3"
run_expect "no-op subset save" 0 env DISPLAY=$DPY "$CLIPTEST" \
	request-save "UTF8_STRING"
run_expect "unavailable no-op target" 10 env DISPLAY=$DPY "$CLIPTEST" \
	request-save "UTF8_STRING,application/x-notoffered"
read_ok UTF8_STRING "$RUNTIME/utf8"
assert_text "$RUNTIME/utf8" "saved text
"
stop_saver
stop_daemon

start_daemon
start_saver happy
wait_log "history: added entry" || fail "currenttime eager capture missing"
run_expect "currenttime save" 0 env DISPLAY=$DPY "$CLIPTEST" \
	request-save "UTF8_STRING" current
read_ok UTF8_STRING "$RUNTIME/utf8"
assert_text "$RUNTIME/utf8" "saved text
"
stop_saver
stop_daemon

start_daemon
start_saver incr-targets
wait_log "saver targets incr complete" || fail "INCR TARGETS not served"
wait_log "history: added entry" || fail "INCR TARGETS eager capture missing"
assert_owner "INCR TARGETS cooperative kept" CLIPBOARD "$SAVER_WIN"
run_expect "INCR TARGETS save" 0 env DISPLAY=$DPY "$CLIPTEST" \
	request-save "UTF8_STRING"
read_ok UTF8_STRING "$RUNTIME/utf8"
assert_text "$RUNTIME/utf8" "saved text
"
stop_saver
stop_daemon

start_daemon
start_saver incr-targets-overlong
wait_log "saver targets served count=1104" || fail "overlong INCR TARGETS not served"
wait_log "history: added entry" || fail "overlong eager capture missing"
assert_owner "overlong cooperative kept" CLIPBOARD "$SAVER_WIN"
run_expect "overlong fallback save" 0 env DISPLAY=$DPY "$CLIPTEST" \
	request-save-none
read_ok UTF8_STRING "$RUNTIME/utf8"
assert_text "$RUNTIME/utf8" "saved text
"
read_ok image/png "$RUNTIME/png"
check_pattern "$RUNTIME/png" 80000
stop_saver
stop_daemon

start_daemon
start_saver fallback
wait_log "history: added entry" || fail "fallback eager capture missing"
run_expect "fallback save" 0 env DISPLAY=$DPY "$CLIPTEST" request-save-none
read_out=$(DISPLAY=$DPY "$CLIPTEST" read-selection CLIPBOARD UTF8_STRING "$RUNTIME/utf8" 2>>"$LOG") ||
	fail "fallback UTF8 read failed"
printf '%s\n' "$read_out" >>"$LOG"
printf '%s' "$read_out" | grep -q "type=0x1f" ||
	fail "fallback UTF8 returned type is not STRING"
assert_text "$RUNTIME/utf8" "fallback text
"
read_ok image/jpeg "$RUNTIME/jpeg"
check_pattern "$RUNTIME/jpeg" 4096
read_ok image/png "$RUNTIME/png"
check_pattern "$RUNTIME/png" 70000
read_ok "application/x-empty" "$RUNTIME/empty"
check_pattern "$RUNTIME/empty" 0
read_refused "application/x-format32"
read_refused "DELETE"
targets_out=$(DISPLAY=$DPY "$CLIPTEST" read32-selection CLIPBOARD TARGETS 2>>"$LOG") ||
	fail "fallback TARGETS read failed"
printf '%s' "$targets_out" | grep -q "len=5 " ||
	fail "fallback saved TARGETS len is not 5"
utf8_id=$(sed -n 's/.*saver direct served target=\(0x[0-9a-f]*\).*/\1/p' "$LOG" | head -n 1)
utf8_served=$(grep -c "saver direct served target=$utf8_id" "$LOG" || true)
[ "$utf8_served" = "1" ] || fail "duplicated target served $utf8_served times"
stop_saver
stop_daemon

start_daemon
start_saver happy
wait_log "history: added entry" || fail "validation eager capture missing"
run_expect "validation seed save" 0 env DISPLAY=$DPY "$CLIPTEST" \
	request-save "UTF8_STRING,image/png"
run_expect "badprop string" 10 env DISPLAY=$DPY "$CLIPTEST" \
	request-save-badprop string
run_expect "badprop atom8" 10 env DISPLAY=$DPY "$CLIPTEST" \
	request-save-badprop atom8
run_expect "badprop emptyatom" 10 env DISPLAY=$DPY "$CLIPTEST" \
	request-save-badprop emptyatom
run_expect "delete only list" 10 env DISPLAY=$DPY "$CLIPTEST" \
	request-save "DELETE"
run_expect "timestamp only list" 10 env DISPLAY=$DPY "$CLIPTEST" \
	request-save "TIMESTAMP"
run_expect "synthetic save" 10 env DISPLAY=$DPY "$CLIPTEST" \
	request-save-synthetic "UTF8_STRING"
assert_owner "validation preserved owner" CLIPBOARD "$DAEMON_OWNER"
read_ok UTF8_STRING "$RUNTIME/utf8"
assert_text "$RUNTIME/utf8" "saved text
"
stop_saver
stop_daemon

start_daemon
start_saver delay
DISPLAY=$DPY "$CLIPTEST" claim-clipboard-text "transition text" >>"$LOG" 2>&1 &
HELPER=$!
echo "$HELPER" >> "$PIDFILE"
wait_log "clipboard text ready" || fail "transition helper did not start"
sleep 3
run_expect "badprop after transition" 10 env DISPLAY=$DPY "$CLIPTEST" \
	request-save-badprop string
read_ok STRING "$RUNTIME/trans"
assert_text "$RUNTIME/trans" "transition text"
stop_owned "$HELPER" || true
stop_saver
stop_daemon

start_daemon
start_saver block-png "$RUNTIME/blockfile"
wait_log "history: added entry" || fail "block eager capture missing"
DISPLAY=$DPY "$CLIPTEST" request-save "UTF8_STRING,image/png" >>"$LOG" 2>&1 &
SAVE_PID=$!
echo "$SAVE_PID" >> "$PIDFILE"
wait_log "saver blocking png" || fail "saver did not block PNG conversion"
DISPLAY=$DPY "$CLIPTEST" claim-clipboard-text "blocker text" >>"$LOG" 2>&1 &
HELPER=$!
echo "$HELPER" >> "$PIDFILE"
wait_log "clipboard text ready" || fail "blocker did not start"
touch "$RUNTIME/blockfile"
wait_pid_rc "$SAVE_PID" 10 "mid-save owner change save"
wait_owning_clipboard || fail "daemon did not capture blocker generation"
assert_owner "daemon captured blocker generation" CLIPBOARD "$DAEMON_OWNER"
read_ok STRING "$RUNTIME/blocker"
assert_text "$RUNTIME/blocker" "blocker text"
read_refused image/png
stop_owned "$HELPER" || true
HELPER=
sleep 0.5
assert_owner "daemon kept blocker generation" CLIPBOARD "$DAEMON_OWNER"
read_ok STRING "$RUNTIME/blocker"
assert_text "$RUNTIME/blocker" "blocker text"
stop_saver
stop_daemon

start_daemon
start_saver reacquire
wait_log "history: added entry" || fail "reacquire eager capture missing"
run_expect "same-owner reacquire save" 10 env DISPLAY=$DPY "$CLIPTEST" \
	request-save "UTF8_STRING,image/png"
grep -qF "saver reacquired" "$LOG" || fail "saver did not reacquire"
assert_owner "reacquired owner retained" CLIPBOARD "$SAVER_WIN"
DISPLAY=$DPY "$CLIPTEST" read-selection PRIMARY STRING "$RUNTIME/primary" >>"$LOG" 2>&1 ||
	fail "PRIMARY read failed"
assert_text "$RUNTIME/primary" "primary mirror text"
stop_saver
wait_owning_clipboard || fail "daemon did not claim new generation"
read_ok image/png "$RUNTIME/png"
got=$(wc -c < "$RUNTIME/png" | tr -d ' ')
[ "$got" = "8192" ] || fail "new generation PNG size $got want 8192"
read_refused UTF8_STRING
stop_daemon

start_daemon
start_saver delay
wait_log "history: added entry" || fail "delay eager capture missing"
run_expect "late reply partial save" 0 env DISPLAY=$DPY "$CLIPTEST" \
	request-save "image/png,UTF8_STRING"
read_ok UTF8_STRING "$RUNTIME/utf8"
assert_text "$RUNTIME/utf8" "delay text
"
read_refused image/png
stop_saver
stop_daemon

: > "$LOG"
DISPLAY=$DPY "$CLIPTEST" manager-watch >>"$LOG" 2>&1 &
WATCHER=$!
echo "$WATCHER" >> "$PIDFILE"
wait_log "manager watcher ready" || fail "manager watcher did not start"
start_daemon
wait_log "MANAGER ts=" || fail "MANAGER announcement missing"
mgr_line=$(grep "MANAGER ts=" "$LOG" | tail -n 1)
mgr_ts=$(printf '%s' "$mgr_line" | sed -n 's/.*ts=\([0-9]*\).*/\1/p')
mgr_win=$(printf '%s' "$mgr_line" | sed -n 's/.*win=\(0x[0-9a-f]*\).*/\1/p')
[ -n "$mgr_ts" ] && [ -n "$mgr_win" ] || fail "MANAGER announcement incomplete"
targets_out=$(DISPLAY=$DPY "$CLIPTEST" read32-selection CLIPBOARD_MANAGER TARGETS 2>>"$LOG") ||
	fail "manager TARGETS read failed"
printf '%s' "$targets_out" | grep -q "format=32 len=3" ||
	fail "manager TARGETS shape unexpected"
ts_out=$(DISPLAY=$DPY "$CLIPTEST" read32-selection CLIPBOARD_MANAGER TIMESTAMP 2>>"$LOG") ||
	fail "manager TIMESTAMP read failed"
printf '%s' "$ts_out" | grep -q "format=32 len=1 values=$mgr_ts" ||
	fail "manager TIMESTAMP does not match announcement"
printf '%s' "$ts_out" | grep -q "type=0x13" ||
	fail "manager TIMESTAMP type is not INTEGER"
run_expect "stale manager clear" 0 env DISPLAY=$DPY "$CLIPTEST" \
	stale-clear manager
sleep 0.5
assert_owner "stale manager clear ignored" CLIPBOARD_MANAGER "$mgr_win"
DISPLAY=$DPY "$CLIPTEST" claim-manager >>"$LOG" 2>&1 &
REPLACER=$!
echo "$REPLACER" >> "$PIDFILE"
wait_log "manager claimed" || fail "replacement manager did not claim"
sleep 0.5
grep -qF "lost CLIPBOARD_MANAGER" "$LOG" ||
	fail "manager loss was not logged"
rep_win=$(sed -n 's/.*manager claimed win=\(0x[0-9a-f]*\).*/\1/p' "$LOG" | tail -n 1)
assert_owner "replacement manager owns" CLIPBOARD_MANAGER "$rep_win"
stop_owned "$REPLACER" || true
REPLACER=
sleep 0.5
got=$(owner_of CLIPBOARD_MANAGER || true)
[ "$got" = "0x0" ] || fail "wmclipd reclaimed CLIPBOARD_MANAGER got=$got"
stop_owned "$WATCHER" || true
WATCHER=
stop_daemon

: > "$LOG"
DISPLAY=$DPY "$CLIPTEST" claim-manager >>"$LOG" 2>&1 &
REPLACER=$!
echo "$REPLACER" >> "$PIDFILE"
wait_log "manager claimed" || fail "pre-existing manager did not claim"
start_daemon no-manager
grep -qF "owning CLIPBOARD_MANAGER" "$LOG" &&
	fail "wmclipd claimed over a pre-existing manager"
stop_owned "$REPLACER" || true
REPLACER=
stop_daemon

start_daemon
start_saver happy
wait_log "history: added entry" || fail "history eager capture missing"
mark=$(log_count "history: added entry")
run_expect "history subset save" 0 env DISPLAY=$DPY "$CLIPTEST" \
	request-save "UTF8_STRING"
sleep 0.5
now=$(log_count "history: added entry")
[ "$now" -eq $((mark + 1)) ] || fail "history entries $mark to $now"
stop_saver
stop_daemon

start_daemon
start_saver partial
wait_log "history: added entry" || fail "partial eager capture missing"
run_expect "partial save" 0 env DISPLAY=$DPY "$CLIPTEST" \
	request-save "UTF8_STRING,image/png"
read_ok UTF8_STRING "$RUNTIME/utf8"
assert_text "$RUNTIME/utf8" "partial text
"
read_refused image/png
stop_saver
stop_daemon

start_daemon
start_saver refuse-all
wait_log "saver ready" || fail "refuse-all saver missing"
sleep 1
run_expect "refuse-all save" 10 env DISPLAY=$DPY "$CLIPTEST" \
	request-save "UTF8_STRING"
assert_owner "refuse-all owner kept" CLIPBOARD "$SAVER_WIN"
stop_saver
stop_daemon

start_daemon
start_saver sizes
wait_log "history: added entry" || fail "sizes eager capture missing"
run_expect "sizes save" 0 env DISPLAY=$DPY "$CLIPTEST" request-save-none
for spec in "application/x-s1 100" "application/x-s2 200" "application/x-s4 400" \
	"application/x-s5 100" "application/x-s6 100" "application/x-s7 100" \
	"application/x-s8 100"; do
	set -- $spec
	read_ok "$1" "$RUNTIME/out"
	got=$(wc -c < "$RUNTIME/out" | tr -d ' ')
	[ "$got" = "$2" ] || fail "sizes kept $1 len $got want $2"
done
read_refused "application/x-s3"
read_refused "application/x-side"
read_refused "application/x-s9"
read_refused UTF8_STRING
targets_out=$(DISPLAY=$DPY "$CLIPTEST" read32-selection CLIPBOARD TARGETS 2>>"$LOG") ||
	fail "sizes TARGETS read failed"
printf '%s' "$targets_out" | grep -q "len=8 " ||
	fail "sizes saved TARGETS len is not 8"
stop_saver
stop_daemon

start_daemon
start_saver happy
wait_log "history: added entry" || fail "overlong explicit eager missing"
filler="UTF8_STRING"
i=0
while [ "$i" -lt 40 ]; do
	filler="$filler,application/x-f$i"
	i=$((i + 1))
done
run_expect "overlong explicit save" 0 env DISPLAY=$DPY "$CLIPTEST" \
	request-save "$filler"
read_ok UTF8_STRING "$RUNTIME/utf8"
assert_text "$RUNTIME/utf8" "saved text
"
stop_saver
stop_daemon

start_daemon
start_saver delay
DISPLAY=$DPY "$CLIPTEST" request-save "UTF8_STRING" >>"$LOG" 2>&1 &
SAVE_PID=$!
echo "$SAVE_PID" >> "$PIDFILE"
wait_pid_rc "$SAVE_PID" 0 "queue during capture save"
assert_owner "queue during capture owner" CLIPBOARD "$DAEMON_OWNER"
stop_saver
stop_daemon

start_daemon
start_saver delay
wait_log "history: added entry" || fail "queue overflow eager missing"
DISPLAY=$DPY "$CLIPTEST" request-save "UTF8_STRING,image/png" >>"$LOG" 2>&1 &
SAVE_A=$!
echo "$SAVE_A" >> "$PIDFILE"
sleep 0.4
F1=
F2=
F3=
F4=
DISPLAY=$DPY "$CLIPTEST" request-save "UTF8_STRING" >>"$LOG" 2>&1 &
F1=$!
echo "$F1" >> "$PIDFILE"
DISPLAY=$DPY "$CLIPTEST" request-save "UTF8_STRING" >>"$LOG" 2>&1 &
F2=$!
echo "$F2" >> "$PIDFILE"
DISPLAY=$DPY "$CLIPTEST" request-save "UTF8_STRING" >>"$LOG" 2>&1 &
F3=$!
echo "$F3" >> "$PIDFILE"
DISPLAY=$DPY "$CLIPTEST" request-save "UTF8_STRING" >>"$LOG" 2>&1 &
F4=$!
echo "$F4" >> "$PIDFILE"
sleep 0.3
run_expect "non-matching overflow" 10 env DISPLAY=$DPY "$CLIPTEST" \
	request-save "UTF8_STRING"
kill -0 "$SAVE_A" 2>/dev/null || fail "active save was cancelled by overflow"
wait_pid_rc "$SAVE_A" 0 "queued active save"
wait_pid_rc "$F1" 0 "queued filler 1"
wait_pid_rc "$F2" 0 "queued filler 2"
wait_pid_rc "$F3" 0 "queued filler 3"
wait_pid_rc "$F4" 0 "queued filler 4"
stop_saver
stop_daemon

start_daemon
start_saver delay
wait_log "history: added entry" || fail "duplicate eager capture missing"
run_expect "matching overflow teardown" 0 env DISPLAY=$DPY "$CLIPTEST" \
	request-save-duplicate-overflow
stop_saver
stop_daemon

start_daemon
start_saver trickle
wait_log "saver ready" || fail "trickle saver missing"
sleep 1
run_expect "absolute deadline probe" 0 env DISPLAY=$DPY "$CLIPTEST" \
	probe-incr-deadline 600
sleep 0.5
run_expect "abort predicate probe" 0 env DISPLAY=$DPY "$CLIPTEST" \
	probe-incr-abort 300
stop_saver
stop_daemon

start_daemon
start_saver happy
wait_log "history: added entry" || fail "salvage eager capture missing"
stop_saver
wait_owning_clipboard || fail "owner-zero claim missing"
read_ok image/png "$RUNTIME/png"
check_pattern "$RUNTIME/png" 80000
read_refused UTF8_STRING
stop_daemon

start_daemon
start_saver block-png "$RUNTIME/blockfile2"
wait_log "history: added entry" || fail "salvage block eager missing"
DISPLAY=$DPY "$CLIPTEST" request-save "UTF8_STRING,image/png" >>"$LOG" 2>&1 &
SAVE_PID=$!
echo "$SAVE_PID" >> "$PIDFILE"
wait_log "saver blocking png" || fail "salvage saver did not block"
stop_saver
wait_pid_rc "$SAVE_PID" 0 "dead-source salvage save"
assert_owner "salvage owner" CLIPBOARD "$DAEMON_OWNER"
read_ok UTF8_STRING "$RUNTIME/utf8"
assert_text "$RUNTIME/utf8" "before text
"
read_refused image/png
stop_daemon

if [ -n "$HAVE_XDOTOOL" ]; then
	start_daemon
	start_saver happy
	wait_log "history: added entry" || fail "popup eager capture missing"
	DISPLAY=$DPY WMAKER_IPC_SOCKET="$SOCKET" "$CLIPTEST" fake-tick unkeyed >>"$LOG" 2>&1 &
	IPC_PID=$!
	echo "$IPC_PID" >> "$PIDFILE"
	wait_log "keyboard grab succeeded" || fail "popup did not open"
	DISPLAY=$DPY "$CLIPTEST" request-save "UTF8_STRING" >>"$LOG" 2>&1 &
	SAVE_PID=$!
	echo "$SAVE_PID" >> "$PIDFILE"
	sleep 1
	kill -0 "$SAVE_PID" 2>/dev/null || fail "popup save did not queue"
	DISPLAY=$DPY xdotool key Escape || fail "cannot close popup"
	wait_pid_rc "$SAVE_PID" 0 "popup queued save"
	assert_owner "popup queued save owner" CLIPBOARD "$DAEMON_OWNER"
	stop_owned "$IPC_PID" || true
	stop_saver
	stop_daemon
else
	printf 'SKIP: popup-queued save sub-case (xdotool missing)\n'
fi

printf 'PASS: wmclipd SAVE_TARGETS scenarios\n'
