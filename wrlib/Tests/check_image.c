/*
 *  check_image - automated tests for libwraster image geometry helpers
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
 *  Run by `make check`. Builds small RImages directly so no Display or
 *  RContext is required, and checks the scale, sub-image, flip, rotate,
 *  tile, centre, HSV and alpha-flatten helpers that icon and theme
 *  loading depend on.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <config.h>
#include <wraster.h>
#include <cairo.h>

#include "check_common.h"

static unsigned char *pixel(RImage *img, int x, int y)
{
	int ch = (img->format == RRGBAFormat) ? 4 : 3;

	return img->data + (y * img->width + x) * ch;
}

static void put_rgb(RImage *img, int x, int y, int r, int g, int b)
{
	unsigned char *p = pixel(img, x, y);

	p[0] = r; p[1] = g; p[2] = b;
}

/* 2x2 RGB image with a distinct red value at every position so any
 * permutation is detectable: (0,0)=10 (1,0)=20 (0,1)=30 (1,1)=40 */
static RImage *make_marker_image(void)
{
	RImage *img = RCreateImage(2, 2, 0);

	put_rgb(img, 0, 0, 10, 0, 0);
	put_rgb(img, 1, 0, 20, 0, 0);
	put_rgb(img, 0, 1, 30, 0, 0);
	put_rgb(img, 1, 1, 40, 0, 0);
	return img;
}

static void test_create_limits(void)
{
	RImage *img;

	RErrorCode = RERR_NONE;
	CHECK(RCreateImage(0, 4, 0) == NULL);
	CHECK(RErrorCode == RERR_NOMEMORY);

	CHECK(RCreateImage(4, 0, 0) == NULL);
	CHECK(RCreateImage(20001, 1, 0) == NULL);
	CHECK(RCreateImage(1, 20001, 1) == NULL);

	img = RCreateImage(20000, 1, 0);
	CHECK(img != NULL);
	if (img)
		RReleaseImage(img);
}

static void test_clone_retain(void)
{
	RImage *img, *clone, *same;

	img = make_marker_image();
	CHECK(img->refCount == 1);

	clone = RCloneImage(img);
	CHECK(clone && clone != img);
	CHECK(clone->refCount == 1);
	CHECK(img->refCount == 1);
	CHECK(memcmp(clone->data, img->data, 2 * 2 * 3) == 0);

	same = RRetainImage(img);
	CHECK(same == img);
	CHECK(img->refCount == 2);
	RReleaseImage(img);
	CHECK(img->refCount == 1);

	/* RFlipImage with no flip flags returns a retained source */
	same = RFlipImage(img, 0);
	CHECK(same == img);
	CHECK(img->refCount == 2);
	RReleaseImage(same);

	RReleaseImage(clone);
	RReleaseImage(img);
}

static void test_subimage(void)
{
	RImage *src, *sub;
	int x, y;

	src = RCreateImage(8, 8, 1);
	for (y = 0; y < 8; y++)
		for (x = 0; x < 8; x++) {
			unsigned char *p = pixel(src, x, y);
			p[0] = x; p[1] = y; p[2] = 0; p[3] = 200;
		}

	sub = RGetSubImage(src, 2, 3, 4, 2);
	CHECK(sub && sub->width == 4 && sub->height == 2);
	CHECK(sub->format == RRGBAFormat);
	CHECK(pixel(sub, 0, 0)[0] == 2 && pixel(sub, 0, 0)[1] == 3);
	CHECK(pixel(sub, 3, 1)[0] == 5 && pixel(sub, 3, 1)[1] == 4);
	CHECK(pixel(sub, 0, 0)[3] == 200);
	RReleaseImage(sub);

	/* a request that overruns the source is clamped, not refused */
	sub = RGetSubImage(src, 6, 6, 10, 10);
	CHECK(sub && sub->width == 2 && sub->height == 2);
	CHECK(pixel(sub, 1, 1)[0] == 7 && pixel(sub, 1, 1)[1] == 7);
	RReleaseImage(sub);

	RReleaseImage(src);
}

