/*
 *  osd-watcher.c
 *
 *  Copyright (c) 2026 Window Maker Team
 *
 *  This program is free software; you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation; either version 2 of the License, or
 *  (at your option) any later version.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License along
 *  with this program; if not, see <https://www.gnu.org/licenses/>.
 *
 *  Watches the root window for MapNotify events and reports the first
 *  override-redirect window that becomes viewable, along with its depth.
 *  Written as a single line to stdout so a shell driver can read it in
 *  one shot. Exits 0 when a window is found, 77 on timeout.
 */
#define _POSIX_C_SOURCE 200809L
#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xproto.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

#define WATCH_TIMEOUT_MS 8000

static long long monotonic_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

int main(void)
{
	Display *dpy;
	Window root;
	XSetWindowAttributes attr;
	long long deadline;
	int xfd;

	dpy = XOpenDisplay(NULL);
	if (!dpy) {
		fprintf(stderr, "osd-watcher: cannot open display\n");
		return 1;
	}
	root = DefaultRootWindow(dpy);
	attr.event_mask = SubstructureNotifyMask;
	XChangeWindowAttributes(dpy, root, CWEventMask, &attr);
	xfd = ConnectionNumber(dpy);
	XFlush(dpy);
	/* the driver waits for this line before requesting the workspace
	 * switch, so the child is guaranteed to observe the map */
	fprintf(stdout, "ready\n");
	fflush(stdout);
	deadline = monotonic_ms() + WATCH_TIMEOUT_MS;

	for (;;) {
		XEvent ev;
		struct pollfd pfd = { xfd, POLLIN, 0 };
		long long now, timeout_ms;

		while (XPending(dpy) > 0) {
			XNextEvent(dpy, &ev);
			if (ev.type != MapNotify)
				continue;
			if (!ev.xmap.override_redirect)
				continue;

			XWindowAttributes attrs;

			if (XGetWindowAttributes(dpy, ev.xmap.window, &attrs) == 0
			    || attrs.map_state != IsViewable)
				continue;
			printf("window=0x%lx viewable=1 depth=%d\n",
			       (unsigned long)ev.xmap.window, attrs.depth);
			XCloseDisplay(dpy);
			return 0;
		}
		now = monotonic_ms();
		if (now >= deadline)
			break;
		timeout_ms = deadline - now;
		if (timeout_ms > 100)
			timeout_ms = 100;
		if (poll(&pfd, 1, (int)timeout_ms) < 0)
			break;
	}
	fprintf(stderr, "osd-watcher: no override-redirect window mapped\n");
	XCloseDisplay(dpy);
	return 77;
}
