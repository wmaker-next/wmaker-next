/*
 *  wmclipd_cliptest.c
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

/*
 * Test X client for wmclipd selection handling.
 *
 * It can publish deterministic image/png data on PRIMARY and read image/png
 * back from CLIPBOARD, including INCR transfers in both directions. It can
 * also own PRIMARY and serve XA_STRING text, which is what the plain
 * xcb paste clients (wxpaste) request.
 *
 * The placement drive test additionally maps a focusable window, warps
 * the pointer, prints the head list and impersonates the wmaker IPC
 * endpoint to trigger the popup.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>

#include <xcb/xcb.h>
#include <xkbcommon/xkbcommon.h>
#include <xkbcommon/xkbcommon-x11.h>
#include <xkbcommon/xkbcommon-keysyms.h>

#include "clip_common.h"
#include "clip_geom.h"
#include "xcconn.h"
#include <WINGs/WXCore.h>
#include <WINGs/WIPC.h>

#define CHUNK_SIZE 32768

static xcb_connection_t *xc;
static xcb_window_t win;
static xcb_window_t root_window;
static xcb_atom_t atom_clipboard;
static xcb_atom_t atom_primary;
static xcb_atom_t atom_targets;
static xcb_atom_t atom_png;
static xcb_atom_t atom_incr;
static xcb_atom_t atom_property;
static xcb_atom_t atom_clipboard_manager;
static xcb_atom_t atom_save_targets;
static xcb_atom_t atom_target_sizes;
static xcb_atom_t atom_multiple;
static xcb_atom_t atom_delete;
static xcb_atom_t atom_insert_property;
static xcb_atom_t atom_insert_selection;
static xcb_atom_t atom_timestamp;
static xcb_atom_t atom_null;
static xcb_atom_t atom_manager;
static xcb_atom_t atom_utf8;
static xcb_atom_t atom_jpeg;
static xcb_atom_t atom_text;

static unsigned char *payload;
static size_t payload_len;

static xcb_atom_t serve_type;

static ClipIncrSend transfer;

static void send_selection_notify(xcb_selection_request_event_t *req,
				  xcb_atom_t property)
{
	xcb_selection_notify_event_t ev;

	memset(&ev, 0, sizeof(ev));
	ev.response_type = XCB_SELECTION_NOTIFY;
	ev.time = req->time;
	ev.requestor = req->requestor;
	ev.selection = req->selection;
	ev.target = req->target;
	ev.property = property;
	WXSendEvent32(xc, &ev, sizeof(ev), 0, req->requestor, 0);
	xcb_flush(xc);
}

static void serve_request(xcb_selection_request_event_t *req, int use_incr)
{
	xcb_atom_t property = req->property == XCB_ATOM_NONE ?
		req->target : req->property;
	xcb_atom_t targets[2];

	if (req->target == atom_targets) {
		targets[0] = atom_targets;
		targets[1] = serve_type;
		xcb_change_property(xc, XCB_PROP_MODE_REPLACE, req->requestor,
				    property, XCB_ATOM_ATOM, 32, 2, targets);
		send_selection_notify(req, property);
		return;
	}

	if (req->target != serve_type) {
		send_selection_notify(req, XCB_ATOM_NONE);
		return;
	}

	if (use_incr) {
		if (!clip_incr_send_start(xc, &transfer, req, atom_incr,
					   serve_type, payload, payload_len,
					   CHUNK_SIZE)) {
			send_selection_notify(req, XCB_ATOM_NONE);
			return;
		}
		send_selection_notify(req, property);
	} else {
		xcb_change_property(xc, XCB_PROP_MODE_REPLACE, req->requestor,
				    property, serve_type, 8, payload_len,
				    payload);
		send_selection_notify(req, property);
	}
}

static xcb_window_t selection_owner(xcb_atom_t selection)
{
	xcb_get_selection_owner_cookie_t ck;
	xcb_get_selection_owner_reply_t *rep;
	xcb_window_t owner;

	ck = xcb_get_selection_owner(xc, selection);
	rep = xcb_get_selection_owner_reply(xc, ck, NULL);

	owner = rep ? rep->owner : 0;
	free(rep);
	return owner;
}

static int intern_named(const char *name, xcb_atom_t *out)
{
	xcb_intern_atom_reply_t *reply;

	reply = xcb_intern_atom_reply(xc, xcb_intern_atom(xc, 0, strlen(name),
							 name), NULL);
	if (!reply)
		return 0;
	*out = reply->atom;
	free(reply);
	return 1;
}

static xcb_atom_t atom_for_name(const char *name)
{
	xcb_atom_t atom;

	if (strcmp(name, "CLIPBOARD") == 0)
		return atom_clipboard;
	if (strcmp(name, "PRIMARY") == 0)
		return atom_primary;
	if (strcmp(name, "TARGETS") == 0)
		return atom_targets;
	if (strcmp(name, "TIMESTAMP") == 0)
		return atom_timestamp;
	if (strcmp(name, "SAVE_TARGETS") == 0)
		return atom_save_targets;
	if (strcmp(name, "TARGET_SIZES") == 0)
		return atom_target_sizes;
	if (strcmp(name, "UTF8_STRING") == 0)
		return atom_utf8;
	if (strcmp(name, "STRING") == 0)
		return XCB_ATOM_STRING;
	if (strcmp(name, "TEXT") == 0)
		return atom_text;
	if (strcmp(name, "image/png") == 0)
		return atom_png;
	if (strcmp(name, "image/jpeg") == 0)
		return atom_jpeg;
	if (strcmp(name, "CLIPBOARD_MANAGER") == 0)
		return atom_clipboard_manager;
	if (strcmp(name, "DELETE") == 0)
		return atom_delete;
	if (strcmp(name, "MULTIPLE") == 0)
		return atom_multiple;
	if (strcmp(name, "NONE") == 0)
		return XCB_ATOM_NONE;
	if (!intern_named(name, &atom))
		return XCB_ATOM_NONE;
	return atom;
}

static int wait_notify_for(xcb_atom_t selection, xcb_atom_t target,
			   xcb_selection_notify_event_t *out, int timeout_ms)
{
	xcb_generic_event_t *ev;
	long long deadline = clip_monotonic_ms() + timeout_ms;

	for (;;) {
		int wait_ms = (int)(deadline - clip_monotonic_ms());
		xcb_selection_notify_event_t *sn;

		if (wait_ms <= 0)
			return 0;
		if (!clip_wait_event(xc, &ev, wait_ms))
			return 0;
		if ((ev->response_type & 0x7f) == XCB_SELECTION_NOTIFY) {
			sn = (xcb_selection_notify_event_t *)ev;
			if (sn->selection == selection &&
			    sn->target == target) {
				*out = *sn;
				free(ev);
				return 1;
			}
		}
		free(ev);
	}
}

static xcb_timestamp_t acquire_test_timestamp(void)
{
	xcb_generic_event_t *ev;
	xcb_property_notify_event_t *pn;
	xcb_atom_t ts_prop;
	long long deadline;

	if (!intern_named("WMCLIPD_TEST_TS", &ts_prop))
		return XCB_TIME_CURRENT_TIME;
	xcb_delete_property(xc, win, ts_prop);
	xcb_change_property(xc, XCB_PROP_MODE_APPEND, win, ts_prop,
			    XCB_ATOM_STRING, 8, 0, NULL);
	xcb_flush(xc);
	deadline = clip_monotonic_ms() + 3000;
	for (;;) {
		int wait_ms = (int)(deadline - clip_monotonic_ms());

		if (wait_ms <= 0)
			return XCB_TIME_CURRENT_TIME;
		if (!clip_wait_event(xc, &ev, wait_ms))
			return XCB_TIME_CURRENT_TIME;
		if ((ev->response_type & 0x7f) == XCB_PROPERTY_NOTIFY) {
			pn = (xcb_property_notify_event_t *)ev;
			if (pn->window == win && pn->atom == ts_prop &&
			    pn->state == XCB_PROPERTY_NEW_VALUE) {
				xcb_timestamp_t ts = pn->time;

				free(ev);
				return ts;
			}
		}
		free(ev);
	}
}

static int send_stale_clear(xcb_atom_t selection)
{
	union {
		xcb_selection_clear_event_t event;
		char bytes[32];
	} message;
	xcb_generic_error_t *error;
	xcb_window_t owner;

	owner = selection_owner(selection);
	if (!owner)
		return 2;
	memset(&message, 0, sizeof(message));
	message.event.response_type = XCB_SELECTION_CLEAR;
	message.event.owner = owner;
	message.event.selection = selection;
	error = xcb_request_check(xc, xcb_send_event_checked(xc, 0, owner, 0, message.bytes));
	if (error) {
		free(error);
		return 2;
	}
	return 0;
}

static int serve_selection(xcb_atom_t selection, int use_incr, const char *ready)
{
	xcb_generic_event_t *ev;

	xcb_set_selection_owner(xc, win, selection, XCB_TIME_CURRENT_TIME);
	xcb_flush(xc);

	if (selection_owner(selection) != win) {
		fprintf(stderr, "failed to own selection\n");
		return 3;
	}
	if (ready) {
		printf("%s\n", ready);
		fflush(stdout);
	}

	for (;;) {
		ev = xcb_wait_for_event(xc);

		if (!ev)
			return 4;
		uint8_t rt = ev->response_type & 0x7f;

		if (rt == XCB_SELECTION_REQUEST)
			serve_request((xcb_selection_request_event_t *)ev,
				      use_incr);
		else if (rt == XCB_PROPERTY_NOTIFY)
			clip_incr_send_property_notify(xc, &transfer,
				(xcb_property_notify_event_t *)ev);
		else if (rt == XCB_DESTROY_NOTIFY)
			clip_incr_send_destroy_notify(xc, &transfer,
				(xcb_destroy_notify_event_t *)ev);
		free(ev);
	}
}

static int make_deterministic_payload(size_t bytes)
{
	size_t i;

	payload_len = bytes;
	payload = malloc(payload_len ? payload_len : 1);
	if (!payload) {
		perror("malloc");
		return 0;
	}
	for (i = 0; i < payload_len; i++)
		payload[i] = (unsigned char)(i & 0xff);
	return 1;
}

static int load_payload_file(const char *path)
{
	FILE *fp;
	struct stat st;
	size_t nread;

	if (stat(path, &st) != 0 || st.st_size <= 0) {
		perror("stat");
		return 0;
	}
	payload_len = (size_t)st.st_size;
	payload = malloc(payload_len);
	if (!payload) {
		perror("malloc");
		return 0;
	}
	fp = fopen(path, "rb");
	if (!fp) {
		perror("fopen");
		free(payload);
		payload = NULL;
		payload_len = 0;
		return 0;
	}
	nread = fread(payload, 1, payload_len, fp);
	if (fclose(fp) != 0 || nread != payload_len) {
		fprintf(stderr, "failed to read payload file\n");
		free(payload);
		payload = NULL;
		payload_len = 0;
		return 0;
	}
	return 1;
}

static int serve_primary(int use_incr, size_t bytes)
{
	if (!make_deterministic_payload(bytes))
		return 2;
	return serve_selection(atom_primary, use_incr, NULL);
}

static int serve_clipboard_file(const char *path, int use_incr)
{
	if (!load_payload_file(path))
		return 2;
	return serve_selection(atom_clipboard, use_incr, NULL);
}

static int serve_typed_file(const char *name, const char *path)
{
	xcb_intern_atom_reply_t *reply;

	reply = xcb_intern_atom_reply(xc, xcb_intern_atom(xc, 0, strlen(name), name), NULL);
	if (!reply)
		return 2;
	serve_type = reply->atom;
	free(reply);
	if (!load_payload_file(path))
		return 2;
	return serve_selection(atom_clipboard, 0, NULL);
}

static int serve_string(const char *text)
{
	payload_len = strlen(text);
	payload = malloc(payload_len ? payload_len : 1);
	if (!payload) {
		perror("malloc");
		return 2;
	}
	memcpy(payload, text, payload_len);
	serve_type = XCB_ATOM_STRING;
	return serve_selection(atom_primary, 0, "owning PRIMARY, serving STRING");
}

typedef struct {
	xcb_atom_t target;
	xcb_atom_t ret_type;
	unsigned char *data;
	size_t len;
	int use_incr;
	int refuse;
	int delay_ms;
	int format32;
	size_t chunk_size;
} SaverEntry;

static SaverEntry saver_entries[16];
static int saver_count;
static ClipIncrSend saver_transfer;
static xcb_atom_t saver_last_incr_target;
static int saver_offer_sizes;
static int saver_extra_fallback;
static int saver_targets_incr;
static int saver_overlong;
static int saver_trickle_delay_ms;
static int saver_block_png;
static const char *saver_block_file;
static const char *saver_trigger_path;
static int saver_block_done;
static int saver_reacquire;
static int saver_reacquired;
static int saver_png_requests;
static struct {
	xcb_atom_t target;
	uint32_t estimate;
} saver_sizes[32];
static int saver_sizes_count;
static xcb_atom_t saver_fillers[1100];

typedef struct {
	int active;
	xcb_window_t requestor;
	xcb_atom_t property;
	xcb_atom_t *values;
	size_t count;
	size_t offset;
	uint32_t saved_mask;
} MetaIncr;

static MetaIncr meta_transfer;

static unsigned char *pattern_data(size_t len)
{
	unsigned char *data;
	size_t i;

	data = malloc(len ? len : 1);
	if (!data) {
		perror("malloc");
		return NULL;
	}
	for (i = 0; i < len; i++)
		data[i] = (unsigned char)(i & 0xff);
	return data;
}

static unsigned char *text_data(const char *text)
{
	unsigned char *data;
	size_t len = strlen(text);

	data = malloc(len ? len : 1);
	if (!data) {
		perror("malloc");
		return NULL;
	}
	memcpy(data, text, len);
	return data;
}

static void saver_add(const char *target_name, const char *ret_name,
		      unsigned char *data, size_t len, int use_incr,
		      int refuse, int delay_ms, int format32, size_t chunk)
{
	SaverEntry *entry = &saver_entries[saver_count++];

	memset(entry, 0, sizeof(*entry));
	atom_for_name(target_name);
	entry->target = atom_for_name(target_name);
	entry->ret_type = ret_name ? atom_for_name(ret_name) : entry->target;
	entry->data = data;
	entry->len = len;
	entry->use_incr = use_incr;
	entry->refuse = refuse;
	entry->delay_ms = delay_ms;
	entry->format32 = format32;
	entry->chunk_size = chunk ? chunk : CHUNK_SIZE;
}

static void saver_add_size(const char *target_name, uint32_t estimate)
{
	saver_sizes[saver_sizes_count].target = atom_for_name(target_name);
	saver_sizes[saver_sizes_count].estimate = estimate;
	saver_sizes_count++;
}

static void saver_configure(const char *mode)
{
	char name[64];
	int i;
	uint32_t vals32[4];
	unsigned char *fmt32_data;

	memset(saver_entries, 0, sizeof(saver_entries));
	memset(saver_sizes, 0, sizeof(saver_sizes));
	memset(&saver_transfer, 0, sizeof(saver_transfer));
	memset(&meta_transfer, 0, sizeof(meta_transfer));
	saver_count = 0;
	saver_offer_sizes = 0;
	saver_extra_fallback = 0;
	saver_targets_incr = 0;
	saver_overlong = 0;
	saver_trickle_delay_ms = 0;
	saver_block_png = 0;
	saver_reacquire = 0;
	saver_png_requests = 0;
	saver_block_done = 0;
	saver_reacquired = 0;
	saver_sizes_count = 0;
	if (strcmp(mode, "fallback") == 0) {
		saver_extra_fallback = 1;
		saver_offer_sizes = 1;
		saver_add("UTF8_STRING", "STRING", text_data("fallback text\n"),
			  strlen("fallback text\n"), 0, 0, 0, 0, 0);
		saver_add("image/jpeg", NULL, pattern_data(4096), 4096, 0, 0, 0,
			  0, 0);
		saver_add("application/x-empty", NULL, pattern_data(1), 0, 1, 0,
			  0, 0, 0);
		vals32[0] = 1;
		vals32[1] = 2;
		vals32[2] = 3;
		vals32[3] = 4;
		fmt32_data = malloc(16);
		if (!fmt32_data) {
			perror("malloc");
			return;
		}
		memcpy(fmt32_data, vals32, 16);
		saver_add("application/x-format32", "ATOM", fmt32_data, 16, 0, 0,
			  0, 1, 0);
		saver_add("image/png", NULL, pattern_data(70000), 70000, 1, 0, 0,
			  0, 0);
		saver_add_size("UTF8_STRING", strlen("fallback text\n"));
		saver_add_size("image/jpeg", 4096);
		saver_add_size("application/x-empty", 0);
		saver_add_size("application/x-format32", 16);
		saver_add_size("image/png", 70000);
		return;
	}
	if (strcmp(mode, "sizes") == 0) {
		saver_offer_sizes = 1;
		saver_add("application/x-s1", NULL, pattern_data(100), 100, 0, 0,
			  0, 0, 0);
		saver_add("application/x-s2", NULL, pattern_data(200), 200, 0, 0,
			  0, 0, 0);
		saver_add("application/x-s3", NULL, pattern_data(300), 300, 0, 0,
			  0, 0, 0);
		saver_add("application/x-side", NULL, text_data("side effect data"),
			  strlen("side effect data"), 0, 0, 0, 0, 0);
		saver_add("application/x-s4", NULL, pattern_data(400), 400, 0, 0,
			  0, 0, 0);
		for (i = 5; i <= 9; i++) {
			snprintf(name, sizeof(name), "application/x-s%d", i);
			saver_add(name, NULL, pattern_data(100), 100, 0, 0, 0,
				  0, 0);
		}
		saver_add("UTF8_STRING", NULL, text_data("sizes text\n"),
			  strlen("sizes text\n"), 0, 0, 0, 0, 0);
		saver_add_size("application/x-s3", 20000000);
		saver_add_size("application/x-s1", 100);
		saver_add_size("application/x-side", 0xFFFFFFFFu);
		saver_add_size("application/x-s2", 0);
		saver_add_size("application/x-s4", 400);
		saver_add_size("application/x-s4", 0xFFFFFFFFu);
		saver_add_size("application/x-s5", 15000000);
		saver_add_size("application/x-s6", 15000000);
		saver_add_size("application/x-s7", 15000000);
		saver_add_size("application/x-s8", 15000000);
		saver_add_size("application/x-s9", 15000000);
		saver_add_size("UTF8_STRING", strlen("sizes text\n"));
		return;
	}
	if (strcmp(mode, "incr-targets") == 0 ||
	    strcmp(mode, "incr-targets-overlong") == 0) {
		saver_targets_incr = 1;
		saver_overlong = strcmp(mode, "incr-targets-overlong") == 0;
		if (saver_overlong) {
			int fi;

			for (fi = 0; fi < 1100; fi++) {
				snprintf(name, sizeof(name),
					 "application/x-filler-%d", fi);
				if (!intern_named(name, &saver_fillers[fi]))
					saver_fillers[fi] = XCB_ATOM_NONE;
			}
		}
		saver_add("UTF8_STRING", NULL, text_data("saved text\n"),
			  strlen("saved text\n"), 0, 0, 0, 0, 0);
		saver_add("image/png", NULL, pattern_data(80000), 80000, 1, 0, 0,
			  0, 0);
		return;
	}
	if (strcmp(mode, "block-png") == 0) {
		saver_block_png = 1;
		saver_add("UTF8_STRING", NULL, text_data("before text\n"),
			  strlen("before text\n"), 0, 0, 0, 0, 0);
		saver_add("image/png", NULL, pattern_data(4096), 4096, 0, 0, 0, 0,
			  0);
		return;
	}
	if (strcmp(mode, "reacquire") == 0) {
		saver_reacquire = 1;
		saver_add("UTF8_STRING", NULL, text_data("before text\n"),
			  strlen("before text\n"), 0, 0, 0, 0, 0);
		saver_add("image/png", NULL, pattern_data(4096), 4096, 0, 0, 0, 0,
			  0);
		return;
	}
	if (strcmp(mode, "delay") == 0) {
		saver_add("image/png", NULL, pattern_data(4096), 4096, 0, 0,
			  1500, 0, 0);
		saver_add("UTF8_STRING", NULL, text_data("delay text\n"),
			  strlen("delay text\n"), 0, 0, 0, 0, 0);
		return;
	}
	if (strcmp(mode, "partial") == 0) {
		saver_add("UTF8_STRING", NULL, text_data("partial text\n"),
			  strlen("partial text\n"), 0, 0, 0, 0, 0);
		saver_add("image/png", NULL, pattern_data(4096), 4096, 0, 1, 0, 0,
			  0);
		return;
	}
	if (strcmp(mode, "refuse-all") == 0) {
		saver_add("UTF8_STRING", NULL, text_data("refused text\n"),
			  strlen("refused text\n"), 0, 1, 0, 0, 0);
		saver_add("image/png", NULL, pattern_data(4096), 4096, 0, 1, 0, 0,
			  0);
		return;
	}
	if (strcmp(mode, "trickle") == 0) {
		saver_trickle_delay_ms = 120;
		saver_add("application/x-trickle", NULL, pattern_data(30000),
			  30000, 1, 0, 0, 0, 1000);
		return;
	}
	saver_add("UTF8_STRING", NULL, text_data("saved text\n"),
		  strlen("saved text\n"), 0, 0, 0, 0, 0);
	saver_add("image/png", NULL, pattern_data(80000), 80000, 1, 0, 0, 0, 0);
}

static SaverEntry *saver_find(xcb_atom_t target)
{
	int i;

	for (i = 0; i < saver_count; i++) {
		if (saver_entries[i].target == target)
			return &saver_entries[i];
	}
	return NULL;
}

static int meta_incr_start(xcb_selection_request_event_t *req,
			   xcb_atom_t *values, size_t count)
{
	xcb_get_window_attributes_cookie_t ck;
	xcb_get_window_attributes_reply_t *attr;
	uint32_t total_bytes, mask;

	ck = xcb_get_window_attributes(xc, req->requestor);
	attr = xcb_get_window_attributes_reply(xc, ck, NULL);
	if (!attr)
		return 0;
	meta_transfer.active = 1;
	meta_transfer.requestor = req->requestor;
	meta_transfer.property = req->property == XCB_ATOM_NONE ?
					 req->target : req->property;
	meta_transfer.values = values;
	meta_transfer.count = count;
	meta_transfer.offset = 0;
	meta_transfer.saved_mask = attr->your_event_mask;
	mask = attr->your_event_mask | XCB_EVENT_MASK_PROPERTY_CHANGE |
	       XCB_EVENT_MASK_STRUCTURE_NOTIFY;
	free(attr);
	xcb_change_window_attributes(xc, req->requestor, XCB_CW_EVENT_MASK,
				     &mask);
	total_bytes = (uint32_t)(count * sizeof(uint32_t));
	xcb_change_property(xc, XCB_PROP_MODE_REPLACE, req->requestor,
			    meta_transfer.property, atom_incr, 32, 1,
			    &total_bytes);
	xcb_flush(xc);
	return 1;
}

static int meta_incr_property_notify(xcb_property_notify_event_t *ev)
{
	size_t to_send;

	if (!meta_transfer.active || ev->window != meta_transfer.requestor ||
	    ev->atom != meta_transfer.property ||
	    ev->state != XCB_PROPERTY_DELETE)
		return 0;
	if (meta_transfer.offset >= meta_transfer.count) {
		xcb_change_property(xc, XCB_PROP_MODE_REPLACE,
				    meta_transfer.requestor,
				    meta_transfer.property, XCB_ATOM_ATOM, 32, 0,
				    NULL);
		xcb_change_window_attributes(xc, meta_transfer.requestor,
					     XCB_CW_EVENT_MASK,
					     &meta_transfer.saved_mask);
		xcb_flush(xc);
		free(meta_transfer.values);
		memset(&meta_transfer, 0, sizeof(meta_transfer));
		printf("saver targets incr complete\n");
		fflush(stdout);
		return 1;
	}
	to_send = meta_transfer.count - meta_transfer.offset;
	if (to_send > 100)
		to_send = 100;
	xcb_change_property(xc, XCB_PROP_MODE_REPLACE,
			    meta_transfer.requestor, meta_transfer.property,
			    XCB_ATOM_ATOM, 32, (uint32_t)to_send,
			    meta_transfer.values + meta_transfer.offset);
	xcb_flush(xc);
	meta_transfer.offset += to_send;
	return 1;
}

static void saver_list_add(xcb_atom_t **list, size_t *count, size_t *cap,
			   xcb_atom_t atom)
{
	if (*count >= *cap) {
		*cap *= 2;
		*list = realloc(*list, *cap * sizeof(xcb_atom_t));
	}
	(*list)[(*count)++] = atom;
}

static void serve_saver_targets(xcb_selection_request_event_t *req)
{
	xcb_atom_t property = req->property == XCB_ATOM_NONE ? req->target :
								 req->property;
	xcb_atom_t *list;
	size_t count = 0, cap = 64;
	int i;

	list = malloc(cap * sizeof(xcb_atom_t));
	saver_list_add(&list, &count, &cap, atom_targets);
	saver_list_add(&list, &count, &cap, atom_save_targets);
	for (i = 0; i < saver_count; i++)
		saver_list_add(&list, &count, &cap, saver_entries[i].target);
	if (saver_offer_sizes)
		saver_list_add(&list, &count, &cap, atom_target_sizes);
	if (saver_extra_fallback) {
		saver_list_add(&list, &count, &cap, atom_delete);
		saver_list_add(&list, &count, &cap, atom_insert_property);
		saver_list_add(&list, &count, &cap, atom_insert_selection);
		saver_list_add(&list, &count, &cap, atom_multiple);
		saver_list_add(&list, &count, &cap, atom_timestamp);
		saver_list_add(&list, &count, &cap, XCB_ATOM_NONE);
		if (saver_count > 0)
			saver_list_add(&list, &count, &cap,
				       saver_entries[0].target);
	}
	if (saver_overlong) {
		for (i = 0; i < 1100; i++)
			saver_list_add(&list, &count, &cap, saver_fillers[i]);
	}
	printf("saver targets served count=%zu\n", count);
	fflush(stdout);
	if (saver_targets_incr) {
		if (!meta_incr_start(req, list, count)) {
			free(list);
			send_selection_notify(req, XCB_ATOM_NONE);
			return;
		}
		send_selection_notify(req, property);
		return;
	}
	xcb_change_property(xc, XCB_PROP_MODE_REPLACE, req->requestor, property,
			    XCB_ATOM_ATOM, 32, (uint32_t)count, list);
	free(list);
	send_selection_notify(req, property);
}

static void serve_saver_sizes(xcb_selection_request_event_t *req)
{
	xcb_atom_t property = req->property == XCB_ATOM_NONE ? req->target :
								 req->property;
	uint32_t pairs[64];
	int i;

	for (i = 0; i < saver_sizes_count; i++) {
		pairs[2 * i] = saver_sizes[i].target;
		pairs[2 * i + 1] = saver_sizes[i].estimate;
	}
	xcb_change_property(xc, XCB_PROP_MODE_REPLACE, req->requestor, property,
			    XCB_ATOM_ATOM, 32, (uint32_t)(2 * saver_sizes_count),
			    pairs);
	send_selection_notify(req, property);
}

static void serve_saver_request(xcb_selection_request_event_t *req)
{
	xcb_atom_t property = req->property == XCB_ATOM_NONE ? req->target :
								 req->property;
	SaverEntry *entry;
	struct stat st;
	long long waited;
	SaverEntry *utf8_entry;

	if (req->selection == atom_primary) {
		static const char primary_text[] = "primary mirror text";

		if (req->target == atom_targets) {
			xcb_atom_t targets[2];

			targets[0] = atom_targets;
			targets[1] = XCB_ATOM_STRING;
			xcb_change_property(xc, XCB_PROP_MODE_REPLACE,
					    req->requestor, property,
					    XCB_ATOM_ATOM, 32, 2, targets);
			send_selection_notify(req, property);
			return;
		}
		if (req->target == XCB_ATOM_STRING) {
			xcb_change_property(xc, XCB_PROP_MODE_REPLACE,
					    req->requestor, property,
					    XCB_ATOM_STRING, 8,
					    strlen(primary_text), primary_text);
			send_selection_notify(req, property);
			return;
		}
		send_selection_notify(req, XCB_ATOM_NONE);
		return;
	}
	if (req->target == atom_targets) {
		serve_saver_targets(req);
		return;
	}
	if (req->target == atom_target_sizes && saver_offer_sizes) {
		serve_saver_sizes(req);
		return;
	}
	entry = saver_find(req->target);
	if (!entry || entry->refuse) {
		if (entry && entry->delay_ms > 0)
			usleep((useconds_t)entry->delay_ms * 1000);
		send_selection_notify(req, XCB_ATOM_NONE);
		return;
	}
	if (req->target == atom_png)
		saver_png_requests++;
	if (saver_block_png && req->target == atom_png &&
	    saver_png_requests >= 2 && !saver_block_done) {
		printf("saver blocking png\n");
		fflush(stdout);
		waited = 0;
		while (stat(saver_block_file, &st) != 0 && waited < 15000) {
			usleep(50000);
			waited += 50;
		}
		saver_block_done = 1;
		printf("saver unblocked png\n");
		fflush(stdout);
	}
	if (saver_reacquire && req->target == atom_png &&
	    saver_png_requests >= 2 && !saver_reacquired) {
		utf8_entry = saver_find(atom_utf8);
		if (utf8_entry) {
			free(utf8_entry->data);
			utf8_entry->data = text_data("after text\n");
			utf8_entry->len = strlen("after text\n");
		}
		{
			SaverEntry *png_entry = saver_find(atom_png);
			size_t pi;

			if (png_entry) {
				free(png_entry->data);
				png_entry->data = malloc(8192);
				for (pi = 0; pi < 8192; pi++)
					png_entry->data[pi] =
						(unsigned char)(255 - (pi & 0xff));
				png_entry->len = 8192;
			}
		}
		xcb_set_selection_owner(xc, win, atom_clipboard,
					XCB_TIME_CURRENT_TIME);
		xcb_flush(xc);
		saver_reacquired = 1;
		printf("saver reacquired\n");
		fflush(stdout);
	}
	if (entry->delay_ms > 0)
		usleep((useconds_t)entry->delay_ms * 1000);
	if (entry->format32) {
		xcb_change_property(xc, XCB_PROP_MODE_REPLACE, req->requestor,
				    property, entry->ret_type, 32,
				    (uint32_t)(entry->len / 4), entry->data);
		send_selection_notify(req, property);
		return;
	}
	if (entry->use_incr) {
		if (!clip_incr_send_start(xc, &saver_transfer, req, atom_incr,
					  entry->ret_type, entry->data,
					  entry->len, entry->chunk_size)) {
			send_selection_notify(req, XCB_ATOM_NONE);
			return;
		}
		saver_last_incr_target = entry->target;
		send_selection_notify(req, property);
		printf("saver incr started target=0x%x\n",
		       (unsigned int)entry->target);
		fflush(stdout);
		return;
	}
	xcb_change_property(xc, XCB_PROP_MODE_REPLACE, req->requestor, property,
			    entry->ret_type, 8, (uint32_t)entry->len, entry->data);
	send_selection_notify(req, property);
	printf("saver direct served target=0x%x type=0x%x len=%zu\n",
	       (unsigned int)entry->target, (unsigned int)entry->ret_type,
	       entry->len);
	fflush(stdout);
}

static void saver_poll_trigger(void);
static void saver_save_notify(const xcb_selection_notify_event_t *ev);

static int serve_saver(const char *mode, const char *block_file)
{
	xcb_generic_event_t *ev;
	int was_active;

	saver_configure(mode);
	saver_block_file = block_file;
	saver_trigger_path = getenv("CLIPTEST_SAVE_TRIGGER");
	xcb_set_selection_owner(xc, win, atom_clipboard,
				XCB_TIME_CURRENT_TIME);
	if (saver_reacquire)
		xcb_set_selection_owner(xc, win, atom_primary,
					XCB_TIME_CURRENT_TIME);
	xcb_flush(xc);
	if (selection_owner(atom_clipboard) != win) {
		fprintf(stderr, "saver failed to own CLIPBOARD\n");
		return 3;
	}
	printf("saver ready win=0x%x\n", (unsigned int)win);
	fflush(stdout);
	for (;;) {
		ev = xcb_poll_for_event(xc);
		if (!ev) {
			if (xcb_connection_has_error(xc))
				return 4;
			xcb_flush(xc);
			saver_poll_trigger();
			usleep(20000);
			continue;
		}
		if ((ev->response_type & 0x7f) == XCB_SELECTION_REQUEST) {
			serve_saver_request(
				(xcb_selection_request_event_t *)ev);
		} else if ((ev->response_type & 0x7f) ==
			   XCB_PROPERTY_NOTIFY) {
			if (meta_incr_property_notify(
				    (xcb_property_notify_event_t *)ev)) {
			} else {
				was_active = saver_transfer.active;
				if (was_active && saver_trickle_delay_ms > 0 &&
				    ((xcb_property_notify_event_t *)ev)->window ==
				    saver_transfer.requestor &&
				    ((xcb_property_notify_event_t *)ev)->atom ==
				    saver_transfer.property &&
				    ((xcb_property_notify_event_t *)ev)->state ==
				    XCB_PROPERTY_DELETE)
					usleep((useconds_t)saver_trickle_delay_ms *
					       1000);
				clip_incr_send_property_notify(
					xc, &saver_transfer,
					(xcb_property_notify_event_t *)ev);
				if (was_active && !saver_transfer.active) {
					printf("saver conversion complete "
					       "target=0x%x\n",
					       (unsigned int)saver_last_incr_target);
					fflush(stdout);
				}
			}
		} else if ((ev->response_type & 0x7f) ==
			   XCB_SELECTION_NOTIFY) {
			saver_save_notify(
				(const xcb_selection_notify_event_t *)ev);
		} else if ((ev->response_type & 0x7f) ==
			   XCB_DESTROY_NOTIFY) {
			if (meta_transfer.active &&
			    ((xcb_destroy_notify_event_t *)ev)->window ==
			    meta_transfer.requestor) {
				xcb_change_window_attributes(
					xc, meta_transfer.requestor,
					XCB_CW_EVENT_MASK,
					&meta_transfer.saved_mask);
				free(meta_transfer.values);
				memset(&meta_transfer, 0,
				       sizeof(meta_transfer));
			} else {
				clip_incr_send_destroy_notify(
					xc, &saver_transfer,
					(xcb_destroy_notify_event_t *)ev);
			}
		}
		free(ev);
	}
}

static xcb_keycode_t keycode_for_keysym(xcb_connection_t *c, xkb_keysym_t want)
{
	xcb_keycode_t found = 0;
	struct xkb_context *ctx;
	struct xkb_keymap *keymap;
	xkb_keycode_t kc, min_kc, max_kc;
	const xkb_keysym_t *syms;
	int dev, n;

	if (!xkb_x11_setup_xkb_extension(c,
					 XKB_X11_MIN_MAJOR_XKB_VERSION,
					 XKB_X11_MIN_MINOR_XKB_VERSION,
					 XKB_X11_SETUP_XKB_EXTENSION_NO_FLAGS,
					 NULL, NULL, NULL, NULL))
		return 0;
	ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
	if (!ctx)
		return 0;
	dev = xkb_x11_get_core_keyboard_device_id(c);
	if (dev < 0) {
		xkb_context_unref(ctx);
		return 0;
	}
	keymap = xkb_x11_keymap_new_from_device(ctx, c, dev,
						XKB_KEYMAP_COMPILE_NO_FLAGS);
	if (!keymap) {
		xkb_context_unref(ctx);
		return 0;
	}
	min_kc = xkb_keymap_min_keycode(keymap);
	max_kc = xkb_keymap_max_keycode(keymap);
	for (kc = min_kc; kc <= max_kc; kc++) {
		n = xkb_keymap_key_get_syms_by_level(keymap, kc, 0, 0, &syms);
		if (n > 0 && syms[0] == want) {
			found = (xcb_keycode_t)kc;
			break;
		}
	}
	xkb_keymap_unref(keymap);
	xkb_context_unref(ctx);
	return found;
}

static int send_ctrl_v(const char *window_id)
{
	xcb_keycode_t keycode;
	xcb_key_press_event_t ev;
	xcb_window_t target;

	target = (xcb_window_t)strtoul(window_id, NULL, 0);
	if (target == 0)
		return 2;

	keycode = keycode_for_keysym(xc, XKB_KEY_v);
	if (!keycode)
		return 3;

	memset(&ev, 0, sizeof(ev));
	ev.response_type = XCB_KEY_PRESS;
	ev.detail = keycode;
	ev.root = root_window;
	ev.event = target;
	ev.root_x = 1;
	ev.root_y = 1;
	ev.event_x = 1;
	ev.event_y = 1;
	ev.state = XCB_KEY_BUT_MASK_CONTROL;
	ev.same_screen = 1;
	ev.time = XCB_TIME_CURRENT_TIME;

	xcb_set_input_focus(xc, XCB_INPUT_FOCUS_PARENT, target,
			    XCB_TIME_CURRENT_TIME);
	WXSendEvent32(xc, &ev, sizeof(ev), 0, target, XCB_EVENT_MASK_KEY_PRESS);

	ev.response_type = XCB_KEY_RELEASE;
	WXSendEvent32(xc, &ev, sizeof(ev), 0, target, XCB_EVENT_MASK_KEY_RELEASE);
	xcb_flush(xc);

	return 0;
}

static int forge_key(const char *window_id, const char *key_name, int shift)
{
	xcb_key_press_event_t event;
	xcb_generic_error_t *error;
	xcb_keycode_t keycode;
	xcb_window_t target;
	xkb_keysym_t sym;

	if (strcmp(key_name, "b") == 0)
		sym = XKB_KEY_b;
	else if (strcmp(key_name, "s") == 0)
		sym = XKB_KEY_s;
	else if (strcmp(key_name, "Delete") == 0)
		sym = XKB_KEY_Delete;
	else if (strcmp(key_name, "Return") == 0)
		sym = XKB_KEY_Return;
	else if (strcmp(key_name, "Escape") == 0)
		sym = XKB_KEY_Escape;
	else
		return 2;

	target = (xcb_window_t)strtoul(window_id, NULL, 0);
	keycode = keycode_for_keysym(xc, sym);
	if (!target || !keycode)
		return 2;
	memset(&event, 0, sizeof(event));
	event.response_type = XCB_KEY_PRESS;
	event.event = target;
	event.root = root_window;
	event.detail = keycode;
	event.state = shift ? XCB_MOD_MASK_SHIFT : 0;
	error = xcb_request_check(xc, xcb_send_event_checked(xc, 0, target,
							    XCB_EVENT_MASK_KEY_PRESS,
							    (char *)&event));
	if (error) {
		free(error);
		return 2;
	}
	return 0;
}

static int read_clipboard(void)
{
	xcb_generic_event_t *ev;
	xcb_atom_t type;
	xcb_selection_notify_event_t *sn;
	unsigned char *data;
	size_t data_len, i;
	unsigned long checksum = 0;
	long long deadline;

	xcb_delete_property(xc, win, atom_property);
	xcb_convert_selection(xc, win, atom_clipboard, atom_png, atom_property,
			      XCB_TIME_CURRENT_TIME);
	xcb_flush(xc);

	deadline = clip_monotonic_ms() + 3000;
	for (;;) {
		int wait_ms = (int)(deadline - clip_monotonic_ms());

		if (wait_ms < 0)
			wait_ms = 0;
		if (!clip_wait_event(xc, &ev, wait_ms)) {
			fprintf(stderr, "timed out waiting for XCB_SELECTION_NOTIFY\n");
			return 4;
		}
		if ((ev->response_type & 0x7f) == XCB_SELECTION_NOTIFY)
			break;
		free(ev);
	}

	sn = (xcb_selection_notify_event_t *)ev;
	if (sn->property == XCB_ATOM_NONE) {
		fprintf(stderr, "selection denied\n");
		free(ev);
		return 4;
	}
	free(ev);

	data = clip_retrieve_property(xc, win, atom_property, atom_incr,
				      CLIP_DEFAULT_MAX_BYTES, 3000,
				      NULL, NULL, &type, &data_len);
	if (!data) {
		fprintf(stderr, "failed to read selection property\n");
		return 5;
	}

	for (i = 0; i < data_len; i++)
		checksum = (checksum + data[i]) & 0xffffffffUL;
	printf("%zu %lu\n", data_len, checksum);

	free(data);
	return 0;
}

static int set_save_property(const char *csv)
{
	xcb_atom_t values[128];
	size_t count = 0;
	char *copy, *saveptr, *token;

	copy = strdup(csv);
	saveptr = NULL;
	for (token = strtok_r(copy, ",", &saveptr); token;
	     token = strtok_r(NULL, ",", &saveptr)) {
		if (count >= 128)
			break;
		values[count++] = atom_for_name(token);
	}
	free(copy);
	xcb_change_property(xc, XCB_PROP_MODE_REPLACE, win, atom_property,
			    XCB_ATOM_ATOM, 32, (uint32_t)count, values);
	xcb_flush(xc);
	return 0;
}

static int verify_null_property(xcb_atom_t property)
{
	xcb_get_property_cookie_t ck;
	xcb_get_property_reply_t *rep;

	ck = xcb_get_property(xc, 0, win, property,
			      XCB_GET_PROPERTY_TYPE_ANY, 0, 0);
	rep = xcb_get_property_reply(xc, ck, NULL);
	if (!rep)
		return 0;
	printf("save property type=0x%x format=%u len=%u\n",
	       (unsigned int)rep->type, rep->format, rep->value_len);
	fflush(stdout);
	if (rep->type == atom_null && rep->format == 8 &&
	    rep->value_len == 0) {
		free(rep);
		return 1;
	}
	free(rep);
	return 0;
}

static int request_save_common(const char *csv, int use_property,
			       int use_current, int synthetic, int bad_kind)
{
	xcb_selection_notify_event_t sev;
	xcb_timestamp_t ts;
	xcb_window_t mgr;
	xcb_atom_t property_arg;
	uint32_t bytes32[1];

	if (bad_kind == 1) {
		xcb_change_property(xc, XCB_PROP_MODE_REPLACE, win,
				    atom_property, XCB_ATOM_STRING, 8, 1, "x");
	} else if (bad_kind == 2) {
		bytes32[0] = atom_utf8;
		xcb_change_property(xc, XCB_PROP_MODE_REPLACE, win,
				    atom_property, XCB_ATOM_ATOM, 8, 4, bytes32);
	} else if (bad_kind == 3) {
		xcb_change_property(xc, XCB_PROP_MODE_REPLACE, win,
				    atom_property, XCB_ATOM_ATOM, 32, 0, NULL);
	} else if (use_property) {
		set_save_property(csv);
	}
	xcb_flush(xc);
	mgr = selection_owner(atom_clipboard_manager);
	if (!mgr) {
		fprintf(stderr, "no CLIPBOARD_MANAGER owner\n");
		return 10;
	}
	ts = use_current ? XCB_TIME_CURRENT_TIME : acquire_test_timestamp();
	property_arg = (use_property || bad_kind) ? atom_property :
						    XCB_ATOM_NONE;
	if (synthetic) {
		union {
			xcb_selection_request_event_t event;
			char bytes[32];
		} message;
		xcb_generic_error_t *error;

		memset(&message, 0, sizeof(message));
		message.event.response_type = XCB_SELECTION_REQUEST | 0x80;
		message.event.owner = mgr;
		message.event.requestor = win;
		message.event.selection = atom_clipboard_manager;
		message.event.target = atom_save_targets;
		message.event.property = property_arg;
		message.event.time = ts;
		error = xcb_request_check(xc,
			xcb_send_event_checked(xc, 0, mgr, 0, message.bytes));
		free(error);
	} else {
		xcb_convert_selection(xc, win, atom_clipboard_manager,
				      atom_save_targets, property_arg, ts);
	}
	xcb_flush(xc);
	if (!wait_notify_for(atom_clipboard_manager, atom_save_targets, &sev,
			     25000)) {
		fprintf(stderr, "save notify timeout\n");
		return 10;
	}
	if (sev.property == XCB_ATOM_NONE) {
		fprintf(stderr, "save refused\n");
		return 10;
	}
	if (!verify_null_property(sev.property)) {
		fprintf(stderr, "save success property is not zero-length "
			"type NULL\n");
		return 11;
	}
	printf("save success\n");
	fflush(stdout);
	return 0;
}

static int request_save_duplicate_overflow(void)
{
	xcb_selection_notify_event_t sev;
	xcb_timestamp_t ts;
	int i, refused = 0;

	set_save_property("UTF8_STRING,image/png");
	ts = acquire_test_timestamp();
	for (i = 0; i < 6; i++) {
		xcb_convert_selection(xc, win, atom_clipboard_manager,
				      atom_save_targets, atom_property, ts);
	}
	xcb_flush(xc);
	for (i = 0; i < 6; i++) {
		if (!wait_notify_for(atom_clipboard_manager, atom_save_targets,
				     &sev, 25000)) {
			fprintf(stderr, "duplicate overflow timeout at %d\n",
				i);
			return 10;
		}
		if (sev.property != XCB_ATOM_NONE) {
			fprintf(stderr, "duplicate overflow unexpected success\n");
			return 11;
		}
		refused++;
	}
	printf("duplicate overflow refused count=%d\n", refused);
	fflush(stdout);
	return 0;
}

#define SAVER_SAVE_MAX 16

typedef struct {
	char tag[64];
	xcb_timestamp_t time;
} SaverPendingSave;

static SaverPendingSave saver_pending[SAVER_SAVE_MAX];
static int saver_pending_count;

static void saver_pending_add(const char *tag, xcb_timestamp_t ts)
{
	if (saver_pending_count >= SAVER_SAVE_MAX)
		return;
	snprintf(saver_pending[saver_pending_count].tag,
		 sizeof(saver_pending[saver_pending_count].tag), "%s", tag);
	saver_pending[saver_pending_count].time = ts;
	saver_pending_count++;
}

static void saver_send_convert(const char *tag, xcb_atom_t property,
			       xcb_timestamp_t ts)
{
	saver_pending_add(tag, ts);
	xcb_convert_selection(xc, win, atom_clipboard_manager,
			      atom_save_targets, property, ts);
	xcb_flush(xc);
	printf("saver save %s sent\n", tag);
	fflush(stdout);
}

static void saver_send_synthetic(const char *tag, xcb_atom_t property)
{
	union {
		xcb_selection_request_event_t event;
		char bytes[32];
	} message;
	xcb_window_t mgr;
	xcb_generic_error_t *error;

	mgr = selection_owner(atom_clipboard_manager);
	if (!mgr) {
		printf("saver save %s rc=10\n", tag);
		fflush(stdout);
		return;
	}
	memset(&message, 0, sizeof(message));
	message.event.response_type = XCB_SELECTION_REQUEST | 0x80;
	message.event.owner = mgr;
	message.event.requestor = win;
	message.event.selection = atom_clipboard_manager;
	message.event.target = atom_save_targets;
	message.event.property = property;
	message.event.time = XCB_TIME_CURRENT_TIME;
	saver_pending_add(tag, XCB_TIME_CURRENT_TIME);
	error = xcb_request_check(xc,
		xcb_send_event_checked(xc, 0, mgr, 0, message.bytes));
	free(error);
	xcb_flush(xc);
	printf("saver save %s sent\n", tag);
	fflush(stdout);
}

static void saver_save_notify(const xcb_selection_notify_event_t *ev)
{
	int i, idx, rc;

	if (ev->selection != atom_clipboard_manager ||
	    ev->target != atom_save_targets || saver_pending_count == 0)
		return;
	idx = 0;
	for (i = 0; i < saver_pending_count; i++) {
		if (saver_pending[i].time == ev->time) {
			idx = i;
			break;
		}
	}
	if (ev->property == XCB_ATOM_NONE)
		rc = 10;
	else
		rc = verify_null_property(ev->property) ? 0 : 11;
	printf("saver save %s rc=%d\n", saver_pending[idx].tag, rc);
	fflush(stdout);
	for (i = idx + 1; i < saver_pending_count; i++)
		saver_pending[i - 1] = saver_pending[i];
	saver_pending_count--;
}

static void saver_poll_trigger(void)
{
	char buf[2048];
	char tagbuf[64];
	char *saveptr, *tag, *kind, *arg, *extra;
	FILE *f;
	uint32_t bytes32[1];
	char t2[80];
	xcb_timestamp_t ts[6];
	int i, j, bad_kind, seen;

	if (!saver_trigger_path)
		return;
	f = fopen(saver_trigger_path, "r");
	if (!f)
		return;
	if (!fgets(buf, sizeof(buf), f)) {
		fclose(f);
		unlink(saver_trigger_path);
		return;
	}
	fclose(f);
	unlink(saver_trigger_path);
	tag = strtok_r(buf, " \t\r\n", &saveptr);
	kind = strtok_r(NULL, " \t\r\n", &saveptr);
	arg = strtok_r(NULL, " \t\r\n", &saveptr);
	extra = strtok_r(NULL, " \t\r\n", &saveptr);
	if (!tag || !kind)
		return;
	snprintf(tagbuf, sizeof(tagbuf), "%s", tag);
	tag = tagbuf;
	if (strcmp(kind, "prop") == 0 && arg) {
		set_save_property(arg);
		saver_send_convert(tag, atom_property, XCB_TIME_CURRENT_TIME);
	} else if (strcmp(kind, "none") == 0) {
		saver_send_convert(tag, XCB_ATOM_NONE, XCB_TIME_CURRENT_TIME);
	} else if (strcmp(kind, "badprop") == 0 && arg) {
		bad_kind = strcmp(arg, "string") == 0 ? 1 :
			   strcmp(arg, "atom8") == 0 ? 2 : 3;
		if (bad_kind == 1) {
			xcb_change_property(xc, XCB_PROP_MODE_REPLACE, win,
					    atom_property, XCB_ATOM_STRING, 8, 1,
					    "x");
		} else if (bad_kind == 2) {
			bytes32[0] = atom_utf8;
			xcb_change_property(xc, XCB_PROP_MODE_REPLACE, win,
					    atom_property, XCB_ATOM_ATOM, 8, 4,
					    bytes32);
		} else {
			xcb_change_property(xc, XCB_PROP_MODE_REPLACE, win,
					    atom_property, XCB_ATOM_ATOM, 32, 0,
					    NULL);
		}
		xcb_flush(xc);
		saver_send_convert(tag, atom_property, XCB_TIME_CURRENT_TIME);
	} else if (strcmp(kind, "synthetic") == 0 && arg) {
		set_save_property(arg);
		saver_send_synthetic(tag, atom_property);
	} else if (strcmp(kind, "duplicate") == 0 && arg) {
		set_save_property(arg);
		for (i = 0; i < 6; i++) {
			snprintf(t2, sizeof(t2), "%s%d", tag, i);
			saver_send_convert(t2, atom_property,
					   XCB_TIME_CURRENT_TIME);
		}
	} else if (strcmp(kind, "burst") == 0 && arg && extra) {
		for (i = 0; i < 6; i++) {
			ts[i] = acquire_test_timestamp();
			for (;;) {
				seen = 0;
				for (j = 0; j < i; j++) {
					if (ts[j] == ts[i])
						seen = 1;
				}
				if (!seen)
					break;
				usleep(3000);
				ts[i] = acquire_test_timestamp();
			}
		}
		set_save_property(arg);
		saver_send_convert(tag, atom_property, ts[0]);
		snprintf(t2, sizeof(t2), "%s-f1", tag);
		saver_send_convert(t2, XCB_ATOM_NONE, ts[1]);
		snprintf(t2, sizeof(t2), "%s-f2", tag);
		saver_send_convert(t2, XCB_ATOM_NONE, ts[2]);
		snprintf(t2, sizeof(t2), "%s-f3", tag);
		saver_send_convert(t2, XCB_ATOM_NONE, ts[3]);
		snprintf(t2, sizeof(t2), "%s-f4", tag);
		saver_send_convert(t2, XCB_ATOM_NONE, ts[4]);
		snprintf(t2, sizeof(t2), "%s-over", tag);
		saver_send_convert(t2, XCB_ATOM_NONE, ts[5]);
	}
}

static int read_selection_to_file(const char *sel_name,
				  const char *target_name,
				  const char *outfile)
{
	xcb_selection_notify_event_t sev;
	xcb_atom_t selection, target, type;
	unsigned char *data;
	size_t len;
	FILE *fp;

	selection = atom_for_name(sel_name);
	target = atom_for_name(target_name);
	xcb_delete_property(xc, win, atom_property);
	xcb_convert_selection(xc, win, selection, target, atom_property,
			      XCB_TIME_CURRENT_TIME);
	xcb_flush(xc);
	if (!wait_notify_for(selection, target, &sev, 10000) ||
	    sev.property == XCB_ATOM_NONE) {
		fprintf(stderr, "read-selection refused\n");
		return 10;
	}
	data = clip_retrieve_property(xc, win, atom_property, atom_incr,
				      CLIP_DEFAULT_MAX_BYTES, 5000, NULL,
				      NULL, &type, &len);
	if (!data) {
		fprintf(stderr, "read-selection retrieve failed\n");
		return 11;
	}
	fp = fopen(outfile, "wb");
	if (!fp) {
		free(data);
		return 12;
	}
	if (len > 0 && fwrite(data, 1, len, fp) != len) {
		fclose(fp);
		free(data);
		return 12;
	}
	fclose(fp);
	printf("ok type=0x%x len=%zu\n", (unsigned int)type, len);
	fflush(stdout);
	free(data);
	return 0;
}

static int read32_selection(const char *sel_name, const char *target_name)
{
	xcb_selection_notify_event_t sev;
	xcb_atom_t selection, target;
	xcb_get_property_cookie_t ck;
	xcb_get_property_reply_t *rep;
	uint32_t *values;
	uint32_t i;

	selection = atom_for_name(sel_name);
	target = atom_for_name(target_name);
	xcb_delete_property(xc, win, atom_property);
	xcb_convert_selection(xc, win, selection, target, atom_property,
			      XCB_TIME_CURRENT_TIME);
	xcb_flush(xc);
	if (!wait_notify_for(selection, target, &sev, 10000) ||
	    sev.property == XCB_ATOM_NONE) {
		fprintf(stderr, "read32 refused\n");
		return 10;
	}
	ck = xcb_get_property(xc, 1, win, atom_property,
			      XCB_GET_PROPERTY_TYPE_ANY, 0, 64);
	rep = xcb_get_property_reply(xc, ck, NULL);
	if (!rep)
		return 11;
	printf("type=0x%x format=%u len=%u values=", (unsigned int)rep->type,
	       rep->format, rep->value_len);
	if (rep->format == 32) {
		values = xcb_get_property_value(rep);
		for (i = 0; i < rep->value_len; i++)
			printf("%s%u", i ? "," : "", values[i]);
	}
	printf("\n");
	fflush(stdout);
	free(rep);
	return 0;
}

static int print_selection_owner(const char *sel_name)
{
	xcb_atom_t selection = atom_for_name(sel_name);
	xcb_window_t owner = selection_owner(selection);

	printf("owner 0x%x\n", (unsigned int)owner);
	fflush(stdout);
	return owner ? 0 : 10;
}

static int manager_watch(void)
{
	xcb_generic_event_t *ev;
	uint32_t mask = XCB_EVENT_MASK_STRUCTURE_NOTIFY;
	xcb_window_t root0 = xcconn_root(xc, 0);

	xcb_change_window_attributes(xc, root0, XCB_CW_EVENT_MASK, &mask);
	xcb_flush(xc);
	printf("manager watcher ready\n");
	fflush(stdout);
	for (;;) {
		ev = xcb_wait_for_event(xc);
		if (!ev)
			return 4;
		if ((ev->response_type & 0x7f) == XCB_CLIENT_MESSAGE) {
			xcb_client_message_event_t *cm =
				(xcb_client_message_event_t *)ev;
			if (cm->type == atom_manager) {
				printf("MANAGER ts=%u sel=%u win=0x%x "
				       "format=%u\n",
				       cm->data.data32[0], cm->data.data32[1],
				       (unsigned int)cm->data.data32[2],
				       cm->format);
				fflush(stdout);
			}
		}
		free(ev);
	}
}

static int claim_manager(void)
{
	xcb_generic_event_t *ev;

	xcb_set_selection_owner(xc, win, atom_clipboard_manager,
				XCB_TIME_CURRENT_TIME);
	xcb_flush(xc);
	if (selection_owner(atom_clipboard_manager) != win) {
		fprintf(stderr, "claim-manager failed\n");
		return 3;
	}
	printf("manager claimed win=0x%x\n", (unsigned int)win);
	fflush(stdout);
	for (;;) {
		ev = xcb_wait_for_event(xc);
		if (!ev)
			return 4;
		if ((ev->response_type & 0x7f) == XCB_SELECTION_REQUEST)
			send_selection_notify(
				(xcb_selection_request_event_t *)ev,
				XCB_ATOM_NONE);
		free(ev);
	}
}

static long long probe_abort_at;

static int probe_abort_fn(void *udata)
{
	(void)udata;
	return probe_abort_at >= 0 && clip_monotonic_ms() >= probe_abort_at;
}

static int probe_incr(int deadline_ms, int abort_after_ms)
{
	xcb_selection_notify_event_t sev;
	xcb_atom_t target, type;
	unsigned char *data;
	size_t len;
	long long start, elapsed;
	ClipAbortFn abort_fn = NULL;

	target = atom_for_name("application/x-trickle");
	xcb_delete_property(xc, win, atom_property);
	xcb_convert_selection(xc, win, atom_clipboard, target, atom_property,
			      XCB_TIME_CURRENT_TIME);
	xcb_flush(xc);
	if (!wait_notify_for(atom_clipboard, target, &sev, 10000) ||
	    sev.property == XCB_ATOM_NONE) {
		fprintf(stderr, "probe conversion refused\n");
		return 10;
	}
	start = clip_monotonic_ms();
	probe_abort_at = -1;
	if (abort_after_ms >= 0) {
		abort_fn = probe_abort_fn;
		probe_abort_at = start + abort_after_ms;
	}
	data = clip_retrieve_property_deadline(xc, win, atom_property,
					       atom_incr,
					       CLIP_DEFAULT_MAX_BYTES, 5000,
					       NULL, NULL,
					       abort_fn ? start + 30000 :
					       start + deadline_ms,
					       abort_fn, &type, &len);
	elapsed = clip_monotonic_ms() - start;
	if (data) {
		printf("probe unexpected success len=%zu elapsed=%lld\n", len,
		       elapsed);
		free(data);
		return 11;
	}
	printf("probe failed elapsed=%lld\n", elapsed);
	fflush(stdout);
	return 0;
}

static int show_heads(void)
{
	ClipHead heads[CLIP_MAX_HEADS];
	int n, i;

	n = clipQueryHeads(xc, root_window, heads, CLIP_MAX_HEADS);
	printf("%d\n", n);
	for (i = 0; i < n; i++)
		printf("%d %d %d %d\n", heads[i].x, heads[i].y, heads[i].w, heads[i].h);
	return 0;
}

static int map_focus_window(int x, int y, int w, int h)
{
	xcb_generic_error_t *err;
	uint32_t vals[4];

	vals[0] = (uint32_t)x;
	vals[1] = (uint32_t)y;
	vals[2] = (uint32_t)w;
	vals[3] = (uint32_t)h;
	xcb_configure_window(xc, win,
			     XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y |
			     XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT,
			     vals);
	/* sync after the map so the window is viewable before the focus
	 * request, nested servers reject the focus of a just-mapped window
	 * otherwise */
	err = xcb_request_check(xc, xcb_map_window_checked(xc, win));
	free(err);
	err = xcb_request_check(xc, xcb_set_input_focus_checked(xc,
				XCB_INPUT_FOCUS_PARENT, win, XCB_CURRENT_TIME));
	free(err);
	printf("mapped 0x%lx at %d,%d %dx%d\n", (unsigned long)win, x, y, w, h);
	fflush(stdout);
	for (;;)
		pause();
	return 0;
}