static void test_scale(void)
{
	RImage *src, *out;

	src = RCreateImage(2, 2, 1);
	pixel(src, 0, 0)[0] = 50;  pixel(src, 0, 0)[3] = 200;
	pixel(src, 1, 0)[0] = 60;  pixel(src, 1, 0)[3] = 200;
	pixel(src, 0, 1)[0] = 70;  pixel(src, 0, 1)[3] = 200;
	pixel(src, 1, 1)[0] = 80;  pixel(src, 1, 1)[3] = 200;

	/* scaling to the same size yields a clone, not a shared reference */
	out = RScaleImage(src, 2, 2);
	CHECK(out && out != src && out->refCount == 1);
	CHECK(out->format == RRGBAFormat);
	CHECK(memcmp(out->data, src->data, 2 * 2 * 4) == 0);
	RReleaseImage(out);

	/* nearest-neighbour upscale, each quadrant copies its source pixel */
	out = RScaleImage(src, 4, 4);
	CHECK(out && out->width == 4 && out->height == 4);
	CHECK(out->format == RRGBAFormat);
	CHECK(pixel(out, 0, 0)[0] == 50 && pixel(out, 1, 1)[0] == 50);
	CHECK(pixel(out, 3, 0)[0] == 60);
	CHECK(pixel(out, 0, 3)[0] == 70);
	CHECK(pixel(out, 3, 3)[0] == 80);
	CHECK(pixel(out, 3, 3)[3] == 200);
	RReleaseImage(out);
	RReleaseImage(src);

	src = RCreateImage(4, 4, 0);
	pixel(src, 0, 0)[0] = 0;    pixel(src, 1, 0)[0] = 40;
	pixel(src, 2, 0)[0] = 80;   pixel(src, 3, 0)[0] = 80;
	pixel(src, 0, 1)[0] = 0;    pixel(src, 1, 1)[0] = 40;
	pixel(src, 2, 1)[0] = 80;   pixel(src, 3, 1)[0] = 80;
	pixel(src, 0, 2)[0] = 160;  pixel(src, 1, 2)[0] = 160;
	pixel(src, 2, 2)[0] = 240;  pixel(src, 3, 2)[0] = 240;
	pixel(src, 0, 3)[0] = 160;  pixel(src, 1, 3)[0] = 160;
	pixel(src, 2, 3)[0] = 240;  pixel(src, 3, 3)[0] = 240;
	out = RScaleImage(src, 2, 2);
	CHECK(out && out->width == 2 && out->height == 2);
	CHECK(pixel(out, 0, 0)[0] == 20 && pixel(out, 1, 0)[0] == 80);
	CHECK(pixel(out, 0, 1)[0] == 160 && pixel(out, 1, 1)[0] == 240);
	RReleaseImage(out);
	RReleaseImage(src);
	src = RCreateImage(2, 2, 1);
	pixel(src, 0, 0)[0] = 50;  pixel(src, 0, 0)[3] = 200;
	pixel(src, 1, 0)[0] = 60;  pixel(src, 1, 0)[3] = 200;
	pixel(src, 0, 1)[0] = 70;  pixel(src, 0, 1)[3] = 200;
	pixel(src, 1, 1)[0] = 80;  pixel(src, 1, 1)[3] = 200;

	/* RSmoothScaleImage preserves the source format and the alpha
	 * channel, which the previous Graphics Gems implementation
	 * dropped. */
	out = RSmoothScaleImage(src, 4, 4);
	CHECK(out && out->format == RRGBAFormat);
	CHECK(pixel(out, 0, 0)[3] == 200);
	CHECK(pixel(out, 3, 3)[3] == 200);
	RReleaseImage(out);

	/* a flat-colour source upscales to the same flat colour at every
	 * pixel regardless of filter (no overshoot, no edge bleed) */
	RReleaseImage(src);
	src = RCreateImage(4, 4, 0);
	memset(src->data, 90, 4 * 4 * 3);
	out = RSmoothScaleImage(src, 13, 7);
	CHECK(out && out->format == RRGBFormat);
	CHECK(pixel(out, 0, 0)[0] == 90 && pixel(out, 12, 6)[1] == 90);
	RReleaseImage(out);

	RReleaseImage(src);
}

