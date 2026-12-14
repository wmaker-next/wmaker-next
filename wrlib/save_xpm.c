/* save_xpm.c - save "normalized" XPM image
 *
 * Raster graphics library
 *
 * Copyright (c) 1997-2003 Alfredo K. Kojima
 * Copyright (c) 2013-2026 Window Maker Team
 *
 *  This library is free software; you can redistribute it and/or
 *  modify it under the terms of the GNU Library General Public
 *  License as published by the Free Software Foundation; either
 *  version 2 of the License, or (at your option) any later version.
 *
 *  This library is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 *  Library General Public License for more details.
 *
 *  You should have received a copy of the GNU Library General Public
 *  License along with this library; if not, see <https://www.gnu.org/licenses/>.
 */

#include <config.h>

#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <assert.h>
#include <errno.h>
#include <sys/stat.h>
#include <unistd.h>

#include "wraster.h"
#include "imgformat.h"
#include "wr_i18n.h"


/*
 * Restricted support for XPM images.
 *
 * The images must be in the following "normalized" format:
 *
 *
 * line   	content
 * 1	        signature comment
 * 2		ignored ( normally "static char *xpm[] = {" )
 * 3		"width height color_count chars" where chars is 1 or 2
 * 4	        color definitions. Only c values with #rrggbb or #rrrrggggbbb
 *			format OR None
 * n		data
 *
 * - no comments or blank lines are allowed, except for the signature
 * - all lines must have at most 256 characters
 * - no white spaces allowed at left of each line
 */

typedef struct XPMColor {
	unsigned char red;
	unsigned char green;
	unsigned char blue;
	int index;
	struct XPMColor *next;
} XPMColor;

typedef struct XPMPalette {
	XPMColor *list;
	XPMColor **table;
	unsigned int tsize;
	unsigned int count;
} XPMPalette;

#define XPM_MAX_COLORS	65536
#define I2CHAR(i)	((i)<12 ? (i)+'0' : ((i)<38 ? (i)+'A'-12 : (i)+'a'-38))
#define CINDEX(xpmc)	(((unsigned)(xpmc)->red)<<16|((unsigned)(xpmc)->green)<<8|((unsigned)(xpmc)->blue))

static unsigned int xpm_color_hash(unsigned int v)
{
	v ^= v >> 16;
	v *= 0x7feb352dU;
	v ^= v >> 15;
	v *= 0x846ca68bU;
	v ^= v >> 16;
	return v;
}

static XPMColor *lookfor(XPMPalette *palette, unsigned int index)
{
	unsigned int slot;

	if (!palette->table)
		return NULL;
	slot = xpm_color_hash(index) & (palette->tsize - 1);
	while (palette->table[slot]) {
		if (CINDEX(palette->table[slot]) == index)
			return palette->table[slot];
		slot = (slot + 1) & (palette->tsize - 1);
	}
	return NULL;
}

static int palette_grow(XPMPalette *palette)
{
	unsigned int newsize = palette->tsize ? palette->tsize * 2 : 1024;
	XPMColor **newtable;
	XPMColor *node;

	newtable = calloc(newsize, sizeof(XPMColor *));
	if (!newtable) {
		RErrorCode = RERR_NOMEMORY;
		return 0;
	}
	for (node = palette->list; node; node = node->next) {
		unsigned int slot = xpm_color_hash(CINDEX(node)) & (newsize - 1);

		while (newtable[slot])
			slot = (slot + 1) & (newsize - 1);
		newtable[slot] = node;
	}
	free(palette->table);
	palette->table = newtable;
	palette->tsize = newsize;
	return 1;
}

static int addcolor(XPMPalette *palette, unsigned int r, unsigned int g, unsigned int b, int *colors)
{
	XPMColor *tmpc;
	XPMColor *newc;
	unsigned int index, slot;

	index = r << 16 | g << 8 | b;

	tmpc = lookfor(palette, index);

	if (tmpc)
		return 1;

	if (*colors >= XPM_MAX_COLORS) {
		RErrorCode = RERR_BADIMAGEFILE;
		return 0;
	}

	if (!palette->table || (palette->count + 1) * 10 > palette->tsize * 7) {
		if (!palette_grow(palette))
			return 0;
	}

	newc = malloc(sizeof(XPMColor));

	if (!newc) {
		RErrorCode = RERR_NOMEMORY;
		return 0;
	}

	newc->red = r;
	newc->green = g;
	newc->blue = b;
	newc->index = 0;
	newc->next = palette->list;
	palette->list = newc;

	slot = xpm_color_hash(index) & (palette->tsize - 1);
	while (palette->table[slot])
		slot = (slot + 1) & (palette->tsize - 1);
	palette->table[slot] = newc;

	palette->count++;
	(*colors)++;

	return 1;
}

