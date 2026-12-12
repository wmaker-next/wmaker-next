/*
 *  check_osd_control.c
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
 *
 *  Pattern follows check_geometry.c: compile the test plus the pure
 *  parser source, link against libWUtil.
 */

#include "wconfig.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <WINGs/WINGs.h>
#include <WINGs/WUtil.h>

#include "../osdparse.h"

#include "check_common.h"

static WMPropList *cmdOf(int count, const char *const *items)
{
	WMPropList *array;
	int i;

	array = WMCreatePLArray(NULL);
	for (i = 0; i < count; i++) {
		WMPropList *item = WMCreatePLString(items[i]);

		WMAddToPLArray(array, item);
		WMReleasePropList(item);
	}
	return array;
}

static int parseItems(int count, const char *const *items, WOSDParsedCommand *out)
{
	WMPropList *cmd;
	char *err;
	int ok;

	cmd = cmdOf(count, items);
	err = NULL;
	ok = wOSDParseCommand(cmd, out, &err);
	if (err)
		wfree(err);
	WMReleasePropList(cmd);
	return ok;
}

static void test_display(void)
{
	WOSDParsedCommand parsed;
	static const char *const full[] = { "osd-display", "70", "-", "DP-1", "Brightness" };
	static const char *const contrast_only[] = { "osd-display", "-", "55", "-", "-" };
	static const char *const unavailable[] = { "osd-display", "-", "-", "-", "Brightness unavailable" };
	static const char *const bounds_low[] = { "osd-display", "0", "100", "-", "-" };
	static const char *const bounds_high[] = { "osd-display", "100", "0", "-", "-" };

	CHECK(parseItems(5, full, &parsed));
	CHECK(parsed.control.kind == WOSD_CONTROL_DISPLAY);
	CHECK(parsed.control.value == 70);
	CHECK(parsed.control.value2 == -1);
	CHECK_STR(parsed.output, "DP-1");
	CHECK_STR(parsed.control.title, "Brightness");
	wOSDParsedFree(&parsed);

	CHECK(parseItems(5, contrast_only, &parsed));
	CHECK(parsed.control.value == -1);
	CHECK(parsed.control.value2 == 55);
	CHECK(parsed.output == NULL);
	CHECK_STR(parsed.control.title, "Brightness");
	wOSDParsedFree(&parsed);

	CHECK(parseItems(5, unavailable, &parsed));
	CHECK(parsed.control.value == -1);
	CHECK(parsed.control.value2 == -1);
	CHECK_STR(parsed.control.title, "Brightness unavailable");
	wOSDParsedFree(&parsed);

	CHECK(parseItems(5, bounds_low, &parsed));
	CHECK(parsed.control.value == 0 && parsed.control.value2 == 100);
	wOSDParsedFree(&parsed);
	CHECK(parseItems(5, bounds_high, &parsed));
	CHECK(parsed.control.value == 100 && parsed.control.value2 == 0);
	wOSDParsedFree(&parsed);
}

static void test_display_rejects(void)
{
	WOSDParsedCommand parsed;
	static const char *const bad_percents[] = {
		"101", "-1", "5x", "", "999999999999999999999", "+5x", " 5", "5 "
	};
	static const char *const no_value[] = { "osd-display", "-", "-", "-", "-" };
	static const char *const long_output[] = {
		"osd-display", "10", "-", "123456789012345678901234567890123", "-"
	};
	static const char *const max_output[] = {
		"osd-display", "10", "-", "12345678901234567890123456789012", "-"
	};
	static const char *const extra[] = { "osd-display", "10", "-", "-", "-", "extra" };
	static const char *const missing[] = { "osd-display", "10", "-" };
	size_t i;

	for (i = 0; i < sizeof(bad_percents) / sizeof(bad_percents[0]); i++) {
		const char *const items[] = { "osd-display", bad_percents[i], "-", "-", "-" };

		CHECK(!parseItems(5, items, &parsed));
	}
	CHECK(!parseItems(5, no_value, &parsed));
	CHECK(!parseItems(5, long_output, &parsed));
	CHECK(parseItems(5, max_output, &parsed));
	wOSDParsedFree(&parsed);
	CHECK(!parseItems(6, extra, &parsed));
	CHECK(!parseItems(3, missing, &parsed));
}

static void test_audio(void)
{
	WOSDParsedCommand parsed;
	static const char *const muted[] = { "osd-audio", "42", "yes", "-" };
	static const char *const unmuted[] = { "osd-audio", "42", "NO", "Volume" };
	static const char *const mute_only[] = { "osd-audio", "-", "YES", "-" };
	static const char *const unavailable[] = { "osd-audio", "-", "-", "Volume unavailable" };
	static const char *const bad_mute[] = { "osd-audio", "42", "maybe", "-" };
	static const char *const no_value[] = { "osd-audio", "-", "-", "-" };

	CHECK(parseItems(4, muted, &parsed));
	CHECK(parsed.control.kind == WOSD_CONTROL_AUDIO);
	CHECK(parsed.control.value == 42);
	CHECK_STR(parsed.control.status, "Muted");
	CHECK_STR(parsed.control.title, "Volume");
	wOSDParsedFree(&parsed);

	CHECK(parseItems(4, unmuted, &parsed));
	CHECK(parsed.control.status == NULL);
	wOSDParsedFree(&parsed);

	CHECK(parseItems(4, mute_only, &parsed));
	CHECK(parsed.control.value == -1);
	CHECK_STR(parsed.control.status, "Muted");
	wOSDParsedFree(&parsed);

	CHECK(parseItems(4, unavailable, &parsed));
	CHECK(parsed.control.value == -1);
	CHECK(parsed.control.status == NULL);
	CHECK_STR(parsed.control.title, "Volume unavailable");
	wOSDParsedFree(&parsed);

	CHECK(!parseItems(4, bad_mute, &parsed));
	CHECK(!parseItems(4, no_value, &parsed));
}