static int receive_paste_keys(void)
{
	xcb_generic_error_t *error;
	xcb_generic_event_t *event;
	xcb_key_press_event_t *key_event;
	xcb_keycode_t insert;
	uint32_t mask, size[2];

	insert = keycode_for_keysym(xc, XKB_KEY_Insert);
	if (!insert)
		return 2;
	mask = XCB_EVENT_MASK_KEY_PRESS | XCB_EVENT_MASK_KEY_RELEASE;
	xcb_change_window_attributes(xc, win, XCB_CW_EVENT_MASK, &mask);
	size[0] = 200;
	size[1] = 100;
	xcb_configure_window(xc, win, XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT, size);
	error = xcb_request_check(xc, xcb_map_window_checked(xc, win));
	if (error) {
		free(error);
		return 2;
	}
	error = xcb_request_check(xc, xcb_set_input_focus_checked(xc, XCB_INPUT_FOCUS_PARENT,
								  win, XCB_CURRENT_TIME));
	if (error) {
		free(error);
		return 2;
	}
	printf("paste receiver ready 0x%x\n", (unsigned int)win);
	fflush(stdout);
	while ((event = xcb_wait_for_event(xc))) {
		if ((event->response_type & 0x7f) == XCB_KEY_PRESS) {
			key_event = (xcb_key_press_event_t *)event;
			if (key_event->detail == insert) {
				printf("paste key state=0x%x synthetic=%d\n", key_event->state,
				       !!(event->response_type & 0x80));
				fflush(stdout);
			}
		}
		free(event);
	}
	return 1;
}

