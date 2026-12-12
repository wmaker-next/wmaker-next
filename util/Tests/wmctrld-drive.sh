#!/bin/sh
# Integration test for wmctrld against a private wmaker instance with
# fake backends: a sysfs backlight tree, a stateful fake wpctl, and a
# fake MPRIS player on a private session bus. No root, i2c, PipeWire
# or real player is required.

set -u

top_builddir=${top_builddir:-../..}
DPY=${WMCTRLD_DRIVE_DISPLAY:-:96}
RUNTIME=$(mktemp -d /tmp/wmctrld-drive.XXXXXX) || exit 99
PIDFILE="$RUNTIME/pids"
LOG="$RUNTIME/wmctrld.log"
WMHOME="$RUNTIME/home"
WMLIBS="$top_builddir/WINGs/.libs:$top_builddir/wrlib/.libs"
WMAKER="$top_builddir/src/.libs/wmaker"
WMCTRLD="$top_builddir/util/wmctrld"
WMAKERMSG="$top_builddir/util/.libs/wmakermsg"
SOCKET=
OSD_XID=

: > "$PIDFILE"
: > "$LOG"

kill_test_pid()
{
	kt_pid=$1
	grep -Fxq "$kt_pid" "$PIDFILE" || return 1
	pgrep -a -u "$(id -u)" | grep -q "^$kt_pid " || return 1
	tr '\0' '\n' < "/proc/$kt_pid/environ" 2>/dev/null | grep -Fxq "DISPLAY=$DPY" || return 1
	kill "$kt_pid" 2>/dev/null
}

cleanup()
{
	while read -r pid; do
		[ -n "$pid" ] && kill_test_pid "$pid"
	done < "$PIDFILE"
	rm -rf "$RUNTIME"
}
trap cleanup EXIT

skip_all()
{
	printf 'SKIP: %s\n' "$*"
	exit 77
}

PASSED=0
FAILED=0
note() { printf '\n=== %s ===\n' "$*" >> "$LOG"; }
ok() { PASSED=$((PASSED + 1)); printf 'PASS: %s\n' "$*" | tee -a "$LOG"; }
bad() { FAILED=$((FAILED + 1)); printf 'FAIL: %s\n' "$*" | tee -a "$LOG"; }
check() {
	c_desc=$1
	shift
	if "$@"; then ok "$c_desc"; else bad "$c_desc"; fi
}
fatal() { printf 'FATAL: %s\n' "$*" | tee -a "$LOG"; exit 1; }

wait_for()
{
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

mapped_children()
{
	DISPLAY=$DPY xwininfo -root -children 2>/dev/null \
		| awk '$1 ~ /^0x/ { print $1 }' \
		| while read -r mc_id; do
			DISPLAY=$DPY xwininfo -id "$mc_id" 2>/dev/null \
				| grep -q 'Map State: IsViewable' \
				&& printf '%s\n' "$mc_id"
		done | sort
}
osd_mapped() {
	[ -n "$OSD_XID" ] && DISPLAY=$DPY xwininfo -id "$OSD_XID" 2>/dev/null \
		| grep -q 'Map State: IsViewable'
}
osd_unmapped() { ! osd_mapped; }

msg() {
	LD_LIBRARY_PATH="$WMLIBS${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
		"$WMAKERMSG" -s "$SOCKET" "$@"
}
ipc_ready() { msg -q get_version >/dev/null 2>&1; }

for tool in Xvfb xdpyinfo xwininfo xprop dbus-run-session python3 pgrep; do
	command -v "$tool" >/dev/null 2>&1 || skip_all "$tool not installed"
done
python3 -c 'from gi.repository import Gio, GLib' >/dev/null 2>&1 \
	|| skip_all "python3 Gio not available"
[ -x "$WMAKER" ] || skip_all "src/.libs/wmaker not built"
[ -x "$WMCTRLD" ] || skip_all "util/.libs/wmctrld not built"
case "$DPY" in :0|:0.*) skip_all "refusing to use the desktop display" ;; esac

