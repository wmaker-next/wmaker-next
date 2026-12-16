#!/bin/sh
# Run the just-built wmaker under Valgrind on a private headless X
# server, drive it through the menu / window-list / inspector / EWMH
# paths, then fail if Valgrind reports an unsuppressed memory error or
# leak. Process-lifetime allocations that cannot be released (fonts,
# the screen render context, fontconfig TLS) are listed in
# test/memcheck-suppressions.txt. The built util daemons (wmcompd,
# wmclipd, wmtouchd, wmsoundd, wmctrld) are then run under Valgrind on
# the same display, exercised briefly and sent SIGTERM so their own
# teardown path produces the report. Daemon-only library lifetime
# caches are listed in test/memcheck-daemon-suppressions.txt.
#
# Every process this starts is recorded in $PIDFILE and only those are
# killed. The fixed private display is refused if already in use, so a
# live :0 session is never touched.
#
# Written for POSIX sh + BSD userland: no bash arrays, no process
# substitution, no GNU-only flags. Exits 77 (SKIP) when valgrind or an
# X-drive tool is missing.
set -u

ROOT=$(cd "$(dirname "$0")/.." && pwd)
. "$ROOT/test/drive-common.sh"
DPY=${MEMCHECK_DRIVE_DISPLAY:-:$(drive_default_display)}
DLOGDIR=${MEMCHECK_DAEMON_LOGDIR:-}
if [ -z "$DLOGDIR" ]; then
    DLOGDIR=$(mktemp -d /tmp/wmaker-memcheck-daemons.XXXXXX) || exit 1
fi
LOG=${MEMCHECK_DRIVE_LOG:-"$DLOGDIR/wmaker.valgrind.log"}
PIDFILE=$(mktemp /tmp/memcheck-drive-pids.XXXXXX) || exit 1
SUPPRESSIONS="$ROOT/test/memcheck-suppressions.txt"
DSUPPRESSIONS="$ROOT/test/memcheck-daemon-suppressions.txt"
WMLIBS="$ROOT/WINGs/.libs:$ROOT/wrlib/.libs"
WMAKERMSG="$ROOT/util/.libs/wmakermsg"
WMCOMPD="$ROOT/util/.libs/wmcompd"
WMCLIPD="$ROOT/util/.libs/wmclipd"
WTOUCHD="$ROOT/util/.libs/wmtouchd"
WMSOUNDD="$ROOT/util/.libs/wmsoundd"
WMCTRLD="$ROOT/util/.libs/wmctrld"
FAIL=0

skip() { printf '%s\n' "$*" >&2; exit 77; }
die()  { printf 'memcheck: %s\n' "$*" >&2; exit 1; }

command -v valgrind >/dev/null 2>&1 || skip "valgrind not installed"
command -v Xvfb     >/dev/null 2>&1 || skip "Xvfb not installed"
for t in xdotool wmctrl xterm xclock xmessage xdpyinfo; do
    command -v "$t" >/dev/null 2>&1 || skip "$t not installed"
done
[ -x "$ROOT/src/.libs/wmaker" ] || die "src/.libs/wmaker not built (run make first)"
[ -x "$WMAKERMSG" ]             || die "util/.libs/wmakermsg not built"
[ -f "$SUPPRESSIONS" ]          || die "missing $SUPPRESSIONS"
[ -f "$DSUPPRESSIONS" ]         || die "missing $DSUPPRESSIONS"

: > "$PIDFILE"
: > "$LOG"
mkdir -p "$DLOGDIR" || die "cannot create $DLOGDIR"

# isolate config, caches and the IPC socket from the user's live session
WMHOME=$(mktemp -d /tmp/memcheck-drive-wmhome.XXXXXX)
RUNTIME=$(mktemp -d /tmp/memcheck-drive-rt.XXXXXX)
mkdir -p "$WMHOME/Defaults" "$WMHOME/Library/WindowMaker"
printf '{\n  DisableSound = NO;\n}\n' > "$WMHOME/Defaults/WindowMaker"
unset WMAKER_USER_ROOT WMAKER_USER_XDG WMAKER_USER_DATA WMAKER_USER_CACHE \
      WMAKER_IPC_SOCKET WMAKER_BIN_NAME XDG_CONFIG_HOME XDG_DATA_HOME \
      XDG_CACHE_HOME

record_pid() {
    printf '%s\t%s\n' "$1" "$2" >> "$PIDFILE"
}

