/* load_jxr.c - load JPEG XR image from file
 *
 * Raster graphics library
 *
 * Copyright (c) 2026 Window Maker Team
 *
 *  This library is free software; you can redistribute it and/or
 *  modify it under the terms of the GNU Library General Public
 *  License as published by the Free Software Foundation; either
 *  version 2 of the License, or (at your option) any later version.
 *
 *  This library is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU Library General Public
 *  License along with this library; if not, see <https://www.gnu.org/licenses/>.
 */

#include <config.h>

#ifdef USE_JXR

#include <stdlib.h>
#include <stdio.h>
#include <string.h>

#include <JXRGlue.h>

#include "wraster.h"
#include "imgformat.h"
#include "wr_i18n.h"

/* Compatibility with older libraries */
#ifndef JXR_MAKEVERSION
#define JXR_MAKEVERSION(major, minor, patch) (((major) << 16) | ((minor) << 8) | (patch))
#endif
#ifndef JXR_VERSION
#define JXR_VERSION JXR_MAKEVERSION(1, 1, 0)
#endif

static int jxr_guid_equal(const GUID *a, const GUID *b)
{
	return memcmp(a, b, sizeof(GUID)) == 0;
}

RImage *RLoadJXR(const char *file)
{
	RImage *image = NULL;
	PKFactory *factory = NULL;
	PKCodecFactory *codec_factory = NULL;
	PKImageDecode *decoder = NULL;
	PKFormatConverter *converter = NULL;
	PKPixelFormatGUID src_format, dst_format;
	PKPixelInfo src_info;
	PKRect rect;
	I32 width, height;
	uint64_t src_bpp;
	int has_alpha, dst_bpp, use_converter;
	ERR err;

	err = PKCreateFactory(&factory, PK_SDK_VERSION);
	if (err)
		goto fail;
	err = PKCreateCodecFactory(&codec_factory, WMP_SDK_VERSION);
	if (err)
		goto fail;

#if defined(JXR_VERSION) && JXR_VERSION >= JXR_MAKEVERSION(1, 4, 0)
	/* cap single decoder allocations at the load budget */
	PKAlloc_SetLimit((size_t)RImageLoadLimit);
#endif

	err = codec_factory->CreateDecoderFromFile(file, &decoder);
	if (err)
		goto fail;

	decoder->WMP.wmiI.oOrientation = O_NONE;

	if (decoder->GetSize(decoder, &width, &height) || width < 1 || height < 1)
		goto fail;
	if (decoder->GetPixelFormat(decoder, &src_format))
		goto fail;

	src_info.pGUIDPixFmt = &src_format;
	if (PixelFormatLookup(&src_info, LOOKUP_FORWARD))
		goto fail;
	has_alpha = (src_info.grBit & PK_pixfmtHasAlpha) != 0;
	src_bpp = (uint64_t)src_info.cChannel * ((src_info.cbitUnit + 7) / 8);
	if (src_bpp == 0 || src_bpp > 16)
		src_bpp = 16;

	dst_format = has_alpha ? GUID_PKPixelFormat32bppRGBA : GUID_PKPixelFormat24bppRGB;
	dst_bpp = has_alpha ? 4 : 3;

	/* the decoder materialises its source-depth image next to the
	 * 8-bit RImage the converter writes into (the file is streamed,
	 * not retained) */
	if (!RImageLoadWorkingSetWithinLimits((uint64_t)width, (uint64_t)height,
					     src_bpp + (uint64_t)dst_bpp))
		goto fail;

	image = RCreateImage((unsigned)width, (unsigned)height, has_alpha);
	if (!image) {
		RErrorCode = RERR_NOMEMORY;
		goto done;
	}

	if (has_alpha)
		decoder->WMP.wmiSCP.uAlphaMode = 2;

	use_converter = !jxr_guid_equal(&src_format, &dst_format);
	if (use_converter) {
		err = codec_factory->CreateFormatConverter(&converter);
		if (err)
			goto fail;
		err = converter->Initialize(converter, decoder, NULL, dst_format);
		if (err)
			goto fail;
	}

	rect.X = 0;
	rect.Y = 0;
	rect.Width = width;
	rect.Height = height;
	if (use_converter)
		err = converter->Copy(converter, &rect, image->data,
				      (U32)width * (U32)dst_bpp);
	else
		err = decoder->Copy(decoder, &rect, image->data,
				    (U32)width * (U32)dst_bpp);
	if (err)
		goto fail;

	goto done;

fail:
	fprintf(stderr, _("wrlib: could not decode JPEG XR file \"%s\"\n"), file);
	if (image) {
		RReleaseImage(image);
		image = NULL;
	}
	RErrorCode = RERR_BADIMAGEFILE;

done:
	if (converter)
		converter->Release(&converter);
	if (decoder)
		decoder->Release(&decoder);
	if (codec_factory)
		codec_factory->Release(&codec_factory);
	if (factory)
		factory->Release(&factory);

	return image;
}

#endif /* USE_JXR */
