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

#include "wconfig.h"

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include <xcb/xfixes.h>

#include <WINGs/WINGsP.h>
#include <WINGs/WUtil.h>

#include "WindowMaker.h"
#include "window.h"
#include "framewin.h"
#include "screen.h"
#include "wireframe.h"
#include "osdview.h"
#include "ipc.h"
#include "misc.h"
#include "compositor.h"

#define WCOMPOSITOR_DOMAIN "WCompositor"

#define OPACITY_STEP_MIN 1
#define OPACITY_STEP_MAX 100
#define OPACITY_STEP_DEFAULT 5
#define OPACITY_MIN_PCT 5
#define OPACITY_MAX_PCT 100
#define WIREFRAME_FILL_OPACITY_DEFAULT 30
#define WHEEL_THROTTLE_MS 50

static int opacity_scroll_step = OPACITY_STEP_DEFAULT;
static bool horiz_scroll_opacity;
static uint32_t wireframe_fill_color = 0x336699;
static int wireframe_fill_opacity = WIREFRAME_FILL_OPACITY_DEFAULT;

static xcb_atom_t net_wm_window_opacity = XCB_ATOM_NONE;

static xcb_atom_t opacityAtom(void)
{
	if (net_wm_window_opacity == XCB_ATOM_NONE)
		net_wm_window_opacity = WXInternAtom(wdisp->conn,
						      "_NET_WM_WINDOW_OPACITY");
	return net_wm_window_opacity;
}

/* percent <-> 32-bit opacity with 64-bit arithmetic so the
 * intermediate product never wraps */
static uint32_t pctToCardinal(int pct)
{
	return (uint32_t)(((uint64_t)(uint32_t)pct * 0xffffffffULL + 50) / 100);
}

static int cardinalToPct(uint32_t v)
{
	return (int)(((uint64_t)v * 100 + 0x7fffffffull) / 0xffffffffull);
}

int wCompositorGetOpacityScrollStep(void)
{
	return opacity_scroll_step;
}

bool wCompositorGetHorizScrollOpacity(void)
{
	return horiz_scroll_opacity;
}

uint32_t wCompositorGetWireframeFillColor(void)
{
	return wireframe_fill_color;
}

int wCompositorGetWireframeFillOpacity(void)
{
	return wireframe_fill_opacity;
}

static int parseInteger(WMPropList *v, int min, int max)
{
	const char *s;
	char *end;
	long val;

	if (!v || !WMIsPLString(v))
		return -1;
	s = WMGetFromPLString(v);
	if (!s)
		return -1;
	if (*s == '\0')
		return -1;
	errno = 0;
	val = strtol(s, &end, 10);
	if (errno != 0 || *end != '\0')
		return -1;
	if (val < min || val > max)
		return -1;
	return (int)val;
}

static int parseStep(WMPropList *v)
{
	return parseInteger(v, OPACITY_STEP_MIN, OPACITY_STEP_MAX);
}

static int parseColor(WMPropList *v, uint32_t *out)
{
	const char *s;
	uint32_t rgb = 0;
	int i;

	if (!v || !WMIsPLString(v))
		return -1;
	s = WMGetFromPLString(v);
	if (!s || s[0] != '#' || strlen(s) != 7)
		return -1;
	for (i = 1; i < 7; i++) {
		rgb <<= 4;
		if (s[i] >= '0' && s[i] <= '9')
			rgb |= (uint32_t)(s[i] - '0');
		else if (s[i] >= 'a' && s[i] <= 'f')
			rgb |= (uint32_t)(s[i] - 'a' + 10);
		else if (s[i] >= 'A' && s[i] <= 'F')
			rgb |= (uint32_t)(s[i] - 'A' + 10);
		else
			return -1;
	}
	*out = rgb;
	return 0;
}

static time_t wcompositor_domain_mtime;

static time_t domain_mtime(const char *path)
{
	struct stat st;

	if (stat(path, &st) < 0)
		return 0;
	return st.st_mtime;
}

/* re-issue the mouse grabs of every managed window. Needed when a
 * setting that decides whether Button6/7 are grabbed at all changes
 * at runtime, other grab changes re-sync through the normal
 * manage/focus paths */
static void regrabHorizScrollClients(void)
{
	int i;

	for (i = 0; i < wdisp->screen_count; i++) {
		WScreen *scr = wdisp->screens[i];
		WWindow *wwin;

		for (wwin = scr->focused_window; wwin; wwin = wwin->prev)
			wWindowResetMouseGrabs(wwin);
	}
}

void wCompositorDomainLoad(void)
{
	WMPropList *domain = NULL, *v;
	char *path;
	time_t mtime = 0;
	bool horiz_changed = false;

	path = wdefaultspathfordomain(WCOMPOSITOR_DOMAIN);
	if (path) {
		mtime = domain_mtime(path);
		domain = WMReadPropListFromFile(path);
		wfree(path);
	}
	if (!domain) {
		path = wglobaldefaultspathfordomain(WCOMPOSITOR_DOMAIN);
		if (path) {
			mtime = domain_mtime(path);
			domain = WMReadPropListFromFile(path);
			wfree(path);
		}
	}
	if (!domain)
		return;
	if (mtime != 0 && mtime == wcompositor_domain_mtime) {
		WMReleasePropList(domain);
		return;
	}

	v = WMGetFromPLDictionaryByName(domain, "OpacityScrollStep");
	if (v) {
		int step = parseStep(v);

		if (step >= 0)
			opacity_scroll_step = step;
	}
	v = WMGetFromPLDictionaryByName(domain, "HorizScrollOpacity");
	if (v) {
		bool want = WMPLGetBool(v) != 0;

		if (want != horiz_scroll_opacity) {
			horiz_scroll_opacity = want;
			horiz_changed = true;
		}
	}
	v = WMGetFromPLDictionaryByName(domain, "WireframeFillColor");
	if (v) {
		uint32_t color;

		if (parseColor(v, &color) == 0)
			wireframe_fill_color = color;
	}
	v = WMGetFromPLDictionaryByName(domain, "WireframeFillOpacity");
	if (v) {
		int opacity = parseInteger(v, 0, 100);

		if (opacity >= 0)
			wireframe_fill_opacity = opacity;
	}

	wcompositor_domain_mtime = mtime;
	WMReleasePropList(domain);
	if (horiz_changed)
		regrabHorizScrollClients();
}

