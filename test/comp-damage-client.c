/*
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

#ifdef COMPD_INJECT

#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <xcb/xcb.h>
#include <xcb/xfixes.h>

static void sync_connection(xcb_connection_t *c)
{
	xcb_generic_error_t *error = NULL;
	xcb_get_input_focus_reply_t *reply;

	reply = xcb_get_input_focus_reply(c, xcb_get_input_focus(c), &error);
	if (!reply || error) {
		fprintf(stderr, "comp-damage: X synchronization failed\n");
		exit(1);
	}
	free(reply);
}

xcb_xfixes_fetch_region_reply_t *
xcb_xfixes_fetch_region_reply(xcb_connection_t *c,
			      xcb_xfixes_fetch_region_cookie_t cookie,
			      xcb_generic_error_t **error)
{
	static xcb_xfixes_fetch_region_reply_t *(*real_reply)
		(xcb_connection_t *, xcb_xfixes_fetch_region_cookie_t, xcb_generic_error_t **);
	xcb_xfixes_fetch_region_reply_t *reply;
	const char *path = getenv("WMCOMPD_TEST_DAMAGE_MARKER");
	FILE *fp;
	unsigned int window;
	bool injected = false;

	if (!real_reply)
		real_reply = dlsym(RTLD_NEXT, "xcb_xfixes_fetch_region_reply");
	if (!real_reply) {
		fprintf(stderr, "comp-damage: cannot find region reply function\n");
		exit(1);
	}
	fp = path ? fopen(path, "r") : NULL;
	if (fp) {
		xcb_connection_t *other;
		xcb_gcontext_t gc;
		xcb_rectangle_t rect = { 90, 20, 20, 20 };
		uint32_t fg = 0xffffff;
		xcb_generic_error_t *draw_error;
		xcb_void_cookie_t draw;

		if (fscanf(fp, "%u", &window) != 1 || fclose(fp) != 0 || unlink(path) != 0) {
			fprintf(stderr, "comp-damage: invalid marker\n");
			exit(1);
		}
		/* Complete the region snapshot, then queue a new damage event
		 * on the compositor connection while it waits for a reply. */
		sync_connection(c);
		other = xcb_connect(NULL, NULL);
		if (xcb_connection_has_error(other)) {
			fprintf(stderr, "comp-damage: cannot open injection connection\n");
			exit(1);
		}
		gc = xcb_generate_id(other);
		xcb_create_gc(other, gc, window, XCB_GC_FOREGROUND, &fg);
		draw = xcb_poly_fill_rectangle_checked(other, window, gc, 1, &rect);
		draw_error = xcb_request_check(other, draw);
		if (draw_error) {
			fprintf(stderr, "comp-damage: injection draw failed: %u\n", draw_error->error_code);
			exit(1);
		}
		xcb_disconnect(other);
		sync_connection(c);
		injected = true;
	}
	reply = real_reply(c, cookie, error);
	if (reply && xcb_xfixes_fetch_region_rectangles_length(reply) >= 32)
		fprintf(stderr, "comp-damage: fragmented count=%d\n",
			xcb_xfixes_fetch_region_rectangles_length(reply));
	if (injected) {
		xcb_rectangle_t *rects;
		int count, i;
		bool first_seen = false;
		bool stale = false;

		if (!reply) {
			fprintf(stderr, "comp-damage: region fetch failed\n");
			exit(1);
		}
		count = xcb_xfixes_fetch_region_rectangles_length(reply);
		rects = xcb_xfixes_fetch_region_rectangles(reply);
		for (i = 0; i < count; i++) {
			if (rects[i].x <= 120 && rects[i].x + rects[i].width > 120
			    && rects[i].y <= 130 && rects[i].y + rects[i].height > 130)
				first_seen = true;
			if (rects[i].x <= 200 && rects[i].x + rects[i].width > 200
			    && rects[i].y <= 130 && rects[i].y + rects[i].height > 130)
				stale = true;
		}
		fprintf(stderr, "comp-damage: injection region=%s\n",
			first_seen && !stale ? "fresh" : "stale");
	}
	return reply;
}

#else

#define _POSIX_C_SOURCE 200809L
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

static void sleep_ms(long ms)
{
	struct timespec ts = { ms / 1000, (ms % 1000) * 1000000 };

	nanosleep(&ts, NULL);
}

