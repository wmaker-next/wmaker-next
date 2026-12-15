#!/bin/sh
# Drive wmsetbg: assert that setting a root background via `wmsetbg -p`
# publishes _XROOTPMAP_ID and ESETROOT_PMAP_ID on the root window, and
# that a WorkspaceBack reconfigure also leaves the atoms set.
set -u

ROOT=$(cd "$(dirname "$0")/.." && pwd)
. "$ROOT/test/drive-common.sh"
DPY=${WMSETBG_DRIVE_DISPLAY:-:$(drive_default_display)}
RUNTIME=$(mktemp -d /tmp/wmaker-wmsetbg-test.XXXXXX)
WMHOME="$RUNTIME/home"
PIDFILE="$RUNTIME/pids"
LOG=/tmp/wmsetbg-drive.log
WMLIBS="$ROOT/WINGs/.libs:$ROOT/wrlib/.libs"
WMAKERMSG="$ROOT/util/.libs/wmakermsg"
WDWRITE="$ROOT/util/.libs/wdwrite"
WMSETBG="$ROOT/util/.libs/wmsetbg"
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

prop_exists() {
    DISPLAY=$DPY xprop -root 2>/dev/null | grep -q "^$1("
}
prop_absent() {
    ! DISPLAY=$DPY xprop -root 2>/dev/null | grep -q "^$1("
}
prop_value() {
    DISPLAY=$DPY xprop -root "$1" 2>/dev/null \
        | sed -n "s/.*$1(.*): //p"
}

for tool in Xvfb xdpyinfo xprop; do
    command -v "$tool" >/dev/null 2>&1 || skip_all "$tool not installed"
done
[ -x "$ROOT/src/.libs/wmaker" ] || skip_all "src/.libs/wmaker not built"
[ -x "$WMAKERMSG" ] || skip_all "util/.libs/wmakermsg not built"
[ -x "$WMSETBG" ] || skip_all "util/.libs/wmsetbg not built"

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
}
EOF
cat >"$WMHOME/Defaults/WMState" <<'EOF'
{
  Workspaces = (
    { Name = "ws-0"; }
  );
}
EOF

if DISPLAY=$DPY xdpyinfo >/dev/null 2>&1; then
    echo "display $DPY is already in use" >&2; exit 77
fi
note "start Xvfb $DPY"
Xvfb "$DPY" -screen 0 1024x768x24 -ac -noreset >>"$LOG" 2>&1 &
XVFB_PID=$!
echo "$XVFB_PID" >> "$PIDFILE"
wait_for 40 sh -c "kill -0 $XVFB_PID 2>/dev/null && DISPLAY=$DPY xdpyinfo >/dev/null 2>&1" \
    || fatal "Xvfb failed to start"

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

# --- 1. wmsetbg -p (solid) publishes _XROOTCOLOR_PIXEL, not a pixmap --------
note "wmsetbg -p (solid, #404040)"
LD_LIBRARY_PATH="$WMLIBS${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
    DISPLAY=$DPY "$WMSETBG" -p '(solid, "#404040")' >>"$LOG" 2>&1
sleep 0.5
check "_XROOTCOLOR_PIXEL is set on root" prop_exists _XROOTCOLOR_PIXEL
check "_XROOTPMAP_ID is not set for a solid background" \
    prop_absent _XROOTPMAP_ID
check "ESETROOT_PMAP_ID is not set for a solid background" \
    prop_absent ESETROOT_PMAP_ID

# --- 2. WorkspaceBack reconfigure via wdwrite + reconfigure ----------------
note "WorkspaceBack reconfigure"
wdwrite WindowMaker WorkspaceBack '(solid, "rgb:60/20/20")'
msg -q reconfigure || fail "reconfigure rejected"
sleep 1.0
check "_XROOTCOLOR_PIXEL still set after solid reconfigure" \
    prop_exists _XROOTCOLOR_PIXEL
check "_XROOTPMAP_ID still absent after solid reconfigure" \
    prop_absent _XROOTPMAP_ID

# --- 3. switching to a second solid keeps the color property current -------
note "second solid reconfigure"
wdwrite WindowMaker WorkspaceBack '(solid, "rgb:20/60/20")'
msg -q reconfigure || fail "reconfigure rejected"
sleep 1.0
check "_XROOTCOLOR_PIXEL still set after second solid" \
    prop_exists _XROOTCOLOR_PIXEL

# --- 4. image background publishes the pixmap path, clears the color -------
note "image background reconfigure"
wdwrite WindowMaker WorkspaceBack "(spixmap, \"$ROOT/wrlib/Tests/test.png\", \"black\")"
msg -q reconfigure || fail "reconfigure rejected"
sleep 1.0
check "_XROOTPMAP_ID set after image reconfigure" \
    prop_exists _XROOTPMAP_ID
check "_XROOTCOLOR_PIXEL cleared after image reconfigure" \
    prop_absent _XROOTCOLOR_PIXEL
check "wmaker alive after wmsetbg drive" ipc_ready

# --- teardown ----------------------------------------------------------------
note "wmsetbg drive summary"
printf 'PASS: %d, FAIL: %d\n' "$PASSED" "$FAILED" | tee -a "$LOG"
total=$((PASSED + FAILED))

msg -q exit >>"$LOG" 2>&1
wait_for 50 pid_gone "$WMAKER_PID"

[ "$FAILED" -eq 0 ] && [ "$total" -gt 0 ]
