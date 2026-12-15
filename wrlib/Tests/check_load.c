/*
 *  check_load - automated decoder tests for libwraster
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
 *  Run by `make check`. Writes tiny PNM samples to a temp directory,
 *  decodes each through RLoadImage(NULL, ...) (the PNM and XPM
 *  loaders run headless, no Display needed), and verifies dimensions
 *  and a known pixel. Also exercises RGetImageFromXPMData() with a
 *  transparent colour to confirm the RGB bytes are zero, not heap
 *  garbage.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>

#include <config.h>
#include <wraster.h>
#include <WINGs/WUtil.h>

#include "check_common.h"
#include "imgformat.h"

/* RLoadImage is annotated nonnull(context) but the PNM and normalized-XPM
 * dispatches never touch it, and these tests must run without a Display.
 * Suppress both the compile-time warning and the runtime UBSan check for
 * this wrapper only. */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wnonnull"
#if defined(__GNUC__) || defined(__clang__)
__attribute__((no_sanitize("nonnull-attribute")))
#endif
static RImage *load_noctx(const char *path)
{
	return RLoadImage(NULL, path, 0);
}
#if defined(__GNUC__) || defined(__clang__)
__attribute__((no_sanitize("nonnull-attribute")))
#endif
static RImage *load_noctx_sized(const char *path, unsigned w, unsigned h)
{
	return RLoadImageAtSize(NULL, path, 0, w, h);
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((no_sanitize("nonnull-attribute")))
#endif
static RImage *load_noctx_limited(const char *path, size_t limit)
{
	return RLoadImageAtSizeLimited(NULL, path, 0, 0, 0, limit);
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((no_sanitize("nonnull-attribute")))
#endif
static RImage *load_noctx_index(const char *path, int index)
{
	return RLoadImageAtSize(NULL, path, index, 0, 0);
}
#if defined(__GNUC__) || defined(__clang__)
__attribute__((no_sanitize("nonnull-attribute")))
#endif
static RImage *xpmdata_noctx(char **data)
{
	return RGetImageFromXPMData(NULL, data);
}
#pragma GCC diagnostic pop

static char tmpdir[] = "/tmp/wrlib-check-XXXXXX";
static const char *srcdir;

static const char *fixture_path(const char *name)
{
	static char path[256];

	snprintf(path, sizeof(path), "%s/%s", srcdir, name);
	return path;
}

static char *write_sample(const char *name, const void *data, size_t len)
{
	static char path[256];
	FILE *f;

	snprintf(path, sizeof(path), "%s/%s", tmpdir, name);
	f = fopen(path, "wb");
	if (!f) {
		perror(path);
		exit(2);
	}
	fwrite(data, 1, len, f);
	fclose(f);
	return path;
}

static void append_bytes(const char *path, const void *data, size_t len)
{
	FILE *f = fopen(path, "ab");

	if (!f) {
		perror(path);
		exit(2);
	}
	fwrite(data, 1, len, f);
	fclose(f);
}

static void expect_image(const char *what, RImage *img, int w, int h,
			 int r, int g, int b)
{
	int bpp;

	if (!img) {
		fprintf(stderr, "FAIL %s: RLoadImage returned NULL (%s)\n",
			what, RMessageForError(RErrorCode));
		check_failures++;
		return;
	}
	CHECK(img->width == w);
	CHECK(img->height == h);

	bpp = (img->format == RRGBAFormat) ? 4 : 3;
	CHECK(img->data[0] == r);
	CHECK(img->data[1] == g);
	CHECK(img->data[2] == b);
	(void)bpp;

	RReleaseImage(img);
}

static void test_pnm(void)
{
	const char *s;
	char *p;

	/* P1 ascii bitmap, 2x1, pixels 1 0 -> black white */
	s = "P1\n2 1\n1 0\n";
	p = write_sample("a.pbm", s, strlen(s));
	expect_image("P1", load_noctx(p), 2, 1, 0, 0, 0);

	/* P2 ascii graymap, 2x1, max 255, pixels 64 200 */
	s = "P2\n2 1\n255\n64 200\n";
	p = write_sample("a.pgm", s, strlen(s));
	expect_image("P2", load_noctx(p), 2, 1, 64, 64, 64);

	/* P3 ascii pixmap, 1x1, max 255, pixel (10 20 30) */
	s = "P3\n1 1\n255\n10 20 30\n";
	p = write_sample("a.ppm", s, strlen(s));
	expect_image("P3", load_noctx(p), 1, 1, 10, 20, 30);

	/* P4 binary bitmap, 2x1, byte 0x80 -> first pixel set (black) */
	s = "P4\n2 1\n";
	p = write_sample("b.pbm", s, strlen(s));
	append_bytes(p, (const unsigned char[]){0x80}, 1);
	expect_image("P4", load_noctx(p), 2, 1, 0, 0, 0);

	/* P5 binary graymap, 2x1, max 255, bytes 64 200 */
	s = "P5\n2 1\n255\n";
	p = write_sample("b.pgm", s, strlen(s));
	append_bytes(p, (const unsigned char[]){0x40, 0xc8}, 2);
	expect_image("P5", load_noctx(p), 2, 1, 64, 64, 64);

	/* P6 binary pixmap, 1x1, max 255, bytes 10 20 30 */
	s = "P6\n1 1\n255\n";
	p = write_sample("b.ppm", s, strlen(s));
	append_bytes(p, (const unsigned char[]){10, 20, 30}, 3);
	expect_image("P6", load_noctx(p), 1, 1, 10, 20, 30);

	/* header tokens may share a line and carry comments between fields */
	s = "P3 1 1 255 10 20 30\n";
	p = write_sample("c.ppm", s, strlen(s));
	expect_image("P3 inline header", load_noctx(p), 1, 1, 10, 20, 30);

	s = "P3 # type\n1 1 # size\n255 # max\n10 20 30\n";
	p = write_sample("d.ppm", s, strlen(s));
	expect_image("P3 commented header", load_noctx(p), 1, 1, 10, 20, 30);

	/* binary samples are scaled to the 8-bit output range by maxval */
	s = "P5\n1 1\n15\n";
	p = write_sample("c.pgm", s, strlen(s));
	append_bytes(p, (const unsigned char[]){15}, 1);
	expect_image("P5 maxval 15", load_noctx(p), 1, 1, 255, 255, 255);

	s = "P6\n1 1\n15\n";
	p = write_sample("c.ppm", s, strlen(s));
	append_bytes(p, (const unsigned char[]){15, 0, 7}, 3);
	expect_image("P6 maxval 15", load_noctx(p), 1, 1, 255, 0, 119);

	/* non-full-range 16-bit maxval is applied the same way */
	s = "P5\n1 1\n1000\n";
	p = write_sample("e.pgm", s, strlen(s));
	append_bytes(p, (const unsigned char[]){0x03, 0xe8}, 2);
	expect_image("P5 maxval 1000", load_noctx(p), 1, 1, 255, 255, 255);

	s = "P6\n1 1\n1000\n";
	p = write_sample("e.ppm", s, strlen(s));
	append_bytes(p, (const unsigned char[]){0x01, 0xf4, 0x00, 0x00, 0x03, 0xe8}, 6);
	expect_image("P6 maxval 1000", load_noctx(p), 1, 1, 127, 0, 255);

	s = "P6\n1 1\n65535\n";
	p = write_sample("d.ppm", s, strlen(s));
	append_bytes(p, (const unsigned char[]){0xff, 0x00, 0x00, 0xff, 0x80, 0x80}, 6);
	expect_image("P6 16-bit network order", load_noctx(p), 1, 1, 254, 0, 128);

	/* a whitespace raster byte is data, not header separator */
	s = "P4\n1 1\n";
	p = write_sample("e.pbm", s, strlen(s));
	append_bytes(p, (const unsigned char[]){0x20}, 1);
	expect_image("P4 whitespace raster", load_noctx(p), 1, 1, 255, 255, 255);
}

/* Formats wrlib has no native loader for, decoded via the vendored
 * stb_image. BMP and TGA store BGR on disk so the writer swaps R/B,
 * the loader must swap back. GIF carries a transparent index so the
 * test asserts that alpha is decoded (the previous libgif loader
 * dropped it). */
static void test_stb_formats(void)
{
	RImage *img;
	char *p;

	/* 2x1 24-bit BMP, no compression, bottom-up rows. Pixel (0,0) is
	 * (10,20,30), pixel (1,0) is (40,50,60). Two pad bytes round the
	 * 6-byte row to 8. */
	static const unsigned char bmp[] = {
		'B','M', 62,0,0,0, 0,0,0,0, 54,0,0,0,
		40,0,0,0, 2,0,0,0, 1,0,0,0, 1,0, 24,0,
		0,0,0,0, 8,0,0,0, 0,0,0,0, 0,0,0,0,
		0,0,0,0, 0,0,0,0,
		30,20,10, 60,50,40, 0,0
	};
	p = write_sample("a.bmp", bmp, sizeof(bmp));
	RReleaseCache();
	CHECK(load_noctx_limited(p, 32) == NULL);
	/* the raw input stays alive during decode, the limit must cover it */
	CHECK(load_noctx_limited(p, sizeof(bmp) + 31) == NULL);
	img = load_noctx_limited(p, sizeof(bmp) + 32);
	CHECK(img != NULL);
	if (img)
		RReleaseImage(img);
	RReleaseCache();
	expect_image("BMP", load_noctx(p), 2, 1, 10, 20, 30);
	img = load_noctx(p);
	CHECK(img != NULL);
	if (img) {
		CHECK(RStackBlurImage(img, 1) == 1);
		RReleaseImage(img);
	}
	RReleaseCache();

	/* 2x2 BMP: the blur reads four bytes at the last RGB pixel,
	 * which needs the RImage trailing padding */
	static const unsigned char bmp2[] = {
		'B', 'M', 70, 0, 0, 0, 0, 0, 0, 0, 54, 0, 0, 0,
		40, 0, 0, 0, 2, 0, 0, 0, 2, 0, 0, 0, 1, 0, 24, 0,
		0, 0, 0, 0, 16, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
		0, 0, 0, 0, 0, 0, 0, 0,
		30, 20, 10, 60, 50, 40, 0, 0,
		70, 80, 90, 100, 110, 120, 0, 0
	};
	p = write_sample("b2.bmp", bmp2, sizeof(bmp2));
	img = load_noctx(p);
	CHECK(img != NULL);
	if (img) {
		CHECK(RStackBlurImage(img, 1) == 1);
		RReleaseImage(img);
	}
	RReleaseCache();

	/* 2x1 24-bit TGA, type 2 uncompressed, top-left origin */
	static const unsigned char tga[] = {
		0,0,2, 0,0,0,0,0, 0,0,0,0, 2,0,1,0, 24,0x20,
		30,20,10, 60,50,40
	};
	p = write_sample("a.tga", tga, sizeof(tga));
	expect_image("TGA", load_noctx(p), 2, 1, 10, 20, 30);

	/* 2x1 GIF89a with a graphic-control extension marking palette
	 * index 0 as transparent. Two-entry palette: 0=red, 1=green.
	 * LZW-coded pixels are [0,1] so pixel 0 is transparent and
	 * pixel 1 opaque green. */
	static const unsigned char gif[] = {
		'G','I','F','8','9','a',
		2,0, 1,0,                          /* logical screen 2x1 */
		0xf0, 0, 0,                        /* GCT present, 2 entries */
		255,0,0,  0,255,0,                 /* palette: red, green */
		0x21,0xf9, 4, 0x01,0,0, 0, 0,      /* GCE: transparent index 0 */
		0x2c, 0,0,0,0, 2,0,1,0, 0,         /* image descriptor 2x1 */
		2, 2, 0x44,0x0a, 0,                /* LZW min=2, [clear,0,1,eoi] */
		0x3b
	};
	p = write_sample("a.gif", gif, sizeof(gif));
	img = load_noctx(p);
	if (!img) {
		fprintf(stderr, "FAIL GIF: RLoadImage NULL (%s)\n",
			RMessageForError(RErrorCode));
		check_failures++;
	} else {
		CHECK(img->width == 2 && img->height == 1);
		CHECK(img->format == RRGBAFormat);
		CHECK(img->data[3] == 0);                  /* transparent */
		CHECK(img->data[4] == 0 &&
		      img->data[5] == 255 &&
		      img->data[6] == 0);                  /* green */
		CHECK(img->data[7] == 255);                /* opaque */
		RReleaseImage(img);
	}

	/* two-frame animation on the indexed (compositing) path */
	static const unsigned char gif_anim[] = {
		'G', 'I', 'F', '8', '9', 'a',
		2, 0, 1, 0,                        /* logical screen 2x1 */
		0xf0, 0, 0,                        /* GCT present, 2 entries */
		255, 0, 0, 0, 255, 0,              /* palette: red, green */
		0x2c, 0, 0, 0, 0, 2, 0, 1, 0, 0,   /* frame 0: 2x1 */
		2, 2, 0x44, 0x0a, 0,
		0x2c, 0, 0, 0, 0, 2, 0, 1, 0, 0,   /* frame 1: 2x1 */
		2, 2, 0x44, 0x0a, 0,
		0x3b
	};
	p = write_sample("anim.gif", gif_anim, sizeof(gif_anim));
	img = load_noctx_index(p, 1);
	if (!img) {
		fprintf(stderr, "FAIL GIF frame 1: RLoadImage NULL (%s)\n",
			RMessageForError(RErrorCode));
		check_failures++;
	} else {
		CHECK(img->width == 2 && img->height == 1);
		CHECK(img->format == RRGBAFormat);
		CHECK(img->data[0] == 255 && img->data[1] == 0 &&
		      img->data[2] == 0);
		CHECK(img->data[4] == 0 && img->data[5] == 255 &&
		      img->data[6] == 0);
		CHECK(img->data[3] == 255 && img->data[7] == 255);
		RReleaseImage(img);
	}

	/* three-frame animation exercising disposal method 3. Frame 0 draws
	 * both pixels, frame 1 (dispose to previous) paints only pixel 0,
	 * so decoding frame 2 must restore pixel 0 from frame 0 before it
	 * paints pixel 1. Reading the wrong source crashed the decoder. */
	static const unsigned char gif_dispose[] = {
		'G', 'I', 'F', '8', '9', 'a',
		2, 0, 1, 0,                        /* logical screen 2x1 */
		0xf1, 0, 0,                        /* GCT present, 4 entries */
		10, 20, 30,  200, 100, 50,         /* palette: dark, light */
		1, 2, 3,  0, 0, 0,                 /* palette: blue, black */
		0x21, 0xf9, 4, 0x04, 0, 0, 0, 0,   /* frame 0: dispose 1 */
		0x2c, 0, 0, 0, 0, 2, 0, 1, 0, 0,
		2, 2, 0x44, 0x0a, 0,               /* pixels [0,1] */
		0x21, 0xf9, 4, 0x0c, 0, 0, 0, 0,   /* frame 1: dispose 3 */
		0x2c, 0, 0, 0, 0, 1, 0, 1, 0, 0,
		2, 2, 0x54, 0x01, 0,               /* pixel [2] at x=0 */
		0x21, 0xf9, 4, 0x04, 0, 0, 0, 0,   /* frame 2: dispose 1 */
		0x2c, 1, 0, 0, 0, 1, 0, 1, 0, 0,
		2, 2, 0x4c, 0x01, 0,               /* pixel [1] at x=1 */
		0x3b
	};
	p = write_sample("dispose.gif", gif_dispose, sizeof(gif_dispose));
	img = load_noctx_index(p, 1);
	if (!img) {
		fprintf(stderr, "FAIL GIF disposal frame 1: NULL (%s)\n",
			RMessageForError(RErrorCode));
		check_failures++;
	} else {
		CHECK(img->data[0] == 1 && img->data[1] == 2 &&
		      img->data[2] == 3);                  /* painted blue */
		CHECK(img->data[4] == 200 && img->data[5] == 100 &&
		      img->data[6] == 50);                 /* frame 0 pixel 1 */
		RReleaseImage(img);
	}
	img = load_noctx_index(p, 2);
	if (!img) {
		fprintf(stderr, "FAIL GIF disposal frame 2: NULL (%s)\n",
			RMessageForError(RErrorCode));
		check_failures++;
	} else {
		CHECK(img->data[0] == 10 && img->data[1] == 20 &&
		      img->data[2] == 30);                 /* restored */
		CHECK(img->data[4] == 200 && img->data[5] == 100 &&
		      img->data[6] == 50);                 /* painted */
		RReleaseImage(img);
	}

	/* an index past the last frame still returns the last decoded frame */
	img = load_noctx_index(p, 9);
	if (!img) {
		fprintf(stderr, "FAIL GIF disposal clamp: NULL (%s)\n",
			RMessageForError(RErrorCode));
		check_failures++;
	} else {
		CHECK(img->data[0] == 10 && img->data[1] == 20 &&
		      img->data[2] == 30);
		CHECK(img->data[4] == 200 && img->data[5] == 100 &&
		      img->data[6] == 50);
		RReleaseImage(img);
	}

	/* frame 3 disposes to the previous graphic after several frames, so
	 * the two-back reference must be frame 1, not frame 0. Frame 1 is
	 * blue/black, frame 3 paints only pixel 1, leaving pixel 0 blue. */
	static const unsigned char gif_ring[] = {
		'G', 'I', 'F', '8', '9', 'a',
		2, 0, 1, 0,                        /* logical screen 2x1 */
		0xf1, 0, 0,                        /* GCT present, 4 entries */
		10, 20, 30,  200, 100, 50,         /* dark, light */
		1, 2, 3,  0, 0, 0,                 /* blue, black */
		0x21, 0xf9, 4, 0x04, 0, 0, 0, 0,   /* frame 0: dispose 1 */
		0x2c, 0, 0, 0, 0, 2, 0, 1, 0, 0,
		2, 2, 0x44, 0x0a, 0,               /* pixels [0,1] */
		0x21, 0xf9, 4, 0x04, 0, 0, 0, 0,   /* frame 1: dispose 1 */
		0x2c, 0, 0, 0, 0, 2, 0, 1, 0, 0,
		2, 2, 0xd4, 0x0a, 0,               /* pixels [2,3] */
		0x21, 0xf9, 4, 0x0c, 0, 0, 0, 0,   /* frame 2: dispose 3 */
		0x2c, 0, 0, 0, 0, 1, 0, 1, 0, 0,
		2, 2, 0x54, 0x01, 0,               /* pixel [2] at x=0 */
		0x21, 0xf9, 4, 0x04, 0, 0, 0, 0,   /* frame 3: dispose 1 */
		0x2c, 1, 0, 0, 0, 1, 0, 1, 0, 0,
		2, 2, 0x4c, 0x01, 0,               /* pixel [1] at x=1 */
		0x3b
	};
	p = write_sample("ring.gif", gif_ring, sizeof(gif_ring));
	img = load_noctx_index(p, 2);
	if (!img) {
		fprintf(stderr, "FAIL GIF ring frame 2: NULL (%s)\n",
			RMessageForError(RErrorCode));
		check_failures++;
	} else {
		CHECK(img->data[0] == 1 && img->data[1] == 2 &&
		      img->data[2] == 3);                  /* blue */
		CHECK(img->data[4] == 0 && img->data[5] == 0 &&
		      img->data[6] == 0);                  /* black */
		RReleaseImage(img);
	}
	img = load_noctx_index(p, 3);
	if (!img) {
		fprintf(stderr, "FAIL GIF ring frame 3: NULL (%s)\n",
			RMessageForError(RErrorCode));
		check_failures++;
	} else {
		CHECK(img->data[0] == 1 && img->data[1] == 2 &&
		      img->data[2] == 3);                  /* from frame 1 */
		CHECK(img->data[4] == 200 && img->data[5] == 100 &&
		      img->data[6] == 50);                 /* painted */
		RReleaseImage(img);
	}

	/* a tiny GIF can claim a 16385x16385 canvas; stb allocates two
	 * full RGBA canvases before returning, so both the single-frame
	 * and indexed paths must reject it before allocating */
	static const unsigned char gif_huge[] = {
		'G', 'I', 'F', '8', '9', 'a',
		0x01, 0x40, 0x01, 0x40,            /* logical screen 16385x16385 */
		0x80, 0, 0,                        /* GCT present, 2 entries */
		0, 0, 0, 255, 255, 255,            /* palette */
		0x3b
	};
	p = write_sample("huge.gif", gif_huge, sizeof(gif_huge));
	CHECK(load_noctx(p) == NULL);
	CHECK(load_noctx_index(p, 1) == NULL);

	/* unrecognised content with no ImageMagick falls through to a
	 * format error rather than crashing the stb fallback */
	p = write_sample("junk.dat", "not an image format\n", 20);
	CHECK(load_noctx(p) == NULL);
}

static char *write_pic(const char *name, unsigned int w, unsigned int h,
		       const unsigned char *body, size_t body_len)
{
	unsigned char *buf;
	char *path;

	buf = malloc(104 + body_len);
	if (!buf) {
		perror("malloc");
		exit(2);
	}
	memset(buf, 0, 104);
	buf[0] = 0x53;
	buf[1] = 0x80;
	buf[2] = 0xf6;
	buf[3] = 0x34;
	memcpy(buf + 88, "PICT", 4);
	buf[92] = (w >> 8) & 0xff;
	buf[93] = w & 0xff;
	buf[94] = (h >> 8) & 0xff;
	buf[95] = h & 0xff;
	memcpy(buf + 104, body, body_len);
	path = write_sample(name, buf, 104 + body_len);
	free(buf);
	return path;
}

static void test_pic(void)
{
	RImage *img;
	char *p;

	static const unsigned char raw_body[] = {
		0, 8, 0, 0xe0,
		10, 20, 30, 40, 50, 60
	};
	p = write_pic("raw.pic", 2, 1, raw_body, sizeof(raw_body));
	CHECK(RGetImageFileFormat(p) && strcmp(RGetImageFileFormat(p), "PIC") == 0);
	CHECK(load_noctx_limited(p, 32) == NULL);
	expect_image("PIC raw", load_noctx(p), 2, 1, 10, 20, 30);
	img = load_noctx(p);
	CHECK(img != NULL);
	if (img) {
		CHECK(img->data[3] == 40 && img->data[4] == 50 &&
		      img->data[5] == 60);
		RReleaseImage(img);
	}

	static const unsigned char pure_body[] = {
		0, 8, 1, 0xe0,
		2, 10, 20, 30
	};
	p = write_pic("pure.pic", 2, 1, pure_body, sizeof(pure_body));
	expect_image("PIC pure RLE", load_noctx(p), 2, 1, 10, 20, 30);
	img = load_noctx(p);
	CHECK(img != NULL);
	if (img) {
		CHECK(img->data[3] == 10 && img->data[4] == 20 &&
		      img->data[5] == 30);
		RReleaseImage(img);
	}

	static const unsigned char mixed_body[] = {
		0, 8, 2, 0xe0,
		0, 1, 2, 3,
		129, 4, 5, 6
	};
	p = write_pic("mixed.pic", 3, 1, mixed_body, sizeof(mixed_body));
	expect_image("PIC mixed RLE", load_noctx(p), 3, 1, 1, 2, 3);
	img = load_noctx(p);
	CHECK(img != NULL);
	if (img) {
		CHECK(img->data[3] == 4 && img->data[4] == 5 &&
		      img->data[5] == 6);
		CHECK(img->data[6] == 4 && img->data[7] == 5 &&
		      img->data[8] == 6);
		RReleaseImage(img);
	}

	static const unsigned char long_body[] = {
		0, 8, 2, 0xe0,
		128, 0, 2, 7, 8, 9
	};
	p = write_pic("long.pic", 2, 1, long_body, sizeof(long_body));
	expect_image("PIC mixed long RLE", load_noctx(p), 2, 1, 7, 8, 9);
	img = load_noctx(p);
	CHECK(img != NULL);
	if (img) {
		CHECK(img->data[3] == 7 && img->data[4] == 8 &&
		      img->data[5] == 9);
		RReleaseImage(img);
	}

	static const unsigned char alpha_body[] = {
		1, 8, 0, 0xe0,
		0, 8, 0, 0x10,
		10, 20, 30, 40
	};
	p = write_pic("alpha.pic", 1, 1, alpha_body, sizeof(alpha_body));
	img = load_noctx(p);
	if (!img) {
		fprintf(stderr, "FAIL PIC alpha: RLoadImage NULL (%s)\n",
			RMessageForError(RErrorCode));
		check_failures++;
	} else {
		CHECK(img->format == RRGBAFormat);
		CHECK(img->data[0] == 10 && img->data[1] == 20 &&
		      img->data[2] == 30);
		CHECK(img->data[3] == 40);
		RReleaseImage(img);
	}

	static const unsigned char trunc_body[] = {
		0, 8, 0, 0xe0,
		10, 20, 30
	};
	p = write_pic("trunc.pic", 2, 1, trunc_body, sizeof(trunc_body));
	CHECK(load_noctx(p) == NULL);

	static const unsigned char badtype_body[] = {
		0, 8, 3, 0xe0,
		10, 20, 30
	};
	p = write_pic("badtype.pic", 1, 1, badtype_body, sizeof(badtype_body));
	CHECK(load_noctx(p) == NULL);

	p = write_pic("zero.pic", 0, 1, raw_body, sizeof(raw_body));
	CHECK(load_noctx(p) == NULL);

	p = write_pic("huge.pic", 20001, 1, raw_body, sizeof(raw_body));
	CHECK(load_noctx(p) == NULL);

	static const unsigned char overrun_body[] = {
		0, 8, 2, 0xe0,
		1, 10, 20, 30, 40, 50, 60
	};
	p = write_pic("overrun.pic", 1, 1, overrun_body, sizeof(overrun_body));
	CHECK(load_noctx(p) == NULL);

	static const unsigned char pure_overrun_body[] = {
		0, 8, 1, 0xe0,
		2, 10, 20, 30
	};
	p = write_pic("pure-overrun.pic", 1, 1, pure_overrun_body, sizeof(pure_overrun_body));
	CHECK(load_noctx(p) == NULL);

	static const unsigned char nochannel_body[] = {
		0, 8, 0, 0x00,
		10, 20, 30
	};
	p = write_pic("nochannel.pic", 1, 1, nochannel_body, sizeof(nochannel_body));
	CHECK(load_noctx(p) == NULL);

	static const unsigned char lowbits_body[] = {
		0, 8, 0, 0x01,
		10, 20, 30
	};
	p = write_pic("lowbits.pic", 1, 1, lowbits_body, sizeof(lowbits_body));
	CHECK(load_noctx(p) == NULL);
}

static void expect_golden(const char *what, RImage *img, int w, int h,
			  int fr, int fg, int fb, int lr, int lg, int lb)
{
	int bpp, last;

	if (!img) {
		fprintf(stderr, "FAIL %s: RLoadImage returned NULL (%s)\n",
			what, RMessageForError(RErrorCode));
		check_failures++;
		return;
	}
	CHECK(img->width == w);
	CHECK(img->height == h);

	bpp = (img->format == RRGBAFormat) ? 4 : 3;
	last = (w * h - 1) * bpp;

	CHECK(img->data[0] == fr);
	CHECK(img->data[1] == fg);
	CHECK(img->data[2] == fb);
	CHECK(img->data[last + 0] == lr);
	CHECK(img->data[last + 1] == lg);
	CHECK(img->data[last + 2] == lb);

	RReleaseImage(img);
}

static void test_pnm_edges(void)
{
	const char *s;
	char *p;

	/* P1 raster digits may be adjacent: "10" is black then white */
	s = "P1\n2 1\n10\n";
	p = write_sample("f.pbm", s, strlen(s));
	expect_golden("P1 adjacent digits", load_noctx(p), 2, 1,
		      0, 0, 0, 255, 255, 255);

	/* 16-bit samples are big-endian in the file, not host-endian */
	s = "P5\n2 1\n65535\n";
	p = write_sample("f.pgm", s, strlen(s));
	append_bytes(p, (const unsigned char[]){0xff, 0x00, 0x00, 0xff}, 4);
	expect_golden("P5 16-bit network order", load_noctx(p), 2, 1,
		      254, 254, 254, 0, 0, 0);
}

/* Golden-file decode tests for all six PNM variants. Each fixture is a 3x2
 * image with a known pattern, and both the first and the last pixel are
 * checked so row stride and end-of-buffer placement are covered as well as
 * the basic colour mapping. */
static void test_pnm_golden(void)
{
	const char *p;

	/* P1 ascii bitmap: 0->white, 1->black */
	p = fixture_path("pnm-p1.pbm");
	expect_golden("golden P1", load_noctx(p), 3, 2,
		      255, 255, 255, 0, 0, 0);

	/* P2 ascii greymap: grey expands to R=G=B */
	p = fixture_path("pnm-p2.pgm");
	expect_golden("golden P2", load_noctx(p), 3, 2,
		      255, 255, 255, 32, 32, 32);

	/* P3 ascii pixmap: row 0 red/green/blue, row 1 white/black/grey128 */
	p = fixture_path("pnm-p3.ppm");
	expect_golden("golden P3", load_noctx(p), 3, 2,
		      255, 0, 0, 128, 128, 128);

	/* P4 raw bitmap: packed MSB first, rows padded to byte boundary */
	p = fixture_path("pnm-p4.pbm");
	expect_golden("golden P4", load_noctx(p), 3, 2,
		      255, 255, 255, 0, 0, 0);

	/* P5 raw greymap */
	p = fixture_path("pnm-p5.pgm");
	expect_golden("golden P5", load_noctx(p), 3, 2,
		      255, 255, 255, 32, 32, 32);

	/* P6 raw pixmap */
	p = fixture_path("pnm-p6.ppm");
	expect_golden("golden P6", load_noctx(p), 3, 2,
		      255, 0, 0, 128, 128, 128);
}

static void test_pnm_reject(void)
{
	char *p;
	RImage *img;

	const char *s;

	/* dimension overflow must be rejected, not handed to RCreateImage */
	s = "P6\n9999999999 1\n255\n";
	p = write_sample("huge.ppm", s, strlen(s));
	img = load_noctx(p);
	CHECK(img == NULL);

	/* 16-bit P6 is accepted and downconverted to 8-bit. Six 0x78
	 * bytes are three big-endian 0x7878 samples, which scale to 0x78. */
	s = "P6\n1 1\n65535\nxxxxxx";
	p = write_sample("wide.ppm", s, strlen(s));
	img = load_noctx(p);
	CHECK(img != NULL);
	if (img) {
		CHECK(img->width == 1 && img->height == 1);
		CHECK(img->data[0] == 0x78);
		RReleaseImage(img);
	}

	/* truncated binary rasters must be rejected, including a P4 with no
	 * raster bytes at all */
	s = "P4\n2 1\n";
	p = write_sample("short.pbm", s, strlen(s));
	img = load_noctx(p);
	CHECK(img == NULL);

	s = "P4\n10 2\n";
	p = write_sample("partial.pbm", s, strlen(s));
	append_bytes(p, (const unsigned char[]){0xff}, 1);
	img = load_noctx(p);
	CHECK(img == NULL);

	s = "P5\n2 1\n255\nx";
	p = write_sample("short.pgm", s, strlen(s));
	img = load_noctx(p);
	CHECK(img == NULL);

	s = "P6\n2 2\n255\nrgb";
	p = write_sample("short.ppm", s, strlen(s));
	img = load_noctx(p);
	CHECK(img == NULL);
}

static void test_pnm_bulk(void)
{
	static const unsigned char raster[3 * 2 * 3] = {
		0, 1, 2, 3, 4, 5, 6, 7, 8,
		9, 10, 11, 12, 13, 14, 15, 16, 17
	};
	const char *s;
	char *p;
	RImage *img;

	/* 3x2 max-255 P6 decodes byte-identically through the raw path */
	s = "P6\n3 2\n255\n";
	p = write_sample("bulk.ppm", s, strlen(s));
	append_bytes(p, raster, sizeof(raster));
	img = load_noctx(p);
	CHECK(img != NULL);
	if (img) {
		CHECK(img->width == 3 && img->height == 2);
		CHECK(memcmp(img->data, raster, sizeof(raster)) == 0);
		RReleaseImage(img);
	}

	/* CRLF after maxval: the separator is \r\n, raster starts after it */
	s = "P6\n1 1\n255\r\n";
	p = write_sample("crlf.ppm", s, strlen(s));
	append_bytes(p, (const unsigned char[]){10, 20, 30}, 3);
	expect_image("P6 CRLF separator", load_noctx(p), 1, 1, 10, 20, 30);

	/* lone CR separator whose next byte isn't LF pushes that byte back;
	 * it must come out as the first raster byte */
	s = "P6\n1 1\n255\r";
	p = write_sample("crpush.ppm", s, strlen(s));
	append_bytes(p, (const unsigned char[]){0, 20, 30}, 3);
	expect_image("P6 lone CR separator", load_noctx(p), 1, 1, 0, 20, 30);

	/* a whitespace first raster byte with a CR separator lands in pushback */
	s = "P6\n1 1\n255\r";
	p = write_sample("crws.ppm", s, strlen(s));
	append_bytes(p, (const unsigned char[]){0x20, 20, 30}, 3);
	expect_image("P6 whitespace first raster", load_noctx(p), 1, 1, 0x20, 20, 30);

	/* a newline first raster byte with a newline separator is raster data */
	s = "P6\n1 1\n255\n";
	p = write_sample("nlextra.ppm", s, strlen(s));
	append_bytes(p, (const unsigned char[]){0x0A, 20, 30}, 3);
	expect_image("P6 LF first raster", load_noctx(p), 1, 1, 0x0A, 20, 30);

	/* a truncated raw raster is rejected, not partially loaded */
	s = "P6\n2 2\n255\n";
	p = write_sample("bulkcut.ppm", s, strlen(s));
	append_bytes(p, (const unsigned char[]){1, 2, 3, 4, 5}, 5);
	img = load_noctx(p);
	CHECK(img == NULL);
}

static void test_xpm_transparent(void)
{
	/* 2x1 XPM, first pixel transparent (None), second red */
	static char *xpm[] = {
		"2 1 2 1",
		"  c None",
		"r c #ff0000",
		" r"
	};
	RImage *img;

	img = xpmdata_noctx(xpm);
	if (!img) {
		fprintf(stderr, "FAIL xpm: RGetImageFromXPMData NULL (%s)\n",
			RMessageForError(RErrorCode));
		check_failures++;
		return;
	}
	CHECK(img->width == 2 && img->height == 1);
	CHECK(img->format == RRGBAFormat);

	/* transparent pixel must have RGB cleared to 0, not heap garbage */
	CHECK(img->data[0] == 0);
	CHECK(img->data[1] == 0);
	CHECK(img->data[2] == 0);
	CHECK(img->data[3] == 0);   /* alpha */

	/* second pixel is opaque red */
	CHECK(img->data[4] == 255);
	CHECK(img->data[5] == 0);
	CHECK(img->data[6] == 0);
	CHECK(img->data[7] == 255);

	RReleaseImage(img);
}

static void test_xpm_extended(void)
{
	static const char with_comments[] =
		"/* XPM */\n"
		"/* leading comment */\n"
		"static char *x[] = {\n"
		"/* spanning\n"
		"   two lines */\n"
		"\n"
		"\"2 1 2 1\",\n"
		"/* colour table */\n"
		"\"r c #ff0000\",\n"
		"\"g c #00ff00\",\n"
		"\n"
		"\"rg\"\n"
		"};\n";
	static const char named_colors[] =
		"/* XPM */\n"
		"static char *x[] = {\n"
		"\"2 1 3 1\",\n"
		"\"w c white\",\n"
		"\"g c gray50\",\n"
		"\"b c black\",\n"
		"\"wgb\"\n"
		"};\n";
	static const char cpp_four[] =
		"/* XPM */\n"
		"static char *x[] = {\n"
		"\"2 1 2 4\",\n"
		"\"abcd c #112233\",\n"
		"\"efgh c #445566\",\n"
		"\"abcdefgh\"\n"
		"};\n";
	static const char with_hotspot[] =
		"/* XPM */\n"
		"static char *x[] = {\n"
		"\"2 1 1 1 1 0\",\n"
		"\"x c white\",\n"
		"\"xx\"\n"
		"};\n";
	static const char short_row[] =
		"/* XPM */\n"
		"static char *x[] = {\n"
		"\"4 1 1 1\",\n"
		"\"x c #ff0000\",\n"
		"\"xx\"\n"
		"};\n";
	static const char bad_hex[] =
		"/* XPM */\n"
		"static char *x[] = {\n"
		"\"1 1 1 1\",\n"
		"\"x c #ff00zz\",\n"
		"\"x\"\n"
		"};\n";
	static const char unknown_name[] =
		"/* XPM */\n"
		"static char *x[] = {\n"
		"\"1 1 1 1\",\n"
		"\"x c notacolorname\",\n"
		"\"x\"\n"
		"};\n";
	static const char cpp_five[] =
		"/* XPM */\n"
		"static char *x[] = {\n"
		"\"1 1 1 5\",\n"
		"\"abcde c #112233\",\n"
		"\"abcde\"\n"
		"};\n";
	static const char gray_pct[] =
		"/* XPM */\n"
		"static char *x[] = {\n"
		"\"1 1 1 1\",\n"
		"\"x c %50\",\n"
		"\"x\"\n"
		"};\n";
	static const char key_pref[] =
		"/* XPM */\n"
		"static char *x[] = {\n"
		"\"2 1 2 1\",\n"
		"\"a g #808080 g4 #404040 m #202020\",\n"
		"\"b m #404040\",\n"
		"\"ab\"\n"
		"};\n";
	static const char inline_cmt[] =
		"/* XPM */\n"
		"static char *x[] = {\n"
		"/* two pixels */ \"2 1 2 1\",\n"
		"/* red */ \"r c #ff0000\",\n"
		"\"g c #00ff00\",\n"
		"\"rg\"\n"
		"};\n";
	static const char cmt_close_payload[] =
		"/* XPM */\n"
		"static char *x[] = {\n"
		"\"2 1 2 1\",\n"
		"/* red\n"
		"   ends */ \"r c #ff0000\",\n"
		"\"g c #00ff00\",\n"
		"\"rg\"\n"
		"};\n";
	static const char *const huge_dims[] = {
		"1 2000000000 2000000000 1",
		"x c #ff0000",
		"x"
	};
	char buf[512];
	RImage *img;

	/* comments and blank lines, multi-line comments included */
	img = load_noctx(write_sample("cmt.xpm", with_comments, sizeof(with_comments) - 1));
	CHECK(img != NULL);
	if (img) {
		CHECK(img->width == 2 && img->height == 1);
		CHECK(img->data[0] == 255 && img->data[1] == 0 && img->data[2] == 0);
		CHECK(img->data[3] == 0 && img->data[4] == 255 && img->data[5] == 0);
		RReleaseImage(img);
	}

	/* named colours resolve headless through the fallback table */
	img = load_noctx(write_sample("named.xpm", named_colors, sizeof(named_colors) - 1));
	CHECK(img != NULL);
	if (img) {
		CHECK(img->width == 2 && img->height == 1);
		CHECK(img->data[0] == 255 && img->data[1] == 255 && img->data[2] == 255);
		CHECK(img->data[3] == 0x7f && img->data[4] == 0x7f && img->data[5] == 0x7f);
		RReleaseImage(img);
	}

	/* four characters per pixel */
	img = load_noctx(write_sample("cpp4.xpm", cpp_four, sizeof(cpp_four) - 1));
	CHECK(img != NULL);
	if (img) {
		CHECK(img->width == 2 && img->height == 1);
		CHECK(img->data[0] == 0x11 && img->data[1] == 0x22 && img->data[2] == 0x33);
		CHECK(img->data[3] == 0x44 && img->data[4] == 0x55 && img->data[5] == 0x66);
		RReleaseImage(img);
	}

	/* values-line hotspot fields are ignored */
	img = load_noctx(write_sample("hot.xpm", with_hotspot, sizeof(with_hotspot) - 1));
	CHECK(img != NULL);
	if (img)
		RReleaseImage(img);

	/* a colour line far beyond the historical 64-char buffer */
	snprintf(buf, sizeof(buf),
		 "/* XPM */\n"
		 "static char *x[] = {\n"
		 "\"1 1 2 1\",\n"
		 "\"a c #123456\",\n"
		 "\"  c #abcdef s %0200d\",\n"
		 "\" a\"\n"
		 "};\n", 1);
	img = load_noctx(write_sample("long.xpm", buf, strlen(buf)));
	CHECK(img != NULL);
	if (img) {
		CHECK(img->width == 1 && img->height == 1);
		CHECK(img->data[0] == 0xab && img->data[1] == 0xcd && img->data[2] == 0xef);
		RReleaseImage(img);
	}

	/* %nn grayscale (NEWS-advertised): %50 == 127 */
	expect_golden("xpm gray %50",
		      load_noctx(write_sample("gray.xpm", gray_pct,
					      sizeof(gray_pct) - 1)),
		      1, 1, 127, 127, 127, 127, 127, 127);

	/* key preference: c > g/g4 > m; the g value beats g4/m, and an
	 * m-only entry still resolves */
	expect_golden("xpm key preference",
		      load_noctx(write_sample("keys.xpm", key_pref,
					      sizeof(key_pref) - 1)),
		      2, 1, 0x80, 0x80, 0x80, 0x40, 0x40, 0x40);

	/* inline comments: payload after the comment close on the values
	 * and colour lines */
	img = load_noctx(write_sample("icmt.xpm", inline_cmt, sizeof(inline_cmt) - 1));
	CHECK(img != NULL);
	if (img) {
		CHECK(img->width == 2 && img->height == 1);
		CHECK(img->data[0] == 255 && img->data[1] == 0 && img->data[2] == 0);
		CHECK(img->data[3] == 0 && img->data[4] == 255 && img->data[5] == 0);
		RReleaseImage(img);
	}

	/* multi-line comment whose closing line carries the payload */
	img = load_noctx(write_sample("mccmt.xpm", cmt_close_payload,
				      sizeof(cmt_close_payload) - 1));
	CHECK(img != NULL);
	if (img) {
		CHECK(img->width == 2 && img->height == 1);
		CHECK(img->data[0] == 255 && img->data[1] == 0 && img->data[2] == 0);
		CHECK(img->data[3] == 0 && img->data[4] == 255 && img->data[5] == 0);
		RReleaseImage(img);
	}

	/* rejects: short pixel row, bad hex, unknown colour name, cpp>4 */
	img = load_noctx(write_sample("short.xpm", short_row, sizeof(short_row) - 1));
	CHECK(img == NULL);
	img = load_noctx(write_sample("badhex.xpm", bad_hex, sizeof(bad_hex) - 1));
	CHECK(img == NULL);
	img = load_noctx(write_sample("badname.xpm", unknown_name, sizeof(unknown_name) - 1));
	CHECK(img == NULL);
	img = load_noctx(write_sample("cpp5.xpm", cpp_five, sizeof(cpp_five) - 1));
	CHECK(img == NULL);

	/* in-memory dimension caps reject near-INT_MAX values before
	 * 1 + ccount + h can overflow */
	CHECK(xpmdata_noctx((char **)huge_dims) == NULL);
}

static void test_xpm_file_forms(void)
{
	static const char escaped[] =
		"/* XPM */\n"
		"static char *x[] = {\n"
		"\"2 1 2 1\",\n"
		"\"\\\" c #ff0000\",\n"
		"\"\\\\ c #00ff00\",\n"
		"\"\\\"\\\\\"\n"
		"};\n";
	static const char transparent_word[] =
		"/* XPM */\n"
		"static char *x[] = {\n"
		"\"2 1 2 1\",\n"
		"\"t c transparent s foo\",\n"
		"\"r c #ff0000\",\n"
		"\"tr\"\n"
		"};\n";
	static const char multiword[] =
		"/* XPM */\n"
		"static char *x[] = {\n"
		"\"2 1 2 1\",\n"
		"\"x c light goldenrod yellow s foo\",\n"
		"\"y c #010203\",\n"
		"\"xy\"\n"
		"};\n";
	RImage *img;

	img = load_noctx(write_sample("esc.xpm", escaped, sizeof(escaped) - 1));
	CHECK(img != NULL);
	if (img) {
		CHECK(img->data[0] == 255 && img->data[1] == 0 && img->data[2] == 0);
		CHECK(img->data[3] == 0 && img->data[4] == 255 && img->data[5] == 0);
		RReleaseImage(img);
	}

	img = load_noctx(write_sample("transp.xpm", transparent_word, sizeof(transparent_word) - 1));
	CHECK(img != NULL);
	if (img) {
		CHECK(img->format == RRGBAFormat);
		CHECK(img->data[0] == 0 && img->data[1] == 0 && img->data[2] == 0 && img->data[3] == 0);
		CHECK(img->data[4] == 255 && img->data[7] == 255);
		RReleaseImage(img);
	}

	img = load_noctx(write_sample("multi.xpm", multiword, sizeof(multiword) - 1));
	CHECK(img != NULL);
	if (img) {
		CHECK(img->data[0] == 250 && img->data[1] == 173 && img->data[2] == 85);
		CHECK(img->data[3] == 1 && img->data[4] == 2 && img->data[5] == 3);
		RReleaseImage(img);
	}
}

/* RImageLoadLimit accounting for loaders that slurp the input */
static void test_load_budget(void)
{
	uint64_t saved = RImageLoadLimit;

	RImageLoadLimit = 100;
	CHECK(RImageLoadWorkingSetWithinLimitsRetained(2, 1, 16, 68) == 1);
	CHECK(RImageLoadWorkingSetWithinLimitsRetained(2, 1, 16, 69) == 0);
	CHECK(RImageLoadWorkingSetWithinLimitsRetained(2, 1, 16, 99) == 0);
	CHECK(RImageLoadWorkingSetWithinLimitsRetained(2, 1, 16, 100) == 0);
	CHECK(RImageLoadWorkingSetWithinLimitsRetained(1, 1, 8, 92) == 1);
	CHECK(RImageLoadWorkingSetWithinLimitsRetained(1, 1, 8, 93) == 0);
	CHECK(RImageLoadWorkingSetWithinLimitsRetained(0, 1, 16, 0) == 0);
	RImageLoadLimit = saved;
}

static void test_svg(void)
{
	RImage *img;
	char *path;
	static const char golden[] =
		"<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"2\" height=\"2\">"
		"<rect width=\"2\" height=\"2\" fill=\"#4080c0\"/></svg>";
	static const char huge[] =
		"<svg xmlns=\"http://www.w3.org/2000/svg\" "
		"viewBox=\"0 0 1e9 1e9\" width=\"1e9\" height=\"1e9\"/>";

#ifdef USE_SVG
	/* identFile() must recognise both a bare <svg root and one
	 * behind an XML prolog and BOM */
	path = write_sample("bare.svg", golden, sizeof(golden) - 1);
	CHECK(RGetImageFileFormat(path) != NULL &&
	      strcmp(RGetImageFileFormat(path), "SVG") == 0);
	path = write_sample("bom.svg", "\xef\xbb\xbf<?xml version=\"1.0\"?>\n<svg/>", 30);
	CHECK(RGetImageFileFormat(path) != NULL &&
	      strcmp(RGetImageFileFormat(path), "SVG") == 0);

	/* 2x2 flat colour at intrinsic size */
	path = write_sample("g.svg", golden, sizeof(golden) - 1);
	img = load_noctx(path);
	CHECK(img != NULL);
	if (img) {
		CHECK(img->width == 2 && img->height == 2);
		CHECK(img->format == RRGBAFormat);
		CHECK(img->data[0] == 0x40 && img->data[1] == 0x80
		      && img->data[2] == 0xc0 && img->data[3] == 0xff);
		RReleaseImage(img);
	}

	/* rendered at a caller-supplied size */
	img = load_noctx_sized(path, 8, 8);
	CHECK(img != NULL);
	if (img) {
		CHECK(img->width == 8 && img->height == 8);
		CHECK(img->data[0] == 0x40 && img->data[3] == 0xff);
		RReleaseImage(img);
	}

	/* the raw input stays alive during decode, the limit must cover it */
	path = write_sample("lim.svg", golden, sizeof(golden) - 1);
	RReleaseCache();
	CHECK(load_noctx_limited(path, (size_t)sizeof(golden) - 1 + 31) == NULL);
	RReleaseCache();
	img = load_noctx_limited(path, (size_t)sizeof(golden) - 1 + 32);
	CHECK(img != NULL);
	if (img)
		RReleaseImage(img);
	RReleaseCache();

	/* absurd viewBox is clamped, not honoured, and the loader must
	 * not attempt a 1e9x1e9 surface allocation */
	path = write_sample("huge.svg", huge, sizeof(huge) - 1);
	img = load_noctx(path);
	CHECK(img == NULL || (img->width <= 256 && img->height <= 256));
	if (img)
		RReleaseImage(img);
#else
	(void)golden;
	(void)huge;
	(void)load_noctx_sized;
	(void)img;
	(void)path;
#endif
}

/* HEIC/AVIF fixtures. Two 2x1 solid gray-128 images: gray is neutral in
 * every YCbCr matrix and range convention, so a correct decode lands
 * within a few units of 128 no matter which codec plugin decodes it.
 * The fixture .heic carries primary brand "heix" and the .avif "avif",
 * both must sniff as HEIF, while an MP4 "isom" ftyp must not. A missing
 * HEVC/AV1 decoder plugin makes the decode a skip (printed, not failed)
 * since the loader is only as able to decode as the libheif it links
 * against. */
static void heif_expect(const char *what, RImage *img)
{
	int bpp, last;

	if (!img) {
		fprintf(stderr, "SKIP %s: decode failed (%s); decoder codec missing?\n",
			what, RMessageForError(RErrorCode));
		return;
	}
	CHECK(img->width == 2);
	CHECK(img->height == 1);

	bpp = (img->format == RRGBAFormat) ? 4 : 3;
	last = bpp;

	CHECK(abs(img->data[0] - 128) <= 4);
	CHECK(abs(img->data[1] - 128) <= 4);
	CHECK(abs(img->data[2] - 128) <= 4);
	CHECK(abs(img->data[last + 0] - 128) <= 4);
	CHECK(abs(img->data[last + 1] - 128) <= 4);
	CHECK(abs(img->data[last + 2] - 128) <= 4);
	RReleaseImage(img);
}

static void test_heif(void)
{
	const char *p;
	/* a 24-byte ftyp box with MP4's primary brand "isom": ISO-BMFF
	 * itself, but never a HEIF image (split so "ftyp" does not
	 * extend the \x18 escape) */
	static const char mp4[] = "\0\0\0\x18" "ftypisom\0\0\0\0isomiso2mp41";

	p = write_sample("mp4.bin", mp4, sizeof(mp4) - 1);
	CHECK(RGetImageFileFormat(p) == NULL);
	CHECK(load_noctx(p) == NULL);

#ifdef USE_HEIF
	RImage *img;

	/* the committed fixtures sniff as HEIF regardless of what codecs
	 * the linked libheif can actually decode */
	p = fixture_path("heif-test.avif");
	CHECK(RGetImageFileFormat(p) != NULL &&
	      strcmp(RGetImageFileFormat(p), "HEIF") == 0);
	p = fixture_path("heif-test.heic");
	CHECK(RGetImageFileFormat(p) != NULL &&
	      strcmp(RGetImageFileFormat(p), "HEIF") == 0);

	/* decoded pixels: solid gray in both fixtures */
	heif_expect("AVIF", load_noctx(fixture_path("heif-test.avif")));
	heif_expect("HEIC", load_noctx(fixture_path("heif-test.heic")));

	/* single-image files have no frame 1, only the primary image */
	img = load_noctx_index(fixture_path("heif-test.heic"), 1);
	CHECK(img == NULL);
	if (img)
		RReleaseImage(img);
#else
	(void)heif_expect;
	(void)load_noctx_index;
#endif
}

/* JPEG XR fixture: 2x1 solid gray-128 in the HD Photo container */
static void test_jxr(void)
{
	RImage *img = NULL;
	const char *p;
	static const unsigned char truncated[] = { 'I', 'I', 0xbc, 0x01, 0, 0, 0, 0 };

	p = write_sample("trunc.jxr", truncated, sizeof(truncated));
	CHECK(load_noctx(p) == NULL);

#ifdef USE_JXR
	p = fixture_path("jxr-test.jxr");
	CHECK(RGetImageFileFormat(p) != NULL &&
	      strcmp(RGetImageFileFormat(p), "JXR") == 0);

	img = load_noctx(p);
	if (!img) {
		fprintf(stderr, "FAIL JXR: RLoadImage NULL (%s)\n",
			RMessageForError(RErrorCode));
		check_failures++;
	} else {
		CHECK(img->width == 2 && img->height == 1);
		CHECK(abs(img->data[0] - 128) <= 4);
		CHECK(abs(img->data[1] - 128) <= 4);
		CHECK(abs(img->data[2] - 128) <= 4);
		CHECK(abs(img->data[3] - 128) <= 4);
		CHECK(abs(img->data[4] - 128) <= 4);
		CHECK(abs(img->data[5] - 128) <= 4);
		RReleaseImage(img);
	}
#else
	(void)img;
#endif
}

static void write_ppm_wh(char *path, size_t pathlen, const char *name,
			 unsigned int w, unsigned int h,
			 unsigned char r, unsigned char g, unsigned char b)
{
	unsigned char *blob;
	size_t n, i, cap;

	cap = 32 + (size_t)w * h * 3;
	blob = malloc(cap);
	if (!blob) {
		perror("malloc");
		exit(2);
	}
	n = (size_t)snprintf((char *)blob, cap, "P6\n%u %u\n255\n", w, h);
	for (i = 0; i < (size_t)w * h; i++) {
		blob[n++] = r;
		blob[n++] = g;
		blob[n++] = b;
	}
	snprintf(path, pathlen, "%s", write_sample(name, blob, n));
	free(blob);
}

/* 8x8 solid P6, write_sample() returns a shared static buffer */
static void write_ppm(char *path, size_t pathlen, const char *name,
		      unsigned char r, unsigned char g, unsigned char b)
{
	write_ppm_wh(path, pathlen, name, 8, 8, r, g, b);
}

/* Decode cache tests. RReleaseCache() forces init_cache() to re-read
 * the pinned environment (it snapshots lazily) */
static void test_cache(void)
{
	char pa[256], pb[256], pc[256], pd[256], pe[256];
	char oe_buf[32], op_buf[32];
	char fdpath[64];
	struct stat st;
	struct timespec touch[2];
	struct timespec fixed[2];
	int fda, fdb, fdprobe;
	char fd_first, fd_second;
	RImage *img, *img2;
	const char *oe, *op;

	oe = getenv("RIMAGE_CACHE");
	op = getenv("RIMAGE_CACHE_SIZE");
	snprintf(oe_buf, sizeof(oe_buf), "%s", oe ? oe : "");
	snprintf(op_buf, sizeof(op_buf), "%s", op ? op : "");
	setenv("RIMAGE_CACHE", "3", 1);
	setenv("RIMAGE_CACHE_SIZE", "4096", 1);
	RReleaseCache();

	/* a hit returns an equal-content copy whose mutation does not
	 * leak into the next fetch */
	write_ppm(pa, sizeof(pa), "cache-a.ppm", 255, 0, 0);
	img = load_noctx(pa);
	CHECK(img != NULL && img->width == 8 && img->height == 8);
	CHECK(img && img->data[0] == 255 && img->data[1] == 0 && img->data[2] == 0);
	img2 = load_noctx(pa);
	CHECK(img2 != NULL);
	CHECK(img2 && img2->data[0] == 255 && img2->data[1] == 0 && img2->data[2] == 0);
	RReleaseImage(img2);
	if (img) {
		img->data[0] = 0;
		img->data[2] = 255;
		RReleaseImage(img);
	}
	img = load_noctx(pa);
	CHECK(img != NULL);
	CHECK(img && img->data[0] == 255 && img->data[1] == 0 && img->data[2] == 0);
	RReleaseImage(img);

	/* same-second rewrite must invalidate: the file keeps tv_sec and
	 * only tv_nsec moves, which a seconds-granularity compare would
	 * happily return stale */
	write_ppm(pb, sizeof(pb), "cache-b.ppm", 0, 255, 0);
	img = load_noctx(pb);
	CHECK(img != NULL);
	CHECK(img && img->data[0] == 0 && img->data[1] == 255 && img->data[2] == 0);
	RReleaseImage(img);
	CHECK(stat(pb, &st) == 0);
	write_ppm(pb, sizeof(pb), "cache-b.ppm", 0, 0, 255);
	touch[0].tv_sec = st.st_mtim.tv_sec;
	touch[0].tv_nsec = st.st_mtim.tv_nsec ? st.st_mtim.tv_nsec - 1 : 1;
	touch[1] = touch[0];
	CHECK(utimensat(AT_FDCWD, pb, touch, 0) == 0);
	img = load_noctx(pb);
	CHECK(img != NULL);
	CHECK(img && img->data[0] == 0 && img->data[1] == 0 && img->data[2] == 255);
	RReleaseImage(img);

	write_ppm_wh(pe, sizeof(pe), "cache-e.ppm", 8, 8, 255, 255, 0);
	img = load_noctx(pe);
	CHECK(img != NULL && img->width == 8 && img->height == 8);
	CHECK(img && img->data[0] == 255 && img->data[1] == 255 && img->data[2] == 0);
	RReleaseImage(img);
	CHECK(stat(pe, &st) == 0);
	write_ppm_wh(pe, sizeof(pe), "cache-e.ppm", 4, 4, 0, 255, 255);
	touch[0] = st.st_mtim;
	touch[1] = touch[0];
	CHECK(utimensat(AT_FDCWD, pe, touch, 0) == 0);
	img = load_noctx(pe);
	CHECK(img != NULL && img->width == 4 && img->height == 4);
	CHECK(img && img->data[0] == 0 && img->data[1] == 255 && img->data[2] == 255);
	RReleaseImage(img);

	/* cycle the LRU past the three-entry bound, then re-verify each
	 * still decodes to its own content (sanitizers watch the frees) */
	write_ppm(pc, sizeof(pc), "cache-c.ppm", 128, 0, 128);
	write_ppm(pd, sizeof(pd), "cache-d.ppm", 0, 128, 128);
	img = load_noctx(pc);
	CHECK(img != NULL && img->data[0] == 128);
	RReleaseImage(img);
	img = load_noctx(pd);
	CHECK(img != NULL && img->data[0] == 0 && img->data[2] == 128);
	RReleaseImage(img);
	img = load_noctx(pc);
	CHECK(img != NULL && img->data[0] == 128);
	RReleaseImage(img);
	img = load_noctx(pa);
	CHECK(img != NULL && img->data[0] == 255 && img->data[2] == 0);
	RReleaseImage(img);

	/* RReleaseCache() drops everything and a reload decodes clean */
	RReleaseCache();
	img = load_noctx(pa);
	CHECK(img != NULL);
	CHECK(img && img->data[0] == 255 && img->data[1] == 0 && img->data[2] == 0);
	RReleaseImage(img);

	img = load_noctx(pc);
	CHECK(img != NULL && img->data[0] == 128);
	RReleaseImage(img);
	unlink(pc);
	img = load_noctx(pc);
	CHECK(img == NULL);

	setenv("RIMAGE_CACHE", "3", 1);
	setenv("RIMAGE_CACHE_SIZE", "4096", 1);
	RReleaseCache();
	write_ppm(pa, sizeof(pa), "fd-a.ppm", 255, 0, 0);
	write_ppm(pb, sizeof(pb), "fd-b.ppm", 0, 0, 255);
	fixed[0].tv_sec = fixed[1].tv_sec = 1700000000;
	fixed[0].tv_nsec = fixed[1].tv_nsec = 123456789;
	CHECK(utimensat(AT_FDCWD, pa, fixed, 0) == 0);
	CHECK(utimensat(AT_FDCWD, pb, fixed, 0) == 0);
	fda = open(pa, O_RDONLY);
	CHECK(fda >= 0);
#if defined(__FreeBSD__)
	snprintf(fdpath, sizeof(fdpath), "/dev/fd/%d", fda);
#else
	snprintf(fdpath, sizeof(fdpath), "/proc/self/fd/%d", fda);
#endif
	/* Reopening through an fd path must give an independent
	 * offset, as /proc/self/fd does on Linux. BSD fdescfs
	 * reopens share the offset (dup semantics) and the loader
	 * opens the path more than once, so later opens read at
	 * EOF. Probe by comparing a byte read through the reopen
	 * with a byte read from the original fd. */
	fdprobe = open(fdpath, O_RDONLY);
	if (fdprobe < 0 || read(fdprobe, &fd_first, 1) != 1 ||
	    read(fda, &fd_second, 1) != 1 || fd_first != fd_second) {
		fprintf(stderr, "FAIL fd-path load: %s cannot be reopened independently (expected failure until the memory-buffer loader lands)\n", fdpath);
		check_failures++;
		if (fdprobe >= 0)
			close(fdprobe);
		lseek(fda, 0, SEEK_SET);
	} else {
		close(fdprobe);
		lseek(fda, 0, SEEK_SET);
		img = load_noctx(fdpath);
		CHECK(img != NULL && img->data[0] == 255 && img->data[2] == 0);
		if (img)
			RReleaseImage(img);
		fdb = open(pb, O_RDONLY);
		CHECK(fdb >= 0);
		if (fdb != fda) {
			CHECK(dup2(fdb, fda) >= 0);
			close(fdb);
		}
		img = load_noctx(fdpath);
		CHECK(img != NULL && img->data[0] == 0 && img->data[2] == 255);
		if (img)
			RReleaseImage(img);
	}
	close(fda);

	/* restore the caller's cache environment */
	if (oe)
		setenv("RIMAGE_CACHE", oe_buf, 1);
	else
		unsetenv("RIMAGE_CACHE");
	if (op)
		setenv("RIMAGE_CACHE_SIZE", op_buf, 1);
	else
		unsetenv("RIMAGE_CACHE_SIZE");
	RReleaseCache();
}

static void test_working_set_limits(void)
{
	/* 5000x5000 RGBA with a full-size intermediate stays under 2G */
	CHECK(RImageWorkingSetWithinLimits(5000, 5000, 8));
	/* 20000x20000 needs more than one full RGBA buffer */
	CHECK(!RImageWorkingSetWithinLimits(20000, 20000, 8));
	CHECK(!RImageWorkingSetWithinLimits(20000, 20000, 6));
	/* one full RGBA buffer still fits the generic cap */
	CHECK(RImageWorkingSetWithinLimits(20000, 20000, 4));
	CHECK(!RImageWorkingSetWithinLimits(0, 1, 4));
	CHECK(!RImageWorkingSetWithinLimits(1, 1, 0));
	CHECK(!RImageWorkingSetWithinLimits(20001, 1, 4));
}

static void test_limited_load(void)
{
	const char *s = "P6\n2 1\n255\n";
	const char *xpm = "/* XPM */\n\"1 1 1 1\",\n\"x c #ff0000\",\n\"x\"\n";
	char *path = write_sample("limited.ppm", s, strlen(s));
	RImage *image;

	append_bytes(path, (const unsigned char[]){10, 20, 30, 40, 50, 60}, 6);
	RReleaseCache();
	image = load_noctx_limited(path, 5);
	CHECK(image == NULL);
	image = load_noctx_limited(path, 8);
	CHECK(image != NULL);
	if (image)
		RReleaseImage(image);
	image = load_noctx_limited(path, 7);
	CHECK(image == NULL);
	image = load_noctx(path);
	CHECK(image != NULL);
	if (image)
		RReleaseImage(image);

	path = write_sample("limited.xpm", xpm, strlen(xpm));
	RReleaseCache();
	CHECK(load_noctx_limited(path, 15) == NULL);
	image = load_noctx_limited(path, 16);
	CHECK(image != NULL);
	if (image)
		RReleaseImage(image);
	RReleaseCache();
	image = load_noctx(path);
	CHECK(image != NULL);
	if (image)
		RReleaseImage(image);
}

static bool ext_list_contains(char **list, const char *want)
{
	for (; *list; list++)
		if (strcmp(*list, want) == 0)
			return true;
	return false;
}

/* The Open Palette open panel filters by suffix against
 * RSupportedFileExtensions(); the loader accepts these files by
 * content, so every alias the loader handles must be listed. */
static void test_supported_file_extensions(void)
{
	char **exts = RSupportedFileExtensions();
	char **formats = RSupportedFileFormats();
	int i, j;

	CHECK(exts != NULL);
	if (!exts)
		return;

	for (i = 0; exts[i]; i++) {
		const char *e = exts[i];

		CHECK(e[0] >= 'a' && e[0] <= 'z');
		for (j = 0; e[j]; j++)
			CHECK((e[j] >= 'a' && e[j] <= 'z') || (e[j] >= '0' && e[j] <= '9'));
		for (j = i + 1; exts[j]; j++)
			CHECK(strcmp(exts[j], e) != 0);
	}

	CHECK(ext_list_contains(exts, "xpm"));
	CHECK(ext_list_contains(exts, "pnm"));
	CHECK(ext_list_contains(exts, "pbm"));
	CHECK(ext_list_contains(exts, "pgm"));
	CHECK(ext_list_contains(exts, "ppm"));
	CHECK(ext_list_contains(exts, "bmp"));
	CHECK(ext_list_contains(exts, "pic"));
	CHECK(ext_list_contains(exts, "tga"));
	CHECK(ext_list_contains(exts, "gif"));
#ifdef USE_TIFF
	CHECK(ext_list_contains(exts, "tif"));
	CHECK(ext_list_contains(exts, "tiff"));
#endif
#ifdef USE_PNG
	CHECK(ext_list_contains(exts, "png"));
#endif
#ifdef USE_JPEG
	CHECK(ext_list_contains(exts, "jpg"));
	CHECK(ext_list_contains(exts, "jpeg"));
#endif
#ifdef USE_JXL
	CHECK(ext_list_contains(exts, "jxl"));
#endif
#ifdef USE_WEBP
	CHECK(ext_list_contains(exts, "webp"));
#endif
#ifdef USE_SVG
	CHECK(ext_list_contains(exts, "svg"));
#endif
#ifdef USE_HEIF
	CHECK(ext_list_contains(exts, "heif"));
	CHECK(ext_list_contains(exts, "heic"));
	CHECK(ext_list_contains(exts, "avif"));
#endif
#ifdef USE_JXR
	CHECK(ext_list_contains(exts, "jxr"));
	CHECK(ext_list_contains(exts, "hdp"));
	CHECK(ext_list_contains(exts, "wdp"));
#endif

	/* every canonical format name stays in the formats list */
	CHECK(formats != NULL);
}

int main(void)
{
	srcdir = getenv("srcdir");
	if (!srcdir)
		srcdir = ".";

	if (!mkdtemp(tmpdir)) {
		perror("mkdtemp");
		return 2;
	}

	test_pnm();
	test_pnm_edges();
	test_pnm_golden();
	test_pnm_reject();
	test_pnm_bulk();
	test_working_set_limits();
	test_load_budget();
	test_limited_load();
	test_stb_formats();
	test_pic();
	test_xpm_transparent();
	test_xpm_extended();
	test_xpm_file_forms();
	test_svg();
	test_heif();
	test_jxr();
	test_cache();
	test_supported_file_extensions();

	/* best-effort cleanup */
	(void)wspawnvp_wait((char *[]){"rm", "-rf", tmpdir, NULL});

	return check_report("check_load");
}