static void test_media(void)
{
	WOSDParsedCommand parsed;
	static const char *const full[] = {
		"osd-media", "playing", "Song", "Artist", "Album", "/tmp/art.png"
	};
	static const char *const sparse[] = { "osd-media", "PAUSED", "-", "-", "-", "-" };
	static const char *const artist_only[] = { "osd-media", "Stopped", "-", "Singer", "-", "-" };
	static const char *const bad_state[] = { "osd-media", "buffering", "-", "-", "-", "-" };

	CHECK(parseItems(6, full, &parsed));
	CHECK(parsed.control.kind == WOSD_CONTROL_MEDIA);
	CHECK_STR(parsed.control.title, "Song");
	CHECK_STR(parsed.control.subtitle, "Artist - Album");
	CHECK_STR(parsed.control.status, "Playing");
	CHECK_STR(parsed.art, "/tmp/art.png");
	CHECK(parsed.control.value == -1);
	wOSDParsedFree(&parsed);

	CHECK(parseItems(6, sparse, &parsed));
	CHECK_STR(parsed.control.title, "Unknown title");
	CHECK(parsed.control.subtitle == NULL);
	CHECK_STR(parsed.control.status, "Paused");
	CHECK(parsed.art == NULL);
	wOSDParsedFree(&parsed);

	CHECK(parseItems(6, artist_only, &parsed));
	CHECK_STR(parsed.control.subtitle, "Singer");
	CHECK_STR(parsed.control.status, "Stopped");
	wOSDParsedFree(&parsed);

	CHECK(!parseItems(6, bad_state, &parsed));
}

static void test_hide(void)
{
	WOSDParsedCommand parsed;
	static const char *const media[] = { "osd-hide", "media" };
	static const char *const all[] = { "osd-hide", "ALL" };
	static const char *const bad[] = { "osd-hide", "everything" };
	static const char *const extra[] = { "osd-hide", "all", "extra" };

	CHECK(parseItems(2, media, &parsed));
	CHECK(parsed.is_hide && !parsed.hide_all);
	CHECK(parsed.hide_kind == WOSD_CONTROL_MEDIA);
	wOSDParsedFree(&parsed);

	CHECK(parseItems(2, all, &parsed));
	CHECK(parsed.is_hide && parsed.hide_all);
	wOSDParsedFree(&parsed);

	CHECK(!parseItems(2, bad, &parsed));
	CHECK(!parseItems(3, extra, &parsed));
}

static void test_non_string_element(void)
{
	WMPropList *cmd;
	WMPropList *inner;
	WOSDParsedCommand parsed;
	char *err;
	int ok;

	inner = WMCreatePLArray(NULL);
	cmd = WMCreatePLArray(NULL);
	{
		WMPropList *verb = WMCreatePLString("osd-display");
		WMPropList *value = WMCreatePLString("10");
		WMPropList *dash1 = WMCreatePLString("-");

		WMAddToPLArray(cmd, verb);
		WMAddToPLArray(cmd, value);
		WMAddToPLArray(cmd, dash1);
		WMAddToPLArray(cmd, inner);
		WMAddToPLArray(cmd, dash1);
		WMReleasePropList(verb);
		WMReleasePropList(value);
		WMReleasePropList(dash1);
	}
	err = NULL;
	ok = wOSDParseCommand(cmd, &parsed, &err);
	CHECK(!ok);
	if (err)
		wfree(err);
	WMReleasePropList(cmd);
	WMReleasePropList(inner);
}

static void test_text_sanitizing(void)
{
	WOSDParsedCommand parsed;
	char long_label[512];
	char long_title[700];
	size_t i;
	const char *const controls[] = { "osd-audio", "-", "-", "A\tB\nC\x7f\xc2\x80\x44" };

	for (i = 0; i < 200; i++) {
		long_label[i * 2] = '\xc3';
		long_label[i * 2 + 1] = '\xa9';
	}
	long_label[400] = '\0';
	{
		const char *const items[] = { "osd-audio", "-", "-", long_label };

		CHECK(parseItems(4, items, &parsed));
		CHECK(strlen(parsed.control.title) <= 128);
		CHECK(strlen(parsed.control.title) % 2 == 0);
		CHECK(strlen(parsed.control.title) == 128);
		wOSDParsedFree(&parsed);
	}

	for (i = 0; i < 600; i++)
		long_title[i] = 'a';
	long_title[600] = '\0';
	{
		const char *const items[] = { "osd-media", "playing", long_title, "-", "-", "-" };

		CHECK(parseItems(6, items, &parsed));
		CHECK(strlen(parsed.control.title) == 512);
		wOSDParsedFree(&parsed);
	}

	CHECK(parseItems(4, controls, &parsed));
	CHECK_STR(parsed.control.title, "A B C  D");
	wOSDParsedFree(&parsed);
}

static void test_art_length(void)
{
	WOSDParsedCommand parsed;
	char art[1200];
	const char *const items[] = { "osd-media", "playing", "-", "-", "-", art };

	memset(art, 'a', sizeof(art) - 1);
	art[sizeof(art) - 1] = '\0';
	art[1025] = '\0';
	CHECK(!parseItems(6, items, &parsed));
	art[1024] = '\0';
	CHECK(parseItems(6, items, &parsed));
	CHECK(parsed.art && strlen(parsed.art) == 1024);
	wOSDParsedFree(&parsed);
}

int main(void)
{
	test_display();
	test_display_rejects();
	test_audio();
	test_media();
	test_hide();
	test_non_string_element();
	test_text_sanitizing();
	test_art_length();
	return check_report("check_osd_control");
}
