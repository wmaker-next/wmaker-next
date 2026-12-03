/*
 * compositor - frame opacity plumbing and compositor selection tracking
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

#ifndef WMCOMPOSITOR_H
#define WMCOMPOSITOR_H

#include <stdbool.h>
#include <stdint.h>

#include <xcb/xcb.h>

struct _WScreen;
struct WWindow;

/* read the WCompositor domain (OpacityScrollStep, HorizScrollOpacity,
 * WireframeFillColor, WireframeFillOpacity), called at startup and from
 * wDefaultsReconfigure(), invalid values retain the previous valid value */
void wCompositorDomainLoad(void);

int wCompositorGetOpacityScrollStep(void); /* 1..100 */
bool wCompositorGetHorizScrollOpacity(void);
uint32_t wCompositorGetWireframeFillColor(void);
int wCompositorGetWireframeFillOpacity(void); /* 0..100 */

/* recompute the frame _NET_WM_WINDOW_OPACITY from the client value
 * and/or the user override and write or delete the frame property.
 * The client property is never modified. Used by the property-notify
 * path after the cached raw client value was refreshed */
void wCompositorReapplyOpacity(struct WWindow *wwin);

/* Wheel, keyboard, WMTouch and wmakermsg-driven entry point for
 * per-window opacity changes. direction is +1/-1 for one step,
 * 0 for reset (clear the override and forward the latest raw client
 * value). Steps are limited to one per 50 ms per window with wrap
 * safe X timestamps, reset is never throttled */
void wCompositorOpacity(struct WWindow *wwin, int direction,
			xcb_timestamp_t ts);

/* select XFixes selection input for _NET_WM_CM_S<n> on the root window
 * so acquisition/loss after screen init is observed. Call once per
 * screen during screen init */
void wCompositorScreenInit(struct _WScreen *scr);

/* registered from event_ext.c for the XFixes first_event +
 * XCB_XFIXES_SELECTION_NOTIFY type, refreshes W_Screen.compositor_running,
 * rebuilds OSD backing views and reprobes active wireframes */
void wCompositorSelectionNotify(xcb_generic_event_t *event);

#endif /* WMCOMPOSITOR_H */
