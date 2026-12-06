/*
 *  comp-cover-client.c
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
#include <X11/extensions/shape.h>
#include <X11/Xlib.h>
#include <X11/Xatom.h>
#include <X11/Xutil.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t repaint;

static void sleep_ms(long ms)
{
	struct timespec ts;

	ts.tv_sec = ms / 1000;
	ts.tv_nsec = (ms % 1000) * 1000000L;
	nanosleep(&ts, NULL);
}

static void on_usr1(int sig)
{
	(void)sig;
	repaint = 1;
}

/* window painting a full opaque rectangle, then shaped to 65 disjoint
 * one-pixel bands: stale pixels linger in the shape cutouts and in the
 * bands beyond the 64th rectangle. The compositor must clip body
 * painting to every band */
static int shape_probe(Display *dpy)
{
	Window win;
	XSetWindowAttributes attr;
	GC gc;
	XGCValues gcv;
	XRectangle rects[65];
	XEvent event;
	int i;

	attr.override_redirect = True;
	attr.background_pixel = BlackPixel(dpy, DefaultScreen(dpy));
	attr.border_pixel = 0;
	attr.event_mask = 0;
	win = XCreateWindow(dpy, DefaultRootWindow(dpy), 600, 450, 200, 256, 0,
			    CopyFromParent, InputOutput, CopyFromParent,
			    CWOverrideRedirect | CWBackPixel | CWBorderPixel, &attr);
	XMapWindow(dpy, win);
	gc = XCreateGC(dpy, win, 0, &gcv);
	XSetForeground(dpy, gc, WhitePixel(dpy, DefaultScreen(dpy)));
	XFillRectangle(dpy, win, gc, 0, 0, 200, 256);
	for (i = 0; i < 65; i++) {
		rects[i].x = 0;
		rects[i].y = (short)(i * 3);
		rects[i].width = 200;
		rects[i].height = 1;
	}
	XShapeCombineRectangles(dpy, win, ShapeBounding, 0, 0,
				rects, 65, ShapeSet, YXBanded);
	XFillRectangle(dpy, win, gc, 0, 0, 200, 256);
	XSync(dpy, False);
	printf("win=0x%lx\n", (unsigned long)win);
	fflush(stdout);
	for (;;)
		XNextEvent(dpy, &event);
}

/* upper override-redirect window with a bounding shape far larger
 * than itself, above a lower window it could phantom-occlude */
static int hostile_shape_probe(Display *dpy)
{
	Window root, lower, upper;
	XSetWindowAttributes attr;
	GC gc;
	XGCValues gcv;
	XRectangle big;

	signal(SIGUSR1, on_usr1);
	root = DefaultRootWindow(dpy);
	attr.override_redirect = True;
	attr.background_pixel = BlackPixel(dpy, DefaultScreen(dpy));
	attr.event_mask = 0;
	lower = XCreateWindow(dpy, root, 32, 32, 400, 300, 0,
				      CopyFromParent, InputOutput, CopyFromParent,
				      CWOverrideRedirect | CWBackPixel, &attr);
	upper = XCreateWindow(dpy, root, 16, 16, 200, 132, 0,
				      CopyFromParent, InputOutput, CopyFromParent,
				      CWOverrideRedirect | CWBackPixel, &attr);
	XMapWindow(dpy, lower);
	XMapWindow(dpy, upper);
	gc = XCreateGC(dpy, lower, 0, &gcv);
	big.x = -2000;
	big.y = -2000;
	big.width = 6000;
	big.height = 6000;
	XShapeCombineRectangles(dpy, upper, ShapeBounding, 0, 0, &big, 1,
				ShapeSet, YXBanded);
	XSync(dpy, False);
	printf("win=0x%lx\n", (unsigned long)lower);
	fflush(stdout);
	for (;;) {
		if (repaint) {
			repaint = 0;
			XSetForeground(dpy, gc, WhitePixel(dpy, DefaultScreen(dpy)));
			XFillRectangle(dpy, lower, gc, 0, 0, 400, 300);
			XSync(dpy, False);
			printf("redrew\n");
			fflush(stdout);
		}
		sleep_ms(10);
	}
	return 0;
}