static void opacityApply(WWindow *wwin)
{
	bool have = false;
	uint32_t eff = 0;

	if (!wwin->frame)
		return;

	if (wwin->opacity.override_valid) {
		eff = pctToCardinal(wwin->opacity.override_pct);
		have = true;
	} else if (wwin->opacity.client_seen) {
		eff = wwin->opacity.client;
		have = true;
	}

	if (!have) {
		if (wwin->opacity.frame_valid) {
			WXDeleteProperty(wdisp->conn, wwin->frame->core->window,
					 opacityAtom());
			wwin->opacity.frame_valid = 0;
		}
		return;
	}

	if (!wwin->opacity.frame_valid || wwin->opacity.frame != eff) {
		WXSetCardinal(wdisp->conn, wwin->frame->core->window,
			      opacityAtom(), eff);
		wwin->opacity.frame = eff;
		wwin->opacity.frame_valid = 1;
	}
}

void wCompositorReapplyOpacity(WWindow *wwin)
{
	opacityApply(wwin);
}

static int64_t compositorMonotonicMs(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

void wCompositorOpacity(WWindow *wwin, int direction)
{
	int base, next;
	int64_t now;

	if (!wwin)
		return;

	if (direction == 0) {
		/* reset: drop the override, the raw client value or a
		 * property deletion takes over immediately */
		wwin->opacity.override_valid = 0;
		opacityApply(wwin);
		return;
	}

	now = compositorMonotonicMs();
	if (wwin->opacity.last_step_ms != 0
	    && now - wwin->opacity.last_step_ms <= WHEEL_THROTTLE_MS)
		return;

	if (wwin->opacity.override_valid)
		base = wwin->opacity.override_pct;
	else if (wwin->opacity.client_seen)
		base = cardinalToPct(wwin->opacity.client);
	else
		base = OPACITY_MAX_PCT;

	next = base + direction * opacity_scroll_step;
	if (next < OPACITY_MIN_PCT)
		next = OPACITY_MIN_PCT;
	else if (next > OPACITY_MAX_PCT)
		next = OPACITY_MAX_PCT;
	if (direction < 0 && next > base)
		next = base;

	if (next == base) {
		/* clamped at the bound: no visible change, keep any existing
		 * override untouched but do not create one */
		wwin->opacity.last_step_ms = now;
		return;
	}

	wwin->opacity.override_valid = 1;
	wwin->opacity.override_pct = next;
	wwin->opacity.last_step_ms = now;
	opacityApply(wwin);
}

/* re-read the owner and sync OSDs and overlays */
static void wCompositorSyncScreen(WScreen *scr)
{
	bool running, was;

	running = W_ScreenCheckCompositor(scr->wmscreen) != 0;
	was = scr->wmscreen->compositor_running != 0;
	if (running == was)
		return;
	scr->wmscreen->compositor_running = running != 0;
	WRebuildOSDView(scr->gview);
	WRebuildOSDView(scr->keychain_osd);
	WRebuildOSDView(scr->workspace_name_osd);
	if (scr->control_osd)
		WRebuildOSDView(scr->control_osd);
	wWireframeReprobeCompositor(scr);
}

void wCompositorScreenInit(WScreen *scr)
{
	char name[32];
	xcb_atom_t sel;

	if (wdisp->xext.xfixes.supported) {
		snprintf(name, sizeof(name), "_NET_WM_CM_S%d", scr->screen);
		sel = WXInternAtom(wdisp->conn, name);
		if (sel != XCB_ATOM_NONE)
			xcb_xfixes_select_selection_input(wdisp->conn, scr->root_win, sel,
				XCB_XFIXES_SELECTION_EVENT_MASK_SET_SELECTION_OWNER
				| XCB_XFIXES_SELECTION_EVENT_MASK_SELECTION_WINDOW_DESTROY
				| XCB_XFIXES_SELECTION_EVENT_MASK_SELECTION_CLIENT_CLOSE);
	}
	/* a claim between the initial probe and now is otherwise missed,
	 * this is the only redetection when XFixes is unavailable */
	wCompositorSyncScreen(scr);
}

void wCompositorSelectionNotify(xcb_generic_event_t *event)
{
	const xcb_xfixes_selection_notify_event_t *se =
		(const xcb_xfixes_selection_notify_event_t *)event;
	WScreen *scr = wScreenForRootWindow(se->window);
	char name[32];
	xcb_atom_t sel;

	if (!scr)
		return;
	snprintf(name, sizeof(name), "_NET_WM_CM_S%d", scr->screen);
	sel = WXInternAtom(wdisp->conn, name);
	if (se->selection != sel)
		return;
	/* "selection window was destroyed"/"client closed" notifications
	 * carry the same payload, the owner check below is authoritative
	 * for every subtype */
	wCompositorSyncScreen(scr);
}
