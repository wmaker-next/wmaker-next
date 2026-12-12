/* load_pic.c - load Softimage PIC image from file
 *
 *  Copyright (c) 2026 Window Maker Team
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

#include "wraster.h"
#include "imgformat.h"

#define PIC_HEADER_SIZE 104
#define PIC_MAX_PACKETS 10

typedef struct {
	const unsigned char *data;
	size_t len;
	size_t pos;
} PicReader;

typedef struct {
	unsigned char type;
	unsigned char channel;
} PicPacket;

static int pic_header_match(const unsigned char *buf)
{
	static const unsigned char magic[4] = { 0x53, 0x80, 0xf6, 0x34 };

	return memcmp(buf, magic, 4) == 0 && memcmp(buf + 88, "PICT", 4) == 0;
}

static unsigned int pic_be16_at(const unsigned char *buf)
{
	return ((unsigned int)buf[0] << 8) | buf[1];
}

static int pic_read_byte(PicReader *reader)
{
	return reader->pos < reader->len ? reader->data[reader->pos++] : -1;
}

static int pic_read_be16(PicReader *reader)
{
	int hi;
	int lo;

	hi = pic_read_byte(reader);
	if (hi < 0)
		return -1;
	lo = pic_read_byte(reader);
	if (lo < 0)
		return -1;
	return (hi << 8) | lo;
}

static int pic_read_value(PicReader *reader, unsigned char channel,
			  unsigned char value[4])
{
	int i;
	int c;

	for (i = 0; i < 4; i++) {
		if (channel & (0x80 >> i)) {
			c = pic_read_byte(reader);
			if (c < 0)
				return -1;
			value[i] = (unsigned char)c;
		}
	}
	return 0;
}

static void pic_write_value(unsigned char channel, unsigned char *dest,
			    const unsigned char value[4])
{
	int i;

	for (i = 0; i < 4; i++) {
		if (channel & (0x80 >> i))
			dest[i] = value[i];
	}
}

static int pic_decode_row(PicReader *reader, const PicPacket *packet,
			  unsigned char *dest, int width, int stride)
{
	int left;
	int count;
	int i;
	unsigned char value[4];

	left = width;
	if (packet->type == 0) {
		for (i = 0; i < width; i++, dest += stride) {
			if (pic_read_value(reader, packet->channel, value) < 0)
				return -1;
			pic_write_value(packet->channel, dest, value);
		}
		return 0;
	}
	if (packet->type == 1) {
		while (left > 0) {
			count = pic_read_byte(reader);
			if (count < 0 ||
			    pic_read_value(reader, packet->channel, value) < 0)
				return -1;
			if (count > left)
				return -1;
			for (i = 0; i < count; i++, dest += stride)
				pic_write_value(packet->channel, dest, value);
			left -= count;
		}
		return 0;
	}
	while (left > 0) {
		count = pic_read_byte(reader);
		if (count < 0)
			return -1;
		if (count >= 128) {
			if (count == 128) {
				count = pic_read_be16(reader);
				if (count < 0)
					return -1;
			} else {
				count -= 127;
			}
			if (count > left)
				return -1;
			if (pic_read_value(reader, packet->channel, value) < 0)
				return -1;
			for (i = 0; i < count; i++, dest += stride)
				pic_write_value(packet->channel, dest, value);
		} else {
			count++;
			if (count > left)
				return -1;
			for (i = 0; i < count; i++, dest += stride) {
				if (pic_read_value(reader, packet->channel, value) < 0)
					return -1;
				pic_write_value(packet->channel, dest, value);
			}
		}
		left -= count;
	}
	return 0;
}

RImage *RLoadPIC(const char *file)
{
	unsigned char header[PIC_HEADER_SIZE];
	unsigned char *raw;
	size_t len;
	size_t nread;
	PicReader reader;
	PicPacket packets[PIC_MAX_PACKETS];
	int num_packets;
	int has_alpha;
	int width;
	int height;
	int comp;
	int chained;
	int size;
	int type;
	int channel;
	int x;
	int y;
	FILE *f;
	RImage *image;

	f = fopen(file, "rb");
	if (!f) {
		RErrorCode = RERR_OPEN;
		return NULL;
	}
	nread = fread(header, 1, sizeof(header), f);
	fclose(f);
	if (nread < sizeof(header) || !pic_header_match(header)) {
		RErrorCode = RERR_BADIMAGEFILE;
		return NULL;
	}
	width = (int)pic_be16_at(header + 92);
	height = (int)pic_be16_at(header + 94);
	if (!RImageLoadWorkingSetWithinLimits((uint64_t)width, (uint64_t)height, 4U)) {
		RErrorCode = RERR_BADIMAGEFILE;
		return NULL;
	}

	raw = RReadWholeFile(file, &len);
	if (!raw)
		return NULL;

	reader.data = raw;
	reader.len = len;
	reader.pos = 0;
	if (len < PIC_HEADER_SIZE || !pic_header_match(raw))
		goto bad;
	width = (int)pic_be16_at(raw + 92);
	height = (int)pic_be16_at(raw + 94);
	if (!RImageLoadWorkingSetWithinLimitsRetained((uint64_t)width,
						     (uint64_t)height, 4U,
						     (uint64_t)len))
		goto bad;

	reader.pos = PIC_HEADER_SIZE;
	num_packets = 0;
	has_alpha = 0;
	for (;;) {
		chained = pic_read_byte(&reader);
		size = pic_read_byte(&reader);
		type = pic_read_byte(&reader);
		channel = pic_read_byte(&reader);
		if (chained < 0 || size < 0 || type < 0 || channel < 0 ||
		    size != 8 || type > 2 || !(channel & 0xf0))
			goto bad;
		packets[num_packets].type = (unsigned char)type;
		packets[num_packets].channel = (unsigned char)channel;
		num_packets++;
		if (channel & 0x10)
			has_alpha = 1;
		if (!chained)
			break;
		if (num_packets >= PIC_MAX_PACKETS)
			goto bad;
	}

	comp = has_alpha ? 4 : 3;
	image = RCreateImage((unsigned int)width, (unsigned int)height, has_alpha);
	if (!image) {
		free(raw);
		RErrorCode = RERR_NOMEMORY;
		return NULL;
	}
	memset(image->data, 0xff,
	       (size_t)width * (size_t)height * (size_t)comp);

	for (y = 0; y < height; y++) {
		unsigned char *row;

		row = image->data + (size_t)y * (size_t)width * (size_t)comp;
		for (x = 0; x < num_packets; x++) {
			if (pic_decode_row(&reader, &packets[x], row, width, comp) < 0) {
				RReleaseImage(image);
				free(raw);
				RErrorCode = RERR_BADIMAGEFILE;
				return NULL;
			}
		}
	}

	free(raw);
	return image;

bad:
	free(raw);
	RErrorCode = RERR_BADIMAGEFILE;
	return NULL;
}
