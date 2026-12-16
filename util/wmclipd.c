/*
 *  wmclipd - X11 clipboard daemon with Window Maker screenshot IPC support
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

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/types.h>

#include <xcb/xcb.h>
#include <xcb/xfixes.h>
#include <xcb-imdkit/encoding.h>

#include <xkbcommon/xkbcommon-keysyms.h>
#include <xcb/xtest.h>

#include <WINGs/WUtil.h>
#include <WINGs/WIPC.h>
#include <WINGs/WINGs.h>
#include <WINGs/WXProp.h>
#include <WINGs/WINGsP.h>
#include <wraster.h>

#include "config.h"
#include "clip_common.h"
#include "clip_geom.h"
#include "xcconn.h"
#include "../src/wconfig.h"

#define IPC_RECONNECT_MIN_MS 250
#define IPC_RECONNECT_MAX_MS 8000
#define IPC_STABLE_MS        5000
#define IPC_GIVEUP_MS        (10LL * 60 * 1000)
#define SELECTION_WAIT_MS  1000
#define INCR_WAIT_MS       5000
#define PRIMARY_DEBOUNCE_MS 300

#define CLIP_HISTORY_DEFAULT_CAPACITY 10
#define CLIP_HISTORY_MAX_BYTES   ((size_t)16 * 1024 * 1024)
#define CLIP_TTL_MIN_SECONDS     5
#define CLIP_TTL_MAX_SECONDS     (365L * 24 * 60 * 60)
#define CLIP_POPUP_TICK          "wmclipd-popup"
#define CLIP_POPUP_POLL_MS       250
#define CLIP_POPUP_PREVIEW_LEN   64
#define CLIP_POPUP_PIN_CHAR      "\xF0\x9F\x93\x8C"  /* U+1F4CC pushpin */
#define CLIP_POPUP_PIN_LEN       4
#define CLIP_EXPORT_MAX_TRIES    10000
#define CLIP_EXPORT_STEM_SIZE    256
#define CLIP_BASE64_MAX_INPUT    ((size_t)1024 * 1024)
#define SAVE_TARGETS_MAX_ITEMS   32
#define SAVE_PENDING_MAX         4
#define CLIP_TARGETS_MAX         (1 + 1 + 5 + SAVE_TARGETS_MAX_ITEMS)
#define CLIP_SAVE_TARGET_MAX     ((size_t)16 * 1024 * 1024)
#define CLIP_SAVE_TOTAL_MAX      ((size_t)64 * 1024 * 1024)
#define CAPTURE_DEADLINE_MS      (60LL * 1000)
#define SAVE_TARGETS_DEADLINE_MS (60LL * 1000)
#define TARGETS_READ_MAX_ITEMS   1024

typedef enum {
	CONTENT_EMPTY,
	CONTENT_CAPTURED,
	CONTENT_SCREENSHOT
} ContentKind;

typedef struct {
	xcb_atom_t target;
	xcb_atom_t type;
	unsigned char *data;
	size_t size;
} ClipSavedTarget;

typedef struct {
	ContentKind kind;
	unsigned char *data;
	size_t size;
	xcb_atom_t type;
	char *path;
	char *uri;
	int owns;
	ClipSavedTarget *save_set;
	size_t save_count;
	int cooperative;
} ClipBuffer;

typedef struct ClipHistoryEntry {
	ContentKind kind;
	unsigned char *data;
	size_t size;
	xcb_atom_t type;
	time_t wall_time;
	long long mono_ms;
	char *text_preview;
	char *image_path;
	char *uri;
	int pinned;
	int width;
	int height;
} ClipHistoryEntry;

typedef struct {
	ClipHistoryEntry **entries;
	int count;
	int capacity;
	int pinned_count;
} ClipHistory;

static const char *prog;
static xcb_connection_t *xc;
static int screen_num = 0;
static xcb_window_t owner_window;
static xcb_window_t root_window;
static int xfixes_first_event;
static int run_clipboard;
static int run_screenshots;
static int history_capacity = CLIP_HISTORY_DEFAULT_CAPACITY;
static int history_enabled;
static int persist_enabled;
static int history_writes_suppressed;
static char *history_file_override;
static long long ttl_seconds;
static int verbose;
static volatile sig_atomic_t running = 1;

static xcb_atom_t atom_clipboard;
static xcb_atom_t atom_primary;
static xcb_atom_t atom_targets;
static xcb_atom_t atom_incr;
static xcb_atom_t atom_utf8;
static xcb_atom_t atom_text;
static xcb_atom_t atom_compound_text;
static xcb_atom_t atom_png;
static xcb_atom_t atom_jpeg;
static xcb_atom_t atom_uri_list;
static xcb_atom_t atom_text_plain;
static xcb_atom_t atom_text_plain_utf8;
static xcb_atom_t atom_wmclipd_property;
static xcb_atom_t atom_clipboard_manager;
static xcb_atom_t atom_save_targets;
static xcb_atom_t atom_target_sizes;
static xcb_atom_t atom_multiple;
static xcb_atom_t atom_delete;
static xcb_atom_t atom_insert_property;
static xcb_atom_t atom_insert_selection;
static xcb_atom_t atom_timestamp;
static xcb_atom_t atom_manager_message;
static xcb_atom_t atom_null;
static xcb_atom_t atom_wmclipd_timestamp;

static ClipBuffer clipboard_buffer;
static ClipBuffer primary_buffer;
static ClipIncrSend incr;
static ClipBuffer *incr_source;
static uint64_t clipboard_generation;
static uint64_t primary_generation;
static struct {
	int active;
	xcb_window_t target;
	uint64_t clipboard_generation;
	uint64_t primary_generation;
} pending_base64_paste;

static xcb_timestamp_t primary_pending_ts;
static long long primary_pending_deadline;

static xcb_window_t manager_window;
static xcb_timestamp_t manager_claim_time;
static int manager_owns;
static int capture_in_progress;
static int save_in_progress;
static xcb_window_t save_source_owner;
static uint64_t clipboard_set_serial;
static int save_cancel;
static int clipboard_revalidate_pending;
static xcb_window_t deferred_clipboard_owner;
static xcb_timestamp_t deferred_clipboard_time;
static xcb_selection_request_event_t save_active_request;
static int save_active_valid;
static uint64_t save_start_set_serial;
static int drain_in_progress;

typedef struct {
	xcb_selection_request_event_t request;
	long long deadline_ms;
	uint64_t set_serial;
} ClipPendingSave;

static ClipPendingSave save_pending[SAVE_PENDING_MAX];
static size_t save_pending_count;
static ClipPendingSave save_overflow;
static int save_overflow_pending;

static ClipHistory history;
static int popup_active;
/* pending popup tick, coalesced because keyboard auto-repeat fires the
 * binding repeatedly while the chord is held */
static int popup_tick_pending;
static bool popup_tick_keyed;
/* end of the last popup, used to spot auto-repeat echoes of the same
 * gesture that arrive after it closed */
static long long popup_last_close_ms;
/* set when history_add_from_buffer mutates the ring while the popup
 * loop is running, so it can rebuild its list */
static int popup_history_dirty;
static int popup_ipc_fd = -1;
static long long ipc_stable_ms;
static long long giveup_deadline_ms;
static int ipc_backoff_ms = IPC_RECONNECT_MIN_MS;
static long long next_ipc_connect;
static WMScreen *popup_wscr;
static WMWindow *popup_win;
static WMList *popup_list;
static int popup_mapped;
static WMFont *popup_bold_font;
static WMFont *popup_norm_font;
static WMColor *popup_dim_color;
static WMColor *popup_sel_color;
static WMColor *popup_bg_color;
static int popup_item_h;
static int popup_icon_size;
static WMHashTable *popup_thumbs;

static void handle_selection_request(xcb_selection_request_event_t *req);
static void handle_selection_clear(xcb_selection_clear_event_t *ev);
static void handle_property_notify(xcb_property_notify_event_t *ev);
static void handle_destroy_notify(xcb_destroy_notify_event_t *ev);
static void show_clipboard_popup(bool keyed);
static void history_add_from_buffer(const ClipBuffer *buf);
static void history_evict_over_capacity(void);
static void flush_primary_pending(void);
static void drain_pending_work(void);
static void handle_selection_change(xcb_xfixes_selection_notify_event_t *ev);
static void execute_save_targets(const xcb_selection_request_event_t *req,
				 long long deadline_ms, uint64_t start_serial);

static void usage(FILE *out)
{
	fprintf(out,
		"Usage: %s [--clipboard] [--screenshots] [--history N] [--ttl DURATION] [--persist]\n"
		"          [--history-file PATH] [--debug]\n"
		"       %s --help|-h\n"
		"       %s --version|-v\n"
		"Options:\n"
		"  --clipboard    Run as an X11 clipboard manager. Claims CLIPBOARD_MANAGER\n"
		"                 and honors SAVE_TARGETS.\n"
		"  --debug        Print runtime diagnostics to stderr.\n"
		"  --help, -h     Show this message.\n"
		"  --history N    Keep the last N clipboard entries in a history ring (default %d, 0 disables).\n"
		"  --history-file PATH\n"
		"                 Store the persistent history in PATH instead of the default\n"
		"                 location. Implies --persist.\n"
		"  --persist      Save the history ring to disk on clean exit (SIGTERM/SIGINT\n"
		"                 or X disconnect) and restore it on the next start. History\n"
		"                 can contain secrets, so this is opt-in. Default file:\n"
		"                 $XDG_STATE_HOME/WindowMaker/wmclipd-history, mode 0600\n"
		"                 (fallback ~/.local/state).\n"
		"  --screenshots  Subscribe to Window Maker screenshot IPC events and publish them to CLIPBOARD.\n"
		"                 The singular --screenshot is accepted as an alias.\n"
		"  --ttl DURATION Expire history entries after DURATION, e.g. 30s, 10m, 2h, 1d\n"
		"                 (combinations like 1h30m are accepted, a bare number means\n"
		"                 seconds; minimum 5s, maximum 365d). 0 disables (default).\n"
		"  --version, -v  Print version information and exit.\n"
		"Popup: b copies a Base64 data URI to CLIPBOARD and PRIMARY and submits\n"
		"       Shift+Insert after held modifiers are released. Input is limited to 1 MiB.\n"
		"       s saves the selected entry to $XDG_DATA_HOME/WindowMaker/Clipboard\n"
		"       (fallback ~/.local/share), copies its UTF-8 path to both selections,\n"
		"       and dismisses the popup without pasting or adding it to history.\n"
		"       Text exports retain their original encoding. The file remains if\n"
		"       selection publication fails.\n",
		prog, prog, prog, CLIP_HISTORY_DEFAULT_CAPACITY);
}

static void signal_handler(int signo)
{
	(void)signo;
	running = 0;
}

static void debug_log(const char *fmt, ...)
	__attribute__((__format__(printf, 1, 2)));

static void debug_log(const char *fmt, ...)
{
	va_list args;

	if (!verbose)
		return;

	fprintf(stderr, "%s: ", prog);
	va_start(args, fmt);
	vfprintf(stderr, fmt, args);
	va_end(args);
	fputc('\n', stderr);
}

/* lost X connection: unwind through the graceful shutdown */
static void clip_dead_hook(xcb_connection_t *dconn)
{
	(void)dconn;

	debug_log("X connection lost");
	running = 0;
}

/* X errors are the only signal a requestor can give when it dies
 * between the attribute probe and the StructureNotify mask change */
static void clip_error_hook(xcb_connection_t *dconn, unsigned int error_code,
			    unsigned int major_opcode, unsigned int minor_opcode,
			    unsigned long resource_id, unsigned long serial)
{
	(void)dconn;
	(void)error_code;
	(void)major_opcode;
	(void)minor_opcode;
	(void)serial;

	if (clip_incr_send_handle_error(&incr, resource_id)) {
		incr_source = NULL;
		debug_log("cancelled INCR transfer: X error on requestor 0x%lx",
			  resource_id);
	}
}

static char *debug_atom_name(xcb_atom_t atom)
{
	xcb_get_atom_name_cookie_t ck;
	xcb_get_atom_name_reply_t *rep;
	char *copy;
	int len;

	if (atom == XCB_ATOM_NONE)
		return wstrdup("None");

	ck = xcb_get_atom_name(xc, atom);
	rep = xcb_get_atom_name_reply(xc, ck, NULL);
	if (!rep)
		return wstrdup("unknown");

	len = xcb_get_atom_name_name_length(rep);
	copy = wmalloc(len + 1);
	memcpy(copy, xcb_get_atom_name_name(rep), len);
	copy[len] = '\0';
	free(rep);
	return copy;
}

static const char *debug_selection_name(xcb_atom_t selection)
{
	if (selection == atom_clipboard)
		return "CLIPBOARD";
	if (selection == atom_primary)
		return "PRIMARY";
	return "selection";
}

static int buffer_has_payload(const ClipBuffer *buf)
{
	if (buf->kind == CONTENT_CAPTURED)
		return buf->data != NULL;
	if (buf->kind == CONTENT_SCREENSHOT)
		return buf->path != NULL || buf->data != NULL;
	return 0;
}

static int is_text_atom(xcb_atom_t atom)
{
	return atom == atom_utf8 ||
	       atom == XCB_ATOM_STRING ||
	       atom == atom_text ||
	       atom == atom_compound_text ||
	       atom == atom_text_plain ||
	       atom == atom_text_plain_utf8;
}

static int is_image_atom(xcb_atom_t atom)
{
	return atom == atom_png || atom == atom_jpeg;
}

static int valid_utf8(const unsigned char *data, size_t size)
{
	size_t i = 0, need, j;
	unsigned char c, second;

	while (i < size) {
		c = data[i];
		if (c < 0x80) {
			i++;
			continue;
		}
		if (c >= 0xc2 && c <= 0xdf)
			need = 2;
		else if (c >= 0xe0 && c <= 0xef)
			need = 3;
		else if (c >= 0xf0 && c <= 0xf4)
			need = 4;
		else
			return 0;
		if (need > size - i)
			return 0;
		second = data[i + 1];
		if ((second & 0xc0) != 0x80 ||
		    (c == 0xe0 && second < 0xa0) ||
		    (c == 0xed && second >= 0xa0) ||
		    (c == 0xf0 && second < 0x90) ||
		    (c == 0xf4 && second >= 0x90))
			return 0;
		for (j = 2; j < need; j++) {
			if ((data[i + j] & 0xc0) != 0x80)
				return 0;
		}
		i += need;
	}
	return 1;
}

static int append_compound_piece(unsigned char *out, size_t capacity, size_t *used,
				 const unsigned char *prefix, size_t prefix_size,
				 const unsigned char *data, size_t size, size_t characters)
{
	unsigned char input[1100];
	char *decoded;
	size_t length, count, i;
	static int initialized;

	if (prefix_size > sizeof(input) || size > sizeof(input) - prefix_size)
		return 0;
	if (!initialized) {
		xcb_compound_text_init();
		initialized = 1;
	}
	memcpy(input, prefix, prefix_size);
	memcpy(input + prefix_size, data, size);
	decoded = xcb_compound_text_to_utf8((char *)input, prefix_size + size, &length);
	if (!decoded)
		return 0;
	count = 0;
	for (i = 0; i < length; i++) {
		if (((unsigned char)decoded[i] & 0xc0) != 0x80)
			count++;
	}
	/* Some converters silently discard an incomplete final character. */
	if (count != characters || !valid_utf8((unsigned char *)decoded, length) ||
	    length > capacity - *used) {
		free(decoded);
		return 0;
	}
	memcpy(out + *used, decoded, length);
	*used += length;
	free(decoded);
	return 1;
}

static int compound_extended(const unsigned char *data, size_t size, size_t *consumed,
			     unsigned char *out, size_t capacity, size_t *used)
{
	unsigned char prefix[64];
	size_t length, name_len, pos, end, start, characters, width, header;

	if (size < 7 || data[0] != 0x1b || data[1] != '%' || data[2] != '/' ||
	    !(data[4] & 0x80) || !(data[5] & 0x80))
		return 0;
	length = ((size_t)(data[4] & 0x7f) << 7) | (data[5] & 0x7f);
	if (length > size - 6)
		return 0;
	name_len = 0;
	while (name_len < length && data[6 + name_len] != 0x02)
		name_len++;
	if (name_len == length || name_len + 7 > sizeof(prefix))
		return 0;
	if (data[3] == '1' &&
	    ((name_len == 10 && memcmp(data + 6, "iso8859-14", 10) == 0) ||
	     (name_len == 10 && memcmp(data + 6, "iso8859-15", 10) == 0))) {
		width = 1;
	} else if (data[3] == '2' &&
		   ((name_len == 6 && memcmp(data + 6, "big5-0", 6) == 0) ||
		    (name_len == 11 && memcmp(data + 6, "big5hkscs-0", 11) == 0) ||
		    (name_len == 5 && memcmp(data + 6, "gbk-0", 5) == 0))) {
		width = 2;
	} else {
		return 0;
	}
	header = name_len + 7;
	memcpy(prefix, data, header);
	pos = header;
	end = 6 + length;
	while (pos < end) {
		start = pos;
		characters = 0;
		while (pos < end && pos - start < 1024) {
			if (width > end - pos)
				return 0;
			if (pos - start + width > 1024)
				break;
			pos += width;
			characters++;
		}
		length = name_len + 1 + pos - start;
		prefix[4] = (unsigned char)(0x80 | (length >> 7));
		prefix[5] = (unsigned char)(0x80 | (length & 0x7f));
		if (!append_compound_piece(out, capacity, used, prefix, header,
					   data + start, pos - start, characters))
			return 0;
	}
	*consumed = end;
	return 1;
}

static int compound_text_to_utf8(const unsigned char *data, size_t size,
				 unsigned char **result, size_t *result_size)
{
	unsigned char gl[4] = { 0x1b, '(', 'B', 0 }, gr[4] = { 0x1b, '-', 'A', 0 };
	unsigned char *out, *prefix;
	size_t i, start, used, capacity, gl_len, gr_len, width, gl_width, gr_width;
	size_t prefix_len, chars, consumed;
	int utf8_mode, high;

	if (size > (SIZE_MAX - 1) / 4)
		return 0;
	capacity = size * 4;
	out = wmalloc(capacity + 1);
	i = 0;
	used = 0;
	gl_len = gr_len = 3;
	gl_width = gr_width = 1;
	utf8_mode = 0;
	while (i < size) {
		if (data[i] == 0x1b) {
			if (size - i >= 3 && data[i + 1] == '%' && data[i + 2] == 'G') {
				utf8_mode = 1;
				i += 3;
			} else if (size - i >= 3 && data[i + 1] == '%' && data[i + 2] == '@') {
				utf8_mode = 0;
				i += 3;
			} else if (!utf8_mode && size - i >= 3 &&
				   (data[i + 1] == '(' || data[i + 1] == ')' || data[i + 1] == '-')) {
				prefix = data[i + 1] == '(' ? gl : gr;
				memcpy(prefix, data + i, 3);
				if (prefix == gl) {
					gl_len = 3;
					gl_width = 1;
				} else {
					gr_len = 3;
					gr_width = 1;
				}
				i += 3;
				if (!append_compound_piece(out, capacity, &used, prefix, 3,
							   data + i, 0, 0))
					goto invalid;
			} else if (!utf8_mode && size - i >= 4 && data[i + 1] == '$' &&
				   (data[i + 2] == '(' || data[i + 2] == ')')) {
				prefix = data[i + 2] == '(' ? gl : gr;
				memcpy(prefix, data + i, 4);
				if (prefix == gl) {
					gl_len = 4;
					gl_width = 2;
				} else {
					gr_len = 4;
					gr_width = 2;
				}
				i += 4;
				if (!append_compound_piece(out, capacity, &used, prefix, 4,
							   data + i, 0, 0))
					goto invalid;
			} else if (!utf8_mode && size - i >= 3 && data[i + 1] == '%' &&
				   data[i + 2] == '/' &&
				   compound_extended(data + i, size - i, &consumed,
						     out, capacity, &used)) {
				i += consumed;
			} else {
				goto invalid;
			}
			continue;
		}
		if (utf8_mode) {
			start = i;
			while (i < size && data[i] != 0x1b)
				i++;
			if (!valid_utf8(data + start, i - start))
				goto invalid;
			memcpy(out + used, data + start, i - start);
			used += i - start;
			continue;
		}
		if (data[i] < 0x20 || data[i] == 0x20 || data[i] == 0x7f) {
			out[used++] = data[i++];
			continue;
		}
		if (data[i] == 0x9b)
			goto invalid;
		high = data[i] >= 0x80;
		prefix = high ? gr : gl;
		prefix_len = high ? gr_len : gl_len;
		width = high ? gr_width : gl_width;
		start = i;
		chars = 0;
		while (i < size && i - start + width <= 1024) {
			if (data[i] == 0x1b || data[i] == 0x9b || data[i] <= 0x20 ||
			    data[i] == 0x7f || (data[i] >= 0x80) != high)
				break;
			if (width > size - i)
				goto invalid;
			if (width == 2 &&
			    (data[i] < (high ? 0xa1 : 0x21) || data[i] > (high ? 0xfe : 0x7e) ||
			     data[i + 1] < (high ? 0xa1 : 0x21) ||
			     data[i + 1] > (high ? 0xfe : 0x7e)))
				goto invalid;
			i += width;
			chars++;
		}
		if (!chars || !append_compound_piece(out, capacity, &used, prefix, prefix_len,
						      data + start, i - start, chars))
			goto invalid;
	}
	out[used] = '\0';
	*result = out;
	*result_size = used;
	return 1;

invalid:
	wfree(out);
	return 0;
}

static char *base64_encode_uri(const char *prefix, const unsigned char *data, size_t size,
			       size_t *result_size)
{
	static const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	char *out;
	size_t prefix_len, encoded, i, j;
	uint32_t value;

	prefix_len = strlen(prefix);
	if (size > SIZE_MAX - 2)
		return NULL;
	encoded = (size + 2) / 3;
	if (encoded > (SIZE_MAX - prefix_len - 1) / 4)
		return NULL;
	encoded *= 4;
	out = wmalloc(prefix_len + encoded + 1);
	memcpy(out, prefix, prefix_len);
	j = prefix_len;
	for (i = 0; i < size; i += 3) {
		value = (uint32_t)data[i] << 16;
		if (size - i > 1)
			value |= (uint32_t)data[i + 1] << 8;
		if (size - i > 2)
			value |= data[i + 2];
		out[j++] = alphabet[(value >> 18) & 63];
		out[j++] = alphabet[(value >> 12) & 63];
		out[j++] = size - i > 1 ? alphabet[(value >> 6) & 63] : '=';
		out[j++] = size - i > 2 ? alphabet[value & 63] : '=';
	}
	out[j] = '\0';
	*result_size = j;
	return out;
}

static char *entry_base64_uri(const ClipHistoryEntry *entry, size_t *result_size)
{
	unsigned char *converted;
	const unsigned char *data;
	const char *prefix;
	char *uri;
	size_t size, i, n;

	if (!entry->data || entry->size > CLIP_BASE64_MAX_INPUT) {
		fprintf(stderr, "%s: cannot encode missing or oversized clipboard data\n", prog);
		return NULL;
	}
	converted = NULL;
	data = entry->data;
	size = entry->size;
	if (entry->type == atom_png)
		prefix = "data:image/png;base64,";
	else if (entry->type == atom_jpeg)
		prefix = "data:image/jpeg;base64,";
	else if (is_text_atom(entry->type)) {
		prefix = "data:text/plain;charset=utf-8;base64,";
		if (entry->type == XCB_ATOM_STRING) {
			converted = wmalloc(size * 2 + 1);
			n = 0;
			for (i = 0; i < size; i++) {
				if (data[i] < 0x80) {
					converted[n++] = data[i];
				} else {
					converted[n++] = 0xc0 | (data[i] >> 6);
					converted[n++] = 0x80 | (data[i] & 0x3f);
				}
			}
			data = converted;
			size = n;
		} else if (entry->type == atom_text || entry->type == atom_compound_text) {
			if (!compound_text_to_utf8(data, size, &converted, &n)) {
				fprintf(stderr, "%s: invalid or unsupported compound text\n", prog);
				return NULL;
			}
			data = converted;
			size = n;
		} else if (!valid_utf8(data, size)) {
			fprintf(stderr, "%s: clipboard text is not valid UTF-8\n", prog);
			return NULL;
		}
	} else {
		fprintf(stderr, "%s: cannot encode unsupported clipboard type\n", prog);
		return NULL;
	}
	uri = base64_encode_uri(prefix, data, size, result_size);
	wfree(converted);
	if (!uri)
		fprintf(stderr, "%s: encoded clipboard data is too large\n", prog);
	return uri;
}

static int buffer_is_saved_path(const ClipBuffer *buf)
{
	return buf->kind == CONTENT_CAPTURED && buf->type == atom_utf8 &&
	       buf->data && buf->path && buf->uri &&
	       strlen(buf->path) == buf->size &&
	       memcmp(buf->data, buf->path, buf->size) == 0 &&
	       valid_utf8(buf->data, buf->size);
}

static int selection_type_matches_target(xcb_atom_t target, xcb_atom_t actual)
{
	if (actual == target)
		return 1;
	return is_text_atom(target) && is_text_atom(actual);
}

static void free_save_set(ClipBuffer *buf)
{
	size_t i;

	for (i = 0; i < buf->save_count; i++)
		free(buf->save_set[i].data);
	wfree(buf->save_set);
	buf->save_set = NULL;
	buf->save_count = 0;
}

