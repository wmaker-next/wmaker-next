/*
 *  check_save - automated encoder tests for libwraster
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
 *  Run by `make check`. Saves one image through RSaveTitledImage() as PNG
 *  and JPEG when the build enables those encoders, checks the container
 *  magic and the format probe, then decodes each file back through
 *  RLoadImage() and compares the dimensions and colour. This covers the
 *  screenshot writer path without needing an X server.
 */

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>

#include <config.h>
#include <wraster.h>
#include <WINGs/WUtil.h>

#include "check_common.h"
#include "imgformat.h"

/* The raster loaders only consult the context's attributes and depth
 * (PNG gamma), so a stack context keeps this test X-free. */
static char tmpdir[] = "/tmp/wrlib-save-XXXXXX";

#if defined(USE_PNG) || defined(USE_JPEG)
static unsigned char file_byte(const char *path, int offset)
{
	FILE *f = fopen(path, "rb");
	unsigned char b = 0;

	if (f) {
		size_t n = 0;

		if (fseek(f, offset, SEEK_SET) == 0)
			n = fread(&b, 1, 1, f);
		if (n != 1)
			b = 0;
		fclose(f);
	}
	return b;
}

static bool has_magic(const char *path, const unsigned char *magic,
		      size_t len)
{
	size_t i;

	for (i = 0; i < len; i++)
		if (file_byte(path, (int)i) != magic[i])
			return false;
	return true;
}

static void expect_roundtrip(RContext *context, const char *what,
			     RImage *original, const char *path,
			     const char *expected_format)
{
	static const unsigned char png_magic[] = { 0x89, 'P', 'N', 'G',
						   0x0d, 0x0a, 0x1a, 0x0a };
	static const unsigned char jpeg_magic[] = { 0xff, 0xd8, 0xff };
	RImage *decoded;
	int bpp;

	if (strcmp(expected_format, "PNG") == 0)
		CHECK(has_magic(path, png_magic, sizeof(png_magic)));
	else
		CHECK(has_magic(path, jpeg_magic, sizeof(jpeg_magic)));

	CHECK_STR(RGetImageFileFormat(path), expected_format);

	decoded = RLoadImage(context, path, 0);
	if (!decoded) {
		fprintf(stderr, "FAIL %s: RLoadImage returned NULL (%s)\n",
			what, RMessageForError(RErrorCode));
		check_failures++;
		return;
	}

	CHECK(decoded->width == (int)original->width);
	CHECK(decoded->height == (int)original->height);

	bpp = (decoded->format == RRGBAFormat) ? 4 : 3;
	/* JPEG is lossy, a flat colour must still land close to the source */
	CHECK(abs((int)decoded->data[0] - (int)original->data[0]) <= 12);
	CHECK(abs((int)decoded->data[1] - (int)original->data[1]) <= 12);
	CHECK(abs((int)decoded->data[2] - (int)original->data[2]) <= 12);
	CHECK(bpp == 3 || decoded->data[3] == 255);

	RReleaseImage(decoded);
}
#endif

#ifdef USE_PNG
static void test_png_alpha(RContext *context, const char *path)
{
	RImage *img;
	RImage *decoded;
	RImage *rgb;
	unsigned char *buf = NULL;
	size_t size = 0;

	img = RCreateImage(3, 1, 1);
	if (!img) {
		fprintf(stderr, "FAIL png alpha: RCreateImage returned NULL\n");
		check_failures++;
		return;
	}
	img->data[0] = 255; img->data[1] = 0; img->data[2] = 0; img->data[3] = 0;
	img->data[4] = 0; img->data[5] = 255; img->data[6] = 0; img->data[7] = 128;
	img->data[8] = 0; img->data[9] = 0; img->data[10] = 255; img->data[11] = 255;

	CHECK(RSaveTitledImage(img, path, "png", NULL) != 0);
	CHECK(file_byte(path, 25) == 6);

	decoded = RLoadImage(context, path, 0);
	if (!decoded) {
		fprintf(stderr, "FAIL png alpha: RLoadImage returned NULL (%s)\n",
			RMessageForError(RErrorCode));
		check_failures++;
	} else {
		CHECK(decoded->format == RRGBAFormat);
		CHECK(decoded->data[0] == 255 && decoded->data[3] == 0);
		CHECK(decoded->data[5] == 255 && decoded->data[7] == 128);
		CHECK(decoded->data[10] == 255 && decoded->data[11] == 255);
		RReleaseImage(decoded);
	}

	CHECK(RSaveRawImage(img, "PNG", &buf, &size) != 0);
	CHECK(size > 26 && buf[25] == 6);
	free(buf);
	buf = NULL;
	RReleaseImage(img);

	rgb = RCreateImage(1, 1, 0);
	CHECK(rgb != NULL);
	if (rgb) {
		CHECK(RSaveRawImage(rgb, "PNG", &buf, &size) != 0);
		CHECK(size > 26 && buf[25] == 2);
		free(buf);
		RReleaseImage(rgb);
	}
}
#endif