mkdir -p "$WMHOME/Defaults" "$WMHOME/Library/WindowMaker" \
	"$RUNTIME/sysfs/intel_backlight" "$RUNTIME/empty-sysfs"
export WMAKER_USER_ROOT="$WMHOME" XDG_RUNTIME_DIR="$RUNTIME" DISPLAY=$DPY
unset WMAKER_USER_XDG WMAKER_IPC_SOCKET
printf '255\n' > "$RUNTIME/sysfs/intel_backlight/max_brightness"
printf '128\n' > "$RUNTIME/sysfs/intel_backlight/brightness"
printf '0.42 0\n' > "$RUNTIME/wpctl-state"
cat >"$RUNTIME/fake-wpctl" <<EOF
#!/bin/sh
state="$RUNTIME/wpctl-state"
frac=\$(cut -d' ' -f1 "\$state")
muted=\$(cut -d' ' -f2 "\$state")
case "\$1" in
get-volume)
	printf "Volume: %s" "\$frac"
	[ "\$muted" = 1 ] && printf " [MUTED]"
	printf "\n"
	;;
set-volume)
	printf "%s %s\n" "\$3" "\$muted" > "\$state"
	;;
set-mute)
	case "\$3" in
	1) muted=1 ;;
	0) muted=0 ;;
	toggle) if [ "\$muted" = 1 ]; then muted=0; else muted=1; fi ;;
	esac
	printf "%s %s\n" "\$frac" "\$muted" > "\$state"
	;;
esac
EOF
chmod +x "$RUNTIME/fake-wpctl"
cat >"$RUNTIME/fake-ddcutil" <<EOF
#!/bin/sh
printf '%s\n' "\$*" >>"$RUNTIME/ddc-argv.log"
if [ "\$3" = getvcp ]; then
  printf 'VCP %s [50 100]\n' "\$4"
fi
EOF
chmod +x "$RUNTIME/fake-ddcutil"
: > "$RUNTIME/ddc-argv.log"
mkdir -p "$RUNTIME/drm/card0-DP-1" "$RUNTIME/drm/card0-DP-2"
printf 'connected\n' > "$RUNTIME/drm/card0-DP-1/status"
printf 'connected\n' > "$RUNTIME/drm/card0-DP-2/status"
cat >"$WMHOME/Defaults/WindowMaker" <<'EOF'
{
  SystemControlOSDTimeout = 30000;
}
EOF
cat >"$WMHOME/Defaults/WMRootMenu" <<'EOF'
("wmctrld-drive", ("Exit", EXIT))
EOF

if DISPLAY=$DPY xdpyinfo >/dev/null 2>&1; then
	echo "display $DPY is already in use" >&2
	exit 77
fi
note "start Xvfb $DPY"
Xvfb "$DPY" -screen 0 1024x768x24 -noreset -ac >>"$LOG" 2>&1 &
XVFB_PID=$!
echo "$XVFB_PID" >> "$PIDFILE"
wait_for 40 sh -c "kill -0 $XVFB_PID 2>/dev/null && DISPLAY=$DPY xdpyinfo >/dev/null 2>&1" \
	|| fatal "Xvfb failed to start"

note "start wmaker"
LD_LIBRARY_PATH="$WMLIBS${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
	DISPLAY=$DPY "$WMAKER" --for-real >>"$LOG" 2>&1 &
WMAKER_PID=$!
echo "$WMAKER_PID" >> "$PIDFILE"
SOCKET=$(LD_LIBRARY_PATH="$WMLIBS${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
	DISPLAY=$DPY "$WMAKERMSG" --get-socketpath)
wait_for 120 ipc_ready || fatal "wmaker IPC did not come up"
sleep 0.5
BASE_MAPPED=$(mapped_children)

note "brightness via fake sysfs"
WMCTRLD_SYSFS_ROOT="$RUNTIME/sysfs" "$WMCTRLD" brightness up >>"$LOG" 2>&1
check "brightness up exits 0" [ $? -eq 0 ]
check "brightness file stepped to 55 percent" \
	[ "$(cat "$RUNTIME/sysfs/intel_backlight/brightness")" = "140" ]