static void clear_buffer(ClipBuffer *buf)
{
	if (incr.active && incr_source == buf) {
		clip_incr_send_cancel(xc, &incr);
		incr_source = NULL;
	}

	free_save_set(buf);
	wfree(buf->data);
	wfree(buf->path);
	wfree(buf->uri);
	if (buf == &clipboard_buffer)
		clipboard_generation++;
	else if (buf == &primary_buffer)
		primary_generation++;
	memset(buf, 0, sizeof(*buf));
}

static void dispatch_during_capture(xcb_generic_event_t *ev, void *udata)
{
	uint8_t rt;

	(void)udata;
	if (ev->response_type & 0x80) {
		free(ev);
		return;
	}
	rt = ev->response_type & 0x7f;
	if (xfixes_first_event &&
	    rt == (uint8_t)(xfixes_first_event + XCB_XFIXES_SELECTION_NOTIFY))
		handle_selection_change((xcb_xfixes_selection_notify_event_t *)ev);
	else if (rt == XCB_SELECTION_REQUEST)
		handle_selection_request((xcb_selection_request_event_t *)ev);
	else if (rt == XCB_SELECTION_CLEAR)
		handle_selection_clear((xcb_selection_clear_event_t *)ev);
	else if (rt == XCB_PROPERTY_NOTIFY)
		handle_property_notify((xcb_property_notify_event_t *)ev);
	else if (rt == XCB_DESTROY_NOTIFY)
		handle_destroy_notify((xcb_destroy_notify_event_t *)ev);
	free(ev);
}

static int save_abort_fn(void *udata)
{
	(void)udata;
	return save_in_progress && save_cancel;
}

static int conversion_cancelled(long long deadline_ms)
{
	if (save_in_progress && save_cancel)
		return 1;
	if (deadline_ms >= 0 && clip_monotonic_ms() >= deadline_ms)
		return 1;
	return 0;
}

static int next_event_poll(long long deadline_ms, xcb_generic_event_t **ev_out)
{
	int wait_ms;

	if (WXEvqPending(xc))
		return WXEvqNext(xc, ev_out) ? 1 : 0;
	if (deadline_ms >= 0) {
		wait_ms = (int)(deadline_ms - clip_monotonic_ms());
		if (wait_ms <= 0)
			return 0;
	} else {
		wait_ms = -1;
	}
	return clip_wait_event(xc, ev_out, wait_ms);
}

static xcb_generic_event_t *poll_queued_event(void)
{
	xcb_generic_event_t *ev = NULL;

	if (WXEvqPending(xc) && WXEvqNext(xc, &ev))
		return ev;
	return xcb_poll_for_event(xc);
}

static xcb_window_t create_conversion_window(void)
{
	xcb_window_t win = xcb_generate_id(xc);
	uint32_t mask = XCB_EVENT_MASK_PROPERTY_CHANGE;

	xcb_create_window(xc, XCB_COPY_FROM_PARENT, win, root_window,
			  -1, -1, 1, 1, 0, XCB_WINDOW_CLASS_INPUT_ONLY,
			  XCB_COPY_FROM_PARENT, 0, NULL);
	xcb_change_window_attributes(xc, win, XCB_CW_EVENT_MASK, &mask);
	xcb_flush(xc);
	return win;
}

static void destroy_conversion_window(xcb_window_t win)
{
	if (!win)
		return;
	xcb_destroy_window(xc, win);
	xcb_flush(xc);
}

static int wait_selection_notify(xcb_window_t requestor, xcb_atom_t selection,
				 xcb_atom_t target, xcb_atom_t property,
				 long long deadline_ms,
				 xcb_selection_notify_event_t *out)
{
	xcb_generic_event_t *ev;
	long long effective_deadline = clip_monotonic_ms() + SELECTION_WAIT_MS;

	if (deadline_ms >= 0 && deadline_ms < effective_deadline)
		effective_deadline = deadline_ms;
	while (running) {
		if (conversion_cancelled(effective_deadline))
			return 0;
		if (!next_event_poll(effective_deadline, &ev))
			return 0;
		/* SelectionNotify always arrives via SendEvent, so the send_event
		 * bit must not be rejected here */
		if ((ev->response_type & 0x7f) == XCB_SELECTION_NOTIFY) {
			xcb_selection_notify_event_t *sn =
				(xcb_selection_notify_event_t *)ev;
			if (sn->requestor == requestor &&
			    sn->selection == selection &&
			    sn->target == target &&
			    (sn->property == property ||
			     sn->property == XCB_ATOM_NONE)) {
				*out = *sn;
				free(ev);
				return 1;
			}
		}
		dispatch_during_capture(ev, NULL);
	}
	return 0;
}

static int read_property32(xcb_window_t win, xcb_atom_t property,
			   int delete_flag, size_t max_values,
			   uint32_t **values_out, size_t *count_out,
			   xcb_atom_t *type_out, size_t *bytes_after_out)
{
	xcb_get_property_cookie_t ck, ck2;
	xcb_get_property_reply_t *rep, *rep2;
	size_t avail, to_read;
	uint32_t *copy;

	*values_out = NULL;
	*count_out = 0;
	*type_out = XCB_ATOM_NONE;
	*bytes_after_out = 0;
	ck = xcb_get_property(xc, 0, win, property,
			      XCB_GET_PROPERTY_TYPE_ANY, 0, 0);
	rep = xcb_get_property_reply(xc, ck, NULL);
	if (!rep)
		return -1;
	*type_out = rep->type;
	if (rep->type == XCB_ATOM_NONE) {
		free(rep);
		return 0;
	}
	if (rep->format != 32) {
		free(rep);
		return -1;
	}
	avail = rep->bytes_after / 4;
	free(rep);
	to_read = avail < max_values ? avail : max_values;
	if (to_read == 0) {
		*values_out = malloc(sizeof(uint32_t));
		*bytes_after_out = avail * 4;
		return *values_out ? 1 : -1;
	}
	ck2 = xcb_get_property(xc, delete_flag, win, property,
			       XCB_GET_PROPERTY_TYPE_ANY, 0, (uint32_t)to_read);
	rep2 = xcb_get_property_reply(xc, ck2, NULL);
	if (!rep2)
		return -1;
	if (rep2->type == XCB_ATOM_NONE || rep2->format != 32) {
		free(rep2);
		return -1;
	}
	*type_out = rep2->type;
	*count_out = rep2->value_len;
	*bytes_after_out = rep2->bytes_after;
	copy = malloc(rep2->value_len ? (size_t)rep2->value_len * 4 : 1);
	if (copy && rep2->value_len > 0)
		memcpy(copy, xcb_get_property_value(rep2),
		       (size_t)rep2->value_len * 4);
	free(rep2);
	if (!copy)
		return -1;
	*values_out = copy;
	return 1;
}

static int receive_property32_incr(xcb_window_t win, xcb_atom_t property,
				   size_t max_values, long long deadline_ms,
				   uint32_t **values_out, size_t *count_out)
{
	uint32_t *data, *chunk;
	size_t size = 0, clen, bafter;
	xcb_atom_t chunk_acc = XCB_ATOM_NONE, ctype;
	xcb_generic_event_t *ev;
	long long chunk_deadline, effective;
	int rr;

	*values_out = NULL;
	*count_out = 0;
	data = malloc((max_values ? max_values : 1) * sizeof(uint32_t));
	if (!data)
		return 0;
	xcb_delete_property(xc, win, property);
	xcb_flush(xc);
	chunk_deadline = clip_monotonic_ms() + INCR_WAIT_MS;
	for (;;) {
		if (conversion_cancelled(deadline_ms)) {
			free(data);
			return 0;
		}
		if (size >= max_values) {
			*values_out = data;
			*count_out = size;
			return 1;
		}
		effective = chunk_deadline;
		if (deadline_ms >= 0 && deadline_ms < effective)
			effective = deadline_ms;
		if (!next_event_poll(effective, &ev)) {
			free(data);
			return 0;
		}
		if ((ev->response_type & 0x7f) != XCB_PROPERTY_NOTIFY ||
		    (ev->response_type & 0x80) ||
		    ((xcb_property_notify_event_t *)ev)->window != win ||
		    ((xcb_property_notify_event_t *)ev)->atom != property ||
		    ((xcb_property_notify_event_t *)ev)->state !=
			XCB_PROPERTY_NEW_VALUE) {
			dispatch_during_capture(ev, NULL);
			continue;
		}
		free(ev);
		chunk = NULL;
		clen = 0;
		bafter = 0;
		ctype = XCB_ATOM_NONE;
		rr = read_property32(win, property, 1, max_values - size,
				     &chunk, &clen, &ctype, &bafter);
		if (rr == 0 && ctype == XCB_ATOM_NONE)
			continue;
		if (rr < 0) {
			free(chunk);
			free(data);
			return 0;
		}
		if (conversion_cancelled(deadline_ms)) {
			free(chunk);
			free(data);
			return 0;
		}
		if (chunk_acc == XCB_ATOM_NONE)
			chunk_acc = ctype;
		else if (ctype != chunk_acc) {
			free(chunk);
			free(data);
			return 0;
		}
		if (clen == 0) {
			free(chunk);
			*values_out = data;
			*count_out = size;
			return 1;
		}
		chunk_deadline = clip_monotonic_ms() + INCR_WAIT_MS;
		memcpy(data + size, chunk, clen * sizeof(uint32_t));
		size += clen;
		free(chunk);
	}
}

static int retrieve_property32(xcb_window_t win, xcb_atom_t property,
			       xcb_atom_t incr_atom, size_t max_values,
			       long long deadline_ms,
			       uint32_t **values_out, size_t *count_out)
{
	xcb_get_property_cookie_t ck;
	xcb_get_property_reply_t *rep;
	xcb_atom_t type;
	size_t bafter;
	int rr;

	*values_out = NULL;
	*count_out = 0;
	if (conversion_cancelled(deadline_ms))
		return 0;
	ck = xcb_get_property(xc, 0, win, property,
			      XCB_GET_PROPERTY_TYPE_ANY, 0, 0);
	rep = xcb_get_property_reply(xc, ck, NULL);
	if (!rep)
		return 0;
	if (rep->type == XCB_ATOM_NONE) {
		free(rep);
		return 0;
	}
	if (incr_atom != XCB_ATOM_NONE && rep->type == incr_atom) {
		free(rep);
		return receive_property32_incr(win, property, max_values,
					       deadline_ms, values_out,
					       count_out);
	}
	if (rep->format != 32) {
		free(rep);
		return 0;
	}
	free(rep);
	rr = read_property32(win, property, 1, max_values, values_out,
			     count_out, &type, &bafter);
	if (conversion_cancelled(deadline_ms)) {
		free(*values_out);
		*values_out = NULL;
		*count_out = 0;
		return 0;
	}
	return rr == 1;
}

static int convert_selection_u32(xcb_atom_t selection, xcb_atom_t target,
				 xcb_timestamp_t timestamp,
				 size_t max_values, long long deadline_ms,
				 uint32_t **values_out, size_t *count_out)
{
	xcb_selection_notify_event_t sev;
	xcb_window_t win;
	int ok;

	*values_out = NULL;
	*count_out = 0;
	win = create_conversion_window();
	xcb_convert_selection(xc, win, selection, target,
			      atom_wmclipd_property, timestamp);
	xcb_flush(xc);
	if (!wait_selection_notify(win, selection, target,
				   atom_wmclipd_property, deadline_ms, &sev) ||
	    sev.property == XCB_ATOM_NONE) {
		destroy_conversion_window(win);
		return 0;
	}
	ok = retrieve_property32(win, atom_wmclipd_property, atom_incr,
				 max_values, deadline_ms,
				 values_out, count_out);
	destroy_conversion_window(win);
	return ok;
}

static int acquire_server_timestamp(long long deadline_ms,
				    xcb_timestamp_t *ts_out)
{
	xcb_generic_event_t *ev;
	xcb_property_notify_event_t *pn;
	long long effective = clip_monotonic_ms() + SELECTION_WAIT_MS;

	*ts_out = 0;
	if (deadline_ms >= 0 && deadline_ms < effective)
		effective = deadline_ms;
	xcb_delete_property(xc, owner_window, atom_wmclipd_timestamp);
	xcb_change_property(xc, XCB_PROP_MODE_APPEND, owner_window,
			    atom_wmclipd_timestamp, XCB_ATOM_STRING, 8, 0,
			    NULL);
	xcb_flush(xc);
	while (running) {
		if (conversion_cancelled(effective))
			return 0;
		if (!next_event_poll(effective, &ev))
			return 0;
		if ((ev->response_type & 0x7f) == XCB_PROPERTY_NOTIFY &&
		    !(ev->response_type & 0x80)) {
			pn = (xcb_property_notify_event_t *)ev;
			if (pn->window == owner_window &&
			    pn->atom == atom_wmclipd_timestamp &&
			    pn->state == XCB_PROPERTY_NEW_VALUE) {
				*ts_out = pn->time;
				free(ev);
				return 1;
			}
		}
		dispatch_during_capture(ev, NULL);
	}
	return 0;
}

static int drain_queued_events_bounded(long long deadline_ms)
{
	xcb_generic_event_t *ev;
	long long start = clip_monotonic_ms();
	int count = 0;

	for (;;) {
		ev = poll_queued_event();
		if (!ev)
			return 1;
		count++;
		if (count > 8192 || clip_monotonic_ms() - start > 1000 ||
		    conversion_cancelled(deadline_ms)) {
			free(ev);
			return 0;
		}
		dispatch_during_capture(ev, NULL);
	}
}

static int query_targets_deadline(xcb_atom_t selection,
				  xcb_timestamp_t timestamp,
				  long long deadline_ms,
				  xcb_atom_t **targets_out,
				  size_t *count_out)
{
	uint32_t *values = NULL;
	size_t count = 0, i;
	xcb_atom_t *copy;

	*targets_out = NULL;
	*count_out = 0;
	if (!convert_selection_u32(selection, atom_targets, timestamp,
				  TARGETS_READ_MAX_ITEMS, deadline_ms,
				  &values, &count) ||
	    count == 0) {
		free(values);
		return 0;
	}
	copy = wmalloc(sizeof(xcb_atom_t) * count);
	for (i = 0; i < count; i++)
		copy[i] = (xcb_atom_t)values[i];
	free(values);
	*targets_out = copy;
	*count_out = count;
	return 1;
}


static int target_in_list(const xcb_atom_t *targets, size_t count,
			  xcb_atom_t atom)
{
	size_t i;

	for (i = 0; i < count; i++) {
		if (targets[i] == atom)
			return 1;
	}
	return 0;
}

static xcb_atom_t choose_preferred_target(const xcb_atom_t *targets,
					   size_t count)
{
	xcb_atom_t prefs[6];
	size_t i;

	prefs[0] = atom_png;
	prefs[1] = atom_jpeg;
	prefs[2] = atom_utf8;
	prefs[3] = XCB_ATOM_STRING;
	prefs[4] = atom_text;
	prefs[5] = atom_compound_text;

	for (i = 0; i < sizeof(prefs) / sizeof(prefs[0]); i++) {
		if (target_in_list(targets, count, prefs[i]))
			return prefs[i];
	}
	return XCB_ATOM_NONE;
}

