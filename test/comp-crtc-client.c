/*
 *  comp-crtc-client.c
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
#define _POSIX_C_SOURCE 200809L
#include <xcb/xcb.h>
#include <xcb/randr.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

static int set_crtc(xcb_connection_t *conn, xcb_randr_crtc_t crtc,
		    const xcb_randr_get_crtc_info_reply_t *ci,
		    xcb_randr_mode_t mode, uint32_t output_count,
		    const xcb_randr_output_t *outputs)
{
	xcb_randr_set_crtc_config_reply_t *reply;
	xcb_generic_error_t *error = NULL;
	int status;

	reply = xcb_randr_set_crtc_config_reply(conn,
			xcb_randr_set_crtc_config(conn, crtc, XCB_CURRENT_TIME,
						  XCB_CURRENT_TIME, ci->x, ci->y,
						  mode, ci->rotation,
						  output_count, outputs), &error);
	if (error) {
		fprintf(stderr, "comp-crtc-client: set CRTC failed: %d\n",
			error->error_code);
		free(error);
		free(reply);
		return 1;
	}
	if (!reply) {
		fprintf(stderr, "comp-crtc-client: no CRTC configuration reply\n");
		return 1;
	}
	status = reply->status;
	free(reply);
	if (status != XCB_RANDR_SET_CONFIG_SUCCESS) {
		fprintf(stderr, "comp-crtc-client: CRTC configuration status %d\n",
			status);
		return 1;
	}
	return 0;
}

static void sleep_ms(long ms)
{
	struct timespec ts;

	ts.tv_sec = ms / 1000;
	ts.tv_nsec = (ms % 1000) * 1000000L;
	nanosleep(&ts, NULL);
}

int main(void)
{
	xcb_connection_t *conn;
	xcb_screen_iterator_t screens;
	xcb_randr_get_screen_resources_current_reply_t *rr;
	xcb_randr_get_crtc_info_reply_t *ci;
	xcb_randr_crtc_t *crtcs;
	int screen = 0;
	int rc = 1;

	conn = xcb_connect(NULL, &screen);
	if (xcb_connection_has_error(conn)) {
		fprintf(stderr, "comp-crtc-client: cannot open display\n");
		xcb_disconnect(conn);
		return 1;
	}
	screens = xcb_setup_roots_iterator(xcb_get_setup(conn));
	for (; screen > 0 && screens.rem; screen--, xcb_screen_next(&screens))
		;
	if (!screens.rem) {
		rc = 77;
		goto out;
	}
	rr = xcb_randr_get_screen_resources_current_reply(conn,
			xcb_randr_get_screen_resources_current(conn, screens.data->root),
			NULL);
	if (!rr)
		goto out;
	crtcs = xcb_randr_get_screen_resources_current_crtcs(rr);
	if (xcb_randr_get_screen_resources_current_crtcs_length(rr) < 1) {
		free(rr);
		rc = 77;
		goto out;
	}
	ci = xcb_randr_get_crtc_info_reply(conn,
			xcb_randr_get_crtc_info(conn, crtcs[0], XCB_CURRENT_TIME), NULL);
	if (!ci || ci->mode == XCB_NONE) {
		free(ci);
		free(rr);
		rc = 77;
		goto out;
	}
	if (set_crtc(conn, crtcs[0], ci, XCB_NONE, 0, NULL) != 0) {
		free(ci);
		free(rr);
		rc = 77;
		goto out;
	}
	printf("off\n");
	fflush(stdout);
	sleep_ms(1600);
	if (set_crtc(conn, crtcs[0], ci, ci->mode,
		     ci->num_outputs, xcb_randr_get_crtc_info_outputs(ci)) != 0)
		goto out_config;
	printf("on\n");
	fflush(stdout);
	sleep_ms(400);
	rc = 0;

out_config:
	free(ci);
	free(rr);
out:
	xcb_disconnect(conn);
	return rc;
}