static void test_flip(void)
{
	RImage *src, *out;

	src = make_marker_image();

	out = RFlipImage(src, RHorizontalFlip);
	CHECK(out && out != src && out->format == RRGBFormat);
	CHECK(pixel(out, 0, 0)[0] == 20 && pixel(out, 1, 0)[0] == 10);
	CHECK(pixel(out, 0, 1)[0] == 40 && pixel(out, 1, 1)[0] == 30);
	RReleaseImage(out);

	out = RFlipImage(src, RVerticalFlip);
	CHECK(out != NULL);
	CHECK(pixel(out, 0, 0)[0] == 30 && pixel(out, 1, 0)[0] == 40);
	CHECK(pixel(out, 0, 1)[0] == 10 && pixel(out, 1, 1)[0] == 20);
	RReleaseImage(out);

	out = RFlipImage(src, RHorizontalFlip | RVerticalFlip);
	CHECK(out != NULL);
	CHECK(pixel(out, 0, 0)[0] == 40 && pixel(out, 1, 1)[0] == 10);
	RReleaseImage(out);

	CHECK(RFlipImage(NULL, RHorizontalFlip) == NULL);

	RReleaseImage(src);
}

static void test_rotate(void)
{
	RImage *src, *out;

	src = make_marker_image();

	out = RRotateImage(src, 0.0F);
	CHECK(out && out != src);
	CHECK(memcmp(out->data, src->data, 2 * 2 * 3) == 0);
	RReleaseImage(out);

	/* 90 degrees clockwise: bottom-left becomes top-left */
	out = RRotateImage(src, 90.0F);
	CHECK(out && out->width == 2 && out->height == 2);
	CHECK(pixel(out, 0, 0)[0] == 30 && pixel(out, 1, 0)[0] == 10);
	CHECK(pixel(out, 0, 1)[0] == 40 && pixel(out, 1, 1)[0] == 20);
	RReleaseImage(out);

	out = RRotateImage(src, 180.0F);
	CHECK(out != NULL);
	CHECK(pixel(out, 0, 0)[0] == 40 && pixel(out, 1, 1)[0] == 10);
	RReleaseImage(out);

	RReleaseImage(src);

	/* non-square source, 90 degrees swaps width and height */
	src = RCreateImage(3, 1, 0);
	put_rgb(src, 0, 0, 1, 0, 0);
	put_rgb(src, 1, 0, 2, 0, 0);
	put_rgb(src, 2, 0, 3, 0, 0);
	out = RRotateImage(src, 90.0F);
	CHECK(out && out->width == 1 && out->height == 3);
	CHECK(pixel(out, 0, 0)[0] == 1);
	CHECK(pixel(out, 0, 2)[0] == 3);
	RReleaseImage(out);
	RReleaseImage(src);
}

static void test_tile(void)
{
	RImage *tile, *out;

	tile = make_marker_image();

	out = RMakeTiledImage(tile, 5, 3);
	CHECK(out && out->width == 5 && out->height == 3);
	CHECK(out->format == RRGBFormat);
	/* tile repeats with the source period */
	CHECK(pixel(out, 0, 0)[0] == 10 && pixel(out, 2, 0)[0] == 10);
	CHECK(pixel(out, 1, 0)[0] == 20 && pixel(out, 3, 0)[0] == 20);
	CHECK(pixel(out, 0, 2)[0] == 10 && pixel(out, 1, 2)[0] == 20);
	RReleaseImage(out);

	RReleaseImage(tile);
}

static void check_tile_matches(RImage *tile, unsigned int width, unsigned int height)
{
	RImage *out;
	int bpp = (tile->format == RRGBAFormat) ? 4 : 3;
	unsigned int x, y;
	int c;

	out = RMakeTiledImage(tile, width, height);
	CHECK(out != NULL);
	if (!out)
		return;
	CHECK(out->width == width && out->height == height);
	CHECK(out->data != NULL);
	for (y = 0; y < height; y++)
		for (x = 0; x < width; x++)
			for (c = 0; c < bpp; c++) {
				const unsigned char *src = tile->data +
				    ((y % tile->height) * tile->width + (x % tile->width)) * bpp + c;
				CHECK(out->data[(y * width + x) * bpp + c] == *src);
			}
	RReleaseImage(out);
}

