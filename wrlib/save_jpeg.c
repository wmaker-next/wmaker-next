/* save_jpeg.c - save JPEG image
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
#include <setjmp.h>
#include <sys/stat.h>
#include <unistd.h>
#include <jpeglib.h>

#ifdef HAVE_STDNORETURN
#include <stdnoreturn.h>
#endif

#include "wraster.h"
#include "imgformat.h"
#include "wr_i18n.h"

/* Structure for JPEG memory destination */
struct jpeg_mem_data {
	unsigned char **out_buf;
	size_t *out_size;
	unsigned char *buffer;
	size_t buffer_size;
};

/* JPEG memory destination methods */
static void jpeg_init_mem_destination(j_compress_ptr cinfo)
{
	struct jpeg_mem_data *dest = (struct jpeg_mem_data *)cinfo->client_data;
	dest->buffer_size = 32768; /* Initial buffer size */
	dest->buffer = malloc(dest->buffer_size);
	if (!dest->buffer) {
		/* Memory allocation failed - will be caught by caller */
		dest->buffer_size = 0;
		return;
	}
	cinfo->dest->next_output_byte = dest->buffer;
	cinfo->dest->free_in_buffer = dest->buffer_size;
}

static boolean jpeg_empty_mem_output_buffer(j_compress_ptr cinfo)
{
	struct jpeg_mem_data *dest = (struct jpeg_mem_data *)cinfo->client_data;
	size_t old_size = dest->buffer_size;
	dest->buffer_size *= 2;
	dest->buffer = realloc(dest->buffer, dest->buffer_size);
	if (!dest->buffer) {
		/* Memory allocation failed - signal error */
		dest->buffer_size = 0;
		return FALSE;
	}
	cinfo->dest->next_output_byte = dest->buffer + old_size;
	cinfo->dest->free_in_buffer = dest->buffer_size - old_size;
	return TRUE;
}

static void jpeg_term_mem_destination(j_compress_ptr cinfo)
{
	struct jpeg_mem_data *dest = (struct jpeg_mem_data *)cinfo->client_data;
	*dest->out_size = dest->buffer_size - cinfo->dest->free_in_buffer;
	*dest->out_buf = dest->buffer;
	/* Don't free dest->buffer here - caller will free it */
}

struct jpeg_save_error {
	struct jpeg_error_mgr pub;
	jmp_buf setjmp_buffer;
};

static noreturn void jpeg_save_error_exit(j_common_ptr cinfo)
{
	struct jpeg_save_error *myerr = (struct jpeg_save_error *)cinfo->err;

	(*cinfo->err->output_message)(cinfo);
	longjmp(myerr->setjmp_buffer, 1);
}

static int jpeg_write_memory(unsigned char *buffer, size_t row_stride,
			     unsigned int width, unsigned int height, char *title,
			     unsigned char **out_buf, size_t *out_size)
{
	struct jpeg_compress_struct *cinfo = NULL;
	struct jpeg_save_error *jerr = NULL;
	struct jpeg_mem_data *mem_data = NULL;
	struct jpeg_destination_mgr *jpeg_dest = NULL;
	JSAMPROW row_pointer;
	int created = 0;

	*out_buf = NULL;
	*out_size = 0;

	cinfo = malloc(sizeof(*cinfo));
	jerr = malloc(sizeof(*jerr));
	mem_data = calloc(1, sizeof(*mem_data));
	jpeg_dest = malloc(sizeof(*jpeg_dest));
	if (!cinfo || !jerr || !mem_data || !jpeg_dest) {
		RErrorCode = RERR_NOMEMORY;
		goto fail;
	}

	memset(cinfo, 0, sizeof(*cinfo));
	cinfo->err = jpeg_std_error(&jerr->pub);
	jerr->pub.error_exit = jpeg_save_error_exit;

	if (setjmp(jerr->setjmp_buffer)) {
		RErrorCode = RERR_INTERNAL;
		goto fail;
	}

	created = 1;
	jpeg_create_compress(cinfo);

	mem_data->out_buf = out_buf;
	mem_data->out_size = out_size;
	jpeg_dest->init_destination = jpeg_init_mem_destination;
	jpeg_dest->empty_output_buffer = jpeg_empty_mem_output_buffer;
	jpeg_dest->term_destination = jpeg_term_mem_destination;
	cinfo->dest = jpeg_dest;
	cinfo->dest->next_output_byte = NULL;
	cinfo->dest->free_in_buffer = 0;
	cinfo->client_data = mem_data;

	cinfo->image_width = width;
	cinfo->image_height = height;
	cinfo->input_components = 3;
	cinfo->in_color_space = JCS_RGB;

	jpeg_set_defaults(cinfo);
	jpeg_set_quality(cinfo, 85, TRUE);
	jpeg_start_compress(cinfo, TRUE);

	if (title) {
		size_t title_len = strlen(title);

		if (title_len > 65533)
			title_len = 65533;
		jpeg_write_marker(cinfo, JPEG_COM, (const JOCTET *)title, title_len);
	}

	while (cinfo->next_scanline < cinfo->image_height) {
		row_pointer = (JSAMPROW)&buffer[(size_t)cinfo->next_scanline * row_stride];
		jpeg_write_scanlines(cinfo, &row_pointer, 1);
	}

	jpeg_finish_compress(cinfo);
	jpeg_destroy_compress(cinfo);
	created = 0;

	free(cinfo);
	free(jerr);
	free(jpeg_dest);
	free(mem_data);
	return 1;

 fail:
	if (created && cinfo)
		jpeg_destroy_compress(cinfo);
	if (mem_data && mem_data->buffer) {
		free(mem_data->buffer);
		*out_buf = NULL;
		*out_size = 0;
	}
	free(cinfo);
	free(jerr);
	free(jpeg_dest);
	free(mem_data);
	return 0;
}