NEW_MAPPED=$(mapped_children | grep -vxF -e "$(printf '%s\n' "$BASE_MAPPED")" || true)
OSD_XID=$(printf '%s\n' "$NEW_MAPPED" | head -n 1)
check "control OSD mapped after brightness up" osd_mapped

note "volume via fake wpctl"
WMCTRLD_WPCTL="$RUNTIME/fake-wpctl" "$WMCTRLD" volume up >>"$LOG" 2>&1
check "volume up exits 0" [ $? -eq 0 ]
check "wpctl state stepped to 0.47" \
	[ "$(cut -d' ' -f1 "$RUNTIME/wpctl-state")" = "0.47" ]
check "control OSD still mapped after volume up" osd_mapped
WMCTRLD_WPCTL="$RUNTIME/fake-wpctl" "$WMCTRLD" volume toggle >>"$LOG" 2>&1
check "volume toggle exits 0" [ $? -eq 0 ]
check "wpctl state muted after toggle" \
	[ "$(cut -d' ' -f2 "$RUNTIME/wpctl-state")" = "1" ]
WMCTRLD_WPCTL="$RUNTIME/fake-wpctl" "$WMCTRLD" volume set 80 >>"$LOG" 2>&1
check "volume set exits 0" [ $? -eq 0 ]
check "wpctl state set to 0.80" \
	[ "$(cut -d' ' -f1 "$RUNTIME/wpctl-state")" = "0.80" ]

note "unavailable backends report a frame and exit non-zero"
WMCTRLD_WPCTL="$RUNTIME/no-such-wpctl" "$WMCTRLD" volume up >>"$LOG" 2>&1
check "missing wpctl exits non-zero" [ $? -ne 0 ]
check "control OSD mapped for the unavailable frame" osd_mapped
WMCTRLD_SYSFS_ROOT="$RUNTIME/empty-sysfs" WMCTRLD_DDCUTIL="$RUNTIME/no-such-ddcutil" \
	"$WMCTRLD" brightness up >>"$LOG" 2>&1
check "missing backlight exits non-zero" [ $? -ne 0 ]
check "control OSD mapped for the brightness unavailable frame" osd_mapped
WMCTRLD_SYSFS_ROOT="$RUNTIME/sysfs" "$WMCTRLD" brightness set 10 >>"$LOG" 2>&1
check "brightness set exits 0" [ $? -eq 0 ]
check "brightness file set to 10 percent" \
  [ "$(cat "$RUNTIME/sysfs/intel_backlight/brightness")" = "26" ]

note "brightness via fake ddcutil program targets the named display"
WMCTRLD_SYSFS_ROOT="$RUNTIME/empty-sysfs" WMCTRLD_DRM_ROOT="$RUNTIME/drm" \
  WMCTRLD_DDCUTIL="$RUNTIME/fake-ddcutil" WMCTRLD_DDC_DISPLAY=DP-2 \
  "$WMCTRLD" brightness up >>"$LOG" 2>&1
check "named ddcutil brightness exits 0" [ $? -eq 0 ]
check "named ddcutil targeted display 2" \
  grep -Fq -- "--display 2 setvcp 10 55" "$RUNTIME/ddc-argv.log"
check "control OSD mapped after named ddcutil brightness" osd_mapped
WMCTRLD_SYSFS_ROOT="$RUNTIME/empty-sysfs" WMCTRLD_DRM_ROOT="$RUNTIME/drm" \
  WMCTRLD_DDCUTIL="$RUNTIME/fake-ddcutil" \
  "$WMCTRLD" brightness down >>"$LOG" 2>&1
check "default ddcutil brightness exits 0" [ $? -eq 0 ]
check "default ddcutil targeted display 1" \
  grep -Fq -- "--display 1 setvcp 10 45" "$RUNTIME/ddc-argv.log"

note "media via fake MPRIS player"
cat >"$RUNTIME/fake-mpris.py" <<'PYEOF'
import sys
from gi.repository import Gio, GLib