static unsigned long root_pixel(Display *dpy, Window root, int x, int y)
{
	XImage *image;
	unsigned long pixel;

	image = XGetImage(dpy, root, x, y, 1, 1, AllPlanes, ZPixmap);
	if (!image) {
		fprintf(stderr, "comp-damage: root read failed\n");
		exit(1);
	}
	pixel = XGetPixel(image, 0, 0);
	XDestroyImage(image);
	return pixel;
}

static int wait_pixel(Display *dpy, Window root, int x, int y, unsigned long expected)
{
	int i;

	for (i = 0; i < 200; i++) {
		if (root_pixel(dpy, root, x, y) == expected)
			return i * 10;
		sleep_ms(10);
	}
	return -1;
}

static int check_pieces(Display *dpy, Window root, int count, int shifted)
{
	XImage *image;
	unsigned long black = BlackPixel(dpy, DefaultScreen(dpy));
	unsigned long white = WhitePixel(dpy, DefaultScreen(dpy));
	int i, x, y, ok = 1;

	image = XGetImage(dpy, root, 100, 100, 160, 100, AllPlanes, ZPixmap);
	if (!image)
		return 0;
	for (i = 0; i < count; i++) {
		x = 8 + (i % 10) * 12;
		y = 8 + (i / 10) * 12;
		if (XGetPixel(image, x, y) != (shifted ? black : white)
		    || XGetPixel(image, x + 5, y) != (shifted ? white : black))
			ok = 0;
	}
	XDestroyImage(image);
	return ok;
}