static int request_selection_data(xcb_atom_t selection, xcb_atom_t target,
				  xcb_timestamp_t timestamp,
				  long long deadline_ms, size_t max_bytes,
				  xcb_atom_t *type_out,
				  unsigned char **data_out, size_t *len_out)
{
	xcb_selection_notify_event_t sev;
	xcb_window_t win;
	unsigned char *data;
	xcb_atom_t type;
	size_t len;
	int ok = 0;

	*data_out = NULL;
	*len_out = 0;
	*type_out = XCB_ATOM_NONE;
	win = create_conversion_window();
	xcb_convert_selection(xc, win, selection, target,
			      atom_wmclipd_property, timestamp);
	xcb_flush(xc);

	if (wait_selection_notify(win, selection, target,
				  atom_wmclipd_property, deadline_ms, &sev) &&
	    sev.property != XCB_ATOM_NONE) {
		data = clip_retrieve_property_deadline(xc, win,
						       atom_wmclipd_property,
						       atom_incr, max_bytes,
						       INCR_WAIT_MS,
						       dispatch_during_capture,
						       NULL, deadline_ms,
						       save_abort_fn,
						       &type, &len);
		if (data && selection_type_matches_target(target, type)) {
			*type_out = type == XCB_ATOM_NONE ? target : type;
			*data_out = data;
			*len_out = len;
			ok = 1;
		} else {
			free(data);
		}
	}
	destroy_conversion_window(win);
	return ok;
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

static int same_x_client(xcb_window_t a, xcb_window_t b)
{
	uint32_t mask;

	if (a == b)
		return 1;
	mask = xcb_get_setup(xc)->resource_id_mask;
	return ((uint32_t)a & ~mask) == ((uint32_t)b & ~mask);
}

static int claim_selection(xcb_atom_t selection, ClipBuffer *buf,
			   xcb_timestamp_t timestamp)
{
	xcb_set_selection_owner(xc, owner_window, selection, timestamp);
	xcb_flush(xc);

	if (selection_owner(selection) != owner_window) {
		buf->owns = 0;
		debug_log("failed to own %s", debug_selection_name(selection));
		return 0;
	}

	buf->owns = 1;
	debug_log("owning %s", debug_selection_name(selection));
	return 1;
}

enum {
	PUBLISHED_CLIPBOARD = 1,
	PUBLISHED_PRIMARY = 2,
	PUBLISHED_BOTH = PUBLISHED_CLIPBOARD | PUBLISHED_PRIMARY
};

static int publish_to_both_selections(ClipBuffer *staged_clipboard,
				      int (*claim)(xcb_atom_t, ClipBuffer *, xcb_timestamp_t))
{
	ClipBuffer staged_primary = { 0 };
	int published = 0;

	staged_primary.kind = staged_clipboard->kind;
	staged_primary.type = staged_clipboard->type;
	staged_primary.size = staged_clipboard->size;
	staged_primary.data = wmalloc(staged_primary.size + 1);
	memcpy(staged_primary.data, staged_clipboard->data, staged_primary.size);
	staged_primary.data[staged_primary.size] = '\0';
	if (staged_clipboard->path)
		staged_primary.path = wstrdup(staged_clipboard->path);
	if (staged_clipboard->uri)
		staged_primary.uri = wstrdup(staged_clipboard->uri);

	if (claim(atom_clipboard, staged_clipboard, XCB_CURRENT_TIME)) {
		clear_buffer(&clipboard_buffer);
		clipboard_buffer = *staged_clipboard;
		*staged_clipboard = (ClipBuffer){ 0 };
		published |= PUBLISHED_CLIPBOARD;
	} else {
		clear_buffer(staged_clipboard);
	}
	if (claim(atom_primary, &staged_primary, XCB_CURRENT_TIME)) {
		clear_buffer(&primary_buffer);
		primary_buffer = staged_primary;
		primary_pending_deadline = 0;
		published |= PUBLISHED_PRIMARY;
	} else {
		clear_buffer(&staged_primary);
	}
	return published;
}

static int publish_base64_entry_with_claim(const ClipHistoryEntry *entry,
					  int (*claim)(xcb_atom_t, ClipBuffer *, xcb_timestamp_t))
{
	ClipBuffer staged = { 0 };
	size_t size;
	int published;

	staged.data = (unsigned char *)entry_base64_uri(entry, &size);
	if (!staged.data)
		return 0;
	staged.kind = CONTENT_CAPTURED;
	staged.type = atom_utf8;
	staged.size = size;
	published = publish_to_both_selections(&staged, claim);
	if (published != PUBLISHED_BOTH) {
		fprintf(stderr, "%s: Base64 publication: CLIPBOARD %s, PRIMARY %s\n",
			prog, published & PUBLISHED_CLIPBOARD ? "published" : "not published",
			published & PUBLISHED_PRIMARY ? "published" : "not published");
		return 0;
	}
	debug_log("published Base64 text to CLIPBOARD and PRIMARY");
	return 1;
}

static int publish_base64_entry(const ClipHistoryEntry *entry)
{
	return publish_base64_entry_with_claim(entry, claim_selection);
}

static int capture_selection_inner(xcb_atom_t selection, ClipBuffer *buf,
			     xcb_timestamp_t timestamp, int claim_after_capture)
{
	xcb_atom_t *targets = NULL;
	size_t target_count = 0;
	xcb_atom_t target, type;
	unsigned char *data = NULL;
	size_t size = 0;
	xcb_atom_t fallbacks[6];
	size_t i;
	int ok = 0;
	int cooperative = 0;
	long long deadline_ms;

	debug_log("capturing %s", debug_selection_name(selection));

	if (selection_owner(selection) == owner_window)
		return 1;

	deadline_ms = clip_monotonic_ms() + CAPTURE_DEADLINE_MS;
	target = XCB_ATOM_NONE;
	if (query_targets_deadline(selection, timestamp, deadline_ms,
				   &targets, &target_count)) {
		target = choose_preferred_target(targets, target_count);
		if (selection == atom_clipboard &&
		    target_in_list(targets, target_count, atom_save_targets))
			cooperative = 1;
	}
	wfree(targets);

	if (target != XCB_ATOM_NONE)
		ok = request_selection_data(selection, target, timestamp,
					    deadline_ms, CLIP_DEFAULT_MAX_BYTES,
					    &type, &data, &size);

	if (!ok) {
		fallbacks[0] = atom_png;
		fallbacks[1] = atom_jpeg;
		fallbacks[2] = atom_utf8;
		fallbacks[3] = XCB_ATOM_STRING;
		fallbacks[4] = atom_text;
		fallbacks[5] = atom_compound_text;

		for (i = 0; i < sizeof(fallbacks) / sizeof(fallbacks[0]); i++) {
			if (fallbacks[i] == target)
				continue;
			if (clip_monotonic_ms() >= deadline_ms)
				break;
			if (request_selection_data(selection, fallbacks[i],
						   timestamp, deadline_ms,
						   CLIP_DEFAULT_MAX_BYTES,
						   &type, &data, &size)) {
				ok = 1;
				break;
			}
		}
	}

	if (!ok || size == 0) {
		free(data);
		debug_log("capture failed for %s",
			  debug_selection_name(selection));
		if (!cooperative && buffer_has_payload(buf))
			claim_selection(selection, buf, timestamp);
		return 0;
	}

	clear_buffer(buf);
	buf->kind = CONTENT_CAPTURED;
	buf->data = data;
	buf->size = size;
	buf->cooperative = cooperative;
	buf->type = type == XCB_ATOM_NONE ? target : type;
	if (verbose) {
		char *type_name = debug_atom_name(buf->type);
		debug_log("captured %s: %zu bytes as %s",
			  debug_selection_name(selection), buf->size, type_name);
		wfree(type_name);
	}
	if (claim_after_capture && !cooperative) {
		claim_selection(selection, buf, timestamp);
	} else {
		buf->owns = 0;
		debug_log("cached %s without owning it",
			  debug_selection_name(selection));
	}
	history_add_from_buffer(buf);
	return 1;
}

static int capture_selection(xcb_atom_t selection, ClipBuffer *buf,
			     xcb_timestamp_t timestamp, int claim_after_capture)
{
	int rc;

	capture_in_progress++;
	rc = capture_selection_inner(selection, buf, timestamp,
				     claim_after_capture);
	capture_in_progress--;
	if (capture_in_progress == 0)
		drain_pending_work();
	return rc;
}

static int copy_captured_payload(ClipBuffer *dst, const ClipBuffer *src)
{
	if (src->kind != CONTENT_CAPTURED || !src->data)
		return 0;

	clear_buffer(dst);
	dst->kind = CONTENT_CAPTURED;
	dst->data = wmalloc(src->size ? src->size : 1);
	if (src->size > 0)
		memcpy(dst->data, src->data, src->size);
	dst->size = src->size;
	dst->type = src->type;
	if (src->path)
		dst->path = wstrdup(src->path);
	if (src->uri)
		dst->uri = wstrdup(src->uri);
	return 1;
}

/* --- History ring ----------------------------------------------------- */

static void history_free_entry(ClipHistoryEntry *e)
{
	WMPixmap *thumb;
	WMListItem *item;
	int i;

	if (!e)
		return;
	if (popup_active && popup_list) {
		for (i = 0; i < WMGetListNumberOfRows(popup_list); i++) {
			item = WMGetListItem(popup_list, i);
			if (item && item->clientData == e)
				item->clientData = NULL;
		}
	}
	if (popup_thumbs) {
		thumb = WMHashGet(popup_thumbs, (void *)(intptr_t)e);
		if (thumb) {
			WMReleasePixmap(thumb);
			WMHashRemove(popup_thumbs, (void *)(intptr_t)e);
		}
	}
	wfree(e->data);
	wfree(e->text_preview);
	wfree(e->image_path);
	wfree(e->uri);
	wfree(e);
}

/* true if utf8 starts with a combining mark (Mn/Mc/Me). Only the
 * dedicated combining blocks are checked. */
static int first_cp_is_combining(const char *utf8)
{
	unsigned char c = (unsigned char)utf8[0];
	uint32_t cp;

	if (c < 0x80)
		return 0;
	if ((c & 0xE0) == 0xC0)
		cp = ((uint32_t)(c & 0x1F) << 6) | (uint32_t)(utf8[1] & 0x3F);
	else if ((c & 0xF0) == 0xE0)
		cp = ((uint32_t)(c & 0x0F) << 12) |
		     ((uint32_t)(utf8[1] & 0x3F) << 6) |
		     (uint32_t)(utf8[2] & 0x3F);
	else if ((c & 0xF8) == 0xF0)
		cp = ((uint32_t)(c & 0x07) << 18) |
		     ((uint32_t)(utf8[1] & 0x3F) << 12) |
		     ((uint32_t)(utf8[2] & 0x3F) << 6) |
		     (uint32_t)(utf8[3] & 0x3F);
	else
		return 0;

	return (cp >= 0x0300 && cp <= 0x036F) ||  /* Combining Diacritical Marks */
	       (cp >= 0x1AB0 && cp <= 0x1AFF) ||  /* Comb. Diacritical Marks Extended */
	       (cp >= 0x1DC0 && cp <= 0x1DFF) ||  /* Comb. Diacritical Marks Supp. */
	       (cp >= 0x20D0 && cp <= 0x20FF) ||  /* Comb. Diacritical Marks for Symbols */
	       (cp >= 0xFE20 && cp <= 0xFE2F);    /* Combining Half Marks */
}

static char *make_text_preview(const unsigned char *data, size_t size)
{
	size_t i, len, out;
	char *preview;
	unsigned char c;

	if (!data || size == 0)
		return wstrdup("");

	len = size < CLIP_POPUP_PREVIEW_LEN ? size : CLIP_POPUP_PREVIEW_LEN;
	/* Truncate at a UTF-8 boundary: if the last bytes are a partial
	 * multi-byte sequence, drop it so pango_layout_set_text() does not
	 * receive invalid UTF-8. Walk backward skipping continuation
	 * bytes until a lead byte is found; if that lead byte needs more
	 * bytes than remain, drop it too. */
	if (len > 0 && (data[len - 1] & 0xC0) == 0x80) {
		size_t back = len;
		while (back > 0 && (data[back - 1] & 0xC0) == 0x80)
			back--;
		if (back > 0) {
			unsigned char lead = data[back - 1];
			size_t need;
			if (lead < 0x80)       need = 1;
			else if ((lead & 0xE0) == 0xC0) need = 2;
			else if ((lead & 0xF0) == 0xE0) need = 3;
			else if ((lead & 0xF8) == 0xF0) need = 4;
			else need = 1; /* invalid lead */
			if (len - (back - 1) < need)
				len = back - 1; /* sequence is incomplete */
		}
	}
	if (len == 0)
		len = size < CLIP_POPUP_PREVIEW_LEN ? size : CLIP_POPUP_PREVIEW_LEN;

	/* Validate the UTF-8 and replace any invalid byte with U+FFFD
	 * (REPLACEMENT CHARACTER) so pango never receives bad sequences. */
	preview = wmalloc(len * 3 + 7);	/* room for U+25CC, "...", NUL */
	out = 0;
	i = 0;
	while (i < len) {
		c = data[i];
		if (c < 0x80) {
			if (c == '\n' || c == '\r' || c == '\t' || c == '\0' ||
			    (c < 0x20 && c != 0))
				c = ' ';
			preview[out++] = (char)c;
			i++;
		} else if ((c & 0xE0) == 0xC0 && i + 1 < len &&
			   (data[i + 1] & 0xC0) == 0x80) {
			preview[out++] = (char)c;
			preview[out++] = (char)data[i + 1];
			i += 2;
		} else if ((c & 0xF0) == 0xE0 && i + 2 < len &&
			   (data[i + 1] & 0xC0) == 0x80 &&
			   (data[i + 2] & 0xC0) == 0x80) {
			preview[out++] = (char)c;
			preview[out++] = (char)data[i + 1];
			preview[out++] = (char)data[i + 2];
			i += 3;
		} else if ((c & 0xF8) == 0xF0 && i + 3 < len &&
			   (data[i + 1] & 0xC0) == 0x80 &&
			   (data[i + 2] & 0xC0) == 0x80 &&
			   (data[i + 3] & 0xC0) == 0x80) {
			preview[out++] = (char)c;
			preview[out++] = (char)data[i + 1];
			preview[out++] = (char)data[i + 2];
			preview[out++] = (char)data[i + 3];
			i += 4;
		} else {
			/* invalid lead or truncated sequence: U+FFFD */
			preview[out++] = (char)0xEF;
			preview[out++] = (char)0xBF;
			preview[out++] = (char)0xBD;
			i++;
		}
	}
	if (size > len)
		memcpy(preview + out, "...", 3), out += 3;
	preview[out] = '\0';

	/* Prepend U+25CC DOTTED CIRCLE if the preview starts with a
	 * combining mark, so Pango has a base to attach it to. */
	if (out > 0 && first_cp_is_combining(preview)) {
		memmove(preview + 3, preview, out + 1);
		memcpy(preview, "\xE2\x97\x8C", 3);	/* U+25CC */
	}

	return preview;
}

static int history_entry_matches(const ClipHistoryEntry *e, const ClipBuffer *buf)
{
	if (e->kind != buf->kind)
		return 0;
	if (e->type != buf->type)
		return 0;
	if (e->size != buf->size)
		return 0;
	if (e->size > 0 && memcmp(e->data, buf->data, e->size) != 0)
		return 0;
	if (!!e->image_path != !!buf->path ||
	    (e->image_path && strcmp(e->image_path, buf->path) != 0))
		return 0;
	if (!!e->uri != !!buf->uri ||
	    (e->uri && strcmp(e->uri, buf->uri) != 0))
		return 0;
	return 1;
}

static void history_add_from_buffer(const ClipBuffer *buf)
{
	ClipHistoryEntry *e;
	ClipHistoryEntry **new_entries;
	int i;

	if (!history_enabled || buf->kind == CONTENT_EMPTY)
		return;
	if (buf->size == 0 || buf->size > CLIP_HISTORY_MAX_BYTES)
		return;

	for (i = 0; i < history.count; i++) {
		if (!history_entry_matches(history.entries[i], buf))
			continue;
		e = history.entries[i];
		e->wall_time = time(NULL);
		e->mono_ms = clip_monotonic_ms();
		if (i > 0) {
			memmove(history.entries + 1, history.entries,
				sizeof(*history.entries) * (size_t)i);
			history.entries[0] = e;
			popup_history_dirty = 1;
		}
		return;
	}

	e = wmalloc(sizeof(*e));
	e->kind = buf->kind;
	e->size = buf->size;
	e->type = buf->type;
	e->wall_time = time(NULL);
	e->mono_ms = clip_monotonic_ms();
	e->pinned = 0;

	if (buf->data && buf->size > 0) {
		e->data = wmalloc(buf->size);
		memcpy(e->data, buf->data, buf->size);
	} else {
		e->data = NULL;
	}

	if (buf->kind == CONTENT_CAPTURED && is_text_atom(buf->type))
		e->text_preview = make_text_preview(buf->data, buf->size);
	else
		e->text_preview = NULL;

	if (buf->path)
		e->image_path = wstrdup(buf->path);
	else
		e->image_path = NULL;

	if (buf->uri)
		e->uri = wstrdup(buf->uri);
	else
		e->uri = NULL;

	/* prepend */
	new_entries = wmalloc(sizeof(ClipHistoryEntry *) * (size_t)(history.count + 1));
	new_entries[0] = e;
	if (history.count > 0)
		memcpy(new_entries + 1, history.entries,
		       sizeof(ClipHistoryEntry *) * (size_t)history.count);
	wfree(history.entries);
	history.entries = new_entries;
	history.count++;

	history_evict_over_capacity();
	popup_history_dirty = 1;

	debug_log("history: added entry (%d total)", history.count);
}

/* Evict oldest non-pinned entries while over capacity. */
static void history_evict_over_capacity(void)
{
	while (history.count > history.capacity) {
		int i, found = -1;
		for (i = history.count - 1; i >= 0; i--) {
			if (!history.entries[i]->pinned) {
				found = i;
				break;
			}
		}
		if (found < 0)
			break;
		history_free_entry(history.entries[found]);
		memmove(history.entries + found, history.entries + found + 1,
			sizeof(ClipHistoryEntry *) * (size_t)(history.count - found - 1));
		history.count--;
	}
}

static void history_clear_non_pinned(void)
{
	int i, j;

	j = 0;
	for (i = 0; i < history.count; i++) {
		if (history.entries[i]->pinned) {
			history.entries[j++] = history.entries[i];
		} else {
			history_free_entry(history.entries[i]);
		}
	}
	history.count = j;
}

static void history_remove_entry(int row)
{
	ClipHistoryEntry *e;
	int i;

	if (row < 0 || row >= history.count)
		return;
	e = history.entries[row];
	if (e->pinned)
		history.pinned_count--;
	history_free_entry(e);
	for (i = row; i < history.count - 1; i++)
		history.entries[i] = history.entries[i + 1];
	history.count--;
}

static void history_clear_all(void)
{
	int i;

	for (i = 0; i < history.count; i++)
		history_free_entry(history.entries[i]);
	wfree(history.entries);
	memset(&history, 0, sizeof(history));
	if (popup_thumbs) {
		WMFreeHashTable(popup_thumbs);
		popup_thumbs = NULL;
	}
}

static long long entry_expiry_ms(const ClipHistoryEntry *e)
{
	return e->mono_ms + ttl_seconds * 1000;
}

/* Free non-pinned entries whose TTL has passed. */
static void history_expire_entries(void)
{
	int i, j, expired = 0;

	if (ttl_seconds <= 0)
		return;

	j = 0;
	for (i = 0; i < history.count; i++) {
		ClipHistoryEntry *e = history.entries[i];

		if (!e->pinned && clip_monotonic_ms() >= entry_expiry_ms(e)) {
			history_free_entry(e);
			expired++;
			continue;
		}
		history.entries[j++] = e;
	}
	if (expired > 0) {
		history.count = j;
		popup_history_dirty = 1;
		debug_log("history: expired %d entr%s (ttl %llds)",
			  expired, expired == 1 ? "y" : "ies", ttl_seconds);
	}
}

/* Soonest expiry deadline among non-pinned entries, in monotonic ms.
 * Returns 0 when nothing is tracked and `now` when already due. */
static long long history_next_expiry(long long now)
{
	long long next = 0;
	int i;

	if (ttl_seconds <= 0)
		return 0;

	for (i = 0; i < history.count; i++) {
		ClipHistoryEntry *e = history.entries[i];
		long long dl;

		if (e->pinned)
			continue;
		dl = entry_expiry_ms(e);
		if (dl <= now)
			return now;
		if (next == 0 || dl < next)
			next = dl;
	}
	return next;
}

static int history_pinned_cap(void)
{
	return history.capacity;
}

static void history_toggle_pin(int row)
{
	ClipHistoryEntry *e;
	int i, oldest_pinned = -1;

	if (row < 0 || row >= history.count)
		return;
	e = history.entries[row];

	if (!e->pinned) {
		if (history.pinned_count >= history_pinned_cap()) {
			/* unpin the oldest pinned entry (FIFO) first */
			for (i = history.count - 1; i >= 0; i--) {
				if (history.entries[i]->pinned) {
					oldest_pinned = i;
					break;
				}
			}
			if (oldest_pinned >= 0) {
				history.entries[oldest_pinned]->pinned = 0;
				history.pinned_count--;
			}
		}
		e->pinned = 1;
		history.pinned_count++;
	} else {
		e->pinned = 0;
		history.pinned_count--;
	}
}

/* --- History persistence ---------------------------------------------- */

#define CLIP_HISTORY_MAGIC       "WMCLPHST"
#define CLIP_HISTORY_VERSION     2u
#define CLIP_HISTORY_MAX_ENTRIES 1000
#define CLIP_HISTORY_NAME_MAX    256

static void put_u16(unsigned char *p, uint16_t v)
{
	p[0] = (unsigned char)(v & 0xff);
	p[1] = (unsigned char)((v >> 8) & 0xff);
}

static void put_u32(unsigned char *p, uint32_t v)
{
	p[0] = (unsigned char)(v & 0xff);
	p[1] = (unsigned char)((v >> 8) & 0xff);
	p[2] = (unsigned char)((v >> 16) & 0xff);
	p[3] = (unsigned char)((v >> 24) & 0xff);
}

static void put_u64(unsigned char *p, uint64_t v)
{
	int i;

	for (i = 0; i < 8; i++)
		p[i] = (unsigned char)((v >> (8 * i)) & 0xff);
}

static uint16_t get_u16(const unsigned char *p)
{
	return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t get_u32(const unsigned char *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t get_u64(const unsigned char *p)
{
	uint64_t v = 0;
	int i;

	for (i = 7; i >= 0; i--)
		v = (v << 8) | p[i];
	return v;
}

static const struct {
	xcb_atom_t *atom;
	const char *name;
} history_atom_names[] = {
	{ &atom_utf8,            "UTF8_STRING" },
	{ &atom_png,             "image/png" },
	{ &atom_jpeg,            "image/jpeg" },
	{ &atom_uri_list,        "text/uri-list" },
	{ &atom_text_plain,      "text/plain" },
	{ &atom_text_plain_utf8, "text/plain;charset=utf-8" },
	{ &atom_text,            "TEXT" },
	{ &atom_compound_text,   "COMPOUND_TEXT" },
};

#define HISTORY_N_ATOM_NAMES \
	((int)(sizeof(history_atom_names) / sizeof(history_atom_names[0])))

static struct {
	xcb_atom_t atom;
	char *name;
} history_name_cache[8];
static int history_name_cache_count;

/* Fallback for atoms outside the interned pool, queried once per atom
 * while the X connection is alive (at save time it may already be gone). */
static const char *history_cached_name(xcb_atom_t atom)
{
	xcb_get_atom_name_cookie_t ck;
	xcb_get_atom_name_reply_t *rep;
	int i, len, cache_max;

	cache_max = (int)(sizeof(history_name_cache) / sizeof(history_name_cache[0]));
	for (i = 0; i < cache_max; i++) {
		if (history_name_cache[i].name && history_name_cache[i].atom == atom)
			return history_name_cache[i].name;
	}

	if (!xc || xcb_connection_has_error(xc))
		return NULL;
	if (history_name_cache_count >= cache_max)
		return NULL;

	ck = xcb_get_atom_name(xc, atom);
	rep = xcb_get_atom_name_reply(xc, ck, NULL);
	if (!rep)
		return NULL;
	len = xcb_get_atom_name_name_length(rep);
	if (len < 0 || len >= CLIP_HISTORY_NAME_MAX) {
		free(rep);
		return NULL;
	}
	i = history_name_cache_count++;
	history_name_cache[i].atom = atom;
	history_name_cache[i].name = wmalloc((size_t)len + 1);
	memcpy(history_name_cache[i].name, xcb_get_atom_name_name(rep), (size_t)len);
	history_name_cache[i].name[len] = '\0';
	free(rep);
	return history_name_cache[i].name;
}

static int history_type_to_name(xcb_atom_t atom, char *out, size_t outsz)
{
	const char *name = NULL;
	size_t len;
	int i;

	if (atom == XCB_ATOM_STRING)
		name = "STRING";
	for (i = 0; !name && i < HISTORY_N_ATOM_NAMES; i++) {
		if (*history_atom_names[i].atom == atom)
			name = history_atom_names[i].name;
	}
	if (!name)
		name = history_cached_name(atom);
	if (!name)
		return -1;
	len = strlen(name);
	if (len + 1 > outsz)
		return -1;
	memcpy(out, name, len + 1);
	return (int)len;
}

static xcb_atom_t history_name_to_type(const char *name)
{
	int i;

	if (strcmp(name, "STRING") == 0)
		return XCB_ATOM_STRING;
	for (i = 0; i < HISTORY_N_ATOM_NAMES; i++) {
		if (strcmp(name, history_atom_names[i].name) == 0)
			return *history_atom_names[i].atom;
	}
	for (i = 0; i < history_name_cache_count; i++) {
		if (history_name_cache[i].name &&
		    strcmp(name, history_name_cache[i].name) == 0)
			return history_name_cache[i].atom;
	}
	return XCB_ATOM_NONE;
}

static char *history_state_path(void)
{
	const char *state, *home;
	char *dir, *path;

	if (history_file_override)
		return wstrdup(history_file_override);
	state = getenv("XDG_STATE_HOME");
	if (state && state[0] == '/') {
		dir = wstrconcat(state, "/" PACKAGE_TARNAME);
	} else {
		home = getenv("HOME");
		dir = wstrconcat(home ? home : "", "/.local/state/" PACKAGE_TARNAME);
	}
	path = wstrappend(dir, "/wmclipd-history");
	return path;
}

/* Create each missing component of the parent directory of `path`,
 * mode 0700. */
static int history_mkdir_parents(const char *path)
{
	const char *slash;
	char *dir, *p;
	size_t len;
	int rc;

	slash = strrchr(path, '/');
	if (!slash || slash == path)
		return 0;
	len = (size_t)(slash - path);
	dir = wmalloc(len + 1);
	memcpy(dir, path, len);
	dir[len] = '\0';

	rc = 0;
	for (p = dir + 1; ; p++) {
		if (*p == '/' || *p == '\0') {
			char saved = *p;
			*p = '\0';
			if (mkdir(dir, 0700) < 0 && errno != EEXIST) {
				debug_log("history: cannot create %s: %s",
					  dir, strerror(errno));
				rc = -1;
			}
			*p = saved;
			if (rc < 0 || saved == '\0')
				break;
		}
	}
	wfree(dir);
	return rc;
}

/* Write via a same-directory temp file so a partial save can never
 * replace a good file. */
static int history_write_file(const char *path, const unsigned char *data,
			      size_t len)
{
	char *tmp;
	const unsigned char *p;
	size_t remaining;
	ssize_t w;
	struct stat st;
	int fd, ok, closed, saved_errno;

	tmp = wmalloc(strlen(path) + 5);
	sprintf(tmp, "%s.tmp", path);

	if (history_mkdir_parents(path) < 0) {
		wfree(tmp);
		return -1;
	}

	fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0600);
	if (fd < 0) {
		debug_log("history: cannot create %s: %s", tmp, strerror(errno));
		wfree(tmp);
		return -1;
	}

	ok = 1;
	if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode) || fchmod(fd, 0600) < 0) {
		debug_log("history: cannot secure %s: %s", tmp, strerror(errno));
		close(fd);
		unlink(tmp);
		wfree(tmp);
		return -1;
	}

	p = data;
	remaining = len;
	while (remaining > 0) {
		w = write(fd, p, remaining);
		if (w < 0) {
			if (errno == EINTR)
				continue;
			ok = 0;
			break;
		}
		if (w == 0) {
			errno = EIO;
			ok = 0;
			break;
		}
		p += w;
		remaining -= w;
	}
	if (ok && fsync(fd) < 0)
		ok = 0;
	saved_errno = errno;
	closed = close(fd) == 0;
	if (ok && !closed) {
		saved_errno = errno;
		ok = 0;
	}

	if (ok && rename(tmp, path) < 0) {
		debug_log("history: cannot rename %s: %s", tmp, strerror(errno));
		saved_errno = errno;
		ok = 0;
	}
	if (!ok) {
		unlink(tmp);
		wfree(tmp);
		errno = saved_errno;
		return -1;
	}
	wfree(tmp);
	return 0;
}

static int history_buf_reserve(unsigned char **pbuf, size_t *pcap, size_t need)
{
	unsigned char *nb;
	size_t ncap;

	if (need <= *pcap)
		return 0;
	ncap = *pcap > 0 ? *pcap : 512;
	while (ncap < need) {
		if (ncap > SIZE_MAX / 2) {
			ncap = need;
			break;
		}
		ncap *= 2;
	}
	nb = wrealloc(*pbuf, ncap);
	if (!nb)
		return -1;
	*pbuf = nb;
	*pcap = ncap;
	return 0;
}

static void history_save(void)
{
	unsigned char *buf, *p;
	size_t cap, len, namelen, pathlen, urilen, record_len;
	char *path, name[CLIP_HISTORY_NAME_MAX];
	ClipHistoryEntry *e;
	int i, nsaved, nlen, failed;

	if (!persist_enabled || !history_enabled || history_writes_suppressed)
		return;

	path = history_state_path();
	buf = NULL;
	cap = 0;
	len = 0;
	nsaved = 0;
	failed = 0;

	if (history_buf_reserve(&buf, &cap, 16) == 0) {
		memcpy(buf, CLIP_HISTORY_MAGIC, 8);
		put_u32(buf + 8, CLIP_HISTORY_VERSION);
		put_u32(buf + 12, 0);
		len = 16;

		/* entries are stored newest first, same order as memory */
		for (i = 0; i < history.count; i++) {
			e = history.entries[i];
			if (!e->data || e->size == 0 || e->size > CLIP_HISTORY_MAX_BYTES)
				continue;
			nlen = history_type_to_name(e->type, name, sizeof(name));
			if (nlen < 0) {
				debug_log("history: cannot resolve type atom %u, entry skipped",
					  (unsigned int)e->type);
				continue;
			}
			namelen = (size_t)nlen;
			pathlen = e->image_path ? strlen(e->image_path) : 0;
			urilen = e->uri ? strlen(e->uri) : 0;
			if (pathlen > UINT32_MAX || urilen > UINT32_MAX ||
			    pathlen > SIZE_MAX - urilen ||
			    pathlen + urilen > SIZE_MAX - (28 + namelen + e->size) ||
			    len > SIZE_MAX - (28 + namelen + e->size + pathlen + urilen)) {
				failed = 1;
				break;
			}
			record_len = 28 + namelen + e->size + pathlen + urilen;
			if (history_buf_reserve(&buf, &cap, len + record_len) < 0) {
				failed = 1;
				break;
			}
			p = buf + len;
			p[0] = (unsigned char)e->kind;
			p[1] = e->pinned ? 1 : 0;
			put_u16(p + 2, (uint16_t)namelen);
			memcpy(p + 4, name, namelen);
			p += 4 + namelen;
			put_u64(p, (uint64_t)e->wall_time);
			put_u64(p + 8, (uint64_t)e->size);
			p += 16;
			memcpy(p, e->data, e->size);
			p += e->size;
			put_u32(p, (uint32_t)pathlen);
			p += 4;
			if (pathlen > 0) {
				memcpy(p, e->image_path, pathlen);
				p += pathlen;
			}
			put_u32(p, (uint32_t)urilen);
			p += 4;
			if (urilen > 0) {
				memcpy(p, e->uri, urilen);
				p += urilen;
			}
			len = (size_t)(p - buf);
			nsaved++;
		}
		put_u32(buf + 12, (uint32_t)nsaved);
	}

	if (len == 0 || failed) {
		fprintf(stderr, "%s: history: cannot build the state buffer\n", prog);
		wfree(buf);
		wfree(path);
		return;
	}

	if (history_write_file(path, buf, len) == 0) {
		debug_log("history: saved %d entr%s to %s", nsaved,
			  nsaved == 1 ? "y" : "ies", path);
	} else {
		fprintf(stderr, "%s: history: cannot save %s: %s\n",
			prog, path, strerror(errno));
	}

	wfree(buf);
	wfree(path);
}

static void history_reject(const char *path)
{
	fprintf(stderr, "%s: history: rejected %s, persistence disabled for this session\n",
		prog, path);
	history_writes_suppressed = 1;
}