pid_owned() {
    [ -r "/proc/$1/cmdline" ] || return 1
    po_cmd=$(tr '\0' ' ' < "/proc/$1/cmdline") || return 1
    case "$po_cmd" in
        *"$2"*) return 0 ;;
        *) return 1 ;;
    esac
}

cleanup() {
    while IFS='	' read -r p pat; do
        if [ -n "$p" ] && pid_owned "$p" "$pat"; then
            kill "$p" 2>/dev/null
        fi
    done < "$PIDFILE"
    rm -f "$PIDFILE"
    rm -rf "$WMHOME" "$RUNTIME"
}
trap cleanup EXIT INT TERM

x() { DISPLAY=$DPY "$@"; }
msg() {
    LD_LIBRARY_PATH="$WMLIBS${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
        "$WMAKERMSG" -s "$SOCKET" "$@"
}

if DISPLAY=$DPY xdpyinfo >/dev/null 2>&1; then
    echo "display $DPY already in use, set MEMCHECK_DRIVE_DISPLAY" >&2; exit 77
fi

Xvfb "$DPY" -screen 0 1280x800x24 -ac -noreset >/dev/null 2>&1 &
XVFB_PID=$!; record_pid "$XVFB_PID" "Xvfb $DPY"
n=0
while [ "$n" -lt 50 ]; do
    x xdpyinfo >/dev/null 2>&1 && break
    sleep 0.1; n=$((n + 1))
done
x xdpyinfo >/dev/null 2>&1 || die "Xvfb failed to start"

LD_LIBRARY_PATH="$WMLIBS${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
DISPLAY=$DPY XDG_RUNTIME_DIR="$RUNTIME" WMAKER_USER_ROOT="$WMHOME" \
valgrind --tool=memcheck \
    --leak-check=full \
    --show-leak-kinds=definite,indirect,possible \
    --errors-for-leak-kinds=definite,indirect,possible \
    --track-origins=yes --num-callers=30 \
    --error-exitcode=99 \
    --suppressions="$SUPPRESSIONS" \
    --log-file="$LOG" \
    "$ROOT/src/.libs/wmaker" --for-real >/dev/null 2>&1 &
WMPID=$!; record_pid "$WMPID" ".libs/wmaker"

SOCKET=$(LD_LIBRARY_PATH="$WMLIBS${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
    DISPLAY=$DPY XDG_RUNTIME_DIR="$RUNTIME" \
    "$WMAKERMSG" --get-socketpath 2>/dev/null)
case "$SOCKET" in
"$RUNTIME"/wmaker/ipc.*) ;;
*) die "resolved IPC socket '$SOCKET' is not under $RUNTIME" ;;
esac

ready() { msg -q get_version >/dev/null 2>&1; }
n=0
while [ "$n" -lt 600 ]; do ready && break; sleep 0.2; n=$((n + 1)); done
ready || die "wmaker under Valgrind did not answer get_version, see $LOG"

spawn() {
    DISPLAY=$DPY "$@" >/dev/null 2>&1 &
    record_pid "$!" "$(basename "$1")"
}

# Start one daemon under Valgrind. $1 is the daemon name used for its
# log files in $DLOGDIR, the rest is the command. Sets $DPID.
start_daemon() {
    dd_name=$1; shift
    : > "$DLOGDIR/$dd_name.log"
    : > "$DLOGDIR/$dd_name.vglog"
    LD_LIBRARY_PATH="$WMLIBS${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
    DISPLAY=$DPY XDG_RUNTIME_DIR="$RUNTIME" WMAKER_USER_ROOT="$WMHOME" \
    valgrind --tool=memcheck \
        --leak-check=full \
        --show-leak-kinds=definite,indirect,possible \
        --errors-for-leak-kinds=definite,indirect,possible \
        --track-origins=yes --num-callers=30 \
        --error-exitcode=99 \
        --suppressions="$SUPPRESSIONS" \
        --suppressions="$DSUPPRESSIONS" \
        --log-file="$DLOGDIR/$dd_name.vglog" \
        "$@" >>"$DLOGDIR/$dd_name.log" 2>&1 &
    DPID=$!
    record_pid "$DPID" "$(basename "$1")"
}

