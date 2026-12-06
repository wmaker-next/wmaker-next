/*
 *  wmcompd_config - WMCompositor domain parsing for wmcompd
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

#include "config.h"

#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include <WINGs/WUtil.h>

#include "wmcompd_config.h"

#define OFFSET_LIMIT 256

void wmc_config_defaults(struct wmc_config *cfg)
{
	memset(cfg, 0, sizeof(*cfg));
	cfg->unredirect_fullscreen = true;
	cfg->unredirect_delay_ms = 0;
	cfg->use_damage = true;
	cfg->disable_composite = false;
	cfg->show_frame_shadow = true;
	cfg->show_dock_shadow = true;
	cfg->show_popup_shadow = true;
	cfg->show_notification_shadow = false;
	cfg->shadow_opacity = 50;
	cfg->shadow_offset_x = 4;
	cfg->shadow_offset_y = 4;
	cfg->shadow_color = 0x000000;
	cfg->inactive_opacity = 75;
	cfg->move_opacity = 100;
	cfg->resize_opacity = 100;
	cfg->popup_opacity = 100;
	cfg->inactive_dim = 0;
	cfg->detect_client_opacity = false;
	cfg->opacity_scroll_step = 5;
	cfg->horiz_scroll_opacity = false;
	cfg->exit_without_wmaker_minutes = 10;
}

static bool parse_bool(const char *s, bool *out)
{
	/* one shared strict interpretation with the WPrefs readers */
	return WMParseBoolString(s, out);
}

static bool parse_long_strict(const char *s, long lo, long hi, long *out)
{
	const char *p;
	char *end;
	long v;

	if (!s || !*s)
		return false;
	for (p = s; *p; p++)
		if (*p != '-' && (*p < '0' || *p > '9'))
			return false;
	if (s[0] == '-' && s[1] == '\0')
		return false;
	errno = 0;
	v = strtol(s, &end, 10);
	if (errno != 0 || !end || *end != '\0')
		return false;
	if (v < lo || v > hi)
		return false;
	*out = v;
	return true;
}

static bool parse_percent(const char *s, int *out)
{
	long v;

	if (!parse_long_strict(s, 0, 100, &v))
		return false;
	*out = (int)v;
	return true;
}

/* "#rrggbb" (leading '#' required), case insensitive */
static bool parse_color(const char *s, uint32_t *out)
{
	uint32_t rgb[3];
	int i, j;

	if (!s || s[0] != '#' || strlen(s) != 7)
		return false;
	for (i = 0; i < 3; i++) {
		uint32_t c = 0;

		for (j = 0; j < 2; j++) {
			char ch = s[1 + i * 2 + j];
			int d;

			if (ch >= '0' && ch <= '9')
				d = ch - '0';
			else if (ch >= 'a' && ch <= 'f')
				d = ch - 'a' + 10;
			else if (ch >= 'A' && ch <= 'F')
				d = ch - 'A' + 10;
			else
				return false;
			c = (c << 4) | (uint32_t)d;
		}
		rgb[i] = c;
	}
	*out = (rgb[0] << 16) | (rgb[1] << 8) | rgb[2];
	return true;
}

static const char *get_str(WMPropList *domain, const char *name, WMPropList **out_v)
{
	WMPropList *v;

	v = WMGetFromPLDictionaryByName(domain, name);
	if (out_v)
		*out_v = v;
	if (!v || !WMIsPLString(v))
		return NULL;
	return WMGetFromPLString(v);
}

