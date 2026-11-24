/* fontmatch.c - fontconfig fallback match for the font panel
 *
 *  WPrefs - Window Maker Preferences Program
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
 */

#include "fontmatch.h"

#include <fontconfig/fontconfig.h>

#include <WINGs/WUtil.h>

char *wprefsFontMatchFamily(const char *font)
{
	FcPattern *pat, *matchpat, *match;
	FcResult result;
	FcChar8 *name;
	char *family = NULL;

	pat = FcNameParse((const FcChar8 *) font);
	if (!pat)
		return NULL;

	matchpat = FcPatternDuplicate(pat);
	FcPatternDestroy(pat);
	if (!matchpat)
		return NULL;

	FcConfigSubstitute(NULL, matchpat, FcMatchPattern);
	FcDefaultSubstitute(matchpat);

	match = FcFontMatch(NULL, matchpat, &result);
	if (match) {
		if (FcPatternGetString(match, FC_FAMILY, 0, &name) == FcResultMatch)
			family = wstrdup((char *) name);
		FcPatternDestroy(match);
	}
	FcPatternDestroy(matchpat);

	return family;
}