static void test_tile_exact_bytes(void)
{
	RImage *rgb, *rgba;
	int x, y;

	/* 3x2 tile with distinct bytes everywhere, RGB and RGBA variants */
	rgb = RCreateImage(3, 2, 0);
	rgba = RCreateImage(3, 2, 1);
	for (y = 0; y < 2; y++)
		for (x = 0; x < 3; x++) {
			int v = y * 3 + x;

			put_rgb(rgb, x, y, v + 1, v + 30, v + 60);
			rgba->data[(y * 3 + x) * 4 + 0] = v + 1;
			rgba->data[(y * 3 + x) * 4 + 1] = v + 30;
			rgba->data[(y * 3 + x) * 4 + 2] = v + 60;
			rgba->data[(y * 3 + x) * 4 + 3] = 200 + v;
		}

	/* exact vertical period, multiple horizontal tiles */
	check_tile_matches(rgb, 6, 4);
	/* one partial vertical period (5 = 2*2 + 1 rows) */
	check_tile_matches(rgb, 7, 5);
	/* non-multiple width forces a cropped trailing tile */
	check_tile_matches(rgb, 7, 2);
	check_tile_matches(rgb, 4, 5);
	/* output smaller than the tile in one axis but bigger in the other */
	check_tile_matches(rgb, 1, 7);
	check_tile_matches(rgb, 8, 2);
	/* odd widths and heights with alpha */
	check_tile_matches(rgba, 6, 4);
	check_tile_matches(rgba, 7, 5);
	check_tile_matches(rgba, 4, 5);

	RReleaseImage(rgb);
	RReleaseImage(rgba);
}

static void test_center(void)
{
	RImage *src, *out;
	RColor bg;

	bg.red = 9; bg.green = 9; bg.blue = 9; bg.alpha = 255;

	src = make_marker_image();

	out = RMakeCenteredImage(src, 4, 4, &bg);
	CHECK(out && out->width == 4 && out->height == 4);
	CHECK(out->format == RRGBFormat);
	/* border filled with the background colour */
	CHECK(pixel(out, 0, 0)[0] == 9 && pixel(out, 3, 3)[0] == 9);
	/* the 2x2 source sits at offset (1,1) */
	CHECK(pixel(out, 1, 1)[0] == 10 && pixel(out, 2, 1)[0] == 20);
	CHECK(pixel(out, 1, 2)[0] == 30 && pixel(out, 2, 2)[0] == 40);
	RReleaseImage(out);

	RReleaseImage(src);
}

static void check_hsv(int r, int g, int b, int h, int s, int v)
{
	RColor rgb, back;
	RHSVColor hsv;

	rgb.red = r; rgb.green = g; rgb.blue = b; rgb.alpha = 0;
	RRGBtoHSV(&rgb, &hsv);
	CHECK(hsv.hue == h);
	CHECK(hsv.saturation == s);
	CHECK(hsv.value == v);

	RHSVtoRGB(&hsv, &back);
	CHECK(back.red == r && back.green == g && back.blue == b);
}

static void test_hsv(void)
{
	check_hsv(0, 0, 0, 0, 0, 0);
	check_hsv(255, 255, 255, 0, 0, 255);
	check_hsv(255, 0, 0, 0, 255, 255);
	check_hsv(0, 255, 0, 120, 255, 255);
	check_hsv(0, 0, 255, 240, 255, 255);
	check_hsv(255, 255, 0, 60, 255, 255);
}

static void test_combine_color(void)
{
	RImage *img;
	RColor bg;
	unsigned char *p;

	bg.red = 100; bg.green = 100; bg.blue = 100; bg.alpha = 255;

	/* RGB images have no alpha to flatten, so the call is a no-op */
	img = RCreateImage(1, 1, 0);
	put_rgb(img, 0, 0, 50, 60, 70);
	RCombineImageWithColor(img, &bg);
	CHECK(pixel(img, 0, 0)[0] == 50);
	CHECK(pixel(img, 0, 0)[1] == 60);
	CHECK(pixel(img, 0, 0)[2] == 70);
	RReleaseImage(img);

	img = RCreateImage(1, 2, 1);
	p = pixel(img, 0, 0);
	p[0] = 200; p[1] = 0; p[2] = 0; p[3] = 255;
	p = pixel(img, 0, 1);
	p[0] = 200; p[1] = 0; p[2] = 0; p[3] = 0;

	RCombineImageWithColor(img, &bg);

	p = pixel(img, 0, 0);
	CHECK(p[0] == 200 && p[1] == 0 && p[2] == 0);
	CHECK(p[3] == 255);
	p = pixel(img, 0, 1);
	CHECK(p[0] == 100 && p[1] == 100 && p[2] == 100);
	CHECK(p[3] == 255);

	RReleaseImage(img);
}