static void load_from_domain(struct wmc_config *cfg, WMPropList *domain)
{
	const char *s;
	long l;
	bool b;
	int i;

	s = get_str(domain, "UnredirectFullscreen", NULL);
	if (s && parse_bool(s, &b))
		cfg->unredirect_fullscreen = b;
	s = get_str(domain, "UnredirectDelayMs", NULL);
	if (s && parse_long_strict(s, 0, 60000, &l))
		cfg->unredirect_delay_ms = l;
	s = get_str(domain, "UseDamage", NULL);
	if (s && parse_bool(s, &b))
		cfg->use_damage = b;
	s = get_str(domain, "DisableComposite", NULL);
	if (s && parse_bool(s, &b))
		cfg->disable_composite = b;

	s = get_str(domain, "ShowFrameShadow", NULL);
	if (s && parse_bool(s, &b))
		cfg->show_frame_shadow = b;
	s = get_str(domain, "ShowDockShadow", NULL);
	if (s && parse_bool(s, &b))
		cfg->show_dock_shadow = b;
	s = get_str(domain, "ShowPopupShadow", NULL);
	if (s && parse_bool(s, &b))
		cfg->show_popup_shadow = b;
	s = get_str(domain, "ShowNotificationShadow", NULL);
	if (s && parse_bool(s, &b))
		cfg->show_notification_shadow = b;

	s = get_str(domain, "ShadowOpacity", NULL);
	if (s && parse_percent(s, &i))
		cfg->shadow_opacity = i;
	s = get_str(domain, "ShadowOffsetX", NULL);
	if (s && parse_long_strict(s, -OFFSET_LIMIT, OFFSET_LIMIT, &l))
		cfg->shadow_offset_x = (int)l;
	s = get_str(domain, "ShadowOffsetY", NULL);
	if (s && parse_long_strict(s, -OFFSET_LIMIT, OFFSET_LIMIT, &l))
		cfg->shadow_offset_y = (int)l;
	s = get_str(domain, "ShadowColor", NULL);
	if (s) {
		uint32_t c;

		if (parse_color(s, &c))
			cfg->shadow_color = c;
	}

	s = get_str(domain, "InactiveOpacity", NULL);
	if (s && parse_percent(s, &i))
		cfg->inactive_opacity = i;
	s = get_str(domain, "DetectClientOpacity", NULL);
	if (s && parse_bool(s, &b))
		cfg->detect_client_opacity = b;
	s = get_str(domain, "InactiveDim", NULL);
	if (s && parse_percent(s, &i))
		cfg->inactive_dim = i;
	s = get_str(domain, "MoveOpacity", NULL);
	if (s && parse_percent(s, &i))
		cfg->move_opacity = i;
	s = get_str(domain, "ResizeOpacity", NULL);
	if (s && parse_percent(s, &i))
		cfg->resize_opacity = i;
	s = get_str(domain, "PopupOpacity", NULL);
	if (s && parse_percent(s, &i))
		cfg->popup_opacity = i;

	s = get_str(domain, "OpacityScrollStep", NULL);
	if (s && parse_percent(s, &i) && i >= 1)
		cfg->opacity_scroll_step = i;
	s = get_str(domain, "HorizScrollOpacity", NULL);
	if (s && parse_bool(s, &b))
		cfg->horiz_scroll_opacity = b;

	s = get_str(domain, "ExitWithoutWmakerMinutes", NULL);
	if (s && parse_long_strict(s, 0, 10080, &l))
		cfg->exit_without_wmaker_minutes = l;
}

int wmc_config_load_file(struct wmc_config *cfg, const char *path)
{
	struct wmc_config new_cfg = *cfg;
	WMPropList *domain;

	domain = WMReadPropListFromFile(path);
	if (!domain)
		return -1;
	if (!WMIsPLDictionary(domain)) {
		WMReleasePropList(domain);
		return -1;
	}
	load_from_domain(&new_cfg, domain);
	*cfg = new_cfg;
	WMReleasePropList(domain);
	return 0;
}

int wmc_config_load(struct wmc_config *cfg)
{
	char *path;

	path = wdefaultspathfordomain(WMCOMPOSITOR_DOMAIN);
	if (path) {
		bool existed = access(path, F_OK) == 0;
		int rc = wmc_config_load_file(cfg, path);

		if (rc == 0) {
			fprintf(stderr, "loaded WCompositor domain from %s "
				"(frame shadows %s, fullscreen unredirect %s)\n",
				path, cfg->show_frame_shadow ? "on" : "off",
				cfg->unredirect_fullscreen ? "on" : "off");
			wfree(path);
			return 0;
		}
		if (existed) {
			/* present but unreadable or invalid: keep the
			 * caller's settings, do not fall back to the
			 * global domain */
			fprintf(stderr, "cannot read WCompositor domain from %s, "
				"keeping current settings\n", path);
			wfree(path);
			return -1;
		}
		/* absent: use the global domain */
		wfree(path);
	}
	path = wglobaldefaultspathfordomain(WMCOMPOSITOR_DOMAIN);
	if (path) {
		int rc = wmc_config_load_file(cfg, path);

		if (rc == 0)
			fprintf(stderr, "loaded global WCompositor domain from %s\n",
				path);
		else
			fprintf(stderr, "cannot read global WCompositor domain from %s, "
				"keeping current settings\n", path);
		wfree(path);
		return rc == 0 ? 1 : -1;
	}
	fprintf(stderr, "no WCompositor domain found, using built-in defaults\n");
	return -1;
}
