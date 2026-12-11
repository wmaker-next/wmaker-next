/*
 * Copyright (c) 2026 Window Maker Team
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License along
 * with this program; if not, see <https://www.gnu.org/licenses/>.
 */

#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <xcb/xcb.h>
#include <cairo-xcb.h>

#define WIDTH 640
#define HEIGHT 480
#define MAX_PIECES 256

static cairo_surface_t *tracked_surface;
static xcb_drawable_t tracked_drawable;
static xcb_rectangle_t pieces[MAX_PIECES];
static int piece_count;

cairo_surface_t *cairo_xcb_surface_create(xcb_connection_t *c, xcb_drawable_t drawable,
					  xcb_visualtype_t *visual, int width, int height)
{
	static cairo_surface_t *(*real_create)(xcb_connection_t *, xcb_drawable_t,
					       xcb_visualtype_t *, int, int);
	cairo_surface_t *surface;

	if (!real_create)
		real_create = dlsym(RTLD_NEXT, "cairo_xcb_surface_create");
	if (!real_create) {
		fprintf(stderr, "comp-kaboom: cannot find surface constructor\n");
		exit(1);
	}
	surface = real_create(c, drawable, visual, width, height);
	if (width == WIDTH && height == HEIGHT) {
		tracked_surface = surface;
		tracked_drawable = drawable;
		piece_count = 0;
	}
	return surface;
}

void cairo_rectangle(cairo_t *cr, double x, double y, double width, double height)
{
	static void (*real_rectangle)(cairo_t *, double, double, double, double);

	if (!real_rectangle)
		real_rectangle = dlsym(RTLD_NEXT, "cairo_rectangle");
	if (!real_rectangle) {
		fprintf(stderr, "comp-kaboom: cannot find rectangle function\n");
		exit(1);
	}
	if (cairo_get_target(cr) == tracked_surface && cairo_get_operator(cr) == CAIRO_OPERATOR_OVER
	    && width == 4 && height == 4) {
		if (piece_count >= MAX_PIECES) {
			fprintf(stderr, "comp-kaboom: too many pieces in one frame\n");
			exit(1);
		}
		pieces[piece_count++] = (xcb_rectangle_t){ x, y, width, height };
	}
	real_rectangle(cr, x, y, width, height);
}

static int pixels_match(xcb_connection_t *c, xcb_drawable_t drawable)
{
	xcb_get_image_reply_t *reply;
	unsigned char expected[WIDTH * HEIGHT] = { 0 };
	const unsigned char *data;
	uint32_t pixel;
	int i, x, y, ok = 1;

	for (i = 0; i < piece_count; i++) {
		for (y = pieces[i].y; y < pieces[i].y + pieces[i].height; y++)
			for (x = pieces[i].x; x < pieces[i].x + pieces[i].width; x++)
				if (x >= 0 && x < WIDTH && y >= 0 && y < HEIGHT)
					expected[y * WIDTH + x] = 1;
	}
	reply = xcb_get_image_reply(c, xcb_get_image(c, XCB_IMAGE_FORMAT_Z_PIXMAP,
						     drawable, 0, 0, WIDTH, HEIGHT, UINT32_MAX), NULL);
	if (!reply || reply->depth != 32 || xcb_get_image_data_length(reply) != WIDTH * HEIGHT * 4) {
		fprintf(stderr, "comp-kaboom: cannot read animation buffer\n");
		free(reply);
		exit(1);
	}
	data = xcb_get_image_data(reply);
	for (i = 0; i < WIDTH * HEIGHT; i++) {
		memcpy(&pixel, data + i * 4, sizeof(pixel));
		if ((pixel >> 24) != (expected[i] ? 255U : 0U)) {
			ok = 0;
			break;
		}
	}
	free(reply);
	piece_count = 0;
	return ok;
}

xcb_void_cookie_t xcb_copy_area(xcb_connection_t *c, xcb_drawable_t src,
				xcb_drawable_t dst, xcb_gcontext_t gc,
				int16_t sx, int16_t sy, int16_t dx, int16_t dy,
				uint16_t width, uint16_t height)
{
	static xcb_void_cookie_t (*real_copy)(xcb_connection_t *, xcb_drawable_t,
					       xcb_drawable_t, xcb_gcontext_t,
					       int16_t, int16_t, int16_t, int16_t,
					       uint16_t, uint16_t);
	static FILE *log;
	struct timespec ts;
	const char *path;
	int pixels_ok = -1;
	xcb_void_cookie_t cookie;

	if (!real_copy) {
		real_copy = dlsym(RTLD_NEXT, "xcb_copy_area");
		path = getenv("WM_KABOOM_TEST_COPY_LOG");
		log = path ? fopen(path, "a") : NULL;
		if (!real_copy || !log) {
			fprintf(stderr, "comp-kaboom: cannot initialize copy probe\n");
			exit(1);
		}
		setvbuf(log, NULL, _IOLBF, 0);
	}
	clock_gettime(CLOCK_MONOTONIC, &ts);
	cookie = real_copy(c, src, dst, gc, sx, sy, dx, dy, width, height);
	if (src == tracked_drawable)
		pixels_ok = pixels_match(c, dst);
	fprintf(log, "%u %u %d %d %d %d %u %u %lld %d\n",
		src, dst, sx, sy, dx, dy, width, height,
		(long long)ts.tv_sec * 1000000 + ts.tv_nsec / 1000, pixels_ok);
	return cookie;
}