#ifdef USE_JPEG
static void test_jpeg_alpha_blend(RContext *context, const char *path)
{
	RImage *img;
	RImage *decoded;
	int x, y;

	img = RCreateImage(30, 10, 1);
	CHECK(img != NULL);
	if (!img)
		return;
	for (y = 0; y < 10; y++)
		for (x = 0; x < 30; x++) {
			unsigned char *p = img->data + (y * 30 + x) * 4;

			if (x < 10) {
				p[0] = 200; p[1] = 0; p[2] = 0; p[3] = 0;
			} else if (x < 20) {
				p[0] = 0; p[1] = 200; p[2] = 0; p[3] = 128;
			} else {
				p[0] = 0; p[1] = 0; p[2] = 200; p[3] = 255;
			}
		}

	CHECK(RSaveTitledImage(img, path, "jpg", NULL) != 0);
	decoded = RLoadImage(context, path, 0);
	CHECK(decoded != NULL);
	if (decoded) {
		unsigned char *p0 = decoded->data + (5 * decoded->width + 5) * 3;
		unsigned char *p1 = decoded->data + (5 * decoded->width + 15) * 3;
		unsigned char *p2 = decoded->data + (5 * decoded->width + 25) * 3;

		CHECK(abs((int)p0[0] - 255) <= 20 && abs((int)p0[1] - 255) <= 20 && abs((int)p0[2] - 255) <= 20);
		CHECK(abs((int)p1[0] - 127) <= 25 && abs((int)p1[1] - 227) <= 25 && abs((int)p1[2] - 127) <= 25);
		CHECK(abs((int)p2[0] - 0) <= 20 && abs((int)p2[1] - 0) <= 20 && abs((int)p2[2] - 200) <= 20);
		RReleaseImage(decoded);
	}
	RReleaseImage(img);
}

static void test_jpeg_huge_title(RImage *img, const char *path)
{
	char *title = malloc(70000);

	CHECK(title != NULL);
	if (!title)
		return;
	memset(title, 'a', 69999);
	title[69999] = '\0';
	CHECK(RSaveTitledImage(img, path, "jpg", title) != 0);
	free(title);
}
#endif

static void test_write_failures(RImage *img)
{
	int fd;
	char byte = 'x';

	fd = open("/dev/full", O_WRONLY);
	if (fd < 0 || write(fd, &byte, 1) == 1) {
		fprintf(stderr, "SKIP write-failure checks: /dev/full does not fail writes\n");
		if (fd >= 0)
			close(fd);
		return;
	}
	close(fd);
#ifdef USE_PNG
	CHECK(RSaveTitledImage(img, "/dev/full", "png", NULL) == 0);
#endif
#ifdef USE_JPEG
	CHECK(RSaveTitledImage(img, "/dev/full", "jpg", NULL) == 0);
#endif
	CHECK(RSaveTitledImage(img, "/dev/full", "XPM", NULL) == 0);
}