static void test_blend_endpoints(void)
{
	RImage *dst, *src;
	RColor over0 = { 0x12, 0x34, 0x56, 0 };
	RColor over1 = { 0x12, 0x34, 0x56, 255 };
	RColor white = { 0xff, 0xff, 0xff, 0xff };
	unsigned char *p;

	/* RPutPixel: alpha 0 must leave the destination untouched, alpha 255
	 * must replace it exactly. The /256 divisor that used to be here gave
	 * 0xfe for both 0xff*255/256 and 0x12*255/256+0xff*0/256. */
	dst = RCreateImage(2, 1, 1);
	RFillImage(dst, &white);
	RPutPixel(dst, 0, 0, &over0);
	RPutPixel(dst, 1, 0, &over1);
	p = pixel(dst, 0, 0);
	CHECK(p[0] == 0xff && p[1] == 0xff && p[2] == 0xff && p[3] == 0xff);
	p = pixel(dst, 1, 0);
	CHECK(p[0] == 0x12 && p[1] == 0x34 && p[2] == 0x56);
	RReleaseImage(dst);

	/* ROperatePixel(RNormalOperation) on an RGB image must not write past
	 * the blue byte into the next pixel's red */
	dst = RCreateImage(2, 1, 0);
	put_rgb(dst, 0, 0, 0xff, 0xff, 0xff);
	put_rgb(dst, 1, 0, 0x77, 0x88, 0x99);
	ROperatePixel(dst, RNormalOperation, 0, 0, &over0);
	p = pixel(dst, 1, 0);
	CHECK(p[0] == 0x77 && p[1] == 0x88 && p[2] == 0x99);
	RReleaseImage(dst);

	/* RCombineImages: alpha-255 src over RGB dst must copy exactly,
	 * alpha-0 src must leave dst untouched */
	dst = RCreateImage(2, 1, 0);
	put_rgb(dst, 0, 0, 0xff, 0xff, 0xff);
	put_rgb(dst, 1, 0, 0xff, 0xff, 0xff);
	src = RCreateImage(2, 1, 1);
	p = pixel(src, 0, 0);
	p[0] = 0x33; p[1] = 0x66; p[2] = 0x99; p[3] = 0xff;
	p = pixel(src, 1, 0);
	p[0] = 0x33; p[1] = 0x66; p[2] = 0x99; p[3] = 0x00;
	RCombineImages(dst, src);
	p = pixel(dst, 0, 0);
	CHECK(p[0] == 0x33 && p[1] == 0x66 && p[2] == 0x99);
	p = pixel(dst, 1, 0);
	CHECK(p[0] == 0xff && p[1] == 0xff && p[2] == 0xff);
	RReleaseImage(src);
	RReleaseImage(dst);
}

/* Scalar reference for RCombineAlpha with RGBA source and destination,
 * mirroring the original branchy loop, so the SSE2 path can be checked
 * byte-for-byte across odd widths and the full opacity range. */
static void ref_combine_alpha(unsigned char *dst, const unsigned char *src,
			      int width, int height, int opacity)
{
	int x, y, sa, da, t, alpha, ratio, inv;

	for (y = 0; y < height; y++) {
		for (x = 0; x < width; x++) {
			sa = src[3];
			if (opacity != 255) {
				t = sa * opacity + 0x80;
				sa = ((t >> 8) + t) >> 8;
			}
			da = dst[3];
			t = da * (255 - sa) + 0x80;
			alpha = sa + (((t >> 8) + t) >> 8);
			if (alpha == 0) {
				dst[3] = 0;
			} else if (sa == alpha) {
				dst[0] = src[0]; dst[1] = src[1];
				dst[2] = src[2]; dst[3] = alpha;
			} else if (sa == 0) {
				dst[3] = alpha;
			} else {
				ratio = (sa << 8) / alpha;
				inv = 256 - ratio;
				dst[0] = (dst[0] * inv + src[0] * ratio) >> 8;
				dst[1] = (dst[1] * inv + src[1] * ratio) >> 8;
				dst[2] = (dst[2] * inv + src[2] * ratio) >> 8;
				dst[3] = alpha;
			}
			src += 4; dst += 4;
		}
	}
}

