#!/bin/sh
# Drive ScreenCapture() through the ScreenCaptureKey, WindowCaptureKey and
# PartialCaptureKey bindings. The screenshots are written with the real
# wrlib save path, so this covers the RCreateImageFromDrawable ->
# RSaveTitledImage -> showMiniScreenshot sequence that the other drivers
# never reach. A later section splits the Xephyr display into two
# asymmetric RANDR monitors and asserts that the mini screenshot window
# stays fully inside a small capturing head. The final sections drive
# ScreenshotThumbnailPosition through wdwrite + reconfigure and assert
# topleft placement, disappearance after the hide timeout, and that
# none saves without showing a thumbnail. The last section asserts that
# an overlong filename template is refused without writing a file.
#
# Runs against an isolated WMAKER_USER_ROOT and XDG_RUNTIME_DIR, tracks
# every PID it spawns, the live desktop is untouched. Xephyr is used
# instead of Xvfb because Xvfb ignores RRSetMonitor, which the head
# split needs.
set -u

ROOT=$(cd "$(dirname "$0")/.." && pwd)
. "$ROOT/test/drive-common.sh"
DPY=${CAPTURE_DRIVE_DISPLAY:-:$(drive_default_display)}
RUNTIME=$(mktemp -d /tmp/wmaker-capture-test.XXXXXX)
WMHOME="$RUNTIME/home"
PIDFILE="$RUNTIME/pids"
LOG=/tmp/capture-drive.log
WMLIBS="$ROOT/WINGs/.libs:$ROOT/wrlib/.libs"
WMAKERMSG="$ROOT/util/.libs/wmakermsg"
WDWRITE="$ROOT/util/.libs/wdwrite"
SHOTDIR="$WMHOME/Library/WindowMaker/Screenshots"
SHOT_EXT=
SOCKET=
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

msg() {
    LD_LIBRARY_PATH="$WMLIBS${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
        "$WMAKERMSG" -s "$SOCKET" "$@"
}
ipc_ready() { msg -q get_version >/dev/null 2>&1; }

wdwrite() {
    LD_LIBRARY_PATH="$WMLIBS${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
        DISPLAY=$DPY "$WDWRITE" "$@"
}

xdo() { DISPLAY=$DPY xdotool "$@"; }

shot_count() {
    find "$SHOTDIR" -maxdepth 1 -name "*.$SHOT_EXT" 2>/dev/null | wc -l
}

