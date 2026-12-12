/*
 *  wmctrld_core - pure helpers for the wmctrld system control helper.
 *  Sysfs backlight access, wpctl output parsing, VCP reply parsing
 *  and file URL conversion. No X11, D-Bus or PipeWire types here so
 *  the unit tests can link this file directly.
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

#define _DEFAULT_SOURCE 1

#include "wconfig.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#include "wmctrld_core.h"

int wmctrld_parse_long(const char *text, long *value)
{
	char *end;
	long parsed;

	if (!text || !text[0] || !value)
		return 0;
	errno = 0;
	end = NULL;
	parsed = strtol(text, &end, 10);
	if (end == text || !end || *end != '\0' || errno == ERANGE)
		return 0;
	*value = parsed;
	return 1;
}

int wmctrld_clamp_percent(int value)
{
	if (value < 0)
		return 0;
	if (value > 100)
		return 100;
	return value;
}

static int readLongFile(const char *path, long *value)
{
	FILE *fp;
	char buf[64];
	size_t len;
	char *end;
	long parsed;

	fp = fopen(path, "r");
	if (!fp)
		return -1;
	if (!fgets(buf, sizeof(buf), fp)) {
		fclose(fp);
		return -1;
	}
	fclose(fp);
	len = strlen(buf);
	while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r' ||
			  buf[len - 1] == ' ' || buf[len - 1] == '\t')) {
		buf[--len] = '\0';
	}
	end = NULL;
	errno = 0;
	parsed = strtol(buf, &end, 10);
	if (end == buf || !end || *end != '\0' || errno == ERANGE)
		return -1;
	*value = parsed;
	return 0;
}

static void makePath(char *buf, size_t size, const char *root, const char *device,
		     const char *leaf)
{
	snprintf(buf, size, "%s/%s/%s", root, device, leaf);
}

static int cmpString(const void *a, const void *b)
{
	const char *const *sa = (const char *const *)a;
	const char *const *sb = (const char *const *)b;

	return strcmp(*sa, *sb);
}

int wmctrld_backlight_pick(const char *root, char *device, size_t device_size)
{
	DIR *dir;
	struct dirent *entry;
	char **names;
	size_t count;
	size_t cap;
	size_t i;
	int found;

	if (!root || !device || device_size == 0)
		return 0;
	dir = opendir(root);
	if (!dir)
		return 0;
	names = NULL;
	count = 0;
	cap = 0;
	while ((entry = readdir(dir)) != NULL) {
		char path[1024];
		struct stat st;
		char *copy;

		if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
			continue;
		snprintf(path, sizeof(path), "%s/%s", root, entry->d_name);
		if (stat(path, &st) != 0 || !S_ISDIR(st.st_mode))
			continue;
		if (count == cap) {
			size_t next_cap = cap ? cap * 2 : 16;
			char **next = realloc(names, next_cap * sizeof(*next));

			if (!next)
				break;
			names = next;
			cap = next_cap;
		}
		copy = malloc(strlen(entry->d_name) + 1);
		if (!copy)
			break;
		strcpy(copy, entry->d_name);
		names[count++] = copy;
	}
	closedir(dir);

	if (count > 1)
		qsort(names, count, sizeof(*names), cmpString);
	found = 0;
	for (i = 0; i < count && !found; i++) {
		char path[1024];
		long max_value;

		makePath(path, sizeof(path), root, names[i], "max_brightness");
		if (readLongFile(path, &max_value) == 0 && max_value > 0 &&
		    strlen(names[i]) < device_size) {
			strcpy(device, names[i]);
			found = 1;
		}
	}
	for (i = 0; i < count; i++)
		free(names[i]);
	free(names);
	return found;
}

static bool validBacklightDevice(const char *device)
{
	if (!device || !device[0])
		return false;
	if (strchr(device, '/') != NULL)
		return false;
	if (strcmp(device, ".") == 0 || strcmp(device, "..") == 0)
		return false;
	return true;
}

int wmctrld_backlight_read(const char *root, const char *device, int *percent)
{
	char path[1024];
	long max_value;
	long raw;
	long long scaled;

	if (!root || !validBacklightDevice(device) || !percent)
		return -1;
	makePath(path, sizeof(path), root, device, "max_brightness");
	if (readLongFile(path, &max_value) != 0 || max_value <= 0 ||
	    max_value > INT_MAX)
		return -1;
	makePath(path, sizeof(path), root, device, "brightness");
	if (readLongFile(path, &raw) != 0)
		return -1;
	if (raw < 0)
		raw = 0;
	if (raw > max_value)
		raw = max_value;
	scaled = ((long long)raw * 100 + max_value / 2) / max_value;
	*percent = wmctrld_clamp_percent((int)scaled);
	return 0;
}

int wmctrld_backlight_write(const char *root, const char *device, int percent)
{
	char path[1024];
	long max_value;
	long long raw;
	FILE *fp;

	if (!root || !validBacklightDevice(device))
		return -1;
	makePath(path, sizeof(path), root, device, "max_brightness");
	if (readLongFile(path, &max_value) != 0 || max_value <= 0 ||
	    max_value > INT_MAX)
		return -1;
	raw = ((long long)wmctrld_clamp_percent(percent) * max_value + 50) / 100;
	makePath(path, sizeof(path), root, device, "brightness");
	fp = fopen(path, "w");
	if (!fp)
		return -1;
	if (fprintf(fp, "%lld\n", raw) < 0 || fclose(fp) != 0)
		return -1;
	return 0;
}

int wmctrld_parse_wpctl(const char *output, double *fraction, int *muted)
{
	const char *at;
	char *end;
	double value;

	if (!output || !fraction || !muted)
		return 0;
	at = strstr(output, "Volume:");
	if (!at)
		return 0;
	at += strlen("Volume:");
	end = NULL;
	value = strtod(at, &end);
	if (end == at || !isfinite(value) || value < 0.0)
		return 0;
	*fraction = value;
	*muted = strstr(output, "[MUTED]") != NULL ? 1 : 0;
	return 1;
}

int wmctrld_wpctl_percent(double fraction)
{
	if (!(fraction > 0.0))
		return 0;
	if (fraction >= 1.0)
		return 100;
	return (int)(fraction * 100.0 + 0.5);
}

double wmctrld_volume_step(double fraction, int delta_percent)
{
	double next;

	if (!isfinite(fraction))
		return 0.0;
	next = fraction + (double)delta_percent / 100.0;

	if (next < 0.0)
		return 0.0;
	if (next > 1.0)
		return 1.0;
	return next;
}

static int hexValue(char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return -1;
}

char *wmctrld_file_url_to_path(const char *url)
{
	const char *path;
	char *out;
	size_t i;
	size_t o;

	if (!url || strncmp(url, "file://", 7) != 0)
		return NULL;
	path = url + 7;
	if (strncmp(path, "localhost/", 10) == 0)
		path += strlen("localhost");
	else if (path[0] != '/')
		return NULL;
	out = malloc(strlen(path) + 1);
	if (!out)
		return NULL;
	o = 0;
	for (i = 0; path[i]; i++) {
		if (path[i] == '%') {
			int hi;
			int lo;

			if (!path[i + 1] || !path[i + 2]) {
				free(out);
				return NULL;
			}
			hi = hexValue(path[i + 1]);
			lo = hexValue(path[i + 2]);
			if (hi < 0 || lo < 0) {
				free(out);
				return NULL;
			}
			out[o++] = (char)(hi * 16 + lo);
			i += 2;
		} else {
			out[o++] = path[i];
		}
	}
	out[o] = '\0';
	if (o == 0 || out[0] != '/') {
		free(out);
		return NULL;
	}
	return out;
}

int wmctrld_parse_ddcutil_vcp(const char *output, int vcp, int *percent)
{
	char needle[16];
	const char *at;
	const char *open;
	const char *close;
	char *end;
	long current;
	long maximum;
	long long scaled;

	if (!output || !percent)
		return 0;
	snprintf(needle, sizeof(needle), "VCP %02x", (unsigned int)(vcp & 0xff));
	at = NULL;
	{
		const char *cursor = output;

		while ((cursor = strcasestr(cursor, needle)) != NULL) {
			at = cursor;
			break;
		}
	}
	if (!at)
		return 0;
	open = strchr(at, '[');
	close = open ? strchr(open, ']') : NULL;
	if (open && close && close > open + 1) {
		char buf[64];
		size_t len = (size_t)(close - open - 1);

		if (len >= sizeof(buf))
			len = sizeof(buf) - 1;
		memcpy(buf, open + 1, len);
		buf[len] = '\0';
		end = NULL;
		current = strtol(buf, &end, 10);
		if (end == buf || !end)
			return 0;
		while (*end == ' ' || *end == '\t' || *end == '/')
			end++;
		maximum = strtol(end, &end, 10);
		if (maximum <= 0 || maximum > 65535 || current < 0 ||
		    current > 65535)
			return 0;
	} else {
		const char *cursor = at + strlen(needle);

		while (*cursor && !isdigit((unsigned char)*cursor) && *cursor != '-')
			cursor++;
		end = NULL;
		current = strtol(cursor, &end, 10);
		if (end == cursor || !end)
			return 0;
		while (*end == ' ' || *end == '\t' || *end == '/')
			end++;
		maximum = strtol(end, &end, 10);
		if (maximum <= 0 || maximum > 65535 || current < 0 ||
		    current > 65535)
			return 0;
	}
	scaled = ((long long)current * 100 + maximum / 2) / maximum;
	*percent = wmctrld_clamp_percent((int)scaled);
	return 1;
}
