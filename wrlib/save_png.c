/* save_png.c - save PNG image
 *
 * Raster graphics library
 *
 * Copyright (c) 2023-2026 Window Maker Team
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
#include <png.h>

#include "wraster.h"
#include "imgformat.h"
#include "wr_i18n.h"

/* Structure to hold PNG data in memory */
struct png_mem_data {
	unsigned char *buffer;
	size_t size;
	size_t capacity;
};

/* Callback function to write PNG data to memory buffer */
static void png_write_to_memory(png_structp png_ptr, png_bytep data, png_size_t length)
{
	struct png_mem_data *p = (struct png_mem_data *)png_get_io_ptr(png_ptr);
	size_t new_size;

	if (length > SIZE_MAX - p->size)
		png_error(png_ptr, "Out of memory");
	new_size = p->size + length;

	/* Expand buffer if necessary */
	if (new_size > p->capacity) {
		size_t new_capacity = p->capacity ? p->capacity : 8192;
		while (new_capacity < new_size) {
			if (new_capacity > SIZE_MAX / 2) {
				new_capacity = new_size;
				break;
			}
			new_capacity *= 2;
		}

		unsigned char *new_buffer = realloc(p->buffer, new_capacity);
		if (!new_buffer) {
			png_error(png_ptr, "Out of memory");
			return;
		}
		p->buffer = new_buffer;
		p->capacity = new_capacity;
	}

	/* Copy data to buffer */
	memcpy(p->buffer + p->size, data, length);
	p->size += length;
}

/* Dummy flush function for memory I/O */
static void png_flush_memory(png_structp png_ptr)
{
	/* No-op for memory I/O */
	(void)png_ptr;
}

/*
 * Save RImage to PNG data in memory
 */
int RSaveRawPNG(RImage *img, char *title, unsigned char **out_buf, size_t *out_size)
{
	png_structp png_ptr;
	png_infop png_info_ptr;
	png_bytep png_row;
	RColor pixel;
	int x, y;
	int width, height;
	int channels;
	size_t row_size;
	struct png_mem_data png_data = {NULL, 0, 0};

	*out_buf = NULL;
	*out_size = 0;

	if (!RImageDimensionsWithinLimits(img->width, img->height) ||
	    (size_t)img->width > SIZE_MAX / (4 * sizeof(png_byte))) {
		RErrorCode = RERR_BADIMAGEFILE;
		return 0;
	}
	width = (int)img->width;
	height = (int)img->height;

	/* Initialize write structure */
	png_ptr = png_create_write_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
	if (png_ptr == NULL) {
		RErrorCode = RERR_NOMEMORY;
		return 0;
	}

	/* Initialize info structure */
	png_info_ptr = png_create_info_struct(png_ptr);
	if (png_info_ptr == NULL) {
		png_destroy_write_struct(&png_ptr, NULL);
		RErrorCode = RERR_NOMEMORY;
		return 0;
	}

	/* Setup Exception handling */
	if (setjmp(png_jmpbuf(png_ptr))) {
		if (png_data.buffer)
			free(png_data.buffer);
		png_destroy_write_struct(&png_ptr, &png_info_ptr);
		RErrorCode = RERR_INTERNAL;
		return 0;
	}

	/* Set up memory I/O */
	png_set_write_fn(png_ptr, &png_data, png_write_to_memory, png_flush_memory);

	channels = (img->format == RRGBAFormat) ? 4 : 3;
	row_size = (size_t)width * (size_t)channels * sizeof(png_byte);

	/* Write header (8 bit colour depth) */
	png_set_IHDR(png_ptr, png_info_ptr, width, height, 8,
			channels == 4 ? PNG_COLOR_TYPE_RGBA : PNG_COLOR_TYPE_RGB,
			PNG_INTERLACE_NONE, PNG_COMPRESSION_TYPE_BASE,
			PNG_FILTER_TYPE_BASE);

	/* Set title if any */
	if (title) {
		png_text title_text;
		title_text.compression = PNG_TEXT_COMPRESSION_NONE;
		title_text.key = "Title";
		title_text.text = title;
		png_set_text(png_ptr, png_info_ptr, &title_text, 1);
	}

	png_write_info(png_ptr, png_info_ptr);

	png_row = (png_bytep) malloc(row_size);
	if (!png_row) {
		if (png_data.buffer)
			free(png_data.buffer);
		png_destroy_write_struct(&png_ptr, &png_info_ptr);
		RErrorCode = RERR_NOMEMORY;
		return 0;
	}

	/* Write image data */
	for (y = 0; y < height; y++) {
		for (x = 0; x < width; x++) {
			png_byte *ptr;
			
			RGetPixel(img, x, y, &pixel);
			ptr = &(png_row[x * channels]);
			ptr[0] = pixel.red;
			ptr[1] = pixel.green;
			ptr[2] = pixel.blue;
			if (channels == 4)
				ptr[3] = pixel.alpha;
		}
		png_write_row(png_ptr, png_row);
	}

	/* End write */
	png_write_end(png_ptr, NULL);

	/* Clean up structures */
	png_destroy_write_struct(&png_ptr, &png_info_ptr);
	free(png_row);

	/* Return the buffer */
	*out_buf = png_data.buffer;
	*out_size = png_data.size;

	return 1;
}

/*
 * Save RImage to PNG image
 */
int RSavePNG(RImage *img, const char *filename, char *title)
{
	FILE *file;
	unsigned char *png_data = NULL;
	size_t png_size = 0;
	size_t written;
	int failed;
	struct stat st;

	if (!img || !filename) {
		RErrorCode = RERR_BADIMAGEFILE;
		return 0;
	}

	/* Use RSaveRawPNG to generate PNG data in memory */
	if (!RSaveRawPNG(img, title, &png_data, &png_size)) {
		/* Error code already set by RSaveRawPNG */
		return 0;
	}

	/* Open file for writing */
	file = fopen(filename, "wb");
	if (file == NULL) {
		free(png_data);
		RErrorCode = RERR_OPEN;
		return 0;
	}

	written = fwrite(png_data, 1, png_size, file);
	failed = ferror(file);
	if (fclose(file) != 0)
		failed = 1;
	if (failed || written != png_size) {
		free(png_data);
		if (stat(filename, &st) == 0 && S_ISREG(st.st_mode))
			unlink(filename);
		RErrorCode = RERR_WRITE;
		return 0;
	}

	/* Clean up */
	free(png_data);
	return 1;
}