int main(int argc, char **argv)
{
	Display *dpy;
	Window root, win, second;
	XSetWindowAttributes attr;
	GC gc;
	FILE *fp;
	XRectangle pieces[60], shifted[60];
	int elapsed, i, stage, count;

	if (argc != 2) {
		fprintf(stderr, "comp-damage: expected exactly one argument\n");
		return 1;
	}
	dpy = XOpenDisplay(NULL);
	if (!dpy) {
		fprintf(stderr, "comp-damage: cannot open display\n");
		return 1;
	}
	root = DefaultRootWindow(dpy);
	attr.override_redirect = True;
	attr.background_pixel = BlackPixel(dpy, DefaultScreen(dpy));
	win = XCreateWindow(dpy, root, 100, 100, 160, 100, 0,
			    CopyFromParent, InputOutput, CopyFromParent,
			    CWOverrideRedirect | CWBackPixel, &attr);
	gc = XCreateGC(dpy, win, 0, NULL);
	XMapWindow(dpy, win);
	XSync(dpy, False);
	sleep_ms(2000);
	if (root_pixel(dpy, root, 200, 130) != BlackPixel(dpy, DefaultScreen(dpy))) {
		fprintf(stderr, "comp-damage: initial pixel is not black\n");
		return 1;
	}
	XSetForeground(dpy, gc, WhitePixel(dpy, DefaultScreen(dpy)));
	XFillRectangle(dpy, win, gc, 90, 20, 20, 20);
	XSync(dpy, False);
	if (wait_pixel(dpy, root, 200, 130, WhitePixel(dpy, DefaultScreen(dpy))) < 0) {
		fprintf(stderr, "comp-damage: initial white redraw failed\n");
		return 1;
	}
	XSetForeground(dpy, gc, BlackPixel(dpy, DefaultScreen(dpy)));
	XFillRectangle(dpy, win, gc, 90, 20, 20, 20);
	XSync(dpy, False);
	if (wait_pixel(dpy, root, 200, 130, BlackPixel(dpy, DefaultScreen(dpy))) < 0) {
		fprintf(stderr, "comp-damage: initial black redraw failed\n");
		return 1;
	}
	fp = fopen(argv[1], "w");
	if (!fp || fprintf(fp, "%lu\n", win) < 0 || fclose(fp) != 0) {
		fprintf(stderr, "comp-damage: cannot write marker\n");
		return 1;
	}
	XSetForeground(dpy, gc, WhitePixel(dpy, DefaultScreen(dpy)));
	XFillRectangle(dpy, win, gc, 10, 20, 20, 20);
	XSync(dpy, False);
	elapsed = wait_pixel(dpy, root, 200, 130, WhitePixel(dpy, DefaultScreen(dpy)));
	if (elapsed < 0) {
		fprintf(stderr, "comp-damage: queued redraw did not reach root\n");
		return 1;
	}
	printf("damage published after %d ms\n", elapsed);

	XSetForeground(dpy, gc, BlackPixel(dpy, DefaultScreen(dpy)));
	XFillRectangle(dpy, win, gc, 0, 0, 160, 100);
	XSync(dpy, False);
	if (wait_pixel(dpy, root, 200, 130, BlackPixel(dpy, DefaultScreen(dpy))) < 0) {
		fprintf(stderr, "comp-damage: fragmented test reset failed\n");
		return 1;
	}
	sleep_ms(100);
	for (i = 0; i < 60; i++) {
		pieces[i].x = 8 + (i % 10) * 12;
		pieces[i].y = 8 + (i / 10) * 12;
		pieces[i].width = 4;
		pieces[i].height = 4;
		shifted[i] = pieces[i];
		shifted[i].x += 5;
	}
	for (stage = 0; stage < 3; stage++) {
		count = stage == 0 ? 32 : stage == 1 ? 33 : 60;
		XSetForeground(dpy, gc, WhitePixel(dpy, DefaultScreen(dpy)));
		XGrabServer(dpy);
		for (i = 0; i < count; i++) {
			XFillRectangle(dpy, win, gc, pieces[i].x, pieces[i].y, 4, 4);
			XSync(dpy, False);
		}
		XUngrabServer(dpy);
		XSync(dpy, False);
		for (i = 0; i < 200 && !check_pieces(dpy, root, count, 0); i++)
			sleep_ms(10);
		if (i == 200) {
			fprintf(stderr, "comp-damage: fragmented redraw failed for %d pieces\n", count);
			return 1;
		}
		sleep_ms(10);
		if (stage < 2) {
			XSetForeground(dpy, gc, BlackPixel(dpy, DefaultScreen(dpy)));
			XFillRectangle(dpy, win, gc, 0, 0, 160, 100);
			XSync(dpy, False);
			if (wait_pixel(dpy, root, 108, 108,
				       BlackPixel(dpy, DefaultScreen(dpy))) < 0) {
				fprintf(stderr, "comp-damage: fragmented test reset failed\n");
				return 1;
			}
			sleep_ms(100);
		}
	}
	XGrabServer(dpy);
	XSetForeground(dpy, gc, BlackPixel(dpy, DefaultScreen(dpy)));
	for (i = 0; i < 60; i++) {
		XFillRectangle(dpy, win, gc, pieces[i].x, pieces[i].y, 4, 4);
		XSync(dpy, False);
	}
	XSetForeground(dpy, gc, WhitePixel(dpy, DefaultScreen(dpy)));
	for (i = 0; i < 60; i++) {
		XFillRectangle(dpy, win, gc, shifted[i].x, shifted[i].y, 4, 4);
		XSync(dpy, False);
	}
	XUngrabServer(dpy);
	XSync(dpy, False);
	for (i = 0; i < 200 && !check_pieces(dpy, root, 60, 1); i++)
		sleep_ms(10);
	if (i == 200) {
		fprintf(stderr, "comp-damage: fragmented move left stale pixels\n");
		return 1;
	}
	sleep_ms(100);

	attr.background_pixel = WhitePixel(dpy, DefaultScreen(dpy));
	second = XCreateWindow(dpy, root, 300, 100, 160, 100, 0,
			       CopyFromParent, InputOutput, CopyFromParent,
			       CWOverrideRedirect | CWBackPixel, &attr);
	XMapWindow(dpy, second);
	XSync(dpy, False);
	if (wait_pixel(dpy, root, 400, 130, WhitePixel(dpy, DefaultScreen(dpy))) < 0) {
		fprintf(stderr, "comp-damage: second window did not appear\n");
		return 1;
	}
	sleep_ms(100);
	XGrabServer(dpy);
	XDestroyWindow(dpy, win);
	XDestroyWindow(dpy, second);
	XSync(dpy, False);
	XUngrabServer(dpy);
	XSync(dpy, False);
	if (wait_pixel(dpy, root, 200, 130, BlackPixel(dpy, DefaultScreen(dpy))) < 0
	    || wait_pixel(dpy, root, 400, 130, BlackPixel(dpy, DefaultScreen(dpy))) < 0) {
		fprintf(stderr, "comp-damage: vanished windows left stale pixels\n");
		return 1;
	}
	XCloseDisplay(dpy);
	return 0;
}
#endif
