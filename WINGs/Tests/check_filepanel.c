/*
 *  check_filepanel - unit tests for the file type suffix filter used by
 *  the open panel (W_XFileTypeMatches). Never opens a Display.
 *
 *  Copyright (c) 2026 Window Maker Team
 *
 *  This program is free software; you can redistribute it and/or modify
 *  it under the terms of the GNU Library General Public License as published by
 *  the Free Software Foundation; either version 2 of the License, or
 *  (at your option) any later version.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU Library General Public License for more details.
 *
 *  You should have received a copy of the GNU Library General Public
 *  License along with this program; if not, see <https://www.gnu.org/licenses/>.
 */

#include "wconfig.h"
#include <stdbool.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <WINGs/WUtil.h>
#include <WINGs/WINGsP.h>

static int failures;

static void check(const char *what, bool ok)
{
	printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
	if (!ok)
		failures++;
}

static const char * const images[] = { "xpm", "pnm", "pbm", "pgm", "ppm", "bmp", "tga",
			  "gif", "tif", "tiff", "png", "jpg", "jpeg", "jpe",
			  "jxl", "webp", "svg", "heif", "heic", "avif", NULL };

static void test_aliases_match_mixed_case(void)
{
	check("photo.JPG matches jpg", W_XFileTypeMatches("photo.JPG", images));
	check("photo.JPEG matches jpeg", W_XFileTypeMatches("photo.JPEG", images));
	check("photo.Jpe matches jpe", W_XFileTypeMatches("photo.Jpe", images));
	check("scan.TIF matches tif", W_XFileTypeMatches("scan.TIF", images));
	check("scan.TIFF matches tiff", W_XFileTypeMatches("scan.TIFF", images));
	check("scan.PnM matches pnm", W_XFileTypeMatches("scan.PnM", images));
	check("scan.PBM matches pbm", W_XFileTypeMatches("scan.PBM", images));
	check("scan.PGM matches pgm", W_XFileTypeMatches("scan.PGM", images));
	check("scan.PPM matches ppm", W_XFileTypeMatches("scan.PPM", images));
	check("clip.HEIF matches heif", W_XFileTypeMatches("clip.HEIF", images));
	check("clip.HEIC matches heic", W_XFileTypeMatches("clip.HEIC", images));
	check("clip.AVIF matches avif", W_XFileTypeMatches("clip.AVIF", images));
	check("clip.WebP matches webp", W_XFileTypeMatches("clip.WebP", images));
	check("clip.SVG matches svg", W_XFileTypeMatches("clip.SVG", images));
	check("clip.JXL matches jxl", W_XFileTypeMatches("clip.JXL", images));
	check("icon.XPM matches xpm", W_XFileTypeMatches("icon.XPM", images));
}

static void test_non_images_rejected(void)
{
	check("notes.txt rejected", !W_XFileTypeMatches("notes.txt", images));
	check("archive.jpegx rejected", !W_XFileTypeMatches("archive.jpegx", images));
	check("unknown double extension rejected", !W_XFileTypeMatches("backup.gz", images));
	check("no extension rejected", !W_XFileTypeMatches("noext", images));
	check("trailing dot rejected", !W_XFileTypeMatches("file.", images));
	check("leading dot only rejected", !W_XFileTypeMatches(".jpg", images));
}

static void test_null_and_empty_lists(void)
{
static const char * const only[] = { NULL };

	check("a NULL filter list matches nothing", !W_XFileTypeMatches("photo.JPG", NULL));
	check("a list with only NULL matches nothing", !W_XFileTypeMatches("photo.JPG", only));
}

int main(void)
{
	test_aliases_match_mixed_case();
	test_non_images_rejected();
	test_null_and_empty_lists();

	if (failures) {
		printf("%d FAILURES\n", failures);
		return 1;
	}
	printf("check_filepanel: all tests passed\n");
	return 0;
}
