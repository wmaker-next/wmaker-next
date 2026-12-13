#!/bin/sh
#
# Place applications to be executed when WindowMaker is started here.
# This should only be used for non-X applications or applications that
# do not support session management. Other applications should be restarted
# by the WindowMaker session restoring mechanism. For that, you should
# either set SaveSessionOnExit=YES or select "Save Session" in the Workspace
# submenu of the root menu when all applications you want started are
# running.
#
# WindowMaker will wait until this script finishes, so if you run any
# commands that take long to execute (like a xterm), put a ``&'' in the
# end of the command line.
#
# This file must be executable.
#

# Uncomment to run the clipboard daemon, which keeps CLIPBOARD contents
# alive after the owning application exits and (with --screenshots) puts
# Window Maker screenshots on the clipboard. See wmclipd(1).
# The pgrep guard stops a second copy starting when Window Maker restarts.
#pgrep -u "$(id -u)" -x wmclipd >/dev/null 2>&1 || wmclipd --clipboard --screenshots &

# Uncomment to run the sound event daemon, which plays sound files mapped
# in the WMSound defaults domain when Window Maker emits sound IPC
# events (shade, iconify, dock, workspace switch, etc.). See wmsoundd(1).
# Requires DisableSound = NO in the WindowMaker domain and PipeWire.
# The pgrep guard stops a second copy starting when Window Maker restarts.
#pgrep -u "$(id -u)" -x wmsoundd >/dev/null 2>&1 || wmsoundd &

# Uncomment to run the control service. It reports MPRIS track and
# playback changes and keeps DDC/CI display detection initialized.
# Add --no-media-watch to skip media updates and keep display requests only.
# Media updates need a session bus and a wmctrld built with D-Bus support.
# The pgrep guard stops a second copy starting when Window Maker restarts.
#pgrep -u "$(id -u)" -x wmctrld >/dev/null 2>&1 || wmctrld &

# Uncomment to run the touchpad gesture daemon, which turns two- to
# five-finger swipes and pinches into Window Maker actions from the WMTouch
# defaults domain. See wmtouchd(1). Needs read access to the touchpad device: a
# logind uaccess ACL, the input group, or a device udev rule.
# The pgrep guard stops a second copy starting when Window Maker restarts.
#pgrep -u "$(id -u)" -x wmtouchd >/dev/null 2>&1 || wmtouchd &

# Uncomment to run the compositing daemon, which redirects top-level
# windows and paints the composited desktop (transparency, shadows,
# tear prevention). See wmcompd(1). Without a compositor running, the
# Mod+Shift+wheel opacity gesture still works (it only writes frame
# properties).
# The pgrep guard stops a second copy starting when Window Maker restarts.
#pgrep -u "$(id -u)" -x wmcompd >/dev/null 2>&1 || wmcompd &