static void fill_prand(RImage *img, unsigned int seed)
{
	unsigned char *p = img->data;
	unsigned int s = seed;
	int i, n;

	n = img->width * img->height * 4;
	for (i = 0; i < n; i++) {
		s = s * 1103515245u + 12345u;
		p[i] = (unsigned char)(s >> 16);
	}
	/* force a few alpha edge values into both source and dest rows */
	p[3] = 0; p[7] = 255; p[11] = 1; p[15] = 254;
}

static void test_combine_alpha_equiv(void)
{
	static const int ops[] = { 0, 1, 64, 128, 200, 254, 255 };
	RImage *src, *dst, *ref;
	int w, h, i, k, n, bad;

	w = 137; h = 91;
	src = RCreateImage(w, h, 1);
	dst = RCreateImage(w, h, 1);
	CHECK(src != NULL && dst != NULL);
	if (!src || !dst)
		return;
	n = w * h * 4;

	for (k = 0; k < (int)(sizeof(ops) / sizeof(ops[0])); k++) {
		fill_prand(src, 0x1234u + k);
		fill_prand(dst, 0xabcdu + k);
		ref = RCloneImage(dst);

		RCombineImagesWithOpaqueness(dst, src, ops[k]);
		ref_combine_alpha(ref->data, src->data, w, h, ops[k]);

		bad = 0;
		for (i = 0; i < n; i++) {
			if (dst->data[i] != ref->data[i]) {
				if (bad == 0)
					fprintf(stderr,
						"FAIL combine-alpha op=%d byte %d: got %d want %d\n",
						ops[k], i, dst->data[i], ref->data[i]);
				bad++;
			}
		}
		CHECK(bad == 0);
		RReleaseImage(ref);
	}

	/* odd row width below the 4-pixel vector stride exercises the
	 * scalar tail alone */
	RReleaseImage(src);
	RReleaseImage(dst);
	src = RCreateImage(3, 5, 1);
	dst = RCreateImage(3, 5, 1);
	fill_prand(src, 7);
	fill_prand(dst, 9);
	ref = RCloneImage(dst);
	RCombineImagesWithOpaqueness(dst, src, 173);
	ref_combine_alpha(ref->data, src->data, 3, 5, 173);
	CHECK(memcmp(dst->data, ref->data, 3 * 5 * 4) == 0);

	RReleaseImage(ref);
	RReleaseImage(src);
	RReleaseImage(dst);
}

static void test_copy_area(void)
{
	RImage *src, *dst;
	int x, y;

	src = RCreateImage(3, 2, 1);
	CHECK(src != NULL);
	if (!src)
		return;
	for (y = 0; y < 2; y++)
		for (x = 0; x < 3; x++) {
			unsigned char *p = pixel(src, x, y);

			p[0] = 10 + x + 10 * y;
			p[1] = 100;
			p[2] = 200;
			p[3] = 255;
		}

	dst = RCreateImage(4, 3, 0);
	CHECK(dst != NULL);
	if (!dst) {
		RReleaseImage(src);
		return;
	}

	RCopyArea(dst, src, 0, 0, 3, 2, 0, 0);
	CHECK(pixel(dst, 0, 0)[0] == 10 && pixel(dst, 2, 0)[0] == 12);
	CHECK(pixel(dst, 0, 1)[0] == 20 && pixel(dst, 2, 1)[0] == 22);
	CHECK(pixel(dst, 0, 1)[1] == 100 && pixel(dst, 2, 1)[2] == 200);
	memset(dst->data, 0, 4 * 3 * 3);

	RCopyArea(dst, src, 1, 0, 2, 2, 1, 1);
	CHECK(pixel(dst, 1, 1)[0] == 11 && pixel(dst, 2, 1)[0] == 12);
	CHECK(pixel(dst, 1, 2)[0] == 21 && pixel(dst, 2, 2)[0] == 22);
	CHECK(pixel(dst, 0, 0)[0] == 0 && pixel(dst, 3, 2)[0] == 0);
	memset(dst->data, 0, 4 * 3 * 3);

	RCopyArea(dst, src, 0, 0, 4, 4, 0, 0);
	CHECK(pixel(dst, 2, 1)[0] == 22);
	CHECK(pixel(dst, 3, 0)[0] == 0 && pixel(dst, 0, 2)[0] == 0);
	memset(dst->data, 0, 4 * 3 * 3);

	RCopyArea(dst, src, -1, 0, 2, 2, 0, 0);
	CHECK(pixel(dst, 0, 0)[0] == 0 && pixel(dst, 0, 1)[0] == 0);
	CHECK(pixel(dst, 1, 0)[0] == 10 && pixel(dst, 1, 1)[0] == 20);
	memset(dst->data, 0, 4 * 3 * 3);

	RCopyArea(dst, src, 0, 0, 2, 2, -1, 0);
	CHECK(pixel(dst, 0, 0)[0] == 11 && pixel(dst, 0, 1)[0] == 21);
	CHECK(pixel(dst, 1, 0)[0] == 0 && pixel(dst, 1, 1)[0] == 0);

	RReleaseImage(dst);
	RReleaseImage(src);
}