state = {"status": "Playing", "title": "Fake Song"}
XML = """
<node>
  <interface name="org.mpris.MediaPlayer2.Player">
    <method name="PlayPause"/>
    <method name="Play"/>
    <method name="Pause"/>
    <method name="Stop"/>
    <method name="Next"/>
    <method name="Previous"/>
    <property name="PlaybackStatus" type="s" access="read"/>
    <property name="Metadata" type="a{sv}" access="read"/>
  </interface>
  <interface name="org.mpris.MediaPlayer2">
    <property name="Identity" type="s" access="read"/>
  </interface>
</node>
"""
conn_holder = {}

def metadata():
    return {
        "xesam:title": GLib.Variant("s", state["title"]),
        "xesam:artist": GLib.Variant("as", ["Fake Artist"]),
        "xesam:album": GLib.Variant("s", "Fake Album"),
        "mpris:artUrl": GLib.Variant("s", "file:///nonexistent-art.png"),
    }

def get_prop(_conn, _sender, _path, _iface, prop):
    if prop == "PlaybackStatus":
        return GLib.Variant("s", state["status"])
    if prop == "Metadata":
        return GLib.Variant("a{sv}", metadata())
    if prop == "Identity":
        return GLib.Variant("s", "FakePlayer")
    raise GLib.Error("unknown property " + prop)

def emit_changed(changed):
    params = GLib.Variant("(sa{sv}as)",
                          ("org.mpris.MediaPlayer2.Player", changed, []))
    conn_holder["conn"].emit_signal(
        None, "/org/mpris/MediaPlayer2",
        "org.freedesktop.DBus.Properties", "PropertiesChanged", params)

def on_method(_conn, _sender, _path, _iface, method, _params, invocation):
    if method == "Next":
        state["title"] = "Next Song"
        emit_changed({"Metadata": GLib.Variant("a{sv}", metadata())})
    elif method == "PlayPause":
        state["status"] = "Paused" if state["status"] == "Playing" else "Playing"
        emit_changed({"PlaybackStatus": GLib.Variant("s", state["status"])})
    elif method == "Pause":
        state["status"] = "Paused"
        emit_changed({"PlaybackStatus": GLib.Variant("s", state["status"])})
    elif method == "Play":
        state["status"] = "Playing"
        emit_changed({"PlaybackStatus": GLib.Variant("s", state["status"])})
    elif method == "Stop":
        state["status"] = "Stopped"
        emit_changed({"PlaybackStatus": GLib.Variant("s", state["status"])})
    invocation.return_value(None)

def watch_change():
    state["title"] = "Watched Song"
    emit_changed({"Metadata": GLib.Variant("a{sv}", metadata())})
    return False

def on_acquired(conn, _name):
    conn_holder["conn"] = conn
    node = Gio.DBusNodeInfo.new_for_xml(XML)
    conn.register_object("/org/mpris/MediaPlayer2", node.interfaces[0],
                         on_method, get_prop, None)
    conn.register_object("/org/mpris/MediaPlayer2", node.interfaces[1],
                         None, get_prop, None)
    with open(sys.argv[1], "w") as fh:
        fh.write("ready\n")
    GLib.timeout_add(700, watch_change)

def on_lost(_conn, _name):
    print("lost name", file=sys.stderr)

def main():
    conn = Gio.bus_get_sync(Gio.BusType.SESSION, None)
    Gio.bus_own_name_on_connection(conn, "org.mpris.MediaPlayer2.fakeplayer",
                                   Gio.BusNameOwnerFlags.NONE, on_acquired, on_lost)
    GLib.MainLoop().run()

main()
PYEOF
cat >"$RUNTIME/media-inner.sh" <<'EOF'
#!/bin/sh
set -u
MPASS=0
MFAIL=0
mok() { MPASS=$((MPASS + 1)); echo "PASS: $*"; }
mbad() { MFAIL=$((MFAIL + 1)); echo "FAIL: $*"; }
osd_is_mapped() {
	DISPLAY=$DPY xwininfo -id "$OSD_XID" 2>/dev/null | grep -q 'Map State: IsViewable'
}
osd_is_unmapped() { ! osd_is_mapped; }
kill_test_pid() {
	kt_pid=$1
	grep -Fxq "$kt_pid" "$PIDFILE" || return 1
	pgrep -a -u "$(id -u)" | grep -q "^$kt_pid " || return 1
	tr '\0' '\n' < "/proc/$kt_pid/environ" 2>/dev/null | grep -Fxq "DISPLAY=$DPY" || return 1
	kill "$kt_pid" 2>/dev/null
}

