#!/bin/sh
# Drive the display-bound unit test check_tabview under a private X server.
# The test needs a live X connection. It is run by the drive
# suite (make check-drive), not by `make check`.
#
# No window manager is needed, the test only wants an X connection.
# It tracks the PIDs it spawns so it can reap its private Xvfb; the
# live :0 wmaker is the same binary so no pkill.
set -u

ROOT=$(cd "$(dirname "$0")/.." && pwd)
. "$ROOT/test/drive-common.sh"
DPY=${CHECK_TABVIEW_DRIVE_DISPLAY:-:$(drive_default_display)}
RUNTIME=$(mktemp -d /tmp/wmaker-check_tabview.XXXXXX)
PIDFILE="$RUNTIME/pids"
LOG=/tmp/check_tabview-drive.log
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
ok()   { PASSED=$((PASSED + 1)); printf 'PASS: %s\n' "$*" | tee -a "$LOG"; }
fail() { FAILED=$((FAILED + 1)); printf 'FAIL: %s\n' "$*" | tee -a "$LOG"; }
fatal() { printf 'FATAL: %s\n' "$*" | tee -a "$LOG"; exit 1; }
skip_all() { printf 'SKIP: %s\n' "$*" | tee -a "$LOG"; exit 77; }

wait_for() {
	n=$1; shift
	while [ "$n" -gt 0 ]; do "$@" && return 0; sleep 0.1; n=$((n - 1)); done
	return 1
}

for tool in Xvfb xdpyinfo make; do
	command -v "$tool" >/dev/null 2>&1 || skip_all "$tool not installed"
done

note "build check_tabview"
make -C "$ROOT/WINGs/Tests" check_tabview >>"$LOG" 2>&1 || skip_all "could not build check_tabview"
[ -x "$ROOT/WINGs/Tests/check_tabview" ] || skip_all "check_tabview not built"

if DISPLAY=$DPY xdpyinfo >/dev/null 2>&1; then
	echo "display $DPY is already in use" >&2; exit 77
fi
note "start Xvfb $DPY"
Xvfb "$DPY" -screen 0 1024x768x24 -ac -noreset >>"$LOG" 2>&1 &
XVFB_PID=$!
echo "$XVFB_PID" >> "$PIDFILE"
wait_for 40 sh -c "kill -0 $XVFB_PID 2>/dev/null && DISPLAY=$DPY xdpyinfo >/dev/null 2>&1" \
	|| fatal "Xvfb failed to start"

OUT="$RUNTIME/check_tabview.out"
note "run check_tabview against $DPY"
if DISPLAY=$DPY "$ROOT/WINGs/Tests/check_tabview" >"$OUT" 2>&1; then
	ok "check_tabview exited 0"
else
	fail "check_tabview exited $?"
fi
tee -a "$LOG" <"$OUT"
if grep -q "^ok - tabview destroy in delegate" "$OUT"; then
	ok "check_tabview reported success"
else
	fail "check_tabview did not report success"
fi

note "check_tabview drive summary"
printf 'PASS: %d, FAIL: %d\n' "$PASSED" "$FAILED" | tee -a "$LOG"
total=$((PASSED + FAILED))

[ "$FAILED" -eq 0 ] && [ "$total" -gt 0 ]
