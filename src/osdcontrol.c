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

#include "wconfig.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#include <stdint.h>

#include <WINGs/WINGsP.h>

#include "WindowMaker.h"
#include "screen.h"
#include "xinerama.h"
#include "osdview.h"
#include "osdcontrol.h"

#define CONTROL_ART_MAX_BYTES (4u * 1024u * 1024u)
#define CONTROL_ICON_LOGICAL 48

static void dropArtCache(WScreen *scr)
{
	if (scr->control_art_image) {
		RReleaseImage(scr->control_art_image);
		scr->control_art_image = NULL;
	}
	if (scr->control_art_path) {
		wfree(scr->control_art_path);
		scr->control_art_path = NULL;
	}
	scr->control_art_mtime = 0;
	scr->control_art_mtime_nsec = 0;
	scr->control_art_size = 0;
}

static ssize_t readUpTo(int fd, unsigned char *buf, size_t len)
{
	size_t got;
	ssize_t n;

	got = 0;
	while (got < len) {
		n = read(fd, buf + got, len - got);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (n == 0)
			break;
		got += (size_t)n;
	}
	return (ssize_t)got;
}

static int artLooksVectorFd(int fd)
{
	static const unsigned char bom[] = { 0xef, 0xbb, 0xbf };
	unsigned char first[3];
	unsigned char chunk[512];
	unsigned char head[5];
	off_t start;
	off_t chunk_off;
	ssize_t got;
	ssize_t n;
	int head_len;
	int i;

	got = readUpTo(fd, first, sizeof(first));
	if (got < 0)
		return -1;
	start = got == 3 && memcmp(first, bom, sizeof(bom)) == 0 ? 3 : 0;
	if (lseek(fd, start, SEEK_SET) == (off_t)-1)
		return -1;
	chunk_off = start;
	for (;;) {
		n = read(fd, chunk, sizeof(chunk));
		if (n < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (n == 0)
			return 0;
		for (i = 0; i < n; i++) {
			if (chunk[i] == ' ' || chunk[i] == '\t' || chunk[i] == '\r' ||
			    chunk[i] == '\n')
				continue;
			if (lseek(fd, chunk_off + i, SEEK_SET) == (off_t)-1)
				return -1;
			head_len = (int)readUpTo(fd, head, sizeof(head));
			if (head_len < 0)
				return -1;
			if (head_len >= 4 && strncasecmp((const char *)head, "<svg", 4) == 0)
				return 1;
			if (head_len >= 5 && strncasecmp((const char *)head, "<?xml", 5) == 0)
				return 1;
			return 0;
		}
		chunk_off += n;
	}
}

/* Decode through the validated fd so the loader opens the same inode. */
static struct RImage *loadArtImage(WScreen *scr, const char *path)
{
	int fd;
	struct stat st;
	struct RImage *img;
	struct RImage *scaled;
	char procpath[64];
	double scale;
	int icon;
	unsigned int nw;
	unsigned int nh;

	fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
	if (fd < 0)
		return NULL;
	if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 ||
	    (unsigned long long)st.st_size > CONTROL_ART_MAX_BYTES) {
		close(fd);
		return NULL;
	}
	if (scr->control_art_image && scr->control_art_path &&
	    strcmp(scr->control_art_path, path) == 0 &&
	    scr->control_art_mtime == st.st_mtime &&
	    scr->control_art_mtime_nsec == (long)st.st_mtim.tv_nsec &&
	    scr->control_art_size == st.st_size) {
		close(fd);
		return scr->control_art_image;
	}

	if (artLooksVectorFd(fd) != 0) {
		close(fd);
		return NULL;
	}
	if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 ||
	    (unsigned long long)st.st_size > CONTROL_ART_MAX_BYTES) {
		close(fd);
		return NULL;
	}
	snprintf(procpath, sizeof(procpath), "/proc/self/fd/%d", fd);
	img = RLoadImageAtSizeLimited(scr->wmscreen->rcontext, procpath, 0, 0, 0,
				      CONTROL_ART_MAX_BYTES);
	close(fd);
	if (!img)
		return NULL;

	scale = scr->ui_scale > 0.0 ? scr->ui_scale : 1.0;
	icon = (int)(CONTROL_ICON_LOGICAL * scale + 0.5);
	if (icon < 1)
		icon = 1;
	scaled = img;
	if ((int)img->width > icon || (int)img->height > icon) {
		double fit_w = (double)icon / (double)img->width;
		double fit_h = (double)icon / (double)img->height;
		double fit = fit_w < fit_h ? fit_w : fit_h;

		nw = (unsigned int)(img->width * fit + 0.5);
		nh = (unsigned int)(img->height * fit + 0.5);
		if (nw < 1)
			nw = 1;
		if (nh < 1)
			nh = 1;
		scaled = RScaleImage(img, nw, nh);
		RReleaseImage(img);
		if (!scaled)
			return NULL;
	}

	dropArtCache(scr);
	scr->control_art_path = wstrdup(path);
	scr->control_art_mtime = st.st_mtime;
	scr->control_art_mtime_nsec = (long)st.st_mtim.tv_nsec;
	scr->control_art_size = st.st_size;
	scr->control_art_image = scaled;
	return scaled;
}