static void test_xpm_palette(RContext *context, const char *path, const char *bigpath)
{
	RImage *img;
	RImage *big;
	RImage *decoded;
	int i;

	img = RCreateImage(3, 2, 1);
	CHECK(img != NULL);
	if (!img)
		return;
	for (i = 0; i < 6; i++) {
		img->data[i * 4 + 0] = 10 + i;
		img->data[i * 4 + 1] = 50 + i;
		img->data[i * 4 + 2] = 90 + i;
		img->data[i * 4 + 3] = 255;
	}
	img->data[3] = 0;
	CHECK(RSaveTitledImage(img, path, "XPM", NULL) != 0);
	decoded = RLoadImage(context, path, 0);
	CHECK(decoded != NULL);
	if (decoded) {
		CHECK(decoded->data[3] == 0);
		CHECK(decoded->data[4] == 11 && decoded->data[5] == 51 && decoded->data[6] == 91 && decoded->data[7] == 255);
		CHECK(decoded->data[20] == 15 && decoded->data[21] == 55 && decoded->data[22] == 95);
		RReleaseImage(decoded);
	}
	RReleaseImage(img);

	big = RCreateImage(256, 256, 0);
	CHECK(big != NULL);
	if (!big)
		return;
	for (i = 0; i < 256 * 256; i++) {
		big->data[i * 3 + 0] = i & 255;
		big->data[i * 3 + 1] = (i >> 8) & 255;
		big->data[i * 3 + 2] = 0;
	}
	CHECK(RSaveTitledImage(big, path, "XPM", NULL) != 0);
	decoded = RLoadImage(context, path, 0);
	CHECK(decoded != NULL);
	if (decoded) {
		unsigned char *last = decoded->data + (255 * 256 + 255) * 3;

		CHECK(last[0] == 255 && last[1] == 255 && last[2] == 0);
		RReleaseImage(decoded);
	}
	RReleaseImage(big);

	big = RCreateImage(257, 257, 0);
	CHECK(big != NULL);
	if (!big)
		return;
	for (i = 0; i < 257 * 257; i++) {
		big->data[i * 3 + 0] = i & 255;
		big->data[i * 3 + 1] = (i >> 8) & 255;
		big->data[i * 3 + 2] = (i >> 16) & 255;
	}
	CHECK(RSaveTitledImage(big, bigpath, "XPM", NULL) == 0);
	CHECK(access(bigpath, F_OK) != 0);
	RReleaseImage(big);
}

int main(void)
{
	RImage *img;
	RContext context;
	RContextAttributes attrs;
	char png_path[256];
	char jpg_path[256];
	char alpha_path[256];
	char xpm_path[256];
	char palette_path[256];
	int encoded = 0;
	int i;

	if (!mkdtemp(tmpdir)) {
		perror("mkdtemp");
		return 2;
	}

	memset(&context, 0, sizeof(context));
	memset(&attrs, 0, sizeof(attrs));
	context.attribs = &attrs;
	context.depth = 24;

	img = RCreateImage(64, 48, 0);
	if (!img) {
		fprintf(stderr, "RCreateImage failed: %s\n",
			RMessageForError(RErrorCode));
		rmdir(tmpdir);
		return 2;
	}
	for (i = 0; i < img->width * img->height; i++) {
		img->data[3 * i + 0] = 37;
		img->data[3 * i + 1] = 120;
		img->data[3 * i + 2] = 205;
	}

	snprintf(png_path, sizeof(png_path), "%s/save.png", tmpdir);
	snprintf(jpg_path, sizeof(jpg_path), "%s/save.jpg", tmpdir);
	snprintf(alpha_path, sizeof(alpha_path), "%s/alpha.png", tmpdir);
	snprintf(xpm_path, sizeof(xpm_path), "%s/save.xpm", tmpdir);
	snprintf(palette_path, sizeof(palette_path), "%s/palette.xpm", tmpdir);

#ifdef USE_PNG
	CHECK(RSaveTitledImage(img, png_path, "png", "check_save") != 0);
	expect_roundtrip(&context, "PNG", img, png_path, "PNG");
	test_png_alpha(&context, alpha_path);
	encoded++;
#endif

#ifdef USE_JPEG
	CHECK(RSaveTitledImage(img, jpg_path, "jpg", "check_save") != 0);
	expect_roundtrip(&context, "JPEG", img, jpg_path, "JPEG");
	encoded++;
	test_jpeg_alpha_blend(&context, alpha_path);
	test_jpeg_huge_title(img, jpg_path);
#endif

	test_write_failures(img);
	test_xpm_palette(&context, xpm_path, palette_path);

	if (!encoded) {
		fprintf(stderr, "SKIP: neither PNG nor JPEG encoder is enabled\n");
		RReleaseImage(img);
		rmdir(tmpdir);
		return 77;
	}

	unlink(png_path);
	unlink(jpg_path);
	unlink(alpha_path);
	unlink(xpm_path);
	unlink(palette_path);
	RReleaseImage(img);
	rmdir(tmpdir);

	return check_report("wrlib save");
}