int RSaveRawJPEG(RImage *img, char *title, unsigned char **out_buf, size_t *out_size)
{
	int x, y;
	unsigned char *buffer;
	size_t row_stride, buffer_size;
	RColor pixel;
	int ok;

	*out_buf = NULL;
	*out_size = 0;

	if (!RImageDimensionsWithinLimits(img->width, img->height) ||
	    (size_t)img->width > SIZE_MAX / 3 ||
	    (size_t)img->height > SIZE_MAX / ((size_t)img->width * 3)) {
		RErrorCode = RERR_BADIMAGEFILE;
		return 0;
	}

	/* collect separate RGB values to a buffer */
	row_stride = (size_t)img->width * 3;
	buffer_size = row_stride * (size_t)img->height;
	buffer = malloc(buffer_size);
	if (!buffer) {
		RErrorCode = RERR_NOMEMORY;
		return 0;
	}

	for (y = 0; y < img->height; y++) {
		for (x = 0; x < img->width; x++) {
			size_t offset = (size_t)y * row_stride + (size_t)x * 3;

			unsigned int alpha, nalpha;

			RGetPixel(img, x, y, &pixel);
			alpha = pixel.alpha;
			nalpha = 255 - alpha;
			buffer[offset + 0] = (pixel.red * alpha + 255 * nalpha) / 255;
			buffer[offset + 1] = (pixel.green * alpha + 255 * nalpha) / 255;
			buffer[offset + 2] = (pixel.blue * alpha + 255 * nalpha) / 255;
		}
	}

	ok = jpeg_write_memory(buffer, row_stride, img->width, img->height, title, out_buf, out_size);
	free(buffer);

	return ok;
}

/*
 *  Save RImage to JPEG file
 */

int RSaveJPEG(RImage *img, const char *filename, char *title)
{
	FILE *file;
	unsigned char *jpeg_data;
	size_t jpeg_size;
	size_t written;
	int failed;
	struct stat st;

	/* Generate JPEG data in memory */
	if (!RSaveRawJPEG(img, title, &jpeg_data, &jpeg_size)) {
		return 0;
	}

	/* Write to file */
	file = fopen(filename, "wb");
	if (!file) {
		free(jpeg_data);
		RErrorCode = RERR_OPEN;
		return 0;
	}

	written = fwrite(jpeg_data, 1, jpeg_size, file);
	failed = ferror(file);
	if (fclose(file) != 0)
		failed = 1;
	free(jpeg_data);
	if (failed || written != jpeg_size) {
		if (stat(filename, &st) == 0 && S_ISREG(st.st_mode))
			unlink(filename);
		RErrorCode = RERR_WRITE;
		return 0;
	}

	return 1;
}
