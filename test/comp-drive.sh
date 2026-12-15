#!/bin/sh
# Drive the wmcompd compositing daemon: selection claim, wallpaper
# paint, and conservative fullscreen unredirection.
#
# The unredirection tests compare pixels before and after the eligible
# transitions (bypass 2 -> 0, then opacity 1.0 -> 0.5 -> 1.0) and after
# the unredirected window is destroyed, which is the stale-content
# regression the destroy/unmap path has to survive.
set -u

ROOT=$(cd "$(dirname "$0")/.." && pwd)
. "$ROOT/test/drive-common.sh"
DPY=${COMP_DRIVE_DISPLAY:-:$(drive_default_display)}
RUNTIME=$(mktemp -d /tmp/wmaker-comp-test.XXXXXX)
WMHOME="$RUNTIME/home"
PIDFILE="$RUNTIME/pids"
LOG=${COMP_DRIVE_LOG:-$(mktemp /tmp/comp-drive.XXXXXX)}
COMPLOG="$RUNTIME/wmcompd.log"
COMPPID="$RUNTIME/comp.pid"
BURST="$RUNTIME/comp-burst-client"
BURSTLOG="$RUNTIME/comp-burst.log"
COVER="$RUNTIME/comp-cover-client"
COVERLOG="$RUNTIME/comp-cover.log"
CRTC="$RUNTIME/comp-crtc-client"
CRTCLOG="$RUNTIME/comp-crtc.log"
OSDWATCH="$RUNTIME/osd-watcher"
XEVLOG="$RUNTIME/xev.log"
SHOTS="$RUNTIME/shots"
WMLIBS="$ROOT/WINGs/.libs:$ROOT/wrlib/.libs"
LD_LIBRARY_PATH="$WMLIBS${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
export LD_LIBRARY_PATH
WMAKERMSG="$ROOT/util/.libs/wmakermsg"
WDWRITE="$ROOT/util/.libs/wdwrite"
WMCOMPD="$ROOT/util/.libs/wmcompd"
SCR_W=1024
SCR_H=768
PASSED=0
FAILED=0
SOCKET=
CID=

: > "$PIDFILE"
: > "$LOG"
: > "$COMPLOG"
mkdir -p "$SHOTS"

