#!/bin/sh
set -u

top_builddir=${top_builddir:-../..}
top_srcdir=${top_srcdir:-../..}
builddir=${builddir:-.}

DPY=${WMIV_TEST_DISPLAY:-:95}
RUNTIME=$(mktemp -d /tmp/wmiv-xdnd-test.XXXXXX) || exit 99
PIDFILE="$RUNTIME/pids"
LOG="$RUNTIME/wmiv.log"

WMIV="$top_builddir/util/wmiv"
CLIPTEST="$builddir/wmclipd_cliptest"
SOURCE_PNG="$top_srcdir/wrlib/Tests/test.png"
WMLIBS="$top_builddir/WINGs/.libs:$top_builddir/wrlib/.libs"

: > "$PIDFILE"
: > "$LOG"

cleanup()
{
	while read -r pid; do
		[ -n "$pid" ] && kill "$pid" 2>/dev/null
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
	printf '%s\n' '--- wmiv log ---'
	cat "$LOG"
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

xvfb_ready()
{
	kill -0 "$XVFB_PID" 2>/dev/null || fail "Xvfb exited early"
	DISPLAY=$DPY xdpyinfo >/dev/null 2>&1
}

find_wmiv_window()
{
	WMIV_WIN=$(DISPLAY=$DPY xdotool search --class wmiv 2>/dev/null | tail -n 1)
	[ -n "$WMIV_WIN" ]
}

title_has()
{
	DISPLAY=$DPY xprop -id "$WMIV_WIN" WM_NAME 2>>"$LOG" | grep -Fq "$1"
}

run_drop()
{
	DISPLAY=$DPY "$CLIPTEST" xdnd-drop "$WMIV_WIN" "$1" "$2" "$3" \
		>"$RUNTIME/drop.out" 2>>"$LOG" || fail "xdnd-drop $1 $2 exited nonzero"
	grep -q 'finished accepted=1' "$RUNTIME/drop.out" ||
		fail "xdnd drop $1 $2 was not accepted"
}

for tool in Xvfb xdpyinfo xdotool xprop grep tail cp rm sleep mkdir printf; do
	command -v "$tool" >/dev/null 2>&1 || skip_all "$tool not installed"
done

[ -x "$WMIV" ] || skip_all "wmiv not built"
[ -x "$CLIPTEST" ] || skip_all "wmclipd_cliptest not built"
[ -f "$SOURCE_PNG" ] || skip_all "source PNG missing"

if DISPLAY=$DPY xdpyinfo >/dev/null 2>&1; then
	skip_all "display $DPY is already in use"
fi

mkdir -p "$RUNTIME/dropped" "$RUNTIME/incrdir"
cp "$SOURCE_PNG" "$RUNTIME/a.png"
cp "$SOURCE_PNG" "$RUNTIME/b.png"
cp "$SOURCE_PNG" "$RUNTIME/dropped/with space.png"
cp "$SOURCE_PNG" "$RUNTIME/incrdir/incr a.png"
cp "$SOURCE_PNG" "$RUNTIME/incrdir/incr b.png"

Xvfb "$DPY" -screen 0 800x600x24 -ac -noreset >>"$LOG" 2>&1 &
XVFB_PID=$!
echo "$XVFB_PID" >> "$PIDFILE"
wait_for 40 xvfb_ready || fail "Xvfb failed to start"

LD_LIBRARY_PATH="$WMLIBS${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
DISPLAY=$DPY "$WMIV" "$RUNTIME/a.png" "$RUNTIME/b.png" >>"$LOG" 2>&1 &
WMIV_PID=$!
echo "$WMIV_PID" >> "$PIDFILE"
WMIV_WIN=
wait_for 60 find_wmiv_window || fail "wmiv window did not appear"
DISPLAY=$DPY xdotool windowfocus --sync "$WMIV_WIN" >>"$LOG" 2>&1 ||
	fail "failed to focus wmiv"
sleep 1.5

printf 'file://localhost%s/dropped/with%%20space.png\r\n' "$RUNTIME" > "$RUNTIME/payload-direct.txt"
run_drop direct uri "$RUNTIME/payload-direct.txt"
wait_for 30 title_has 'with space.png' || fail "direct localhost drop did not switch image"
printf 'PASS: direct drop with localhost authority and encoded name\n'

printf 'file://%s/incrdir\r\n' "$RUNTIME" > "$RUNTIME/payload-incr.txt"
run_drop incr uri "$RUNTIME/payload-incr.txt"
wait_for 30 title_has 'incr a.png' || fail "INCR drop did not switch gallery"
printf 'PASS: INCR drop switches gallery\n'

printf 'this is not a file uri\n' > "$RUNTIME/payload-plain.txt"
run_drop direct plain "$RUNTIME/payload-plain.txt"
sleep 1
title_has 'incr a.png' || fail "invalid drop replaced the gallery"
DISPLAY=$DPY xdotool windowfocus --sync "$WMIV_WIN" >>"$LOG" 2>&1
DISPLAY=$DPY xdotool key --clearmodifiers Right >>"$LOG" 2>&1 ||
	fail "failed to send Right after invalid drop"
wait_for 20 title_has 'incr b.png' || fail "navigation broke after invalid drop"
printf 'PASS: invalid drop keeps the gallery and navigation\n'

printf 'file://example.com%s/incrdir/incr%%20b.png\r\n' "$RUNTIME" > "$RUNTIME/payload-remote.txt"
run_drop direct uri "$RUNTIME/payload-remote.txt"
sleep 1
title_has 'incr b.png' || fail "remote-authority drop replaced the gallery"
DISPLAY=$DPY xdotool windowfocus --sync "$WMIV_WIN" >>"$LOG" 2>&1
DISPLAY=$DPY xdotool key --clearmodifiers Right >>"$LOG" 2>&1 ||
	fail "failed to send Right after remote-authority drop"
wait_for 20 title_has 'incr a.png' || fail "navigation broke after remote-authority drop"
printf 'PASS: remote-authority drop keeps the gallery and navigation\n'

DISPLAY=$DPY xdotool key --clearmodifiers q >>"$LOG" 2>&1
wait_for 40 pid_gone "$WMIV_PID" || fail "wmiv did not exit on q"

exit 0