shot_at() {
    ls -1 "$SHOTDIR"/*."$SHOT_EXT" 2>/dev/null | LC_ALL=C sort | sed -n "${1}p"
}

shot_at_least() {
    [ "$(shot_count)" -ge "$1" ]
}

is_shot() {
    [ -f "$1" ] || return 1
    if [ "$SHOT_EXT" = png ]; then
        [ "$(od -An -tx1 -N8 "$1" 2>/dev/null | tr -d ' \n')" = "89504e470d0a1a0a" ]
    else
        [ "$(od -An -tx1 -N3 "$1" 2>/dev/null | tr -d ' \n')" = "ffd8ff" ]
    fi
}

shot_size() {
    python3 - "$1" <<'PY'
import struct, sys
data = open(sys.argv[1], "rb").read()
if data[:8] == b"\x89PNG\r\n\x1a\n":
    w, h = struct.unpack(">II", data[16:24])
elif data[:2] == b"\xff\xd8":
    i = 2
    while i + 9 < len(data):
        if data[i] != 0xFF:
            i += 1
            continue
        marker = data[i + 1]
        if marker in (0xC0, 0xC1, 0xC2, 0xC3, 0xC5, 0xC6, 0xC7,
                      0xC9, 0xCA, 0xCB, 0xCD, 0xCE, 0xCF):
            h, w = struct.unpack(">HH", data[i + 5:i + 9])
            break
        if marker in (0xD8, 0xD9) or 0xD0 <= marker <= 0xD7:
            i += 2
            continue
        i += 2 + struct.unpack(">H", data[i + 2:i + 4])[0]
    else:
        sys.exit(1)
else:
    sys.exit(1)
print("%dx%d" % (w, h))
PY
}

for tool in Xvfb Xephyr xrandr xdpyinfo xdotool xprop xterm xwininfo python3; do
    command -v "$tool" >/dev/null 2>&1 || skip_all "$tool not installed"
done
[ -x "$WMAKERMSG" ] || skip_all "util/.libs/wmakermsg not built"
[ -x "$WDWRITE" ] || skip_all "util/.libs/wdwrite not built"
if grep -q '^#define USE_PNG 1' "$ROOT/config.h" 2>/dev/null; then
    SHOT_EXT=png
elif grep -q '^#define USE_JPEG 1' "$ROOT/config.h" 2>/dev/null; then
    SHOT_EXT=jpg
else
    skip_all "wmaker was built without a PNG or JPEG encoder"
fi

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
  ScreenshotFilenameTemplate = "shot";
  ScreenCaptureKey = "Control+Shift+s";
  WindowCaptureKey = "Control+Shift+w";
  PartialCaptureKey = "Control+Shift+p";
}
EOF

if DISPLAY=$DPY xdpyinfo >/dev/null 2>&1; then
    echo "display $DPY is already in use" >&2; exit 77
fi
# Xephyr's own RandR is what changes, the parent only supplies its modes
PARENT_DISPLAY=${CAPTURE_DRIVE_PARENT_DISPLAY:-":$(( ${DPY#:} + 1 ))"}
if DISPLAY=$PARENT_DISPLAY xdpyinfo >/dev/null 2>&1; then
    echo "parent display $PARENT_DISPLAY is already in use" >&2; exit 77
fi
note "start Xvfb $PARENT_DISPLAY and Xephyr $DPY"
Xvfb "$PARENT_DISPLAY" -screen 0 1600x1200x24 -ac -noreset >>"$LOG" 2>&1 &
XVFB_PID=$!
echo "$XVFB_PID" >> "$PIDFILE"
wait_for 40 sh -c "kill -0 $XVFB_PID 2>/dev/null && DISPLAY=$PARENT_DISPLAY xdpyinfo >/dev/null 2>&1" \
    || fatal "Xvfb failed to start"
DISPLAY=$PARENT_DISPLAY Xephyr "$DPY" -screen 1024x768 -ac -noreset >>"$LOG" 2>&1 &
XEPHYR_PID=$!
echo "$XEPHYR_PID" >> "$PIDFILE"
wait_for 40 sh -c "kill -0 $XEPHYR_PID 2>/dev/null && DISPLAY=$DPY xdpyinfo >/dev/null 2>&1" \
    || fatal "Xephyr failed to start"
xr() { DISPLAY=$DPY xrandr "$@"; }

note "start wmaker"
LD_LIBRARY_PATH="$WMLIBS${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
    ASAN_OPTIONS="$(drive_asan_options)" \
    DISPLAY=$DPY \
    "$ROOT/src/.libs/wmaker" --for-real >>"$LOG" 2>&1 &
WMAKER_PID=$!
echo "$WMAKER_PID" >> "$PIDFILE"
SOCKET=$(LD_LIBRARY_PATH="$WMLIBS${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
    DISPLAY=$DPY "$WMAKERMSG" --get-socketpath)
wait_for 80 ipc_ready || fatal "wmaker IPC did not come up"
sleep 0.5

check "baseline has no screenshots" [ "$(shot_count)" -eq 0 ]

note "map an xterm to capture"
DISPLAY=$DPY xterm -geometry 60x18+120+100 -e 'sleep 300' >>"$LOG" 2>&1 &
XTERM_PID=$!
echo "$XTERM_PID" >> "$PIDFILE"
XTERM_WID=
xterm_ready() {
    XTERM_WID=$(xdo search --onlyvisible --class XTerm 2>/dev/null | head -n 1)
    [ -n "$XTERM_WID" ]
}
wait_for 60 xterm_ready || fatal "xterm did not map"
xdo windowactivate "$XTERM_WID" 2>/dev/null
sleep 0.5

# --- 1. full-screen capture ------------------------------------------------
note "full-screen capture through ScreenCaptureKey"
xdo key ctrl+shift+s >>"$LOG" 2>&1
wait_for 50 shot_at_least 1 || fail "full-screen capture wrote no PNG"
FULL=$(shot_at 1)
if [ -n "$FULL" ]; then
    check "full-screen capture is a $SHOT_EXT file" is_shot "$FULL"
    check "full-screen capture is the screen size" \
        [ "$(shot_size "$FULL")" = "1024x768" ]
else
    fail "full-screen capture left no file to inspect"
fi
check "wmaker alive after full-screen capture" ipc_ready

# --- 2. focused-window capture --------------------------------------------
note "window capture through WindowCaptureKey"
BEFORE=$(shot_count)
xdo key ctrl+shift+w >>"$LOG" 2>&1
wait_for 50 shot_at_least $((BEFORE + 1)) || fail "window capture wrote no PNG"
WIN=$(shot_at $((BEFORE + 1)))
if [ -n "$WIN" ]; then
    check "window capture is a $SHOT_EXT file" is_shot "$WIN"
    note "window capture size $(shot_size "$WIN")"
    check "window capture is smaller than the screen" \
        sh -c "case \"$(shot_size "$WIN")\" in 1024x768) exit 1;; *x*) exit 0;; *) exit 1;; esac"
else
    fail "window capture left no file to inspect"
fi
check "wmaker alive after window capture" ipc_ready

# --- 3. partial capture ----------------------------------------------------
note "partial capture through PartialCaptureKey"
BEFORE=$(shot_count)
xdo key ctrl+shift+p >>"$LOG" 2>&1
sleep 0.3
xdo mousemove 150 120 >>"$LOG" 2>&1
xdo mousedown 1 >>"$LOG" 2>&1
xdo mousemove 250 220 >>"$LOG" 2>&1
xdo mousemove 450 320 >>"$LOG" 2>&1
xdo mouseup 1 >>"$LOG" 2>&1
wait_for 50 shot_at_least $((BEFORE + 1)) || fail "partial capture wrote no PNG"
PART=$(shot_at $((BEFORE + 1)))
if [ -n "$PART" ]; then
    check "partial capture is a $SHOT_EXT file" is_shot "$PART"
    SIZE=$(shot_size "$PART")
    note "partial capture size $SIZE"
    check "partial capture is the selected rectangle" [ "$SIZE" = "300x200" ]
else
    fail "partial capture left no file to inspect"
fi
check "wmaker alive after partial capture" ipc_ready

# --- 4. Escape cancels a partial capture ----------------------------------
note "Escape cancels a partial capture"
BEFORE=$(shot_count)
xdo key ctrl+shift+p >>"$LOG" 2>&1
sleep 0.3
xdo mousemove 200 200 >>"$LOG" 2>&1
xdo mousedown 1 >>"$LOG" 2>&1
xdo mousemove 400 400 >>"$LOG" 2>&1
xdo key Escape >>"$LOG" 2>&1
xdo mouseup 1 >>"$LOG" 2>&1
sleep 0.5
check "cancelled partial capture wrote no $SHOT_EXT file" [ "$(shot_count)" -eq "$BEFORE" ]
check "wmaker alive after cancelled partial capture" ipc_ready

# --- keyboard partial capture: resize, move and commit ----------------------
note "keyboard mode expands its own edges and commits on Space"
xdo mousemove 400 300 >>"$LOG" 2>&1
BEFORE=$(shot_count)
xdo key ctrl+shift+p >>"$LOG" 2>&1
sleep 0.3
xdo key Left >>"$LOG" 2>&1
xdo key Left >>"$LOG" 2>&1
xdo key Right >>"$LOG" 2>&1
xdo key Down >>"$LOG" 2>&1
xdo key ctrl+Down >>"$LOG" 2>&1
xdo key shift+Up >>"$LOG" 2>&1
xdo key alt+Left >>"$LOG" 2>&1
xdo key ctrl+Right >>"$LOG" 2>&1
xdo key shift+Down >>"$LOG" 2>&1
xdo mousemove 100 100 >>"$LOG" 2>&1
xdo mousedown 1 >>"$LOG" 2>&1
xdo mousemove 500 500 >>"$LOG" 2>&1
xdo mouseup 1 >>"$LOG" 2>&1
xdo key space >>"$LOG" 2>&1
wait_for 50 shot_at_least $((BEFORE + 1)) || fail "keyboard capture wrote no $SHOT_EXT file"
KB=$(shot_at $((BEFORE + 1)))
if [ -n "$KB" ]; then
    check "keyboard capture is a $SHOT_EXT file" is_shot "$KB"
    check "keyboard capture is the adjusted seed rectangle" \
        [ "$(shot_size "$KB")" = "40x60" ]
else
    fail "keyboard capture left no file to inspect"
fi
check "wmaker alive after keyboard capture" ipc_ready

# --- keyboard partial capture: R resets to the pointer ----------------------
note "R resets a keyboard capture to the pointer"
xdo mousemove 500 400 >>"$LOG" 2>&1
BEFORE=$(shot_count)
xdo key ctrl+shift+p >>"$LOG" 2>&1
sleep 0.3
xdo key Left >>"$LOG" 2>&1
xdo key Down >>"$LOG" 2>&1
xdo key ctrl+Right >>"$LOG" 2>&1
xdo key r >>"$LOG" 2>&1
xdo key Left >>"$LOG" 2>&1
xdo key Down >>"$LOG" 2>&1
xdo key Return >>"$LOG" 2>&1
wait_for 50 shot_at_least $((BEFORE + 1)) || fail "reset capture wrote no $SHOT_EXT file"
KB=$(shot_at $((BEFORE + 1)))
if [ -n "$KB" ]; then
    check "reset capture grew only from the pointer" \
        [ "$(shot_size "$KB")" = "10x10" ]
else
    fail "reset capture left no file to inspect"
fi
check "wmaker alive after reset capture" ipc_ready

# --- keyboard partial capture: Escape cancels -------------------------------
note "Escape cancels a keyboard capture"
BEFORE=$(shot_count)
xdo key ctrl+shift+p >>"$LOG" 2>&1
sleep 0.3
xdo key Left >>"$LOG" 2>&1
xdo key Escape >>"$LOG" 2>&1
sleep 0.5
check "cancelled keyboard capture wrote no $SHOT_EXT file" [ "$(shot_count)" -eq "$BEFORE" ]
check "wmaker alive after cancelled keyboard capture" ipc_ready

# --- keyboard partial capture: caret crossing the anchor --------------------
note "keyboard caret crossing the anchor keeps the rect on the far side"
xdo mousemove 400 300 >>"$LOG" 2>&1
BEFORE=$(shot_count)
xdo key ctrl+shift+p >>"$LOG" 2>&1
sleep 0.3
xdo key Left >>"$LOG" 2>&1
xdo key ctrl+Right >>"$LOG" 2>&1
xdo key Down >>"$LOG" 2>&1
xdo key ctrl+Up >>"$LOG" 2>&1
xdo key Return >>"$LOG" 2>&1
wait_for 50 shot_at_least $((BEFORE + 1)) || fail "crossing capture wrote no $SHOT_EXT file"
KB=$(shot_at $((BEFORE + 1)))
if [ -n "$KB" ]; then
    check "crossing capture is a $SHOT_EXT file" is_shot "$KB"
    check "crossing capture grew past the pointer to 40x40" \
        [ "$(shot_size "$KB")" = "40x40" ]
else
    fail "crossing capture left no file to inspect"
fi
check "wmaker alive after crossing capture" ipc_ready

# --- keyboard partial capture: clamping at the top-left edges ---------------
note "keyboard capture clamps resizing and moving at the top-left edges"
xdo mousemove 20 20 >>"$LOG" 2>&1
BEFORE=$(shot_count)
xdo key ctrl+shift+p >>"$LOG" 2>&1
sleep 0.3
xdo key Left >>"$LOG" 2>&1
xdo key ctrl+Left >>"$LOG" 2>&1
xdo key Up >>"$LOG" 2>&1
xdo key ctrl+Up >>"$LOG" 2>&1
xdo key alt+Right >>"$LOG" 2>&1
xdo key alt+Down >>"$LOG" 2>&1
xdo key alt+Left >>"$LOG" 2>&1
xdo key alt+Left >>"$LOG" 2>&1
xdo key alt+Up >>"$LOG" 2>&1
xdo key alt+Up >>"$LOG" 2>&1
xdo key space >>"$LOG" 2>&1
wait_for 50 shot_at_least $((BEFORE + 1)) || fail "top-left clamp capture wrote no $SHOT_EXT file"
KB=$(shot_at $((BEFORE + 1)))
if [ -n "$KB" ]; then
    check "top-left clamp capture is a $SHOT_EXT file" is_shot "$KB"
    check "top-left clamp capture is the clamped 20x20 rectangle" \
        [ "$(shot_size "$KB")" = "20x20" ]
else
    fail "top-left clamp capture left no file to inspect"
fi
check "wmaker alive after top-left clamp capture" ipc_ready

# --- keyboard partial capture: clamping at the bottom-right edges ----------
note "keyboard capture clamps resizing and moving at the bottom-right edges"
xdo mousemove 1004 748 >>"$LOG" 2>&1
BEFORE=$(shot_count)
xdo key ctrl+shift+p >>"$LOG" 2>&1
sleep 0.3
xdo key Right >>"$LOG" 2>&1
xdo key ctrl+Right >>"$LOG" 2>&1
xdo key Down >>"$LOG" 2>&1
xdo key ctrl+Down >>"$LOG" 2>&1
xdo key alt+Left >>"$LOG" 2>&1
xdo key alt+Right >>"$LOG" 2>&1
xdo key alt+Right >>"$LOG" 2>&1
xdo key alt+Down >>"$LOG" 2>&1
xdo key space >>"$LOG" 2>&1
wait_for 50 shot_at_least $((BEFORE + 1)) || fail "bottom-right clamp capture wrote no $SHOT_EXT file"
KB=$(shot_at $((BEFORE + 1)))
if [ -n "$KB" ]; then
    check "bottom-right clamp capture is a $SHOT_EXT file" is_shot "$KB"
    check "bottom-right clamp capture is the clamped 20x20 rectangle" \
        [ "$(shot_size "$KB")" = "20x20" ]
else
    fail "bottom-right clamp capture left no file to inspect"
fi
check "wmaker alive after bottom-right clamp capture" ipc_ready

# --- 5. thumbnail stays inside a small capturing head ---------------------
# Xephyr exposes RANDR 1.5 monitors, so the one output can be split into a
# big head and a small head. A full-screen capture taken with the pointer in
# the small head used to size the thumbnail to a tenth of the whole root and
# place it over the neighboring head.
note "asymmetric heads: small capturing head keeps the thumbnail inside"
xr --setmonitor big 924/244x768/203+0+0 default >>"$LOG" 2>&1 \
    || fail "could not create the big monitor"
xr --setmonitor small 100/26x80/21+924+0 none >>"$LOG" 2>&1 \
    || fail "could not create the small monitor"
# RRSetMonitor alone does not reliably emit the notifies the WM selected, a
# real mode round-trip makes the server publish the new GetMonitors view
xr --output default --mode 800x600 >>"$LOG" 2>&1 || fail "could not nudge the mode after adding heads"
sleep 0.4
xr --output default --mode 1024x768 >>"$LOG" 2>&1 || fail "could not restore the mode after adding heads"
sleep 0.6
check "wmaker alive after adding asymmetric heads" ipc_ready
check "small monitor is advertised" \
    sh -c "DISPLAY=$DPY xrandr --listmonitors | grep -q ' small '"
# park the pointer inside the small head and capture the screen there
xdo mousemove 970 40 >>"$LOG" 2>&1
BEFORE=$(shot_count)
xdo key ctrl+shift+s >>"$LOG" 2>&1
wait_for 50 shot_at_least $((BEFORE + 1)) || fail "asymmetric capture wrote no $SHOT_EXT file"
THUMB=
THUMB_GEOM=
i=0
while [ "$i" -lt 20 ]; do
    THUMB=$(DISPLAY=$DPY xwininfo -root -tree 2>/dev/null \
        | grep -E '\(\)  60x40\+[0-9]+\+[0-9]+' | head -n1)
    [ -n "$THUMB" ] && { THUMB_GEOM=$(printf '%s' "$THUMB" | grep -oE '[0-9]+x[0-9]+\+[0-9]+\+[0-9]+' | head -n1); break; }
    sleep 0.1
    i=$((i + 1))
done
check "thumbnail window is 60x40 (bounded by the 100x80 head)" [ -n "$THUMB_GEOM" ]
if [ -n "$THUMB_GEOM" ]; then
    set -- $(printf '%s' "$THUMB_GEOM" | sed -E 's/x/ /g; s/\+/ /g')
    TW=$1; TH=$2; TX=$3; TY=$4
    check "thumbnail is fully inside the small head (${TX},${TY} ${TW}x${TH} in 924,0 100x80)" \
        sh -c "[ $TX -ge 924 ] && [ $((TX + TW)) -le 1024 ] && [ $TY -ge 0 ] && [ $((TY + TH)) -le 80 ]"
fi
check "wmaker alive after asymmetric capture" ipc_ready

# --- 6. ScreenshotThumbnailPosition=topleft -----------------------------------
note "ScreenshotThumbnailPosition=topleft places the thumbnail at the head corner"
wdwrite WindowMaker ScreenshotThumbnailPosition topleft >>"$LOG" 2>&1 \
    || fail "could not write ScreenshotThumbnailPosition=topleft"
msg -q reconfigure >>"$LOG" 2>&1 || fail "reconfigure rejected"
sleep 0.5
check "wmaker alive after thumbnail position reconfigure" ipc_ready
xdo mousemove 100 100 >>"$LOG" 2>&1
BEFORE=$(shot_count)
xdo key ctrl+shift+s >>"$LOG" 2>&1
wait_for 50 shot_at_least $((BEFORE + 1)) || fail "topleft capture wrote no $SHOT_EXT file"
THUMB_GEOM=
i=0
while [ "$i" -lt 20 ]; do
    THUMB=$(DISPLAY=$DPY xwininfo -root -tree 2>/dev/null \
        | grep -E '\(\)  102x76\+20\+20' | head -n1)
    [ -n "$THUMB" ] && { THUMB_GEOM=$(printf '%s' "$THUMB" | grep -oE '[0-9]+x[0-9]+\+[0-9]+\+[0-9]+' | head -n1); break; }
    sleep 0.1
    i=$((i + 1))
done
check "thumbnail is 102x76 at topleft of the big head (20,20)" [ "$THUMB_GEOM" = "102x76+20+20" ]
thumb_destroyed() {
    ! DISPLAY=$DPY xwininfo -root -tree 2>/dev/null | grep -qE '\(\)  102x76\+'
}
wait_for 80 thumb_destroyed || fail "topleft thumbnail did not disappear"
check "topleft thumbnail gone after the hide timeout" thumb_destroyed
check "wmaker alive after topleft capture" ipc_ready

# --- 7. ScreenshotThumbnailPosition=none ---------------------------------------
note "ScreenshotThumbnailPosition=none saves without showing a thumbnail"
wdwrite WindowMaker ScreenshotThumbnailPosition none >>"$LOG" 2>&1 \
    || fail "could not write ScreenshotThumbnailPosition=none"
msg -q reconfigure >>"$LOG" 2>&1 || fail "reconfigure rejected"
sleep 0.5
xdo mousemove 100 100 >>"$LOG" 2>&1
BEFORE=$(shot_count)
xdo key ctrl+shift+s >>"$LOG" 2>&1
wait_for 50 shot_at_least $((BEFORE + 1)) || fail "none capture wrote no $SHOT_EXT file"
sleep 0.5
check "no thumbnail window after none capture" thumb_destroyed
check "wmaker alive after none capture" ipc_ready

# --- 8. overlong ScreenshotFilenameTemplate ----------------------------------
note "overlong filename template expands past the date buffer and is refused"
LONG=
i=0
while [ "$i" -lt 80 ]; do
    LONG="${LONG}a"
    i=$((i + 1))
done
wdwrite WindowMaker ScreenshotFilenameTemplate "$LONG" >>"$LOG" 2>&1 \
    || fail "could not write overlong ScreenshotFilenameTemplate"
msg -q reconfigure >>"$LOG" 2>&1 || fail "reconfigure rejected"
sleep 0.5
check "wmaker alive after overlong template reconfigure" ipc_ready
BEFORE=$(shot_count)
xdo key ctrl+shift+s >>"$LOG" 2>&1
sleep 1
check "overlong template wrote no $SHOT_EXT file" [ "$(shot_count)" -eq "$BEFORE" ]
check "overlong template error was logged" \
    grep -qF "Screenshot filename template is too long" "$LOG"
check "wmaker alive after overlong template capture" ipc_ready

# --- teardown --------------------------------------------------------------
note "capture drive summary"
printf 'PASS: %d, FAIL: %d\n' "$PASSED" "$FAILED" | tee -a "$LOG"
total=$((PASSED + FAILED))

kill "$XTERM_PID" 2>/dev/null
msg -q exit >>"$LOG" 2>&1
wait_for 50 pid_gone "$WMAKER_PID"

[ "$FAILED" -eq 0 ] && [ "$total" -gt 0 ]