static void history_load(void)
{
	ClipHistoryEntry **loaded, *e;
	unsigned char hdr[16], extra, *buf;
	const unsigned char *payload;
	char *path, *imgpath, *uri, tname[CLIP_HISTORY_NAME_MAX];
	struct stat st, pst;
	uint64_t limit, raw_size, raw_wall;
	uint32_t version, count;
	ssize_t got;
	size_t dlen, off, pos, namelen, pathlen, urilen, size;
	long long age, mono_now;
	time_t now, wall;
	int fd, n, i, kind, pinned, loaded_count, broken;
	xcb_atom_t type;

	if (!persist_enabled || !history_enabled)
		return;

	path = history_state_path();
	fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
	if (fd < 0) {
		if (errno != ENOENT) {
			debug_log("history: cannot open %s: %s", path, strerror(errno));
			history_reject(path);
		}
		wfree(path);
		return;
	}
	if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode)) {
		debug_log("history: %s is not a regular file", path);
		close(fd);
		history_reject(path);
		wfree(path);
		return;
	}
	limit = (uint64_t)history.capacity *
		((uint64_t)CLIP_HISTORY_MAX_BYTES + 4096) + 65536;
	if (st.st_size < 0 || (uint64_t)st.st_size > limit ||
	    (uint64_t)st.st_size > SIZE_MAX) {
		debug_log("history: %s is too large, ignoring", path);
		close(fd);
		history_reject(path);
		wfree(path);
		return;
	}

	dlen = (size_t)st.st_size;
	if (dlen < sizeof(hdr)) {
		debug_log("history: %s has no valid header", path);
		close(fd);
		history_reject(path);
		wfree(path);
		return;
	}

	off = 0;
	while (off < sizeof(hdr)) {
		got = read(fd, hdr + off, sizeof(hdr) - off);
		if (got < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (got == 0)
			break;
		off += (size_t)got;
	}
	if (off != sizeof(hdr) ||
	    memcmp(hdr, CLIP_HISTORY_MAGIC, 8) != 0) {
		debug_log("history: %s has no valid header", path);
		close(fd);
		history_reject(path);
		wfree(path);
		return;
	}
	version = get_u32(hdr + 8);
	if (version != 1 && version != CLIP_HISTORY_VERSION) {
		debug_log("history: %s has unsupported version %u",
			  path, get_u32(hdr + 8));
		close(fd);
		history_reject(path);
		wfree(path);
		return;
	}
	count = get_u32(hdr + 12);
	if (count > CLIP_HISTORY_MAX_ENTRIES) {
		debug_log("history: %s declares too many entries", path);
		close(fd);
		history_reject(path);
		wfree(path);
		return;
	}
	n = (int)count;

	buf = wmalloc(dlen);
	memcpy(buf, hdr, sizeof(hdr));
	off = sizeof(hdr);
	while (off < dlen) {
		got = read(fd, buf + off, dlen - off);
		if (got < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (got == 0)
			break;
		off += (size_t)got;
	}
	do {
		got = read(fd, &extra, 1);
	} while (got < 0 && errno == EINTR);
	close(fd);

	loaded = wmalloc(sizeof(ClipHistoryEntry *) * (size_t)(n > 0 ? n : 1));
	loaded_count = 0;
	broken = off != dlen || got != 0;
	mono_now = clip_monotonic_ms();
	now = time(NULL);
	pos = 16;
	imgpath = NULL;
	uri = NULL;
	if (now < 0 || mono_now < 0)
		broken = 1;

	for (i = 0; i < n && !broken; i++) {
		imgpath = NULL;
		uri = NULL;

		if (dlen - pos < 4) {
			broken = 1;
			break;
		}
		kind = buf[pos];
		pinned = buf[pos + 1] ? 1 : 0;
		namelen = get_u16(buf + pos + 2);
		if ((kind != CONTENT_CAPTURED && kind != CONTENT_SCREENSHOT) ||
		    namelen == 0 || namelen >= sizeof(tname) ||
		    dlen - pos < 4 + namelen ||
		    memchr(buf + pos + 4, '\0', namelen)) {
			broken = 1;
			break;
		}
		memcpy(tname, buf + pos + 4, namelen);
		tname[namelen] = '\0';
		type = history_name_to_type(tname);
		pos += 4 + namelen;

		if (dlen - pos < 16) {
			broken = 1;
			break;
		}
		raw_wall = get_u64(buf + pos);
		raw_size = get_u64(buf + pos + 8);
		pos += 16;
		wall = (time_t)raw_wall;
		if (raw_wall > LLONG_MAX || wall < 0 || (uint64_t)wall != raw_wall ||
		    raw_size > CLIP_HISTORY_MAX_BYTES || raw_size > SIZE_MAX ||
		    raw_size > dlen - pos) {
			broken = 1;
			break;
		}
		size = (size_t)raw_size;
		payload = buf + pos;
		pos += size;

		if (version >= 2 || kind == CONTENT_SCREENSHOT) {
			if (dlen - pos < 4) {
				broken = 1;
				break;
			}
			pathlen = get_u32(buf + pos);
			pos += 4;
			if (pathlen > dlen - pos || pathlen == SIZE_MAX ||
			    memchr(buf + pos, '\0', pathlen)) {
				broken = 1;
				break;
			}
			if (pathlen > 0) {
				imgpath = wmalloc(pathlen + 1);
				memcpy(imgpath, buf + pos, pathlen);
				imgpath[pathlen] = '\0';
			}
			pos += pathlen;
			if (dlen - pos < 4) {
				broken = 1;
				break;
			}
			urilen = get_u32(buf + pos);
			pos += 4;
			if (urilen > dlen - pos || urilen == SIZE_MAX ||
			    memchr(buf + pos, '\0', urilen)) {
				broken = 1;
				break;
			}
			if (urilen > 0) {
				uri = wmalloc(urilen + 1);
				memcpy(uri, buf + pos, urilen);
				uri[urilen] = '\0';
			}
			pos += urilen;
		}

		if (type == XCB_ATOM_NONE) {
			debug_log("history: entry type '%s' is unknown here, dropped",
				  tname);
			wfree(imgpath);
			wfree(uri);
			imgpath = NULL;
			uri = NULL;
			continue;
		}
		if (size == 0) {
			wfree(imgpath);
			wfree(uri);
			imgpath = NULL;
			uri = NULL;
			continue;
		}
		if (kind == CONTENT_SCREENSHOT) {
			if (!imgpath || stat(imgpath, &pst) < 0) {
				debug_log("history: screenshot file is gone, dropped");
				wfree(imgpath);
				wfree(uri);
				imgpath = NULL;
				uri = NULL;
				continue;
			}
		}

		if (ttl_seconds > 0 && !pinned) {
			age = now > wall ? (long long)now - (long long)wall : 0;
			if (age >= ttl_seconds) {
				debug_log("history: dropped expired entry");
				wfree(imgpath);
				wfree(uri);
				imgpath = NULL;
				uri = NULL;
				continue;
			}
		} else {
			age = 0;
		}

		e = wmalloc(sizeof(*e));
		e->kind = (ContentKind)kind;
		e->size = size;
		e->type = type;
		e->wall_time = wall;
		e->mono_ms = mono_now - age * 1000;
		e->pinned = pinned;
		e->data = wmalloc(size);
		memcpy(e->data, payload, size);
		if (kind == CONTENT_CAPTURED && is_text_atom(type))
			e->text_preview = make_text_preview(e->data, size);
		e->image_path = imgpath;
		e->uri = uri;
		imgpath = NULL;
		uri = NULL;
		loaded[loaded_count++] = e;
	}

	if (pos != dlen)
		broken = 1;
	if (broken) {
		debug_log("history: %s is corrupt or truncated after %d entries",
			  path, loaded_count);
		wfree(imgpath);
		wfree(uri);
		for (i = 0; i < loaded_count; i++)
			history_free_entry(loaded[i]);
		wfree(loaded);
		wfree(buf);
		history_reject(path);
		wfree(path);
		return;
	}

	if (loaded_count > 0) {
		for (i = 0; i < loaded_count; i++) {
			if (loaded[i]->pinned)
				history.pinned_count++;
		}
		history.entries = loaded;
		history.count = loaded_count;
		history_evict_over_capacity();
	} else {
		wfree(loaded);
	}
	debug_log("history: loaded %d entr%s from %s", history.count,
		  history.count == 1 ? "y" : "ies", path);
	wfree(buf);
	wfree(path);
}

static int mirror_primary_to_clipboard(xcb_timestamp_t timestamp,
				       const char *reason, int images_only)
{
	if (clipboard_buffer.cooperative) {
		xcb_window_t clipboard_owner = selection_owner(atom_clipboard);

		if (clipboard_owner != 0 && clipboard_owner != owner_window)
			return 0;
	}
	if (images_only && !is_image_atom(primary_buffer.type))
		return 0;
	if (!copy_captured_payload(&clipboard_buffer, &primary_buffer))
		return 0;

	debug_log("mirroring PRIMARY to CLIPBOARD (%s): %zu bytes",
		  reason, clipboard_buffer.size);
	return claim_selection(atom_clipboard, &clipboard_buffer, timestamp);
}

static int mirror_clipboard_text_to_primary(const char *reason)
{
	if (!is_text_atom(clipboard_buffer.type))
		return 0;
	if (!copy_captured_payload(&primary_buffer, &clipboard_buffer))
		return 0;

	primary_buffer.owns = 0;
	debug_log("mirroring CLIPBOARD text to PRIMARY cache (%s): %zu bytes",
		  reason, primary_buffer.size);
	return 1;
}

static void add_atom_unique(xcb_atom_t *atoms, int *count, int capacity,
			    xcb_atom_t atom)
{
	int i;

	if (atom == XCB_ATOM_NONE || *count >= capacity)
		return;
	for (i = 0; i < *count; i++) {
		if (atoms[i] == atom)
			return;
	}
	atoms[(*count)++] = atom;
}

static int make_targets(const ClipBuffer *buf, xcb_atom_t *atoms)
{
	int count = 0;

	add_atom_unique(atoms, &count, CLIP_TARGETS_MAX, atom_targets);

	if (buf->save_count > 0) {
		size_t i;

		for (i = 0; i < buf->save_count; i++)
			add_atom_unique(atoms, &count, CLIP_TARGETS_MAX,
					buf->save_set[i].target);
		return count;
	}

	if (buf->kind == CONTENT_SCREENSHOT) {
		add_atom_unique(atoms, &count, CLIP_TARGETS_MAX, buf->type);
		add_atom_unique(atoms, &count, CLIP_TARGETS_MAX, atom_uri_list);
		add_atom_unique(atoms, &count, CLIP_TARGETS_MAX, atom_utf8);
		add_atom_unique(atoms, &count, CLIP_TARGETS_MAX, XCB_ATOM_STRING);
		add_atom_unique(atoms, &count, CLIP_TARGETS_MAX, atom_text_plain);
		add_atom_unique(atoms, &count, CLIP_TARGETS_MAX, atom_text_plain_utf8);
		return count;
	}

	if (buf->kind == CONTENT_CAPTURED) {
		add_atom_unique(atoms, &count, CLIP_TARGETS_MAX, buf->type);
		if (buffer_is_saved_path(buf)) {
			add_atom_unique(atoms, &count, CLIP_TARGETS_MAX, atom_uri_list);
			add_atom_unique(atoms, &count, CLIP_TARGETS_MAX, atom_text_plain);
			add_atom_unique(atoms, &count, CLIP_TARGETS_MAX, atom_text_plain_utf8);
			return count;
		}
		if (is_text_atom(buf->type)) {
			add_atom_unique(atoms, &count, CLIP_TARGETS_MAX, atom_utf8);
			add_atom_unique(atoms, &count, CLIP_TARGETS_MAX, XCB_ATOM_STRING);
			add_atom_unique(atoms, &count, CLIP_TARGETS_MAX, atom_text);
			add_atom_unique(atoms, &count, CLIP_TARGETS_MAX, atom_text_plain);
			add_atom_unique(atoms, &count, CLIP_TARGETS_MAX, atom_text_plain_utf8);
		}
	}

	return count;
}

static int payload_for_request(ClipBuffer *buf, xcb_atom_t target,
			       const unsigned char **data, size_t *size,
			       xcb_atom_t *type)
{
	if (!buffer_has_payload(buf))
		return 0;

	if (buf->save_count > 0) {
		size_t i;

		for (i = 0; i < buf->save_count; i++) {
			if (target == buf->save_set[i].target) {
				*data = buf->save_set[i].data;
				*size = buf->save_set[i].size;
				*type = buf->save_set[i].type;
				return 1;
			}
		}
		return 0;
	}

	if (buf->kind == CONTENT_SCREENSHOT) {
		if (target == buf->type && buf->data) {
			*data = buf->data;
			*size = buf->size;
			*type = buf->type;
			return 1;
		}
		if (target == atom_uri_list && buf->uri) {
			*data = (const unsigned char *)buf->uri;
			*size = strlen(buf->uri);
			*type = atom_uri_list;
			return 1;
		}
		if (is_text_atom(target) && buf->path) {
			*data = (const unsigned char *)buf->path;
			*size = strlen(buf->path);
			*type = target == XCB_ATOM_STRING ?
				XCB_ATOM_STRING : target;
			return 1;
		}
		return 0;
	}

	if (buf->kind == CONTENT_CAPTURED) {
		if (buffer_is_saved_path(buf)) {
			if (target == atom_uri_list) {
				*data = (const unsigned char *)buf->uri;
				*size = strlen(buf->uri);
				*type = atom_uri_list;
				return 1;
			}
			if (target != atom_utf8 && target != atom_text_plain &&
			    target != atom_text_plain_utf8)
				return 0;
		}
		if (target == buf->type ||
		    (is_text_atom(target) && is_text_atom(buf->type))) {
			*data = buf->data;
			*size = buf->size;
			*type = target == buf->type ? buf->type : target;
			return 1;
		}
	}

	return 0;
}

static void send_selection_notify(const xcb_selection_request_event_t *req,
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
	wXFlush(xc);
}

static int save_target_excluded(xcb_atom_t atom)
{
	return atom == XCB_ATOM_NONE || atom == atom_delete ||
	       atom == atom_insert_property ||
	       atom == atom_insert_selection || atom == atom_multiple ||
	       atom == atom_targets || atom == atom_target_sizes ||
	       atom == atom_save_targets || atom == atom_timestamp;
}

static size_t filter_save_targets(const xcb_atom_t *in, size_t in_count,
				  xcb_atom_t *out, size_t out_cap)
{
	size_t i, o = 0;
	int dup;

	for (i = 0; i < in_count; i++) {
		if (save_target_excluded(in[i]))
			continue;
		dup = 0;
		for (size_t j = 0; j < o; j++) {
			if (out[j] == in[i])
				dup = 1;
		}
		if (dup || o >= out_cap)
			continue;
		out[o++] = in[i];
	}
	return o;
}

static uint32_t save_estimate_for(const uint32_t *sizes, size_t count,
				  xcb_atom_t target, int *found)
{
	size_t i;

	*found = 0;
	for (i = 0; i + 1 < count; i += 2) {
		if (sizes[i] == (uint32_t)target) {
			*found = 1;
			return sizes[i + 1];
		}
	}
	return 0;
}

static size_t apply_save_size_policy(xcb_atom_t *targets, size_t count,
				     const uint32_t *sizes, size_t sizes_count)
{
	size_t i, o = 0, budget = CLIP_SAVE_TOTAL_MAX;
	int exhausted = 0, found;
	uint32_t est;

	for (i = 0; i < count; i++) {
		if (exhausted)
			break;
		if (sizes) {
			est = save_estimate_for(sizes, sizes_count, targets[i],
						&found);
		} else {
			est = 0;
			found = 0;
		}
		if (found) {
			if (est == 0xFFFFFFFFu ||
			    (size_t)est > CLIP_SAVE_TARGET_MAX)
				continue;
			if (est > 0) {
				if ((size_t)est > budget) {
					exhausted = 1;
					continue;
				}
				budget -= est;
			}
		}
		targets[o++] = targets[i];
	}
	return o;
}

static size_t choose_preferred_saved(const ClipBuffer *staged)
{
	xcb_atom_t prefs[6];
	size_t p, i;

	prefs[0] = atom_png;
	prefs[1] = atom_jpeg;
	prefs[2] = atom_utf8;
	prefs[3] = XCB_ATOM_STRING;
	prefs[4] = atom_text;
	prefs[5] = atom_compound_text;
	for (p = 0; p < 6; p++) {
		for (i = 0; i < staged->save_count; i++) {
			if (staged->save_set[i].target == prefs[p])
				return i;
		}
	}
	return 0;
}

static int save_requests_match(const xcb_selection_request_event_t *a,
			       const xcb_selection_request_event_t *b)
{
	return a->requestor == b->requestor && a->selection == b->selection &&
	       a->target == b->target && a->time == b->time;
}

static void queue_save_request(const xcb_selection_request_event_t *req)
{
	ClipPendingSave item;
	int matches = 0;

	item.request = *req;
	item.deadline_ms = clip_monotonic_ms() + SAVE_TARGETS_DEADLINE_MS;
	item.set_serial = clipboard_set_serial;
	if (save_pending_count < SAVE_PENDING_MAX) {
		save_pending[save_pending_count++] = item;
		return;
	}
	if (save_active_valid && save_requests_match(req, &save_active_request))
		matches = 1;
	if (matches && !save_overflow_pending) {
		save_overflow = item;
		save_overflow_pending = 1;
		save_cancel = 1;
		return;
	}
	send_selection_notify(req, XCB_ATOM_NONE);
}

static void handle_save_targets(const xcb_selection_request_event_t *req)
{
	if (capture_in_progress || save_in_progress || popup_active) {
		queue_save_request(req);
		return;
	}
	execute_save_targets(req,
			     clip_monotonic_ms() + SAVE_TARGETS_DEADLINE_MS,
			     clipboard_set_serial);
}

static int finalize_save(const xcb_selection_request_event_t *req,
			 xcb_timestamp_t claim_ts, long long deadline_ms,
			 int is_noop, ClipBuffer *staged,
			 xcb_window_t source_owner, uint64_t start_serial,
			 int *owner_failed)
{
	xcb_window_t mgr_owner, clip_owner;
	int attempt, valid, claimed, still_unowned;

	(void)req;
	*owner_failed = 0;
	if (!is_noop && clipboard_revalidate_pending &&
	    deferred_clipboard_owner == 0) {
		if (deferred_clipboard_time != 0)
			claim_ts = deferred_clipboard_time;
		else if (!acquire_server_timestamp(deadline_ms, &claim_ts))
			return 0;
	}
	for (attempt = 0; attempt < 2; attempt++) {
		xcb_grab_server(xc);
		xcb_flush(xc);
		if (!drain_queued_events_bounded(deadline_ms)) {
			xcb_ungrab_server(xc);
			xcb_flush(xc);
			return 0;
		}
		mgr_owner = selection_owner(atom_clipboard_manager);
		clip_owner = selection_owner(atom_clipboard);
		valid = manager_owns && manager_window &&
			mgr_owner == manager_window &&
			clipboard_set_serial == start_serial &&
			!conversion_cancelled(deadline_ms);
		if (is_noop)
			valid = valid && clip_owner == owner_window;
		else
			valid = valid && (clip_owner == source_owner ||
					  clip_owner == 0);
		if (!valid) {
			if (!is_noop &&
			    clip_owner != source_owner && clip_owner != 0)
				*owner_failed = 1;
			if (is_noop && clip_owner != owner_window &&
			    clip_owner != source_owner)
				*owner_failed = 1;
			xcb_ungrab_server(xc);
			xcb_flush(xc);
			return 0;
		}
		if (is_noop) {
			xcb_ungrab_server(xc);
			xcb_flush(xc);
			return 1;
		}
		claimed = claim_selection(atom_clipboard, staged, claim_ts);
		if (claimed) {
			clear_buffer(&clipboard_buffer);
			clipboard_buffer = *staged;
			*staged = (ClipBuffer){ 0 };
			xcb_ungrab_server(xc);
			xcb_flush(xc);
			return 1;
		}
		still_unowned = selection_owner(atom_clipboard) == 0;
		xcb_ungrab_server(xc);
		xcb_flush(xc);
		if (attempt == 0 && still_unowned && clip_owner == 0 &&
		    !conversion_cancelled(deadline_ms) &&
		    acquire_server_timestamp(deadline_ms, &claim_ts))
			continue;
		return 0;
	}
	return 0;
}

static void execute_save_targets(const xcb_selection_request_event_t *req,
				 long long deadline_ms,
				 uint64_t start_serial)
{
	ClipBuffer staged = { 0 };
	ClipBuffer pref = { 0 };
	xcb_atom_t targets[SAVE_TARGETS_MAX_ITEMS];
	size_t target_count = 0, sizes_count = 0, i, pref_index;
	uint32_t *sizes = NULL;
	xcb_atom_t notify_property, type;
	xcb_timestamp_t ts;
	xcb_window_t source_owner = 0;
	int busy = 0, success = 0, is_noop = 0, has_pref = 0;
	int owner_failed = 0, list_ready = 0, all_answerable;
	const unsigned char *payload_data;
	size_t payload_size, remaining;
	unsigned char *data;
	size_t len;
	xcb_get_property_cookie_t ck;
	xcb_get_property_reply_t *rep;
	uint32_t *vals;
	size_t vc;
	xcb_atom_t mt[CLIP_TARGETS_MAX];
	int mc;
	size_t per;

	notify_property = req->property == XCB_ATOM_NONE ? req->target :
							   req->property;
	ts = req->time;
	if (!running || !manager_owns || !run_clipboard || !manager_window ||
	    req->owner != manager_window || (req->response_type & 0x80) ||
	    clip_monotonic_ms() >= deadline_ms)
		goto finish;
	save_in_progress = 1;
	busy = 1;
	save_active_request = *req;
	save_active_valid = 1;
	save_start_set_serial = start_serial;
	if (ts == XCB_CURRENT_TIME &&
	    !acquire_server_timestamp(deadline_ms, &ts))
		goto finish;
	source_owner = selection_owner(atom_clipboard);
	save_source_owner = source_owner;
	if (source_owner == 0) {
		clipboard_revalidate_pending = 1;
		deferred_clipboard_owner = 0;
		deferred_clipboard_time = ts;
		goto finish;
	}
	/* a daemon owned clipboard has nothing left to snapshot */
	if (source_owner != owner_window &&
	    !same_x_client(req->requestor, source_owner))
		goto finish;
	if (req->property != XCB_ATOM_NONE) {
		ck = xcb_get_property(xc, 0, req->requestor, req->property,
				      XCB_ATOM_ATOM, 0,
				      SAVE_TARGETS_MAX_ITEMS + 1);
		rep = xcb_get_property_reply(xc, ck, NULL);
		if (rep) {
			if (rep->type == XCB_ATOM_NONE) {
				free(rep);
			} else if (rep->type != XCB_ATOM_ATOM ||
				   rep->format != 32) {
				free(rep);
				goto finish;
			} else {
				target_count = filter_save_targets(
					(const xcb_atom_t *)xcb_get_property_value(rep),
					rep->value_len, targets,
					SAVE_TARGETS_MAX_ITEMS);
				if (rep->bytes_after != 0 ||
				    rep->value_len > SAVE_TARGETS_MAX_ITEMS)
					debug_log("SAVE_TARGETS list truncated");
				free(rep);
				if (target_count == 0)
					goto finish;
				list_ready = 1;
			}
		}
	}
	if (!list_ready) {
		if (source_owner == owner_window) {
			mc = make_targets(&clipboard_buffer, mt);
			target_count = filter_save_targets(mt, (size_t)mc,
							   targets,
							   SAVE_TARGETS_MAX_ITEMS);
		} else {
			vals = NULL;
			vc = 0;
			if (!convert_selection_u32(atom_clipboard, atom_targets,
						   ts, TARGETS_READ_MAX_ITEMS,
						   deadline_ms, &vals, &vc)) {
				free(vals);
				goto finish;
			}
			target_count = filter_save_targets(
				(const xcb_atom_t *)vals, vc, targets,
				SAVE_TARGETS_MAX_ITEMS);
			free(vals);
		}
		if (target_count == 0)
			goto finish;
	}
	if (source_owner != owner_window)
		convert_selection_u32(atom_clipboard, atom_target_sizes, ts,
				      2 * SAVE_TARGETS_MAX_ITEMS, deadline_ms,
				      &sizes, &sizes_count);
	target_count = apply_save_size_policy(targets, target_count, sizes,
					      sizes_count);
	free(sizes);
	sizes = NULL;
	if (target_count == 0)
		goto finish;
	if (source_owner == owner_window) {
		all_answerable = 1;
		for (i = 0; i < target_count; i++) {
			if (!payload_for_request(&clipboard_buffer, targets[i],
						 &payload_data, &payload_size,
						 &type))
				all_answerable = 0;
		}
		if (!all_answerable)
			goto finish;
		is_noop = 1;
	} else {
		remaining = CLIP_SAVE_TOTAL_MAX;
		staged.save_set = wmalloc(sizeof(ClipSavedTarget) *
					  SAVE_TARGETS_MAX_ITEMS);
		staged.save_count = 0;
		for (i = 0; i < target_count; i++) {
			data = NULL;
			len = 0;
			type = XCB_ATOM_NONE;
			if (conversion_cancelled(deadline_ms))
				break;
			per = remaining < CLIP_SAVE_TARGET_MAX ?
			      remaining : CLIP_SAVE_TARGET_MAX;
			if (per == 0)
				continue;
			if (request_selection_data(atom_clipboard, targets[i], ts,
						   deadline_ms, per, &type,
						   &data, &len)) {
				staged.save_set[staged.save_count].target =
					targets[i];
				staged.save_set[staged.save_count].type = type;
				staged.save_set[staged.save_count].data = data;
				staged.save_set[staged.save_count].size = len;
				staged.save_count++;
				remaining -= len;
			} else {
				debug_log("SAVE_TARGETS conversion failed");
			}
		}
		if (staged.save_count == 0)
			goto finish;
		pref_index = choose_preferred_saved(&staged);
		staged.kind = CONTENT_CAPTURED;
		staged.type = staged.save_set[pref_index].type;
		staged.size = staged.save_set[pref_index].size;
		staged.data = wmalloc(staged.size + 1);
		if (staged.size > 0)
			memcpy(staged.data, staged.save_set[pref_index].data,
			       staged.size);
		staged.data[staged.size] = '\0';
		pref.kind = CONTENT_CAPTURED;
		pref.type = staged.save_set[pref_index].type;
		pref.size = staged.save_set[pref_index].size;
		pref.data = wmalloc(pref.size + 1);
		if (pref.size > 0)
			memcpy(pref.data, staged.save_set[pref_index].data,
			       pref.size);
		pref.data[pref.size] = '\0';
		has_pref = 1;
	}
	success = finalize_save(req, ts, deadline_ms, is_noop, &staged,
				source_owner, start_serial, &owner_failed);
finish:
	if (has_pref)
		history_add_from_buffer(&pref);
	if (success) {
		xcb_change_property(xc, XCB_PROP_MODE_REPLACE, req->requestor,
				    notify_property, atom_null, 8, 0, NULL);
		xcb_flush(xc);
		send_selection_notify(req, notify_property);
	} else {
		send_selection_notify(req, XCB_ATOM_NONE);
	}
	free(sizes);
	clear_buffer(&pref);
	clear_buffer(&staged);
	if (busy) {
		save_in_progress = 0;
		save_active_valid = 0;
		save_source_owner = 0;
	}
	if (owner_failed)
		clipboard_revalidate_pending = 1;
	drain_pending_work();
}

static void handle_manager_request(xcb_selection_request_event_t *req)
{
	xcb_atom_t property, mt[3];
	uint32_t value;

	property = req->property == XCB_ATOM_NONE ? req->target :
						   req->property;
	if ((req->response_type & 0x80) || !manager_owns || !manager_window) {
		send_selection_notify(req, XCB_ATOM_NONE);
		return;
	}
	if (req->target == atom_save_targets) {
		handle_save_targets(req);
		return;
	}
	if (req->target == atom_targets) {
		mt[0] = atom_targets;
		mt[1] = atom_timestamp;
		mt[2] = atom_save_targets;
		xcb_change_property(xc, XCB_PROP_MODE_REPLACE, req->requestor,
				    property, XCB_ATOM_ATOM, 32, 3, mt);
		send_selection_notify(req, property);
		return;
	}
	if (req->target == atom_timestamp) {
		value = manager_claim_time;
		xcb_change_property(xc, XCB_PROP_MODE_REPLACE, req->requestor,
				    property, XCB_ATOM_INTEGER, 32, 1, &value);
		send_selection_notify(req, property);
		return;
	}
	send_selection_notify(req, XCB_ATOM_NONE);
}

static void handle_selection_request(xcb_selection_request_event_t *req)
{
	ClipBuffer *buf;
	xcb_atom_t property, targets[CLIP_TARGETS_MAX], type;
	const unsigned char *data;
	size_t size;
	int count;

	property = req->property == XCB_ATOM_NONE ? req->target : req->property;
	if (verbose) {
		char *target_name = debug_atom_name(req->target);
		debug_log("selection request: %s target=%s requestor=0x%x",
			  debug_selection_name(req->selection), target_name,
			  (unsigned int)req->requestor);
		wfree(target_name);
	}
	if (req->selection == atom_clipboard_manager) {
		handle_manager_request(req);
		return;
	}
	buf = NULL;
	if (req->selection == atom_clipboard)
		buf = &clipboard_buffer;
	else if (req->selection == atom_primary)
		buf = &primary_buffer;

	if (!buf || !buf->owns || !buffer_has_payload(buf)) {
		send_selection_notify(req, XCB_ATOM_NONE);
		return;
	}

	if (req->target == atom_targets) {
		count = make_targets(buf, targets);
		xcb_change_property(xc, XCB_PROP_MODE_REPLACE, req->requestor,
				    property, XCB_ATOM_ATOM, 32, count, targets);
		send_selection_notify(req, property);
		return;
	}

	if (!payload_for_request(buf, req->target, &data, &size, &type)) {
		send_selection_notify(req, XCB_ATOM_NONE);
		return;
	}

	if (size > CLIP_DEFAULT_DIRECT_LIMIT) {
		if (!clip_incr_send_start(xc, &incr, req, atom_incr, type,
					   data, size, CLIP_DEFAULT_CHUNK_SIZE)) {
			send_selection_notify(req, XCB_ATOM_NONE);
			return;
		}
		incr_source = buf;
		debug_log("starting INCR transfer to 0x%x: %zu bytes",
			  (unsigned int)req->requestor, size);
		send_selection_notify(req, property);
		return;
	}

	xcb_change_property(xc, XCB_PROP_MODE_REPLACE, req->requestor,
			    property, type, 8, size, data);
	send_selection_notify(req, property);
}

static void handle_selection_clear(xcb_selection_clear_event_t *ev)
{
	ClipBuffer *buf;

	if (ev->response_type & 0x80)
		return;
	if (ev->selection == atom_clipboard_manager) {
		if (manager_owns && manager_window &&
		    selection_owner(atom_clipboard_manager) ==
		    manager_window)
			return;
		if (manager_owns || manager_window) {
			manager_owns = 0;
			debug_log("lost CLIPBOARD_MANAGER ownership");
			if (manager_window) {
				xcb_destroy_window(xc, manager_window);
				xcb_flush(xc);
				manager_window = 0;
			}
		}
		return;
	}
	if (ev->selection == atom_clipboard)
		buf = &clipboard_buffer;
	else if (ev->selection == atom_primary)
		buf = &primary_buffer;
	else
		return;

	if (selection_owner(ev->selection) == owner_window)
		return;
	buf->owns = 0;
	debug_log("lost %s ownership", debug_selection_name(ev->selection));
	if (!run_clipboard)
		clear_buffer(buf);
}

static void handle_property_notify(xcb_property_notify_event_t *ev)
{
	if (clip_incr_send_property_notify(xc, &incr, ev)) {
		if (incr.active)
			debug_log("sent INCR chunk to 0x%x: %zu/%zu bytes",
				  (unsigned int)incr.requestor, incr.offset,
				  incr.size);
		else
			incr_source = NULL;
	}
}

static void handle_destroy_notify(xcb_destroy_notify_event_t *ev)
{
	if (clip_incr_send_destroy_notify(xc, &incr, ev)) {
		debug_log("cancelled INCR transfer: requestor 0x%x was destroyed",
			  (unsigned int)ev->window);
		incr_source = NULL;
	}
}

static void handle_selection_change(xcb_xfixes_selection_notify_event_t *ev)
{
	ClipBuffer *buf;
	xcb_window_t source_owner, primary_owner;
	int captured;

	if (ev->selection == atom_clipboard)
		buf = &clipboard_buffer;
	else if (ev->selection == atom_primary)
		buf = &primary_buffer;
	else
		return;

	if (capture_in_progress || save_in_progress) {
		if (ev->selection == atom_primary) {
			if (ev->owner == owner_window) {
				primary_pending_deadline = 0;
			} else {
				primary_pending_ts = ev->timestamp;
				primary_pending_deadline =
					clip_monotonic_ms() + PRIMARY_DEBOUNCE_MS;
			}
			return;
		}
		if (ev->subtype ==
			    XCB_XFIXES_SELECTION_EVENT_SET_SELECTION_OWNER &&
		    ev->owner != owner_window)
			clipboard_set_serial++;
		clipboard_revalidate_pending = 1;
		deferred_clipboard_owner = ev->owner;
		deferred_clipboard_time = ev->timestamp;
		return;
	}
	if (ev->selection == atom_clipboard &&
	    ev->subtype == XCB_XFIXES_SELECTION_EVENT_SET_SELECTION_OWNER &&
	    ev->owner != owner_window)
		clipboard_set_serial++;

	if (ev->owner == owner_window) {
		if (ev->selection == atom_primary)
			primary_pending_deadline = 0;
		return;
	}
	if (selection_owner(ev->selection) == owner_window)
		return;

	debug_log("selection changed: %s owner=0x%x",
		  debug_selection_name(ev->selection),
		  (unsigned int)ev->owner);
	buf->owns = 0;
	if (ev->owner == 0) {
		if (ev->selection == atom_primary)
			primary_pending_deadline = 0;
		if (ev->selection == atom_clipboard && !buffer_has_payload(buf) &&
		    mirror_primary_to_clipboard(ev->timestamp,
						"clipboard owner cleared", 1))
			return;
		if (buffer_has_payload(buf))
			claim_selection(ev->selection, buf, ev->timestamp);
		return;
	}

	if (ev->selection == atom_primary) {
		primary_pending_ts = ev->timestamp;
		primary_pending_deadline = clip_monotonic_ms() + PRIMARY_DEBOUNCE_MS;
		debug_log("deferring PRIMARY capture (debounce %dms)",
			  PRIMARY_DEBOUNCE_MS);
		return;
	}

	source_owner = ev->owner;
	captured = capture_selection(ev->selection, buf, ev->timestamp, 1);
	if (captured) {
		primary_owner = selection_owner(atom_primary);

		if (primary_owner == source_owner)
			mirror_clipboard_text_to_primary("same source owner");
	}
}

static void flush_primary_pending(void)
{
	xcb_window_t source_owner, clipboard_owner;
	int captured;

	if (primary_pending_deadline == 0)
		return;

	primary_pending_deadline = 0;
	source_owner = selection_owner(atom_primary);
	if (source_owner == 0 || source_owner == owner_window)
		return;

	primary_buffer.owns = 0;
	captured = capture_selection(atom_primary, &primary_buffer,
				     primary_pending_ts, 0);
	if (!captured)
		return;
	clipboard_owner = selection_owner(atom_clipboard);
	if (clipboard_owner == source_owner)
		mirror_primary_to_clipboard(primary_pending_ts,
					    "same source owner", 0);
	else if (clipboard_owner == 0)
		mirror_primary_to_clipboard(primary_pending_ts,
					    "clipboard empty", 1);
}

static void reevaluate_clipboard(void)
{
	xcb_window_t owner = selection_owner(atom_clipboard);
	xcb_timestamp_t ts = deferred_clipboard_time;
	int captured;

	if (owner == owner_window) {
		clipboard_buffer.owns = 1;
		return;
	}
	if (owner == 0) {
		if (buffer_has_payload(&clipboard_buffer))
			claim_selection(atom_clipboard, &clipboard_buffer, ts);
		return;
	}
	captured = capture_selection(atom_clipboard, &clipboard_buffer, ts, 1);
	if (captured && selection_owner(atom_primary) == owner)
		mirror_clipboard_text_to_primary("same source owner");
}

static void drain_pending_work(void)
{
	ClipPendingSave item;
	size_t i;

	if (drain_in_progress || capture_in_progress || save_in_progress ||
	    popup_active)
		return;
	drain_in_progress = 1;
	while (running) {
		if (save_cancel && save_overflow_pending) {
			for (i = 0; i < save_pending_count; i++)
				send_selection_notify(&save_pending[i].request,
						      XCB_ATOM_NONE);
			save_pending_count = 0;
			send_selection_notify(&save_overflow.request,
					      XCB_ATOM_NONE);
			save_overflow_pending = 0;
			save_cancel = 0;
			continue;
		}
		if (clipboard_revalidate_pending) {
			clipboard_revalidate_pending = 0;
			reevaluate_clipboard();
			continue;
		}
		if (save_pending_count == 0)
			break;
		item = save_pending[0];
		if (save_pending_count > 1)
			memmove(&save_pending[0], &save_pending[1],
				sizeof(save_pending[0]) * (save_pending_count - 1));
		save_pending_count--;
		item.deadline_ms = clip_monotonic_ms() + SAVE_TARGETS_DEADLINE_MS;
		execute_save_targets(&item.request, item.deadline_ms,
				     item.set_serial);
	}
	drain_in_progress = 0;
}

static void handle_x_event(xcb_generic_event_t *ev)
{
	uint8_t rt = ev->response_type & 0x7f;

	if (run_clipboard && rt == xfixes_first_event + XCB_XFIXES_SELECTION_NOTIFY) {
		handle_selection_change((xcb_xfixes_selection_notify_event_t *)ev);
		return;
	}

	switch (rt) {
	case XCB_SELECTION_REQUEST:
		handle_selection_request((xcb_selection_request_event_t *)ev);
		break;
	case XCB_SELECTION_CLEAR:
		handle_selection_clear((xcb_selection_clear_event_t *)ev);
		break;
	case XCB_PROPERTY_NOTIFY:
		handle_property_notify((xcb_property_notify_event_t *)ev);
		break;
	case XCB_DESTROY_NOTIFY:
		handle_destroy_notify((xcb_destroy_notify_event_t *)ev);
		break;
	default:
		break;
	}
}

static void dispatch_xevent(xcb_generic_event_t **xev)
{
	uint8_t rt = (uint8_t)((*xev)->response_type & 0x7f);

	if (rt == (uint8_t)(xfixes_first_event + XCB_XFIXES_SELECTION_NOTIFY) ||
	    rt == XCB_SELECTION_REQUEST || rt == XCB_SELECTION_CLEAR ||
	    rt == XCB_PROPERTY_NOTIFY || rt == XCB_DESTROY_NOTIFY) {
		handle_x_event(*xev);
		return;
	}

	/* WMHandleEvent only borrows the event, the caller frees it */
	if (popup_wscr)
		WMHandleEvent(*xev);
}

static char *file_uri_from_path(const char *path)
{
	static const char hex[] = "0123456789ABCDEF";
	const unsigned char *p;
	char *uri, *out;
	size_t len;

	len = strlen(path);
	if (len > (SIZE_MAX - 10) / 3)
		return NULL;
	uri = wmalloc(7 + len * 3 + 3);
	out = uri;
	memcpy(out, "file://", 7);
	out += 7;

	for (p = (const unsigned char *)path; *p; p++) {
		if ((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') ||
		    (*p >= '0' && *p <= '9') || *p == '/' || *p == '-' || *p == '_' ||
		    *p == '.' || *p == '~') {
			*out++ = (char)*p;
		} else {
			*out++ = '%';
			*out++ = hex[*p >> 4];
			*out++ = hex[*p & 0x0f];
		}
	}
	*out++ = '\r';
	*out++ = '\n';
	*out = '\0';
	return uri;
}

static int read_export_template_domain(const char *path, char **value)
{
	WMPropList *domain, *entry;
	struct stat st;
	int fd, result;

	fd = open(path, O_RDONLY | O_NONBLOCK);
	if (fd < 0) {
		if (errno == ENOENT)
			return 0;
		fprintf(stderr, "%s: cannot open defaults domain %s: %s\n",
			prog, path, strerror(errno));
		return -1;
	}
	if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode)) {
		fprintf(stderr, "%s: defaults domain %s is not a readable regular file\n", prog, path);
		close(fd);
		return -1;
	}
	if (close(fd) < 0) {
		fprintf(stderr, "%s: cannot close defaults domain %s: %s\n",
			prog, path, strerror(errno));
		return -1;
	}

	WMPLSetCaseSensitive(false);
	domain = WMReadPropListFromFile(path);
	if (!domain || !WMIsPLDictionary(domain)) {
		fprintf(stderr, "%s: invalid defaults domain %s\n", prog, path);
		if (domain)
			WMReleasePropList(domain);
		WMPLSetCaseSensitive(true);
		return -1;
	}
	entry = WMGetFromPLDictionaryByName(domain, "ClipboardFilenameTemplate");
	result = 0;
	if (entry) {
		if (!WMIsPLString(entry)) {
			fprintf(stderr, "%s: ClipboardFilenameTemplate in %s must be a string\n",
				prog, path);
			result = -1;
		} else {
			*value = wstrdup(WMGetFromPLString(entry));
			result = 1;
		}
	}
	WMReleasePropList(domain);
	WMPLSetCaseSensitive(true);
	return result;
}

