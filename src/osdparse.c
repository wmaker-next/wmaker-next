/*
 *  osdparse - pure parser for the osd-display/osd-audio/osd-media/osd-hide
 *  IPC verbs. No X11 or screen state is touched here so the unit tests
 *  can exercise validation headlessly.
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

#include "wconfig.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include <WINGs/WINGs.h>
#include <WINGs/WUtil.h>

#include "osdparse.h"

#define LABEL_MAX_BYTES 128
#define TEXT_MAX_BYTES 512
#define OUTPUT_MAX_BYTES 32
#define ART_MAX_BYTES 1024

static int utf8Step(const unsigned char *s, int remaining)
{
	unsigned char c = *s;
	int step = 1;
	int i;

	if (c >= 0x80) {
		if ((c & 0xe0) == 0xc0)
			step = 2;
		else if ((c & 0xf0) == 0xe0)
			step = 3;
		else if ((c & 0xf8) == 0xf0)
			step = 4;
	}
	if (step > remaining)
		return 1;
	for (i = 1; i < step; i++) {
		if (((unsigned char)s[i] & 0xc0) != 0x80)
			return 1;
	}
	return step;
}

static unsigned long utf8Decode(const unsigned char *s, int step)
{
	if (step == 1)
		return s[0];
	if (step == 2)
		return ((s[0] & 0x1f) << 6) | (s[1] & 0x3f);
	if (step == 3)
		return ((s[0] & 0x0f) << 12) | ((s[1] & 0x3f) << 6) | (s[2] & 0x3f);
	return ((s[0] & 0x07) << 18) | ((s[1] & 0x3f) << 12) | ((s[2] & 0x3f) << 6) | (s[3] & 0x3f);
}

/* Truncate to max_bytes at a codepoint boundary, then replace C0 and
 * C1 controls with a space. */
static char *sanitizeText(const char *text, int max_bytes)
{
	int len = (int)strlen(text);
	int cut = 0;
	int i = 0;
	char *out;
	int o = 0;

	while (i < len) {
		int step = utf8Step((const unsigned char *)text + i, len - i);

		if (i + step > max_bytes)
			break;
		i += step;
		cut = i;
	}
	out = wmalloc(cut + 1);
	i = 0;
	while (i < cut) {
		int step = utf8Step((const unsigned char *)text + i, cut - i);
		unsigned long cp = utf8Decode((const unsigned char *)text + i, step);

		if (cp <= 0x1f || (cp >= 0x7f && cp <= 0x9f)) {
			out[o++] = ' ';
		} else {
			memcpy(out + o, text + i, step);
			o += step;
		}
		i += step;
	}
	out[o] = '\0';
	return out;
}

static int tokenPresent(const char *token)
{
	return token && token[0] && strcmp(token, "-") != 0;
}

/* Returns 1 with *value set, 0 for the "-" absent token, -1 to reject. */
static int parsePercent(const char *token, int *value)
{
	char *end;
	long v;

	if (!token)
		return -1;
	if (strcmp(token, "-") == 0)
		return 0;
	if (!isdigit((unsigned char)token[0]))
		return -1;
	errno = 0;
	end = NULL;
	v = strtol(token, &end, 10);
	if (end == token || !end || *end != '\0' || errno == ERANGE || v < 0 || v > 100)
		return -1;
	*value = (int)v;
	return 1;
}

static const char *argString(WMPropList *cmd, int index)
{
	WMPropList *item = WMGetFromPLArray(cmd, index);

	if (!item || !WMIsPLString(item))
		return NULL;
	return WMGetFromPLString(item);
}

static int failWith(char **err, const char *msg)
{
	if (err)
		*err = wstrdup(msg);
	return 0;
}