python3 "$RUNTIME/fake-mpris.py" "$RUNTIME/player-ready" 2>>"$LOG" &
PLAYER_PID=$!
echo "$PLAYER_PID" >> "$PIDFILE"
i=0
while [ ! -f "$RUNTIME/player-ready" ] && [ "$i" -lt 50 ]; do
	sleep 0.1
	i=$((i + 1))
done

LD_LIBRARY_PATH="$WMLIBS" "$WMAKERMSG" -s "$SOCKET" -q osd-hide all >/dev/null 2>&1
sleep 0.3
if osd_is_unmapped; then mok "media section starts hidden"; else mbad "media section starts hidden"; fi

"$WMCTRLD" media status >>"$LOG" 2>&1
if [ $? -eq 0 ]; then mok "media status exits 0"; else mbad "media status exits 0"; fi
sleep 0.3
if osd_is_mapped; then mok "media status maps the frame"; else mbad "media status maps the frame"; fi

"$WMCTRLD" media next >>"$LOG" 2>&1
if [ $? -eq 0 ]; then mok "media next exits 0"; else mbad "media next exits 0"; fi
sleep 0.3
if osd_is_mapped; then mok "media next keeps the frame mapped"; else mbad "media next keeps the frame mapped"; fi

WMCTRLD_SYSFS_ROOT="$RUNTIME/sysfs" WMCTRLD_DDCUTIL="$RUNTIME/no-such-ddcutil" \
	"$WMCTRLD" >>"$LOG" 2>&1 &
WATCH_PID=$!
echo "$WATCH_PID" >> "$PIDFILE"
sleep 1.5
if osd_is_mapped; then mok "service keeps the media frame mapped"; else mbad "service keeps the media frame mapped"; fi

kill_test_pid "$PLAYER_PID"
i=0
while [ "$i" -lt 30 ] && ! osd_is_unmapped; do
	sleep 0.1
	i=$((i + 1))
done
if osd_is_unmapped; then mok "service hides when the player vanishes"; else mbad "service hides when the player vanishes"; fi
WMCTRLD_SYSFS_ROOT="$RUNTIME/sysfs" WMCTRLD_DDCUTIL="$RUNTIME/no-such-ddcutil" \
	"$WMCTRLD" brightness up >>"$LOG" 2>&1
if [ $? -eq 0 ] && [ "$(cat "$RUNTIME/sysfs/intel_backlight/brightness")" = 38 ]; then
	mok "service handles display requests while watching media"
else
	mbad "service handles display requests while watching media"
fi
kill_test_pid "$WATCH_PID"
sleep 0.3
echo "media section: PASS=$MPASS FAIL=$MFAIL"
[ "$MFAIL" -eq 0 ]
EOF
chmod +x "$RUNTIME/media-inner.sh"
export DPY RUNTIME PIDFILE LOG WMCTRLD WMAKERMSG WMLIBS SOCKET OSD_XID
dbus-run-session -- sh "$RUNTIME/media-inner.sh" >"$RUNTIME/media.out" 2>&1
media_rc=$?
cat "$RUNTIME/media.out" >>"$LOG"
cat "$RUNTIME/media.out"
if [ "$media_rc" -eq 0 ]; then
	ok "media section passed"
else
	bad "media section passed"
fi

printf 'PASS: %d, FAIL: %d\n' "$PASSED" "$FAILED" >> "$LOG"
kill_test_pid "$WMAKER_PID"
wait_for 50 pid_gone "$WMAKER_PID"
[ "$FAILED" -eq 0 ] && [ "$PASSED" -gt 0 ]