# SIGTERM one started daemon and collect its Valgrind verdict. $1 is
# the name, $2 the pid from start_daemon. A daemon that ignores
# SIGTERM is killed by pid and fails the run, since no report follows.
stop_daemon() {
    dd_name=$1; dd_pid=$2
    kill -TERM "$dd_pid" 2>/dev/null
    n=0
    while [ "$n" -lt 150 ]; do
        kill -0 "$dd_pid" 2>/dev/null || break
        sleep 0.2; n=$((n + 1))
    done
    if kill -0 "$dd_pid" 2>/dev/null; then
        echo "  daemon $dd_name: did not exit on SIGTERM"
        kill -9 "$dd_pid" 2>/dev/null
        FAIL=1
    fi
    wait "$dd_pid" 2>/dev/null
    dd_rc=$?
    echo "--- valgrind report: $dd_name ($DLOGDIR/$dd_name.vglog) ---"
    grep -E 'ERROR SUMMARY|definitely lost:|indirectly lost:|possibly lost:' \
        "$DLOGDIR/$dd_name.vglog" 2>/dev/null
    case "$dd_rc" in
    0)  echo "  daemon $dd_name: clean" ;;
    *)  echo "  daemon $dd_name: valgrind rc=$dd_rc"; FAIL=1 ;;
    esac
}

# Poll a log file for a fixed string. $1 file, $2 pattern, $3 tries of
# 0.2s. Returns grep status of the last try.
wait_log() {
    wl_n=$3
    while [ "$wl_n" -gt 0 ]; do
        grep -qF "$2" "$1" 2>/dev/null && return 0
        sleep 0.2; wl_n=$((wl_n - 1))
    done
    grep -qF "$2" "$1" 2>/dev/null
}

# --- clients ----------------------------------------------------------------
spawn xterm -geometry 80x24+80+60   -T memcheck-a -e 'sleep 600'
spawn xterm -geometry 80x24+520+320 -T memcheck-b -e 'sleep 600'
spawn xclock -geometry 150x150+900+70
sleep 3

# --- focus / EWMH state churn ----------------------------------------------
x wmctrl -a memcheck-a 2>/dev/null; sleep 1
x wmctrl -r memcheck-a -b add,maximized_vert,maximized_horz 2>/dev/null; sleep 1
x wmctrl -r memcheck-a -b remove,maximized_vert,maximized_horz 2>/dev/null; sleep 1
x wmctrl -r memcheck-a -b add,shaded 2>/dev/null; sleep 1
x wmctrl -r memcheck-a -b remove,shaded 2>/dev/null; sleep 1

# --- root menu (F12), window list / switch panel (F11) ----------------------
x xdotool key F12 2>/dev/null; sleep 2
x xdotool key Down Down Down 2>/dev/null; sleep 1
x xdotool key Right 2>/dev/null; sleep 1
x xdotool key Escape 2>/dev/null; sleep 1
x xdotool key Escape 2>/dev/null; sleep 1
x xdotool key F11 2>/dev/null; sleep 2
x xdotool key Escape 2>/dev/null; sleep 1

# --- held Alt+Tab switch panel ---------------------------------------------
x xdotool keydown alt 2>/dev/null; sleep 0.5
x xdotool key Tab 2>/dev/null; sleep 1
x xdotool key Tab 2>/dev/null; sleep 1
x xdotool keyup alt 2>/dev/null; sleep 1

# --- window menu, cascade, and the Attributes inspector --------------------
x wmctrl -a memcheck-a 2>/dev/null; sleep 1
x xdotool key ctrl+Escape 2>/dev/null; sleep 2
n=0; while [ "$n" -lt 9 ]; do
    x xdotool key Down 2>/dev/null; sleep 0.3; n=$((n + 1))
done
x xdotool key Return 2>/dev/null; sleep 3
if msg get_windows 2>/dev/null | grep -q 'Inspecting'; then
    echo "  inspector opened"
else
    echo "  -> inspector did not open (coverage only)"
fi
# second window menu: open the Region snap cascade
x xdotool key ctrl+Escape 2>/dev/null; sleep 2
x xdotool key Down 2>/dev/null; sleep 1
x xdotool key Right 2>/dev/null; sleep 1
x xdotool key Down 2>/dev/null; sleep 1
x xdotool key Escape 2>/dev/null; sleep 1
x xdotool key Escape 2>/dev/null; sleep 1

# --- window ops via default bindings ---------------------------------------
x wmctrl -a memcheck-a 2>/dev/null; sleep 1
x xdotool key alt+h 2>/dev/null; sleep 1; msg -q action ShowAll >/dev/null 2>&1; sleep 1
x xdotool key alt+m 2>/dev/null; sleep 1
x xdotool key alt+Up 2>/dev/null; sleep 1
x xdotool key alt+Down 2>/dev/null; sleep 1
x xdotool key alt+2 2>/dev/null; sleep 1
x xdotool key alt+1 2>/dev/null; sleep 1

