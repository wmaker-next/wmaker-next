#!/bin/sh
# Regression test for wmclipd IPC reconnect backoff: a stub server
# that accepts and closes immediately must not reset the reconnect
# delay on acceptance, so the retry cadence doubles 500/1000/2000...
# instead of sticking at 500 ms. A session stable for five seconds
# must reset the sequence again.

set -u

top_builddir=${top_builddir:-../..}
builddir=${builddir:-.}
DPY=${WMCLIPD_BACKOFF_DISPLAY:-:173}
RUNTIME=$(mktemp -d /tmp/wmclipd-backoff.XXXXXX) || exit 99
PIDFILE="$RUNTIME/pids"
LOG="$RUNTIME/log"
STUBLOG="$RUNTIME/stub.log"
SOCKET="$RUNTIME/ipc.sock"

WMCLIPD="$top_builddir/util/wmclipd"
CLIPTEST="$builddir/wmclipd_cliptest"
WMLIBS="$top_builddir/WINGs/.libs:$top_builddir/wrlib/.libs"
XSVR=
DAEMON=
TICK=
STUB=

: > "$PIDFILE"
: > "$LOG"
: > "$STUBLOG"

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
	stop_owned "$TICK" || true
	stop_owned "$STUB" || true
	stop_owned "$DAEMON" || true
	stop_owned "$XSVR" || true
	rm -f "$PIDFILE" "$LOG" "$STUBLOG" "$SOCKET"
	rmdir "$RUNTIME" 2>/dev/null || true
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
	tail -n 40 "$LOG"
	exit 1
}

wait_for()
{
	wf_count=$1
	shift
	while [ "$wf_count" -gt 0 ]; do
		"$@" && return 0
		sleep 0.1
		wf_count=$((wf_count - 1))
	done
	return 1
}

pid_gone()
{
	! kill -0 "$1" 2>/dev/null
}

log_has()
{
	grep -qF "$1" "$2" 2>/dev/null
}

for tool in Xvfb xdpyinfo ps pgrep awk grep sed mktemp; do
	command -v "$tool" >/dev/null 2>&1 || skip_all "$tool not installed"
done
[ -x "$WMCLIPD" ] || skip_all "wmclipd not built"
[ -x "$CLIPTEST" ] || skip_all "wmclipd_cliptest not built"
if DISPLAY=$DPY xdpyinfo >/dev/null 2>&1; then
	skip_all "display $DPY is already in use"
fi

Xvfb "$DPY" -screen 0 800x600x24 -ac -noreset >>"$LOG" 2>&1 &
XSVR=$!
echo "$XSVR" >> "$PIDFILE"
xvfb_ready()
{
	kill -0 "$XSVR" 2>/dev/null || fail "Xvfb exited early"
	DISPLAY=$DPY xdpyinfo >/dev/null 2>&1
}
wait_for 40 xvfb_ready || fail "Xvfb did not start"

# Phase A: each accepted connection is closed early, so the daemon's
# reconnect delay must keep doubling 500/1000/... and never fall back
# to a fast retry loop.
DISPLAY=$DPY "$CLIPTEST" stub-ipc "$SOCKET" "$STUBLOG" 3 >>"$LOG" 2>&1 &
STUB=$!
echo "$STUB" >> "$PIDFILE"
stub_ready()
{
	log_has listening "$STUBLOG"
}
wait_for 30 stub_ready || fail "stub IPC server did not start"

DISPLAY=$DPY HOME="$RUNTIME" WMAKER_IPC_SOCKET="$SOCKET" \
	"$WMCLIPD" --clipboard --history 1 --debug >>"$LOG" 2>&1 &
DAEMON=$!
echo "$DAEMON" >> "$PIDFILE"

wait_for 100 pid_gone "$STUB" || fail "daemon did not retry against the stub"
STUB=

set -- $(sed -n 's/^accept //p' "$STUBLOG")
[ $# -eq 3 ] || fail "stub saw $# accepts, expected 3"
a1=$1
a2=$2
a3=$3
d1=$((a2 - a1))
d2=$((a3 - a2))
[ "$d1" -ge 350 ] || fail "first retry too early (${d1}ms)"
[ "$d1" -le 1500 ] || fail "first retry did not run (${d1}ms)"
[ "$d2" -ge 700 ] || fail "second retry did not double the backoff (${d2}ms)"
[ "$d2" -le 2500 ] || fail "second retry ran too late (${d2}ms)"
[ "$d2" -ge $((d1 + 300)) ] ||
	fail "backoff failed to grow (${d1}ms then ${d2}ms)"
printf 'PASS: early drops double the reconnect backoff (%sms then %sms)\n' "$d1" "$d2"

# Phase B: after one stable five-second session the backoff resets, so
# the next reconnect runs at the minimum delay again.
DISPLAY=$DPY WMAKER_IPC_SOCKET="$SOCKET" "$CLIPTEST" fake-tick unkeyed >>"$LOG" 2>&1 &
TICK=$!
echo "$TICK" >> "$PIDFILE"
tick_ready()
{
	log_has "fake-tick listening" "$LOG"
}
wait_for 60 tick_ready || fail "fake IPC server did not start"

: > "$LOG"
subscribed()
{
	log_has "subscribed to IPC events" "$LOG"
}
wait_for 100 subscribed || fail "daemon did not subscribe to the held connection"

# let the session outlive the five-second stability window
sleep 6

tick_stop=$(DISPLAY=$DPY "$CLIPTEST" monotonic) || fail "cannot read the monotonic clock"
stop_owned "$TICK" || fail "cannot stop the fake IPC server"
TICK=

: > "$LOG"
DISPLAY=$DPY "$CLIPTEST" stub-ipc "$SOCKET" "$STUBLOG" 1 >>"$LOG" 2>&1 &
STUB=$!
echo "$STUB" >> "$PIDFILE"
wait_for 40 pid_gone "$STUB" || fail "daemon did not reconnect after the stable-session drop"
tick_accept=$(sed -n 's/^accept //p' "$STUBLOG" | tail -n 1)
STUB=

delta=$((tick_accept - tick_stop))
[ "$delta" -le 1500 ] ||
	fail "reconnect after a stable session took ${delta}ms, backoff was not reset"
printf 'PASS: a stable session resets the reconnect backoff (%sms)\n' "$delta"

stop_owned "$DAEMON" || fail "cannot stop the test daemon"
DAEMON=
