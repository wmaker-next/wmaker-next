/*
 *  osdcontrol - per-screen system control OSD state, art cache and
 *  hide timer on top of the generic OSD view.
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

#ifndef OSDCONTROL_H
#define OSDCONTROL_H

#include "osdparse.h"

struct _WScreen;
typedef struct _WScreen WScreen;

/* Apply a parsed osd-* command. Returns 0 when accepted, also when
 * nothing is mapped because the OSD is disabled, positioned at none
 * or the display is off. Returns -1 when the screen has no control
 * OSD view. */
int wOSDControlApply(WScreen *scr, WOSDParsedCommand *parsed);

/* Unmap the control OSD, cancel its timer and drop cached art. */
void wOSDControlHide(WScreen *scr);

/* Hide only when kind is the kind currently shown. */
void wOSDControlHideKind(WScreen *scr, WOSDControlKind kind);

/* Unmap when configuration or display power currently forbids
 * showing the control OSD. Called on reconfigure. */
void wOSDControlValidateVisibility(WScreen *scr);

#endif /* OSDCONTROL_H */