static int parseDisplay(WMPropList *cmd, WOSDParsedCommand *out, char **err)
{
	const char *bright = argString(cmd, 1);
	const char *contrast = argString(cmd, 2);
	const char *output = argString(cmd, 3);
	const char *label = argString(cmd, 4);
	int bv = -1;
	int cv = -1;
	int bp;
	int cp;

	if (!bright || !contrast || !output || !label)
		return failWith(err, "osd-display: arguments must be strings");
	bp = parsePercent(bright, &bv);
	cp = parsePercent(contrast, &cv);
	if (bp < 0 || cp < 0)
		return failWith(err, "osd-display: percent must be an integer 0..100 or -");
	if (!bp && !cp && !tokenPresent(label))
		return failWith(err, "osd-display: need brightness, contrast or label");
	if (tokenPresent(output) && (int)strlen(output) > OUTPUT_MAX_BYTES)
		return failWith(err, "osd-display: output name too long");

	out->control.kind = WOSD_CONTROL_DISPLAY;
	out->control.title = tokenPresent(label) ? sanitizeText(label, LABEL_MAX_BYTES)
						 : wstrdup("Brightness");
	out->control.value = bp ? bv : -1;
	out->control.value2 = cp ? cv : -1;
	out->output = tokenPresent(output) ? wstrdup(output) : NULL;
	return 1;
}

static int parseAudio(WMPropList *cmd, WOSDParsedCommand *out, char **err)
{
	const char *volume = argString(cmd, 1);
	const char *mute = argString(cmd, 2);
	const char *label = argString(cmd, 3);
	int vv = -1;
	int vp;
	int mute_present = 0;
	int mute_yes = 0;

	if (!volume || !mute || !label)
		return failWith(err, "osd-audio: arguments must be strings");
	vp = parsePercent(volume, &vv);
	if (vp < 0)
		return failWith(err, "osd-audio: percent must be an integer 0..100 or -");
	if (tokenPresent(mute)) {
		if (strcasecmp(mute, "YES") == 0) {
			mute_present = 1;
			mute_yes = 1;
		} else if (strcasecmp(mute, "NO") == 0) {
			mute_present = 1;
		} else {
			return failWith(err, "osd-audio: mute must be YES, NO or -");
		}
	}
	if (!vp && !mute_present && !tokenPresent(label))
		return failWith(err, "osd-audio: need volume, mute or label");

	out->control.kind = WOSD_CONTROL_AUDIO;
	out->control.title = tokenPresent(label) ? sanitizeText(label, LABEL_MAX_BYTES)
						 : wstrdup("Volume");
	out->control.status = mute_yes ? wstrdup("Muted") : NULL;
	out->control.value = vp ? vv : -1;
	out->control.value2 = -1;
	return 1;
}

static char *joinSubtitle(const char *artist, const char *album)
{
	size_t need;
	char *joined;

	if (artist && album) {
		need = strlen(artist) + 3 + strlen(album) + 1;
		joined = wmalloc(need);
		snprintf(joined, need, "%s - %s", artist, album);
		return joined;
	}
	if (artist)
		return wstrdup(artist);
	if (album)
		return wstrdup(album);
	return NULL;
}

static int parseMedia(WMPropList *cmd, WOSDParsedCommand *out, char **err)
{
	const char *state = argString(cmd, 1);
	const char *title = argString(cmd, 2);
	const char *artist = argString(cmd, 3);
	const char *album = argString(cmd, 4);
	const char *art = argString(cmd, 5);
	char *artist_clean = NULL;
	char *album_clean = NULL;
	const char *state_name;

	if (!state || !title || !artist || !album || !art)
		return failWith(err, "osd-media: arguments must be strings");
	if (strcasecmp(state, "playing") == 0)
		state_name = "Playing";
	else if (strcasecmp(state, "paused") == 0)
		state_name = "Paused";
	else if (strcasecmp(state, "stopped") == 0)
		state_name = "Stopped";
	else
		return failWith(err, "osd-media: state must be playing, paused or stopped");
	if (tokenPresent(art) && (int)strlen(art) > ART_MAX_BYTES)
		return failWith(err, "osd-media: art path too long");

	if (tokenPresent(artist))
		artist_clean = sanitizeText(artist, TEXT_MAX_BYTES);
	if (tokenPresent(album))
		album_clean = sanitizeText(album, TEXT_MAX_BYTES);

	out->control.kind = WOSD_CONTROL_MEDIA;
	out->control.title = tokenPresent(title) ? sanitizeText(title, TEXT_MAX_BYTES)
						 : wstrdup("Unknown title");
	out->control.subtitle = joinSubtitle(artist_clean, album_clean);
	out->control.status = wstrdup(state_name);
	out->control.value = -1;
	out->control.value2 = -1;
	out->art = tokenPresent(art) ? wstrdup(art) : NULL;
	if (artist_clean)
		wfree(artist_clean);
	if (album_clean)
		wfree(album_clean);
	return 1;
}