static char *index2str(char *buffer, int index, int charsPerPixel)
{
	int i;

	for (i = 0; i < charsPerPixel; i++) {
		buffer[i] = I2CHAR(index & 63);
		index >>= 6;
	}
	buffer[i] = 0;

	return buffer;
}

static int outputcolormap(FILE *file, XPMColor *colormap, int charsPerPixel)
{
	int index;
	char buf[128];

	if (!colormap)
		return 1;

	for (index = 0; colormap != NULL; colormap = colormap->next, index++) {
		colormap->index = index;
		if (fprintf(file, "\"%s c #%02x%02x%02x\",\n",
			    index2str(buf, index, charsPerPixel), colormap->red, colormap->green, colormap->blue) < 0)
			return 0;
	}
	return 1;
}

static void freecolormap(XPMColor * colormap)
{
	XPMColor *tmp;

	while (colormap) {
		tmp = colormap->next;
		free(colormap);
		colormap = tmp;
	}
}

/* save routine is common to internal support and library support */
int RSaveXPM(RImage * image, const char *filename)
{
	FILE *file;
	int x, y;
	int colorCount = 0;
	int charsPerPixel;
	XPMPalette palette;
	XPMColor *tmpc;
	int i;
	int ok = 0;
	int stream_failed;
	struct stat st;
	unsigned char *r, *g, *b, *a;
	char transp[16];
	char buf[128];

	memset(&palette, 0, sizeof(palette));

	if (!image || !image->data) {
		RErrorCode = RERR_BADIMAGEFILE;
		return 0;
	}

	file = fopen(filename, "wb+");
	if (!file) {
		RErrorCode = RERR_OPEN;
		return 0;
	}

	fprintf(file, "/* XPM */\n");

	fprintf(file, "static char *image[] = {\n");

	r = image->data;
	g = image->data + 1;
	b = image->data + 2;
	if (image->format == RRGBAFormat)
		a = image->data + 3;
	else
		a = NULL;

	/* first pass: make colormap for the image */
	if (a)
		colorCount = 1;
	for (y = 0; y < image->height; y++) {
		for (x = 0; x < image->width; x++) {
			if (!a || *a > 127) {
				if (!addcolor(&palette, *r, *g, *b, &colorCount))
					goto uhoh;
			}
			if (a) {
				r += 4;
				g += 4;
				b += 4;
				a += 4;
			} else {
				r += 3;
				g += 3;
				b += 3;
			}
		}
	}

	charsPerPixel = 1;
	while ((1 << charsPerPixel * 6) < colorCount)
		charsPerPixel++;

	/* write header info */
	fprintf(file, "\"%i %i %i %i\",\n", image->width, image->height, colorCount, charsPerPixel);

	if (ferror(file)) {
		RErrorCode = RERR_WRITE;
		goto uhoh;
	}

	if (a) {
		for (i = 0; i < charsPerPixel; i++)
			transp[i] = ' ';
		transp[i] = 0;

		fprintf(file, "\"%s c None\",\n", transp);
	}

	if (!outputcolormap(file, palette.list, charsPerPixel) || ferror(file)) {
		RErrorCode = RERR_WRITE;
		goto uhoh;
	}

	r = image->data;
	g = image->data + 1;
	b = image->data + 2;
	if (image->format == RRGBAFormat)
		a = image->data + 3;
	else
		a = NULL;

	/* write data */
	for (y = 0; y < image->height; y++) {

		fprintf(file, "\"");

		for (x = 0; x < image->width; x++) {

			if (!a || *a > 127) {
				tmpc = lookfor(&palette, (unsigned int)*r << 16 | (unsigned int)*g << 8 | (unsigned int)*b);

				fprintf(file, "%s", index2str(buf, tmpc->index, charsPerPixel));
			} else {
				fprintf(file, "%s", transp);
			}

			if (a) {
				r += 4;
				g += 4;
				b += 4;
				a += 4;
			} else {
				r += 3;
				g += 3;
				b += 3;
			}
		}

		if (y < image->height - 1)
			fprintf(file, "\",\n");
		else
			fprintf(file, "\"};\n");
	}

	if (ferror(file)) {
		RErrorCode = RERR_WRITE;
		goto uhoh;
	}

	ok = 1;
 uhoh:
	stream_failed = ferror(file);
	if (fclose(file) != 0)
		stream_failed = 1;
	if (ok && stream_failed) {
		ok = 0;
		RErrorCode = RERR_WRITE;
	}
	if (!ok && stat(filename, &st) == 0 && S_ISREG(st.st_mode))
		unlink(filename);

	freecolormap(palette.list);
	free(palette.table);

	return ok ? 1 : 0;
}
