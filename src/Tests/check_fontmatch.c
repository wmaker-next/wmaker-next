/*
 *  check_fontmatch.c
 *
 *  Window Maker window manager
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

/*
 * check_fontmatch - tests for wprefsFontMatchFamily() in
 * WPrefs.app/fontmatch.c, the fallback used when the font panel cannot
 * find a saved family in the installed font list. The fixture builds a
 * temporary fontconfig configuration that aliases a bogus family to a
 * family discovered from the active configuration, then asserts the
 * helper applies config substitution (aliases, generic families) the
 * way the matching code path requires. FcNameParse treats '-' as an
 * element separator, so the bogus names use hyphen-free tokens. Passes
 * vacuously when the machine has no usable fonts.
 */

#include "wconfig.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <limits.h>

#include <WINGs/WUtil.h>

#include <fontconfig/fontconfig.h>

#include "../../WPrefs.app/fontmatch.h"

#include "check_common.h"

static const char *bogus_family = "wmakertestbogusfamily4e8a";
static const char *unaliased_family = "wmakertestunaliasedfamily9f2c";

static char *match_family(FcConfig *cfg, const char *name, int with_config_sub)
{
	FcPattern *pat, *match;
	FcResult res;
	FcChar8 *family;
	char *out = NULL;

	pat = FcNameParse((const FcChar8 *) name);
	if (!pat)
		return NULL;
	if (with_config_sub) {
		FcConfigSubstitute(cfg, pat, FcMatchPattern);
		FcDefaultSubstitute(pat);
	} else
		FcDefaultSubstitute(pat);

	match = FcFontMatch(cfg, pat, &res);
	if (match) {
		if (FcPatternGetString(match, FC_FAMILY, 0, &family) == FcResultMatch)
			out = wstrdup((char *) family);
		FcPatternDestroy(match);
	}
	FcPatternDestroy(pat);
	return out;
}

static void xml_escape(const char *in, char *out, size_t n)
{
	size_t o = 0;
	const char *p;

	for (p = in; *p && o + 8 < n; p++) {
		const char *rep = NULL;

		switch (*p) {
		case '&':
			rep = "&amp;";
			break;
		case '<':
			rep = "&lt;";
			break;
		case '>':
			rep = "&gt;";
			break;
		case '\'':
			rep = "&apos;";
			break;
		case '"':
			rep = "&quot;";
			break;
		}
		if (rep) {
			size_t l = strlen(rep);

			memcpy(out + o, rep, l);
			o += l;
		} else
			out[o++] = *p;
	}
	out[o] = '\0';
}

static void skip_all(const char *why)
{
	printf("skip - %s\n", why);
}

int main(void)
{
	FcConfig *sys = NULL, *fix = NULL;
	FcFontSet *set;
	FcPattern *pat;
	FcObjectSet *os;
	char tmpl[] = "/tmp/wmaker-fontmatch-XXXXXX";
	char confpath[PATH_MAX + 64] = "";
	char cachepath[PATH_MAX + 64];
	char escaped[512];
	char conf[4096];
	char *target = NULL;
	char *got, *note_free;
	FILE *f;
	char *dir;
	int skipped = 0;
	int fix_current = 0;

	dir = mkdtemp(tmpl);
	if (!dir) {
		perror("mkdtemp");
		return 2;
	}
	snprintf(cachepath, sizeof(cachepath), "%s/cache", dir);
	setenv("XDG_CACHE_HOME", cachepath, 1);

	sys = FcInitLoadConfigAndFonts();
	if (!sys) {
		skip_all("fontconfig could not initialize");
		skipped = 1;
		goto done;
	}

	pat = FcPatternCreate();
	os = FcObjectSetBuild(FC_FAMILY, NULL);
	set = FcFontList(sys, pat, os);
	if (pat)
		FcPatternDestroy(pat);
	if (os)
		FcObjectSetDestroy(os);
	if (!set || set->nfont == 0) {
		if (set)
			FcFontSetDestroy(set);
		skip_all("no fonts available");
		skipped = 1;
		goto done;
	}
	FcFontSetDestroy(set);

	target = match_family(sys, "serif", 1);
	if (!target) {
		skip_all("could not resolve the generic serif family");
		skipped = 1;
		goto done;
	}

	snprintf(confpath, sizeof(confpath), "%s/fonts.conf", dir);
	xml_escape(target, escaped, sizeof(escaped));
	snprintf(conf, sizeof(conf),
		 "<?xml version=\"1.0\"?>\n"
		 "<!DOCTYPE fontconfig SYSTEM \"urn:fontconfig:fonts.dtd\">\n"
		 "<fontconfig>\n"
		 "  <include ignore_missing=\"yes\">/etc/fonts/fonts.conf</include>\n"
		 "  <alias binding=\"strong\">\n"
		 "    <family>%s</family>\n"
		 "    <prefer><family>%s</family></prefer>\n"
		 "  </alias>\n"
		 "</fontconfig>\n",
		 bogus_family, escaped);

	f = fopen(confpath, "w");
	if (!f) {
		perror(confpath);
		return 2;
	}
	fputs(conf, f);
	fclose(f);

	fix = FcConfigCreate();
	if (!fix || !FcConfigParseAndLoad(fix, (const FcChar8 *) confpath, FcTrue)
	    || !FcConfigBuildFonts(fix)) {
		skip_all("could not load the fixture configuration");
		skipped = 1;
		goto done;
	}

	pat = FcPatternCreate();
	os = FcObjectSetBuild(FC_FAMILY, NULL);
	set = FcFontList(fix, pat, os);
	if (pat)
		FcPatternDestroy(pat);
	if (os)
		FcObjectSetDestroy(os);
	if (!set || set->nfont == 0) {
		if (set)
			FcFontSetDestroy(set);
		skip_all("fixture configuration found no fonts");
		skipped = 1;
		goto done;
	}
	FcFontSetDestroy(set);

	FcConfigSetCurrent(fix);
	fix_current = 1;

	{
		FcPattern *pat;
		FcChar8 *family;
		int i, alias_seen = 0;

		pat = FcNameParse((const FcChar8 *) bogus_family);
		FcConfigSubstitute(fix, pat, FcMatchPattern);
		for (i = 0; FcPatternGetString(pat, FC_FAMILY, i, &family) == FcResultMatch; i++)
			if (strcmp((char *) family, target) == 0)
				alias_seen = 1;
		CHECK(alias_seen);
		FcPatternDestroy(pat);
	}

	got = wprefsFontMatchFamily(bogus_family);
	CHECK_STR(got, target);
	if (got)
		wfree(got);

	note_free = match_family(fix, "monospace", 1);
	got = wprefsFontMatchFamily("monospace");
	if (note_free) {
		CHECK_STR(got, note_free);
		wfree(note_free);
	}
	if (got)
		wfree(got);

	got = wprefsFontMatchFamily(unaliased_family);
	CHECK(got != NULL);
	if (got)
		wfree(got);

done:
	if (fix_current)
		FcConfigSetCurrent(sys);
	if (fix)
		FcConfigDestroy(fix);
	if (sys)
		FcConfigDestroy(sys);
	FcFini();

	wfree(target);

	unlink(confpath);
	rmdir(dir);

	if (skipped)
		return 0;
	return check_report("check_fontmatch");
}