static int parseHide(WMPropList *cmd, WOSDParsedCommand *out, char **err)
{
	const char *kind = argString(cmd, 1);

	if (!kind)
		return failWith(err, "osd-hide: argument must be a string");
	out->is_hide = 1;
	out->control.kind = WOSD_CONTROL_NONE;
	out->control.value = -1;
	out->control.value2 = -1;
	if (strcasecmp(kind, "all") == 0) {
		out->hide_all = 1;
	} else if (strcasecmp(kind, "display") == 0) {
		out->hide_kind = WOSD_CONTROL_DISPLAY;
	} else if (strcasecmp(kind, "audio") == 0) {
		out->hide_kind = WOSD_CONTROL_AUDIO;
	} else if (strcasecmp(kind, "media") == 0) {
		out->hide_kind = WOSD_CONTROL_MEDIA;
	} else {
		out->is_hide = 0;
		return failWith(err, "osd-hide: kind must be display, audio, media or all");
	}
	return 1;
}

int wOSDParseCommand(WMPropList *cmd, WOSDParsedCommand *out, char **err)
{
	const char *verb;
	int count;

	if (err)
		*err = NULL;
	if (!out)
		return failWith(err, "osd: internal error");
	memset(out, 0, sizeof(*out));
	out->control.kind = WOSD_CONTROL_NONE;
	out->control.value = -1;
	out->control.value2 = -1;
	if (!cmd || !WMIsPLArray(cmd))
		return failWith(err, "osd: command must be an array");
	count = WMGetPropListItemCount(cmd);
	if (count < 1)
		return failWith(err, "osd: empty command");
	verb = argString(cmd, 0);
	if (!verb)
		return failWith(err, "osd: verb must be a string");

	if (strcmp(verb, "osd-display") == 0) {
		if (count != 5) {
			wOSDParsedFree(out);
			return failWith(err, "osd-display: expected 4 arguments");
		}
		if (!parseDisplay(cmd, out, err)) {
			wOSDParsedFree(out);
			return 0;
		}
	} else if (strcmp(verb, "osd-audio") == 0) {
		if (count != 4) {
			wOSDParsedFree(out);
			return failWith(err, "osd-audio: expected 3 arguments");
		}
		if (!parseAudio(cmd, out, err)) {
			wOSDParsedFree(out);
			return 0;
		}
	} else if (strcmp(verb, "osd-media") == 0) {
		if (count != 6) {
			wOSDParsedFree(out);
			return failWith(err, "osd-media: expected 5 arguments");
		}
		if (!parseMedia(cmd, out, err)) {
			wOSDParsedFree(out);
			return 0;
		}
	} else if (strcmp(verb, "osd-hide") == 0) {
		if (count != 2) {
			wOSDParsedFree(out);
			return failWith(err, "osd-hide: expected 1 argument");
		}
		if (!parseHide(cmd, out, err)) {
			wOSDParsedFree(out);
			return 0;
		}
	} else {
		return failWith(err, "osd: unknown verb");
	}
	return 1;
}

void wOSDParsedFree(WOSDParsedCommand *parsed)
{
	if (!parsed)
		return;
	if (parsed->control.title)
		wfree((char *)parsed->control.title);
	if (parsed->control.subtitle)
		wfree((char *)parsed->control.subtitle);
	if (parsed->control.status)
		wfree((char *)parsed->control.status);
	if (parsed->output)
		wfree(parsed->output);
	if (parsed->art)
		wfree(parsed->art);
	memset(parsed, 0, sizeof(*parsed));
	parsed->control.kind = WOSD_CONTROL_NONE;
	parsed->control.value = -1;
	parsed->control.value2 = -1;
}
