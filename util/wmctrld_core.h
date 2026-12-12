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

#ifndef WMCTRLD_CORE_H
#define WMCTRLD_CORE_H

#include <stddef.h>

/* Strict whole-token decimal parse. Returns 1 on success. */
int wmctrld_parse_long(const char *text, long *value);

/* Clamp to 0..100. */
int wmctrld_clamp_percent(int value);

/* Pick the first backlight device in sorted order below root with a
 * readable max_brightness above zero. Returns 1 and copies the device
 * name, or 0 when no usable device exists. */
int wmctrld_backlight_pick(const char *root, char *device, size_t device_size);

/* Read the current brightness percent, rounded. Returns 0 on success. */
int wmctrld_backlight_read(const char *root, const char *device, int *percent);

/* Write a percent. Returns 0 on success and -1 with errno set. */
int wmctrld_backlight_write(const char *root, const char *device, int percent);

/* Parse wpctl get-volume output "Volume: X.XX [MUTED]". Returns 1. */
int wmctrld_parse_wpctl(const char *output, double *fraction, int *muted);

/* Display percent for a wpctl fraction, rounded and clamped. */
int wmctrld_wpctl_percent(double fraction);

/* Fraction after adding or subtracting a percent step, clamped. */
double wmctrld_volume_step(double fraction, int delta_percent);

/* Convert a local file:// URL to a malloc'd path, or NULL. Accepts an
 * empty or localhost host and percent-decodes the path. */
char *wmctrld_file_url_to_path(const char *url);

/* Parse a ddcutil getvcp reply for one VCP code into a percent.
 * Returns 1 on success. */
int wmctrld_parse_ddcutil_vcp(const char *output, int vcp, int *percent);

#endif /* WMCTRLD_CORE_H */