# --- show-desktop sweep with a client dying mid-animation -------------------
# wIconifyWindow() drains pending events after each animation, so a client
# that exits during the sweep is freed by wUnmanageWindow(); the snapshot
# must be re-resolved, not dereferenced (Valgrind flags the stale read).
x wmctrl -a memcheck-b 2>/dev/null; sleep 1
x wmctrl -a memcheck-a 2>/dev/null; sleep 1
x wmctrl -k on 2>/dev/null; sleep 0.05
x wmctrl -c memcheck-b 2>/dev/null
sleep 3
x wmctrl -k off 2>/dev/null; sleep 1

# --- dialog client + teardown ----------------------------------------------
spawn xmessage -geometry 400x150+300+200 "memcheck-dialog"
sleep 3
x wmctrl -c xmessage 2>/dev/null; sleep 1
x wmctrl -c memcheck-b 2>/dev/null; sleep 1

# --- daemons under Valgrind -------------------------------------------------
# Each built util daemon is started under Valgrind on this display,
# driven through a small exercise, then SIGTERMed so its own teardown
# path runs and Valgrind prints the report. Absent daemons are skipped
# because they are configure-time options. Logs stay in $DLOGDIR,
# outside the $RUNTIME tree that cleanup removes.
echo "--- daemons under Valgrind ($DLOGDIR) ---"

if [ -x "$WMCOMPD" ]; then
    start_daemon wmcompd "$WMCOMPD" --debug
    if wait_log "$DLOGDIR/wmcompd.log" "subscribed to compositor events" 100; then
        x wmctrl -r memcheck-a -e 0,120,120,600,400 2>/dev/null; sleep 2
        x wmctrl -r memcheck-a -e 0,80,60,700,440 2>/dev/null; sleep 2
    else
        echo "  daemon wmcompd: startup not reached (coverage only)"
    fi
    stop_daemon wmcompd "$DPID"
else
    echo "  daemon wmcompd: not built, skipped"
fi

if [ -x "$WMCLIPD" ]; then
    start_daemon wmclipd "$WMCLIPD" --clipboard --debug
    if wait_log "$DLOGDIR/wmclipd.log" "monitoring CLIPBOARD and PRIMARY" 150 \
       && command -v xclip >/dev/null 2>&1; then
        printf 'memcheck-primary' | DISPLAY=$DPY xclip -selection primary 2>/dev/null
        if wait_log "$DLOGDIR/wmclipd.log" "captured PRIMARY" 50; then
            printf 'memcheck-clipboard' | DISPLAY=$DPY xclip -selection clipboard 2>/dev/null
            wait_log "$DLOGDIR/wmclipd.log" "captured CLIPBOARD" 50 \
                || echo "  daemon wmclipd: CLIPBOARD capture not reached (coverage only)"
        else
            echo "  daemon wmclipd: PRIMARY capture not reached (coverage only)"
        fi
    else
        echo "  daemon wmclipd: startup or xclip unavailable (coverage only)"
    fi
    stop_daemon wmclipd "$DPID"
else
    echo "  daemon wmclipd: not built, skipped"
fi

if [ -x "$WTOUCHD" ]; then
    printf 'begin 3\nupdate 3 80 0\nend 3\n' > "$RUNTIME/gestures.txt"
    printf '{ ThreeFingerRight = "NextWorkspace"; }\n' > "$RUNTIME/WMTouch"
    start_daemon wmtouchd "$WTOUCHD" -v --config "$RUNTIME/WMTouch" \
        --source-events "$RUNTIME/gestures.txt" --socket "$SOCKET"
    wait_log "$DLOGDIR/wmtouchd.log" "3-finger Right" 150 \
        || echo "  daemon wmtouchd: gesture not reached (coverage only)"
    sleep 1
    stop_daemon wmtouchd "$DPID"
else
    echo "  daemon wmtouchd: not built, skipped"
fi

