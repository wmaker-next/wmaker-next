#!/bin/sh
# Regression test for wmiv's Delete key: two-step confirm, disarm paths,
# timeout, --no-confirm, and quit.

set -u

top_builddir=${top_builddir:-../..}
top_srcdir=${top_srcdir:-../..}
builddir=${builddir:-.}

DPY=${WMIV_TEST_DISPLAY:-:94}
RUNTIME=$(mktemp -d /tmp/wmiv-delete-test.XXXXXX) || exit 99
PIDFILE="$RUNTIME/pids"
LOG="$RUNTIME/wmiv.log"

WMIV="$top_builddir/util/wmiv"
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
	# the previous run's wmiv window can outlive its PID briefly, so
	# take the most recently created match rather than the first one
	WMIV_WIN=$(DISPLAY=$DPY xdotool search --class wmiv 2>/dev/null | tail -n 1)
	[ -n "$WMIV_WIN" ]
}

wmiv_window_visible()
{
	[ -n "$WMIV_WIN" ] && \
		DISPLAY=$DPY xdotool search --class wmiv 2>/dev/null | grep -qx "$WMIV_WIN"
}

title_has_delete()
{
	DISPLAY=$DPY xprop -id "$WMIV_WIN" WM_NAME 2>>"$LOG" | grep -q 'DELETE'
}

title_lacks_delete()
{
	! title_has_delete
}

png_count()
{
	set -- "$RUNTIME"/*.png
	[ -e "$1" ] && echo $# || echo 0
}

reset_pngs()
{
	rm -f "$RUNTIME"/*.png
	for f in a b c; do
		cp "$SOURCE_PNG" "$RUNTIME/$f.png"
	done
}

start_wmiv()
{
	LD_LIBRARY_PATH="$WMLIBS${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
	DISPLAY=$DPY "$WMIV" "$@" "$RUNTIME/a.png" "$RUNTIME/b.png" "$RUNTIME/c.png" >>"$LOG" 2>&1 &
	WMIV_PID=$!
	echo "$WMIV_PID" >> "$PIDFILE"
	WMIV_WIN=
	wait_for 60 find_wmiv_window || fail "wmiv window did not appear"
	DISPLAY=$DPY xdotool windowfocus --sync "$WMIV_WIN" >>"$LOG" 2>&1 ||
		fail "failed to focus wmiv"
	# wmiv waits up to 1s for _NET_FRAME_EXTENTS and then drops its
	# pending event queue, so keys sent earlier are lost
	sleep 1.5
}

stop_wmiv()
{
	DISPLAY=$DPY xdotool key --clearmodifiers q >>"$LOG" 2>&1
	wait_for 40 pid_gone "$WMIV_PID" || fail "wmiv did not exit on q"
}

for tool in Xvfb xdpyinfo xdotool xprop grep tail cp rm sleep; do
	command -v "$tool" >/dev/null 2>&1 || skip_all "$tool not installed"
done

[ -x "$WMIV" ] || skip_all "wmiv not built"
[ -f "$SOURCE_PNG" ] || skip_all "source PNG missing"

if DISPLAY=$DPY xdpyinfo >/dev/null 2>&1; then
	skip_all "display $DPY is already in use"
fi

Xvfb "$DPY" -screen 0 800x600x24 -ac -noreset >>"$LOG" 2>&1 &
XVFB_PID=$!
echo "$XVFB_PID" >> "$PIDFILE"
wait_for 40 xvfb_ready || fail "Xvfb failed to start"

# Case 1: default confirm flow. First Delete arms, second Delete confirms.
reset_pngs
start_wmiv
DISPLAY=$DPY xdotool key --clearmodifiers Delete || fail "Delete key failed"
wait_for 20 title_has_delete || fail "title did not show the delete confirm"
[ "$(png_count)" -eq 3 ] || fail "armed Delete removed a file"
DISPLAY=$DPY xdotool key --clearmodifiers Delete || fail "Delete key failed"
[ "$(png_count)" -eq 2 ] || fail "confirmed Delete removed the wrong number of files"
[ ! -e "$RUNTIME/a.png" ] || fail "confirmed Delete did not remove a.png"
wait_for 20 wmiv_window_visible || fail "wmiv window disappeared after delete"
stop_wmiv
printf 'PASS: confirm flow deletes after second Delete\n'

# Case 2: --no-confirm deletes on a single press
reset_pngs
start_wmiv -n
DISPLAY=$DPY xdotool key --clearmodifiers Delete || fail "Delete key failed"
[ "$(png_count)" -eq 2 ] || fail "--no-confirm did not delete on first Delete"
[ ! -e "$RUNTIME/a.png" ] || fail "--no-confirm did not remove a.png"
stop_wmiv
printf 'PASS: --no-confirm deletes on a single Delete\n'

# Case 3: another key disarms, then re-arm and confirm deletes exactly one
reset_pngs
start_wmiv
DISPLAY=$DPY xdotool key --clearmodifiers Delete || fail "Delete key failed"
wait_for 20 title_has_delete || fail "title did not show the delete confirm"
DISPLAY=$DPY xdotool key --clearmodifiers Right || fail "Right key failed"
wait_for 20 title_lacks_delete || fail "Right did not disarm the delete confirm"
DISPLAY=$DPY xdotool key --clearmodifiers Delete || fail "Delete key failed"
wait_for 20 title_has_delete || fail "title did not show the delete confirm after re-arm"
DISPLAY=$DPY xdotool key --clearmodifiers Delete || fail "Delete key failed"
[ "$(png_count)" -eq 2 ] || fail "disarm/re-arm flow removed the wrong number of files"
stop_wmiv
printf 'PASS: another key disarms the confirm\n'

# Case 4: two distinct press/release cycles delete exactly one file
reset_pngs
start_wmiv
DISPLAY=$DPY xdotool key --clearmodifiers Delete || fail "Delete key failed"
DISPLAY=$DPY xdotool key --clearmodifiers Delete || fail "Delete key failed"
[ "$(png_count)" -eq 2 ] || fail "press/release cycles removed the wrong number of files"
stop_wmiv
printf 'PASS: two press/release cycles delete exactly one file\n'

# Case 5: after the 4s arm timeout, Delete re-arms instead of deleting
reset_pngs
start_wmiv
DISPLAY=$DPY xdotool key --clearmodifiers Delete || fail "Delete key failed"
wait_for 20 title_has_delete || fail "title did not show the delete confirm"
sleep 6
DISPLAY=$DPY xdotool key --clearmodifiers Delete || fail "Delete key failed"
wait_for 20 title_has_delete || fail "first Delete after the timeout did not re-arm"
[ "$(png_count)" -eq 3 ] || fail "first Delete after the timeout removed a file"
DISPLAY=$DPY xdotool key --clearmodifiers Delete || fail "Delete key failed"
[ "$(png_count)" -eq 2 ] || fail "second Delete after the timeout removed the wrong number of files"
stop_wmiv
printf 'PASS: the confirm times out and re-arms\n'

# Case 6: quitting with q exits with status 0
reset_pngs
start_wmiv
DISPLAY=$DPY xdotool key --clearmodifiers Delete || fail "Delete key failed"
wait_for 20 title_has_delete || fail "title did not show the delete confirm"
stop_wmiv
wait "$WMIV_PID"
[ $? -eq 0 ] || fail "wmiv did not exit with status 0 after q"
printf 'PASS: quit with q exits 0\n'

exit 0