static void test_cairo_bridge(void)
{
	RImage *img;
	cairo_surface_t *s1, *s2;
	cairo_pattern_t *pat;
	RColor from, to;
	uint32_t *px;
	int stride, nstops;

	/* 2x1 RGBA: opaque red, half-alpha green */
	img = RCreateImage(2, 1, 1);
	img->data[0] = 0xff; img->data[1] = 0x00; img->data[2] = 0x00; img->data[3] = 0xff;
	img->data[4] = 0x00; img->data[5] = 0x80; img->data[6] = 0x00; img->data[7] = 0x80;

	s1 = RImageCairoSurface(img);
	CHECK(s1 != NULL);
	CHECK(cairo_image_surface_get_format(s1) == CAIRO_FORMAT_ARGB32);
	CHECK(cairo_image_surface_get_width(s1) == 2);
	CHECK(cairo_image_surface_get_height(s1) == 1);

	stride = cairo_image_surface_get_stride(s1);
	px = (uint32_t *)cairo_image_surface_get_data(s1);
	/* opaque red: unchanged */
	CHECK(px[0] == 0xffff0000u);
	/* half-alpha green: g premultiplied to 0x80*0x80/255 = 0x40 (rounded) */
	CHECK(px[1] == 0x80004000u);
	(void)stride;

	/* second call returns the cached surface */
	s2 = RImageCairoSurface(img);
	CHECK(s2 == s1);
	cairo_surface_destroy(s2);

	/* drop and re-read after mutation */
	img->data[0] = 0x00;
	RImageDropCairoSurface(img);
	s2 = RImageCairoSurface(img);
	CHECK(s2 != s1);
	px = (uint32_t *)cairo_image_surface_get_data(s2);
	CHECK(px[0] == 0xff000000u);
	cairo_surface_destroy(s2);

	cairo_surface_destroy(s1);
	CHECK(img->cairo_surface != NULL);
	RReleaseImage(img);

	/* RGB (no alpha) path */
	img = RCreateImage(1, 1, 0);
	img->data[0] = 0x11; img->data[1] = 0x22; img->data[2] = 0x33;
	s1 = RImageCairoSurface(img);
	px = (uint32_t *)cairo_image_surface_get_data(s1);
	CHECK(px[0] == 0xff112233u);
	cairo_surface_destroy(s1);
	RReleaseImage(img);

	/* two-stop horizontal gradient pattern */
	from.red = 0; from.green = 0; from.blue = 0; from.alpha = 255;
	to.red = 255; to.green = 255; to.blue = 255; to.alpha = 255;
	pat = RGradientCairoPattern(RHorizontalGradient, 100, 20, &from, &to);
	CHECK(pat != NULL);
	CHECK(cairo_pattern_get_type(pat) == CAIRO_PATTERN_TYPE_LINEAR);
	CHECK(cairo_pattern_get_color_stop_count(pat, &nstops) == CAIRO_STATUS_SUCCESS);
	CHECK(nstops == 2);
	cairo_pattern_destroy(pat);
}

int main(void)
{
	test_create_limits();
	test_clone_retain();
	test_subimage();
	test_scale();
	test_flip();
	test_rotate();
	test_tile();
	test_tile_exact_bytes();
	test_center();
	test_hsv();
	test_combine_color();
	test_blend_endpoints();
	test_combine_alpha_equiv();
	test_copy_area();
	test_cairo_bridge();

	return check_report("check_image");
}