static int read_export_template(const char *user_path, const char *global_path, char **value)
{
	int result;

	*value = NULL;
	result = read_export_template_domain(user_path, value);
	if (result == 0)
		result = read_export_template_domain(global_path, value);
	if (result < 0)
		return 0;
	if (result == 0)
		*value = wstrdup(DEF_CLIPBOARD_FILENAME_TEMPLATE);
	return 1;
}

static int valid_export_template(const char *format)
{
	const unsigned char *p;
	int modifier;

	for (p = (const unsigned char *)format; *p; p++) {
		if (*p != '%')
			continue;
		p++;
		if (!*p)
			return 0;
		while (*p && strchr("-_0^#", *p))
			p++;
		while (*p >= '0' && *p <= '9')
			p++;
		modifier = 0;
		if (*p == 'E' || *p == 'O')
			modifier = *p++;
		if (!*p)
			return 0;
		if (modifier == 'E' && !strchr("cCxXyY", *p))
			return 0;
		if (modifier == 'O' && !strchr("deHImMSuUVwWy", *p))
			return 0;
		if (!modifier && !strchr("%aAbBcCdDeFgGhHIjklmMnPprRsStTuUVwWxXyYzZ", *p))
			return 0;
	}
	return 1;
}

static int format_export_stem(const char *format, time_t now, char *stem, size_t size)
{
	struct tm local;
	const unsigned char *p;
	size_t length;

	if (!*format || !valid_export_template(format) || !localtime_r(&now, &local))
		return 0;
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wformat-nonliteral"
	length = strftime(stem, size, format, &local);
#pragma GCC diagnostic pop
	if (length == 0 || strcmp(stem, ".") == 0 || strcmp(stem, "..") == 0)
		return 0;
	for (p = (const unsigned char *)stem; *p; p++) {
		if (*p == '/' || *p == '\\' || *p < 0x20 || *p == 0x7f)
			return 0;
	}
	return 1;
}

static char *clipboard_export_directory(void)
{
	const char *data, *home;
	char *base;

	data = getenv("XDG_DATA_HOME");
	if (data && data[0] == '/') {
		base = wstrdup(data);
	} else {
		home = getenv("HOME");
		if (!home || home[0] != '/' || strspn(home, "/") == strlen(home))
			return NULL;
		base = wstrconcat(home, "/.local/share");
	}
	return wstrappend(base, "/" PACKAGE_TARNAME "/Clipboard");
}