cleanup() {
	if [ "$FAILED" -ne 0 ]; then
		cp "$COMPLOG" /tmp/comp-drive-wmcompd.log 2>/dev/null
		cp "$BURSTLOG" /tmp/comp-drive-burst.log 2>/dev/null
		cp "$CRTCLOG" /tmp/comp-drive-crtc.log 2>/dev/null
		cp -r "$SHOTS" /tmp/comp-drive-shots 2>/dev/null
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
hup_fallback_ok() {
	! grep -q '^#define HAVE_INOTIFY 1' "$ROOT/config.h" 2>/dev/null
}
comp_log_wait() {
	wait_for 20 grep -q -F "$1" "$COMPLOG" && return 0
	# hosts without inotify do not notice domain writes; SIGHUP reloads
	hup_fallback_ok || return 1
	kill -HUP "$COMP_PID" 2>/dev/null || return 1
	wait_for 50 grep -q -F "$1" "$COMPLOG"
}
comp_reloaded_wait() {
	wait_for 20 sh -c "[ \$(grep -c 'configuration reloaded' '$COMPLOG') -gt $1 ]" && return 0
	hup_fallback_ok || return 1
	kill -HUP "$COMP_PID" 2>/dev/null || return 1
	wait_for 50 sh -c "[ \$(grep -c 'configuration reloaded' '$COMPLOG') -gt $1 ]"
}
pid_gone() { ! kill -0 "$1" 2>/dev/null; }

# trigger a workspace switch and find the OSD window the WM maps for
# it. The watcher process reports the override-redirect child the
# moment it becomes viewable, so this never misses a sub-second OSD
# window even under load; the xev event log is not used for this
# detection because it is block buffered
osd_trigger_and_find() {
	target=$1
	watcher_out="$RUNTIME/osd-watcher.out"
	rm -f "$watcher_out"
	DISPLAY=$DPY "$OSDWATCH" >"$watcher_out" 2>&1 &
	WATCH_PID=$!
	# wait until the child has registered its root event mask before
	# requesting the switch, otherwise the OSD can map before the mask
	# is set and the event is never generated for this client
	n=0
	while [ "$n" -lt 100 ] && ! grep -q '^ready' "$watcher_out" 2>/dev/null; do
		kill -0 "$WATCH_PID" 2>/dev/null || break
		sleep 0.05
		n=$((n+1))
	done
	if ! grep -q '^ready' "$watcher_out"; then
		kill "$WATCH_PID" 2>/dev/null
		wait "$WATCH_PID" 2>/dev/null
		return 1
	fi
	msg -q workspace "$target" >/dev/null 2>&1
	MSGRC=$?
	if [ "$MSGRC" -ne 0 ]; then
		kill "$WATCH_PID" 2>/dev/null
		wait "$WATCH_PID" 2>/dev/null
		printf '%s\n' "osd_trigger_and_find: msg workspace $target failed with $MSGRC" >>"$LOG"
		return 1
	fi
	i=0
	while kill -0 "$WATCH_PID" 2>/dev/null; do
		sleep 0.05
		i=$((i+1))
		[ "$i" -gt 160 ] && {
			kill "$WATCH_PID" 2>/dev/null
			return 1
		}
	done
	wait "$WATCH_PID"
	WAITRC=$?
	if [ "$WAITRC" -ne 0 ]; then
		printf '%s\n' "osd_trigger_and_find: watcher rc=$WAITRC output: $(cat "$watcher_out")" >>"$LOG"
		return 1
	fi
	grep -o 'window=0x[0-9a-f]*' "$watcher_out" \
		| head -n1 | cut -d= -f2
}

osd_depth() {
	DISPLAY=$DPY xwininfo -id "$1" 2>/dev/null | awk '/Depth:/ { print $2 }'
}

osd_override_redirect() {
	DISPLAY=$DPY xwininfo -id "$1" 2>/dev/null | grep -q 'Override Redirect.*yes'
}

msg() {
	LD_LIBRARY_PATH="$WMLIBS${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
		"$WMAKERMSG" -s "$SOCKET" "$@"
}
ipc_ready() { msg -q get_version >/dev/null 2>&1; }
compd_running() {
	kill -0 "$(cat "$COMPPID" 2>/dev/null)" 2>/dev/null
}
unredir_count() {
	grep -c 'unredirected 0x' "$COMPLOG" 2>/dev/null
}
redirected_count() {
	grep -c 're-redirected 0x' "$COMPLOG" 2>/dev/null
}
framed_event_batches() {
	awk -v mark="$1" '
		NR > mark && /event=event_batch / {
			if (framed)
				after = 1
			before = 1
		}
		NR > mark && before && /event=frame / { framed = 1 }
		END { exit !(before && framed && after) }
	' "$COMPLOG"
}
frame_count() {
	grep -c 'event=frame ' "$COMPLOG" 2>/dev/null
}
frame_count_after() {
	[ "$(frame_count)" -gt "$1" ]
}
client_origin() {
	DISPLAY=$DPY xwininfo -id "$1" | awk \
		'/Absolute upper-left X:/{x=$NF} /Absolute upper-left Y:/{y=$NF}
		 END{print x "," y}'
}
client_origin_is() {
	[ "$(client_origin "$1")" = "$2" ]
}
window_is_active() {
	active=$(DISPLAY=$DPY xprop -root _NET_ACTIVE_WINDOW | sed -n 's/.*window id # //p')
	[ -n "$active" ] && [ "$(printf '%d' "$active")" = "$(printf '%d' "$1")" ]
}
pointer_xy() {
	DISPLAY=$DPY xdotool getmouselocation --shell \
		| awk -F= '/^X=/{x=$2} /^Y=/{y=$2} END{print x "," y}'
}
map_event_count() {
	grep -c 'MapNotify event' "$XEVLOG" 2>/dev/null
}
unmap_event_count() {
	grep -c 'UnmapNotify event' "$XEVLOG" 2>/dev/null
}
map_events_increased() {
	[ "$(map_event_count)" -gt "$1" ]
}
unmap_events_increased() {
	[ "$(unmap_event_count)" -gt "$1" ]
}

shot() {
	sleep 0.4
	DISPLAY=$DPY xwd -root -silent | convert xwd:- "png:$SHOTS/$1.png" \
		>>"$LOG" 2>&1 || fatal "screenshot $1 failed"
}

shot_crop() {
	eval "$(DISPLAY=$DPY xdotool getwindowgeometry --shell "$2")"
	DISPLAY=$DPY xwd -root -silent | convert xwd:- \
		-crop "${WIDTH}x${HEIGHT}+${X}+${Y}" +repage "png:$SHOTS/$1.png" \
		>>"$LOG" 2>&1 || fatal "screenshot $1 failed"
}

root_mean() {
	mean=$(DISPLAY=$DPY xwd -root -silent | convert xwd:- -format "%[fx:mean]" info: 2>/dev/null)
	printf '%s' "$mean"
}

pixel_at() {
	DISPLAY=$DPY xwd -root -silent \
		| convert xwd:- -crop "1x1+$1+$2" +repage txt:- 2>/dev/null \
		| sed -n 's/.*\(#[0-9A-Fa-f]\{6\}\).*/\1/p'
}

pixel_is() {
	[ "$(pixel_at "$1" "$2")" = "$3" ]
}

pixel_is_not() {
	pixel_value=$(pixel_at "$1" "$2")
	[ -n "$pixel_value" ] && [ "$pixel_value" != "$3" ]
}

wireframe_drag() {
	WF_CID=$1
	WF_DX=$2
	WF_DY=$3
	set -- $(DISPLAY=$DPY xwininfo -id "$WF_CID" | awk \
		'/Absolute upper-left X/{x=$NF} /Absolute upper-left Y/{y=$NF}
		 /Width:/{w=$NF} /Height:/{h=$NF} END{print x,y,w,h}')
	WF_CX=$1
	WF_CY=$2
	EXT=$(DISPLAY=$DPY xprop -id "$WF_CID" _NET_FRAME_EXTENTS \
		| sed 's/.*= //; s/,//g')
	set -- $EXT
	WF_TBX=$((WF_CX + 60))
	WF_TBY=$((WF_CY - ${3:-20}/2 - 1))
	WF_PX=$((WF_CX + WF_DX + 40))
	WF_PY=$((WF_CY + WF_DY + 40))
	WF_BASE=$(pixel_at "$WF_PX" "$WF_PY")
	DISPLAY=$DPY xdotool mousemove "$WF_TBX" "$WF_TBY" >>"$LOG" 2>&1
	sleep 0.1
	DISPLAY=$DPY xdotool mousedown 1 >>"$LOG" 2>&1
	sleep 0.1
	DISPLAY=$DPY xdotool mousemove $((WF_TBX + 30)) $((WF_TBY + 20)) >>"$LOG" 2>&1
	sleep 0.1
	DISPLAY=$DPY xdotool mousemove $((WF_TBX + WF_DX)) $((WF_TBY + WF_DY)) >>"$LOG" 2>&1
	sleep 0.5
}

# A fullscreen xterm is black. The stale compositor frame is mostly
# wallpaper. Poll the root until the frame covers it (mean < 0.1) so
# pixel assertions don't depend on paint timing
wait_frame_painted() {
	n=$1; shift
	while [ "$n" -gt 0 ]; do
		m=$(root_mean)
		if awk "BEGIN{exit !("$m" + 0 < 0.1)}"; then
			return 0
		fi
		sleep 0.2
		n=$((n - 1))
	done
	return 1
}

# absolute error pixel count between two screenshots. HDRI builds of
# ImageMagick print the AE metric as a float rather than an integer
# count, so round the first field to an integer pixel count.
aepixels() {
	compare -metric AE "$SHOTS/$1.png" "$SHOTS/$2.png" null: 2>&1 \
		| awk 'NR == 1 && $1 ~ /^[0-9]/ { printf "%d", $1 + 0.5 }'
}

for tool in Xvfb xdpyinfo xsetroot wmctrl xprop xdotool xterm xclock xwininfo xev \
		xwd convert compare grep pkg-config; do
	command -v "$tool" >/dev/null 2>&1 || skip_all "$tool not installed"
done
command -v "${CC:-cc}" >/dev/null 2>&1 || skip_all "no C compiler"
[ -x "$WMAKERMSG" ] || skip_all "util/.libs/wmakermsg not built"
[ -x "$WDWRITE" ] || skip_all "util/.libs/wdwrite not built"
[ -x "$WMCOMPD" ] || skip_all "util/.libs/wmcompd not built (--disable-wmcompd?)"
[ -x "$ROOT/src/.libs/wmaker" ] || skip_all "src/.libs/wmaker not built"
${CC:-cc} -std=c99 "$ROOT/test/comp-cover-client.c" -o "$COVER" $(pkg-config --cflags --libs x11 2>/dev/null || echo -lX11) -lXext \
	>>"$LOG" 2>&1 || fatal "could not build comp-cover-client"
${CC:-cc} -std=c99 "$ROOT/test/comp-burst-client.c" -o "$BURST" $(pkg-config --cflags --libs x11 2>/dev/null || echo -lX11) \
	>>"$LOG" 2>&1 || fatal "could not build comp-burst-client"
${CC:-cc} -std=c99 "$ROOT/test/osd-watcher.c" -o "$OSDWATCH" $(pkg-config --cflags --libs x11 2>/dev/null || echo -lX11) \
	>>"$LOG" 2>&1 || fatal "could not build osd-watcher"
${CC:-cc} -std=c99 "$ROOT/test/comp-crtc-client.c" -o "$CRTC" \
	$(pkg-config --cflags --libs xcb xcb-randr) >>"$LOG" 2>&1 \
	|| fatal "could not build comp-crtc-client"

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
  MinWorkspaceCount = 2;
  WorkspaceNameDisplayPosition = center;
}
DOMAIN
# UnredirectFullscreen on, shadows off: the shadow rules alone would
# make every window ineligible for unredirection
cat >"$WMHOME/Defaults/WCompositor" <<'DOMAIN'
{
  UnredirectFullscreen = YES;
  UnredirectDelayMs = 0;
  ShowFrameShadow = NO;
  ShowDockShadow = NO;
  ShowPopupShadow = NO;
  InactiveOpacity = 75;
  WireframeFillColor = "#ff0000";
  WireframeFillOpacity = 100;
}
DOMAIN

if DISPLAY=$DPY xdpyinfo >/dev/null 2>&1; then
	echo "display $DPY is already in use, set COMP_DRIVE_DISPLAY" >&2
	exit 77
fi

note "start Xvfb $DPY"
Xvfb "$DPY" -screen 0 ${SCR_W}x${SCR_H}x24 -ac -noreset >>"$LOG" 2>&1 &
XVFB_PID=$!
echo "$XVFB_PID" >> "$PIDFILE"
wait_for 40 sh -c "kill -0 $XVFB_PID 2>/dev/null && DISPLAY=$DPY xdpyinfo >/dev/null 2>&1" \
	|| fatal "Xvfb failed to start"

# deterministic solid root color, wmcompd falls back to it as the
# wallpaper (xsetroot does not set _XROOTPMAP_ID)
DISPLAY=$DPY xsetroot -solid 'rgb:20/60/a0' >>"$LOG" 2>&1 || fatal "xsetroot failed"

note "start wmaker"
PATH="$ROOT/util/.libs${PATH:+:$PATH}" \
	LD_LIBRARY_PATH="$WMLIBS${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
	ASAN_OPTIONS="$(drive_asan_options)" \
	DISPLAY=$DPY \
	"$ROOT/src/.libs/wmaker" --for-real >>"$LOG" 2>&1 &
WMAKER_PID=$!
echo "$WMAKER_PID" >> "$PIDFILE"
SOCKET=$(LD_LIBRARY_PATH="$WMLIBS${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
	DISPLAY=$DPY "$WMAKERMSG" --get-socketpath)
wait_for 80 ipc_ready || fatal "wmaker IPC did not come up"
sleep 0.3
msg -q workspace-new 1 >>"$LOG" 2>&1 || fatal "workspace-new rejected"
sleep 0.3
msg -q workspace 0 >>"$LOG" 2>&1 || true
sleep 0.3

note "OSD depth before compositor starts (24)"
OSD_XID=$(osd_trigger_and_find 1) || fatal "workspace OSD did not map"
check "OSD is override-redirect before compositor" osd_override_redirect "$OSD_XID"
check "OSD depth is 24 before compositor" \
	[ "$(osd_depth "$OSD_XID")" = "24" ]
msg -q workspace 0 >/dev/null 2>&1 || true
sleep 1

DISPLAY=$DPY xterm -title BORDER_TYPE_PROBE -geometry 60x10+200+100 \
	-xrm 'XTerm*cursorBlink: false' -bg black -fg white \
	-e sh -c 'printf "BORDER_TEST\n"; exec cat' >>"$LOG" 2>&1 &
echo "$!" >> "$PIDFILE"
wait_for 50 sh -c "DISPLAY=$DPY xdotool search --class XTerm >/dev/null 2>&1" \
	|| fatal "border test xterm did not map"
wait_for 50 sh -c "DISPLAY=$DPY wmctrl -l | grep -q BORDER_TYPE_PROBE" \
	|| fatal "border test client was not listed by the WM"
BORDER_CID=$(DISPLAY=$DPY wmctrl -l | awk '$NF == "BORDER_TYPE_PROBE" { print $1; exit }')
[ -n "$BORDER_CID" ] || fatal "border test client was not listed by the WM"
sleep 1
shot border_uncomposited

DISPLAY=$DPY xev -root -event substructure -event structure >"$XEVLOG" 2>&1 &
XEV_PID=$!
echo "$XEV_PID" >> "$PIDFILE"
sleep 0.3

note "start wmcompd"
LD_LIBRARY_PATH="$WMLIBS${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
	DISPLAY=$DPY "$WMCOMPD" --debug --metrics >"$COMPLOG" 2>&1 < /dev/null &
COMP_PID=$!
echo "$COMP_PID" > "$COMPPID"
echo "$COMP_PID" >> "$PIDFILE"
wait_for 50 compd_running || fatal "wmcompd died at startup, see $COMPLOG"
wait_for 50 sh -c "grep -qE 'present|refresh-limited' '$COMPLOG'" \
	|| fatal "wmcompd produced no startup frame, see $COMPLOG"
grep -q 'already running' "$COMPLOG" \
	&& fatal "wmcompd refused to start, another compositor owns the selection"
sleep 0.3

note "OSD depth after compositor claims the selection (32)"
OSD_XID=$(osd_trigger_and_find 1) || fatal "workspace OSD did not map"
check "OSD depth is 32 after compositor" \
	[ "$(osd_depth "$OSD_XID")" = "32" ]
msg -q workspace 0 >/dev/null 2>&1 || true
sleep 2

shot border_composited
AEPIX=$(aepixels border_uncomposited border_composited)
check "outer borders match uncomposited pixels (AE $AEPIX, want <= 100)" \
	[ "${AEPIX:-999999}" -le 100 ]
note "frame geometry matches composited and uncomposited rendering"
DISPLAY=$DPY xdotool windowactivate --sync "$BORDER_CID"
sleep 0.3
shot border_geom_composited
LD_LIBRARY_PATH="$WMLIBS${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
	"$WDWRITE" WCompositor DisableComposite YES >>"$LOG" 2>&1 \
	|| fatal "could not set DisableComposite YES"
msg -q reconfigure >>"$LOG" 2>&1 || fatal "DisableComposite YES reconfigure failed"
comp_log_wait 'compositing disabled by configuration' \
	|| fatal "DisableComposite did not tear down compositing"
sleep 0.5
shot border_geom_uncomposited
LD_LIBRARY_PATH="$WMLIBS${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
	"$WDWRITE" WCompositor DisableComposite NO >>"$LOG" 2>&1 \
	|| fatal "could not set DisableComposite NO"
msg -q reconfigure >>"$LOG" 2>&1 || fatal "DisableComposite NO reconfigure failed"
comp_log_wait 'compositing enabled by configuration' \
	|| fatal "DisableComposite did not resume compositing"
set -- $(DISPLAY=$DPY xwininfo -id "$BORDER_CID" | awk \
	'/Absolute upper-left X/{x=$NF} /Absolute upper-left Y/{y=$NF}
	 /Width:/{w=$NF} /Height:/{h=$NF} END{print x,y,w,h}')
CX=$1; CY=$2; CW=$3; CH=$4
set -- $(DISPLAY=$DPY xprop -id "$BORDER_CID" _NET_FRAME_EXTENTS \
	| sed 's/.*= //; s/,//g')
FX=$((CX - ${1:-0})); FY=$((CY - ${3:-0}))
FW=$((CW + ${1:-0} + ${2:-0})); FH=$((CH + ${3:-0} + ${4:-0}))
X2O=$((FX + FW))
Y2O=$((FY + FH))
convert "$SHOTS/border_geom_composited.png" -crop "${FW}x${FH}+${FX}+${FY}" +repage \
	"png:$SHOTS/geom_frame_c.png" || fatal "crop geom_frame_c failed"
convert "$SHOTS/border_geom_uncomposited.png" -crop "${FW}x${FH}+${FX}+${FY}" +repage \
	"png:$SHOTS/geom_frame_u.png" || fatal "crop geom_frame_u failed"
AEPIX=$(aepixels geom_frame_c geom_frame_u)
check "frame ring matches uncomposited pixels (AE $AEPIX, want <= 100)" \
	[ "${AEPIX:-999999}" -le 100 ]
convert "$SHOTS/border_geom_composited.png" -crop "1x${FH}+${X2O}+${FY}" +repage \
	"png:$SHOTS/geom_ocol_c.png" || fatal "crop geom_ocol_c failed"
convert "$SHOTS/border_geom_uncomposited.png" -crop "1x${FH}+${X2O}+${FY}" +repage \
	"png:$SHOTS/geom_ocol_u.png" || fatal "crop geom_ocol_u failed"
AEPIX=$(aepixels geom_ocol_c geom_ocol_u)
check "1px outside right column matches (AE $AEPIX, want == 0)" \
	[ "${AEPIX:-999999}" -eq 0 ]
convert "$SHOTS/border_geom_composited.png" -crop "${FW}x1+${FX}+${Y2O}" +repage \
	"png:$SHOTS/geom_orow_c.png" || fatal "crop geom_orow_c failed"
convert "$SHOTS/border_geom_uncomposited.png" -crop "${FW}x1+${FX}+${Y2O}" +repage \
	"png:$SHOTS/geom_orow_u.png" || fatal "crop geom_orow_u failed"
AEPIX=$(aepixels geom_orow_c geom_orow_u)
check "1px outside bottom row matches (AE $AEPIX, want == 0)" \
	[ "${AEPIX:-999999}" -eq 0 ]
DISPLAY=$DPY xdotool windowactivate --sync "$BORDER_CID"
sleep 0.3
DISPLAY=$DPY xdotool type --delay 40 'preexisting-client-typing'
sleep 0.5
shot border_typed
AEPIX=$(aepixels border_composited border_typed)
check "pre-existing terminal typing repaints (AE $AEPIX, want > 100)" \
	[ "${AEPIX:-0}" -gt 100 ]
shot_crop border_focused "$BORDER_CID"
DISPLAY=$DPY xclock -geometry 120x120+600+100 -update 1 >>"$LOG" 2>&1 &
echo "$!" >> "$PIDFILE"
wait_for 50 sh -c "DISPLAY=$DPY xdotool search --class XClock >/dev/null 2>&1" \
	|| fatal "clock test client did not map"
CLOCK_CID=$(DISPLAY=$DPY wmctrl -l | awk '$NF == "xclock" { print $1; exit }')
[ -n "$CLOCK_CID" ] || fatal "clock client was not listed by the WM"
shot clock_before
sleep 1.2
shot clock_after
AEPIX=$(aepixels clock_before clock_after)
check "embedded client damage repaints without a focus change (AE $AEPIX, want > 10)" \
	[ "${AEPIX:-0}" -gt 10 ]

note "all CRTCs off suppresses painting until an output returns"
FRAMES_BEFORE_CRTC=$(frame_count)
DISPLAY=$DPY "$CRTC" >"$CRTCLOG" 2>&1
CRTC_RC=$?
if [ "$CRTC_RC" -eq 77 ]; then
	printf '%s\n' 'SKIP: direct CRTC off/on is unsupported on this server' | tee -a "$LOG"
elif [ "$CRTC_RC" -ne 0 ]; then
	fatal "direct CRTC off/on cycle failed, see $CRTCLOG"
else
	check "all CRTCs off is detected" \
		grep -q 'event=outputs .*state=off' "$COMPLOG"
	check "all CRTCs off suppresses frame publication" \
		grep -q 'event=frame_suppressed .*reason=outputs_off' "$COMPLOG"
	check "CRTC reactivation resumes frame publication" \
		wait_for 50 sh -c "grep -q 'event=outputs .*state=on' '$COMPLOG' && [ \$(grep -c 'event=frame ' '$COMPLOG') -gt $FRAMES_BEFORE_CRTC ]"
fi

note "content damage publishes during a bounded event burst"
ACTIVE_BEFORE=$(DISPLAY=$DPY xprop -root _NET_ACTIVE_WINDOW)
BURST_MARK=$(wc -l < "$COMPLOG")
if ! DISPLAY=$DPY "$BURST" 8000 >"$BURSTLOG" 2>&1; then
	printf '%s\n' '--- burst client log ---' >>"$LOG"
	while IFS= read -r line; do printf '%s\n' "$line" >>"$LOG"; done <"$BURSTLOG"
	fatal "content-only burst repaint did not reach the root"
fi
BURST_LATENCY=$(sed -n 's/^latency_ms=//p' "$BURSTLOG")
ACTIVE_AFTER=$(DISPLAY=$DPY xprop -root _NET_ACTIVE_WINDOW)
check "burst repaint publishes within 2000 ms (${BURST_LATENCY:-timeout} ms)" \
	[ "${BURST_LATENCY:-999999}" -le 2000 ]
check "burst repaint does not change the active window" \
	[ "$ACTIVE_BEFORE" = "$ACTIVE_AFTER" ]
check "burst repaint is framed by bounded X event batches" \
	wait_for 50 framed_event_batches "$BURST_MARK"
kill -USR1 "$COMP_PID" 2>/dev/null || fatal "could not request wmcompd metrics"
check "SIGUSR1 emits persistent event and screen counters" \
	wait_for 50 sh -c "grep -q 'event=event_summary ' '$COMPLOG' && grep -q 'event=screen_summary ' '$COMPLOG'"
check "X event batches never exceed 64 and metrics include damage" \
	sh -c "grep -q 'event=event_summary .*max_batch=64 ' '$COMPLOG' && grep -Eq 'event=screen_summary .*frames=[1-9][0-9]* .*damage=[1-9][0-9]*' '$COMPLOG'"
PARTIAL_BEFORE=$(grep -c 'event=frame .* full=0' "$COMPLOG" 2>/dev/null)
FRAMES_BEFORE=$(frame_count)
if ! DISPLAY=$DPY "$BURST" 300 >"$BURSTLOG" 2>&1; then
	printf '%s\n' '--- burst client log ---' >>"$LOG"
	while IFS= read -r line; do printf '%s\n' "$line" >>"$LOG"; done <"$BURSTLOG"
	fatal "partial-damage burst failed, see $BURSTLOG"
fi
wait_for 50 sh -c "[ $(frame_count) -gt $FRAMES_BEFORE ]" || true
PARTIAL_AFTER=$(grep -c 'event=frame .* full=0' "$COMPLOG" 2>/dev/null)
check "a client repaint produces damage-region frames (full=0, damage_rects>0)" \
	sh -c "[ $PARTIAL_AFTER -gt $PARTIAL_BEFORE ] && grep -q 'event=frame .* damage_rects=[1-9][0-9]* full=0' '$COMPLOG'"
RELOADS_BEFORE=$(grep -c 'configuration reloaded' "$COMPLOG" 2>/dev/null)
"$WDWRITE" WCompositor UseDamage NO >>"$LOG" 2>&1 \
	|| fatal "could not set UseDamage NO"
msg -q reconfigure >>"$LOG" 2>&1 || fatal "UseDamage NO reconfigure failed"
comp_reloaded_wait "$RELOADS_BEFORE" \
	|| fatal "wmcompd did not reload UseDamage"
NOFRAME_MARK=$(wc -l < "$COMPLOG")
FRAMES_BEFORE_NO=$(frame_count)
if ! DISPLAY=$DPY "$BURST" 300 >"$BURSTLOG" 2>&1; then
	fatal "burst with UseDamage=NO failed"
fi
wait_for 50 sh -c "[ $(frame_count) -gt $FRAMES_BEFORE_NO ]" || true
check "UseDamage NO makes every frame full-screen" \
	sh -c "! tail -n +$((NOFRAME_MARK + 1)) '$COMPLOG' | grep -qE 'event=frame .* full=0\\b'"
RELOADS_BEFORE=$(grep -c 'configuration reloaded' "$COMPLOG" 2>/dev/null)
"$WDWRITE" WCompositor UseDamage YES >>"$LOG" 2>&1 \
	|| fatal "could not set UseDamage YES"
msg -q reconfigure >>"$LOG" 2>&1 || fatal "UseDamage YES reconfigure failed"
comp_reloaded_wait "$RELOADS_BEFORE" \
	|| fatal "wmcompd did not reload UseDamage"
YESFRAME_MARK=$(wc -l < "$COMPLOG")
FRAMES_BEFORE_YES=$(frame_count)
if ! DISPLAY=$DPY "$BURST" 300 >"$BURSTLOG" 2>&1; then
	fatal "burst with UseDamage=YES failed"
fi
wait_for 50 sh -c "[ $(frame_count) -gt $FRAMES_BEFORE_YES ]" || true
check "UseDamage YES resumes damage-region painting" \
	sh -c "tail -n +$((YESFRAME_MARK + 1)) '$COMPLOG' | grep -q 'event=frame .* damage_rects=[1-9][0-9]* full=0'"

note "occlusion-aware damage subtraction under an opaque peer"
DISPLAY=$DPY "$COVER" >"$COVERLOG" 2>&1 &
COVER_PID=$!
echo "$COVER_PID" >> "$PIDFILE"
wait_for 50 sh -c "grep -q '^win=' '$COVERLOG'" \
	|| fatal "cover client did not map its windows"
sleep 0.5
OCC_MARK=$(wc -l < "$COMPLOG")
SHOTS_CROP="190x146+10+10"
xwd_crop() {
	DISPLAY=$DPY xwd -root -silent | convert xwd:- -crop "$SHOTS_CROP" +repage "png:$SHOTS/$1.png" \
		>>"$LOG" 2>&1
}
xwd_crop cover_before || fatal "screenshot cover_before failed"
kill -USR1 "$COVER_PID" >>"$LOG" 2>&1 || fatal "could not trigger the cover client"
wait_for 50 sh -c "grep -q '^redrew' '$COVERLOG'" \
	|| fatal "cover client did not repaint"
check "damage under an opaque window is subtracted (occ>=1, full=0)" \
	wait_for 50 sh -c "tail -n +$((OCC_MARK + 1)) '$COMPLOG' | grep -qE 'event=frame .* full=0 occ=[1-9][0-9]*'"
xwd_crop cover_after || fatal "screenshot cover_after failed"
AEPIX=$(aepixels cover_before cover_after)
check "opaque peer keeps its pixels when lower damage repaints (AE $AEPIX, want <= 100)" \
	[ "${AEPIX:-999999}" -le 100 ]
kill "$COVER_PID" >>"$LOG" 2>&1
wait "$COVER_PID" 2>/dev/null
sleep 0.5

note "a shape larger than its window cannot occlude lower windows"
DISPLAY=$DPY "$COVER" --shape-oversize >"$COVERLOG" 2>&1 &
COVER_PID=$!
echo "$COVER_PID" >> "$PIDFILE"
wait_for 50 sh -c "grep -q '^win=' '$COVERLOG'" \
	|| fatal "hostile-shape client did not map its windows"
sleep 0.5
wait_for 50 pixel_is 300 200 '#000000' || fatal "hostile-shape lower window not black before repaint"
kill -USR1 "$COVER_PID" >>"$LOG" 2>&1 || fatal "could not trigger the hostile-shape client"
wait_for 50 sh -c "grep -q '^redrew' '$COVERLOG'" \
	|| fatal "hostile-shape client did not repaint"
check "phantom shape area does not suppress the lower window repaint" \
	wait_for 50 pixel_is 300 200 '#FFFFFF'
check "legitimately covered pixels stay composited" \
	pixel_is 100 100 '#000000'
kill "$COVER_PID" >>"$LOG" 2>&1
wait "$COVER_PID" 2>/dev/null
sleep 0.5

note "DisableComposite tears down compositing and re-enables it"
"$WDWRITE" WCompositor DisableComposite YES >>"$LOG" 2>&1 \
	|| fatal "could not set DisableComposite YES"
msg -q reconfigure >>"$LOG" 2>&1 || fatal "DisableComposite YES reconfigure failed"
comp_log_wait 'compositing disabled by configuration' \
	|| fatal "DisableComposite did not tear down compositing"
comp_log_wait 'compositing paused' \
	|| fatal "DisableComposite did not pause compositing"
sleep 0.2
FRAMES_DISABLED=$(frame_count)
sleep 0.3
FRAMES_STILL=$(frame_count)
check "no frames are painted while DisableComposite is set" \
	[ "$FRAMES_STILL" -eq "$FRAMES_DISABLED" ]
"$WDWRITE" WCompositor DisableComposite NO >>"$LOG" 2>&1 \
	|| fatal "could not set DisableComposite NO"
msg -q reconfigure >>"$LOG" 2>&1 || fatal "DisableComposite NO reconfigure failed"

comp_log_wait 'compositing enabled by configuration' \
	|| fatal "DisableComposite did not resume compositing"
FRAMES_REENABLED=$(frame_count)
wait_for 50 frame_count_after "$FRAMES_REENABLED" \
	|| fatal "no frames painted after DisableComposite was cleared"
check "compositing resumed after DisableComposite was cleared" \
	grep -q 'compositing enabled by configuration' "$COMPLOG"

DISPLAY=$DPY xterm -title BORDER_FOCUS_PROBE -geometry 40x8+700+400 \
	-e 'sleep 600' >>"$LOG" 2>&1 &
echo "$!" >> "$PIDFILE"
FOCUS_CID=
wait_for 50 sh -c "DISPLAY=$DPY wmctrl -l | grep -q BORDER_FOCUS_PROBE"
FOCUS_CID=$(DISPLAY=$DPY wmctrl -l | awk '$NF == "BORDER_FOCUS_PROBE" { print $1; exit }')
[ -n "$FOCUS_CID" ] || fatal "second focus test client was not listed by the WM"
DISPLAY=$DPY xdotool windowactivate --sync "$FOCUS_CID"
sleep 0.3
shot_crop border_unfocused "$BORDER_CID"
AEPIX=$(aepixels border_focused border_unfocused)
check "inactive terminal dims while focused terminal stays opaque (AE $AEPIX, want > 100)" \
	[ "${AEPIX:-0}" -gt 100 ]
DISPLAY=$DPY wmctrl -i -c "$FOCUS_CID" >>"$LOG" 2>&1
DISPLAY=$DPY wmctrl -i -c "$BORDER_CID" >>"$LOG" 2>&1
wait_for 50 sh -c "! DISPLAY=$DPY xdotool search --class XTerm >/dev/null 2>&1" \
	|| fatal "border test xterm did not exit"

note "InactiveDim keeps unfocused windows opaque"
DISPLAY=$DPY xterm -title DIM_PROBE -geometry 20x5+80+500 -bg white -fg black \
	-e 'sleep 900' >>"$LOG" 2>&1 &
echo "$!" >> "$PIDFILE"
wait_for 50 sh -c "DISPLAY=$DPY wmctrl -l | grep -q DIM_PROBE" \
	|| fatal "dim test xterm did not map"
DIM_CID=$(DISPLAY=$DPY wmctrl -l | awk '$NF == "DIM_PROBE" { print $1; exit }')
[ -n "$DIM_CID" ] || fatal "dim test xterm was not listed by the WM"
DISPLAY=$DPY xterm -title DIM_SINK -geometry 20x5+420+540 -bg black -fg white \
	-e 'sleep 900' >>"$LOG" 2>&1 &
echo "$!" >> "$PIDFILE"
wait_for 50 sh -c "DISPLAY=$DPY wmctrl -l | grep -q DIM_SINK" \
	|| fatal "dim sink xterm did not map"
SINK_CID=$(DISPLAY=$DPY wmctrl -l | awk '$NF == "DIM_SINK" { print $1; exit }')
DISPLAY=$DPY xdotool windowactivate --sync "$SINK_CID"
sleep 0.3
RELOADS_BEFORE=$(grep -c 'configuration reloaded' "$COMPLOG" 2>/dev/null)
"$WDWRITE" WCompositor InactiveDim 100 >>"$LOG" 2>&1 \
	|| fatal "could not set InactiveDim 100"
msg -q reconfigure >>"$LOG" 2>&1 || fatal "InactiveDim 100 reconfigure failed"
comp_reloaded_wait "$RELOADS_BEFORE" \
	|| fatal "wmcompd did not reload InactiveDim"
sleep 0.5
set -- $(DISPLAY=$DPY xwininfo -id "$DIM_CID" | awk \
	'/Absolute upper-left X/{x=$NF} /Absolute upper-left Y/{y=$NF} /Width:/{w=$NF} /Height:/{h=$NF} END{print x,y,w,h}')
DIM_X=$(( $1 + $3 / 2 ))
DIM_Y=$(( $2 + $4 / 2 ))
PX=$(pixel_at "$DIM_X" "$DIM_Y")
check "unfocused window dims to opaque black with InactiveDim=100 ($PX, want #000000)" \
	[ "$PX" = "#000000" ]
RELOADS_BEFORE=$(grep -c 'configuration reloaded' "$COMPLOG" 2>/dev/null)
"$WDWRITE" WCompositor InactiveDim 0 >>"$LOG" 2>&1 \
	|| fatal "could not clear InactiveDim"
msg -q reconfigure >>"$LOG" 2>&1 || fatal "InactiveDim 0 reconfigure failed"
comp_reloaded_wait "$RELOADS_BEFORE" \
	|| fatal "wmcompd did not reload InactiveDim"
sleep 0.5
PX=$(pixel_at "$DIM_X" "$DIM_Y")
check "InactiveDim=0 restores the fade rule ($PX, want != #000000)" \
	[ "${PX:-#000000}" != "#000000" ]
DISPLAY=$DPY wmctrl -i -c "$DIM_CID" >>"$LOG" 2>&1
DISPLAY=$DPY wmctrl -i -c "$SINK_CID" >>"$LOG" 2>&1
wait_for 50 sh -c "! DISPLAY=$DPY xdotool search --class XTerm >/dev/null 2>&1" \
	|| fatal "dim test xterms did not exit"
DISPLAY=$DPY xdotool windowkill "$CLOCK_CID" >>"$LOG" 2>&1
sleep 1

shot wall

note "root menu opens and closes under compositor"
MAP_BEFORE=$(map_event_count)
UNMAP_BEFORE=$(unmap_event_count)
DISPLAY=$DPY xdotool mousemove 500 400 click 3 >>"$LOG" 2>&1
check "root menu MapNotify reaches an independent root listener" \
	wait_for 50 map_events_increased "$MAP_BEFORE"
shot rootmenu
AEPIX=$(aepixels wall rootmenu)
check "root menu is composited (AE $AEPIX, want > 1000)" \
	[ "${AEPIX:-0}" -gt 1000 ]
DISPLAY=$DPY xdotool mousemove 100 100 click 3 >>"$LOG" 2>&1
check "root menu UnmapNotify reaches an independent root listener" \
	wait_for 50 unmap_events_increased "$UNMAP_BEFORE"

note "bordered popup over white shows no backdrop strips"
DISPLAY=$DPY xterm -title STRIP_PROBE -geometry 100x24+40+50 -bg white -fg black \
	-e 'sleep 600' >>"$LOG" 2>&1 &
STRIP_PID=$!
echo "$STRIP_PID" >> "$PIDFILE"
wait_for 50 sh -c "DISPLAY=$DPY wmctrl -l | grep -q STRIP_PROBE" \
	|| fatal "strip probe xterm did not map"
sleep 0.5
PX=560
PY=250
DISPLAY=$DPY xdotool mousemove $PX $PY click 2 >>"$LOG" 2>&1
sleep 0.3
MENUINFO=$(DISPLAY=$DPY xwininfo -root -tree | awk -v px="$PX" -v py="$PY" '
	/\(has no name\)/ {
		if (match($0, /[0-9]+x[0-9]+\+[0-9]+\+[0-9]+/)) {
			g = substr($0, RSTART, RLENGTH); split(g, a, /[x+]/)
			w = a[1] + 0; h = a[2] + 0; x = a[3] + 0; y = a[4] + 0
			if (px >= x && px < x + w && py >= y && py < y + h) {
				area = w * h
				if (best == 0 || area < best) {
					best = area; bx = x; by = y; bw = w; bh = h
				}
			}
		}
	}
	END { if (best > 0) print bx, by, bw, bh }')
set -- $MENUINFO
[ $# -eq 4 ] || fatal "window list menu did not map under the pointer"
MX=$1
MY=$2
MH=$4
PX_TOP=$(pixel_at $((MX + 10)) $((MY - 1)))
PX_LEFT=$(pixel_at $((MX - 1)) $((MY + MH / 2)))
check "popup top edge shows the white backdrop below ($PX_TOP, want #FFFFFF)" \
	[ "$PX_TOP" = "#FFFFFF" ]
check "popup left edge shows the white backdrop left ($PX_LEFT, want #FFFFFF)" \
	[ "$PX_LEFT" = "#FFFFFF" ]
DISPLAY=$DPY xdotool mousemove 15 300 click 1 >>"$LOG" 2>&1
sleep 0.3
DISPLAY=$DPY wmctrl -i -c "$(DISPLAY=$DPY wmctrl -l | awk '$NF == "STRIP_PROBE" { print $1; exit }')" >>"$LOG" 2>&1
wait_for 50 sh -c "! DISPLAY=$DPY wmctrl -l | grep -q STRIP_PROBE" \
	|| fatal "strip probe xterm did not exit"

note "client-drawn shadows do not gain a rectangular compositor shadow"
RELOADS_BEFORE=$(grep -c 'configuration reloaded' "$COMPLOG" 2>/dev/null)
"$WDWRITE" WCompositor ShowFrameShadow YES >>"$LOG" 2>&1 \
	|| fatal "could not enable frame shadows"
"$WDWRITE" WCompositor ShowPopupShadow YES >>"$LOG" 2>&1 \
	|| fatal "could not enable popup shadows"
msg -q reconfigure >>"$LOG" 2>&1 || fatal "shadow reconfigure failed"
comp_reloaded_wait "$RELOADS_BEFORE" \
	|| fatal "wmcompd did not reload shadow settings"
sleep 0.5
SHADOW_BASE=$(pixel_at 598 530)
SHADOW_BODY_BASE=$(pixel_at 700 530)
DISPLAY=$DPY "$COVER" --shadow-probe >"$COVERLOG" 2>&1 &
SHADOW_PID=$!
echo "$SHADOW_PID" >> "$PIDFILE"
wait_for 50 sh -c "grep -q '^win=' '$COVERLOG'" \
	|| fatal "shadow probe did not map"
SHADOW_WIN=$(sed -n 's/^win=//p' "$COVERLOG" | head -n1)
check "ARGB probe is composited" wait_for 50 pixel_is_not 700 530 "$SHADOW_BODY_BASE"
check "initial client shadow margins suppress the extra shadow" \
	wait_for 50 pixel_is 598 530 "$SHADOW_BASE"
DISPLAY=$DPY xdotool windowsize "$SHADOW_WIN" 40 160 >>"$LOG" 2>&1 \
	|| fatal "could not resize shadow probe"
check "margins outside resized geometry retain the compositor shadow" \
	wait_for 50 pixel_is_not 598 530 "$SHADOW_BASE"
DISPLAY=$DPY xdotool windowsize "$SHADOW_WIN" 200 160 >>"$LOG" 2>&1 \
	|| fatal "could not restore shadow probe size"
check "margins valid after resize suppress the shadow" \
	wait_for 50 pixel_is 598 530 "$SHADOW_BASE"
DISPLAY=$DPY xprop -id "$SHADOW_WIN" -remove _GTK_FRAME_EXTENTS >>"$LOG" 2>&1 \
	|| fatal "could not remove shadow margins"
check "removing margins restores the compositor shadow" \
	wait_for 50 pixel_is_not 598 530 "$SHADOW_BASE"
DISPLAY=$DPY xprop -id "$SHADOW_WIN" -f _GTK_FRAME_EXTENTS 32c \
	-set _GTK_FRAME_EXTENTS '24, 24, 12, 36' >>"$LOG" 2>&1 \
	|| fatal "could not restore shadow margins"
check "adding margins repaints the old shadow extent" \
	wait_for 50 pixel_is 598 530 "$SHADOW_BASE"
DISPLAY=$DPY xprop -id "$SHADOW_WIN" -f _GTK_FRAME_EXTENTS 32c \
	-set _GTK_FRAME_EXTENTS '0, 0, 0, 0' >>"$LOG" 2>&1 \
	|| fatal "could not set zero shadow margins"
check "zero margins retain the compositor shadow" \
	wait_for 50 pixel_is_not 598 530 "$SHADOW_BASE"
DISPLAY=$DPY xprop -id "$SHADOW_WIN" -f _GTK_FRAME_EXTENTS 32c \
	-set _GTK_FRAME_EXTENTS '24, 24, 12, 36' >>"$LOG" 2>&1 \
	|| fatal "could not restore shadow margins"
check "valid margins remove the shadow again" \
	wait_for 50 pixel_is 598 530 "$SHADOW_BASE"
DISPLAY=$DPY xprop -id "$SHADOW_WIN" -f _GTK_FRAME_EXTENTS 32c \
	-set _GTK_FRAME_EXTENTS '200, 1, 0, 0' >>"$LOG" 2>&1 \
	|| fatal "could not set oversized shadow margins"
check "out-of-bounds margins retain the compositor shadow" \
	wait_for 50 pixel_is_not 598 530 "$SHADOW_BASE"
DISPLAY=$DPY xprop -id "$SHADOW_WIN" -f _GTK_FRAME_EXTENTS 32c \
	-set _GTK_FRAME_EXTENTS '24, 24, 12, 36' >>"$LOG" 2>&1 \
	|| fatal "could not restore shadow margins"
check "valid margins remove the shadow after an invalid value" \
	wait_for 50 pixel_is 598 530 "$SHADOW_BASE"
DISPLAY=$DPY xprop -id "$SHADOW_WIN" -f _GTK_FRAME_EXTENTS 8c \
	-set _GTK_FRAME_EXTENTS '1, 1, 1, 1' >>"$LOG" 2>&1 \
	|| fatal "could not set malformed shadow margins"
check "wrong-format margins retain the compositor shadow" \
	wait_for 50 pixel_is_not 598 530 "$SHADOW_BASE"
DISPLAY=$DPY xprop -id "$SHADOW_WIN" -f _GTK_FRAME_EXTENTS 32c \
	-set _GTK_FRAME_EXTENTS '24, 24, 12, 36' >>"$LOG" 2>&1 \
	|| fatal "could not restore shadow margins"
check "valid margins remove the shadow after a wrong format" \
	wait_for 50 pixel_is 598 530 "$SHADOW_BASE"
DISPLAY=$DPY xprop -id "$SHADOW_WIN" -f _GTK_FRAME_EXTENTS 32c \
	-set _GTK_FRAME_EXTENTS '24, 24, 12, 36, 1' >>"$LOG" 2>&1 \
	|| fatal "could not set overlong shadow margins"
check "overlong margins retain the compositor shadow" \
	wait_for 50 pixel_is_not 598 530 "$SHADOW_BASE"
DISPLAY=$DPY xprop -id "$SHADOW_WIN" -f _NET_WM_WINDOW_TYPE 32a \
	-set _NET_WM_WINDOW_TYPE _NET_WM_WINDOW_TYPE_POPUP_MENU >>"$LOG" 2>&1 \
	|| fatal "could not change shadow probe type"
DISPLAY=$DPY xprop -id "$SHADOW_WIN" -f _GTK_FRAME_EXTENTS 32c \
	-set _GTK_FRAME_EXTENTS '24, 24, 12, 36' >>"$LOG" 2>&1 \
	|| fatal "could not restore popup shadow margins"
check "client shadow margins also suppress popup shadows" \
	wait_for 50 pixel_is 598 530 "$SHADOW_BASE"
DISPLAY=$DPY xprop -id "$SHADOW_WIN" -remove _GTK_FRAME_EXTENTS >>"$LOG" 2>&1 \
	|| fatal "could not remove popup shadow margins"
check "popup without margins has a compositor shadow" \
	wait_for 50 pixel_is_not 598 530 "$SHADOW_BASE"
DISPLAY=$DPY xdotool windowkill "$SHADOW_WIN" >>"$LOG" 2>&1 \
	|| fatal "could not close shadow probe"
wait_for 50 pid_gone "$SHADOW_PID" || fatal "shadow probe did not exit"
check "closing the ARGB probe restores the backdrop" \
	wait_for 50 pixel_is 598 530 "$SHADOW_BASE"
DISPLAY=$DPY "$COVER" --shadow-probe-rgb >"$COVERLOG" 2>&1 &
SHADOW_PID=$!
echo "$SHADOW_PID" >> "$PIDFILE"
wait_for 50 sh -c "grep -q '^win=' '$COVERLOG'" \
	|| fatal "RGB shadow probe did not map"
SHADOW_WIN=$(sed -n 's/^win=//p' "$COVERLOG" | head -n1)
check "non-ARGB windows keep their compositor shadows" \
	wait_for 50 pixel_is_not 598 530 "$SHADOW_BASE"
DISPLAY=$DPY xdotool windowkill "$SHADOW_WIN" >>"$LOG" 2>&1 \
	|| fatal "could not close RGB shadow probe"
wait_for 50 pid_gone "$SHADOW_PID" || fatal "RGB shadow probe did not exit"
RELOADS_BEFORE=$(grep -c 'configuration reloaded' "$COMPLOG" 2>/dev/null)
"$WDWRITE" WCompositor ShowFrameShadow NO >>"$LOG" 2>&1 \
	|| fatal "could not disable frame shadows"
"$WDWRITE" WCompositor ShowPopupShadow NO >>"$LOG" 2>&1 \
	|| fatal "could not disable popup shadows"
msg -q reconfigure >>"$LOG" 2>&1 || fatal "shadow reset failed"
comp_reloaded_wait "$RELOADS_BEFORE" \
	|| fatal "wmcompd did not reload shadow reset"

note "window with more than 64 shape rectangles keeps its far bands"
SHAPE_BG=$(pixel_at 700 643)
DISPLAY=$DPY "$COVER" --shape-probe >"$COVERLOG" 2>&1 &
SHAPE_PID=$!
echo "$SHAPE_PID" >> "$PIDFILE"
wait_for 50 sh -c "grep -q '^win=' '$COVERLOG'" \
	|| fatal "shape probe did not map"
SHAPE_WIN=$(sed -n 's/^win=//p' "$COVERLOG" | head -n1)
sleep 1
for DBGY in 450 451 453 639 642 645; do
	printf 'shape-debug y=%s pixel=%s\n' "$DBGY" "$(pixel_at 700 "$DBGY")" | tee -a "$LOG"
done
check "shape band beyond the 64th rectangle is visible" \
	wait_for 50 pixel_is 700 642 '#FFFFFF'
check "gap beyond the 64th rectangle shows the backdrop" \
	wait_for 50 pixel_is 700 643 "$SHAPE_BG"
DISPLAY=$DPY xdotool windowkill "$SHAPE_WIN" >>"$LOG" 2>&1 \
	|| fatal "could not close shape probe"
wait_for 50 pid_gone "$SHAPE_PID" || fatal "shape probe did not exit"

note "wireframe fill color and opacity are configurable"
DISPLAY=$DPY xterm -title WIREFRAME_FILL_PROBE -geometry 40x8+120+120 \
	-bg black -fg white -e 'sleep 600' >>"$LOG" 2>&1 &
WF_PID=$!
echo "$WF_PID" >> "$PIDFILE"
wait_for 50 sh -c "DISPLAY=$DPY wmctrl -l | grep -q WIREFRAME_FILL_PROBE" \
	|| fatal "wireframe test xterm did not map"
WF_CID=$(DISPLAY=$DPY wmctrl -l | awk '$NF == "WIREFRAME_FILL_PROBE" { print $1; exit }')
[ -n "$WF_CID" ] || fatal "wireframe test client was not listed by the WM"
wireframe_drag "$WF_CID" 350 250
WF_FILLED=$(pixel_at "$WF_PX" "$WF_PY")
shot wireframe_filled
DISPLAY=$DPY xdotool mouseup 1 >>"$LOG" 2>&1
check "configured wireframe fill color is painted ($WF_FILLED)" [ "$WF_FILLED" = "#FF0000" ]
sleep 1.1
LD_LIBRARY_PATH="$WMLIBS${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
	"$WDWRITE" WCompositor WireframeFillOpacity 0 >>"$LOG" 2>&1 \
	|| fatal "could not disable the wireframe fill"
msg -q reconfigure >>"$LOG" 2>&1 || fatal "wireframe reconfigure failed"
sleep 0.3
wireframe_drag "$WF_CID" -200 -120
WF_EMPTY=$(pixel_at "$WF_PX" "$WF_PY")
shot wireframe_empty
DISPLAY=$DPY xdotool mouseup 1 >>"$LOG" 2>&1
check "zero wireframe opacity leaves the interior transparent ($WF_EMPTY, baseline $WF_BASE)" \
	[ "$WF_EMPTY" = "$WF_BASE" ]
DISPLAY=$DPY wmctrl -i -c "$WF_CID" >>"$LOG" 2>&1
wait_for 50 sh -c "! DISPLAY=$DPY xdotool search --class XTerm >/dev/null 2>&1" \
	|| fatal "wireframe test xterm did not exit"

note "fullscreen window on the composited path (bypass=2)"
DISPLAY=$DPY xterm -geometry 80x24 -bg black -fg white -e 'sleep 600' >>"$LOG" 2>&1 &
XT_PID=$!
echo $! >> "$PIDFILE"
wait_for 50 sh -c "DISPLAY=$DPY xdotool search --class XTerm >/dev/null 2>&1" \
	|| fatal "xterm did not map"
CID=$(DISPLAY=$DPY xdotool search --class XTerm | tail -n1)
wait_for 50 sh -c "DISPLAY=$DPY xwininfo -id '$CID' 2>/dev/null | grep -q 'Map State: IsViewable'" \
	|| fatal "xterm was not managed"
DISPLAY=$DPY xprop -id "$CID" -f _NET_WM_BYPASS_COMPOSITOR 32c \
	-set _NET_WM_BYPASS_COMPOSITOR 2 >>"$LOG" 2>&1 \
	|| fatal "xprop bypass=2 failed"
DISPLAY=$DPY wmctrl -i -r "$CID" -b add,fullscreen >>"$LOG" 2>&1 \
	|| fatal "wmctrl fullscreen failed"
wait_for 50 sh -c "w=\$(DISPLAY=$DPY xwininfo -id \"$CID\" 2>/dev/null | awk '/Width:/ {print \$2}'); [ \"\${w:-0}\" -ge \"$SCR_W\" ]" \
	|| fatal "client never reached fullscreen"
COMP_BEFORE=$(unredir_count)
wait_frame_painted 75 || fail "fullscreen frame never reached the root"
check "bypass=2 window was NOT unredirected" \
	[ "$(unredir_count)" = "$COMP_BEFORE" ]
shot bypass2

note "bypass=0 makes the window unredirectable"
DISPLAY=$DPY xprop -id "$CID" -f _NET_WM_BYPASS_COMPOSITOR 32c \
	-set _NET_WM_BYPASS_COMPOSITOR 0 >>"$LOG" 2>&1 \
	|| fatal "xprop bypass=0 failed"
wait_for 50 sh -c "[ \$(grep -c 'unredirected 0x' '$COMPLOG') -gt $COMP_BEFORE ]" \
	|| fatal "window was not unredirected, see $COMPLOG"
shot unredir
AEPIX=$(aepixels bypass2 unredir)
check "pixels identical before/after unredirection (AE $AEPIX, want <= 100)" \
	[ "${AEPIX:-999999}" -le 100 ]

note "destroying the unredirected window repaints the root"
DISPLAY=$DPY xdotool windowclose "$CID" >>"$LOG" 2>&1 || fatal "windowclose failed"
wait_for 50 sh -c "! DISPLAY=$DPY xdotool search --class XTerm >/dev/null 2>&1" \
	|| fatal "xterm did not exit"
check "redirect teardown logged after the unredirected window vanished" \
	grep -q 'redirect teardown' "$COMPLOG"
n=0
while [ "$n" -lt 75 ]; do
	DISPLAY=$DPY xwd -root -silent | convert xwd:- "png:$SHOTS/afterdeath.png" \
		>>"$LOG" 2>&1 || fatal "screenshot afterdeath failed"
	AEPIX=$(aepixels wall afterdeath)
	if [ "${AEPIX:-999999}" -le 100 ]; then
		break
	fi
	sleep 0.2
	n=$((n + 1))
done
AEPIX=$(aepixels wall afterdeath)
check "wallpaper repainted after unredirected window destroyed (AE $AEPIX, want <= 100)" \
	[ "${AEPIX:-999999}" -le 100 ]

note "opacity below 100% re-redirects the fullscreen window"
DISPLAY=$DPY xterm -geometry 80x24 -bg black -fg white -e 'sleep 600' >>"$LOG" 2>&1 &
XT2_PID=$!
echo $! >> "$PIDFILE"
wait_for 50 sh -c "DISPLAY=$DPY xdotool search --class XTerm >/dev/null 2>&1" \
	|| fatal "second xterm did not map"
CID=$(DISPLAY=$DPY xdotool search --class XTerm | tail -n1)
wait_for 50 sh -c "DISPLAY=$DPY xwininfo -id '$CID' 2>/dev/null | grep -q 'Map State: IsViewable'" \
	|| fatal "second xterm was not managed"
DISPLAY=$DPY wmctrl -i -r "$CID" -b add,fullscreen >>"$LOG" 2>&1 \
	|| fatal "wmctrl fullscreen failed"
wait_for 50 sh -c "w=\$(DISPLAY=$DPY xwininfo -id \"$CID\" 2>/dev/null | awk '/Width:/ {print \$2}'); [ \"\${w:-0}\" -ge \"$SCR_W\" ]" \
	|| fatal "second client never reached fullscreen"
UNREDIR_BEFORE=$(unredir_count)
REDIRECTED_BEFORE=$(redirected_count)
DISPLAY=$DPY xprop -id "$CID" -f _NET_WM_WINDOW_OPACITY 32c \
	-set _NET_WM_WINDOW_OPACITY 2147483648 >>"$LOG" 2>&1 \
	|| fatal "xprop opacity failed"
wait_for 150 sh -c "[ \$(grep -c 're-redirected 0x' '$COMPLOG') -gt $REDIRECTED_BEFORE ]" \
	|| fail "opacity 50% did not re-redirect the window"
shot midopacity
AEPIX=$(aepixels wall midopacity)
check "50% opacity blends with the wallpaper (AE $AEPIX, want > 1000)" \
	[ "${AEPIX:-0}" -gt 1000 ]

note "opacity back to 100% re-unredirects"
UNREDIR_NOW=$(unredir_count)
DISPLAY=$DPY xprop -id "$CID" -f _NET_WM_WINDOW_OPACITY 32c \
	-set _NET_WM_WINDOW_OPACITY 4294967295 >>"$LOG" 2>&1 \
	|| fatal "xprop opacity reset failed"
wait_for 150 sh -c "[ \$(grep -c 'unredirected 0x' '$COMPLOG') -gt $UNREDIR_NOW ]" \
	|| fail "opacity 100% did not re-unredirect the window"
REDIRECTED_BEFORE2=$(redirected_count)

note "malformed bypass property keeps the no-preference behaviour"
DISPLAY=$DPY xprop -id "$CID" -f _NET_WM_BYPASS_COMPOSITOR 8i \
	-set _NET_WM_BYPASS_COMPOSITOR 2 >>"$LOG" 2>&1 \
	|| fatal "xprop malformed bypass failed"
sleep 1
check "wmcompd still alive with a format-8 bypass property" compd_running
DISPLAY=$DPY xprop -id "$CID" -f _NET_WM_BYPASS_COMPOSITOR 32c \
	-set _NET_WM_BYPASS_COMPOSITOR 2 >>"$LOG" 2>&1 \
	|| fatal "xprop bypass=2 restore failed"
wait_for 150 sh -c "[ \$(grep -c 're-redirected 0x' '$COMPLOG') -gt $REDIRECTED_BEFORE2 ]" \
	|| fail "bypass=2 did not re-redirect the window"

note "unredirect grants are delayed but re-direction remains immediate"
RELOADS_BEFORE=$(grep -c 'configuration reloaded' "$COMPLOG" 2>/dev/null)
LD_LIBRARY_PATH="$WMLIBS${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
	"$WDWRITE" WCompositor UnredirectDelayMs 1000 >>"$LOG" 2>&1 \
	|| fatal "could not configure the unredirect delay"
comp_reloaded_wait "$RELOADS_BEFORE" \
	|| fatal "wmcompd did not reload the unredirect delay"
DELAY_BEFORE=$(unredir_count)
DISPLAY=$DPY xprop -id "$CID" -f _NET_WM_BYPASS_COMPOSITOR 32c \
	-set _NET_WM_BYPASS_COMPOSITOR 0 >>"$LOG" 2>&1 \
	|| fatal "xprop delayed bypass=0 failed"
sleep 0.2
check "unredirect grant waits for the configured delay" \
	[ "$(unredir_count)" = "$DELAY_BEFORE" ]
wait_for 50 sh -c "[ \$(grep -c 'unredirected 0x' '$COMPLOG') -gt $DELAY_BEFORE ]" \
	|| fatal "delayed unredirect was never granted"
DELAY_REDIRECTED=$(redirected_count)
DISPLAY=$DPY xprop -id "$CID" -f _NET_WM_WINDOW_OPACITY 32c \
	-set _NET_WM_WINDOW_OPACITY 2147483648 >>"$LOG" 2>&1 \
	|| fatal "xprop delayed opacity failed"
check "re-direction remains immediate with a grant delay configured" \
	wait_for 150 sh -c "[ \$(grep -c 're-redirected 0x' '$COMPLOG') -gt $DELAY_REDIRECTED ]"


note "killing wmcompd leaves windows usable"
kill "$COMP_PID" 2>/dev/null
wait_for 50 pid_gone "$COMP_PID" || fail "wmcompd ignored SIGTERM"
check "client still alive after the compositor died" kill -0 "$XT2_PID"
client_answers() {
	DISPLAY=$DPY xwininfo -id "$CID" >/dev/null 2>&1
}
check "client still answers after the compositor died" client_answers
if ! client_answers; then
	{ echo "CID $CID no longer answers:"
	  DISPLAY=$DPY xwininfo -id "$CID" 2>&1
	  DISPLAY=$DPY xprop -id "$CID" WM_STATE _NET_WM_STATE 2>&1 | head -5
	} | tee -a "$LOG"
fi

note "OSD depth after compositor is gone (24)"
OSD_XID=$(osd_trigger_and_find 1) || fatal "workspace OSD did not map after loss"
check "OSD depth is 24 after compositor died" \
	[ "$(osd_depth "$OSD_XID")" = "24" ]
msg -q workspace 0 >/dev/null 2>&1 || true

note "restart wmcompd and OSD depth returns to 32"
LD_LIBRARY_PATH="$WMLIBS${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
	DISPLAY=$DPY "$WMCOMPD" --debug >>"$COMPLOG" 2>&1 < /dev/null &
COMP_PID=$!
echo "$COMP_PID" > "$COMPPID"
echo "$COMP_PID" >> "$PIDFILE"
wait_for 50 compd_running || fatal "wmcompd did not restart, see $COMPLOG"
# a fresh compositor makes every client redraw, which can keep the WM
# busy for a while; wait until the log goes quiet before switching
QS=0
PREV=0
while [ "$QS" -lt 60 ]; do
	CUR=$(wc -l < "$COMPLOG")
	if [ "$CUR" = "$PREV" ]; then
		break
	fi
	PREV=$CUR
	sleep 0.5
	QS=$((QS + 1))
done
OSD_XID=$(osd_trigger_and_find 1) || fatal "workspace OSD did not map after restart"
check "OSD depth is 32 after compositor restarted" \
	[ "$(osd_depth "$OSD_XID")" = "32" ]
msg -q workspace 0 >/dev/null 2>&1 || true

msg -q exit >>"$LOG" 2>&1
wait_for 50 pid_gone "$WMAKER_PID"
kill "$XVFB_PID" 2>/dev/null

note "comp drive summary"
printf 'PASS: %d, FAIL: %d\n' "$PASSED" "$FAILED" | tee -a "$LOG"
total=$((PASSED + FAILED))
[ "$FAILED" -eq 0 ] && [ "$total" -gt 0 ]