static void hideControlTimer(void *data)
{
	WScreen *scr = (WScreen *)data;

	scr->control_osd_timer = NULL;
	wOSDControlHide(scr);
}

void wOSDControlHide(WScreen *scr)
{
	if (!scr || !scr->control_osd)
		return;
	if (scr->control_osd_timer) {
		WMDeleteTimerHandler(scr->control_osd_timer);
		scr->control_osd_timer = NULL;
	}
	WClearOSDViewControl(scr->control_osd);
	dropArtCache(scr);
	WMUnmapWidget(scr->control_osd);
}

void wOSDControlHideKind(WScreen *scr, WOSDControlKind kind)
{
	if (!scr || !scr->control_osd)
		return;
	if (WGetOSDViewControlKind(scr->control_osd) == kind)
		wOSDControlHide(scr);
}

void wOSDControlValidateVisibility(WScreen *scr)
{
	if (!scr || !scr->control_osd)
		return;
	if (!w_global.config->system_control_osd ||
	    w_global.config->system_control_osd_position == WD_NONE || w_global.display_off)
		wOSDControlHide(scr);
	else if (!w_global.config->system_control_media_osd)
		wOSDControlHideKind(scr, WOSD_CONTROL_MEDIA);
}

int wOSDControlApply(WScreen *scr, WOSDParsedCommand *parsed)
{
	struct RImage *image;
	int head;
	int output_head;
	int pad;
	int timeout;
	double scale;

	if (!scr || !parsed)
		return -1;
	if (parsed->is_hide) {
		if (!scr->control_osd)
			return -1;
		if (parsed->hide_all)
			wOSDControlHide(scr);
		else
			wOSDControlHideKind(scr, parsed->hide_kind);
		return 0;
	}
	if (!scr->control_osd)
		return -1;
	if (!w_global.config->system_control_osd ||
	    w_global.config->system_control_osd_position == WD_NONE || w_global.display_off) {
		wOSDControlHide(scr);
		return 0;
	}
	if (parsed->control.kind == WOSD_CONTROL_MEDIA &&
	    !w_global.config->system_control_media_osd) {
		wOSDControlHideKind(scr, WOSD_CONTROL_MEDIA);
		return 0;
	}

	image = NULL;
	if (parsed->control.kind == WOSD_CONTROL_MEDIA && parsed->art &&
	    w_global.config->system_control_media_art)
		image = loadArtImage(scr, parsed->art);

	if (scr->control_osd_timer) {
		WMDeleteTimerHandler(scr->control_osd_timer);
		scr->control_osd_timer = NULL;
	}
	parsed->control.vertical_bar =
		w_global.config->system_control_osd_bar_orientation == OSD_BAR_VERTICAL;
	WSetOSDViewControl(scr->control_osd, &parsed->control);
	WSetOSDViewControlArt(scr->control_osd, image);
	if (!image)
		dropArtCache(scr);

	output_head = parsed->output ? wHeadForOutputName(scr, parsed->output) : -1;
	head = output_head >= 0 ? output_head : wGetActiveHead(scr);
	scale = scr->ui_scale >= 1.0 ? scr->ui_scale : 1.0;
	pad = (int)(WOSD_EDGE_PAD * scale + 0.5);
	if (pad < WOSD_EDGE_PAD)
		pad = WOSD_EDGE_PAD;
	wPlaceOSDOnHeadAt(scr, scr->control_osd, head,
			  w_global.config->system_control_osd_position, pad);
	WMMapWidget(scr->control_osd);
	xcb_configure_window(wdisp->conn, WMWidgetXID(scr->control_osd),
			     XCB_CONFIG_WINDOW_STACK_MODE,
			     (const uint32_t[]){ XCB_STACK_MODE_ABOVE });
	wXFlush(wdisp->conn);

	timeout = w_global.config->system_control_osd_timeout;
	if (timeout < 200)
		timeout = 200;
	if (timeout > 30000)
		timeout = 30000;
	scr->control_osd_timer = WMAddTimerHandler(timeout, hideControlTimer, scr);
	return 0;
}