static int window_geom(const char *window_id)
{
	xcb_get_geometry_reply_t *g;
	xcb_translate_coordinates_reply_t *t;
	xcb_window_t target = (xcb_window_t)strtoul(window_id, NULL, 0);

	g = xcb_get_geometry_reply(xc, xcb_get_geometry(xc, target), NULL);
	if (!g) {
		fprintf(stderr, "window-geom: cannot get geometry\n");
		return 2;
	}
	t = xcb_translate_coordinates_reply(xc,
			xcb_translate_coordinates(xc, target, root_window, 0, 0),
			NULL);
	if (!t) {
		fprintf(stderr, "window-geom: cannot translate\n");
		free(g);
		return 2;
	}
	printf("%d %d %u %u\n", t->dst_x, t->dst_y, g->width, g->height);
	free(t);
	free(g);
	return 0;
}

static int warp_pointer(int x, int y)
{
	xcb_query_pointer_reply_t *pr;

	xcb_warp_pointer(xc, XCB_NONE, root_window, 0, 0, 0, 0,
			 (int16_t)x, (int16_t)y);
	xcb_flush(xc);

	pr = xcb_query_pointer_reply(xc, xcb_query_pointer(xc, root_window), NULL);
	if (!pr) {
		printf("warped: query failed\n");
		return 2;
	}
	printf("warped: %d,%d\n", pr->root_x, pr->root_y);
	fflush(stdout);
	free(pr);

	/* hold the connection: nested servers can resync the pointer from
	 * their host window when the warping client disconnects */
	for (;;)
		pause();
	return 0;
}