if [ -x "$WMSOUNDD" ] && command -v pipewire >/dev/null 2>&1; then
    # A private PipeWire instance in $RUNTIME keeps the test off the
    # live session bus. The Shade event maps to a generated tone when
    # python3 is around, so the decode and stream paths run too.
    sd_tone="$WMHOME/tone.wav"
    SD_SHADE=None
    if command -v python3 >/dev/null 2>&1 \
       && python3 -c 'import wave,struct,math,sys; w=wave.open(sys.argv[1],"wb"); w.setnchannels(1); w.setsampwidth(2); w.setframerate(22050); w.writeframes(b"".join(struct.pack("<h", int(8000 * math.sin(2 * math.pi * 440 * i / 22050))) for i in range(4410))); w.close()' "$sd_tone" 2>/dev/null; then
        SD_SHADE="\"$sd_tone\""
    fi
    cat > "$WMHOME/Defaults/WMSound" <<EOF
{
  Volume = 0.8;
  Shade = $SD_SHADE;
}
EOF
    : > "$DLOGDIR/pipewire.log"
    XDG_RUNTIME_DIR="$RUNTIME" pipewire >>"$DLOGDIR/pipewire.log" 2>&1 &
    PWPID=$!; record_pid "$PWPID" "pipewire"
    n=0
    while [ "$n" -lt 50 ] && [ ! -e "$RUNTIME/pipewire-0" ]; do
        sleep 0.2; n=$((n + 1))
    done
    start_daemon wmsoundd "$WMSOUNDD" -d "$DPY" --debug
    wait_log "$DLOGDIR/wmsoundd.log" "loaded" 100 \
        || echo "  daemon wmsoundd: startup not reached (coverage only)"
    msg -q play-sound shade >/dev/null 2>&1; sleep 3
    kill -HUP "$DPID" 2>/dev/null; sleep 1
    stop_daemon wmsoundd "$DPID"
    kill "$PWPID" 2>/dev/null
elif [ -x "$WMSOUNDD" ]; then
    echo "  daemon wmsoundd: pipewire not installed, skipped"
else
    echo "  daemon wmsoundd: not built, skipped"
fi

if [ -x "$WMCTRLD" ]; then
    # Empty sysfs and DRM roots keep the test off real backlight and
    # DDC hardware. The bogus session bus and IPC socket make the
    # media and OSD paths fail softly while the daemon stays up.
    export WMCTRLD_SYSFS_ROOT="$WMHOME/no-backlight"
    export WMCTRLD_DRM_ROOT="$WMHOME/no-drm"
    export DBUS_SESSION_BUS_ADDRESS="unix:path=$RUNTIME/no-session-bus"
    export WMAKER_IPC_SOCKET="$RUNTIME/no-wmaker-ipc"
    unset WMCTRLD_BACKLIGHT_DEVICE WMCTRLD_DDCUTIL WMCTRLD_DDC_DISPLAY
    start_daemon wmctrld "$WMCTRLD"
    wait_log "$DLOGDIR/wmctrld.log" "media updates unavailable" 100 \
        || echo "  daemon wmctrld: startup not reached (coverage only)"
    LD_LIBRARY_PATH="$WMLIBS${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
    DISPLAY=$DPY XDG_RUNTIME_DIR="$RUNTIME" \
        "$WMCTRLD" brightness up >/dev/null 2>&1
    sleep 1
    stop_daemon wmctrld "$DPID"
    unset WMCTRLD_SYSFS_ROOT WMCTRLD_DRM_ROOT
    unset DBUS_SESSION_BUS_ADDRESS WMAKER_IPC_SOCKET
else
    echo "  daemon wmctrld: not built, skipped"
fi

# --- clean exit so Valgrind writes its report ------------------------------
msg -q exit >/dev/null 2>&1
n=0
while [ "$n" -lt 300 ]; do
    kill -0 "$WMPID" 2>/dev/null || break
    sleep 0.2; n=$((n + 1))
done
wait "$WMPID" 2>/dev/null
rc=$?
kill "$WMPID" 2>/dev/null

# valgrind --error-exitcode=99, so 99 means at least one unsuppressed
# error or leak; anything but 0 and 99 means the run itself went wrong
echo "--- valgrind report ($LOG) ---"
grep -E 'ERROR SUMMARY|definitely lost:|indirectly lost:|possibly lost:' "$LOG" 2>/dev/null
case "$rc" in
0)  echo "memcheck: clean" ;;
99) echo "memcheck: unsuppressed errors/leaks found" ;;
*)  echo "memcheck: valgrind exited $rc" ;;
esac
if [ "$FAIL" -ne 0 ]; then
    echo "memcheck: daemon errors found, see $DLOGDIR"
fi
[ "$rc" -eq 0 ] && [ "$FAIL" -eq 0 ]
