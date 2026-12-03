/*
 *  comp-burst-client.c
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
 */
#define _POSIX_C_SOURCE 200809L
#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

static long long monotonic_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void sleep_ms(long ms)
{
	struct timespec ts;

	ts.tv_sec = ms / 1000;
	ts.tv_nsec = (ms % 1000) * 1000000L;
	nanosleep(&ts, NULL);
}

int main(int argc, char **argv)
{
	Display *dpy;
	XSetWindowAttributes attr;
	XGCValues gcv;
	Window root, win;
	Atom burst;
	GC gc;
	unsigned long value = 0;
	long long started, elapsed;
	long count = argc > 1 ? strtol(argv[1], NULL, 10) : 8000;
	long i;

	if (count < 128)
		count = 128;
	dpy = XOpenDisplay(NULL);
	if (!dpy) {
		fprintf(stderr, "comp-burst-client: cannot open display\n");
		return 1;
	}
	root = DefaultRootWindow(dpy);
	attr.override_redirect = True;
	attr.background_pixel = BlackPixel(dpy, DefaultScreen(dpy));
	win = XCreateWindow(dpy, root, 32, 32, 160, 100, 0,
			    CopyFromParent, InputOutput, CopyFromParent,
			    CWOverrideRedirect | CWBackPixel, &attr);
	gc = XCreateGC(dpy, win, 0, &gcv);
	burst = XInternAtom(dpy, "WMCOMPD_DRIVE_BURST", False);
	XMapWindow(dpy, win);
	XSync(dpy, False);
	sleep_ms(500);

	for (i = 0; i < count; i++) {
		if (i == 16) {
			XSetForeground(dpy, gc, WhitePixel(dpy, DefaultScreen(dpy)));
			XFillRectangle(dpy, win, gc, 0, 0, 160, 100);
		}
		XChangeProperty(dpy, win, burst, XA_CARDINAL, 32,
				PropModeReplace, (unsigned char *)&value, 1);
		value++;
	}

	started = monotonic_ms();
	XFlush(dpy);
	for (;;) {
		XImage *image;
		unsigned long pixel;

		image = XGetImage(dpy, root, 112, 82, 1, 1, AllPlanes, ZPixmap);
		if (!image) {
			fprintf(stderr, "comp-burst-client: root read failed\n");
			return 1;
		}
		pixel = XGetPixel(image, 0, 0);
		XDestroyImage(image);
		if (pixel == WhitePixel(dpy, DefaultScreen(dpy))) {
			elapsed = monotonic_ms() - started;
			printf("latency_ms=%lld\n", elapsed);
			/* leave a post-publish batch for the driver's ordering assertion */
			for (i = 0; i < 128; i++) {
				XChangeProperty(dpy, win, burst, XA_CARDINAL, 32,
						PropModeReplace, (unsigned char *)&value, 1);
				value++;
			}
			XSync(dpy, False);
			XDestroyWindow(dpy, win);
			XFlush(dpy);
			XCloseDisplay(dpy);
			return 0;
		}
		elapsed = monotonic_ms() - started;
		if (elapsed >= 4000) {
			fprintf(stderr, "comp-burst-client: repaint timed out after %lld ms\n",
				elapsed);
			return 1;
		}
		sleep_ms(5);
	}
}