static int print_monotonic(void)
{
	printf("%lld\n", clip_monotonic_ms());
	return 0;
}

static int show_pointer(void)
{
	xcb_query_pointer_reply_t *pr;
	xcb_get_input_focus_reply_t *fr;

	pr = xcb_query_pointer_reply(xc, xcb_query_pointer(xc, root_window), NULL);
	if (!pr) {
		printf("pointer: query failed\n");
		return 2;
	}
	printf("pointer: %d,%d child 0x%x\n", pr->root_x, pr->root_y,
	       (unsigned int)pr->child);
	free(pr);

	fr = xcb_get_input_focus_reply(xc, xcb_get_input_focus(xc), NULL);
	if (!fr) {
		printf("focus: query failed\n");
		return 2;
	}
	printf("focus: 0x%x\n", (unsigned int)fr->focus);
	free(fr);
	return 0;
}

/* accept-and-close stub for the backoff drive test: bind sockpath,
 * accept count connections, log monotonic ms per accept */
static int stub_ipc(const char *sockpath, const char *logpath, int count)
{
	struct sockaddr_un addr;
	FILE *log;
	int lfd, cfd, i;

	log = fopen(logpath, "a");
	if (!log) {
		perror("stub-ipc: cannot open log");
		return 2;
	}
	unlink(sockpath);
	memset(&addr, 0, sizeof(addr));
	lfd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (lfd < 0) {
		perror("stub-ipc: socket");
		fclose(log);
		return 2;
	}
	addr.sun_family = AF_UNIX;
	strncpy(addr.sun_path, sockpath, sizeof(addr.sun_path) - 1);
	if (bind(lfd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
		fprintf(stderr, "stub-ipc: bind %s: %s\n", sockpath, strerror(errno));
		close(lfd);
		fclose(log);
		return 2;
	}
	if (listen(lfd, 5) < 0) {
		fprintf(stderr, "stub-ipc: listen %s: %s\n", sockpath, strerror(errno));
		close(lfd);
		fclose(log);
		return 2;
	}
	fprintf(log, "listening %lld\n", clip_monotonic_ms());
	fflush(log);
	for (i = 0; i < count; i++) {
		cfd = accept(lfd, NULL, NULL);
		if (cfd < 0) {
			if (errno == EINTR) {
				i--;
				continue;
			}
			perror("stub-ipc: accept");
			break;
		}
		fprintf(log, "accept %lld\n", clip_monotonic_ms());
		fflush(log);
		close(cfd);
	}
	unlink(sockpath);
	close(lfd);
	fclose(log);
	return 0;
}

/* Impersonate the wmaker IPC endpoint: accept wmclipd's event
 * subscription and push one popup tick event, then hold the connection
 * open until the test kills us. */
static int fake_tick(int keyed)
{
	static const char keyed_body[] =
		"{first = NO;keyed = YES;payload = \"wmclipd-popup\";}";
	static const char unkeyed_body[] =
		"{first = NO;keyed = NO;payload = \"wmclipd-popup\";}";
	const char *tick_body = keyed ? keyed_body : unkeyed_body;
	struct sockaddr_un addr;
	char *path, *body;
	char parent[sizeof(addr.sun_path)];
	uint32_t type, len;
	size_t plen;
	int lfd, cfd;

	path = wIPCSocketPath(NULL);
	if (strlen(path) >= sizeof(addr.sun_path)) {
		fprintf(stderr, "fake-tick: socket path too long: %s\n", path);
		return 2;
	}

	/* wIPCConnect requires the socket directory to be 0700-owned */
	snprintf(parent, sizeof(parent), "%s", path);
	plen = strlen(parent);
	while (plen > 1 && parent[plen - 1] != '/')
		plen--;
	if (plen > 1)
		parent[plen - 1] = '\0';
	if (mkdir(parent, 0700) < 0 && errno != EEXIST) {
		perror(parent);
		return 2;
	}

	lfd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (lfd < 0) {
		perror("socket");
		return 2;
	}
	memset(&addr, 0, sizeof(addr));
	addr.sun_family = AF_UNIX;
	memcpy(addr.sun_path, path, strlen(path) + 1);
	unlink(path);
	if (bind(lfd, (struct sockaddr *)&addr, sizeof(addr)) < 0 ||
	    listen(lfd, 1) < 0) {
		perror(path);
		return 2;
	}
	printf("fake-tick listening on %s\n", path);
	fflush(stdout);

	cfd = accept(lfd, NULL, NULL);
	if (cfd < 0) {
		perror("accept");
		return 2;
	}
	if (wIPCRecv(cfd, &type, &body, &len) == 0)
		free(body);

	if (wIPCSend(cfd, WIPC_EVENT_BIT | WIPC_EV_TICK, tick_body,
		     strlen(tick_body)) < 0) {
		perror("fake-tick: tick send");
		return 2;
	}
	printf("tick sent\n");
	fflush(stdout);

	for (;;)
		pause();
	return 0;
}

static void send_xdnd_message(xcb_window_t target, xcb_atom_t type,
			      uint32_t a, uint32_t b, uint32_t c,
			      uint32_t d, uint32_t e)
{
	union {
		xcb_client_message_event_t ev;
		char bytes[32];
	} message;

	memset(&message, 0, sizeof(message));
	message.ev.response_type = XCB_CLIENT_MESSAGE;
	message.ev.format = 32;
	message.ev.window = target;
	message.ev.type = type;
	message.ev.data.data32[0] = a;
	message.ev.data.data32[1] = b;
	message.ev.data.data32[2] = c;
	message.ev.data.data32[3] = d;
	message.ev.data.data32[4] = e;
	WXSendEvent32(xc, &message.ev, sizeof(message.ev), 0, target, 0);
}

static int xdnd_drop(const char *window_id, const char *mode,
		     const char *type_name, const char *path)
{
	xcb_window_t target;
	xcb_atom_t atom_xdnd_enter;
	xcb_atom_t atom_xdnd_position;
	xcb_atom_t atom_xdnd_drop;
	xcb_atom_t atom_xdnd_finished;
	xcb_atom_t atom_xdnd_selection;
	xcb_atom_t atom_xdnd_action_copy;
	xcb_atom_t atom_uri;
	xcb_atom_t atom_plain;
	xcb_timestamp_t timestamp;
	long long deadline;
	int use_incr;

	target = (xcb_window_t)strtoul(window_id, NULL, 0);
	use_incr = strcmp(mode, "incr") == 0;
	if (!intern_named("XdndEnter", &atom_xdnd_enter))
		return 2;
	if (!intern_named("XdndPosition", &atom_xdnd_position))
		return 2;
	if (!intern_named("XdndDrop", &atom_xdnd_drop))
		return 2;
	if (!intern_named("XdndFinished", &atom_xdnd_finished))
		return 2;
	if (!intern_named("XdndSelection", &atom_xdnd_selection))
		return 2;
	if (!intern_named("XdndActionCopy", &atom_xdnd_action_copy))
		return 2;
	if (!intern_named("text/uri-list", &atom_uri))
		return 2;
	if (!intern_named("text/plain", &atom_plain))
		return 2;
	serve_type = strcmp(type_name, "uri") == 0 ? atom_uri : atom_plain;
	if (!load_payload_file(path))
		return 2;

	timestamp = acquire_test_timestamp();
	xcb_set_selection_owner(xc, win, atom_xdnd_selection, timestamp);
	xcb_flush(xc);
	if (selection_owner(atom_xdnd_selection) != win) {
		fprintf(stderr, "failed to own XdndSelection\n");
		return 3;
	}

	if (serve_type == atom_uri)
		send_xdnd_message(target, atom_xdnd_enter, win, 5u << 24,
				  atom_uri, atom_plain, 0);
	else
		send_xdnd_message(target, atom_xdnd_enter, win, 5u << 24,
				  atom_plain, 0, 0);
	send_xdnd_message(target, atom_xdnd_position, win, 0, 0,
			  timestamp, atom_xdnd_action_copy);
	send_xdnd_message(target, atom_xdnd_drop, win, 0, timestamp, 0, 0);
	xcb_flush(xc);

	deadline = clip_monotonic_ms() + 10000;
	for (;;) {
		xcb_generic_event_t *ev;
		int wait_ms = (int)(deadline - clip_monotonic_ms());
		uint8_t rt;

		if (wait_ms <= 0)
			return 4;
		if (!clip_wait_event(xc, &ev, wait_ms))
			return 4;
		rt = ev->response_type & 0x7f;
		if (rt == XCB_SELECTION_REQUEST) {
			serve_request((xcb_selection_request_event_t *)ev,
				      use_incr);
		} else if (rt == XCB_PROPERTY_NOTIFY) {
			clip_incr_send_property_notify(xc, &transfer,
				(xcb_property_notify_event_t *)ev);
		} else if (rt == XCB_DESTROY_NOTIFY) {
			clip_incr_send_destroy_notify(xc, &transfer,
				(xcb_destroy_notify_event_t *)ev);
		} else if (rt == XCB_CLIENT_MESSAGE) {
			xcb_client_message_event_t *cm =
				(xcb_client_message_event_t *)ev;

			if (cm->type == atom_xdnd_finished && cm->window == win) {
				printf("finished accepted=%u\n",
				       (unsigned int)(cm->data.data32[1] & 1));
				fflush(stdout);
				free(ev);
				return 0;
			}
		}
		free(ev);
	}
}

static int init_x11(void)
{
	xcb_intern_atom_cookie_t cookies[5];
	xcb_intern_atom_reply_t *rep;
	uint32_t mask;
	int screen_num;
	int i = 0;

	xc = xcconn_open(NULL, "wmclipd_cliptest", 0, &screen_num);
	if (!xc)
		return 0;

	root_window = xcconn_root(xc, screen_num);

	cookies[i++] = xcb_intern_atom(xc, 0, strlen("CLIPBOARD"), "CLIPBOARD");
	cookies[i++] = xcb_intern_atom(xc, 0, strlen("TARGETS"), "TARGETS");
	cookies[i++] = xcb_intern_atom(xc, 0, strlen("image/png"), "image/png");
	cookies[i++] = xcb_intern_atom(xc, 0, strlen("INCR"), "INCR");
	cookies[i++] = xcb_intern_atom(xc, 0, strlen("WMCLIPD_TEST"), "WMCLIPD_TEST");

	i = 0;
	rep = xcb_intern_atom_reply(xc, cookies[i++], NULL);
	if (!rep) goto fail;
	atom_clipboard = rep->atom; free(rep);
	atom_primary = XCB_ATOM_PRIMARY;
	rep = xcb_intern_atom_reply(xc, cookies[i++], NULL);
	if (!rep) goto fail;
	atom_targets = rep->atom; free(rep);
	rep = xcb_intern_atom_reply(xc, cookies[i++], NULL);
	if (!rep) goto fail;
	atom_png = rep->atom; free(rep);
	serve_type = atom_png;
	rep = xcb_intern_atom_reply(xc, cookies[i++], NULL);
	if (!rep) goto fail;
	atom_incr = rep->atom; free(rep);
	rep = xcb_intern_atom_reply(xc, cookies[i++], NULL);
	if (!rep) goto fail;
	atom_property = rep->atom; free(rep);
	if (!intern_named("CLIPBOARD_MANAGER", &atom_clipboard_manager))
		goto fail;
	if (!intern_named("SAVE_TARGETS", &atom_save_targets))
		goto fail;
	if (!intern_named("TARGET_SIZES", &atom_target_sizes))
		goto fail;
	if (!intern_named("MULTIPLE", &atom_multiple))
		goto fail;
	if (!intern_named("DELETE", &atom_delete))
		goto fail;
	if (!intern_named("INSERT_PROPERTY", &atom_insert_property))
		goto fail;
	if (!intern_named("INSERT_SELECTION", &atom_insert_selection))
		goto fail;
	if (!intern_named("TIMESTAMP", &atom_timestamp))
		goto fail;
	if (!intern_named("NULL", &atom_null))
		goto fail;
	if (!intern_named("MANAGER", &atom_manager))
		goto fail;
	if (!intern_named("UTF8_STRING", &atom_utf8))
		goto fail;
	if (!intern_named("image/jpeg", &atom_jpeg))
		goto fail;
	if (!intern_named("TEXT", &atom_text))
		goto fail;

	win = xcb_generate_id(xc);
	xcb_create_window(xc, XCB_COPY_FROM_PARENT, win, root_window,
			  0, 0, 1, 1, 0, XCB_WINDOW_CLASS_COPY_FROM_PARENT,
			  XCB_COPY_FROM_PARENT, 0, NULL);
	mask = XCB_EVENT_MASK_PROPERTY_CHANGE;
	xcb_change_window_attributes(xc, win, XCB_CW_EVENT_MASK, &mask);
	xcb_flush(xc);

	return 1;
fail:
	fprintf(stderr, "wmclipd_cliptest: intern_atom reply failed\n");
	return 0;
}

int main(int argc, char **argv)
{
	if (!init_x11())
		return 1;

	if (argc >= 2 && strcmp(argv[1], "serve-primary-direct") == 0)
		return serve_primary(0, argc >= 3 ? strtoul(argv[2], NULL, 10) : 4096);
	if (argc >= 2 && strcmp(argv[1], "serve-primary-incr") == 0)
		return serve_primary(1, argc >= 3 ? strtoul(argv[2], NULL, 10) : 131072);
	if (argc >= 3 && strcmp(argv[1], "serve-clipboard-file") == 0)
		return serve_clipboard_file(argv[2], 0);
	if (argc >= 3 && strcmp(argv[1], "serve-clipboard-file-incr") == 0)
		return serve_clipboard_file(argv[2], 1);
	if (argc >= 4 && strcmp(argv[1], "serve-clipboard-typed") == 0)
		return serve_typed_file(argv[2], argv[3]);
	if (argc >= 2 && strcmp(argv[1], "serve-string") == 0)
		return serve_string(argc >= 3 ? argv[2] : "wmclipd cliptest");
	if (argc >= 3 && strcmp(argv[1], "send-ctrl-v") == 0)
		return send_ctrl_v(argv[2]);
	if (argc >= 5 && strcmp(argv[1], "forge-key") == 0)
		return forge_key(argv[2], argv[3], strcmp(argv[4], "shift") == 0);
	if (argc >= 2 && strcmp(argv[1], "read-clipboard") == 0)
		return read_clipboard();
	if (argc >= 3 && strcmp(argv[1], "serve-saver") == 0)
		return serve_saver(argv[2], argc >= 4 ? argv[3] : NULL);
	if (argc >= 3 && strcmp(argv[1], "request-save") == 0)
		return request_save_common(argv[2], 1,
					   argc >= 4 && strcmp(argv[3], "current") == 0,
					   0, 0);
	if (argc >= 2 && strcmp(argv[1], "request-save-none") == 0)
		return request_save_common(NULL, 0,
					   argc >= 3 && strcmp(argv[2], "current") == 0,
					   0, 0);
	if (argc >= 3 && strcmp(argv[1], "request-save-synthetic") == 0)
		return request_save_common(argv[2], 1, 0, 1, 0);
	if (argc >= 3 && strcmp(argv[1], "request-save-badprop") == 0) {
		int kind = strcmp(argv[2], "string") == 0 ? 1 :
			   strcmp(argv[2], "atom8") == 0 ? 2 : 3;
		return request_save_common("UTF8_STRING", 0, 0, 0, kind);
	}
	if (argc >= 2 && strcmp(argv[1], "request-save-duplicate-overflow") == 0)
		return request_save_duplicate_overflow();
	if (argc >= 5 && strcmp(argv[1], "read-selection") == 0)
		return read_selection_to_file(argv[2], argv[3], argv[4]);
	if (argc >= 4 && strcmp(argv[1], "read32-selection") == 0)
		return read32_selection(argv[2], argv[3]);
	if (argc >= 3 && strcmp(argv[1], "selection-owner") == 0)
		return print_selection_owner(argv[2]);
	if (argc >= 2 && strcmp(argv[1], "manager-watch") == 0)
		return manager_watch();
	if (argc >= 2 && strcmp(argv[1], "claim-manager") == 0)
		return claim_manager();
	if (argc >= 3 && strcmp(argv[1], "claim-clipboard-text") == 0) {
		payload_len = strlen(argv[2]);
		payload = malloc(payload_len ? payload_len : 1);
		if (!payload) {
			perror("malloc");
			return 1;
		}
		memcpy(payload, argv[2], payload_len);
		serve_type = XCB_ATOM_STRING;
		return serve_selection(atom_clipboard, 0,
				       "clipboard text ready");
	}
	if (argc >= 3 && strcmp(argv[1], "probe-incr-deadline") == 0)
		return probe_incr(atoi(argv[2]), -1);
	if (argc >= 3 && strcmp(argv[1], "probe-incr-abort") == 0)
		return probe_incr(0, atoi(argv[2]));
	if (argc >= 2 && strcmp(argv[1], "heads") == 0)
		return show_heads();
	if (argc >= 6 && strcmp(argv[1], "map-window") == 0)
		return map_focus_window(atoi(argv[2]), atoi(argv[3]),
					atoi(argv[4]), atoi(argv[5]));
	if (argc >= 4 && strcmp(argv[1], "warp") == 0)
		return warp_pointer(atoi(argv[2]), atoi(argv[3]));
	if (argc >= 3 && strcmp(argv[1], "window-geom") == 0)
		return window_geom(argv[2]);
	if (argc >= 2 && strcmp(argv[1], "monotonic") == 0)
		return print_monotonic();
	if (argc >= 2 && strcmp(argv[1], "pointer") == 0)
		return show_pointer();
	if (argc >= 2 && strcmp(argv[1], "receive-paste") == 0)
		return receive_paste_keys();
	if (argc >= 3 && strcmp(argv[1], "stale-clear") == 0)
		return send_stale_clear(strcmp(argv[2], "primary") == 0 ? atom_primary :
				       strcmp(argv[2], "manager") == 0 ? atom_clipboard_manager :
				       atom_clipboard);
	if (argc >= 5 && strcmp(argv[1], "stub-ipc") == 0)
		return stub_ipc(argv[2], argv[3], atoi(argv[4]));
	if (argc >= 6 && strcmp(argv[1], "xdnd-drop") == 0)
		return xdnd_drop(argv[2], argv[3], argv[4], argv[5]);
	if (argc >= 2 && strcmp(argv[1], "fake-tick") == 0)
		return fake_tick(argc < 3 || strcmp(argv[2], "unkeyed") != 0);

	fprintf(stderr, "usage: %s serve-primary-direct|serve-primary-incr|serve-clipboard-file|serve-clipboard-file-incr|serve-clipboard-typed|serve-string|send-ctrl-v|forge-key <window> <b|s|Delete|Return> <shift|none>|read-clipboard|heads|window-geom <window>|map-window|warp|pointer|receive-paste|stale-clear|fake-tick [unkeyed]|stub-ipc <sock> <log> <count>|xdnd-drop <window> <direct|incr> <uri|plain> <file>|monotonic\n",
		argv[0]);
	return 2;
}