static int open_export_directory(const char *directory)
{
	char *path, *part, *save;
	struct stat st;
	mode_t mask;
	int fd, next, saved_errno, made;

	path = wstrdup(directory);
	fd = open("/", O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
	if (fd < 0) {
		wfree(path);
		return -1;
	}
	save = NULL;
	for (part = strtok_r(path, "/", &save); part; part = strtok_r(NULL, "/", &save)) {
		if (strcmp(part, ".") == 0)
			continue;
		if (strcmp(part, "..") == 0) {
			errno = EINVAL;
			goto fail;
		}
		next = openat(fd, part, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
		if (next < 0 && errno == ENOENT) {
			mask = umask(0077);
			made = mkdirat(fd, part, 0700);
			saved_errno = errno;
			umask(mask);
			errno = saved_errno;
			if (made < 0 && errno != EEXIST)
				goto fail;
			next = openat(fd, part, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
		}
		if (next < 0)
			goto fail;
		close(fd);
		fd = next;
	}
	if (fstat(fd, &st) < 0)
		goto fail;
	if (st.st_uid != geteuid() || (st.st_mode & 077) != 0) {
		errno = EACCES;
		goto fail;
	}
	wfree(path);
	return fd;

fail:
	saved_errno = errno;
	close(fd);
	wfree(path);
	errno = saved_errno;
	return -1;
}

static char *export_entry_file(const ClipHistoryEntry *entry, const char *user_domain,
			       const char *global_domain)
{
	char stem[CLIP_EXPORT_STEM_SIZE], name[CLIP_EXPORT_STEM_SIZE];
	char *format, *directory, *path;
	const char *extension;
	size_t off, dirlen, namelen;
	long name_max;
	ssize_t written;
	int dirfd, fd, i, saved_errno, ok, ret;
	time_t now;

	if (entry->type == atom_png)
		extension = ".png";
	else if (entry->type == atom_jpeg)
		extension = ".jpg";
	else if (is_text_atom(entry->type))
		extension = ".txt";
	else {
		fprintf(stderr, "%s: cannot export an unsupported clipboard type\n", prog);
		return NULL;
	}
	if (!entry->data) {
		fprintf(stderr, "%s: cannot export a clipboard entry without data\n", prog);
		return NULL;
	}
	if (!read_export_template(user_domain, global_domain, &format))
		return NULL;
	now = time(NULL);
	ok = now != (time_t)-1 && format_export_stem(format, now, stem, sizeof(stem) - 9);
	wfree(format);
	if (!ok) {
		fprintf(stderr, "%s: invalid or unsafe ClipboardFilenameTemplate expansion\n", prog);
		return NULL;
	}
	directory = clipboard_export_directory();
	if (!directory) {
		fprintf(stderr, "%s: cannot determine an absolute clipboard export directory\n", prog);
		return NULL;
	}
	dirfd = open_export_directory(directory);
	if (dirfd < 0) {
		fprintf(stderr, "%s: cannot open clipboard export directory %s: %s\n",
			prog, directory, strerror(errno));
		wfree(directory);
		return NULL;
	}
	errno = 0;
	name_max = fpathconf(dirfd, _PC_NAME_MAX);
	if (name_max < 0 && errno != 0) {
		fprintf(stderr, "%s: cannot determine clipboard filename limit: %s\n",
			prog, strerror(errno));
		close(dirfd);
		wfree(directory);
		return NULL;
	}
	if (name_max < 0)
		name_max = 255;
	if (strlen(stem) + 5 + strlen(extension) > (size_t)name_max) {
		fprintf(stderr, "%s: clipboard filename is too long\n", prog);
		close(dirfd);
		wfree(directory);
		return NULL;
	}
	dirlen = strlen(directory);
	if (dirlen > SIZE_MAX - sizeof(name) - 2) {
		fprintf(stderr, "%s: clipboard export path is too long\n", prog);
		close(dirfd);
		wfree(directory);
		return NULL;
	}
	path = wmalloc(dirlen + sizeof(name) + 2);
	fd = -1;
	for (i = 0; i < CLIP_EXPORT_MAX_TRIES; i++) {
		if (i == 0)
			ret = snprintf(name, sizeof(name), "%s%s", stem, extension);
		else
			ret = snprintf(name, sizeof(name), "%s_%d%s", stem, i, extension);
		if (ret < 0 || (size_t)ret >= sizeof(name)) {
			errno = ENAMETOOLONG;
			break;
		}
		fd = openat(dirfd, name, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
		if (fd >= 0 || errno != EEXIST)
			break;
	}
	if (fd < 0) {
		fprintf(stderr, "%s: cannot create clipboard export: %s\n", prog, strerror(errno));
		close(dirfd);
		wfree(directory);
		wfree(path);
		return NULL;
	}
	namelen = strlen(name);
	memcpy(path, directory, dirlen);
	path[dirlen] = '/';
	memcpy(path + dirlen + 1, name, namelen + 1);
	off = 0;
	ok = fchmod(fd, 0600) == 0;
	while (ok && off < entry->size) {
		written = write(fd, entry->data + off, entry->size - off);
		if (written < 0 && errno == EINTR)
			continue;
		if (written <= 0) {
			if (written == 0)
				errno = EIO;
			ok = 0;
			break;
		}
		off += (size_t)written;
	}
	saved_errno = errno;
	if (close(fd) < 0 && ok) {
		ok = 0;
		saved_errno = errno;
	}
	if (!ok) {
		fprintf(stderr, "%s: cannot write clipboard export %s: %s\n",
			prog, path, strerror(saved_errno));
		if (unlinkat(dirfd, name, 0) < 0)
			fprintf(stderr, "%s: cannot remove incomplete export %s: %s\n",
				prog, path, strerror(errno));
		wfree(path);
		path = NULL;
	}
	close(dirfd);
	wfree(directory);
	return path;
}

static int save_history_entry_with_domains(const ClipHistoryEntry *original, const char *user_domain,
					   const char *global_domain,
					   int (*claim)(xcb_atom_t, ClipBuffer *, xcb_timestamp_t))
{
	ClipBuffer staged = { 0 };
	char *path, *uri;
	size_t pathlen;
	int published;

	path = export_entry_file(original, user_domain, global_domain);
	if (!path)
		return 0;
	pathlen = strlen(path);
	if (!valid_utf8((const unsigned char *)path, pathlen)) {
		fprintf(stderr, "%s: saved %s but clipboard update failed: path is not UTF-8\n",
			prog, path);
		wfree(path);
		return 0;
	}
	uri = file_uri_from_path(path);
	if (!uri || pathlen > CLIP_HISTORY_MAX_BYTES) {
		fprintf(stderr, "%s: saved %s but clipboard update failed: path is too long\n",
			prog, path);
		wfree(uri);
		wfree(path);
		return 0;
	}
	staged.kind = CONTENT_CAPTURED;
	staged.data = (unsigned char *)wstrdup(path);
	staged.size = pathlen;
	staged.type = atom_utf8;
	staged.path = wstrdup(path);
	staged.uri = uri;
	published = publish_to_both_selections(&staged, claim);
	if (published != PUBLISHED_BOTH) {
		fprintf(stderr, "%s: saved %s but selection publication incomplete: "
			"CLIPBOARD %s, PRIMARY %s\n", prog, path,
			published & PUBLISHED_CLIPBOARD ? "published" : "not published",
			published & PUBLISHED_PRIMARY ? "published" : "not published");
		wfree(path);
		return 0;
	}
	debug_log("saved clipboard entry and copied its path to both selections");
	wfree(path);
	return 1;
}

static int save_history_entry(ClipHistoryEntry *original)
{
	char *user_domain, *global_domain;
	int result;

	user_domain = wdefaultspathfordomain("WindowMaker");
	global_domain = wglobaldefaultspathfordomain("WindowMaker");
	if (!user_domain || !global_domain) {
		fprintf(stderr, "%s: cannot resolve WindowMaker defaults domains\n", prog);
		wfree(user_domain);
		wfree(global_domain);
		return 0;
	}
	result = save_history_entry_with_domains(original, user_domain, global_domain, claim_selection);
	wfree(user_domain);
	wfree(global_domain);
	return result;
}

static int read_file_bounded(const char *path, unsigned char **data_out,
			     size_t *size_out)
{
	struct stat st;
	unsigned char *data;
	size_t size, off;
	ssize_t n;
	int fd;

	*data_out = NULL;
	*size_out = 0;

	if (stat(path, &st) < 0 || !S_ISREG(st.st_mode) || st.st_size < 0)
		return 0;
	if ((uintmax_t)st.st_size > (uintmax_t)CLIP_DEFAULT_MAX_BYTES)
		return 0;

	size = (size_t)st.st_size;
	data = wmalloc(size == 0 ? 1 : size);
	fd = open(path, O_RDONLY);
	if (fd < 0) {
		wfree(data);
		return 0;
	}

	off = 0;
	while (off < size) {
		n = read(fd, data + off, size - off);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			close(fd);
			wfree(data);
			return 0;
		}
		if (n == 0)
			break;
		off += (size_t)n;
	}
	close(fd);

	if (off != size) {
		wfree(data);
		return 0;
	}

	*data_out = data;
	*size_out = size;
	return 1;
}

static xcb_atom_t detect_image_target(const char *path,
				      const unsigned char *data, size_t size)
{
	const char *ext;
	static const unsigned char png_sig[8] = {
		0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'
	};

	if (size >= sizeof(png_sig) && memcmp(data, png_sig, sizeof(png_sig)) == 0)
		return atom_png;
	if (size >= 3 && data[0] == 0xff && data[1] == 0xd8 && data[2] == 0xff)
		return atom_jpeg;

	ext = strrchr(path, '.');
	if (!ext)
		return XCB_ATOM_NONE;
	if (strcasecmp(ext, ".png") == 0)
		return atom_png;
	if (strcasecmp(ext, ".jpg") == 0 || strcasecmp(ext, ".jpeg") == 0)
		return atom_jpeg;
	return XCB_ATOM_NONE;
}

static int publish_screenshot(const char *path)
{
	unsigned char *data = NULL;
	size_t size = 0;
	xcb_atom_t image_type;
	char *uri;

	debug_log("publishing screenshot: %s", path ? path : "");

	if (!path || !*path || !read_file_bounded(path, &data, &size)) {
		fprintf(stderr, "%s: cannot read screenshot '%s'\n",
			prog, path ? path : "");
		return 0;
	}

	image_type = detect_image_target(path, data, size);
	if (verbose) {
		char *type_name = debug_atom_name(image_type);
		debug_log("loaded screenshot: %zu bytes, image target=%s",
			  size, type_name);
		wfree(type_name);
	}
	if (image_type == XCB_ATOM_NONE) {
		wfree(data);
		data = NULL;
		size = 0;
	}
	if (size == 0) {
		fprintf(stderr, "%s: ignoring empty or unrecognized screenshot '%s'\n",
			prog, path ? path : "");
		wfree(data);
		return 0;
	}
	uri = file_uri_from_path(path);
	if (!uri) {
		fprintf(stderr, "%s: screenshot path is too long for a file URI\n", prog);
		wfree(data);
		return 0;
	}

	clear_buffer(&clipboard_buffer);
	clipboard_buffer.kind = CONTENT_SCREENSHOT;
	clipboard_buffer.data = data;
	clipboard_buffer.size = size;
	clipboard_buffer.type = image_type;
	clipboard_buffer.path = wstrdup(path);
	clipboard_buffer.uri = uri;

	history_add_from_buffer(&clipboard_buffer);

	return claim_selection(atom_clipboard, &clipboard_buffer,
			       XCB_TIME_CURRENT_TIME);
}

static char *screenshot_path_from_event(const char *body)
{
	WMPropList *pl, *key, *val;
	char *path = NULL;

	pl = WMCreatePropListFromDescription(body);
	if (!pl)
		return NULL;

	if (WMIsPLDictionary(pl)) {
		key = WMCreatePLString("path");
		val = WMGetFromPLDictionary(pl, key);
		WMReleasePropList(key);
		if (val && WMIsPLString(val))
			path = wstrdup(WMGetFromPLString(val));
	}

	WMReleasePropList(pl);
	return path;
}

static char *tick_payload_from_event(const char *body, bool *keyed)
{
	WMPropList *pl, *key, *val;
	char *payload = NULL;

	*keyed = false;
	pl = WMCreatePropListFromDescription(body);
	if (!pl)
		return NULL;

	if (WMIsPLDictionary(pl)) {
		key = WMCreatePLString("payload");
		val = WMGetFromPLDictionary(pl, key);
		WMReleasePropList(key);
		if (val && WMIsPLString(val))
			payload = wstrdup(WMGetFromPLString(val));
		key = WMCreatePLString("keyed");
		val = WMGetFromPLDictionary(pl, key);
		WMReleasePropList(key);
		if (val && WMIsPLString(val) &&
		    strcmp(WMGetFromPLString(val), "YES") == 0)
			*keyed = true;
	}

	WMReleasePropList(pl);
	return payload;
}

static int subscribe_events(int fd)
{
	const char *events[2];
	int n = 0;

	if (run_screenshots)
		events[n++] = "screenshot";
	if (history_enabled)
		events[n++] = "tick";

	if (n == 0)
		return 1;

	return wIPCSendStringArray(fd, WIPC_SUBSCRIBE, events, n) == 0;
}

static int connect_ipc(void)
{
	char *path;
	int fd;

	path = wIPCSocketPath(NULL);
	debug_log("connecting to IPC socket: %s", path);
	fd = wIPCConnect(path);
	if (fd < 0) {
		debug_log("IPC connect failed: %s", strerror(errno));
		wfree(path);
		return -1;
	}
	wfree(path);

	if (!subscribe_events(fd)) {
		debug_log("IPC subscription failed: %s", strerror(errno));
		close(fd);
		return -1;
	}
	debug_log("subscribed to IPC events (screenshots=%s, tick=%s)",
		  run_screenshots ? "yes" : "no",
		  history_enabled ? "yes" : "no");
	return fd;
}

/* opens the stability window; the backoff resets only if the session
 * survives IPC_STABLE_MS, inside ipc_note_failure() */
static void ipc_note_connect(long long now)
{
	ipc_stable_ms = now;
}

static long long ipc_note_failure(long long stable_ms,
				  long long *deadline_ms,
				  int *backoff_ms, long long now)
{
	if (stable_ms > 0 && now - stable_ms >= IPC_STABLE_MS) {
		*deadline_ms = now + IPC_GIVEUP_MS;
		*backoff_ms = IPC_RECONNECT_MIN_MS;
		return *backoff_ms;
	}
	if (*backoff_ms < IPC_RECONNECT_MAX_MS) {
		*backoff_ms *= 2;
		if (*backoff_ms > IPC_RECONNECT_MAX_MS)
			*backoff_ms = IPC_RECONNECT_MAX_MS;
	}
	if (now >= *deadline_ms)
		return -1;
	return *backoff_ms;
}

/* Exits in screenshot mode, otherwise re-arms the deadline. Returns
 * the delay or -1 to exit. */
static long long ipc_note_failure_policy(long long now)
{
	long long delay = ipc_note_failure(ipc_stable_ms,
					  &giveup_deadline_ms,
					  &ipc_backoff_ms, now);
	ipc_stable_ms = 0;
	if (delay >= 0)
		return delay;
	if (run_screenshots) {
		fprintf(stderr,
			"%s: no usable IPC socket after 10 min, giving up\n",
			prog);
		return -1;
	}
	fprintf(stderr,
		"%s: no usable IPC socket after 10 min, keeping clipboard alive\n",
		prog);
	giveup_deadline_ms = now + IPC_GIVEUP_MS;
	ipc_backoff_ms = IPC_RECONNECT_MAX_MS;
	return IPC_RECONNECT_MAX_MS;
}

static int handle_ipc_frame(int fd)
{
	uint32_t type, len;
	char *body, *path;

	if (wIPCRecv(fd, &type, &body, &len) < 0) {
		debug_log("IPC read failed: %s", strerror(errno));
		return 0;
	}

	if ((type & WIPC_EVENT_BIT) &&
	    ((type & ~WIPC_EVENT_BIT) == WIPC_EV_SCREENSHOT)) {
		path = screenshot_path_from_event(body);
		if (path) {
			debug_log("received screenshot IPC event: %s", path);
			publish_screenshot(path);
			wfree(path);
		} else {
			debug_log("received screenshot IPC event without a valid path");
		}
	} else if ((type & WIPC_EVENT_BIT) &&
		   ((type & ~WIPC_EVENT_BIT) == WIPC_EV_TICK)) {
		bool keyed = false;
		char *payload = tick_payload_from_event(body, &keyed);
		if (payload) {
			if (strcmp(payload, CLIP_POPUP_TICK) == 0) {
				debug_log("received clipboard popup tick%s",
					  keyed ? " (keyed)" : "");
				popup_tick_pending = 1;
				popup_tick_keyed = popup_tick_keyed || keyed;
			}
			wfree(payload);
		}
	}

	wfree(body);
	return 1;
}

static void intern_atoms(void)
{
	WXStaticAtomsInit(xc);

	atom_clipboard = wx_static_atoms[W_ATOM_CLIPBOARD];
	atom_targets = wx_static_atoms[W_ATOM_TARGETS];
	atom_incr = wx_static_atoms[W_ATOM_INCR];
	atom_utf8 = wx_static_atoms[W_ATOM_UTF8_STRING];
	atom_text = wx_static_atoms[W_ATOM_TEXT];
	atom_compound_text = wx_static_atoms[W_ATOM_COMPOUND_TEXT];
	atom_uri_list = wx_static_atoms[W_ATOM_TEXT_URI_LIST];

	/* wmclipd's own clipboard vocabulary, interned locally */
	atom_png = WXInternAtom(xc, "image/png");
	atom_jpeg = WXInternAtom(xc, "image/jpeg");
	atom_text_plain = WXInternAtom(xc, "text/plain");
	atom_text_plain_utf8 = WXInternAtom(xc, "text/plain;charset=utf-8");
	atom_wmclipd_property = WXInternAtom(xc, "WMCLIPD_SELECTION");
	atom_clipboard_manager = WXInternAtom(xc, "CLIPBOARD_MANAGER");
	atom_save_targets = WXInternAtom(xc, "SAVE_TARGETS");
	atom_target_sizes = WXInternAtom(xc, "TARGET_SIZES");
	atom_multiple = WXInternAtom(xc, "MULTIPLE");
	atom_delete = WXInternAtom(xc, "DELETE");
	atom_insert_property = WXInternAtom(xc, "INSERT_PROPERTY");
	atom_insert_selection = WXInternAtom(xc, "INSERT_SELECTION");
	atom_timestamp = WXInternAtom(xc, "TIMESTAMP");
	atom_manager_message = WXInternAtom(xc, "MANAGER");
	atom_null = WXInternAtom(xc, "NULL");
	atom_wmclipd_timestamp = WXInternAtom(xc, "WMCLIPD_TIMESTAMP");

	atom_primary = XCB_ATOM_PRIMARY;
}

static int init_x11(void)
{
	uint32_t mask;

	xc = xcconn_open(NULL, prog, 0, &screen_num);
	if (!xc)
		return 0;
	root_window = xcconn_root(xc, screen_num);

	intern_atoms();

	owner_window = xcb_generate_id(xc);
	xcb_create_window(xc, XCB_COPY_FROM_PARENT, owner_window, root_window,
			 -1, -1, 1, 1, 0, XCB_WINDOW_CLASS_COPY_FROM_PARENT,
			 XCB_COPY_FROM_PARENT, 0, NULL);
	mask = XCB_EVENT_MASK_PROPERTY_CHANGE;
	xcb_change_window_attributes(xc, owner_window, XCB_CW_EVENT_MASK,
				     &mask);
	xcb_flush(xc);
	debug_log("opened X display, owner window=0x%x",
		  (unsigned int)owner_window);
	return 1;
}

static void claim_manager_selection(void)
{
	xcb_timestamp_t ts;
	xcb_client_message_event_t ev;
	xcb_window_t root0;
	int claimed = 0;

	if (selection_owner(atom_clipboard_manager) != 0) {
		fprintf(stderr, "%s: CLIPBOARD_MANAGER is already owned, "
			"manager support disabled\n", prog);
		manager_owns = 0;
		return;
	}
	manager_window = xcb_generate_id(xc);
	xcb_create_window(xc, XCB_COPY_FROM_PARENT, manager_window,
			  root_window, -1, -1, 1, 1, 0,
			  XCB_WINDOW_CLASS_INPUT_ONLY,
			  XCB_COPY_FROM_PARENT, 0, NULL);
	xcb_flush(xc);
	if (!acquire_server_timestamp(-1, &ts)) {
		fprintf(stderr, "%s: cannot acquire a timestamp for "
			"CLIPBOARD_MANAGER, manager support disabled\n", prog);
		xcb_destroy_window(xc, manager_window);
		xcb_flush(xc);
		manager_window = 0;
		manager_owns = 0;
		return;
	}
	manager_claim_time = ts;
	xcb_grab_server(xc);
	xcb_flush(xc);
	if (selection_owner(atom_clipboard_manager) == 0) {
		xcb_set_selection_owner(xc, manager_window,
					atom_clipboard_manager,
					manager_claim_time);
		xcb_flush(xc);
		claimed = selection_owner(atom_clipboard_manager) ==
			  manager_window;
	}
	xcb_ungrab_server(xc);
	xcb_flush(xc);
	if (!claimed) {
		fprintf(stderr, "%s: failed to own CLIPBOARD_MANAGER, "
			"manager support disabled\n", prog);
		xcb_destroy_window(xc, manager_window);
		xcb_flush(xc);
		manager_window = 0;
		manager_owns = 0;
		return;
	}
	manager_owns = 1;
	root0 = xcconn_root(xc, 0);
	memset(&ev, 0, sizeof(ev));
	ev.response_type = XCB_CLIENT_MESSAGE;
	ev.format = 32;
	ev.window = root0;
	ev.type = atom_manager_message;
	ev.data.data32[0] = manager_claim_time;
	ev.data.data32[1] = atom_clipboard_manager;
	ev.data.data32[2] = manager_window;
	ev.data.data32[3] = 0;
	ev.data.data32[4] = 0;
	WXSendEvent32(xc, &ev, sizeof(ev), 0, root0,
		      XCB_EVENT_MASK_STRUCTURE_NOTIFY);
	xcb_flush(xc);
	debug_log("owning CLIPBOARD_MANAGER");
}

static int init_clipboard_monitor(void)
{
	xcb_xfixes_query_version_cookie_t vck;
	xcb_xfixes_query_version_reply_t *vrep;
	const xcb_query_extension_reply_t *ext;
	uint32_t mask;
	xcb_window_t clipboard_owner;
	xcb_window_t primary_owner;

	ext = xcb_get_extension_data(xc, &xcb_xfixes_id);
	if (!ext || !ext->present) {
		fprintf(stderr, "%s: XFixes extension is required for --clipboard\n", prog);
		return 0;
	}
	xfixes_first_event = ext->first_event;

	vck = xcb_xfixes_query_version(xc, XCB_XFIXES_MAJOR_VERSION,
				      XCB_XFIXES_MINOR_VERSION);
	vrep = xcb_xfixes_query_version_reply(xc, vck, NULL);
	if (!vrep) {
		fprintf(stderr, "%s: XFixes extension is required for --clipboard\n", prog);
		return 0;
	}
	free(vrep);

	mask = XCB_XFIXES_SELECTION_EVENT_MASK_SET_SELECTION_OWNER |
	       XCB_XFIXES_SELECTION_EVENT_MASK_SELECTION_WINDOW_DESTROY |
	       XCB_XFIXES_SELECTION_EVENT_MASK_SELECTION_CLIENT_CLOSE;

	xcb_xfixes_select_selection_input(xc, root_window, atom_clipboard, mask);
	xcb_xfixes_select_selection_input(xc, root_window, atom_primary, mask);

	claim_manager_selection();

	clipboard_owner = selection_owner(atom_clipboard);
	primary_owner = selection_owner(atom_primary);

	if (clipboard_owner != 0)
		capture_selection(atom_clipboard, &clipboard_buffer,
				  XCB_TIME_CURRENT_TIME, 1);
	if (primary_owner != 0 &&
	    capture_selection(atom_primary, &primary_buffer,
			      XCB_TIME_CURRENT_TIME, 0) &&
	    clipboard_owner == 0) {
		mirror_primary_to_clipboard(XCB_TIME_CURRENT_TIME,
					    "clipboard empty at startup", 1);
	}

	xcb_flush(xc);
	debug_log("monitoring CLIPBOARD and PRIMARY with XFixes");
	return 1;
}

/* Parse "30s", "10m", "2h", "1d" or "1h30m"; a bare number means
 * seconds and 0 disables. Returns 0 with the total in *out, or -1 on
 * malformed input or an out-of-range total. */
static int parse_ttl_duration(const char *arg, long long *out)
{
	static const struct {
		char unit;
		long long mult;
	} units[] = {
		{ 's', 1 }, { 'm', 60 }, { 'h', 3600 }, { 'd', 86400 },
	};
	const char *p = arg;
	long long total = 0;
	int segments = 0;

	if (!arg || !*arg)
		return -1;

	while (*p) {
		char *end;
		long long val, mult;
		size_t u;

		if (!isdigit((unsigned char)*p))
			return -1;
		errno = 0;
		val = strtoll(p, &end, 10);
		if (errno == ERANGE || val < 0)
			return -1;
		p = end;

		if (*p == '\0') {
			if (segments > 0)
				return -1;
			mult = 1;
		} else {
			mult = 0;
			for (u = 0; u < sizeof(units) / sizeof(units[0]); u++) {
				if (units[u].unit == *p) {
					mult = units[u].mult;
					break;
				}
			}
			if (mult == 0)
				return -1;
			p++;
		}

		if (val > CLIP_TTL_MAX_SECONDS)
			return -1;
		total += val * mult;
		if (total > CLIP_TTL_MAX_SECONDS)
			return -1;
		segments++;
	}

	if (total > 0 && total < CLIP_TTL_MIN_SECONDS)
		return -1;

	*out = total;
	return 0;
}

static int parse_args(int argc, char **argv)
{
	enum {
		OPT_CLIPBOARD = 256,
		OPT_SCREENSHOTS,
		OPT_HISTORY,
		OPT_HISTORY_FILE,
		OPT_TTL,
		OPT_PERSIST,
		OPT_DEBUG,
	};
	int ch;
	char *hend;
	long long hval;
	struct option longopts[] = {
		{ "clipboard",     no_argument,       NULL, OPT_CLIPBOARD },
		{ "screenshots",   no_argument,       NULL, OPT_SCREENSHOTS },
		{ "screenshot",    no_argument,       NULL, OPT_SCREENSHOTS },
		{ "history",       required_argument, NULL, OPT_HISTORY },
		{ "history-file",  required_argument, NULL, OPT_HISTORY_FILE },
		{ "ttl",           required_argument, NULL, OPT_TTL },
		{ "persist",       no_argument,       NULL, OPT_PERSIST },
		{ "debug",         no_argument,       NULL, OPT_DEBUG },
		{ "help",          no_argument,       NULL, 'h' },
		{ "version",       no_argument,       NULL, 'v' },
		{ NULL,            0,                 NULL, 0 }
	};

	while ((ch = getopt_long(argc, argv, "hv", longopts, NULL)) != -1) {
		switch (ch) {
		case OPT_CLIPBOARD:
			run_clipboard = 1;
			break;
		case OPT_SCREENSHOTS:
			run_screenshots = 1;
			break;
		case OPT_HISTORY:
			errno = 0;
			hval = strtoll(optarg, &hend, 10);
			if (*optarg == '\0' || *hend != '\0' ||
			    errno == ERANGE || hval < 0 || hval > INT_MAX) {
				fprintf(stderr,
					"%s: invalid --history count '%s'\n",
					prog, optarg);
				return -1;
			}
			history_capacity = (int)hval;
			if (history_capacity > CLIP_HISTORY_MAX_ENTRIES) {
				fprintf(stderr,
					"%s: --history %d exceeds the persist limit of %d; clamping\n",
					prog, history_capacity, CLIP_HISTORY_MAX_ENTRIES);
				history_capacity = CLIP_HISTORY_MAX_ENTRIES;
			}
			break;
		case OPT_HISTORY_FILE:
			history_file_override = optarg;
			persist_enabled = 1;
			break;
		case OPT_PERSIST:
			persist_enabled = 1;
			break;
		case OPT_TTL:
			if (parse_ttl_duration(optarg, &ttl_seconds) < 0) {
				fprintf(stderr,
					"%s: invalid --ttl duration '%s' (use e.g. 30s, 10m, 2h, 365d; minimum 5s, maximum 365d)\n",
					prog, optarg);
				return -1;
			}
			break;
		case OPT_DEBUG:
			verbose = 1;
			break;
		case 'h':
			usage(stdout);
			return 1;
		case 'v':
			printf("wmclipd version %s\n", VERSION);
			return 1;
		default:
			usage(stderr);
			return -1;
		}
	}

	if (!run_clipboard && !run_screenshots) {
		usage(stderr);
		return -1;
	}
	history_enabled = history_capacity > 0;
	return 0;
}

/* --- Clipboard popup -------------------------------------------------- */

static int popup_clicked_row = -1;
/* popup_w/popup_h are logical WINGs units; popup_dev_w/popup_dev_h are
 * the device pixels the realized window will occupy on the root window */
static int popup_x, popup_y, popup_w, popup_h, popup_dev_w, popup_dev_h;
/* placement anchor and clamp area, snapshotted when the popup opens so
 * history refreshes cannot move it while it is on screen */
static int popup_anchor_x, popup_anchor_y;
static bool popup_anchor_on_focus;
static int popup_focus_x, popup_focus_y, popup_focus_w, popup_focus_h;
static int popup_clamp_x, popup_clamp_y, popup_clamp_w, popup_clamp_h;

static const char *entry_type_label(xcb_atom_t type)
{
	if (type == atom_png)
		return "image/png";
	if (type == atom_jpeg)
		return "image/jpeg";
	if (type == atom_utf8)
		return "UTF8 text";
	if (type == XCB_ATOM_STRING)
		return "text";
	if (type == atom_text || type == atom_compound_text)
		return "text";
	if (type == atom_text_plain || type == atom_text_plain_utf8)
		return "text/plain";
	return "data";
}

static void popup_list_action(WMWidget *w, void *data)
{
	(void)data;
	popup_clicked_row = WMGetListSelectedItemRow((WMList *)w);
}

static WMPixmap *load_thumbnail(ClipHistoryEntry *e)
{
	WMPixmap *pix;
	RContext *rctx;
	RImage *img, *scaled;
	int icon;

	if (!popup_thumbs)
		popup_thumbs = WMCreateHashTable(WMIntHashCallbacks);

	pix = WMHashGet(popup_thumbs, (void *)(intptr_t)e);
	if (pix)
		return pix;

	if (!is_image_atom(e->type))
		return NULL;

	rctx = WMScreenRContext(popup_wscr);
	if (!rctx)
		return NULL;

	if (e->image_path) {
		img = RLoadImage(rctx, e->image_path, 0);
	} else if (e->data && e->size > 0) {
		char tmppath[] = "/tmp/wmclipd-thumb-XXXXXX";
		int fd = mkstemp(tmppath);
		if (fd < 0)
			return NULL;
		if (write(fd, e->data, e->size) != (ssize_t)e->size) {
			close(fd);
			unlink(tmppath);
			return NULL;
		}
		close(fd);
		img = RLoadImage(rctx, tmppath, 0);
		unlink(tmppath);
	} else {
		return NULL;
	}

	if (!img)
		return NULL;

	e->width = img->width;
	e->height = img->height;

	icon = popup_icon_size;
	if (img->width > icon || img->height > icon) {
		int nw, nh;
		if (img->width >= img->height) {
			nw = icon;
			nh = (icon * img->height + img->width / 2) / img->width;
		} else {
			nh = icon;
			nw = (icon * img->width + img->height / 2) / img->height;
		}
		if (nw < 1) nw = 1;
		if (nh < 1) nh = 1;
		scaled = RSmoothScaleImage(img, nw, nh);
		RReleaseImage(img);
		if (!scaled)
			return NULL;
		img = scaled;
	}

	pix = WMCreatePixmapFromRImage(popup_wscr, img, 128);
	RReleaseImage(img);
	if (pix)
		WMHashInsert(popup_thumbs, (void *)(intptr_t)e, pix);
	return pix;
}

static void draw_history_entry(WMList *lPtr, int index, xcb_drawable_t d,
			       char *text, int state, WMRect *rect)
{
	WMListItem *item;
	ClipHistoryEntry *e;
	WMColor *back;
	char detail[64];
	char capbuf[256];
	char tbuf[16];
	char sbuf[32];
	struct tm tm_now, tm_entry;
	time_t now_time;
	const char *label;
	int tx, fh, ix, iy;
	int tm_ok;
	WMPixmap *thumb;
	WMSize isz;

	(void)text;
	item = WMGetListItem(lPtr, index);
	if (!item || !item->clientData)
		return;
	e = (ClipHistoryEntry *)item->clientData;

	back = (state & WLDSSelected) ? popup_sel_color : popup_bg_color;
	WMPaintColorSwatch(back, d, rect->pos.x, rect->pos.y,
			   rect->size.width, rect->size.height);

	ix = rect->pos.x + 2;

	thumb = load_thumbnail(e);
	if (thumb) {
		isz = WMGetPixmapSize(thumb);
		iy = rect->pos.y + (popup_item_h - isz.height) / 2;
		WMDrawPixmap(thumb, d, ix + (popup_icon_size - isz.width) / 2, iy);
	}

	tx = ix + popup_icon_size + 4;
	int text_x = tx;

	if (e->kind == CONTENT_SCREENSHOT && e->image_path) {
		const char *base = strrchr(e->image_path, '/');
		const char *fname = base ? base + 1 : e->image_path;
		if (is_image_atom(e->type) && e->width > 0)
			snprintf(capbuf, sizeof(capbuf), "%s  %d\xc3\x97%d",
				 fname, e->width, e->height);
		else
			snprintf(capbuf, sizeof(capbuf), "%s", fname);
		label = capbuf;
	} else if (is_image_atom(e->type) && e->width > 0) {
		snprintf(capbuf, sizeof(capbuf), "%d\xc3\x97%d",
			 e->width, e->height);
		label = capbuf;
	} else if (e->text_preview) {
		label = e->text_preview;
	} else {
		label = entry_type_label(e->type);
	}

	fh = WMFontHeight(popup_bold_font);
	WMDrawString(popup_wscr, d, WMBlackColor(popup_wscr), popup_bold_font,
		     tx, rect->pos.y + 2, label, strlen(label));
	tx += WMWidthOfString(popup_bold_font, label, strlen(label));

	if (e->pinned) {
		tx += 4;
		WMDrawString(popup_wscr, d, WMBlackColor(popup_wscr),
			     popup_bold_font, tx, rect->pos.y + 2,
			     CLIP_POPUP_PIN_CHAR, CLIP_POPUP_PIN_LEN);
	}

	if (e->size >= 1024 * 1024) {
		snprintf(sbuf, sizeof(sbuf), "%.1f MiB",
			 (double)e->size / (1024 * 1024));
	} else if (e->size >= 1024) {
		snprintf(sbuf, sizeof(sbuf), "%.1f KiB",
			 (double)e->size / 1024);
	} else {
		snprintf(sbuf, sizeof(sbuf), "%zu B", e->size);
	}

	now_time = time(NULL);
	tm_ok = localtime_r(&now_time, &tm_now) != NULL &&
		localtime_r(&e->wall_time, &tm_entry) != NULL;
	if (tm_ok && (tm_now.tm_year != tm_entry.tm_year ||
		      tm_now.tm_yday != tm_entry.tm_yday))
		strftime(tbuf, sizeof(tbuf), "%a %d %H:%M", &tm_entry);
	else if (tm_ok)
		strftime(tbuf, sizeof(tbuf), "%H:%M", &tm_entry);
	else
		tbuf[0] = '\0';

	snprintf(detail, sizeof(detail), "%s  %s  %s",
		 entry_type_label(e->type), sbuf, tbuf);
	WMDrawString(popup_wscr, d, popup_dim_color, popup_norm_font,
		     text_x, rect->pos.y + 2 + fh, detail, strlen(detail));
}

static void get_work_area(int *ax, int *ay, int *aw, int *ah)
{
	xcb_atom_t net_workarea = wx_static_atoms[W_ATOM_NET_WORKAREA];
	xcb_atom_t net_current_desktop = wx_static_atoms[W_ATOM_NET_CURRENT_DESKTOP];
	uint32_t desktop = 0;
	size_t count;
	uint32_t *areas;

	*ax = 0;
	*ay = 0;
	*aw = (int)wXDisplayWidth(xc, screen_num);
	*ah = (int)wXDisplayHeight(xc, screen_num);

	if (net_workarea == XCB_NONE)
		return;

	if (net_current_desktop != XCB_NONE)
		WXGetCardinal(xc, root_window, net_current_desktop, &desktop);

	areas = WXGetCardinalList(xc, root_window, net_workarea,
				  1024, &count);
	if (areas && ((uint64_t)desktop + 1) * 4 <= count) {
		*ax = (int)areas[desktop * 4];
		*ay = (int)areas[desktop * 4 + 1];
		*aw = (int)areas[desktop * 4 + 2];
		*ah = (int)areas[desktop * 4 + 3];
	}
	wfree(areas);
}

static bool rect_intersect(int ax, int ay, int aw, int ah,
			   int bx, int by, int bw, int bh,
			   int *x, int *y, int *w, int *h)
{
	int x1 = ax > bx ? ax : bx;
	int y1 = ay > by ? ay : by;
	int x2a = ax + aw, y2a = ay + ah;
	int x2b = bx + bw, y2b = by + bh;
	int x2 = x2a < x2b ? x2a : x2b;
	int y2 = y2a < y2b ? y2a : y2b;

	if (x2 <= x1 || y2 <= y1)
		return false;
	*x = x1;
	*y = y1;
	*w = x2 - x1;
	*h = y2 - y1;
	return true;
}

static void snapshot_popup_anchor(xcb_window_t focus_win)
{
	ClipHead heads[CLIP_MAX_HEADS];
	int nheads, hi_focus = -1, hi_pointer = -1, hi = -1;
	int fx = 0, fy = 0, fw = 0, fh = 0;
	int px = 0, py = 0, ax, ay, aw, ah;
	bool have_focus, have_pointer;

	get_work_area(&ax, &ay, &aw, &ah);
	nheads = clipQueryHeads(xc, root_window, heads, CLIP_MAX_HEADS);

	have_focus = clipWindowRootRect(xc, root_window, focus_win,
					&fx, &fy, &fw, &fh);
	if (have_focus)
		hi_focus = clipHeadForRect(heads, nheads, fx, fy, fw, fh);

	have_pointer = wXQueryPointer(xc, root_window, NULL, NULL,
				      &px, &py, NULL, NULL, NULL);
	if (!have_pointer) {
		px = ax + aw / 2;
		py = ay + ah / 2;
	}
	hi_pointer = clipHeadForRect(heads, nheads, px, py, 1, 1);

	debug_log("popup anchor: focus %s 0x%x rect %d,%d %dx%d head %d, "
		  "pointer %d,%d head %d, heads %d",
		  have_focus ? "yes" : "no", (unsigned int)focus_win,
		  fx, fy, fw, fh, hi_focus, px, py, hi_pointer, nheads);

	popup_anchor_on_focus = wpickpopupanchor(have_focus, fx, fy, fw, fh,
						 px, py, &popup_anchor_x,
						 &popup_anchor_y);
	popup_focus_x = fx;
	popup_focus_y = fy;
	popup_focus_w = fw;
	popup_focus_h = fh;

	if (popup_anchor_on_focus && hi_focus >= 0)
		hi = hi_focus;
	else if (!popup_anchor_on_focus && hi_pointer >= 0)
		hi = hi_pointer;

	if (hi < 0 || !rect_intersect(heads[hi].x, heads[hi].y,
				      heads[hi].w, heads[hi].h,
				      ax, ay, aw, ah,
				      &popup_clamp_x, &popup_clamp_y,
				      &popup_clamp_w, &popup_clamp_h)) {
		popup_clamp_x = ax;
		popup_clamp_y = ay;
		popup_clamp_w = aw;
		popup_clamp_h = ah;
	}
}

static void place_popup(int rows)
{
	int ax = popup_clamp_x, ay = popup_clamp_y;
	int aw = popup_clamp_w, ah = popup_clamp_h;
	double scale = WMScreenUIScale(popup_wscr);
	int lav = (int)(aw / scale), hav = (int)(ah / scale);

	if (lav < 1)
		lav = 1;
	if (hav < 1)
		hav = 1;

	popup_w = lav * 40 / 100;
	if (popup_w > 400)
		popup_w = 400;
	if (popup_w < 200)
		popup_w = 200;
	if (popup_w > lav)
		popup_w = lav;

	popup_h = rows * popup_item_h + 4;
	if (popup_h > hav)
		popup_h = hav;

	popup_dev_w = (int)(popup_w * scale + 0.5);
	popup_dev_h = (int)(popup_h * scale + 0.5);

	if (popup_anchor_on_focus) {
		wplacepopupnearrect(popup_focus_x, popup_focus_y,
				    popup_focus_w, popup_focus_h,
				    popup_dev_w, popup_dev_h,
				    ax, ay, aw, ah, &popup_x, &popup_y);
	} else {
		popup_x = popup_anchor_x - popup_dev_w / 2;
		popup_y = popup_anchor_y - (int)(popup_item_h * scale + 0.5) / 2;
	}

	if (popup_x + popup_dev_w > ax + aw)
		popup_x = ax + aw - popup_dev_w;
	if (popup_x < ax)
		popup_x = ax;
	if (popup_y + popup_dev_h > ay + ah)
		popup_y = ay + ah - popup_dev_h;
	if (popup_y < ay)
		popup_y = ay;

	debug_log("popup placed at %d,%d %dx%d (logical %dx%d) anchor=%s",
		  popup_x, popup_y, popup_dev_w, popup_dev_h,
		  popup_w, popup_h,
		  popup_anchor_on_focus ? "focus" : "pointer");
}

static void refresh_popup_list(void)
{
	int i, rows;

	WMClearList(popup_list);
	rows = history.count;
	if (rows > 20)
		rows = 20;
	for (i = 0; i < rows; i++) {
		WMListItem *it = WMInsertListItem(popup_list, -1, "");
		it->clientData = history.entries[i];
	}
	place_popup(rows);
	WMResizeWidget(popup_win, popup_w, popup_h);
	WMResizeWidget(popup_list, popup_w, popup_h);
	WMMoveWidget(popup_win, popup_x, popup_y);
	WMSelectListItem(popup_list, 0);
	WMSetListPosition(popup_list, 0);
}

static void refresh_popup_list_keep_selection(void)
{
	WMListItem *sel = WMGetListSelectedItem(popup_list);
	ClipHistoryEntry *keep = sel ? sel->clientData : NULL;
	int i, rows;

	refresh_popup_list();
	if (!keep)
		return;
	rows = WMGetListNumberOfRows(popup_list);
	for (i = 0; i < rows; i++) {
		WMListItem *it = WMGetListItem(popup_list, i);

		if (it->clientData == keep) {
			WMSelectListItem(popup_list, i);
			WMSetListPosition(popup_list, i);
			break;
		}
	}
}

static void hide_popup(void)
{
	if (popup_mapped) {
		WMUnmapWidget(popup_win);
		wXFlush(xc);
		popup_mapped = 0;
	}
}

static void copy_entry_to_buffer(const ClipHistoryEntry *e, ClipBuffer *buf)
{
	clear_buffer(buf);
	buf->kind = e->kind;
	buf->type = e->type;
	buf->size = e->size;
	if (e->data && e->size > 0) {
		buf->data = wmalloc(e->size);
		memcpy(buf->data, e->data, e->size);
	}
	if (e->image_path)
		buf->path = wstrdup(e->image_path);
	if (e->uri)
		buf->uri = wstrdup(e->uri);
}

static void activate_entry(int row, xcb_timestamp_t ts)
{
	ClipHistoryEntry *e;

	if (row < 0 || row >= history.count)
		return;
	e = history.entries[row];
	copy_entry_to_buffer(e, &clipboard_buffer);
	/* wXSetSelectionOwner is a one-way xcb request, so the trailing
	 * wXFlush below pushes it out immediately (the old Xlib call
	 * flushed through the shared socket in one go). Claim both
	 * CLIPBOARD and PRIMARY for text entries so that terminals
	 * which paste from either selection on Shift+Insert receive
	 * the activated content. */
	wXSetSelectionOwner(xc, atom_clipboard, owner_window, ts);
	if (is_text_atom(e->type)) {
		copy_entry_to_buffer(e, &primary_buffer);
		wXSetSelectionOwner(xc, atom_primary, owner_window, ts);
		primary_buffer.owns = 1;
	}
	wXFlush(xc);
	clipboard_buffer.owns = 1;
	debug_log("activated history entry %d", row);
}

static void release_popup_thumbnails(void)
{
	WMHashEnumerator e;
	WMPixmap *pix;

	if (!popup_thumbs)
		return;
	e = WMEnumerateHashTable(popup_thumbs);
	while ((pix = WMNextHashEnumeratorItem(&e)) != NULL)
		WMReleasePixmap(pix);
	WMFreeHashTable(popup_thumbs);
	popup_thumbs = NULL;
}

static void destroy_popup(void)
{
	if (!popup_wscr)
		return;

	release_popup_thumbnails();
	if (popup_bold_font) {
		WMReleaseFont(popup_bold_font);
		popup_bold_font = NULL;
	}
	if (popup_norm_font) {
		WMReleaseFont(popup_norm_font);
		popup_norm_font = NULL;
	}
	WMShutdownScreen(popup_wscr);
	popup_wscr = NULL;
	popup_win = NULL;
	popup_list = NULL;
	popup_mapped = 0;
	popup_clicked_row = -1;
}

static void ensure_popup(void)
{
	uint32_t attr[2];
	int wmScaleW, wmScaleH;
	static int app_inited = 0;
	double applied, configured;

	if (popup_wscr) {
		applied = WMScreenUIScale(popup_wscr);
		configured = WMScreenPeekUIScale(popup_wscr);
		if ((applied - configured) * (applied - configured) <= 0.0001)
			return;
		debug_log("UI scale changed (%.2f -> %.2f), rebuilding popup",
			  applied, configured);
		destroy_popup();
	}

	if (!app_inited) {
		int ac = 1;
		char *av = (char *)"wmclipd";
		WMInitializeApplication("wmclipd", &ac, &av);
		app_inited = 1;
	}

	popup_wscr = WMCreateScreen(xc, screen_num);
	if (!popup_wscr) {
		debug_log("cannot create WINGs screen for popup");
		return;
	}

	WMGetScaleBaseFromSystemFont(popup_wscr, &wmScaleW, &wmScaleH);
	(void)wmScaleW;
	popup_bold_font = WMCreateFont(popup_wscr, "Sans:pixelsize=12:weight=bold");
	if (!popup_bold_font)
		popup_bold_font = WMBoldSystemFontOfSize(popup_wscr, 12);
	popup_norm_font = WMCreateFont(popup_wscr, "Sans:pixelsize=11");
	if (!popup_norm_font)
		popup_norm_font = WMSystemFontOfSize(popup_wscr, 11);
	popup_dim_color = WMDarkGrayColor(popup_wscr);
	popup_sel_color = W_SelectedBackColor(popup_wscr);
	popup_bg_color = WMGrayColor(popup_wscr);
	popup_item_h = WMFontHeight(popup_bold_font) +
		       WMFontHeight(popup_norm_font) + 6;
	popup_icon_size = popup_item_h - 4;

	popup_win = WMCreateWindowWithStyle(popup_wscr, "clipPopup",
					    WMBorderlessWindowMask);
	WMSetWindowLevel(popup_win, WMPopUpMenuWindowLevel);
	WMResizeWidget(popup_win, 100, popup_item_h);

	popup_list = WMCreateList(popup_win);
	WMHangData(popup_list, NULL);
	WMSetListAllowEmptySelection(popup_list, false);
	WMSetListUserDrawItemHeight(popup_list, (unsigned short)popup_item_h);
	WMSetListUserDrawProc(popup_list, draw_history_entry);
	WMSetListAction(popup_list, popup_list_action, NULL);
	WMMoveWidget(popup_list, 0, 0);

	WMMapSubwidgets(popup_win);
	WMRealizeWidget(popup_win);

	/* ascending CW_ bit order: override_redirect (bit 9), save_under
	 * (bit 10) */
	attr[0] = 1;	/* override_redirect */
	attr[1] = 1;	/* save_under */
	xcb_change_window_attributes(xc, WMWidgetXID(popup_win),
				     XCB_CW_OVERRIDE_REDIRECT | XCB_CW_SAVE_UNDER,
				     attr);
}

static int query_modifier_state(int *down)
{
	char keys[32];
	unsigned int i;
	xcb_query_keymap_cookie_t kck;
	xcb_query_keymap_reply_t *krep;
	static const xkb_keysym_t mods[] = {
		XKB_KEY_Super_L, XKB_KEY_Super_R,
		XKB_KEY_Alt_L, XKB_KEY_Alt_R,
		XKB_KEY_Control_L, XKB_KEY_Control_R,
		XKB_KEY_Shift_L, XKB_KEY_Shift_R,
		XKB_KEY_Meta_L, XKB_KEY_Meta_R,
	};

	kck = xcb_query_keymap(xc);
	krep = xcb_query_keymap_reply(xc, kck, NULL);
	if (!krep)
		return 0;
	*down = 0;
	memcpy(keys, krep->keys, sizeof(keys));
	free(krep);

	for (i = 0; i < sizeof(mods) / sizeof(mods[0]); i++) {
		xcb_keycode_t code = W_KeysymToKeycode(popup_wscr, mods[i]);
		if (code > 0 && (keys[code >> 3] & (1 << (code & 7)))) {
			*down = 1;
			break;
		}
	}
	return 1;
}

static int modifier_is_down(void)
{
	int down;

	return query_modifier_state(&down) && down;
}

static void drain_popup_ipc(void)
{
	struct pollfd pfd;
	int rc;

	if (popup_ipc_fd < 0)
		return;
	pfd.fd = popup_ipc_fd;
	pfd.events = POLLIN;
	while ((rc = poll(&pfd, 1, 0)) > 0) {
		if ((pfd.revents & POLLIN) && handle_ipc_frame(popup_ipc_fd)) {
			pfd.revents = 0;
			continue;
		}
		if (pfd.revents & (POLLIN | POLLERR | POLLHUP | POLLNVAL)) {
			long long drop_now = clip_monotonic_ms(), delay;

			debug_log("IPC disconnected during popup drain");
			close(popup_ipc_fd);
			popup_ipc_fd = -1;
			delay = ipc_note_failure_policy(drop_now);
			if (delay < 0)
				running = 0;
			else
				next_ipc_connect = drop_now + delay;
		}
		return;
	}
	if (rc < 0 && errno != EINTR)
		fprintf(stderr, "%s: popup IPC poll failed: %s\n", prog, strerror(errno));
}

static void service_popup_tick(void)
{
	bool keyed = popup_tick_keyed;

	if (!popup_tick_pending || popup_active)
		return;
	popup_tick_pending = 0;
	popup_tick_keyed = false;
	/* a keyed tick with the modifier already up right after a keyed
	 * popup closed is an auto-repeat echo of the same gesture */
	if (keyed && popup_wscr && popup_last_close_ms &&
	    clip_monotonic_ms() - popup_last_close_ms < 400 &&
	    !modifier_is_down()) {
		debug_log("dropped repeat echo of a committed popup tick");
		return;
	}
	show_clipboard_popup(keyed);
}

static int xtest_available = -1;

static int have_xtest(void)
{
	xcb_test_get_version_cookie_t vck;
	xcb_test_get_version_reply_t *vrep;
	const xcb_query_extension_reply_t *ext;

	if (xtest_available >= 0)
		return xtest_available;
	ext = xcb_get_extension_data(xc, &xcb_test_id);
	if (!ext || !ext->present)
		xtest_available = 0;
	else {
		vck = xcb_test_get_version(xc, XCB_TEST_MAJOR_VERSION,
					   XCB_TEST_MINOR_VERSION);
		vrep = xcb_test_get_version_reply(xc, vck, NULL);
		xtest_available = vrep ? 1 : 0;
		free(vrep);
	}
	debug_log("XTest extension: %s", xtest_available ? "yes" : "no");
	return xtest_available;
}

typedef enum {
	PASTE_SYNTHETIC_FAILED = -3,
	PASTE_MISSING_KEY = -2,
	PASTE_XTEST_FAILED = -1,
	PASTE_XTEST = 1,
	PASTE_SYNTHETIC = 2
} PasteResult;

static int checked_request(xcb_void_cookie_t cookie)
{
	xcb_generic_error_t *error = xcb_request_check(xc, cookie);
	int ok = !error && !xcb_connection_has_error(xc);

	free(error);
	return ok;
}

static PasteResult send_paste_key(xcb_window_t target, xcb_keycode_t key,
				  unsigned int modifiers)
{
	xcb_keycode_t shift, ctrl;
	int ok, key_sent;
	union {
		xcb_key_press_event_t k;
		char buf[32];
	} kev;

	shift = modifiers & XCB_MOD_MASK_SHIFT ?
		W_KeysymToKeycode(popup_wscr, XKB_KEY_Shift_L) : 0;
	ctrl = modifiers & XCB_MOD_MASK_CONTROL ?
		W_KeysymToKeycode(popup_wscr, XKB_KEY_Control_L) : 0;
	if (!key || ((modifiers & XCB_MOD_MASK_SHIFT) && !shift) ||
	    ((modifiers & XCB_MOD_MASK_CONTROL) && !ctrl))
		return PASTE_MISSING_KEY;
	ok = 1;
	if (have_xtest()) {
		key_sent = 0;
		if (shift)
			ok &= checked_request(xcb_test_fake_input_checked(xc, XCB_KEY_PRESS, shift,
									 XCB_CURRENT_TIME, 0, 0, 0, 0));
		if (ctrl)
			ok &= checked_request(xcb_test_fake_input_checked(xc, XCB_KEY_PRESS, ctrl,
									 XCB_CURRENT_TIME, 0, 0, 0, 0));
		if (ok) {
			key_sent = 1;
			ok &= checked_request(xcb_test_fake_input_checked(xc, XCB_KEY_PRESS, key,
									 XCB_CURRENT_TIME, 0, 0, 0, 0));
		}
		if (key_sent)
			ok &= checked_request(xcb_test_fake_input_checked(xc, XCB_KEY_RELEASE, key,
									 XCB_CURRENT_TIME, 0, 0, 0, 0));
		if (ctrl)
			ok &= checked_request(xcb_test_fake_input_checked(xc, XCB_KEY_RELEASE, ctrl,
									 XCB_CURRENT_TIME, 0, 0, 0, 0));
		if (shift)
			ok &= checked_request(xcb_test_fake_input_checked(xc, XCB_KEY_RELEASE, shift,
									 XCB_CURRENT_TIME, 0, 0, 0, 0));
		return ok ? PASTE_XTEST : PASTE_XTEST_FAILED;
	}
	memset(&kev, 0, sizeof(kev));
	kev.k.response_type = XCB_KEY_PRESS;
	kev.k.event = target;
	kev.k.root = root_window;
	kev.k.time = XCB_CURRENT_TIME;
	kev.k.detail = key;
	kev.k.state = modifiers;
	ok &= checked_request(xcb_send_event_checked(xc, 1, target, XCB_EVENT_MASK_KEY_PRESS,
						     kev.buf));
	kev.k.response_type = XCB_KEY_RELEASE;
	ok &= checked_request(xcb_send_event_checked(xc, 1, target, XCB_EVENT_MASK_KEY_RELEASE,
						     kev.buf));
	return ok ? PASTE_SYNTHETIC : PASTE_SYNTHETIC_FAILED;
}

static void cancel_pending_base64_paste(const char *reason)
{
	if (!pending_base64_paste.active)
		return;
	fprintf(stderr, "%s: Base64 paste cancelled: %s\n", prog, reason);
	pending_base64_paste.active = 0;
}

static int pending_base64_ownership_intact(void)
{
	return clipboard_generation == pending_base64_paste.clipboard_generation &&
	       primary_generation == pending_base64_paste.primary_generation &&
	       clipboard_buffer.owns && primary_buffer.owns &&
	       selection_owner(atom_clipboard) == owner_window &&
	       selection_owner(atom_primary) == owner_window;
}

static void service_pending_base64_paste(void)
{
	xcb_get_input_focus_reply_t *focus;
	xcb_get_window_attributes_reply_t *attrs;
	xcb_window_t target;
	xcb_keycode_t key;
	PasteResult result;
	int down;

	if (!pending_base64_paste.active)
		return;
	target = pending_base64_paste.target;
	if (target == XCB_NONE || target == XCB_INPUT_FOCUS_POINTER_ROOT ||
	    target == root_window || target == WMWidgetXID(popup_win)) {
		cancel_pending_base64_paste("no usable focus target");
		return;
	}
	if (!pending_base64_ownership_intact()) {
		cancel_pending_base64_paste("generated selection ownership was lost");
		return;
	}
	if (!query_modifier_state(&down)) {
		cancel_pending_base64_paste("cannot query modifier state");
		return;
	}
	if (down)
		return;
	attrs = xcb_get_window_attributes_reply(xc, xcb_get_window_attributes(xc, target), NULL);
	if (!attrs) {
		cancel_pending_base64_paste("focus target no longer exists");
		return;
	}
	free(attrs);
	if (!checked_request(xcb_set_input_focus_checked(xc, XCB_INPUT_FOCUS_POINTER_ROOT,
							 target, XCB_CURRENT_TIME))) {
		cancel_pending_base64_paste("cannot focus target");
		return;
	}
	if (!pending_base64_ownership_intact()) {
		cancel_pending_base64_paste("generated selection ownership was lost");
		return;
	}
	focus = xcb_get_input_focus_reply(xc, xcb_get_input_focus(xc), NULL);
	if (!focus || focus->focus != target) {
		free(focus);
		cancel_pending_base64_paste("cannot focus target");
		return;
	}
	free(focus);
	key = W_KeysymToKeycode(popup_wscr, XKB_KEY_Insert);
	result = send_paste_key(target, key, XCB_MOD_MASK_SHIFT);
	pending_base64_paste.active = 0;
	if (result == PASTE_MISSING_KEY)
		fprintf(stderr, "%s: Base64 paste failed: missing Shift or Insert keycode\n", prog);
	else if (result == PASTE_XTEST_FAILED)
		fprintf(stderr, "%s: Base64 paste failed: XTest key event submission failed\n", prog);
	else if (result == PASTE_SYNTHETIC_FAILED)
		fprintf(stderr, "%s: Base64 paste failed: synthetic key event submission failed\n", prog);
	else
		debug_log("submitted Base64 Shift+Insert via %s to 0x%x",
			  result == PASTE_XTEST ? "XTest" : "synthetic events",
			  (unsigned int)target);
}

static void show_clipboard_popup(bool keyed)
{
	xcb_keycode_t vKey, upKey, downKey, homeKey, endKey, pgupKey, pgdnKey;
	xcb_keycode_t returnKey, escapeKey, shiftLKey, shiftRKey;
	xcb_keycode_t jKey, kKey, pKey, bKey, sKey, delKey;
	bool done = false, esc_cancel = false, commit = false;
	bool base64_published = false;
	bool release_commits, chord_handoff, grab_failed;
	int commit_row = -1;
	int i;
	int row, nrows;
	int rx, ry;
	long long last_mod_check = 0;
	xcb_timestamp_t commit_ts = XCB_CURRENT_TIME;
	struct pollfd fds[2];
	xcb_generic_event_t *ev = NULL;
	xcb_window_t focus_save = XCB_NONE;
	xcb_window_t focus_target = XCB_NONE;
	xcb_get_input_focus_cookie_t fck;
	xcb_get_input_focus_reply_t *frep;
	WMListItem *selected_item;
	PasteResult paste_result;

	if (popup_active)
		return;
	cancel_pending_base64_paste("another popup was opened");
	if (!history_enabled || history.count == 0) {
		debug_log("popup requested but history is empty");
		return;
	}

	popup_active = 1;
	ensure_popup();
	if (!popup_wscr) {
		popup_active = 0;
		drain_pending_work();
		return;
	}

	/* Save the currently focused window so we can send a Ctrl+V
	 * paste keystroke to it after committing the selection, and so
	 * the popup anchors to the window the user is typing in. */
	fck = xcb_get_input_focus(xc);
	frep = xcb_get_input_focus_reply(xc, fck, NULL);
	if (frep) {
		focus_save = frep->focus;
		free(frep);
	}
	focus_target = focus_save;
	snapshot_popup_anchor(focus_save);

	refresh_popup_list();
	WMMapWidget(popup_win);
	wXRaiseWindow(xc, WMWidgetXID(popup_win));
	wXFlush(xc);
	popup_mapped = 1;
	debug_log("popup window 0x%x", (unsigned int)WMWidgetXID(popup_win));

	vKey = W_KeysymToKeycode(popup_wscr, XKB_KEY_v);
	upKey = W_KeysymToKeycode(popup_wscr, XKB_KEY_Up);
	downKey = W_KeysymToKeycode(popup_wscr, XKB_KEY_Down);
	homeKey = W_KeysymToKeycode(popup_wscr, XKB_KEY_Home);
	endKey = W_KeysymToKeycode(popup_wscr, XKB_KEY_End);
	pgupKey = W_KeysymToKeycode(popup_wscr, XKB_KEY_Prior);
	pgdnKey = W_KeysymToKeycode(popup_wscr, XKB_KEY_Next);
	returnKey = W_KeysymToKeycode(popup_wscr, XKB_KEY_Return);
	escapeKey = W_KeysymToKeycode(popup_wscr, XKB_KEY_Escape);
	shiftLKey = W_KeysymToKeycode(popup_wscr, XKB_KEY_Shift_L);
	shiftRKey = W_KeysymToKeycode(popup_wscr, XKB_KEY_Shift_R);
	jKey = W_KeysymToKeycode(popup_wscr, XKB_KEY_j);
	kKey = W_KeysymToKeycode(popup_wscr, XKB_KEY_k);
	pKey = W_KeysymToKeycode(popup_wscr, XKB_KEY_p);
	bKey = W_KeysymToKeycode(popup_wscr, XKB_KEY_b);
	sKey = W_KeysymToKeycode(popup_wscr, XKB_KEY_s);
	delKey = W_KeysymToKeycode(popup_wscr, XKB_KEY_Delete);

	/* a keyed tick means the chord was held at dispatch, even if it
	 * was already released before the popup started */
	release_commits = keyed || modifier_is_down();

	/* The wmaker keybinding uses a passive XGrabKey that stays active
	 * while the modifier (e.g. Super) is held. Retry until the user
	 * releases it, then our active grab can take over. */
	for (i = 0; i < 100; i++) {
		int gkr = wXGrabKeyboard(xc, root_window, false,
					 XCB_GRAB_MODE_ASYNC,
					 XCB_GRAB_MODE_ASYNC,
					 XCB_CURRENT_TIME);
		if (gkr == WXGrabSuccess)
			break;
		usleep(10000);
	}
	chord_handoff = i > 0 && i < 100;
	/* on grab failure keep release_commits, without a keyboard grab
	 * no KEY_RELEASE is ever delivered so the keymap polling below
	 * is the only way to notice the release */
	grab_failed = i >= 100;
	if (grab_failed)
		debug_log("keyboard grab failed after retry, tracking release by keymap");
	else
		debug_log("keyboard grab succeeded after %d retries", i);
	wXGrabPointer(xc, root_window, true,
		      XCB_EVENT_MASK_BUTTON_PRESS | XCB_EVENT_MASK_BUTTON_RELEASE
		      | XCB_EVENT_MASK_POINTER_MOTION,
		      XCB_GRAB_MODE_ASYNC, XCB_GRAB_MODE_ASYNC,
		      XCB_NONE, XCB_NONE, XCB_CURRENT_TIME);

	/* a release during the handoff is delivered to wmaker, not to us */
	if ((release_commits || chord_handoff) && !modifier_is_down()) {
		commit_row = WMGetListSelectedItemRow(popup_list);
		commit = true;
		done = true;
	}

	while (!done && running) {
		xcb_generic_event_t *sev = NULL;

		drain_popup_ipc();
		if (primary_pending_deadline > 0 &&
		    clip_monotonic_ms() >= primary_pending_deadline)
			flush_primary_pending();
		history_expire_entries();
		if (history.count == 0) {
			done = true;
			esc_cancel = true;
			break;
		}

		/* without a keyboard grab no KEY_RELEASE is ever delivered
		 * and an event stream would starve the poll check below,
		 * so track the keymap here */
		if (grab_failed && release_commits &&
		    clip_monotonic_ms() - last_mod_check >= CLIP_POPUP_POLL_MS) {
			last_mod_check = clip_monotonic_ms();
			if (!modifier_is_down()) {
				commit_row = WMGetListSelectedItemRow(popup_list);
				commit = true;
				done = true;
				break;
			}
		}

		/* Extract only selection/property/destroy events that
		 * WMMaskEvent would strand (they don't match its mask).
		 * Key, button, motion and expose events stay queued for
		 * WMMaskEvent to return. Include XFixes selection-notify so
		 * clipboard changes made while the popup is open reach the
		 * history instead of being silently dropped. */
		while (WXEvqTakeTyped(xc, XCB_SELECTION_REQUEST, XCB_NONE, &sev)) {
			dispatch_xevent(&sev);
			free(sev);
		}
		while (WXEvqTakeTyped(xc, XCB_SELECTION_CLEAR, XCB_NONE, &sev)) {
			dispatch_xevent(&sev);
			free(sev);
		}
		while (WXEvqTakeTyped(xc, XCB_PROPERTY_NOTIFY, XCB_NONE, &sev)) {
			dispatch_xevent(&sev);
			free(sev);
		}
		while (WXEvqTakeTyped(xc, XCB_DESTROY_NOTIFY, XCB_NONE, &sev)) {
			dispatch_xevent(&sev);
			free(sev);
		}
		if (run_clipboard) {
			int xfixes_type = xfixes_first_event + XCB_XFIXES_SELECTION_NOTIFY;
			while (WXEvqTakeTyped(xc, xfixes_type, XCB_NONE, &sev)) {
				dispatch_xevent(&sev);
				free(sev);
			}
		}

		if (popup_history_dirty) {
			popup_history_dirty = 0;
			refresh_popup_list_keep_selection();
		}

		if (incr.active &&
		    clip_incr_send_check(xc, &incr, clip_monotonic_ms(),
					 CLIP_DEFAULT_INCR_SEND_TIMEOUT_MS)) {
			incr_source = NULL;
			debug_log("cancelled INCR transfer: no progress in %d ms",
				  (int)CLIP_DEFAULT_INCR_SEND_TIMEOUT_MS);
		}

		/* bounded wait so a SIGTERM that only clears `running`
		 * unwedges the popup instead of blocking forever */
		if (!WXEvqPending(xc)) {
			fds[0].fd = xcb_get_file_descriptor(xc);
			fds[0].events = POLLIN;
			fds[0].revents = 0;
			fds[1].fd = popup_ipc_fd;
			fds[1].events = POLLIN;
			fds[1].revents = 0;
			if (poll(fds, 2, CLIP_POPUP_POLL_MS) < 0 && errno != EINTR)
				done = true;
			else if (fds[1].revents)
				continue;
			else if ((release_commits || chord_handoff) &&
				 !modifier_is_down()) {
				commit_row = WMGetListSelectedItemRow(popup_list);
				commit = true;
				done = true;
			}
			continue;
		}

		if (!WXEvqTakeMask(xc, XCB_EVENT_MASK_KEY_PRESS |
				   XCB_EVENT_MASK_KEY_RELEASE |
				   XCB_EVENT_MASK_EXPOSURE |
				   XCB_EVENT_MASK_POINTER_MOTION |
				   XCB_EVENT_MASK_BUTTON_PRESS |
				   XCB_EVENT_MASK_BUTTON_RELEASE |
				   XCB_EVENT_MASK_ENTER_WINDOW,
				   XCB_NONE, &ev)) {
			/* only events outside the mask are queued and
			 * WMMaskEvent would block waiting for a match,
			 * which may never come without a keyboard grab,
			 * so dispatch one parked event instead */
			if (WXEvqNext(xc, &sev)) {
				WMHandleEvent(sev);
				free(sev);
			}
			continue;
		}

		{
			int ev_type = ev->response_type & 0x7f;

			/* XSendEvent forgeries must not drive popup actions;
			 * genuine XTEST input does not carry the send_event bit */
			if ((ev->response_type & 0x80) &&
			    (ev_type == XCB_KEY_PRESS || ev_type == XCB_KEY_RELEASE ||
			     ev_type == XCB_BUTTON_PRESS || ev_type == XCB_BUTTON_RELEASE ||
			     ev_type == XCB_MOTION_NOTIFY)) {
				free(ev);
				ev = NULL;
				continue;
			}
		}

		switch ((ev->response_type & 0x7f)) {
		case XCB_KEY_PRESS:
			row = WMGetListSelectedItemRow(popup_list);
			nrows = WMGetListNumberOfRows(popup_list);

			if ((((xcb_key_press_event_t *)ev)->detail) == vKey) {
				if (row < 0)
					row = 0;
				else
					row = (row + 1) % nrows;
				WMSelectListItem(popup_list, row);
				WMSetListPosition(popup_list, row);
				wXFlush(xc);
			} else if ((((xcb_key_press_event_t *)ev)->detail) == downKey ||
				   (((xcb_key_press_event_t *)ev)->detail) == jKey) {
				if (row < 0)
					row = 0;
				else
					row = (row + 1) % nrows;
				WMSelectListItem(popup_list, row);
				WMSetListPosition(popup_list, row);
				wXFlush(xc);
			} else if ((((xcb_key_press_event_t *)ev)->detail) == upKey ||
				   (((xcb_key_press_event_t *)ev)->detail) == kKey) {
				if (row < 0)
					row = nrows - 1;
				else
					row = row > 0 ? row - 1 : nrows - 1;
				WMSelectListItem(popup_list, row);
				WMSetListPosition(popup_list, row);
				wXFlush(xc);
			} else if ((((xcb_key_press_event_t *)ev)->detail) == homeKey) {
				WMSelectListItem(popup_list, 0);
				WMSetListPosition(popup_list, 0);
				wXFlush(xc);
			} else if ((((xcb_key_press_event_t *)ev)->detail) == endKey) {
				WMSelectListItem(popup_list, nrows - 1);
				WMSetListPosition(popup_list, nrows - 1);
				wXFlush(xc);
			} else if ((((xcb_key_press_event_t *)ev)->detail) == pgupKey ||
				   (((xcb_key_press_event_t *)ev)->detail) == pgdnKey) {
				int vis = popup_h / popup_item_h;
				if (vis < 1)
					vis = 1;
				if ((((xcb_key_press_event_t *)ev)->detail) == pgupKey)
					row = row > vis ? row - vis : 0;
				else
					row = row + vis < nrows ? row + vis : nrows - 1;
				WMSelectListItem(popup_list, row);
				WMSetListPosition(popup_list, row);
				wXFlush(xc);
			} else if ((((xcb_key_press_event_t *)ev)->detail) == pKey) {
				history_toggle_pin(row);
				WMRedisplayWidget(popup_list);
				wXFlush(xc);
			} else if ((((xcb_key_press_event_t *)ev)->detail) == bKey ||
				   (((xcb_key_press_event_t *)ev)->detail) == sKey) {
				selected_item = WMGetListSelectedItem(popup_list);
				if (row >= 0 && row < history.count && selected_item &&
				    selected_item->clientData == history.entries[row]) {
					if (((xcb_key_press_event_t *)ev)->detail == bKey)
						base64_published = publish_base64_entry(history.entries[row]);
					else
						save_history_entry(history.entries[row]);
				} else {
					fprintf(stderr, "%s: no surviving clipboard entry for action\n", prog);
				}
				done = true;
				esc_cancel = true;
			} else if ((((xcb_key_press_event_t *)ev)->detail) == delKey &&
			   ((((xcb_key_press_event_t *)ev)->state) & XCB_MOD_MASK_SHIFT)) {
				history_clear_non_pinned();
				if (history.count == 0) {
					WMClearList(popup_list);
					done = true;
					esc_cancel = true;
				} else {
					refresh_popup_list();
					WMMapWidget(popup_win);
					wXFlush(xc);
				}
			} else if ((((xcb_key_press_event_t *)ev)->detail) == delKey) {
				int next_row = row;

				history_remove_entry(row);
				if (history.count == 0) {
					WMClearList(popup_list);
					done = true;
					esc_cancel = true;
				} else {
					if (next_row >= history.count)
						next_row = history.count - 1;
					refresh_popup_list();
					WMSelectListItem(popup_list, next_row);
					WMSetListPosition(popup_list, next_row);
					WMMapWidget(popup_win);
					wXFlush(xc);
				}
			} else if ((((xcb_key_press_event_t *)ev)->detail) == returnKey) {
				commit_row = row;
				commit_ts = ((xcb_key_press_event_t *)ev)->time;
				commit = true;
				done = true;
			} else if ((((xcb_key_press_event_t *)ev)->detail) == escapeKey) {
				done = true;
				esc_cancel = true;
			} else if ((((xcb_key_press_event_t *)ev)->detail) != shiftLKey &&
				   (((xcb_key_press_event_t *)ev)->detail) != shiftRKey) {
				commit_row = row;
				commit_ts = ((xcb_key_press_event_t *)ev)->time;
				commit = true;
				done = true;
			}
			break;
		case XCB_KEY_RELEASE:
			if (!release_commits)
				break;
			if ((((xcb_key_press_event_t *)ev)->detail) == vKey ||
			    (((xcb_key_press_event_t *)ev)->detail) == upKey ||
			    (((xcb_key_press_event_t *)ev)->detail) == downKey ||
			    (((xcb_key_press_event_t *)ev)->detail) == homeKey ||
			    (((xcb_key_press_event_t *)ev)->detail) == endKey ||
			    (((xcb_key_press_event_t *)ev)->detail) == pgupKey ||
			    (((xcb_key_press_event_t *)ev)->detail) == pgdnKey ||
			    (((xcb_key_press_event_t *)ev)->detail) == returnKey ||
			    (((xcb_key_press_event_t *)ev)->detail) == escapeKey ||
			    (((xcb_key_press_event_t *)ev)->detail) == jKey ||
			    (((xcb_key_press_event_t *)ev)->detail) == kKey ||
			    (((xcb_key_press_event_t *)ev)->detail) == pKey ||
			    (((xcb_key_press_event_t *)ev)->detail) == bKey ||
			    (((xcb_key_press_event_t *)ev)->detail) == sKey ||
			    (((xcb_key_press_event_t *)ev)->detail) == delKey ||
			    (((xcb_key_press_event_t *)ev)->detail) == shiftLKey ||
			    (((xcb_key_press_event_t *)ev)->detail) == shiftRKey)
				break;
			row = WMGetListSelectedItemRow(popup_list);
			commit_row = row;
			commit_ts = ((xcb_key_release_event_t *)ev)->time;
			commit = true;
			done = true;
			break;
		case XCB_BUTTON_PRESS:
			rx = (((xcb_button_press_event_t *)ev)->root_x); ry = (((xcb_button_press_event_t *)ev)->root_y);
			if (rx < popup_x || rx >= popup_x + popup_dev_w ||
			    ry < popup_y || ry >= popup_y + popup_dev_h) {
				done = true;
				esc_cancel = true;
			} else {
				popup_clicked_row = -1;
				WMHandleEvent(ev);
			}
			break;
		case XCB_BUTTON_RELEASE:
			WMHandleEvent(ev);
			if (popup_clicked_row >= 0) {
				commit_row = popup_clicked_row;
				commit_ts = ((xcb_button_release_event_t *)ev)->time;
				commit = true;
				done = true;
			}
			break;
		case XCB_MOTION_NOTIFY:
		case XCB_EXPOSE:
			WMHandleEvent(ev);
			break;
		default:
			WMHandleEvent(ev);
			break;
		}

		free(ev);
		ev = NULL;
	}

	free(ev);
	wXUngrabPointer(xc, XCB_CURRENT_TIME);
	wXUngrabKeyboard(xc, XCB_CURRENT_TIME);
	hide_popup();
	wXFlush(xc);

	if (base64_published) {
		pending_base64_paste.target = focus_target;
		pending_base64_paste.clipboard_generation = clipboard_generation;
		pending_base64_paste.primary_generation = primary_generation;
		pending_base64_paste.active = 1;
	}
	if (commit && !esc_cancel && commit_row >= 0 && commit_row < history.count) {
		activate_entry(commit_row, commit_ts);

		/* Simulate a paste into the previously focused window using
		 * XTest (real keypresses, not synthetic events). For image
		 * entries send Ctrl+V, which TUI applications that support
		 * image paste (e.g. opencode) intercept to read CLIPBOARD as
		 * an image; Shift+Insert only triggers a terminal text paste
		 * which cannot carry image data. For text entries send
		 * Shift+Insert, the standard X11 paste shortcut that works in
		 * both terminals and GUI apps; Ctrl+V in a terminal enters
		 * readline's quoted-insert mode rather than pasting. */
		if (focus_target != XCB_NONE &&
		    focus_target != XCB_INPUT_FOCUS_POINTER_ROOT &&
		    focus_target != WMWidgetXID(popup_win)) {
			ClipHistoryEntry *ce = history.entries[commit_row];
			int is_image = is_image_atom(ce->type);

			xcb_set_input_focus(xc, XCB_INPUT_FOCUS_POINTER_ROOT,
					    focus_target, commit_ts);
			wXFlush(xc);

			if (is_image) {
				xcb_keycode_t v_kc = W_KeysymToKeycode(popup_wscr, XKB_KEY_v);
				if (v_kc > 0) {
					paste_result = send_paste_key(focus_target, v_kc, XCB_MOD_MASK_CONTROL);
					if (paste_result > 0)
						debug_log("submitted Ctrl+V to 0x%x", (unsigned int)focus_target);
					else
						fprintf(stderr, "%s: image paste key submission failed\n", prog);
				}
			} else {
				xcb_keycode_t insert_kc = W_KeysymToKeycode(popup_wscr, XKB_KEY_Insert);
				if (insert_kc > 0) {
					paste_result = send_paste_key(focus_target, insert_kc, XCB_MOD_MASK_SHIFT);
					if (paste_result > 0)
						debug_log("submitted Shift+Insert to 0x%x", (unsigned int)focus_target);
					else
						fprintf(stderr, "%s: text paste key submission failed\n", prog);
				}
			}
		}
	}

	drain_popup_ipc();
	/* drop ticks queued while the popup was open, they are repeat
	 * echoes of the same gesture */
	popup_tick_pending = 0;
	popup_tick_keyed = false;
	popup_last_close_ms = clip_monotonic_ms();
	popup_active = 0;
	drain_pending_work();
}

int main(int argc, char **argv)
{
	struct pollfd fds[2];
	int parse_rc, nfds, x_index, ipc_index, rc, timeout;
	long long now;
	xcb_generic_event_t *xev = NULL;

	giveup_deadline_ms = clip_monotonic_ms() + IPC_GIVEUP_MS;

	prog = argv[0];
	parse_rc = parse_args(argc, argv);
	if (parse_rc > 0)
		return 0;
	if (parse_rc < 0)
		return 2;

	debug_log("starting: clipboard=%s screenshots=%s history=%d",
		  run_clipboard ? "yes" : "no",
		  run_screenshots ? "yes" : "no",
		  history_capacity);
	if (ttl_seconds > 0 && !history_enabled)
		debug_log("--ttl ignored: history is disabled");

	if (!init_x11())
		return 1;

	WXEvqSetDeadHook(clip_dead_hook);
	WXEvqSetErrorHook(clip_error_hook);

	history.capacity = history_capacity;
	history_load();

	if (run_clipboard && !init_clipboard_monitor())
		return 1;

	signal(SIGINT, signal_handler);
	signal(SIGTERM, signal_handler);
	signal(SIGPIPE, SIG_IGN);

	while (running) {
		while (WXEvqPending(xc)) {
			if (!WXEvqNext(xc, &xev))
				break;
			dispatch_xevent(&xev);
			free(xev);
		}
		if (xcb_connection_has_error(xc))
			break;

		if (primary_pending_deadline > 0 &&
		    clip_monotonic_ms() >= primary_pending_deadline)
			flush_primary_pending();
		history_expire_entries();

		if (incr.active &&
		    clip_incr_send_check(xc, &incr, clip_monotonic_ms(),
					 CLIP_DEFAULT_INCR_SEND_TIMEOUT_MS)) {
			incr_source = NULL;
			debug_log("cancelled INCR transfer: no progress in %d ms",
				  (int)CLIP_DEFAULT_INCR_SEND_TIMEOUT_MS);
		}

		now = clip_monotonic_ms();
		if ((run_screenshots || history_enabled) &&
		    popup_ipc_fd < 0 && now >= next_ipc_connect) {
			long long delay;

			popup_ipc_fd = connect_ipc();
			if (popup_ipc_fd < 0) {
				delay = ipc_note_failure_policy(now);
				if (delay < 0)
					running = 0;
				else
					next_ipc_connect = now + delay;
			} else {
				ipc_note_connect(now);
			}
		}

		nfds = 0;
		x_index = nfds;
		fds[nfds].fd = xcb_get_file_descriptor(xc);
		fds[nfds].events = POLLIN;
		fds[nfds].revents = 0;
		nfds++;

		ipc_index = -1;
		if (popup_ipc_fd >= 0) {
			ipc_index = nfds;
			fds[nfds].fd = popup_ipc_fd;
			fds[nfds].events = POLLIN;
			fds[nfds].revents = 0;
			nfds++;
		}

		timeout = -1;
		if ((run_screenshots || history_enabled) && popup_ipc_fd < 0) {
			now = clip_monotonic_ms();
			timeout = next_ipc_connect > now ?
				(int)(next_ipc_connect - now) : 0;
		}
		if (primary_pending_deadline > 0) {
			long long dl = primary_pending_deadline -
				       clip_monotonic_ms();
			int dl_ms = dl < 0 ? 0 : (int)dl;

			if (timeout < 0 || dl_ms < timeout)
				timeout = dl_ms;
		}
		if (incr.active) {
			int st_ms = (int)CLIP_DEFAULT_INCR_SEND_TIMEOUT_MS;

			if (timeout < 0 || st_ms < timeout)
				timeout = st_ms;
		}
		if (pending_base64_paste.active &&
		    (timeout < 0 || timeout > CLIP_POPUP_POLL_MS))
			timeout = CLIP_POPUP_POLL_MS;
		if (history_enabled) {
			long long dl = history_next_expiry(now);
			long long dl_ms;
			int dl_int;

			if (dl > 0) {
				dl_ms = dl - now;
				dl_int = dl_ms <= 0 ? 0 :
					 dl_ms > INT_MAX ? INT_MAX : (int)dl_ms;
				if (timeout < 0 || dl_int < timeout)
					timeout = dl_int;
			}
		}

		rc = poll(fds, nfds, timeout);
		if (rc < 0) {
			if (errno == EINTR)
				continue;
			break;
		}

		if (fds[x_index].revents & POLLIN) {
			while (WXEvqPending(xc)) {
				if (!WXEvqNext(xc, &xev))
					break;
				dispatch_xevent(&xev);
				free(xev);
			}
		}
		if (fds[x_index].revents & (POLLERR | POLLHUP | POLLNVAL))
			break;

		if (primary_pending_deadline > 0 &&
		    clip_monotonic_ms() >= primary_pending_deadline)
			flush_primary_pending();
		history_expire_entries();

		if (ipc_index >= 0 && fds[ipc_index].revents) {
			int drop = 0;

			if (fds[ipc_index].revents & POLLIN) {
				if (!handle_ipc_frame(popup_ipc_fd)) {
					debug_log("IPC disconnected; will reconnect");
					drop = 1;
				}
			} else if (fds[ipc_index].revents & (POLLERR | POLLHUP | POLLNVAL)) {
				debug_log("IPC poll error; will reconnect");
				drop = 1;
			}
			if (drop) {
				long long drop_now = clip_monotonic_ms(), delay;

				close(popup_ipc_fd);
				popup_ipc_fd = -1;
				delay = ipc_note_failure_policy(drop_now);
				if (delay < 0)
					running = 0;
				else
					next_ipc_connect = drop_now + delay;
			}
			service_popup_tick();
		}
		service_pending_base64_paste();
	}

	debug_log("stopping");
	cancel_pending_base64_paste("daemon is stopping");
	history_save();
	history_clear_all();
	if (popup_ipc_fd >= 0)
		close(popup_ipc_fd);
	clip_incr_send_cancel(xc, &incr);
	clear_buffer(&clipboard_buffer);
	clear_buffer(&primary_buffer);
	if (popup_wscr) {
		destroy_popup();
		WMShutdownFonts();
	}
	if (xc)
		xcb_disconnect(xc);
	return 0;
}