static int shadow_probe(Display *dpy, int argb)
{
	XVisualInfo visual;
	XSetWindowAttributes attr;
	Window win;
	Atom type, menu, extents;
	XEvent event;
	Visual *window_visual;
	int depth;
	unsigned long margins[] = { 24, 24, 12, 36 };

	if (argb && !XMatchVisualInfo(dpy, DefaultScreen(dpy), 32, TrueColor, &visual)) {
		fprintf(stderr, "comp-cover-client: no 32-bit visual\n");
		return 1;
	}
	window_visual = argb ? visual.visual : DefaultVisual(dpy, DefaultScreen(dpy));
	depth = argb ? 32 : DefaultDepth(dpy, DefaultScreen(dpy));
	attr.override_redirect = True;
	attr.background_pixel = 0xff808080;
	attr.border_pixel = 0;
	attr.colormap = XCreateColormap(dpy, DefaultRootWindow(dpy),
				       window_visual, AllocNone);
	win = XCreateWindow(dpy, DefaultRootWindow(dpy), 600, 450, 200, 160, 0,
			    depth, InputOutput, window_visual,
			    CWOverrideRedirect | CWBackPixel | CWBorderPixel | CWColormap, &attr);
	type = XInternAtom(dpy, "_NET_WM_WINDOW_TYPE", False);
	menu = XInternAtom(dpy, "_NET_WM_WINDOW_TYPE_MENU", False);
	extents = XInternAtom(dpy, "_GTK_FRAME_EXTENTS", False);
	XChangeProperty(dpy, win, type, XA_ATOM, 32, PropModeReplace,
			(unsigned char *)&menu, 1);
	XChangeProperty(dpy, win, extents, XA_CARDINAL, 32, PropModeReplace,
			(unsigned char *)margins, 4);
	XMapWindow(dpy, win);
	XSync(dpy, False);
	printf("win=0x%lx\n", (unsigned long)win);
	fflush(stdout);
	for (;;)
		XNextEvent(dpy, &event);
}

/* Two override-redirect windows: a lower 160x100 black window fully
 * covered by an upper black window. SIGUSR1 repaints only the lower
 * window, which leaves it with damage entirely under the upper one */
int main(int argc, char **argv)
{
	Display *dpy;
	Window root, lower, upper;
	XSetWindowAttributes attr;
	GC gc;
	XGCValues gcv;

	dpy = XOpenDisplay(NULL);
	if (!dpy) {
		fprintf(stderr, "comp-cover-client: cannot open display\n");
		return 1;
	}
	if (argc == 2 && strcmp(argv[1], "--shape-probe") == 0)
		return shape_probe(dpy);
	if (argc == 2 && strcmp(argv[1], "--shape-oversize") == 0)
		return hostile_shape_probe(dpy);
	if (argc == 2 && strcmp(argv[1], "--shadow-probe") == 0)
		return shadow_probe(dpy, 1);
	if (argc == 2 && strcmp(argv[1], "--shadow-probe-rgb") == 0)
		return shadow_probe(dpy, 0);
	signal(SIGUSR1, on_usr1);
	root = DefaultRootWindow(dpy);
	attr.override_redirect = True;
	attr.background_pixel = BlackPixel(dpy, DefaultScreen(dpy));
	attr.event_mask = 0;
	lower = XCreateWindow(dpy, root, 32, 32, 160, 100, 0,
			      CopyFromParent, InputOutput, CopyFromParent,
			      CWOverrideRedirect | CWBackPixel, &attr);
	upper = XCreateWindow(dpy, root, 16, 16, 200, 132, 0,
			      CopyFromParent, InputOutput, CopyFromParent,
			      CWOverrideRedirect | CWBackPixel, &attr);
	XMapWindow(dpy, lower);
	XMapWindow(dpy, upper);
	gc = XCreateGC(dpy, lower, 0, &gcv);
	XSync(dpy, False);
	printf("win=0x%lx\n", (unsigned long)lower);
	fflush(stdout);
	for (;;) {
		if (repaint) {
			repaint = 0;
			XSetForeground(dpy, gc, WhitePixel(dpy, DefaultScreen(dpy)));
			XFillRectangle(dpy, lower, gc, 0, 0, 160, 100);
			XSync(dpy, False);
			printf("redrew\n");
			fflush(stdout);
		}
		sleep_ms(10);
	}
	return 0;
}
