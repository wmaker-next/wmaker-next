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

#ifndef WMCOMPD_CONFIG_H
#define WMCOMPD_CONFIG_H

#include <stdbool.h>
#include <stdint.h>

#define WMCOMPOSITOR_DOMAIN "WCompositor"

struct wmc_config {
	/* unredirection (full-root, rectangular, opaque) */
	bool unredirect_fullscreen;
	long unredirect_delay_ms;

	/* paint only the accumulated damage region. NO forces a full
	 * repaint every frame as an escape hatch for buggy clients or
	 * drivers */
	bool use_damage;

	/* tear the root redirection down and paint nothing until
	 * reenabled. The daemon keeps running and obeys reloads */
	bool disable_composite;

	/* shadows */
	bool show_frame_shadow;
	bool show_dock_shadow;
	bool show_popup_shadow;
	bool show_notification_shadow;
	int shadow_opacity;		/* percent 0..100 */
	int shadow_offset_x;		/* pixels */
	int shadow_offset_y;		/* pixels */
	uint32_t shadow_color;		/* RGB */

	/* opacity rules, percent 0..100, 100 disables the factor */
	int inactive_opacity;
	int move_opacity;
	int resize_opacity;
	int popup_opacity;
	/* darken unfocused regular windows toward black instead of
	 * fading them; 0 disables and keeps the InactiveOpacity rule */
	int inactive_dim;

	/* read _NET_WM_WINDOW_OPACITY from the client when the frame
	 * carries none. Useful under window managers that do not forward
	 * the property to the frame */
	bool detect_client_opacity;

	/* exit when wmaker stays unreachable (crashed or killed without
	 * broadcasting shutdown); minutes, 0 disables */
	long exit_without_wmaker_minutes;

	/* WM-side keys parsed for completeness and strictness, unused here */
	int opacity_scroll_step;
	bool horiz_scroll_opacity;
};

void wmc_config_defaults(struct wmc_config *cfg);

/* Load the WCompositor domain over the previous values, every present
 * key is strictly validated (full-string, finite, range) and invalid
 * keys keep the previous valid value. Returns 0 when the user domain
 * was loaded, 1 when the global domain was loaded, -1 when nothing was
 * loaded. A present-but-broken user domain returns -1 and never falls
 * back to the global one, so callers can keep their current settings */
int wmc_config_load(struct wmc_config *cfg);

/* pure helper exposed for tests: parse one file into cfg (same
 * retain-on-invalid semantics as wmc_config_load) */
int wmc_config_load_file(struct wmc_config *cfg, const char *path);

#endif /* WMCOMPD_CONFIG_H */
