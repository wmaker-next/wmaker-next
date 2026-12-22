/*
 *  wmcompd - Window Maker compositing daemon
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
 *
 *  Owns _NET_WM_CM_S<n> for its screens, redirects the root window's
 *  children (Composite, Manual), and composites them with XRender
 *  through cairo. The window manager owns input and policy, this
 *  daemon owns pixels.
 */

#include "config.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <inttypes.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/un.h>

#ifdef HAVE_INOTIFY
#include <sys/inotify.h>
#endif

#include <xcb/xcb.h>
#include <xcb/composite.h>
#include <xcb/damage.h>
#include <xcb/randr.h>
#include <xcb/render.h>
#include <xcb/shape.h>
#include <xcb/xfixes.h>
#ifdef HAVE_XCB_PRESENT
#include <xcb/present.h>
#endif

#ifdef HAVE_XCB_XINPUT
#include <xcb/xinput.h>
#endif

#include <cairo.h>
#include <cairo-xcb.h>

#include <WINGs/WUtil.h>
#include <WINGs/WIPC.h>

#include "wmcompd_config.h"
#include "wmcompd_shadow.h"

#define WMCOMPD_PROG "wmcompd"

#define MAX_TYPE_ATOMS 16
#define MAX_STATE_ATOMS 32
#define MAX_OPAQUE_REGION_RECTS 128
#define OCC_MAX_RECTS 128
#define MAX_DAMAGE_FETCH_RECTS 256
#define MAX_DAMAGE_PAINT_RECTS 32
#define MAX_TREE_CHILDREN 512
#define MAX_TREE_DEPTH 6
#define MAX_RANDR_CRTCS 64
#define HEURISTIC_QUIET_MS 400
#define RECONNECT_MAX_MS 8000
#define RECONNECT_MIN_MS 250
#define RECONNECT_STABLE_MS 5000
#define CTRL_BUF 64
#define BACKBUF_COUNT 2
#define X_EVENT_BATCH 64
#define PRESENT_DRAIN_GRACE_MS 5000

enum window_class {
	CLASS_REGULAR = 0,
	CLASS_DOCK,
	CLASS_POPUP,
	CLASS_NOTIFICATION,
	CLASS_HELPER,		/* untyped override-redirect */
};

enum interaction {
	INTERACTION_NONE = 0,
	INTERACTION_MOVE = 1,
	INTERACTION_RESIZE = 2,
};

enum frame_hold {
	FRAME_HOLD_NONE = 0,
	FRAME_HOLD_PAUSED,
	FRAME_HOLD_PRESENT,
	FRAME_HOLD_REFRESH,
	FRAME_HOLD_UNREDIRECTED,
	FRAME_HOLD_OUTPUTS_OFF,
	FRAME_HOLD_BACKBUF,
	FRAME_HOLD_COUNT
};

struct surface {
	xcb_window_t window;
	xcb_pixmap_t pixmap;		/* NameWindowPixmap, 0 when invalid */
	xcb_damage_damage_t damage;		/* 0 when not created */
	xcb_damage_damage_t client_damage;
	bool mapped;
	bool pixmap_error;		/* last NameWindowPixmap failed. The error
				 * stays pinned until a map/unredirect event retries */
	bool props_dirty;		/* force re-read of type/state/opacity/
				 * bypass/opaque region at the next refresh */
	bool assoc_done;		/* client association settled. Skip the
				 * recursive client lookup from now on */

	int x, y, width, height;	/* x,y: outer border origin. width,height:
				 * including border */
	int border_width;
	int depth;
	xcb_visualtype_t *visual;	/* the window's visual, used for painting */
	bool override_redirect;
	bool input_only;

	/* classification */
	enum window_class cls;
	uint32_t type_atoms[MAX_TYPE_ATOMS];
	int type_count;
	uint32_t state_atoms[MAX_STATE_ATOMS];
	int state_count;
	bool fullscreen;

	/* associated client (frame child) for reparented windows */
	xcb_window_t client;		/* 0 when root child itself */
	xcb_window_t watched_client;	/* client with PropertyChange selected */
	bool managed;		/* WM_STATE marker found (frame or self) */
	int client_width, client_height;	/* client-local inner geometry,
				     * cached at surface_refresh() for the
				     * unredirect eligibility test */
	int client_root_x, client_root_y;	/* client origin in root space,
				     * cached for damage translation */

	/* opacity */
	uint32_t opacity_raw;		/* raw value read from the frame, if any */
	bool opacity_valid;		/* _NET_WM_WINDOW_OPACITY set */

	/* occlusion hint, validated rect list (screen-independent x,y,w,h) */
	uint32_t opaque_region[4 * MAX_OPAQUE_REGION_RECTS];
	int opaque_region_count;		/* rects stored, 0 when absent/invalid */

	uint32_t bypass_compositor;	/* 0/1/2, see _NET_WM_BYPASS_COMPOSITOR */
	uint32_t gtk_frame_extents[4];
	bool gtk_frame_extents_valid;

	/* cached bounding-shape rects, refreshed at surface_refresh() and
	 * on ShapeNotify. The list is stored dynamically and complete,
	 * the paint path relies on every rectangle */
	xcb_rectangle_t *shape_rects;
	int shape_rect_count;
	bool shape_rects_valid;
	xcb_rectangle_t *client_shape_rects;
	int client_shape_count;
	bool client_shape_valid;
	int client_border;

	/* solid-state for unredirection */
	bool unredirected;
	long long unredirect_eligible_since_ms;

	/* interaction state (IPC stream or heuristic) */
	enum interaction interaction_state;
	long long interaction_stamp_ms;
	bool interaction_from_ipc;

	/* cached wrapper for the hierarchy pixmap, the pixmap XID is
	 * unique per storage so a match identifies the same pixmap */
	cairo_surface_t *paint_surface;
	xcb_pixmap_t paint_pixmap;
	int paint_w, paint_h;
	xcb_visualtype_t *paint_visual;

	struct surface *next;
};

struct root_screen {
	int number;
	xcb_window_t root;
	xcb_screen_t *screen;
	int width, height;
	xcb_visualtype_t *root_visual;
	xcb_visualtype_t *argb_visual;

	bool redirected;
	bool present_disabled;		/* --no-present or runtime failure */
	bool present_ok;
#ifdef HAVE_XCB_PRESENT
	xcb_present_event_t present_eid;
	bool present_outstanding;
	bool present_pending;		/* damage arrived while present outstanding */
	long long present_wait_deadline;	/* give up waiting for events */
	bool present_drain;		/* timed-out present may still be live at the
					 * server, do not publish nor repaint until it
					 * retires */
	long long present_drain_deadline;
	long long present_started_ms;
	long long present_damage_ms;
	uint32_t present_serial;
	uint64_t present_frame;
#endif
	xcb_pixmap_t backbuf[BACKBUF_COUNT];
	cairo_surface_t *backbuf_cairo[BACKBUF_COUNT];
	int backbuf_index;
	/* per-buffer: content vs the front. A buffer that was never
	 * painted must be fully repainted before it can be presented */
	bool buf_painted[BACKBUF_COUNT];


	/* wallpaper, cached from _XROOTPMAP_ID or the root background */
	xcb_pixmap_t wallpaper_pixmap;
	cairo_surface_t *wallpaper_cairo;
	uint32_t root_bg_pixel;

	/* cached wrapper for the root-copy destination */
	cairo_surface_t *root_cairo;
	int root_cairo_w, root_cairo_h;
	xcb_visualtype_t *root_cairo_visual;

	struct surface *surfaces;
	bool need_repaint;
	bool outputs_off;
	bool tree_overflow;		/* too many root children to track, redirection
					 * dropped, re-probe on the next restack */
	/* 0 means unprobed, pacing substitutes 60 */
	int refresh_hz;
	long long unredirect_next_ms;
	long long reinit_repaint_ms;	/* delayed repaint after redirect teardown */

	/* damage tracking */
	xcb_xfixes_region_t damage_region;	/* accumulated, root space */
	xcb_xfixes_region_t damage_scratch;	/* per-batch union source */
	xcb_xfixes_region_t frame_region;	/* snapshot of what the in-flight frame paints */
	/* damage the next-to-paint back buffer missed while the other
	 * buffer was presented; must be repainted so the buffer matches
	 * the front outside the update region (Present flip safety) */
	xcb_xfixes_region_t swap_region;
	bool damage_full;		/* the next paint must cover the root */
	int last_damage_rects;		/* rects fetched for the last paint */
	bool last_damage_full;
	long long last_frame_ms;
	uint64_t frames_painted;
	long long last_paint_us;
	long long max_paint_us;
	uint64_t damage_events;
	uint64_t client_damage_events;
	long long last_damage_ms;
	xcb_damage_damage_t last_damage;
	xcb_window_t last_damage_window;
	bool last_damage_client;
	long long damage_pending_ms;
	long long last_publication_latency_ms;
	long long max_publication_latency_ms;
	uint64_t present_completions;
	uint64_t present_timeouts;
	uint64_t frame_holds[FRAME_HOLD_COUNT];
	enum frame_hold last_hold;

	/* active window for the InactiveOpacity rule */
	xcb_window_t active_window;

	/* IPC stream to the WM for this screen */
	int ipc_fd;
	long long ipc_next_retry_ms;
	int ipc_backoff_ms;
	long long ipc_stable_ms;		/* monotonic start of the current connection */

	/* control datagram socket, wmcompd second-instance forwarding */
	int ctrl_fd;
	char ctrl_path[PATH_MAX];

	struct root_screen *next;
};

struct wmc_globals {
	xcb_connection_t *conn;
	struct wmc_config cfg;
	WmcShadowCache shadow_cache;

	int screen_count;
	struct root_screen *screens;



	/* extension bases */
	int shape_event_base;
	int damage_event_base;
	int present_major_opcode;
	int xfixes_event_base;
	int randr_event_base;
	bool present_supported;

	/* atoms */
	xcb_atom_t net_wm_window_opacity;
	xcb_atom_t cm_atoms[32];
	int cm_atom_count;
	xcb_atom_t net_wm_window_type;
	xcb_atom_t net_wm_state;
	xcb_atom_t net_wm_state_fullscreen;
	xcb_atom_t net_wm_opaque_region;
	xcb_atom_t net_wm_bypass_compositor;
	xcb_atom_t gtk_frame_extents;
	xcb_atom_t net_active_window;
	xcb_atom_t xrootpmap;
	xcb_atom_t xrootcolorpixel;
	xcb_atom_t wm_state;
	xcb_atom_t type_dock;
	xcb_atom_t type_popup_menu;
	xcb_atom_t type_dropdown_menu;
	xcb_atom_t type_menu;
	xcb_atom_t type_tooltip;
	xcb_atom_t type_combo;
	xcb_atom_t type_dnd;
	xcb_atom_t type_notification;
	xcb_atom_t manager_atom;

	/* args */
	bool opt_debug;
	bool opt_metrics;
	bool opt_no_present;
	bool opt_force_swap;
	bool opt_pause;			/* --pause: forward pause to the daemon */
	bool opt_resume;			/* --resume: forward resume to the daemon */
	const char *opt_pid_path;	/* --write-pid-path: pid file to maintain */
	bool pid_file_written;
	int opt_benchmark;		/* --benchmark N: paint N frames and exit */

	/* signals */
	int sig_pipe[2];
	volatile sig_atomic_t shutdown_pending;
	volatile sig_atomic_t reload_pending;
	volatile sig_atomic_t metrics_pending;
	uint64_t x_events;
	uint64_t x_batches;
	uint64_t x_max_batch;
	uint64_t unmatched_damage;
	long long last_x_drain_us;
	long long max_x_drain_us;

	/* shadow color from config is baked at paint time */

	long long start_ms;
	bool startup_repaint_done;
	long long no_wmaker_deadline_ms;
	bool paused;			/* redirect torn down */
	bool pause_manual;		/* pause requested via the control socket */
	bool pause_shutdown;		/* wmaker gone; auto-resume when it answers */
	bool cfg_suspended;		/* DisableComposite, redirect torn down */

#ifdef HAVE_INOTIFY
	int inotify_fd;
	int inotify_wd_user;
	int inotify_wd_global;
#endif
};

static struct wmc_globals g;

/* root-space rectangle kept in int64 until it reaches the cairo
 * path, so huge virtual screens cannot wrap fixed-width fields */
struct occ_rect {
	int64_t x, y, w, h;
};

static void screen_select_root_events(struct root_screen *s);
static void screen_update_outputs(struct root_screen *s);
static bool screen_restack(struct root_screen *s, struct surface *focus);
static void reevaluate_unredirect(struct root_screen *s);
static void soft_teardown(struct root_screen *s);
static void soft_resume(struct root_screen *s);
static void surfaces_free_all(struct root_screen *s);
static int surface_opaque_rects(struct root_screen *s, struct surface *sf,
			      struct occ_rect *out, int max);
static void enter_pause(bool from_wm);
static void leave_pause(void);
static void pause_auto_resume(void);
static void sync_disable_composite(void);
static void surface_init_pixmap(struct surface *sf);
static void surface_init_damage(struct surface *sf);
static void surface_shape_watch(struct surface *sf);
static void damage_add_surface(struct root_screen *s, const struct surface *sf);
static xcb_visualtype_t *find_visual_by_id(xcb_screen_t *screen,
					   xcb_visualid_t id);
static struct surface *surface_find(struct root_screen *s, xcb_window_t w);
static void surface_remove(struct root_screen *s, xcb_window_t w);
static void heuristic_note_configure(struct root_screen *s, struct surface *sf,
				     int old_x, int old_y, int old_w, int old_h);

static bool screen_has_unredirected(struct root_screen *s);
static void fatal(const char *fmt, ...)
	__attribute__((format(printf, 1, 2)));
static void run_benchmark(int frames);
static void pid_file_write(void);
static void pid_file_remove(void);

static long long monotonic_us(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (long long)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

static long long monotonic_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void debug_log(const char *fmt, ...)
	__attribute__((format(printf, 1, 2)));

static void debug_log(const char *fmt, ...)
{
	va_list ap;

	if (!g.opt_debug)
		return;
	va_start(ap, fmt);
	fprintf(stderr, WMCOMPD_PROG ": t=%lldms ", monotonic_ms());
	vfprintf(stderr, fmt, ap);
	fprintf(stderr, "\n");
	va_end(ap);
}

static void metrics_log(const char *fmt, ...)
	__attribute__((format(printf, 1, 2)));

static void metrics_log(const char *fmt, ...)
{
	va_list ap;

	if (!g.opt_metrics)
		return;
	va_start(ap, fmt);
	fprintf(stderr, WMCOMPD_PROG ": metrics t=%lldms ", monotonic_ms());
	vfprintf(stderr, fmt, ap);
	fprintf(stderr, "\n");
	va_end(ap);
}

static const char *frame_hold_name(enum frame_hold hold)
{
	switch (hold) {
	case FRAME_HOLD_PAUSED:
		return "paused";
	case FRAME_HOLD_PRESENT:
		return "present";
	case FRAME_HOLD_REFRESH:
		return "refresh";
	case FRAME_HOLD_UNREDIRECTED:
		return "unredirected";
	case FRAME_HOLD_OUTPUTS_OFF:
		return "outputs_off";
	case FRAME_HOLD_BACKBUF:
		return "backbuf";
	case FRAME_HOLD_NONE:
	case FRAME_HOLD_COUNT:
		break;
	}
	return "none";
}

static bool present_is_outstanding(const struct root_screen *s)
{
#ifdef HAVE_XCB_PRESENT
	return s->present_outstanding;
#else
	(void)s;
	return false;
#endif
}

static void note_frame_hold(struct root_screen *s, enum frame_hold hold)
{
	if (!g.opt_metrics)
		return;
	if (hold == FRAME_HOLD_NONE) {
		s->last_hold = hold;
		return;
	}
	s->frame_holds[hold]++;
	if (s->last_hold == hold)
		return;
	s->last_hold = hold;
	metrics_log("event=frame_suppressed screen=%d reason=%s damage_age_ms=%lld",
		    s->number, frame_hold_name(hold),
		    s->damage_pending_ms ? monotonic_ms() - s->damage_pending_ms : -1LL);
}

static void metrics_surface_state(struct root_screen *s, const struct surface *sf,
				  const char *reason)
{
	if (!g.opt_metrics)
		return;
	metrics_log("event=surface reason=%s screen=%d window=0x%x client=0x%x "
		    "mapped=%d pixmap=0x%x pixmap_error=%d damage=%u client_damage=%u "
		    "assoc_done=%d managed=%d unredirected=%d geo=%dx%d+%d+%d",
		    reason, s->number, sf->window, sf->client, sf->mapped,
		    sf->pixmap, sf->pixmap_error, sf->damage, sf->client_damage,
		    sf->assoc_done, sf->managed, sf->unredirected,
		    sf->width, sf->height, sf->x, sf->y);
}

static void metrics_note_publication(struct root_screen *s, long long damage_ms)
{
	long long latency;

	if (!g.opt_metrics || !damage_ms)
		return;
	latency = monotonic_ms() - damage_ms;
	if (latency < 0)
		latency = 0;
	s->last_publication_latency_ms = latency;
	if (latency > s->max_publication_latency_ms)
		s->max_publication_latency_ms = latency;
}

static void metrics_dump(void)
{
	struct root_screen *s;
	long long now = monotonic_ms();

	if (!g.opt_metrics)
		return;
	metrics_log("event=event_summary x_events=%" PRIu64 " batches=%" PRIu64
		    " max_batch=%" PRIu64 " last_drain_us=%lld max_drain_us=%lld "
		    "unmatched_damage=%" PRIu64,
		    g.x_events, g.x_batches, g.x_max_batch, g.last_x_drain_us,
		    g.max_x_drain_us, g.unmatched_damage);
	for (s = g.screens; s; s = s->next) {
		metrics_log("event=screen_summary screen=%d frames=%" PRIu64
			    " damage=%" PRIu64 " client_damage=%" PRIu64
			    " last_damage=%u last_damage_window=0x%x last_damage_client=%d "
			    "last_damage_age_ms=%lld pending_damage_age_ms=%lld "
			    "last_paint_us=%lld max_paint_us=%lld "
			    "last_publication_ms=%lld max_publication_ms=%lld "
			    "present_completions=%" PRIu64 " present_timeouts=%" PRIu64
			    " outputs_off=%d present_outstanding=%d present_serial=%u "
			    "hold_paused=%" PRIu64 " hold_present=%" PRIu64
			    " hold_refresh=%" PRIu64 " hold_unredirected=%" PRIu64
			    " hold_outputs_off=%" PRIu64 " hold_backbuf=%" PRIu64
			    " last_damage_rects=%d last_damage_full=%d",
			    s->number, s->frames_painted, s->damage_events,
			    s->client_damage_events, s->last_damage, s->last_damage_window,
			    s->last_damage_client,
			    s->last_damage_ms ? now - s->last_damage_ms : -1LL,
			    s->damage_pending_ms ? now - s->damage_pending_ms : -1LL,
			    s->last_paint_us, s->max_paint_us,
			    s->last_publication_latency_ms, s->max_publication_latency_ms,
			    s->present_completions, s->present_timeouts, s->outputs_off,
#ifdef HAVE_XCB_PRESENT
			    s->present_outstanding, s->present_serial,
#else
			    0, 0,
#endif
			    s->frame_holds[FRAME_HOLD_PAUSED],
			    s->frame_holds[FRAME_HOLD_PRESENT],
			    s->frame_holds[FRAME_HOLD_REFRESH],
			    s->frame_holds[FRAME_HOLD_UNREDIRECTED],
			    s->frame_holds[FRAME_HOLD_OUTPUTS_OFF],
			    s->frame_holds[FRAME_HOLD_BACKBUF],
			    s->last_damage_rects, s->last_damage_full);
	}
}

static void on_signal(int sig)
{
	unsigned char byte = 1;
	ssize_t rc;

	if (sig == SIGTERM || sig == SIGINT)
		g.shutdown_pending = 1;
	else if (sig == SIGHUP)
		g.reload_pending = 1;
	else if (sig == SIGUSR1)
		g.metrics_pending = 1;

	rc = write(g.sig_pipe[1], &byte, 1);
	(void)rc;
}

/* ---- control datagram socket ---------------------------------------
 * A second invocation forwards --pause/--resume to the running daemon
 * over a per-screen AF_UNIX datagram socket in the same directory and
 * with the same key discipline as wIPCSocketPath(). */

static char *comp_display_key(const char *display)
{
	const char *colon;
	char *raw, *out, *p;
	size_t len;

	if (!display || !*display)
		display = getenv("DISPLAY");
	if (!display || !*display)
		display = ":0";

	colon = strrchr(display, ':');
	if (colon && !strchr(colon, '.')) {
		len = strlen(display);
		raw = wmalloc(len + 3);
		memcpy(raw, display, len);
		raw[len] = '.';
		raw[len + 1] = '0';
		raw[len + 2] = '\0';
	} else {
		raw = wstrdup(display);
	}

	out = raw;
	for (p = out; *p; p++) {
		if (!isalnum((unsigned char)*p))
			*p = '_';
	}
	return out;
}

static int socket_dir_check(const char *dir)
{
	struct stat st;

	if (lstat(dir, &st) < 0)
		return -1;
	if (!S_ISDIR(st.st_mode))
		return -1;
	if (st.st_uid != getuid())
		return -1;
	if ((st.st_mode & 077) != 0)
		return -1;
	return 0;
}

static char *comp_socket_dir(void)
{
	const char *runtime;
	char tmp[PATH_MAX];

	runtime = getenv("XDG_RUNTIME_DIR");
	if (runtime && *runtime)
		snprintf(tmp, sizeof(tmp), "%s/wmaker", runtime);
	else
		snprintf(tmp, sizeof(tmp), "/tmp/wmaker-%lu", (unsigned long)getuid());

	if (mkdir(tmp, 0700) < 0 && errno != EEXIST)
		return NULL;
	if (socket_dir_check(tmp) < 0)
		return NULL;
	return wstrdup(tmp);
}

static char *comp_socket_path(const char *display)
{
	char *dir, *key, *path;
	size_t len;

	dir = comp_socket_dir();
	if (!dir)
		return NULL;
	key = comp_display_key(display);
	len = strlen(dir) + strlen(key) + 24;
	path = wmalloc(len);
	snprintf(path, len, "%s/compositor.%s", dir, key);
	wfree(dir);
	wfree(key);
	return path;
}

/* display string limited to the screen's number: ":0.1" stays ":0.1",
 * ":0" for screen 1 becomes ":0.1" */
static char *comp_display_for_screen(const char *display, int screen)
{
	const char *colon;
	char buf[256];
	size_t len;

	if (!display || !*display)
		display = getenv("DISPLAY");
	if (!display || !*display)
		display = ":0";

	snprintf(buf, sizeof(buf), "%s", display);
	colon = strrchr(buf, ':');
	if (colon) {
		char *p = strchr((char *)colon, '.');

		if (p)
			*p = '\0';
	}
	len = strlen(buf);
	snprintf(buf + len, sizeof(buf) - len, ".%d", screen);
	return wstrdup(buf);
}

/* ---- atoms -------------------------------------------------------- */

static xcb_atom_t intern_atom(xcb_connection_t *c, const char *name)
{
	xcb_intern_atom_reply_t *rep;
	xcb_atom_t atom = XCB_ATOM_NONE;

	rep = xcb_intern_atom_reply(c, xcb_intern_atom(c, 0, strlen(name), name), NULL);
	if (rep) {
		atom = rep->atom;
		free(rep);
	}
	return atom;
}

static void intern_atoms(void)
{
	struct wmc_globals *gg = &g;

#define A(field, name) gg->field = intern_atom(gg->conn, name)
	A(net_wm_window_opacity, "_NET_WM_WINDOW_OPACITY");
	A(net_wm_window_type, "_NET_WM_WINDOW_TYPE");
	A(net_wm_state, "_NET_WM_STATE");
	A(net_wm_state_fullscreen, "_NET_WM_STATE_FULLSCREEN");
	A(net_wm_opaque_region, "_NET_WM_OPAQUE_REGION");
	A(net_wm_bypass_compositor, "_NET_WM_BYPASS_COMPOSITOR");
	A(gtk_frame_extents, "_GTK_FRAME_EXTENTS");
	A(net_active_window, "_NET_ACTIVE_WINDOW");
	A(xrootpmap, "_XROOTPMAP_ID");
	A(xrootcolorpixel, "_XROOTCOLOR_PIXEL");
	A(wm_state, "WM_STATE");
	A(type_dock, "_NET_WM_WINDOW_TYPE_DOCK");
	A(type_popup_menu, "_NET_WM_WINDOW_TYPE_POPUP_MENU");
	A(type_dropdown_menu, "_NET_WM_WINDOW_TYPE_DROPDOWN_MENU");
	A(type_menu, "_NET_WM_WINDOW_TYPE_MENU");
	A(type_tooltip, "_NET_WM_WINDOW_TYPE_TOOLTIP");
	A(type_combo, "_NET_WM_WINDOW_TYPE_COMBO");
	A(type_dnd, "_NET_WM_WINDOW_TYPE_DND");
	A(type_notification, "_NET_WM_WINDOW_TYPE_NOTIFICATION");
	A(manager_atom, "MANAGER");
#undef A
}

/* ---- property helpers ----------------------------------------------
 * Every property read goes through read_format32() which checks the
 * reply type, format 32, element count and byte size exactly once.
 * Exact readers also reject a nonzero bytes_after. Missing, malformed
 * or short replies read as "absent". */

static int read_format32(xcb_connection_t *c, xcb_window_t w,
			  xcb_atom_t prop, xcb_atom_t type,
			  uint32_t *items, size_t max_items, bool exact)
{
	xcb_get_property_reply_t *rep;
	uint32_t *data;
	int count;

	rep = xcb_get_property_reply(c,
				      xcb_get_property(c, 0, w, prop, type,
						   0, max_items > 64 ? 64 : (uint32_t)max_items),
				      NULL);
	if (!rep)
		return -1;
	if (rep->type == XCB_ATOM_NONE || rep->format != 32) {
		free(rep);
		return -1;
	}
	if (exact && rep->bytes_after != 0) {
		free(rep);
		return -1;
	}
	if (type != XCB_ATOM_NONE && rep->type != type) {
		free(rep);
		return -1;
	}
	count = (int)rep->value_len;
	if (count < 0) {
		free(rep);
		return -1;
	}
	if (count > (int)max_items) {
		free(rep);
		return -1;
	}
	data = xcb_get_property_value(rep);
	if (count > 0 && !data) {
		free(rep);
		return -1;
	}
	if (items && count > 0)
		memcpy(items, data, (size_t)count * sizeof(uint32_t));
	free(rep);
	return count;
}

/* exactly one CARDINAL item */
static bool read_cardinal1(xcb_connection_t *c, xcb_window_t w,
			    xcb_atom_t prop, uint32_t *out)
{
	uint32_t item = 0;
	int n;

	n = read_format32(c, w, prop, XCB_ATOM_CARDINAL, &item, 1, true);
	if (n != 1)
		return false;
	*out = item;
	return true;
}

/* ATOM list, capped */
static int read_atom_list(xcb_connection_t *c, xcb_window_t w,
			   xcb_atom_t prop, xcb_atom_t *out, size_t max)
{
	int n = read_format32(c, w, prop, XCB_ATOM_ATOM, out, max, false);

	if (n < 0)
		return 0;
	return n;
}

/* presence of a format-32 property, any type (WM_STATE is CARDINAL
 * typed but we do not care about its type, only its presence) */
static bool property_present(xcb_connection_t *c, xcb_window_t w,
			     xcb_atom_t prop)
{
	xcb_get_property_reply_t *rep;
	bool present = false;

	rep = xcb_get_property_reply(c,
				      xcb_get_property(c, 0, w, prop,
						   XCB_ATOM_NONE, 0, 1),
				      NULL);
	if (rep) {
		present = rep->type != XCB_ATOM_NONE && rep->format == 32;
		free(rep);
	}
	return present;
}

static uint32_t *opaque_region_parse(xcb_connection_t *c, xcb_window_t w,
				     int *out_count)
{
	static uint32_t items[4 * MAX_OPAQUE_REGION_RECTS];
	int n, rects, i;

	/* length must be a multiple of four and capped */
	n = read_format32(c, w, g.net_wm_opaque_region, XCB_ATOM_CARDINAL,
			  items, sizeof(items) / sizeof(items[0]), false);
	if (n <= 0 || n % 4 != 0) {
		*out_count = 0;
		return NULL;
	}
	rects = n / 4;
	for (i = 0; i < rects; i++) {
		/* coordinates are signed. A negative size is invalid */
		int32_t sw = (int32_t)items[4 * i + 2];
		int32_t sh = (int32_t)items[4 * i + 3];

		if (sw <= 0 || sh <= 0) {
			*out_count = 0;
			return NULL;
		}
	}
	*out_count = rects;
	return items;
}

/* does the validated opaque region list completely cover the
 * rectangle (x, y, w, h)? Rect-list coverage uses iterative uncovered
 * strip subtraction. The list is capped so the walk is bounded */
static bool opaque_region_covers(const uint32_t *region, int rect_count,
				 int x, int y, int w, int h)
{
	/* uncovered strips, horizontal decomposition of the outer rect */
	struct span { int x1, x2, y1, y2; } strips[4 * MAX_OPAQUE_REGION_RECTS + 1];
	int nstrips = 1, i;

	strips[0].x1 = x;
	strips[0].y1 = y;
	strips[0].x2 = x + w;
	strips[0].y2 = y + h;

	for (i = 0; i < rect_count && nstrips > 0; i++) {
		int rx = (int32_t)region[4 * i];
		int ry = (int32_t)region[4 * i + 1];
		int rw = (int32_t)region[4 * i + 2];
		int rh = (int32_t)region[4 * i + 3];
		int rx2 = rx + rw, ry2 = ry + rh;
		int j;

		for (j = 0; j < nstrips; j++) {
			struct span s = strips[j];

			if (rx2 <= s.x1 || rx >= s.x2 || ry2 <= s.y1 || ry >= s.y2)
				continue;

			strips[j] = strips[nstrips - 1];
			nstrips--;
			j--;

			if (s.x1 < rx) {
				strips[nstrips].x1 = s.x1; strips[nstrips].x2 = rx;
				strips[nstrips].y1 = s.y1; strips[nstrips].y2 = s.y2; nstrips++;
			}
			if (s.x2 > rx2) {
				strips[nstrips].x1 = rx2; strips[nstrips].x2 = s.x2;
				strips[nstrips].y1 = s.y1; strips[nstrips].y2 = s.y2; nstrips++;
			}
			if (s.y1 < ry) {
				strips[nstrips].x1 = rx > s.x1 ? rx : s.x1;
				strips[nstrips].x2 = rx2 < s.x2 ? rx2 : s.x2;
				strips[nstrips].y1 = s.y1; strips[nstrips].y2 = ry; nstrips++;
			}
			if (s.y2 > ry2) {
				strips[nstrips].x1 = rx > s.x1 ? rx : s.x1;
				strips[nstrips].x2 = rx2 < s.x2 ? rx2 : s.x2;
				strips[nstrips].y1 = ry2; strips[nstrips].y2 = s.y2; nstrips++;
			}
			if (nstrips >= (int)(sizeof(strips) / sizeof(strips[0])) - 1)
				return false; /* too complex, treat as not covered */
		}
	}
	return nstrips == 0;
}

/* ---- surfaces ------------------------------------------------------ */

static struct surface *surface_find(struct root_screen *s, xcb_window_t w)
{
	struct surface *sf;

	for (sf = s->surfaces; sf; sf = sf->next)
		if (sf->window == w)
			return sf;
	return NULL;
}

/* property/damage/destroy events may arrive on the associated client
 * of a reparented surface rather than on the root child */
static struct surface *surface_find_related(struct root_screen *s, xcb_window_t w)
{
	struct surface *sf;

	for (sf = s->surfaces; sf; sf = sf->next)
		if (sf->window == w || sf->client == w)
			return sf;
	return NULL;
}

static void surface_free(struct root_screen *s, struct surface *sf)
{
	metrics_surface_state(s, sf, "remove");
	if (sf->pixmap)
		xcb_free_pixmap(g.conn, sf->pixmap);
	if (sf->damage)
		xcb_damage_destroy(g.conn, sf->damage);
	if (sf->client_damage)
		xcb_damage_destroy(g.conn, sf->client_damage);
	if (sf->paint_surface)
		cairo_surface_destroy(sf->paint_surface);
	wfree(sf->shape_rects);
	wfree(sf->client_shape_rects);
	wfree(sf);
}

static void surface_remove(struct root_screen *s, xcb_window_t w)
{
	struct surface **pp = &s->surfaces;

	while (*pp) {
		if ((*pp)->window == w) {
			struct surface *dead = *pp;

			*pp = dead->next;
			surface_free(s, dead);
			break;
		}
		pp = &(*pp)->next;
	}
}

/* bounded walk of a window tree looking for WM_STATE-marked child,
 * limited depth and child count so a hostile tree cannot blow up */
static xcb_window_t find_client_recursive(xcb_window_t w, int depth)
{
	xcb_query_tree_reply_t *rep;
	xcb_window_t *children, found = XCB_WINDOW_NONE;
	int n, i;

	if (depth >= MAX_TREE_DEPTH)
		return XCB_WINDOW_NONE;

	rep = xcb_query_tree_reply(g.conn, xcb_query_tree(g.conn, w), NULL);
	if (!rep)
		return XCB_WINDOW_NONE;
	children = xcb_query_tree_children(rep);
	n = (int)xcb_query_tree_children_length(rep);
	if (n > MAX_TREE_CHILDREN)
		n = MAX_TREE_CHILDREN;
	for (i = 0; i < n; i++) {
		if (property_present(g.conn, children[i], g.wm_state)) {
			found = children[i];
			break;
		}
		found = find_client_recursive(children[i], depth + 1);
		if (found != XCB_WINDOW_NONE)
			break;
	}
	free(rep);
	return found;
}

static void surface_associate(struct root_screen *s, struct surface *sf)
{
	if (sf->assoc_done)
		return;
	sf->client = find_client_recursive(sf->window, 0);
	sf->managed = sf->client != XCB_WINDOW_NONE;
	/* an undecorated root child is a managed client iff it carries
	 * its own WM_STATE */
	if (!sf->managed)
		sf->managed = property_present(g.conn, sf->window, g.wm_state);
	if (sf->client == XCB_WINDOW_NONE)
		sf->client = sf->window;
	/* client-owned properties (bypass, state, type, opaque region)
	 * need change notifications on the client, not just on the
	 * root child. Watch the client once per association */
	if (sf->client != sf->watched_client) {
		xcb_change_window_attributes(g.conn, sf->client,
					     XCB_CW_EVENT_MASK,
					     (const uint32_t[]){ XCB_EVENT_MASK_PROPERTY_CHANGE });
		sf->watched_client = sf->client;
	}
	/* association is stable for reparented clients. An unmapped
	 * window may reparent later, so settle only once mapped */
	if (sf->mapped || sf->client != sf->window)
		sf->assoc_done = true;
	surface_shape_watch(sf);
	(void)s;
}

/* shape events are a separate mask, this does not clobber the
 * caller's event-mask selections */
static void surface_shape_watch(struct surface *sf)
{
	xcb_shape_select_input(g.conn, sf->window, 1);
	if (sf->client != XCB_WINDOW_NONE && sf->client != sf->window)
		xcb_shape_select_input(g.conn, sf->client, 1);
}

static void surface_read_opacity(struct surface *sf)
{
	sf->opacity_valid = read_cardinal1(g.conn, sf->window,
					     g.net_wm_window_opacity,
					     &sf->opacity_raw);
	if (!sf->opacity_valid && g.cfg.detect_client_opacity
	    && sf->client != XCB_WINDOW_NONE && sf->client != sf->window)
		sf->opacity_valid = read_cardinal1(g.conn, sf->client,
					     g.net_wm_window_opacity,
					     &sf->opacity_raw);
}

static void surface_read_bypass(struct surface *sf)
{
	uint32_t v = 0;

	if (read_cardinal1(g.conn, sf->client != XCB_WINDOW_NONE ? sf->client
					      : sf->window,
			       g.net_wm_bypass_compositor, &v))
		sf->bypass_compositor = v;
	else
		sf->bypass_compositor = 0;
}

static void surface_read_gtk_frame_extents(struct surface *sf)
{
	xcb_window_t target = sf->client != XCB_WINDOW_NONE ? sf->client
							 : sf->window;

	sf->gtk_frame_extents_valid =
		read_format32(g.conn, target, g.gtk_frame_extents,
			      XCB_ATOM_CARDINAL, sf->gtk_frame_extents, 4, true) == 4;
}

static void surface_read_opaque_region(struct surface *sf)
{
	xcb_window_t target = sf->client != XCB_WINDOW_NONE ? sf->client : sf->window;
	uint32_t *region;
	int count = 0;

	region = opaque_region_parse(g.conn, target, &count);
	if (region) {
		memcpy(sf->opaque_region, region,
		       (size_t)count * 4 * sizeof(uint32_t));
		sf->opaque_region_count = count;
	} else {
		sf->opaque_region_count = 0;
	}
}

static void surface_read_type_state(struct surface *sf)
{
	xcb_window_t target = sf->client != XCB_WINDOW_NONE ? sf->client : sf->window;
	int i;

	sf->type_count = read_atom_list(g.conn, target, g.net_wm_window_type,
				      sf->type_atoms, MAX_TYPE_ATOMS);
	sf->state_count = read_atom_list(g.conn, target, g.net_wm_state,
				       sf->state_atoms, MAX_STATE_ATOMS);
	sf->fullscreen = false;
	for (i = 0; i < sf->state_count; i++) {
		if (sf->state_atoms[i] == g.net_wm_state_fullscreen) {
			sf->fullscreen = true;
			break;
		}
	}
}

static void surface_classify(struct surface *sf)
{
	bool has_type = sf->type_count > 0;
	int i;

	sf->cls = CLASS_REGULAR;
	for (i = 0; i < sf->type_count; i++) {
		if (sf->type_atoms[i] == g.type_dock) {
			sf->cls = CLASS_DOCK;
			return;
		}
		if (sf->type_atoms[i] == g.type_popup_menu
		    || sf->type_atoms[i] == g.type_dropdown_menu
		    || sf->type_atoms[i] == g.type_menu
		    || sf->type_atoms[i] == g.type_tooltip
		    || sf->type_atoms[i] == g.type_combo
		    || sf->type_atoms[i] == g.type_dnd) {
			sf->cls = CLASS_POPUP;
			return;
		}
		if (sf->type_atoms[i] == g.type_notification) {
			sf->cls = CLASS_NOTIFICATION;
			return;
		}
	}
	/* managed client frames and managed undecorated clients are
	 * regular even though frames are override-redirect */
	if (sf->managed)
		return;
	/* an untyped override-redirect window is not automatically a
	 * popup */
	if (!has_type && sf->override_redirect)
		sf->cls = CLASS_HELPER;
}

static void surface_refresh(struct root_screen *s, struct surface *sf)
{
	int old_w = sf->width, old_h = sf->height;

	sf->x = 0;
	sf->y = 0;
	sf->width = 0;
	sf->height = 0;

	{
		xcb_get_geometry_reply_t *geo;

		geo = xcb_get_geometry_reply(g.conn,
					      xcb_get_geometry(g.conn, sf->window),
					      NULL);
		if (geo) {
			sf->x = geo->x;
			sf->y = geo->y;
			sf->border_width = geo->border_width;
			sf->width = geo->width + 2 * geo->border_width;
			sf->height = geo->height + 2 * geo->border_width;
			sf->depth = geo->depth;
			free(geo);
		} else {
			sf->border_width = 0;
			sf->depth = 24;
		}
	}

	sf->override_redirect = false;
	sf->input_only = false;
	sf->visual = NULL;
	{
		xcb_get_window_attributes_reply_t *attr;

		attr = xcb_get_window_attributes_reply(g.conn,
					      xcb_get_window_attributes(g.conn, sf->window),
					      NULL);
		if (attr) {
			sf->mapped = attr->map_state == XCB_MAP_STATE_VIEWABLE;
			sf->override_redirect = attr->override_redirect != 0;
			sf->input_only = attr->_class == XCB_WINDOW_CLASS_INPUT_ONLY;
			sf->visual = find_visual_by_id(s->screen, attr->visual);
			free(attr);
		}
	}

	surface_associate(s, sf);
	{
		xcb_window_t target = sf->client != XCB_WINDOW_NONE ? sf->client
								  : sf->window;
		xcb_get_geometry_reply_t *geo;

		geo = xcb_get_geometry_reply(g.conn,
					      xcb_get_geometry(g.conn, target),
					      NULL);
		if (geo) {
			sf->client_width = geo->width;
			sf->client_height = geo->height;
			sf->client_border = (int)geo->border_width;
			free(geo);
		} else {
			sf->client_width = 0;
			sf->client_height = 0;
			sf->client_border = 0;
		}
		if (target == sf->window) {
			sf->client_root_x = sf->x;
			sf->client_root_y = sf->y;
		} else {
			xcb_translate_coordinates_reply_t *tr;

			tr = xcb_translate_coordinates_reply(g.conn,
				xcb_translate_coordinates(g.conn, target, s->root,
							  0, 0), NULL);
			if (tr) {
				sf->client_root_x = tr->dst_x;
				sf->client_root_y = tr->dst_y;
				free(tr);
			} else {
				sf->client_root_x = sf->x;
				sf->client_root_y = sf->y;
			}
		}
	}
	if (sf->props_dirty) {
		surface_read_type_state(sf);
		surface_classify(sf);
		surface_read_opacity(sf);
		surface_read_bypass(sf);
		surface_read_gtk_frame_extents(sf);
		surface_read_opaque_region(sf);
		sf->props_dirty = false;
	}
	sf->shape_rects_valid = false;
	sf->client_shape_valid = false;

	/* CompositeNameWindowPixmap storage is fixed at creation. A
	 * resized window needs a fresh hierarchy pixmap or the back
	 * buffer paints stale pixels at the new geometry. The resize is
	 * usually observed here (any restack refreshes geometry) and only
	 * sometimes via a ConfigureNotify for the surface itself */
	if (old_w != sf->width || old_h != sf->height) {
		if (sf->pixmap) {
			xcb_free_pixmap(g.conn, sf->pixmap);
			sf->pixmap = 0;
		}
		sf->pixmap_error = false;
		if (sf->mapped) {
			surface_init_pixmap(sf);
			if (sf->damage) {
				xcb_damage_destroy(g.conn, sf->damage);
				sf->damage = 0;
			}
			if (sf->client_damage) {
				xcb_damage_destroy(g.conn, sf->client_damage);
				sf->client_damage = 0;
			}
			surface_init_damage(sf);
		}
	}
	metrics_surface_state(s, sf, "refresh");
}

/* (re)create the hierarchy pixmap for a surface, checked */
static void surface_init_pixmap(struct surface *sf)
{
	xcb_pixmap_t pixmap;
	xcb_void_cookie_t cookie;
	xcb_generic_error_t *err;

	if (g.paused || g.cfg_suspended)
		return; /* root redirect is gone, no off-screen storage to name */

	if (sf->unredirected)
		return; /* an unredirected window has no off-screen storage */
	if (sf->pixmap_error)
		return; /* pinned until the next map/unredirect retry */
	if (sf->pixmap) {
		xcb_free_pixmap(g.conn, sf->pixmap);
		sf->pixmap = 0;
	}

	if (sf->input_only)
		return; /* InputOnly windows have no pixels to name */
	pixmap = xcb_generate_id(g.conn);
	cookie = xcb_composite_name_window_pixmap_checked(g.conn, sf->window, pixmap);
	err = xcb_request_check(g.conn, cookie);
	if (err) {
		debug_log("name_window_pixmap failed for 0x%x: error %d (%s)",
			  sf->window, err->error_code,
			  err->error_code == 8 ? "BadMatch" :
			  err->error_code == 9 ? "BadDrawable" :
			  err->error_code == 3 ? "BadWindow" : "other");
		free(err);
		sf->pixmap_error = true;
		return;
	}
	sf->pixmap = pixmap;
	debug_log("pixmap ok for 0x%x", sf->window);
}

static xcb_damage_damage_t damage_create(xcb_window_t window)
{
	xcb_damage_damage_t damage;
	xcb_void_cookie_t cookie;
	xcb_generic_error_t *err;

	damage = xcb_generate_id(g.conn);
	cookie = xcb_damage_create_checked(g.conn, damage, window,
					    XCB_DAMAGE_REPORT_LEVEL_DELTA_RECTANGLES);
	err = xcb_request_check(g.conn, cookie);
	if (err) {
		debug_log("damage create FAILED for 0x%x: error %d",
			  window, err->error_code);
		free(err);
		return 0;
	}
	debug_log("damage ok for 0x%x", window);
	return damage;
}

static void surface_init_damage(struct surface *sf)
{
	if (!sf->damage)
		sf->damage = damage_create(sf->window);
	if (!sf->client_damage && sf->client != XCB_WINDOW_NONE
	    && sf->client != sf->window)
		sf->client_damage = damage_create(sf->client);
}

/* allocate and initialise a surface without linking it into the
 * screen's list, which screen_restack() builds in stacking order */
static struct surface *surface_new(struct root_screen *s, xcb_window_t w)
{
	struct surface *sf = wmalloc(sizeof(*sf));

	sf->window = w;
	sf->pixmap = 0;
	sf->damage = 0;
	sf->mapped = false;
	sf->client = XCB_WINDOW_NONE;
	sf->unredirected = false;
	sf->interaction_state = INTERACTION_NONE;
	sf->interaction_from_ipc = false;
	sf->props_dirty = true;

	surface_refresh(s, sf);
	debug_log("surface_new 0x%x mapped=%d cls=%d geo=%dx%d+%d+%d",
		  (unsigned int)sf->window, (int)sf->mapped, (int)sf->cls,
		  sf->width, sf->height, sf->x, sf->y);
	if (sf->mapped) {
		surface_init_pixmap(sf);
		surface_init_damage(sf);
		/* select property changes for classification-relevant hints */
		xcb_change_window_attributes(g.conn, w, XCB_CW_EVENT_MASK,
				     (const uint32_t[]){ XCB_EVENT_MASK_PROPERTY_CHANGE });
		surface_shape_watch(sf);
	}
	metrics_surface_state(s, sf, "new");
	return sf;
}

/* select root events for stacking/geometry/map tracking, called once
 * per screen after subwindows are redirected */
static void screen_select_root_events(struct root_screen *s)
{
	xcb_void_cookie_t cookie;
	xcb_generic_error_t *error;

	cookie = xcb_change_window_attributes_checked(g.conn, s->root,
					   XCB_CW_EVENT_MASK,
					   (const uint32_t[]){
							   XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY
							   | XCB_EVENT_MASK_STRUCTURE_NOTIFY
							   | XCB_EVENT_MASK_PROPERTY_CHANGE
						   });
	error = xcb_request_check(g.conn, cookie);
	if (error) {
		debug_log("root event mask selection FAILED for screen %d: error %d (root 0x%x)",
			  s->number, error->error_code, s->root);
		free(error);
		return;
	}
	debug_log("root event mask selection ok for screen %d (root 0x%x)",
		  s->number, s->root);
}

static xcb_window_t *stacking_list(struct root_screen *s, int *out_n)
{
	xcb_query_tree_reply_t *rep;
	xcb_window_t *children;
	int n;

	*out_n = 0;
	rep = xcb_query_tree_reply(g.conn, xcb_query_tree(g.conn, s->root), NULL);
	if (!rep)
		return NULL;
	n = (int)xcb_query_tree_children_length(rep);
	if (n > MAX_TREE_CHILDREN) {
		free(rep);
		*out_n = -1;
		return NULL;
	}
	children = wmalloc((size_t)(n > 0 ? n : 1) * sizeof(xcb_window_t));
	if (n > 0)
		memcpy(children, xcb_query_tree_children(rep),
		       (size_t)n * sizeof(xcb_window_t));
	free(rep);
	*out_n = n;
	return children;
}

static void surfaces_free_all(struct root_screen *s)
{
	struct surface *sf = s->surfaces;

	s->surfaces = NULL;
	while (sf) {
		struct surface *dead = sf;

		sf = sf->next;
		surface_free(s, dead);
	}
}

/* rebuild the surfaces list from the root tree, revive mapped
 * entries, and drop vanished ones. The result is in stacking order
 * (bottom first). Newly discovered windows are fully initialized by
 * surface_new(). Only the surface associated with the causing event
 * (if any) is re-read afterwards. A surface can vanish from the tree
 * between the event and the refresh. In that case it is freed here
 * and focus must not be touched by the caller (returns false) */
static bool screen_restack(struct root_screen *s, struct surface *focus)
{
	xcb_window_t *children;
	struct surface *old, *new_list = NULL, *tail = NULL, *sf, *rest;
	bool focus_valid = false;
	int n, i;

	children = stacking_list(s, &n);
	if (!children) {
		if (n < 0) {
			/* too many root children to track, fail safe by
			 * dropping the redirection */
			if (!s->tree_overflow) {
				s->tree_overflow = true;
				soft_teardown(s);
				surfaces_free_all(s);
				fprintf(stderr, WMCOMPD_PROG
					": screen %d has more than %d root children, "
					"unredirected for safety\n",
					s->number, MAX_TREE_CHILDREN);
			}
		}
		return true;
	}
	if (s->tree_overflow) {
		s->tree_overflow = false;
		soft_resume(s);
	}

	old = s->surfaces;
	s->surfaces = NULL;

	for (i = 0; i < n; i++) {
		struct surface **pp = &old;

		while (*pp != NULL && (*pp)->window != children[i])
			pp = &(*pp)->next;
		if (*pp) {
			sf = *pp;
			*pp = sf->next;
		} else {
			sf = surface_new(s, children[i]);
		}
		sf->next = NULL;
		if (tail)
			tail->next = sf;
		else
			new_list = sf;
		tail = sf;
	}

	/* is the event's surface still in the tree (not vanished
	 * since the event)? New surfaces were initialized by
	 * surface_new() and need no further refresh */
	if (focus)
		for (sf = new_list; sf; sf = sf->next)
			if (sf == focus) {
				focus_valid = true;
				break;
			}

	/* drop entries whose windows are gone or unmapped */
	for (rest = old; rest;) {
		struct surface *dead = rest;

		rest = rest->next;
		if (dead->mapped) {
			damage_add_surface(s, dead);
			s->need_repaint = true;
		}
		surface_free(s, dead);
	}

	if (focus_valid) {
		bool was_mapped = focus->mapped;

		focus->shape_rects_valid = false;
		focus->client_shape_valid = false;
		surface_refresh(s, focus);
		if (!focus->mapped) {
			if (focus->pixmap) {
				xcb_free_pixmap(g.conn, focus->pixmap);
				focus->pixmap = 0;
			}
			if (focus->damage) {
				xcb_damage_destroy(g.conn, focus->damage);
				focus->damage = 0;
			}
			if (focus->client_damage) {
				xcb_damage_destroy(g.conn, focus->client_damage);
				focus->client_damage = 0;
			}
			focus->interaction_state = INTERACTION_NONE;
		} else {
			if (!was_mapped)
				focus->pixmap_error = false;
			if (!focus->pixmap)
				surface_init_pixmap(focus);
			if (!focus->damage)
				surface_init_damage(focus);
			if (!was_mapped)
				xcb_change_window_attributes(g.conn, focus->window,
						     XCB_CW_EVENT_MASK,
						     (const uint32_t[]){ XCB_EVENT_MASK_PROPERTY_CHANGE });
			surface_shape_watch(focus);
		}
	}
	s->surfaces = new_list;

	wfree(children);
	return focus_valid || !focus;
}

/* ---- opacity ------------------------------------------------------- */

/* effective paint opacity for a surface: base is the value the frame
 * carries (the WM already folded in any user override), factors apply
 * once each. Dock, popup and WM helper windows do not get the
 * inactive rule. Returns 1.0 when fully opaque */
static double surface_opacity(struct root_screen *s, const struct surface *sf)
{
	uint64_t a = sf->opacity_valid ? sf->opacity_raw : 0xffffffffULL;

	/* rules: popup, interaction move/resize, inactive regular */
	if ((sf->cls == CLASS_POPUP || sf->cls == CLASS_NOTIFICATION)
	    && g.cfg.popup_opacity < 100)
		a = a * (uint64_t)g.cfg.popup_opacity / 100;
	if (sf->interaction_state == INTERACTION_MOVE && g.cfg.move_opacity < 100)
		a = a * (uint64_t)g.cfg.move_opacity / 100;
	if (sf->interaction_state == INTERACTION_RESIZE && g.cfg.resize_opacity < 100)
		a = a * (uint64_t)g.cfg.resize_opacity / 100;
	if (sf->cls == CLASS_REGULAR && sf->window != s->active_window
	    && g.cfg.inactive_opacity < 100
	    && !sf->fullscreen && g.cfg.inactive_dim == 0)
		a = a * (uint64_t)g.cfg.inactive_opacity / 100;

	/* dock and WM helpers are exempt from the inactive rule */
	return (double)a / 4294967295.0;
}

/* dim instead of fade: when InactiveDim > 0, an inactive regular
 * window keeps full alpha and its RGB is darkened toward black at
 * paint time. Shares the exact rule predicate with the InactiveOpacity
 * factor, which it replaces in that case */
static bool surface_inactive_dim(const struct root_screen *s,
				 const struct surface *sf, double *out_dim)
{
	if (g.cfg.inactive_dim <= 0)
		return false;
	if (sf->cls != CLASS_REGULAR || sf->window == s->active_window)
		return false;
	if (sf->fullscreen)
		return false;
	if (out_dim)
		*out_dim = (double)g.cfg.inactive_dim / 100.0;
	return true;
}

/* extents describe client-drawn margins in the client's coordinate
 * space, so validate them against the client geometry. An undecorated
 * root child doubles as its own client, whose geometry on the wire
 * excludes the border */
static void surface_client_geometry(const struct surface *sf,
				     int *cw, int *ch)
{
	if (sf->client != XCB_WINDOW_NONE && sf->client != sf->window) {
		*cw = sf->client_width;
		*ch = sf->client_height;
		return;
	}
	*cw = sf->width - 2 * sf->border_width;
	*ch = sf->height - 2 * sf->border_width;
}

/* shadow rule for the class, returns true when shadows apply */
static bool surface_show_shadow(const struct surface *sf)
{
	const uint32_t *ext = sf->gtk_frame_extents;
	int cw, ch;

	surface_client_geometry(sf, &cw, &ch);
	if (sf->depth == 32 && sf->gtk_frame_extents_valid
	    && cw > 0 && ch > 0
	    && (ext[0] || ext[1] || ext[2] || ext[3])
	    && (uint64_t)ext[0] + ext[1] < (uint64_t)cw
	    && (uint64_t)ext[2] + ext[3] < (uint64_t)ch)
		return false;
	switch (sf->cls) {
	case CLASS_REGULAR:
		return g.cfg.show_frame_shadow;
	case CLASS_DOCK:
		return g.cfg.show_dock_shadow;
	case CLASS_POPUP:
		return g.cfg.show_popup_shadow;
	case CLASS_NOTIFICATION:
		return g.cfg.show_notification_shadow;
	case CLASS_HELPER:
	default:
		return false;
	}
}

/* ---- damage regions ------------------------------------------------ */

static bool damage_regions_usable(const struct root_screen *s)
{
	return g.cfg.use_damage
	       && g.xfixes_event_base >= 0
	       && s->damage_region != XCB_XFIXES_REGION_NONE;
}

/* Drain the window damage object into the screen region. The X server
 * coalesces damage between DamageNotify events, so the single rect in
 * the event stream is not authoritative: consume the whole accumulated
 * region atomically or bursts of draws get lost. Window-local rects are
 * translated by (ox, oy) into root coordinates. Falls back to a full
 * repaint when damage regions are unusable */
static void damage_consume(struct root_screen *s, xcb_damage_damage_t damage,
			   int ox, int oy)
{
	if (!damage_regions_usable(s)) {
		s->damage_full = true;
		xcb_damage_subtract(g.conn, damage, XCB_XFIXES_REGION_NONE,
				    XCB_XFIXES_REGION_NONE);
		return;
	}
	if (s->damage_full) {
		/* already painting everything; just drain the object so it
		 * does not accumulate */
		xcb_damage_subtract(g.conn, damage, XCB_XFIXES_REGION_NONE,
				    XCB_XFIXES_REGION_NONE);
		return;
	}
	xcb_damage_subtract(g.conn, damage, XCB_XFIXES_REGION_NONE,
			    s->damage_scratch);
	if (ox || oy)
		xcb_xfixes_translate_region(g.conn, s->damage_scratch, ox, oy);
	xcb_xfixes_union_region(g.conn, s->damage_scratch, s->damage_region,
				s->damage_region);
}

static void damage_add_full(struct root_screen *s)
{
	s->damage_full = true;
}

static void damage_add_rects(struct root_screen *s,
			     const xcb_rectangle_t *rects, int n)
{
	if (!damage_regions_usable(s)) {
		s->damage_full = true;
		return;
	}
	if (s->damage_full || n <= 0)
		return;
	xcb_xfixes_set_region(g.conn, s->damage_scratch, (uint32_t)n, rects);
	xcb_xfixes_union_region(g.conn, s->damage_region, s->damage_scratch,
				s->damage_region);
}

/* clip one root-space rectangle to the screen before it enters the
 * region, so off-screen geometry cannot grow the server-side region */
static void damage_add_rect(struct root_screen *s, int x, int y, int w, int h)
{
	xcb_rectangle_t r;
	long long x2, y2;
	int x1, y1;

	if (w <= 0 || h <= 0)
		return;
	if (!damage_regions_usable(s)) {
		s->damage_full = true;
		return;
	}
	if (s->damage_full)
		return;

	x1 = x;
	y1 = y;
	x2 = (long long)x + w;
	y2 = (long long)y + h;
	if (x1 < 0)
		x1 = 0;
	if (y1 < 0)
		y1 = 0;
	if (x2 > s->width)
		x2 = s->width;
	if (y2 > s->height)
		y2 = s->height;
	if (x2 <= x1 || y2 <= y1)
		return;

	r.x = (int16_t)x1;
	r.y = (int16_t)y1;
	r.width = (uint16_t)(x2 - x1);
	r.height = (uint16_t)(y2 - y1);
	damage_add_rects(s, &r, 1);
}

/* conservative extent for a window whose current class may already be
 * gone: the body plus the full shadow mask rectangle */
static void damage_add_box(struct root_screen *s, int x, int y, int w, int h)
{
	if (w <= 0 || h <= 0)
		return;
	damage_add_rect(s, x, y, w, h);
	if (g.cfg.shadow_opacity > 0
	    && w > WMC_SHADOW_RADIUS && h > WMC_SHADOW_RADIUS) {
		damage_add_rect(s, x - WMC_SHADOW_RADIUS + g.cfg.shadow_offset_x,
				y - WMC_SHADOW_RADIUS + g.cfg.shadow_offset_y,
				w + 2 * WMC_SHADOW_RADIUS,
				h + 2 * WMC_SHADOW_RADIUS);
	}
}

static void damage_add_surface(struct root_screen *s, const struct surface *sf)
{
	if (!sf)
		return;
	if (sf->width <= 0 || sf->height <= 0)
		return;
	damage_add_rect(s, sf->x, sf->y, sf->width, sf->height);
	if (surface_show_shadow(sf) && g.cfg.shadow_opacity > 0
	    && sf->width > WMC_SHADOW_RADIUS && sf->height > WMC_SHADOW_RADIUS) {
		damage_add_rect(s,
				sf->x - WMC_SHADOW_RADIUS + g.cfg.shadow_offset_x,
				sf->y - WMC_SHADOW_RADIUS + g.cfg.shadow_offset_y,
				sf->width + 2 * WMC_SHADOW_RADIUS,
				sf->height + 2 * WMC_SHADOW_RADIUS);
	}
}

static void damage_add_all_surfaces(struct root_screen *s)
{
	struct surface *sf;

	for (sf = s->surfaces; sf; sf = sf->next)
		if (sf->mapped)
			damage_add_surface(s, sf);
}

/* throw the accumulated damage away. Used only on suppression paths
 * whose recovery forces a full repaint */
static void damage_discard(struct root_screen *s)
{
	if (s->damage_region)
		xcb_xfixes_set_region(g.conn, s->damage_region, 0, NULL);
	if (s->frame_region)
		xcb_xfixes_set_region(g.conn, s->frame_region, 0, NULL);
	s->damage_full = false;
}

static void damage_region_init(struct root_screen *s)
{
	if (g.xfixes_event_base < 0)
		return;
	s->damage_region = xcb_generate_id(g.conn);
	s->damage_scratch = xcb_generate_id(g.conn);
	s->frame_region = xcb_generate_id(g.conn);
	s->swap_region = xcb_generate_id(g.conn);
	xcb_xfixes_create_region(g.conn, s->damage_region, 0, NULL);
	xcb_xfixes_create_region(g.conn, s->damage_scratch, 0, NULL);
	xcb_xfixes_create_region(g.conn, s->frame_region, 0, NULL);
	xcb_xfixes_create_region(g.conn, s->swap_region, 0, NULL);
}

static void damage_region_destroy(struct root_screen *s)
{
	if (s->damage_region)
		xcb_xfixes_destroy_region(g.conn, s->damage_region);
	if (s->damage_scratch)
		xcb_xfixes_destroy_region(g.conn, s->damage_scratch);
	if (s->frame_region)
		xcb_xfixes_destroy_region(g.conn, s->frame_region);
	if (s->swap_region)
		xcb_xfixes_destroy_region(g.conn, s->swap_region);
	s->damage_region = XCB_XFIXES_REGION_NONE;
	s->damage_scratch = XCB_XFIXES_REGION_NONE;
	s->frame_region = XCB_XFIXES_REGION_NONE;
	s->swap_region = XCB_XFIXES_REGION_NONE;
}

/* Fetch and consume the accumulated region. Fragmented damage is painted
 * as one bounding box to avoid expensive Cairo clips. */
static int damage_fetch_rects(struct root_screen *s, xcb_rectangle_t *out,
			      int max)
{
	xcb_xfixes_fetch_region_reply_t *rep;
	xcb_rectangle_t *rects;
	int n, i;

	rep = xcb_xfixes_fetch_region_reply(g.conn,
				      xcb_xfixes_fetch_region(g.conn, s->damage_region), NULL);
	if (!rep)
		return -1;
	n = xcb_xfixes_fetch_region_rectangles_length(rep);
	if (n > 0) {
		/* subtract exactly what we fetched, not the whole region, so
		 * damage that arrives while we paint is kept for the next
		 * frame instead of being discarded */
		xcb_xfixes_set_region(g.conn, s->damage_scratch, (uint32_t)n,
				      xcb_xfixes_fetch_region_rectangles(rep));
		xcb_xfixes_subtract_region(g.conn, s->damage_region,
					    s->damage_scratch, s->damage_region);
	} else {
		xcb_xfixes_set_region(g.conn, s->damage_region, 0, NULL);
		xcb_xfixes_set_region(g.conn, s->frame_region, 0, NULL);
	}
	rects = xcb_xfixes_fetch_region_rectangles(rep);
	if (n <= 0 || !rects) {
		free(rep);
		return 0;
	}
	if (n > max || n > MAX_DAMAGE_PAINT_RECTS) {
		int x1 = s->width, y1 = s->height;
		int x2 = 0, y2 = 0;

		for (i = 0; i < n; i++) {
			int rx2 = rects[i].x + rects[i].width;
			int ry2 = rects[i].y + rects[i].height;

			if (rects[i].x < x1)
				x1 = rects[i].x;
			if (rects[i].y < y1)
				y1 = rects[i].y;
			if (rx2 > x2)
				x2 = rx2;
			if (ry2 > y2)
				y2 = ry2;
		}
		if (x1 < 0)
			x1 = 0;
		if (y1 < 0)
			y1 = 0;
		if (x2 > s->width)
			x2 = s->width;
		if (y2 > s->height)
			y2 = s->height;
		if (x2 <= x1 || y2 <= y1) {
			xcb_xfixes_set_region(g.conn, s->frame_region, 0, NULL);
			free(rep);
			return 0;
		}
		if (x1 > INT16_MAX || y1 > INT16_MAX
		    || x2 - x1 > UINT16_MAX || y2 - y1 > UINT16_MAX) {
			free(rep);
			return -1;
		}
		out[0].x = (int16_t)x1;
		out[0].y = (int16_t)y1;
		out[0].width = (uint16_t)(x2 - x1);
		out[0].height = (uint16_t)(y2 - y1);
		n = 1;
	} else {
		memcpy(out, rects, (size_t)n * sizeof(*out));
	}
	xcb_xfixes_set_region(g.conn, s->frame_region, (uint32_t)n, out);
	free(rep);
	return n;
}

/* mark the whole root as missed by the next-to-paint back buffer */
static void damage_swap_full(struct root_screen *s)
{
	xcb_rectangle_t r;

	if (s->swap_region == XCB_XFIXES_REGION_NONE)
		return;
	r.x = 0;
	r.y = 0;
	r.width = (uint16_t)s->width;
	r.height = (uint16_t)s->height;
	xcb_xfixes_set_region(g.conn, s->swap_region, 1, &r);
}

/* fetch the region the next-to-paint back buffer missed. Returns -1 on
 * fetch failure or when the rect count exceeds the cap (the caller then
 * falls back to a full repaint); the region is left untouched */
static int damage_swap_fetch_rects(struct root_screen *s,
				   xcb_rectangle_t *out, int max)
{
	xcb_xfixes_fetch_region_reply_t *rep;
	const xcb_rectangle_t *rects;
	int n;

	rep = xcb_xfixes_fetch_region_reply(g.conn,
				      xcb_xfixes_fetch_region(g.conn, s->swap_region), NULL);
	if (!rep)
		return -1;
	n = xcb_xfixes_fetch_region_rectangles_length(rep);
	rects = xcb_xfixes_fetch_region_rectangles(rep);
	if (n > max || (n > 0 && !rects)) {
		free(rep);
		return -1;
	}
	if (n > 0)
		memcpy(out, rects, (size_t)n * sizeof(*out));
	free(rep);
	return n;
}

static void clip_to_rects(cairo_t *cr, const xcb_rectangle_t *rects, int n)
{
	int i;

	if (n <= 0) {
		cairo_reset_clip(cr);
		return;
	}
	for (i = 0; i < n; i++)
		cairo_rectangle(cr, rects[i].x, rects[i].y,
				rects[i].width, rects[i].height);
	cairo_clip(cr);
}

/* ---- wallpaper ---------------------------------------------------- */

static void wallpaper_drop(struct root_screen *s)
{
	if (s->wallpaper_cairo) {
		cairo_surface_destroy(s->wallpaper_cairo);
		s->wallpaper_cairo = NULL;
	}
	s->wallpaper_pixmap = 0;
}

static int mask_shift(uint32_t m)
{
	int s = 0;

	if (!m)
		return -1;
	while (!(m & 1u)) {
		m >>= 1;
		s++;
	}
	return s;
}

static int mask_bits(uint32_t m)
{
	int n = 0;

	while (m) {
		n += (int)(m & 1u);
		m >>= 1;
	}
	return n;
}

static uint32_t pixel_to_rgb888(const xcb_visualtype_t *visual, uint32_t pixel)
{
	uint32_t masks[3];
	uint32_t out = 0;
	int ch;

	masks[0] = visual ? visual->red_mask : 0xff0000u;
	masks[1] = visual ? visual->green_mask : 0x00ff00u;
	masks[2] = visual ? visual->blue_mask : 0x0000ffu;
	for (ch = 0; ch < 3; ch++) {
		int shift, bits;
		uint32_t val, max;

		if (!masks[ch])
			continue;
		shift = mask_shift(masks[ch]);
		bits = mask_bits(masks[ch]);
		max = bits >= 32 ? 0xffffffffu : ((1u << bits) - 1u);
		val = (pixel & masks[ch]) >> shift;
		if (bits >= 8)
			val >>= bits - 8;
		else
			val = val * 255u / max;
		out = (out << 8) | (val & 0xff);
	}
	return out;
}

/* (re)load the wallpaper surface from _XROOTPMAP_ID or fall back to
 * the root background pixel */
static void wallpaper_reload(struct root_screen *s)
{
	xcb_get_property_reply_t *rep;
	xcb_get_property_cookie_t cookie;
	xcb_pixmap_t pix = 0;

	damage_add_full(s);
	wallpaper_drop(s);

	cookie = xcb_get_property(g.conn, 0, s->root, g.xrootpmap, XCB_ATOM_PIXMAP, 0, 1);
	rep = xcb_get_property_reply(g.conn, cookie, NULL);
	if (rep) {
		if (rep->type == XCB_ATOM_PIXMAP && rep->format == 32
		    && rep->value_len == 1) {
			xcb_pixmap_t *p = xcb_get_property_value(rep);

			if (p)
				pix = *p;
		}
		free(rep);
	}

	if (pix) {
		xcb_generic_error_t *err = NULL;
		xcb_get_geometry_reply_t *geo;

		/* the pixmap id comes from a client-writable property; it
		 * may be stale or a drawable of a different depth */
		geo = xcb_get_geometry_reply(g.conn,
					      xcb_get_geometry(g.conn, pix),
					      &err);
		if (!geo || err)
			pix = 0;
		else if (geo->depth != s->screen->root_depth)
			pix = 0;
		free(geo);
		free(err);
	}

	if (pix) {
		cairo_surface_t *cs;

		cs = cairo_xcb_surface_create(g.conn, pix, s->root_visual,
					      s->width, s->height);
		if (cairo_surface_status(cs) == CAIRO_STATUS_SUCCESS) {
			s->wallpaper_pixmap = pix;
			s->wallpaper_cairo = cs;
			return;
		}
		cairo_surface_destroy(cs);
	}

	/* no protocol way to read a foreign client's CWBackPixel,
	 * missing or malformed color property means black */
	s->root_bg_pixel = 0;
	{
		uint32_t p = 0;

		if (read_cardinal1(g.conn, s->root, g.xrootcolorpixel, &p))
			s->root_bg_pixel = pixel_to_rgb888(s->root_visual, p);
		else
			debug_log("screen %d: no _XROOTPMAP_ID or _XROOTCOLOR_PIXEL, compositing solid black",
				  s->number);
	}
}

/* ---- occlusion culling ------------------------------------------- */

/* exact: does the union of rects cover the target rectangle, via
 * horizontal strips identical to opaque_region_covers */
static bool occ_rects_cover(const struct occ_rect *rects, int n,
			    int64_t x, int64_t y, int64_t w, int64_t h)
{
	struct span { int64_t x1, y1, x2, y2; } strips[4 * OCC_MAX_RECTS + 2];
	int nstrips = 1, i;

	if (w <= 0 || h <= 0)
		return true;
	strips[0].x1 = x;
	strips[0].y1 = y;
	strips[0].x2 = x + w;
	strips[0].y2 = y + h;
	for (i = 0; i < n && nstrips > 0; i++) {
		int64_t rx1 = rects[i].x, ry1 = rects[i].y;
		int64_t rx2 = rx1 + rects[i].w, ry2 = ry1 + rects[i].h;
		int j;

		if (rects[i].w <= 0 || rects[i].h <= 0)
			continue;
		for (j = 0; j < nstrips; j++) {
			struct span sp = strips[j];
			int64_t ix1, ix2;

			if (rx2 <= sp.x1 || rx1 >= sp.x2 || ry2 <= sp.y1 || ry1 >= sp.y2)
				continue;
			strips[j] = strips[nstrips - 1];
			nstrips--;
			j--;
			if (sp.x1 < rx1) {
				strips[nstrips].x1 = sp.x1; strips[nstrips].x2 = rx1;
				strips[nstrips].y1 = sp.y1; strips[nstrips].y2 = sp.y2;
				nstrips++;
			}
			if (sp.x2 > rx2) {
				strips[nstrips].x1 = rx2; strips[nstrips].x2 = sp.x2;
				strips[nstrips].y1 = sp.y1; strips[nstrips].y2 = sp.y2;
				nstrips++;
			}
			ix1 = rx1 > sp.x1 ? rx1 : sp.x1;
			ix2 = rx2 < sp.x2 ? rx2 : sp.x2;
			if (sp.y1 < ry1) {
				strips[nstrips].x1 = ix1; strips[nstrips].x2 = ix2;
				strips[nstrips].y1 = sp.y1; strips[nstrips].y2 = ry1;
				nstrips++;
			}
			if (sp.y2 > ry2) {
				strips[nstrips].x1 = ix1; strips[nstrips].x2 = ix2;
				strips[nstrips].y1 = ry2; strips[nstrips].y2 = sp.y2;
				nstrips++;
			}
			if (nstrips >= (int)(sizeof(strips) / sizeof(strips[0])) - 2)
				return false; /* too complex, treat as not covered */
		}
	}
	return nstrips == 0;
}

/* whole-surface shortcut, the upper's validated opaque pixels must
 * cover the lower's body plus enabled shadow extent */
static bool surface_occluded_by(struct root_screen *scr,
				struct surface *lower,
				struct surface *upper)
{
	struct occ_rect orects[OCC_MAX_RECTS];
	int on;
	int64_t lx = lower ? (int64_t)lower->x : 0;
	int64_t ly = lower ? (int64_t)lower->y : 0;
	int64_t lw = lower ? (int64_t)lower->width : 0;
	int64_t lh = lower ? (int64_t)lower->height : 0;

	if (!lower || !upper || lower == upper)
		return false;
	if (upper->width <= 0 || upper->height <= 0)
		return false;
	if (surface_show_shadow(lower) && g.cfg.shadow_opacity > 0
	    && lower->width > WMC_SHADOW_RADIUS
	    && lower->height > WMC_SHADOW_RADIUS) {
		lx = (int64_t)lower->x - WMC_SHADOW_RADIUS + g.cfg.shadow_offset_x;
		ly = (int64_t)lower->y - WMC_SHADOW_RADIUS + g.cfg.shadow_offset_y;
		lw = (int64_t)lower->width + 2 * WMC_SHADOW_RADIUS;
		lh = (int64_t)lower->height + 2 * WMC_SHADOW_RADIUS;
	}
	on = surface_opaque_rects(scr, upper, orects, OCC_MAX_RECTS);
	if (on <= 0)
		return false;
	return occ_rects_cover(orects, on, lx, ly, lw, lh);
}

/* ---- back buffer / present ---------------------------------------- */

static void backbuf_drop(struct root_screen *s)
{
	int i;

	for (i = 0; i < BACKBUF_COUNT; i++) {
		if (s->backbuf_cairo[i]) {
			cairo_surface_destroy(s->backbuf_cairo[i]);
			s->backbuf_cairo[i] = NULL;
		}
		if (s->backbuf[i]) {
			xcb_free_pixmap(g.conn, s->backbuf[i]);
			s->backbuf[i] = 0;
		}
		s->buf_painted[i] = false;
	}
	if (s->root_cairo) {
		cairo_surface_destroy(s->root_cairo);
		s->root_cairo = NULL;
	}
	s->root_cairo_visual = NULL;
	s->backbuf_index = 0;
}

static bool backbuf_ensure(struct root_screen *s)
{
	xcb_pixmap_t pixmap;
	cairo_surface_t *cs;
	int i;

	for (i = 0; i < BACKBUF_COUNT; i++) {
		if (s->backbuf[i] && s->backbuf_cairo[i])
			continue;
		pixmap = xcb_generate_id(g.conn);
		xcb_create_pixmap(g.conn, s->screen->root_depth, pixmap, s->root,
				   (uint16_t)s->width, (uint16_t)s->height);
		cs = cairo_xcb_surface_create(g.conn, pixmap, s->root_visual,
					       s->width, s->height);
		if (cairo_surface_status(cs) != CAIRO_STATUS_SUCCESS) {
			cairo_surface_destroy(cs);
			xcb_free_pixmap(g.conn, pixmap);
			backbuf_drop(s);
			return false;
		}
		s->backbuf[i] = pixmap;
		s->backbuf_cairo[i] = cs;
		s->buf_painted[i] = false;
	}
	return true;
}

#ifdef HAVE_XCB_PRESENT
static void present_select(struct root_screen *s)
{
	xcb_present_query_capabilities_reply_t *cr;
	uint32_t capabilities = 0;
	xcb_present_event_t eid = xcb_generate_id(g.conn);

	cr = xcb_present_query_capabilities_reply(g.conn,
							xcb_present_query_capabilities(g.conn,
										   s->root),
							NULL);
	if (cr) {
		capabilities = cr->capabilities;
		free(cr);
	}
	if (capabilities == 0) {
		debug_log("screen %d: present capabilities are empty, "
			  "using refresh-limited fallback", s->number);
		s->present_ok = false;
		return;
	}
	s->present_ok = true;
	s->present_drain = false;
	s->present_drain_deadline = 0;

	debug_log("screen %d: present capabilities 0x%x", s->number, capabilities);
	s->present_eid = eid;
	xcb_present_select_input(g.conn, eid, s->root,
				  XCB_PRESENT_EVENT_MASK_COMPLETE_NOTIFY);
}

static bool present_pixmap(struct root_screen *s, int buffer,
			   xcb_xfixes_region_t region)
{
	uint32_t serial;
	long long now;

	if (s->present_outstanding || !s->backbuf[buffer])
		return false;

	serial = ++s->present_serial;
	if (serial == 0)
		serial = ++s->present_serial;
	/* valid=None tells the driver the whole pixmap is valid, which
	 * paint_screen guarantees by repainting the swap damage (the
	 * areas the buffer missed while the other one was presented).
	 * The driver may then flip the whole buffer and may present any
	 * valid area at its discretion, so the buffer must match the
	 * front everywhere outside the update region */
	xcb_present_pixmap(g.conn, s->root, s->backbuf[buffer], serial,
			   XCB_NONE, region,
			   0, 0, XCB_NONE, XCB_NONE, XCB_NONE,
			   XCB_PRESENT_OPTION_NONE,
			   0, 0, 0, 0, NULL);
	s->present_outstanding = true;
	now = monotonic_ms();
	s->present_wait_deadline = now + 500;
	if (g.opt_metrics) {
		s->present_started_ms = now;
		s->present_damage_ms = s->damage_pending_ms;
		s->damage_pending_ms = 0;
		metrics_log("event=present_queued screen=%d serial=%u buffer=%d "
			    "damage_age_ms=%lld", s->number, serial, buffer,
			    s->present_damage_ms ? now - s->present_damage_ms : -1LL);
	}
	debug_log("screen %d: presented backbuf %d serial %u",
		  s->number, buffer, serial);
	return true;
}
#endif

/* ---- painting ------------------------------------------------------ */

struct occlusion_ctx {
	int x, y, w, h;
	bool usable;		/* effectively fully opaque and simple */
};

/* cached depth-32 visual per screen */
static xcb_visualtype_t *pick_visual(struct root_screen *s,
				     const struct surface *sf)
{
	if (sf->visual)
		return sf->visual;
	if (sf->depth == 32 && s->argb_visual)
		return s->argb_visual;
	return s->root_visual;
}

/* locate a visual pointer by id on this screen */
static xcb_visualtype_t *find_visual_by_id(xcb_screen_t *screen,
					   xcb_visualid_t id)
{
	xcb_depth_iterator_t di;

	di = xcb_screen_allowed_depths_iterator(screen);
	for (; di.rem; xcb_depth_next(&di)) {
		xcb_visualtype_iterator_t vi = xcb_depth_visuals_iterator(di.data);

		for (; vi.rem; xcb_visualtype_next(&vi))
			if (vi.data->visual_id == id)
				return vi.data;
	}
	return NULL;
}

/* locate a depth-32 visual on the screen (RENDER-capable, the class
 * is not checked: any 32bpp direct-color visual works for compositing
 * ARGB windows) */
static xcb_visualtype_t *find_argb_visual(xcb_screen_t *screen)
{
	xcb_depth_iterator_t di;

	di = xcb_screen_allowed_depths_iterator(screen);
	for (; di.rem; xcb_depth_next(&di)) {
		if (di.data->depth != 32)
			continue;
		{
			xcb_visualtype_iterator_t vi = xcb_depth_visuals_iterator(di.data);

			for (; vi.rem; xcb_visualtype_next(&vi)) {
				/* prefer a TrueColor-ish 32bpp visual */
				return vi.data;
			}
		}
	}
	return NULL;
}

static void paint_wallpaper(struct root_screen *s, cairo_t *cr)
{
	cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
	if (s->wallpaper_cairo) {
		cairo_set_source_surface(cr, s->wallpaper_cairo, 0, 0);
		cairo_paint(cr);
		return;
	}
	{
		uint32_t p = s->root_bg_pixel;

		cairo_set_source_rgb(cr,
				    ((double)((p >> 16) & 0xff)) / 255.0,
				    ((double)((p >> 8) & 0xff)) / 255.0,
				    ((double)(p & 0xff)) / 255.0);
		cairo_paint(cr);
	}
}

/* an unshaped window reports a synthetic bounding rect that falls short
 * of the border box by a column and a row, use the full interior rect */
static xcb_rectangle_t *shape_interior_rect(int iw, int ih, int *count_out)
{
	xcb_rectangle_t *out;

	*count_out = 0;
	if (iw <= 0 || ih <= 0)
		return NULL;
	out = wmalloc(sizeof(*out));
	out->x = 0;
	out->y = 0;
	out->width = (uint16_t)iw;
	out->height = (uint16_t)ih;
	*count_out = 1;
	return out;
}

/* NULL with zero count means a configured-empty shape: the server
 * renders the window nowhere, so it must not paint or occlude. Server
 * rects are clipped to the interior: a shape must not grow past its
 * window. A failed query falls back to the full interior rect */
static xcb_rectangle_t *shape_get_rects(xcb_window_t w, int iw, int ih,
				   int *count_out)
{
	xcb_shape_get_rectangles_reply_t *rep;
	xcb_rectangle_t *rects, *out;
	bool extents_known = false;
	bool shaped = false;
	int n, i, kept = 0;

	*count_out = 0;
	if (g.shape_event_base >= 0) {
		xcb_shape_query_extents_cookie_t eck;
		xcb_shape_query_extents_reply_t *q;

		eck = xcb_shape_query_extents(g.conn, w);
		q = xcb_shape_query_extents_reply(g.conn, eck, NULL);
		if (q) {
			shaped = q->bounding_shaped != 0;
			extents_known = true;
			free(q);
		}
	}
	if (extents_known && !shaped)
		return shape_interior_rect(iw, ih, count_out);
	rep = xcb_shape_get_rectangles_reply(g.conn,
				      xcb_shape_get_rectangles(g.conn, w,
					       XCB_SHAPE_SK_BOUNDING),
				      NULL);
	if (!rep)
		return shape_interior_rect(iw, ih, count_out);
	rects = xcb_shape_get_rectangles_rectangles(rep);
	n = xcb_shape_get_rectangles_rectangles_length(rep);
	if (n <= 0) {
		free(rep);
		if (extents_known)
			return NULL;
		return shape_interior_rect(iw, ih, count_out);
	}
	out = wmalloc((size_t)n * sizeof(*out));
	for (i = 0; i < n; i++) {
		int64_t x1 = rects[i].x, y1 = rects[i].y;
		int64_t x2 = x1 + rects[i].width, y2 = y1 + rects[i].height;

		if (x1 < 0)
			x1 = 0;
		if (y1 < 0)
			y1 = 0;
		if (x2 > iw)
			x2 = iw;
		if (y2 > ih)
			y2 = ih;
		if (x2 <= x1 || y2 <= y1)
			continue;
		out[kept].x = (int16_t)x1;
		out[kept].y = (int16_t)y1;
		out[kept].width = (uint16_t)(x2 - x1);
		out[kept].height = (uint16_t)(y2 - y1);
		kept++;
	}
	free(rep);
	if (kept == 0) {
		wfree(out);
		if (extents_known)
			return NULL;
		return shape_interior_rect(iw, ih, count_out);
	}
	*count_out = kept;
	return out;
}

/* true when bounding shape is exactly the interior rect, i.e. unshaped */
static bool shape_rects_full(const xcb_rectangle_t *vrects, int vn,
			     int iw, int ih)
{
	return vn == 1 && vrects[0].x == 0 && vrects[0].y == 0
	       && (int)vrects[0].width == iw && (int)vrects[0].height == ih;
}

/* effective visible region, relative to the window's interior origin
 * (the same coordinate space the server uses for ShapeRectangles and
 * Damage areas). Callers add the interior origin (sf->x + sf->border_width)
 * to reach root space. Returns the cached complete list; *count_out
 * gets the entry count and 0 with a NULL return when the shape could
 * not be read. Rects are cached on the surface and refreshed at
 * surface_refresh() and on ShapeNotify */
static const xcb_rectangle_t *surface_visible_rects(struct surface *sf,
						    int *count_out)
{
	if (!sf->shape_rects_valid) {
		wfree(sf->shape_rects);
		sf->shape_rects = shape_get_rects(sf->window,
					      (int)sf->width - 2 * sf->border_width,
					      (int)sf->height - 2 * sf->border_width,
					      &sf->shape_rect_count);
		sf->shape_rects_valid = true;
	}
	*count_out = sf->shape_rect_count;
	return sf->shape_rects;
}

static const xcb_rectangle_t *client_visible_rects(struct surface *sf,
						   int *count_out)
{
	if (!sf->client_shape_valid) {
		wfree(sf->client_shape_rects);
		sf->client_shape_rects = shape_get_rects(sf->client,
						    sf->client_width, sf->client_height,
						    &sf->client_shape_count);
		sf->client_shape_valid = true;
	}
	*count_out = sf->client_shape_count;
	return sf->client_shape_rects;
}

/* clip one root-space rectangle to the screen and append it */
static int opaque_rect_emit(struct root_screen *s, struct occ_rect *out,
			     int count, int max, int64_t x1, int64_t y1,
			     int64_t x2, int64_t y2)
{
	if (count >= max)
		return count;
	if (x1 < 0)
		x1 = 0;
	if (y1 < 0)
		y1 = 0;
	if (x2 > s->width)
		x2 = s->width;
	if (y2 > s->height)
		y2 = s->height;
	if (x2 <= x1 || y2 <= y1)
		return count;
	out[count].x = x1;
	out[count].y = y1;
	out[count].w = x2 - x1;
	out[count].h = y2 - y1;
	return count + 1;
}

/* conservative root-space opaque pixels of one mapped surface, for
 * subtracting from the damage clip of the surfaces below it. Only
 * pixels that are guaranteed opaque are emitted: surfaces without an
 * alpha channel contribute their bounding-shape rects; ARGB surfaces
 * contribute the validated client opaque region intersected with the
 * visible rects, translated through the cached client origin. A shape
 * read that failed is indistinguishable from no shape and is trusted
 * as a full rectangle, same as the shadow clip path. Rects that
 * cannot be trusted are simply not emitted (under-subtraction only) */
static int surface_opaque_rects(struct root_screen *s, struct surface *sf,
				struct occ_rect *out, int max)
{
	const xcb_rectangle_t *vrects;
	int vn, i, count = 0;

	if (max <= 0 || sf->input_only)
		return 0;
	if (sf->width <= 0 || sf->height <= 0)
		return 0;
	/* a surface that cannot paint (pixmap bind failed or never ran)
	 * covers nothing visually, so its area must not be subtracted
	 * from the surfaces below it */
	if (sf->pixmap == 0)
		return 0;
	if (surface_opacity(s, sf) < 1.0)
		return 0;
	vrects = surface_visible_rects(sf, &vn);
	if (!vrects || vn <= 0)
		return 0;
	if (sf->depth != 32) {
		/* no alpha channel: the visible region is opaque */
		for (i = 0; i < vn && count < max; i++)
			count = opaque_rect_emit(s, out, count, max,
					      (int64_t)sf->x + sf->border_width + vrects[i].x,
					      (int64_t)sf->y + sf->border_width + vrects[i].y,
					      (int64_t)sf->x + sf->border_width + vrects[i].x + vrects[i].width,
					      (int64_t)sf->y + sf->border_width + vrects[i].y + vrects[i].height);
		return count;
	}
	for (i = 0; i < sf->opaque_region_count && count < max; i++) {
		int64_t x1 = (int64_t)sf->client_root_x + (int32_t)sf->opaque_region[4 * i];
		int64_t y1 = (int64_t)sf->client_root_y + (int32_t)sf->opaque_region[4 * i + 1];
		int64_t x2 = x1 + (int32_t)sf->opaque_region[4 * i + 2];
		int64_t y2 = y1 + (int32_t)sf->opaque_region[4 * i + 3];
		int k;

		/* intersect with the visible (bounding shape) rects */
		for (k = 0; k < vn && count < max; k++) {
			int64_t vx1 = (int64_t)sf->x + sf->border_width + vrects[k].x;
			int64_t vy1 = (int64_t)sf->y + sf->border_width + vrects[k].y;
			int64_t vx2 = vx1 + vrects[k].width;
			int64_t vy2 = vy1 + vrects[k].height;
			int64_t ix1 = x1 > vx1 ? x1 : vx1;
			int64_t iy1 = y1 > vy1 ? y1 : vy1;
			int64_t ix2 = x2 < vx2 ? x2 : vx2;
			int64_t iy2 = y2 < vy2 ? y2 : vy2;

			count = opaque_rect_emit(s, out, count, max,
					      ix1, iy1, ix2, iy2);
		}
	}
	return count;
}

/* even-odd clip of the current damage region to what the window below
 * can contribute: everything minus the trusted opaque area of every
 * mapped opaque surface above "below". Overlapping subtract rects
 * cancel out pairwise under even-odd, which keeps painting enabled
 * where coverage is uncertain (over-painting is harmless; skipping a
 * needed repaint is not). Returns true when a clip was pushed that
 * the caller must pop */
static bool occlusion_clip_push(struct root_screen *s, cairo_t *cr,
				 struct surface *const *arr, int n, int below_idx)
{
	struct occ_rect orects[OCC_MAX_RECTS];
	int on = 0, j, k;

	for (j = below_idx + 1; j < n && on < OCC_MAX_RECTS; j++) {
		/* a hidden surface still occludes the surfaces below it */
		int got;

		got = surface_opaque_rects(s, arr[j],
					    orects + on, OCC_MAX_RECTS - on);
		on += got;
	}
	if (on == 0)
		return false;
	cairo_save(cr);
	cairo_rectangle(cr, -1, -1, s->width + 2, s->height + 2);
	for (k = 0; k < on; k++)
		cairo_rectangle(cr, (double)orects[k].x, (double)orects[k].y,
				(double)orects[k].w, (double)orects[k].h);
	cairo_set_fill_rule(cr, CAIRO_FILL_RULE_EVEN_ODD);
	cairo_clip(cr);
	return true;
}

static void add_border_frame(cairo_t *cr, int x, int y, int w, int h, int bw)
{
	if (bw <= 0 || w <= 0 || h <= 0)
		return;
	cairo_rectangle(cr, x, y, w, bw);
	cairo_rectangle(cr, x, y + h - bw, w, bw);
	if (h > 2 * bw) {
		cairo_rectangle(cr, x, y + bw, bw, h - 2 * bw);
		cairo_rectangle(cr, x + w - bw, y + bw, bw, h - 2 * bw);
	}
}

/* add the window's visible region to the cairo path, then clip,
 * falling back to the interior rect unioned with the border frame
 * for a window with no shape configured */
static void clip_to_window_shape(cairo_t *cr, struct surface *sf)
{
	const xcb_rectangle_t *vrects;
	int vn, i, bw = sf->border_width;

	vrects = surface_visible_rects(sf, &vn);
	if (!vrects || vn <= 0) {
		cairo_rectangle(cr, 0, 0, 0, 0);
		cairo_clip(cr);
		return;
	}
	for (i = 0; i < vn; i++)
		cairo_rectangle(cr, sf->x + bw + vrects[i].x,
				sf->y + bw + vrects[i].y,
				vrects[i].width, vrects[i].height);
	if (bw > 0
	    && shape_rects_full(vrects, vn,
				     (int)sf->width - 2 * bw,
				     (int)sf->height - 2 * bw))
		add_border_frame(cr, sf->x, sf->y, sf->width, sf->height, bw);
	cairo_clip(cr);
}

/* add the associated client's visible region to the cairo path, then
 * clip. A window whose client carries its own shape must not paint
 * stale hierarchy pixels into the cutouts */
static void clip_to_client_shape(cairo_t *cr, struct surface *sf)
{
	const xcb_rectangle_t *vrects;
	int vn, i, cb = sf->client_border;

	vrects = client_visible_rects(sf, &vn);
	if (!vrects || vn <= 0) {
		cairo_rectangle(cr, 0, 0, 0, 0);
		cairo_clip(cr);
		return;
	}
	for (i = 0; i < vn; i++)
		cairo_rectangle(cr, sf->client_root_x + vrects[i].x,
				sf->client_root_y + vrects[i].y,
				vrects[i].width, vrects[i].height);
	if (cb > 0
	    && shape_rects_full(vrects, vn,
				     (int)sf->client_width,
				     (int)sf->client_height))
		add_border_frame(cr, sf->client_root_x - cb,
				 sf->client_root_y - cb,
				 sf->client_width + 2 * cb,
				 sf->client_height + 2 * cb, cb);
	cairo_clip(cr);
}

static void paint_hierarchy(struct root_screen *s, cairo_t *cr,
			    struct surface *sf, cairo_surface_t *src,
			    double eff)
{
	cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
	cairo_set_source_surface(cr, src, sf->x, sf->y);
	if (eff >= 1.0)
		cairo_paint(cr);
	else
		cairo_paint_with_alpha(cr, eff);
	{
		double dim;

		/* darken only the pixels the window itself drew, the
		 * mask keeps ARGB holes and shape cutouts untouched */
		if (surface_inactive_dim(s, sf, &dim)) {
			cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, dim);
			cairo_mask_surface(cr, src, sf->x, sf->y);
		}
	}
}

static void paint_one_window(struct root_screen *s, cairo_t *cr,
			       struct surface *sf)
{
	xcb_visualtype_t *wv;
	cairo_surface_t *src;
	double eff;
	static int paint_dbg;

	if (paint_dbg < 400) {
		paint_dbg++;
		debug_log("paint_one_window 0x%x pixmap=%d cls=%d mapped=%d",
			  sf->window, (int)sf->pixmap != 0, (int)sf->cls,
			  (int)sf->mapped);
	}

	if (!sf->pixmap)
		return;

	eff = surface_opacity(s, sf);
	if (paint_dbg < 400)
		debug_log("  eff=%.3f geo=%dx%d+%d+%d", eff,
			  sf->width, sf->height, sf->x, sf->y);
	if (eff <= 0.0)
		return;

	wv = pick_visual(s, sf);
	if (sf->paint_surface && sf->paint_pixmap == sf->pixmap
	    && sf->paint_w == sf->width && sf->paint_h == sf->height
	    && sf->paint_visual == wv) {
		src = sf->paint_surface;
	} else {
		if (sf->paint_surface)
			cairo_surface_destroy(sf->paint_surface);
		src = cairo_xcb_surface_create(g.conn, sf->pixmap, wv,
					       sf->width > 0 ? sf->width : 1,
					       sf->height > 0 ? sf->height : 1);
		if (cairo_surface_status(src) == CAIRO_STATUS_SUCCESS) {
			sf->paint_surface = src;
			sf->paint_pixmap = sf->pixmap;
			sf->paint_w = sf->width;
			sf->paint_h = sf->height;
			sf->paint_visual = wv;
		} else {
			debug_log("  src surface error: %s", cairo_status_to_string(cairo_surface_status(src)));
			cairo_surface_destroy(src);
			return;
		}
	}

	cairo_save(cr);

	/* shadow, clipped outside the window's outer border box */
	if (surface_show_shadow(sf) && g.cfg.shadow_opacity > 0
	    && sf->width > WMC_SHADOW_RADIUS && sf->height > WMC_SHADOW_RADIUS) {
		double sop;

		sop = (double)g.cfg.shadow_opacity / 100.0;

		cairo_save(cr);
		cairo_rectangle(cr, -1, -1, s->width + 2, s->height + 2);
		cairo_rectangle(cr, sf->x, sf->y, sf->width, sf->height);
		cairo_set_fill_rule(cr, CAIRO_FILL_RULE_EVEN_ODD);
		cairo_clip(cr);

		WmcShadowMask *mask;

		mask = wmc_shadow_mask_get(&g.shadow_cache, sf->width,
					      sf->height, sop);
		if (mask) {
			int R = WMC_SHADOW_RADIUS;

			wmc_shadow_mask_paint_cairo(cr, mask,
						    sf->x - R + g.cfg.shadow_offset_x,
						    sf->y - R + g.cfg.shadow_offset_y,
						    g.cfg.shadow_color);
			wmc_shadow_mask_unref(&g.shadow_cache, mask);
		}
		/* oversized masks take no cached path. The shadow is
		 * skipped, never the window */
		cairo_restore(cr);
	}

	{
		bool shaped_client = sf->client != XCB_WINDOW_NONE
				    && sf->client != sf->window;

		if (shaped_client) {
			int cb = sf->client_border;

			/* client's pixels, clipped to its shape */
			cairo_save(cr);
			clip_to_client_shape(cr, sf);
			paint_hierarchy(s, cr, sf, src, eff);
			cairo_restore(cr);

			/* decoration, everything outside the client box */
			cairo_save(cr);
			clip_to_window_shape(cr, sf);
			cairo_rectangle(cr, -1, -1, s->width + 2, s->height + 2);
			cairo_rectangle(cr, sf->client_root_x - cb,
				       sf->client_root_y - cb,
				       sf->client_width + 2 * cb,
				       sf->client_height + 2 * cb);
			cairo_set_fill_rule(cr, CAIRO_FILL_RULE_EVEN_ODD);
			cairo_clip(cr);
			paint_hierarchy(s, cr, sf, src, eff);
			cairo_restore(cr);
		} else {
			cairo_save(cr);
			clip_to_window_shape(cr, sf);
			paint_hierarchy(s, cr, sf, src, eff);
			cairo_restore(cr);
		}
	}
	cairo_restore(cr);
}

static bool paint_screen(struct root_screen *s, long long schedule_lag_ms,
			 bool during_event_drain)
{
	cairo_t *cr;
	struct surface **arr = NULL, *sf;
	bool *hidden = NULL;
	int n = 0, i;
	int buffer = s->backbuf_index;
	long long started_us = g.opt_metrics ? monotonic_us() : 0;
	long long damage_started_ms = g.opt_metrics ? s->damage_pending_ms : 0;
	const char *method = "root-copy";
	bool complete = true;
	uint32_t serial = 0;
	xcb_rectangle_t drects[MAX_DAMAGE_FETCH_RECTS];
	xcb_rectangle_t srects[MAX_DAMAGE_FETCH_RECTS];
	int dcount = 0;
	int fcount = 0;			/* frame damage rects, prefix of drects */
	int scount = 0;			/* back-buffer swap damage rects */
	bool dfull;
	bool use_swap;
	bool published = false;
	int occ = 0;

	if (g.paused || g.cfg_suspended) {
		note_frame_hold(s, FRAME_HOLD_PAUSED);
		damage_discard(s);
		s->need_repaint = false;
		return true;
	}
	if (s->tree_overflow) {
		/* redirection is down until the tree fits again, never
		 * paint over directly-rendering clients */
		s->need_repaint = false;
		return true;
	}
	if (s->outputs_off) {
		note_frame_hold(s, FRAME_HOLD_OUTPUTS_OFF);
		damage_discard(s);
		s->need_repaint = false;
		return true;
	}
#ifdef HAVE_XCB_PRESENT
	if (s->present_drain) {
		/* the timed-out present may still write to the root, keep
		 * the damage and hold until it retires */
		note_frame_hold(s, FRAME_HOLD_PRESENT);
		s->need_repaint = false;
		return true;
	}
#endif

	if (!backbuf_ensure(s)) {
		damage_add_full(s);
		note_frame_hold(s, FRAME_HOLD_BACKBUF);
		s->need_repaint = false;
		return true;
	}

	/* a full-cover unredirected window paints directly into root.
	 * Painting our back buffer over it would erase it every frame */
	if (screen_has_unredirected(s)) {
		note_frame_hold(s, FRAME_HOLD_UNREDIRECTED);
		damage_discard(s);
		s->need_repaint = false;
		return true;
	}

	/* with Present the driver may flip the whole back buffer and may
	 * present any area of it at its discretion, so the buffer must
	 * match the front everywhere outside the update region. Repaint
	 * the areas the buffer missed while the other one was presented
	 * (swap damage) together with the frame damage. --force-swap
	 * enables the same bookkeeping on the fallback path, where the
	 * root copy also updates only the frame damage, emulating a
	 * flip-style driver for testing */
	use_swap = s->present_ok || g.opt_force_swap;
	dfull = s->damage_full;
	if (use_swap && !s->buf_painted[buffer])
		dfull = true;
	if (dfull) {
		if (use_swap)
			damage_swap_full(s);
	} else {
		dcount = damage_fetch_rects(s, drects, MAX_DAMAGE_FETCH_RECTS);
		if (dcount < 0) {
			dfull = true;
			dcount = 0;
			if (use_swap)
				damage_swap_full(s);
		}
	}
	fcount = dcount;
	s->last_damage_full = dfull;
	s->last_damage_rects = dfull ? 0 : dcount;
	if (!dfull && dcount == 0) {
		/* nothing visible changed; a pending swap region stays
		 * for the next frame that actually repaints */
		s->need_repaint = false;
		return true;
	}
	if (!dfull && use_swap) {
		scount = damage_swap_fetch_rects(s, srects,
						 MAX_DAMAGE_FETCH_RECTS);
		if (scount < 0 || fcount + scount > MAX_DAMAGE_FETCH_RECTS) {
			dfull = true;
			scount = 0;
			damage_swap_full(s);
		} else if (scount > 0) {
			memcpy(drects + fcount, srects,
			       (size_t)scount * sizeof(*drects));
			dcount += scount;
			/* the Present update must cover both the frame
			 * damage and the buffer staleness */
			xcb_xfixes_set_region(g.conn, s->frame_region,
					      (uint32_t)dcount, drects);
		}
	}
	if (dfull && s->damage_region)
		xcb_xfixes_set_region(g.conn, s->damage_region, 0, NULL);

	for (sf = s->surfaces; sf; sf = sf->next)
		if (sf->mapped)
			n++;
	if (n > 0) {
		arr = wmalloc((size_t)n * sizeof(*arr));
		hidden = wmalloc((size_t)n * sizeof(bool));
		n = 0;
		for (sf = s->surfaces; sf; sf = sf->next)
			if (sf->mapped)
				arr[n++] = sf;

		/* hidden[i]: surface fully covered by one opaque upper
		 * (single-window coverage, conservative) */
		for (i = 0; i < n; i++) {
			int j;

			for (j = i + 1; j < n; j++) {
				if (surface_occluded_by(s, arr[i], arr[j])) {
					hidden[i] = true;
					break;
				}
			}
		}
	}

	cr = cairo_create(s->backbuf_cairo[buffer]);
	if (!dfull)
		clip_to_rects(cr, drects, dcount);
	paint_wallpaper(s, cr);
	/* main pass, bottom-to-top */
	for (i = 0; i < n; i++) {
		bool pushed;

		sf = arr[i];
		if (hidden && hidden[i])
			continue;
		/* lower damage minus upper opaque areas. The wallpaper pass
		 * already overwrote every damage pixel, so a window may skip
		 * any span an opaque surface above it covers; the topmost
		 * covering surface always paints, which keeps the back buffer
		 * consistent on the whole damage region */
		pushed = !dfull
			 && occlusion_clip_push(s, cr, arr, n, i);
		if (pushed)
			occ++;
		paint_one_window(s, cr, sf);
		if (pushed)
			cairo_restore(cr);
	}
	cairo_destroy(cr);

	wfree(arr);
	wfree(hidden);
	s->buf_painted[buffer] = true;

#ifdef HAVE_XCB_PRESENT
	if (s->present_ok) {
		published = present_pixmap(s, buffer,
					   dfull ? XCB_XFIXES_REGION_NONE
						 : s->frame_region);
		if (!published)
			return false;
		method = "present";
		complete = false;
		serial = s->present_serial;
	} else
#endif
	{
		/* copy backbuf to root so root-capture and screenshot
		 * tools see the composited image. Only the frame damage
		 * leaves the buffer; the swap repaint stays internal */
		if (!s->root_cairo || s->root_cairo_w != s->width
		    || s->root_cairo_h != s->height
		    || s->root_cairo_visual != s->root_visual) {
			if (s->root_cairo)
				cairo_surface_destroy(s->root_cairo);
			s->root_cairo = cairo_xcb_surface_create(g.conn,
									 s->root,
									 s->root_visual,
									 s->width, s->height);
			if (cairo_surface_status(s->root_cairo) != CAIRO_STATUS_SUCCESS) {
				cairo_surface_destroy(s->root_cairo);
				s->root_cairo = NULL;
			}
			s->root_cairo_w = s->width;
			s->root_cairo_h = s->height;
			s->root_cairo_visual = s->root_cairo ? s->root_visual : NULL;
		}
		if (s->root_cairo) {
			cairo_t *rc = cairo_create(s->root_cairo);

			if (!dfull)
				clip_to_rects(rc, drects, fcount);
			cairo_set_operator(rc, CAIRO_OPERATOR_SOURCE);
			cairo_set_source_surface(rc, s->backbuf_cairo[buffer], 0, 0);
			cairo_paint(rc);
			cairo_destroy(rc);
		}
		published = true;
	}
	/* damage_region was already consumed in damage_fetch_rects; the
	 * frame region stays valid for the asynchronous Present */
	if (published)
		s->damage_full = false;
	/* the other buffer missed the frame damage while this one was
	 * on the root (dfull keeps the conservative full mark set
	 * above, since its real extent is unknown) */
	if (!dfull && use_swap && s->swap_region != XCB_XFIXES_REGION_NONE)
		xcb_xfixes_set_region(g.conn, s->swap_region,
				      (uint32_t)fcount, drects);
	s->backbuf_index = (buffer + 1) % BACKBUF_COUNT;
	note_frame_hold(s, FRAME_HOLD_NONE);
	if (g.opt_metrics) {
		long long paint_us = monotonic_us() - started_us;

		s->frames_painted++;
		s->last_paint_us = paint_us;
		if (paint_us > s->max_paint_us)
			s->max_paint_us = paint_us;
		if (complete) {
			metrics_note_publication(s, damage_started_ms);
			s->damage_pending_ms = 0;
		}
		metrics_log("event=frame screen=%d frame=%" PRIu64
			    " lag_ms=%lld paint_us=%lld method=%s buffer=%d serial=%u "
			    "complete=%d during_drain=%d damage_age_ms=%lld "
			    "damage_rects=%d full=%d occ=%d swap=%d",
			    s->number, s->frames_painted, schedule_lag_ms, paint_us,
			    method, buffer, serial, complete, during_event_drain,
			    damage_started_ms ? monotonic_ms() - damage_started_ms : -1LL,
			    s->last_damage_rects, s->last_damage_full, occ, scount);
	}
	return true;
}

/* ---- unredirection ------------------------------------------------- */

static void unredirect_one(struct root_screen *s, struct surface *sf,
			   bool want)
{
	if (sf->unredirected == want)
		return;
	if (want) {
		xcb_void_cookie_t cookie;
		xcb_generic_error_t *err;

		debug_log("unredirect requested for 0x%x", sf->window);
		cookie = xcb_composite_unredirect_window_checked(g.conn, sf->window,
						    XCB_COMPOSITE_REDIRECT_MANUAL);
		err = xcb_request_check(g.conn, cookie);
		if (err) {
			free(err);
			debug_log("unredirect failed for 0x%x", sf->window);
			return;
		}
		sf->unredirected = true;
		debug_log("unredirected 0x%x", sf->window);
		/* the hierarchy pixmap is dead once unredirected */
		if (sf->pixmap) {
			xcb_free_pixmap(g.conn, sf->pixmap);
			sf->pixmap = 0;
		}
	} else {
		xcb_void_cookie_t cookie;
		xcb_generic_error_t *err;

		cookie = xcb_composite_redirect_window_checked(g.conn, sf->window,
						   XCB_COMPOSITE_REDIRECT_MANUAL);
		err = xcb_request_check(g.conn, cookie);
		if (err)
			free(err);
		sf->unredirected = false;
		sf->pixmap_error = false;
		if (!sf->pixmap)
			surface_init_pixmap(sf);
		damage_add_full(s);
		s->need_repaint = true;
		debug_log("re-redirected 0x%x", sf->window);
	}
}

/* global redirect teardown must drop the per-surface unredirection
 * bookkeeping, otherwise resume skips pixmap creation and paint
 * suppresses every frame */
static void unredirect_drop_all(struct root_screen *s)
{
	struct surface *sf;

	for (sf = s->surfaces; sf; sf = sf->next) {
		sf->unredirected = false;
		sf->unredirect_eligible_since_ms = 0;
		sf->pixmap_error = false;
	}
}

/* eligibility, all of: full-root cover, topmost, rectangular visible
 * region, identical appearance (opacity 100% after every rule, opaque
 * pixels, no shadow) and _NET_WM_BYPASS_COMPOSITOR != 2 */
static bool surface_unredirect_eligible(struct root_screen *s,
					struct surface *sf)
{
	const xcb_rectangle_t *vrects;
	struct surface *u;
	int vn;

	if (!g.cfg.unredirect_fullscreen)
		return false;
	if (!sf->mapped)
		return false;
	if (sf->bypass_compositor == 2)
		return false;

	/* full-root cover */
	if (sf->x > 0 || sf->y > 0
	    || sf->x + sf->width < s->width
	    || sf->y + sf->height < s->height)
		return false;

	/* topmost: every surface after this one must be unmapped */
	for (u = sf->next; u; u = u->next)
		if (u->mapped)
			return false;

	/* rectangular visible region: a single rect spanning the
	 * interior exactly */
	vrects = surface_visible_rects(sf, &vn);
	if (!vrects || vn != 1)
		return false;
	if (vrects[0].x != 0 || vrects[0].y != 0
	    || vrects[0].width != sf->width - 2 * sf->border_width
	    || vrects[0].height != sf->height - 2 * sf->border_width)
		return false;

	/* identical appearance: no enabled shadow */
	if (surface_show_shadow(sf) && g.cfg.shadow_opacity > 0)
		return false;

	/* a dimmed window is not what the client would draw itself */
	if (surface_inactive_dim(s, sf, NULL))
		return false;

	/* effective opacity exactly 1.0 */
	if (surface_opacity(s, sf) < 1.0)
		return false;

	/* pixels opaque: 24bpp is opaque outside the SHAPE cut. ARGB
	 * needs a validated opaque region covering the client */
	if (sf->depth == 32) {
		int cw = sf->client_width, ch = sf->client_height;
		bool covered;

		if (cw <= 0 || ch <= 0) {
			xcb_window_t target = sf->client != XCB_WINDOW_NONE
						      ? sf->client
						      : sf->window;
			xcb_get_geometry_reply_t *geo;

			geo = xcb_get_geometry_reply(g.conn,
						      xcb_get_geometry(g.conn, target),
						      NULL);
			if (!geo)
				return false;
			cw = geo->width;
			ch = geo->height;
			free(geo);
		}
		if (sf->opaque_region_count <= 0)
			return false;
		covered = opaque_region_covers(sf->opaque_region,
					      sf->opaque_region_count,
					      0, 0, cw, ch);
		return covered;
	}
	return true;
}

/* reevaluate eligibility of every surface on one screen. Revoke
 * eagerly and grant conservatively */
static void reevaluate_unredirect(struct root_screen *s)
{
	struct surface *sf;
	long long now = monotonic_ms();

	if (g.paused || g.cfg_suspended)
		return;

	s->unredirect_next_ms = 0;
	for (sf = s->surfaces; sf; sf = sf->next) {
		bool eligible = surface_unredirect_eligible(s, sf);
		long long deadline;

		if (!eligible) {
			sf->unredirect_eligible_since_ms = 0;
			unredirect_one(s, sf, false);
			continue;
		}
		if (sf->unredirected) {
			sf->unredirect_eligible_since_ms = 0;
			continue;
		}
		if (!sf->unredirect_eligible_since_ms)
			sf->unredirect_eligible_since_ms = now;
		deadline = sf->unredirect_eligible_since_ms + g.cfg.unredirect_delay_ms;
		if (now < deadline) {
			if (!s->unredirect_next_ms || deadline < s->unredirect_next_ms)
				s->unredirect_next_ms = deadline;
			continue;
		}
		sf->unredirect_eligible_since_ms = 0;
		unredirect_one(s, sf, true);
	}
}

static bool screen_has_unredirected(struct root_screen *s)
{
	struct surface *sf;

	for (sf = s->surfaces; sf; sf = sf->next)
		if (sf->mapped && sf->unredirected)
			return true;
	return false;
}

/* X servers do not regenerate the root region an unredirected window
 * covered when it vanishes. The stale pixels sit under everything and
 * root repaints do not reach the screen. Tearing the subwindow
 * redirection down and back up forces a full regeneration */
static void force_redirect_reinit(struct root_screen *s)
{
	struct surface *sf;

	if (g.paused || g.cfg_suspended)
		return; /* nothing to tear down while paused */
	debug_log("screen %d: redirect teardown after unredirected window vanished",
		  s->number);
	unredirect_drop_all(s);
	for (sf = s->surfaces; sf; sf = sf->next) {
		if (sf->pixmap) {
			xcb_free_pixmap(g.conn, sf->pixmap);
			sf->pixmap = 0;
		}
		sf->pixmap_error = false;
	}
	xcb_composite_unredirect_subwindows(g.conn, s->root,
					    XCB_COMPOSITE_REDIRECT_MANUAL);
	xcb_composite_redirect_subwindows(g.conn, s->root,
					   XCB_COMPOSITE_REDIRECT_MANUAL);
	/* the fresh off-screen storage is empty. Ask every client to
	 * redraw so its pixels come back through the damage path */
	for (sf = s->surfaces; sf; sf = sf->next)
		if (sf->mapped && !sf->input_only)
			xcb_clear_area(g.conn, 1, sf->window, 0, 0, 0, 0);
	for (sf = s->surfaces; sf; sf = sf->next)
		if (sf->mapped && !sf->pixmap)
			surface_init_pixmap(sf);
	/* the fresh storage is blank until clients answer the expose
	 * above. Paint once after they have redrawn */
	s->reinit_repaint_ms = monotonic_ms() + 150;
	damage_add_full(s);
	s->need_repaint = true;
}


/* ---- pause / resume (wmaker shutdown) ------------------------------- */

/* shared teardown for pause and stacking overflow */
static void soft_teardown(struct root_screen *s)
{
	if (s->redirected)
		xcb_composite_unredirect_subwindows(g.conn, s->root,
					    XCB_COMPOSITE_REDIRECT_MANUAL);
	s->redirected = false;
	s->need_repaint = false;
	s->reinit_repaint_ms = 0;
	/* drop the stale composited frame, fall back to the root
	 * background */
	xcb_clear_area(g.conn, 1, s->root, 0, 0, 0, 0);
	xcb_flush(g.conn);
}

static void soft_resume(struct root_screen *s)
{
	struct surface *sf;

	xcb_composite_redirect_subwindows(g.conn, s->root,
				   XCB_COMPOSITE_REDIRECT_MANUAL);
	s->redirected = true;
	/* the fresh off-screen storage is empty. Ask every client to
	 * redraw so its pixels come back through the damage path */
	for (sf = s->surfaces; sf; sf = sf->next)
		if (sf->mapped && !sf->input_only)
			xcb_clear_area(g.conn, 1, sf->window, 0, 0, 0, 0);
	for (sf = s->surfaces; sf; sf = sf->next)
		if (sf->mapped && !sf->pixmap && !sf->pixmap_error)
			surface_init_pixmap(sf);
#ifdef HAVE_XCB_PRESENT
	if (!g.opt_no_present && g.present_supported)
		present_select(s);
#endif
	screen_update_outputs(s);
	s->reinit_repaint_ms = monotonic_ms() + 150;
	damage_add_full(s);
	s->need_repaint = true;
	xcb_flush(g.conn);
}

/* tear the root redirection down so every client renders directly to
 * the screen again. The process keeps running and keeps its X and IPC
 * reconnect machinery alive so compositing can resume when wmaker is
 * started again (or on an explicit --resume) */
static void suspend_screen(struct root_screen *s)
{
	struct surface *sf;

	if (!s->redirected)
		return;
#ifdef HAVE_XCB_PRESENT
	if (s->present_eid)
		xcb_present_select_input(g.conn, s->present_eid, s->root, 0);
	s->present_ok = false;
	s->present_outstanding = false;
	s->present_pending = false;
	s->present_drain = false;
	s->present_drain_deadline = 0;
#endif
	s->unredirect_next_ms = 0;
	unredirect_drop_all(s);
	for (sf = s->surfaces; sf; sf = sf->next) {
		if (sf->pixmap) {
			xcb_free_pixmap(g.conn, sf->pixmap);
			sf->pixmap = 0;
		}
		sf->pixmap_error = false;
	}
	soft_teardown(s);
	debug_log("screen %d: compositing paused", s->number);
}

static void resume_screen(struct root_screen *s)
{
	if (s->redirected)
		return;
	soft_resume(s);
	debug_log("screen %d: compositing resumed", s->number);
}

static void pause_teardown(void)
{
	struct root_screen *s;

	g.paused = true;
	fprintf(stderr, WMCOMPD_PROG ": compositing paused\n");
	/* hand the pointer devices back to their original transform:
	 * the plain X session must behave normally while compositing
	 * is suspended */

	for (s = g.screens; s; s = s->next)
		suspend_screen(s);
}

static void pause_restore(void)
{
	struct root_screen *s;

	g.paused = false;
	if (g.cfg_suspended)
		return; /* kept torn down by DisableComposite */
	fprintf(stderr, WMCOMPD_PROG ": compositing resumed\n");
	for (s = g.screens; s; s = s->next)
		resume_screen(s);
	for (s = g.screens; s; s = s->next)
		reevaluate_unredirect(s);
}

static void enter_pause(bool from_wm)
{
	if (from_wm) {
		if (g.pause_shutdown)
			return;
		g.pause_shutdown = true;
	} else {
		if (g.pause_manual)
			return;
		g.pause_manual = true;
	}
	if (g.paused)
		return;
	pause_teardown();
}

static void leave_pause(void)
{
	g.pause_manual = false;
	g.pause_shutdown = false;
	if (!g.paused)
		return;
	pause_restore();
}

/* wmaker answers again: drop only the shutdown cause, an explicit
 * manual pause stays in effect until a resume command */
static void pause_auto_resume(void)
{
	g.pause_shutdown = false;
	if (g.pause_manual || !g.paused)
		return;
	pause_restore();
}

/* apply or revert the DisableComposite domain key: tear the
 * redirection down like the pause path, but driven by configuration
 * and reversible by reload. Respects the wmaker-shutdown pause: a
 * resume is not performed while wmaker is gone */
static void sync_disable_composite(void)
{
	struct root_screen *s;
	bool want = g.cfg.disable_composite;

	if (want == g.cfg_suspended)
		return;
	g.cfg_suspended = want;
	if (want) {
		fprintf(stderr, WMCOMPD_PROG ": compositing disabled by configuration\n");
		if (g.paused)
			return;
		for (s = g.screens; s; s = s->next)
			suspend_screen(s);
		return;
	}
	fprintf(stderr, WMCOMPD_PROG ": compositing enabled by configuration\n");
	if (g.paused)
		return;
	for (s = g.screens; s; s = s->next)
		resume_screen(s);
	for (s = g.screens; s; s = s->next)
		reevaluate_unredirect(s);
}
/* ---- WIPC subscription (per screen, reconnecting) ------------------ */

/* drop explicit IPC-owned interaction state, a vanished WM must not
 * leave a surface's move/resize opacity behind */
static void ipc_clear_interaction(struct root_screen *s)
{
	struct surface *sf;

	for (sf = s->surfaces; sf; sf = sf->next) {
		if (!sf->interaction_from_ipc)
			continue;
		sf->interaction_state = INTERACTION_NONE;
		sf->interaction_from_ipc = false;
		sf->interaction_stamp_ms = 0;
		damage_add_surface(s, sf);
	}
	s->need_repaint = true;
}

static void ipc_disconnect(struct root_screen *s)
{
	if (s->ipc_fd >= 0) {
		close(s->ipc_fd);
		s->ipc_fd = -1;
	}
	ipc_clear_interaction(s);
	s->ipc_backoff_ms = s->ipc_backoff_ms * 2;
	if (s->ipc_backoff_ms > RECONNECT_MAX_MS)
		s->ipc_backoff_ms = RECONNECT_MAX_MS;
	if (s->ipc_backoff_ms < RECONNECT_MIN_MS)
		s->ipc_backoff_ms = RECONNECT_MIN_MS;
	s->ipc_next_retry_ms = monotonic_ms() + s->ipc_backoff_ms;
}

/* connect to the WM's per-screen IPC socket and subscribe to the
 * compositor event stream */
static void ipc_try_connect(struct root_screen *s)
{
	char *dpy, *path;
	int fd;

	if (s->ipc_fd >= 0)
		return;
	if (monotonic_ms() < s->ipc_next_retry_ms)
		return;

	dpy = comp_display_for_screen(NULL, s->number);
	path = wIPCSocketPath(dpy);
	wfree(dpy);
	if (!path) {
		s->ipc_next_retry_ms = monotonic_ms() + RECONNECT_MAX_MS;
		return;
	}
	fd = wIPCConnect(path);
	{
		int conn_errno = errno;

		wfree(path);
		if (fd < 0) {
			debug_log("screen %d: IPC connect failed (%s), retrying in %d ms",
				  s->number, strerror(conn_errno), RECONNECT_MAX_MS);
			s->ipc_next_retry_ms = monotonic_ms() + RECONNECT_MAX_MS;
			s->ipc_backoff_ms = RECONNECT_MAX_MS;
			return;
		}
	}
	if (wIPCSendStringArray(fd, WIPC_SUBSCRIBE,
				   (const char *const[]){ "compositor", "shutdown" }, 2) < 0) {
		debug_log("screen %d: IPC subscribe failed, retrying in %d ms",
			  s->number, RECONNECT_MAX_MS);
		close(fd);
		s->ipc_next_retry_ms = monotonic_ms() + RECONNECT_MAX_MS;
		s->ipc_backoff_ms = RECONNECT_MAX_MS;
		return;
	}
	s->ipc_fd = fd;
	s->ipc_backoff_ms = RECONNECT_MIN_MS;
	s->ipc_stable_ms = monotonic_ms();
	ipc_clear_interaction(s);
	debug_log("screen %d: subscribed to compositor events", s->number);
}

static void surface_set_interaction(struct root_screen *s,
				     struct surface *sf, enum interaction mode,
				     bool from_ipc)
{
	if (sf->interaction_state == mode
	    && sf->interaction_from_ipc == from_ipc)
		return;
	sf->interaction_state = mode;
	sf->interaction_from_ipc = from_ipc;
	sf->interaction_stamp_ms = monotonic_ms();
	damage_add_surface(s, sf);
	s->need_repaint = true;
}

/* parse one compositor IPC event body (proplist dict) and apply it */
static void ipc_handle_event(struct root_screen *s, const char *body)
{
	WMPropList *pl, *v;
	const char *change, *mode;
	xcb_window_t frame = 0;

	pl = WMCreatePropListFromDescription(body);
	if (!pl || !WMIsPLDictionary(pl))
		goto out;

	v = WMGetFromPLDictionaryByName(pl, "change");
	change = v ? WMGetFromPLString(v) : NULL;
	if (!change)
		goto out;

	v = WMGetFromPLDictionaryByName(pl, "mode");
	mode = v ? WMGetFromPLString(v) : NULL;
	v = WMGetFromPLDictionaryByName(pl, "frame");
	if (v && WMIsPLString(v)) {
		const char *fs = WMGetFromPLString(v);

		if (fs)
			frame = (xcb_window_t)strtoul(fs, NULL, 0);
	}

	{
		struct surface *sf = frame ? surface_find(s, frame) : NULL;

		if (!sf)
			goto out;
		if (strcmp(change, "start") == 0) {
			sf->interaction_from_ipc = true;
			surface_set_interaction(s, sf,
						   mode && strcmp(mode, "resize") == 0
						   ? INTERACTION_RESIZE : INTERACTION_MOVE,
						   true);
		} else if (strcmp(change, "mode") == 0) {
			surface_set_interaction(s, sf,
						   mode && strcmp(mode, "resize") == 0
						   ? INTERACTION_RESIZE : INTERACTION_MOVE,
						   true);
		} else if (strcmp(change, "end") == 0) {
			surface_set_interaction(s, sf, INTERACTION_NONE, false);
		}
	}

out:
	if (pl)
		WMReleasePropList(pl);
}

/* the WM broadcasts {change="exit"|"restart"} on shutdown. "exit"
 * drops the compositor into the paused state; a restart changes
 * nothing, wmaker re-execs in place */
static void ipc_handle_shutdown(struct root_screen *s, const char *body)
{
	WMPropList *pl, *v;
	const char *change;

	pl = body ? WMCreatePropListFromDescription(body) : NULL;
	if (!pl)
		return;
	if (WMIsPLDictionary(pl)) {
		v = WMGetFromPLDictionaryByName(pl, "change");
		change = (v && WMIsPLString(v)) ? WMGetFromPLString(v) : NULL;
		if (change && strcmp(change, "exit") == 0) {
			enter_pause(true);
			/* drop the dying connection and wait for wmaker to be
			 * gone for good before trying again, otherwise the first
			 * retry lands in the backlog of the WM that is about to
			 * exit and we would resume to a dying wmaker */
			ipc_disconnect(s);
			s->ipc_backoff_ms = RECONNECT_MAX_MS;
			s->ipc_next_retry_ms = monotonic_ms() + RECONNECT_MAX_MS;
		} else {
			debug_log("wmaker is restarting; compositing stays on");
		}
	}
	WMReleasePropList(pl);
}

static void ipc_service(struct root_screen *s)
{
	uint32_t type, len;
	char *body;
	int rc;

	rc = wIPCRecv(s->ipc_fd, &type, &body, &len);
	if (rc < 0) {
		debug_log("screen %d: IPC dropped (%s)", s->number,
			  strerror(errno));
		ipc_disconnect(s);
		return;
	}
	if ((type & WIPC_EVENT_BIT) && body) {
		uint32_t ev = type & ~WIPC_EVENT_BIT;

		if (ev == WIPC_EV_COMPOSITOR)
			ipc_handle_event(s, body);
		else if (ev == WIPC_EV_SHUTDOWN)
			ipc_handle_shutdown(s, body);
	}
	wfree(body);
}

static void ipc_check_stability(struct root_screen *s)
{
	if (s->ipc_fd >= 0 && monotonic_ms() - s->ipc_stable_ms > RECONNECT_STABLE_MS) {
		s->ipc_backoff_ms = RECONNECT_MIN_MS;
		if (g.cfg.exit_without_wmaker_minutes > 0)
			g.no_wmaker_deadline_ms = monotonic_ms()
				+ (long long)g.cfg.exit_without_wmaker_minutes * 60000;
	}
}

/* heuristic move/resize detection for when the IPC stream is down:
 * infer from geometry deltas, expire after a quiet interval, never
 * overrides explicit IPC state for that surface */
static void heuristic_note_configure(struct root_screen *s, struct surface *sf,
				     int old_x, int old_y, int old_w, int old_h)
{
	enum interaction inferred = INTERACTION_NONE;

	if (sf->interaction_from_ipc)
		return;
	if (sf->width == old_w && sf->height == old_h
	    && (sf->x != old_x || sf->y != old_y))
		inferred = INTERACTION_MOVE;
	else if (sf->width != old_w || sf->height != old_h)
		inferred = INTERACTION_RESIZE;
	else
		return;
	surface_set_interaction(s, sf, inferred, false);
}

static void heuristic_expire(struct root_screen *s)
{
	struct surface *sf;
	long long now = monotonic_ms();

	for (sf = s->surfaces; sf; sf = sf->next) {
		if (sf->interaction_state == INTERACTION_NONE)
			continue;
		if (sf->interaction_from_ipc)
			continue;
		if (now - sf->interaction_stamp_ms > HEURISTIC_QUIET_MS)
			surface_set_interaction(s, sf, INTERACTION_NONE, false);
	}
}

/* ---- control socket (wmcompd second-instance forwarding) --------- */

static void ctrl_service(struct root_screen *s)
{
	char buf[CTRL_BUF + 1];
	ssize_t n;

	n = recv(s->ctrl_fd, buf, sizeof(buf) - 1, 0);
	if (n <= 0)
		return;
	buf[n] = '\0';

	if (strcmp(buf, "pause") == 0) {
		enter_pause(false);
		return;
	}
	if (strcmp(buf, "resume") == 0) {
		leave_pause();
		return;
	}
}

/* ---- configuration reload ------------------------------------------- */

#ifdef HAVE_INOTIFY
static void inotify_watch_path(int *wd, const char *path)
{
	char *dir;

	dir = wpathdir(path);
	if (!dir)
		return;
	*wd = inotify_add_watch(g.inotify_fd, dir,
				    IN_CLOSE_WRITE | IN_MOVED_TO);
	wfree(dir);
}

/* a global-only install keeps its settings in the global domain, so
 * that file must be watched too, not just the user one */
static void inotify_watch_update(void)
{
	char *path;

	if (g.inotify_fd < 0)
		return;
	if (g.inotify_wd_user >= 0) {
		inotify_rm_watch(g.inotify_fd, g.inotify_wd_user);
		g.inotify_wd_user = -1;
	}
	if (g.inotify_wd_global >= 0) {
		inotify_rm_watch(g.inotify_fd, g.inotify_wd_global);
		g.inotify_wd_global = -1;
	}
	path = wdefaultspathfordomain(WMCOMPOSITOR_DOMAIN);
	if (path) {
		inotify_watch_path(&g.inotify_wd_user, path);
		wfree(path);
	}
	path = wglobaldefaultspathfordomain(WMCOMPOSITOR_DOMAIN);
	if (path) {
		inotify_watch_path(&g.inotify_wd_global, path);
		wfree(path);
	}
}

static int inotify_drain(void)
{
	union {
		char buf[4096];
		struct inotify_event align;
	} u;
	const struct inotify_event *ev;
	ssize_t n;
	char *p;
	int reload = 0;

	while ((n = read(g.inotify_fd, u.buf, sizeof(u.buf))) > 0) {
		p = u.buf;
		while (n >= (ssize_t)sizeof(*ev)) {
			ev = (const struct inotify_event *)p;
			if ((ev->mask & (IN_CLOSE_WRITE | IN_MOVED_TO))
			    && ev->len > 0
			    && strcmp(ev->name, WMCOMPOSITOR_DOMAIN) == 0)
				reload = 1;
			n -= sizeof(*ev) + ev->len;
			p += sizeof(*ev) + ev->len;
		}
	}
	return reload;
}
#endif

static void reload_config(void)
{
	struct wmc_config old_cfg = g.cfg, new_cfg = g.cfg;
	struct root_screen *s;
	bool shadow_changed, opacity_changed, unredir_changed;

	if (wmc_config_load(&new_cfg) < 0)
		return;

	if (new_cfg.exit_without_wmaker_minutes != old_cfg.exit_without_wmaker_minutes
	    && new_cfg.exit_without_wmaker_minutes > 0)
		g.no_wmaker_deadline_ms = monotonic_ms()
			+ (long long)new_cfg.exit_without_wmaker_minutes * 60000;

	opacity_changed = new_cfg.inactive_opacity != old_cfg.inactive_opacity
		|| new_cfg.move_opacity != old_cfg.move_opacity
		|| new_cfg.resize_opacity != old_cfg.resize_opacity
		|| new_cfg.popup_opacity != old_cfg.popup_opacity
		|| new_cfg.inactive_dim != old_cfg.inactive_dim;
	shadow_changed = new_cfg.show_frame_shadow != old_cfg.show_frame_shadow
		|| new_cfg.show_dock_shadow != old_cfg.show_dock_shadow
		|| new_cfg.show_popup_shadow != old_cfg.show_popup_shadow
		|| new_cfg.show_notification_shadow != old_cfg.show_notification_shadow
		|| new_cfg.shadow_opacity != old_cfg.shadow_opacity
		|| new_cfg.shadow_offset_x != old_cfg.shadow_offset_x
		|| new_cfg.shadow_offset_y != old_cfg.shadow_offset_y
		|| new_cfg.shadow_color != old_cfg.shadow_color;
	unredir_changed = new_cfg.unredirect_fullscreen != old_cfg.unredirect_fullscreen
		|| new_cfg.unredirect_delay_ms != old_cfg.unredirect_delay_ms;

	if (memcmp(&new_cfg, &old_cfg, sizeof(new_cfg)) == 0) {
		g.cfg = new_cfg; /* same values, nothing to recompute */
		return;
	}

	g.cfg = new_cfg;
	sync_disable_composite();

	if (shadow_changed)
		wmc_shadow_cache_clear(&g.shadow_cache);

	/* reevaluate opacity, shadows and unredirection */
	for (s = g.screens; s; s = s->next) {
		if (opacity_changed || shadow_changed
		    || unredir_changed) {
			damage_add_full(s);
			s->need_repaint = true;
		}
		reevaluate_unredirect(s);
	}
	debug_log("configuration reloaded");
}

/* ---- events --------------------------------------------------------- */

static struct root_screen *screen_by_root(xcb_window_t root)
{
	struct root_screen *s;

	for (s = g.screens; s; s = s->next)
		if (s->root == root)
			return s;
	return NULL;
}

static void note_active_window(struct root_screen *s)
{
	xcb_get_property_reply_t *rep;
	xcb_window_t active = XCB_WINDOW_NONE;
	xcb_window_t old_active = s->active_window;

	/* _NET_ACTIVE_WINDOW on the root, type WINDOW */
	rep = xcb_get_property_reply(g.conn,
				      xcb_get_property(g.conn, 0, s->root,
						   g.net_active_window,
						   XCB_ATOM_WINDOW, 0, 1),
				      NULL);
	if (rep && rep->type == XCB_ATOM_WINDOW && rep->format == 32
	    && rep->value_len == 1) {
		xcb_window_t *w = xcb_get_property_value(rep);

		if (w)
			active = *w;
	}
	if (rep)
		free(rep);
	if (active != XCB_WINDOW_NONE) {
		struct surface *sf = surface_find_related(s, active);

		if (sf)
			active = sf->window;
	}
	if (active != old_active) {
		struct surface *old_sf, *new_sf;

		old_sf = old_active != XCB_WINDOW_NONE
			 ? surface_find(s, old_active) : NULL;
		new_sf = active != XCB_WINDOW_NONE
			 ? surface_find(s, active) : NULL;
		damage_add_surface(s, old_sf);
		damage_add_surface(s, new_sf);
		s->active_window = active;
		s->need_repaint = true;
		debug_log("screen %d active window 0x%x", s->number, active);
	}
}

static void surface_property_notify(struct root_screen *s, xcb_window_t w,
				     xcb_atom_t atom)
{
	struct surface *sf = surface_find_related(s, w);

	if (!sf)
		return;

	sf->props_dirty = true;

	if (atom == g.gtk_frame_extents) {
		surface_read_gtk_frame_extents(sf);
		damage_add_box(s, sf->x, sf->y, sf->width, sf->height);
		s->need_repaint = true;
		reevaluate_unredirect(s);
		return;
	}
	if (atom == g.net_wm_window_opacity) {
		surface_read_opacity(sf);
		damage_add_box(s, sf->x, sf->y, sf->width, sf->height);
		s->need_repaint = true;
		reevaluate_unredirect(s);
		return;
	}
	if (atom == g.net_wm_window_type) {
		surface_read_type_state(sf);
		surface_classify(sf);
		damage_add_box(s, sf->x, sf->y, sf->width, sf->height);
		s->need_repaint = true;
		reevaluate_unredirect(s);
		return;
	}
	if (atom == g.net_wm_state) {
		surface_read_type_state(sf);
		damage_add_box(s, sf->x, sf->y, sf->width, sf->height);
		s->need_repaint = true;
		reevaluate_unredirect(s);
		return;
	}
	if (atom == g.net_wm_opaque_region) {
		surface_read_opaque_region(sf);
		damage_add_box(s, sf->x, sf->y, sf->width, sf->height);
		s->need_repaint = true;
		reevaluate_unredirect(s);
		return;
	}
	if (atom == g.net_wm_bypass_compositor) {
		surface_read_bypass(sf);
		reevaluate_unredirect(s);
		return;
	}
}

static void handle_shape_notify(xcb_generic_event_t *ev)
{
	const xcb_shape_notify_event_t *se = (const xcb_shape_notify_event_t *)ev;
	struct root_screen *s;

	for (s = g.screens; s; s = s->next) {
		struct surface *sf = surface_find(s, se->affected_window);
		bool hit = true;

		if (sf) {
			sf->shape_rects_valid = false;
			damage_add_box(s, sf->x, sf->y, sf->width, sf->height);
			break;
		}
		/* client bounding shape feeding the hierarchy paint clip */
		hit = false;
		for (sf = s->surfaces; sf; sf = sf->next) {
			if (sf->client == se->affected_window
			    && sf->client != sf->window) {
				sf->client_shape_valid = false;
				damage_add_box(s, sf->client_root_x - sf->client_border,
					       sf->client_root_y - sf->client_border,
					       sf->client_width + 2 * sf->client_border,
					       sf->client_height + 2 * sf->client_border);
				hit = true;
				break;
			}
		}
		if (hit)
			break;
	}
	if (!s)
		return;
	/* shape changes alter the shadow clip and the rectangular
	 * visible region test for unredirection */
	s->need_repaint = true;
	reevaluate_unredirect(s);
}

static void handle_damage_notify(xcb_generic_event_t *ev)
{
	const xcb_damage_notify_event_t *de =
		(const xcb_damage_notify_event_t *)ev;
	struct root_screen *s;
	struct surface *sf = NULL;
	long long now;
	bool from_client;
	static int dmg_log;

	if (dmg_log < 50) {
		dmg_log++;
		debug_log("damage event: damage=%u drawable=0x%x area=%dx%d+%d+%d",
			  (unsigned int)de->damage, de->drawable,
			  (int)de->area.width, (int)de->area.height,
			  (int)de->area.x, (int)de->area.y);
	}

	for (s = g.screens; s; s = s->next) {
		for (sf = s->surfaces; sf; sf = sf->next)
			if (sf->damage == de->damage || sf->client_damage == de->damage)
				break;
		if (sf)
			break;
	}
	if (!s) {
		if (g.opt_metrics) {
			g.unmatched_damage++;
			metrics_log("event=damage_unmatched damage=%u drawable=0x%x "
				    "area=%dx%d+%d+%d", de->damage, de->drawable,
				    de->area.width, de->area.height, de->area.x, de->area.y);
		}
		return;
	}
	from_client = sf->client_damage != XCB_NONE
		      && de->damage == sf->client_damage;
	if (g.opt_metrics) {
		now = monotonic_ms();
		s->damage_events++;
		if (from_client)
			s->client_damage_events++;
		s->last_damage_ms = now;
		s->last_damage = de->damage;
		s->last_damage_window = sf->window;
		s->last_damage_client = from_client;
		if (!s->damage_pending_ms)
			s->damage_pending_ms = now;
		metrics_log("event=damage screen=%d window=0x%x drawable=0x%x damage=%u "
			    "source=%s area=%dx%d+%d+%d mapped=%d pixmap=0x%x "
			    "pixmap_error=%d client=0x%x assoc_done=%d pending=%d",
			    s->number, sf->window, de->drawable, de->damage,
			    from_client ? "client" : "frame",
			    de->area.width, de->area.height, de->area.x, de->area.y,
			    sf->mapped, sf->pixmap, sf->pixmap_error, sf->client,
			    sf->assoc_done, present_is_outstanding(s));
	}
	if (sf->mapped && !sf->unredirected) {
		int ox = from_client ? sf->client_root_x : sf->x + sf->border_width;
		int oy = from_client ? sf->client_root_y : sf->y + sf->border_width;

		damage_consume(s, de->damage, ox, oy);
	} else {
		/* still drain the damage object so it does not grow
		 * without bound */
		xcb_damage_subtract(g.conn, de->damage,
				    XCB_XFIXES_REGION_NONE,
				    XCB_XFIXES_REGION_NONE);
	}
	/* damage is coalesced: one repaint per tick */
	s->need_repaint = true;
#ifdef HAVE_XCB_PRESENT
	if (s->present_outstanding)
		s->present_pending = true;
#endif
}

static void handle_property_notify(xcb_generic_event_t *ev)
{
	const xcb_property_notify_event_t *pe =
		(const xcb_property_notify_event_t *)ev;
	struct root_screen *s;

	for (s = g.screens; s; s = s->next) {
		if (pe->window == s->root) {
			if (pe->atom == g.xrootpmap || pe->atom == g.xrootcolorpixel
			    || pe->atom == g.net_active_window) {
				if (pe->atom == g.xrootpmap || pe->atom == g.xrootcolorpixel)
					wallpaper_reload(s);
				else
					note_active_window(s);
				s->need_repaint = true;
				reevaluate_unredirect(s);
			}
			return;
		}
		surface_property_notify(s, pe->window, pe->atom);
	}
}

static void handle_configure_notify(xcb_generic_event_t *ev)
{
	const xcb_configure_notify_event_t *ce =
		(const xcb_configure_notify_event_t *)ev;
	struct root_screen *s = screen_by_root(ce->event);
	struct surface *sf;
	int old_x, old_y, old_w, old_h;

	if (!s)
		return;

	if (ce->window == s->root) {
		/* root resized */
		backbuf_drop(s);
		s->width = ce->width;
		s->height = ce->height;
		damage_add_full(s);
		wallpaper_reload(s);
		screen_restack(s, NULL);
		s->need_repaint = true;
		reevaluate_unredirect(s);
		return;
	}

	sf = surface_find(s, ce->window);
	if (!sf) {
		/* unknown new window, catch up */
		screen_restack(s, NULL);
		damage_add_all_surfaces(s);
		s->need_repaint = true;
		return;
	}
	old_x = sf->x;
	old_y = sf->y;
	old_w = sf->width;
	old_h = sf->height;
	damage_add_box(s, old_x, old_y, old_w, old_h);
	if (!screen_restack(s, sf)) {
		debug_log("configure 0x%x vanished mid-event", ce->window);
		reevaluate_unredirect(s);
		s->need_repaint = true;
		return;
	}
	debug_log("configure 0x%x %dx%d+%d+%d -> %dx%d+%d+%d",
		  sf->window, old_w, old_h, old_x, old_y,
		  sf->width, sf->height, sf->x, sf->y);
	damage_add_box(s, sf->x, sf->y, sf->width, sf->height);
	heuristic_note_configure(s, sf, old_x, old_y, old_w, old_h);
	reevaluate_unredirect(s);
	s->need_repaint = true;
}

static void restack_one(struct root_screen *s)
{
	if (!s)
		return;
	screen_restack(s, NULL);
	damage_add_all_surfaces(s);
	reevaluate_unredirect(s);
	s->need_repaint = true;
}

static void handle_map_notify(xcb_generic_event_t *ev)
{
	const xcb_map_notify_event_t *me =
		(const xcb_map_notify_event_t *)ev;
	struct root_screen *s = screen_by_root(me->event);
	struct surface *sf;

	debug_log("map_notify 0x%x", me->window);
	if (!s)
		return;
	screen_restack(s, surface_find(s, me->window));
	sf = surface_find(s, me->window);
	damage_add_surface(s, sf);
	reevaluate_unredirect(s);
	s->need_repaint = true;
}

static void handle_unmap_notify(xcb_generic_event_t *ev)
{
	const xcb_unmap_notify_event_t *ue =
		(const xcb_unmap_notify_event_t *)ev;
	struct root_screen *s = screen_by_root(ue->event);
	struct surface *focus;

	if (!s)
		return;
	focus = surface_find(s, ue->window);
	if (focus)
		damage_add_surface(s, focus);
	if (focus && focus->unredirected)
		force_redirect_reinit(s);
	screen_restack(s, focus);
	reevaluate_unredirect(s);
	s->need_repaint = true;
}

static void handle_destroy_notify(xcb_generic_event_t *ev)
{
	const xcb_destroy_notify_event_t *de =
		(const xcb_destroy_notify_event_t *)ev;
	struct root_screen *s = screen_by_root(de->event);
	struct surface *sf;

	if (!s)
		return;
	debug_log("DestroyNotify for 0x%x", de->window);
	sf = surface_find(s, de->window);
	if (sf)
		damage_add_surface(s, sf);
	if (sf && sf->unredirected)
		force_redirect_reinit(s);
	surface_remove(s, de->window);
	restack_one(s);
}

static void handle_create_notify(xcb_generic_event_t *ev)
{
	const xcb_create_notify_event_t *ce =
		(const xcb_create_notify_event_t *)ev;

	restack_one(screen_by_root(ce->parent));
}

static void handle_circulate_notify(xcb_generic_event_t *ev)
{
	const xcb_circulate_notify_event_t *lce =
		(const xcb_circulate_notify_event_t *)ev;

	restack_one(screen_by_root(lce->event));
}

static void handle_selection_clear(xcb_generic_event_t *ev)
{
	const xcb_selection_clear_event_t *sc =
		(const xcb_selection_clear_event_t *)ev;
	int i;

	for (i = 0; i < g.cm_atom_count; i++)
		if (sc->selection == g.cm_atoms[i]) {
			debug_log("compositor selection cleared for screen %d", i);
			g.shutdown_pending = 1;
			return;
		}
}

static void handle_error_event(xcb_generic_event_t *ev)
{
	const xcb_generic_error_t *e = (const xcb_generic_error_t *)ev;
	struct root_screen *s;

	debug_log("x error %d (major %d minor %d sequence %u resource %u)",
		  e->error_code, e->major_code, e->minor_code, e->full_sequence,
		  e->resource_id);
	for (s = g.screens; s; s = s->next) {
		struct surface *sf;

		if (e->resource_id == s->wallpaper_pixmap)
			wallpaper_reload(s);
		for (sf = s->surfaces; sf; sf = sf->next) {
			if (sf->pixmap && e->resource_id == sf->pixmap) {
				/* the id is dead server-side; drop it
				 * without xcb_free_pixmap so we do not
				 * recurse into another error */
				sf->pixmap = 0;
				sf->pixmap_error = true;
				damage_add_surface(s, sf);
				s->need_repaint = true;
				metrics_surface_state(s, sf, "pixmap_error");
			}
		}
	}
}

#ifdef HAVE_XCB_PRESENT
static void handle_present_event(xcb_generic_event_t *ev)
{
	const xcb_present_complete_notify_event_t *ce =
		(const xcb_present_complete_notify_event_t *)ev;
	struct root_screen *s;
	long long now;
	bool pending;

	for (s = g.screens; s; s = s->next) {
		if (ce->event != s->present_eid || ce->window != s->root
		    || ce->serial != s->present_serial)
			continue;
		if (!s->present_outstanding)
			return;
		if (s->present_drain) {
			s->present_drain = false;
			s->present_drain_deadline = 0;
			s->present_outstanding = false;
			s->present_wait_deadline = 0;
			s->present_pending = false;
			s->present_damage_ms = 0;
			damage_add_full(s);
			s->need_repaint = true;
			if (g.opt_metrics)
				metrics_log("event=present_retire screen=%d serial=%u",
					    s->number, ce->serial);
			debug_log("screen %d: timed-out present retired serial %u, resuming fallback copies",
				  s->number, ce->serial);
			return;
		}
		now = monotonic_ms();
		pending = s->present_pending;
		s->present_outstanding = false;
		s->present_wait_deadline = 0;
		if (s->present_pending) {
			s->present_pending = false;
			s->need_repaint = true;
		}
		if (g.opt_metrics) {
			s->present_completions++;
			metrics_note_publication(s, s->present_damage_ms);
			metrics_log("event=present_complete screen=%d serial=%u "
				    "wait_ms=%lld publication_ms=%lld pending=%d",
				    s->number, ce->serial,
				    s->present_started_ms ? now - s->present_started_ms : -1LL,
				    s->present_damage_ms ? s->last_publication_latency_ms : -1LL,
				    pending);
			s->present_damage_ms = 0;
		}
		debug_log("screen %d: present completion received serial %u",
			  s->number, ce->serial);
		return;
	}
}
#endif

/* ---- screen init and teardown -------------------------------------- */

/* claim _NET_WM_CM_S<n> for the screen, send the ICCCM MANAGER
 * announcement, redirect root subwindows */
static bool screen_claim_compositor(struct root_screen *s, xcb_timestamp_t ts)
{
	xcb_get_selection_owner_reply_t *owner;
	xcb_window_t win;

	owner = xcb_get_selection_owner_reply(g.conn,
					      xcb_get_selection_owner(g.conn,
									g.cm_atoms[s->number]),
					      NULL);
	if (owner && owner->owner != XCB_WINDOW_NONE) {
		free(owner);
		fprintf(stderr, WMCOMPD_PROG ": screen %d already has a compositor\n",
			s->number);
		return false;
	}
	if (owner)
		free(owner);

	win = xcb_generate_id(g.conn);
	xcb_create_window(g.conn, XCB_COPY_FROM_PARENT, win, s->root,
			   0, 0, 1, 1, 0, XCB_WINDOW_CLASS_INPUT_ONLY,
			   XCB_COPY_FROM_PARENT,
			   XCB_CW_EVENT_MASK, (const uint32_t[]){ 0 });
	xcb_set_selection_owner(g.conn, win, g.cm_atoms[s->number], ts);

	owner = xcb_get_selection_owner_reply(g.conn,
					      xcb_get_selection_owner(g.conn,
									g.cm_atoms[s->number]),
					      NULL);
	{
		bool owned = owner && owner->owner == win;

		if (owner)
			free(owner);
		if (!owned) {
			fprintf(stderr, WMCOMPD_PROG ": could not claim _NET_WM_CM_S%d\n",
				s->number);
			xcb_destroy_window(g.conn, win);
			return false;
		}
	}

	/* ICCCM MANAGER announcement to the root window */
	{
		xcb_client_message_event_t ev = {
			.response_type = XCB_CLIENT_MESSAGE,
			.format = 32,
			.sequence = 0,
			.window = s->root,
			.type = g.manager_atom,
			.data = { .data32 = { ts, g.cm_atoms[s->number], win, 0, 0 } }
		};

		xcb_send_event(g.conn, 0, s->root,
			       XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY
			       | XCB_EVENT_MASK_STRUCTURE_NOTIFY,
			       (const char *)&ev);
	}

	s->redirected = true;
	xcb_composite_redirect_subwindows(g.conn, s->root,
					  XCB_COMPOSITE_REDIRECT_MANUAL);
	screen_select_root_events(s);
	return true;
}

static void screen_init_visual(struct root_screen *s)
{
	s->root_visual = NULL;
	s->argb_visual = find_argb_visual(s->screen);
	{
		xcb_depth_iterator_t di = xcb_screen_allowed_depths_iterator(s->screen);

		for (; di.rem; xcb_depth_next(&di)) {
			xcb_visualtype_iterator_t vi;

			if (di.data->depth != s->screen->root_depth)
				continue;
			vi = xcb_depth_visuals_iterator(di.data);
			for (; vi.rem; xcb_visualtype_next(&vi)) {
				if (vi.data->visual_id == s->screen->root_visual) {
					s->root_visual = vi.data;
					break;
				}
			}
		}
	}
	if (!s->root_visual)
		s->root_visual = find_argb_visual(s->screen);
}

static void screen_update_outputs(struct root_screen *s)
{
	xcb_randr_get_screen_resources_current_reply_t *rr;
	xcb_randr_crtc_t *crtcs;
	bool off = false;
	bool capped;
	int count, i;

	if (g.randr_event_base < 0)
		return;
	rr = xcb_randr_get_screen_resources_current_reply(g.conn,
				xcb_randr_get_screen_resources_current(g.conn, s->root),
				NULL);
	if (!rr) {
		if (s->outputs_off) {
			s->outputs_off = false;
			damage_add_full(s);
			s->need_repaint = true;
			debug_log("screen %d: CRTC state unknown, repainting", s->number);
			metrics_log("event=outputs screen=%d state=unknown", s->number);
		}
		return;
	}
	crtcs = xcb_randr_get_screen_resources_current_crtcs(rr);
	count = xcb_randr_get_screen_resources_current_crtcs_length(rr);
	capped = count > MAX_RANDR_CRTCS;
	if (count > 0) {
		off = true;
		if (count > MAX_RANDR_CRTCS)
			count = MAX_RANDR_CRTCS;
	}
	for (i = 0; i < count; i++) {
		xcb_randr_get_crtc_info_reply_t *ci;

		ci = xcb_randr_get_crtc_info_reply(g.conn,
				 xcb_randr_get_crtc_info(g.conn, crtcs[i],
							 XCB_CURRENT_TIME), NULL);
		if (!ci) {
			off = false;
			break;
		}
		if (ci->mode != XCB_NONE)
			off = false;
		free(ci);
		if (!off)
			break;
	}
	free(rr);
	if (capped)
		off = false;
	if (off == s->outputs_off)
		return;
	s->outputs_off = off;
	damage_add_full(s);
	s->need_repaint = true;
	debug_log("screen %d: %s", s->number,
		  off ? "all CRTCs are off" : "a CRTC is active");
	metrics_log("event=outputs screen=%d state=%s", s->number,
		    off ? "off" : "on");
}

/* legacy RANDR 1.2/1.3 probe: same semantics, older entry points */
static int probe_refresh_rate_legacy(xcb_window_t root)
{
	xcb_randr_get_screen_resources_reply_t *rr;
	xcb_randr_crtc_t *crtcs;
	xcb_randr_mode_info_iterator_t mi;
	xcb_randr_mode_info_t *modes = NULL;
	int nmodes = 0, nctcs, i, j;
	int rates[32], n = 0;
	double sum = 0.0;

	rr = xcb_randr_get_screen_resources_reply(g.conn,
					      xcb_randr_get_screen_resources(g.conn, root),
					      NULL);
	if (!rr)
		return 60;

	mi = xcb_randr_get_screen_resources_modes_iterator(rr);
	while (mi.rem) {
		xcb_randr_mode_info_t *grown;

		nmodes++;
		grown = realloc(modes, (size_t)nmodes * sizeof(*modes));
		if (!grown)
			goto out;
		modes = grown;
		memcpy(&modes[nmodes - 1], mi.data, sizeof(*mi.data));
		xcb_randr_mode_info_next(&mi);
	}

	crtcs = xcb_randr_get_screen_resources_crtcs(rr);
	nctcs = xcb_randr_get_screen_resources_crtcs_length(rr);
	for (i = 0; i < nctcs && n < 32; i++) {
		xcb_randr_get_crtc_info_reply_t *ci;
		int k;

		ci = xcb_randr_get_crtc_info_reply(g.conn,
					      xcb_randr_get_crtc_info(g.conn,
								   crtcs[i],
								   XCB_CURRENT_TIME),
					      NULL);
		if (!ci || ci->mode == XCB_NONE) {
			free(ci);
			continue;
		}
		for (k = 0; k < nmodes; k++) {
			const xcb_randr_mode_info_t *m = &modes[k];

			if (m->id != ci->mode)
				continue;
			if (m->htotal && m->vtotal) {
				int rate;

				rate = (int)((double)m->dot_clock * 1000.0
					      / ((double)m->htotal * (double)m->vtotal)
					      + 0.5);
				if (rate >= 30 && rate <= 240)
					rates[n++] = rate;
			}
			break;
		}
		free(ci);
	}


out:
	free(modes);
	free(rr);
	if (n == 0)
		return 60;
	for (i = 1; i < n; i++)
		if (rates[i] != rates[0])
			return 60;
	for (i = 0; i < n; i++)
		sum += rates[i];
	j = (int)(sum / n + 0.5);
	if (j < 30)
		j = 30;
	else if (j > 240)
		j = 240;
	return j;
}

/* refresh rate of the display from RANDR. All active CRTCs must
 * agree, otherwise fall back to 60 Hz */
static int probe_refresh_rate(xcb_window_t root)
{
	xcb_randr_get_screen_resources_current_reply_t *rr;
	xcb_randr_crtc_t *crtcs;
	xcb_randr_mode_info_iterator_t mi;
	xcb_randr_mode_info_t *modes = NULL;
	int nmodes = 0, nctcs, i, j;
	int rates[32], n = 0;
	double sum = 0.0;

	rr = xcb_randr_get_screen_resources_current_reply(g.conn,
					      xcb_randr_get_screen_resources_current(g.conn, root),
					      NULL);
	if (!rr)
		return probe_refresh_rate_legacy(root);

	mi = xcb_randr_get_screen_resources_current_modes_iterator(rr);
	while (mi.rem) {
		xcb_randr_mode_info_t *grown;

		nmodes++;
		grown = realloc(modes, (size_t)nmodes * sizeof(*modes));
		if (!grown)
			goto out;
		modes = grown;
		memcpy(&modes[nmodes - 1], mi.data, sizeof(*mi.data));
		xcb_randr_mode_info_next(&mi);
	}

	crtcs = xcb_randr_get_screen_resources_current_crtcs(rr);
	nctcs = xcb_randr_get_screen_resources_current_crtcs_length(rr);
	for (i = 0; i < nctcs && n < 32; i++) {
		xcb_randr_get_crtc_info_reply_t *ci;
		int k;

		ci = xcb_randr_get_crtc_info_reply(g.conn,
					      xcb_randr_get_crtc_info(g.conn,
								   crtcs[i],
								   XCB_CURRENT_TIME),
					      NULL);
		if (!ci || ci->mode == XCB_NONE) {
			free(ci);
			continue;
		}
		for (k = 0; k < nmodes; k++) {
			const xcb_randr_mode_info_t *m = &modes[k];

			if (m->id != ci->mode)
				continue;
			if (m->htotal && m->vtotal) {
				int rate;

				rate = (int)((double)m->dot_clock * 1000.0
					      / ((double)m->htotal * (double)m->vtotal)
					      + 0.5);
				if (rate >= 30 && rate <= 240)
					rates[n++] = rate;
			}
			break;
		}
		free(ci);
	}

out:
	free(modes);
	free(rr);

	if (n == 0)
		return 60;
	for (i = 1; i < n; i++)
		if (rates[i] != rates[0])
			return 60;
	for (i = 0; i < n; i++)
		sum += rates[i];
	j = (int)(sum / n + 0.5);
	if (j < 30)
		j = 30;
	else if (j > 240)
		j = 240;
	return j;
}

/* ---- screens, events, main loop ------------------------------------ */

/* get a valid timestamp from the server by changing a property on a
 * scratch window and waiting for the PropertyNotify. Bounded: on any
 * failure we fall back to XCB_CURRENT_TIME, which the selection claim
 * tolerates */
static xcb_timestamp_t get_server_time(void)
{
	xcb_timestamp_t ts = XCB_CURRENT_TIME;
	xcb_screen_iterator_t it;
	xcb_window_t root, w;
	struct pollfd pfd;
	int tries;

	it = xcb_setup_roots_iterator(xcb_get_setup(g.conn));
	if (!it.rem)
		return XCB_CURRENT_TIME;
	root = it.data->root;

	w = xcb_generate_id(g.conn);
	xcb_create_window(g.conn, XCB_COPY_FROM_PARENT, w, root,
			   0, 0, 1, 1, 0, XCB_WINDOW_CLASS_INPUT_ONLY,
			   XCB_COPY_FROM_PARENT,
			   XCB_CW_EVENT_MASK,
			   (const uint32_t[]){ XCB_EVENT_MASK_PROPERTY_CHANGE });
	xcb_change_property(g.conn, XCB_PROP_MODE_APPEND, w,
			     XCB_ATOM_INTEGER, XCB_ATOM_INTEGER, 32, 1,
			     (const uint32_t[]){ 1 });
	xcb_flush(g.conn);

	pfd.fd = xcb_get_file_descriptor(g.conn);
	pfd.events = POLLIN;
	for (tries = 0; tries < 100; tries++) {
		xcb_generic_event_t *ev;

		if (poll(&pfd, 1, 50) <= 0)
			continue;
		while ((ev = xcb_poll_for_event(g.conn)) != NULL) {
			if ((ev->response_type & 0x7f) == XCB_PROPERTY_NOTIFY) {
				const xcb_property_notify_event_t *pe =
					(const xcb_property_notify_event_t *)ev;

				if (pe->window == w) {
					ts = pe->time;
					free(ev);
					xcb_destroy_window(g.conn, w);
					xcb_flush(g.conn);
					return ts;
				}
			}
			free(ev);
		}
	}

	xcb_destroy_window(g.conn, w);
	xcb_flush(g.conn);
	return ts;
}

static int ctrl_socket_bind(struct root_screen *s)
{
	struct sockaddr_un addr;
	char *path, *disp;
	int fd, tries;

	disp = comp_display_for_screen(NULL, s->number);
	path = comp_socket_path(disp);
	wfree(disp);
	if (!path)
		return -1;
	snprintf(s->ctrl_path, sizeof(s->ctrl_path), "%s", path);

	fd = socket(AF_UNIX, SOCK_DGRAM, 0);
	if (fd < 0) {
		wfree(path);
		return -1;
	}

	memset(&addr, 0, sizeof(addr));
	addr.sun_family = AF_UNIX;
	snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);

	for (tries = 0; tries < 2; tries++) {
		if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0)
			break;
		if (errno == EADDRINUSE && tries == 0) {
			/* stale socket from a previous run */
			if (unlink(path) < 0)
				break;
			continue;
		}
		close(fd);
		wfree(path);
		return -1;
	}
	chmod(path, 0600);
	wfree(path);
	return fd;
}

static bool screen_manage(xcb_screen_t *xscr, int number, xcb_timestamp_t ts)
{
	struct root_screen *s;

	s = wmalloc(sizeof(*s));
	s->number = number;
	s->screen = xscr;
	s->root = xscr->root;
	s->width = xscr->width_in_pixels;
	s->height = xscr->height_in_pixels;
	s->ipc_fd = -1;
	s->ctrl_fd = -1;
	s->ipc_next_retry_ms = 0;
	s->ipc_backoff_ms = RECONNECT_MIN_MS;
	s->need_repaint = true;
	s->last_frame_ms = 0;

	screen_init_visual(s);

	if (!screen_claim_compositor(s, ts)) {
		wfree(s);
		return false;
	}

	damage_region_init(s);
	damage_add_full(s);
	backbuf_ensure(s);
	wallpaper_reload(s);
	screen_restack(s, NULL);
	note_active_window(s);
	screen_update_outputs(s);
	reevaluate_unredirect(s);
	s->ctrl_fd = ctrl_socket_bind(s);
	#ifdef HAVE_XCB_PRESENT
	if (!g.opt_no_present && g.present_supported)
		present_select(s);
	#endif

	s->next = g.screens;
	g.screens = s;

#ifdef HAVE_XCB_PRESENT
	if (s->present_ok)
		debug_log("screen %d: Present available", number);
	else
#endif
		debug_log("screen %d: refresh-limited fallback", number);
	return true;
}

static void screen_shutdown(struct root_screen *s)
{
	struct surface *sf;

	for (sf = s->surfaces; sf;) {
		struct surface *dead = sf;

		sf = sf->next;
		surface_free(s, dead);
	}
#ifdef HAVE_XCB_PRESENT
	if (s->present_eid)
		xcb_present_select_input(g.conn, s->present_eid, s->root, 0);
	s->present_ok = false;
	s->present_outstanding = false;
	s->present_pending = false;
	s->present_drain = false;
	s->present_drain_deadline = 0;
#endif
	if (s->redirected) {
		xcb_composite_unredirect_subwindows(g.conn, s->root,
						      XCB_COMPOSITE_REDIRECT_MANUAL);
		s->redirected = false;
		xcb_flush(g.conn);
	}
	backbuf_drop(s);
	wallpaper_drop(s);
	damage_region_destroy(s);
	if (s->ctrl_fd >= 0) {
		close(s->ctrl_fd);
		if (s->ctrl_path[0])
			unlink(s->ctrl_path);
	}
	if (s->ipc_fd >= 0)
		close(s->ipc_fd);
}

/* reprobe screens whose rate is stale, CRTC disagreement falls back to
 * 60 Hz */
static void refresh_probe_all(void)
{
	struct root_screen *s;

	for (s = g.screens; s; s = s->next) {
		if (s->refresh_hz > 0)
			continue;
		s->refresh_hz = probe_refresh_rate(s->root);
		debug_log("screen %d: refresh rate %d Hz", s->number, s->refresh_hz);
	}
}

static void conn_setup_screens(xcb_timestamp_t ts)
{
	xcb_screen_iterator_t it = xcb_setup_roots_iterator(xcb_get_setup(g.conn));
	int number = 0;
	int managed = 0;

	for (; it.rem; xcb_screen_next(&it), number++) {
		if (screen_manage(it.data, number, ts))
			managed++;
	}

	if (managed == 0)
		exit(1);
	refresh_probe_all();
}

static void dispatch_event(xcb_generic_event_t *ev)
{
	uint8_t type = ev->response_type & 0x7f;
	static int ev_log;

	if (ev_log < 200) {
		ev_log++;
		debug_log("x event type=%u", (unsigned int)type);
	}

	if (type == 0) {
		handle_error_event(ev);
		return;
	}

	switch (type) {
	case XCB_SELECTION_CLEAR:
		handle_selection_clear(ev);
		break;
	case XCB_PROPERTY_NOTIFY:
		handle_property_notify(ev);
		break;
	case XCB_CONFIGURE_NOTIFY:
		handle_configure_notify(ev);
		break;
	case XCB_MAP_NOTIFY:
		handle_map_notify(ev);
		break;
	case XCB_UNMAP_NOTIFY:
		handle_unmap_notify(ev);
		break;
	case XCB_DESTROY_NOTIFY:
		handle_destroy_notify(ev);
		break;
	case XCB_CREATE_NOTIFY:
		handle_create_notify(ev);
		break;
	case XCB_CIRCULATE_NOTIFY:
		handle_circulate_notify(ev);
		break;
	default:
		break;
	}

	#ifdef HAVE_XCB_PRESENT
	if (type == XCB_GE_GENERIC && g.present_major_opcode >= 0) {
		const xcb_ge_generic_event_t *ge = (const xcb_ge_generic_event_t *)ev;

		if (ge->extension == g.present_major_opcode
		    && ge->event_type == XCB_PRESENT_COMPLETE_NOTIFY)
			handle_present_event(ev);
	}
	#endif
	if (g.damage_event_base >= 0 && type == (uint8_t)(g.damage_event_base + XCB_DAMAGE_NOTIFY))
		handle_damage_notify(ev);
	if (g.shape_event_base >= 0 && type == (uint8_t)(g.shape_event_base + XCB_SHAPE_NOTIFY))
		handle_shape_notify(ev);
	if (g.randr_event_base >= 0
	    && (type == (uint8_t)(g.randr_event_base + XCB_RANDR_SCREEN_CHANGE_NOTIFY)
		|| type == (uint8_t)(g.randr_event_base + XCB_RANDR_NOTIFY))) {
		struct root_screen *s;

		for (s = g.screens; s; s = s->next) {
			s->refresh_hz = 0; /* reprobe on the next pass */
			screen_update_outputs(s);
			wallpaper_reload(s);
			backbuf_drop(s);
			s->need_repaint = true;
			reevaluate_unredirect(s);
		}
	}
}

static int heuristic_poll_timeout(void)
{
	struct root_screen *s;
	struct surface *sf;
	long long now = monotonic_ms(), min_deadline = 0;
	bool any = false;

	for (s = g.screens; s; s = s->next) {
		for (sf = s->surfaces; sf; sf = sf->next) {
			long long deadline;

			if (sf->interaction_state == INTERACTION_NONE
			    || sf->interaction_from_ipc)
				continue;
			deadline = sf->interaction_stamp_ms + HEURISTIC_QUIET_MS;
			if (!any || deadline < min_deadline) {
				min_deadline = deadline;
				any = true;
			}
		}
	}
	if (!any)
		return -1;
	if (now >= min_deadline)
		return 0;
	return (int)(min_deadline - now);
}

/* Returns the wait (ms) until the earliest pending refresh deadline, or
 * -1 when nothing is held back waiting for refresh pacing. Callers must
 * caller derives its poll timeout from this function, past the
 * point where damage is applied to the screen */
static int paint_due_frames(bool during_event_drain)
{
	struct root_screen *s;
	long long now = monotonic_ms();
	bool painted = false;
	int pending = -1;

	for (s = g.screens; s; s = s->next) {
		long long deadline;
		int interval = 1000 / (s->refresh_hz > 0 ? s->refresh_hz : 60);

		if (!s->need_repaint)
			continue;
#ifdef HAVE_XCB_PRESENT
		if (s->present_ok && s->present_outstanding) {
			note_frame_hold(s, FRAME_HOLD_PRESENT);
			continue;
		}
#endif
		deadline = s->last_frame_ms + interval;
		if (s->last_frame_ms != 0 && now < deadline) {
			int wait = (int)(deadline - now);

			note_frame_hold(s, FRAME_HOLD_REFRESH);
			if (pending < 0 || wait < pending)
				pending = wait;
			continue;
		}
		if (paint_screen(s, s->last_frame_ms ? now - deadline : 0,
				 during_event_drain)) {
			s->need_repaint = false;
			s->last_frame_ms = monotonic_ms();
			painted = true;
		}
	}
	if (painted)
		xcb_flush(g.conn);
	return pending;
}

static void main_loop(void)
{
	struct root_screen *s;
	struct pollfd pfd[64];
	int nfds, rc;
	int frame_wait = -1;
	long long drain_started_us;

	for (;;) {
		int timeout = -1;
		long long now;
		bool dirty_any = false;
		xcb_generic_event_t *queued_event;
		int i;

		if (xcb_connection_has_error(g.conn)) {
			debug_log("X connection lost");
			break;
		}
		if (g.shutdown_pending)
			break;
		if (g.reload_pending) {
			g.reload_pending = 0;
			reload_config();
#ifdef HAVE_INOTIFY
			inotify_watch_update();
#endif
		}
		if (g.metrics_pending) {
			g.metrics_pending = 0;
			metrics_dump();
		}

		/* reprobe rates invalidated by RandR */
		refresh_probe_all();

		/* IPC connect/retry + stability tracking */
		for (s = g.screens; s; s = s->next) {
			ipc_try_connect(s);
			ipc_check_stability(s);
		}

		/* paused after wmaker exited: resume once wmaker answers */
		if (g.pause_shutdown)
			for (s = g.screens; s; s = s->next)
				if (s->ipc_fd >= 0) {
					pause_auto_resume();
					break;
				}


		/* heuristic expiry for surfaces without IPC state */
		for (s = g.screens; s; s = s->next)
			heuristic_expire(s);

		for (s = g.screens; s; s = s->next)
			if (s->unredirect_next_ms && monotonic_ms() >= s->unredirect_next_ms)
				reevaluate_unredirect(s);

		/* delayed repaint after a redirect teardown: clients need
		 * time to answer the expose above before the fresh off-screen
		 * storage holds their content */
		{
			long long tnow = monotonic_ms();

			for (s = g.screens; s; s = s->next) {
				if (s->reinit_repaint_ms
				    && tnow >= s->reinit_repaint_ms) {
					damage_add_full(s);
					s->need_repaint = true;
					s->reinit_repaint_ms = 0;
				}
			}
		}

		/* one-shot repaint shortly after startup: the WM or the
		 * root-background setter may paint over the root after the
		 * initial startup paint, so paint once more once things
		 * settle */
		if (!g.startup_repaint_done) {
			long long elapsed = monotonic_ms() - g.start_ms;

			if (elapsed >= 1000) {
				struct root_screen *sp;

				for (sp = g.screens; sp; sp = sp->next) {
					damage_add_full(sp);
					sp->need_repaint = true;
				}
				g.startup_repaint_done = true;
			} else if (timeout < 0 || (int)(1000 - elapsed) < timeout) {
				timeout = (int)(1000 - elapsed);
			}
		}

		/* heuristic timeout bounds the poll */
		{
			int ht = heuristic_poll_timeout();

			if (ht >= 0 && (timeout < 0 || ht < timeout))
				timeout = ht;
		}

		/* a pending post-teardown repaint bounds the poll too */
		{
			long long tnow = monotonic_ms();

			for (s = g.screens; s; s = s->next) {
				int wait;

				if (!s->reinit_repaint_ms)
					continue;
				wait = (int)(s->reinit_repaint_ms - tnow);
				if (wait < 0)
					wait = 0;
				if (timeout < 0 || wait < timeout)
					timeout = wait;
			}
		}
		for (s = g.screens; s; s = s->next) {
			int wait;

			if (!s->unredirect_next_ms)
				continue;
			wait = (int)(s->unredirect_next_ms - monotonic_ms());
			if (wait < 0)
				wait = 0;
			if (timeout < 0 || wait < timeout)
				timeout = wait;
		}
#ifdef HAVE_XCB_PRESENT
		for (s = g.screens; s; s = s->next) {
			if (s->present_ok && s->present_outstanding
			    && s->present_wait_deadline > 0) {
				int ht;

				ht = (int)(s->present_wait_deadline - monotonic_ms());
				if (ht < 0)
					ht = 0;
				if (timeout < 0 || ht < timeout)
					timeout = ht;
			}
		}
		for (s = g.screens; s; s = s->next) {
			if (s->present_drain && s->present_drain_deadline > 0) {
				int ht;

				ht = (int)(s->present_drain_deadline - monotonic_ms());
				if (ht < 0)
					ht = 0;
				if (timeout < 0 || ht < timeout)
					timeout = ht;
			}
		}
#endif

		/* fallback pacing: repaint due at the refresh deadline */
		now = monotonic_ms();
		for (s = g.screens; s; s = s->next) {
			if (!s->need_repaint)
				continue;
			dirty_any = true;
#ifdef HAVE_XCB_PRESENT
			if (s->present_ok && s->present_outstanding)
				continue;
#endif
			{
				long long deadline;
				int interval = 1000 / (s->refresh_hz > 0 ? s->refresh_hz : 60);
				int wait;

				deadline = s->last_frame_ms + interval;
				wait = deadline > now ? (int)(deadline - now) : 0;
				if (timeout < 0 || wait < timeout)
					timeout = wait;
			}
		}
		if (!dirty_any && timeout < 0)
			timeout = -1;

		/* the no-wmaker watchdog bounds the poll as well: without it
		 * an idle loop with nothing to paint would sleep forever and
		 * never notice the deadline has passed */
		/* the IPC reconnect timer bounds the poll as well: while the
		 * subscription is down nothing else would wake the loop for
		 * the retry, and we would sit in poll() forever */
		for (s = g.screens; s; s = s->next) {
			long long now_ms, rem;

			if (s->ipc_fd >= 0 || s->ipc_next_retry_ms == 0)
				continue;
			now_ms = monotonic_ms();
			rem = s->ipc_next_retry_ms - now_ms;
			if (rem <= 0)
				continue;
			if (rem > (long long)INT_MAX)
				rem = (long long)INT_MAX;
			if (timeout < 0 || rem < (long long)timeout)
				timeout = (int)rem;
		}
		if (!g.paused && !g.cfg_suspended && g.cfg.exit_without_wmaker_minutes > 0) {
			long long rem = g.no_wmaker_deadline_ms - monotonic_ms();

			if (rem <= 0) {
				fprintf(stderr, WMCOMPD_PROG
					": no stable wmaker IPC for %ld minutes, exiting\n",
					g.cfg.exit_without_wmaker_minutes);
				break;
			}
			if (rem > (long long)INT_MAX)
				rem = (long long)INT_MAX;
			if (timeout < 0 || rem < (long long)timeout)
				timeout = (int)rem;
		}

#ifdef HAVE_XCB_PRESENT
		for (s = g.screens; s; s = s->next) {
			if (s->present_ok && s->present_outstanding
			    && monotonic_ms() > s->present_wait_deadline) {
				debug_log("screen %d: present never signalled, "
				  "entering drain (grace %d ms)", s->number,
				  PRESENT_DRAIN_GRACE_MS);
				if (g.opt_metrics) {
					s->present_timeouts++;
					if (s->present_damage_ms
					    && (!s->damage_pending_ms
						|| s->present_damage_ms < s->damage_pending_ms))
						s->damage_pending_ms = s->present_damage_ms;
					metrics_log("event=present_timeout screen=%d serial=%u "
						    "wait_ms=500 damage_age_ms=%lld", s->number,
						    s->present_serial, s->damage_pending_ms
						    ? monotonic_ms() - s->damage_pending_ms : -1LL);
					s->present_damage_ms = 0;
				}
				s->present_ok = false;
				s->present_drain = true;
				s->present_drain_deadline = monotonic_ms() + PRESENT_DRAIN_GRACE_MS;
				damage_add_full(s);
				s->need_repaint = true;
			}
		}
		for (s = g.screens; s; s = s->next) {
			if (s->present_drain
			    && monotonic_ms() > s->present_drain_deadline) {
				debug_log("screen %d: present drain grace expired, "
				  "resuming fallback copies", s->number);
				s->present_drain = false;
				s->present_drain_deadline = 0;
				s->present_outstanding = false;
				s->present_wait_deadline = 0;
				damage_add_full(s);
				s->need_repaint = true;
			}
		}
#endif

		frame_wait = paint_due_frames(false);
		if (frame_wait >= 0 && (timeout < 0 || frame_wait < timeout))
			timeout = frame_wait;

		/* build poll set */
		nfds = 0;
		pfd[nfds].fd = xcb_get_file_descriptor(g.conn);
		pfd[nfds].events = POLLIN;
		pfd[nfds].revents = 0;
		nfds++;
		pfd[nfds].fd = g.sig_pipe[0];
		pfd[nfds].events = POLLIN;
		pfd[nfds].revents = 0;
		nfds++;
#ifdef HAVE_INOTIFY
		if (g.inotify_fd >= 0) {
			pfd[nfds].fd = g.inotify_fd;
			pfd[nfds].events = POLLIN;
			pfd[nfds].revents = 0;
			nfds++;
		}
#endif
		for (s = g.screens; s; s = s->next) {
			if (s->ipc_fd >= 0) {
				pfd[nfds].fd = s->ipc_fd;
				pfd[nfds].events = POLLIN;
				pfd[nfds].revents = 0;
				nfds++;
			}
			if (s->ctrl_fd >= 0) {
				pfd[nfds].fd = s->ctrl_fd;
				pfd[nfds].events = POLLIN;
				pfd[nfds].revents = 0;
				nfds++;
			}
		}

		xcb_flush(g.conn);
		/* Replies can have moved events from the socket into XCB's queue. */
		queued_event = xcb_poll_for_queued_event(g.conn);
		rc = queued_event ? 0 : poll(pfd, nfds, timeout);
		if (rc < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (pfd[0].revents & (POLLERR | POLLHUP | POLLNVAL)) {
			debug_log("X connection closed, exiting");
			break;
		}

		i = 1;
		if (pfd[i].revents & POLLIN) {
			unsigned char drain[64];
			ssize_t n;

			do {
				n = read(g.sig_pipe[0], drain, sizeof(drain));
			} while (n > 0);
		}
		i = 2;
#ifdef HAVE_INOTIFY
		if (g.inotify_fd >= 0) {
			if (pfd[i].revents & POLLIN) {
				if (inotify_drain()) {
					reload_config();
					/* reinstall so a defaults dir created since
					 * startup is picked up */
					inotify_watch_update();
				}
			}
			i++;
		}
#endif
		for (s = g.screens; s; s = s->next) {
			int have_ipc = s->ipc_fd >= 0;

			if (have_ipc && (pfd[i].revents & (POLLIN | POLLERR | POLLHUP)))
				ipc_service(s);
			if (have_ipc)
				i++;
			if (s->ctrl_fd >= 0) {
				if (pfd[i].revents & POLLIN)
					ctrl_service(s);
				i++;
			}
		}

		/* X events */
		drain_started_us = g.opt_metrics ? monotonic_us() : 0;
		for (;;) {
			xcb_generic_event_t *ev;
			long long batch_started_us = monotonic_us();
			int batch_count = 0;
			bool queue_empty = false;

			for (batch_count = 0; batch_count < X_EVENT_BATCH; batch_count++) {
				if (queued_event) {
					ev = queued_event;
					queued_event = NULL;
				} else {
					ev = xcb_poll_for_event(g.conn);
				}
				if (!ev) {
					queue_empty = true;
					break;
				}
				dispatch_event(ev);
				free(ev);
				if (g.opt_metrics)
					g.x_events++;
			}
			if (g.opt_metrics && batch_count > 0) {
				long long batch_us = monotonic_us() - batch_started_us;

				g.x_batches++;
				if ((uint64_t)batch_count > g.x_max_batch)
					g.x_max_batch = batch_count;
				g.last_x_drain_us = monotonic_us() - drain_started_us;
				if (g.last_x_drain_us > g.max_x_drain_us)
					g.max_x_drain_us = g.last_x_drain_us;
				metrics_log("event=event_batch events=%d more=%d time_us=%lld",
					    batch_count, !queue_empty, batch_us);
			}
			if (g.metrics_pending) {
				g.metrics_pending = 0;
				metrics_dump();
			}
			(void)paint_due_frames(!queue_empty);
			if (queue_empty || g.shutdown_pending || xcb_connection_has_error(g.conn))
				break;
		}

	}
}

/* ---- pid file ------------------------------------------------------- */

static void pid_file_write(void)
{
	int fd;
	char buf[32];
	ssize_t n, want;

	fd = open(g.opt_pid_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd < 0)
		fatal("cannot open pid file %s: %s", g.opt_pid_path, strerror(errno));
	snprintf(buf, sizeof(buf), "%ld\n", (long)getpid());
	want = (ssize_t)strlen(buf);
	n = write(fd, buf, (size_t)want);
	if (close(fd) < 0 || n != want)
		fatal("cannot write pid file %s: %s", g.opt_pid_path,
		      n < 0 ? strerror(errno) : "short write");
	g.pid_file_written = true;
}

static void pid_file_remove(void)
{
	if (!g.pid_file_written || !g.opt_pid_path)
		return;
	if (unlink(g.opt_pid_path) < 0 && errno != ENOENT)
		debug_log("cannot remove pid file %s: %s", g.opt_pid_path,
			  strerror(errno));
	g.pid_file_written = false;
}

/* ---- benchmark mode ------------------------------------------------- */

static void benchmark_drain_events(void)
{
	xcb_generic_event_t *ev;

	for (;;) {
		ev = xcb_poll_for_event(g.conn);
		if (!ev)
			return;
		dispatch_event(ev);
		free(ev);
		if (g.opt_metrics)
			g.x_events++;
	}
}

/* force a request round trip so the server has executed everything the
 * frame emitted; without it the per-frame timing only sees request
 * emission, not the actual compositing work */
static void benchmark_sync(void)
{
	xcb_generic_error_t *err = NULL;
	xcb_get_input_focus_cookie_t cookie;
	xcb_get_input_focus_reply_t *reply;

	cookie = xcb_get_input_focus(g.conn);
	reply = xcb_get_input_focus_reply(g.conn, cookie, &err);
	free(reply);
	free(err);
}

/* paint full frames back to back, bypassing refresh pacing, and print one
 * summary line per screen. Events are drained between frames so Present
 * completions are processed and the server does not backlog; frames whose
 * publication is held back by an outstanding Present are counted
 * separately from completed paints. emit_* measures the CPU time inside
 * paint_screen plus the event drain, total_* adds a forced round trip so
 * the server-side cost of the frame is included */
static void run_benchmark(int frames)
{
	struct root_screen *s;

	for (s = g.screens; s; s = s->next) {
		long long e_min = LLONG_MAX, e_max = 0, e_tot = 0;
		long long t_min = LLONG_MAX, t_max = 0, t_tot = 0, t_wall0, t_wall1;
		int painted = 0, held = 0, i;

		if (g.paused || g.cfg_suspended || s->outputs_off) {
			printf("benchmark screen=%d skipped (%s)\n", s->number,
			       g.paused ? "paused" : g.cfg_suspended ? "disabled" : "outputs off");
			continue;
		}
		if (screen_has_unredirected(s)) {
			printf("benchmark screen=%d skipped (an unredirected window "
			       "covers the root)\n", s->number);
			continue;
		}
		t_wall0 = monotonic_us();
		for (i = 0; i < frames && !g.shutdown_pending; i++) {
			long long t0, t1, t2, dt_emit, dt_total;
			bool ok;

			damage_add_full(s);
			xcb_flush(g.conn);
			t0 = monotonic_us();
			ok = paint_screen(s, 0, false);
			t1 = monotonic_us();
			benchmark_drain_events();
			benchmark_sync();
			t2 = monotonic_us();
			if (!ok) {
				held++;
				continue;
			}
			dt_emit = t1 - t0;
			dt_total = t2 - t0;
			if (dt_emit < e_min)
				e_min = dt_emit;
			if (dt_emit > e_max)
				e_max = dt_emit;
			e_tot += dt_emit;
			if (dt_total < t_min)
				t_min = dt_total;
			if (dt_total > t_max)
				t_max = dt_total;
			t_tot += dt_total;
			painted++;
			s->need_repaint = false;
			s->last_frame_ms = monotonic_ms();
		}
		t_wall1 = monotonic_us();
		if (painted == 0) {
			printf("benchmark screen=%d frames=0 held=%d "
			       "(no frame completed)\n", s->number, held);
			continue;
		}
		printf("benchmark screen=%d frames=%d held=%d "
		       "emit_us min=%lld avg=%lld max=%lld "
		       "total_us min=%lld avg=%lld max=%lld wall_ms=%lld\n",
		       s->number, painted, held,
		       e_min, e_tot / painted, e_max,
		       t_min, t_tot / painted, t_max,
		       (t_wall1 - t_wall0) / 1000);
		fflush(stdout);
	}
}

/* ---- extension probing ---------------------------------------------- */

static void fatal(const char *fmt, ...)
{
	va_list ap;

	pid_file_remove();
	va_start(ap, fmt);
	fprintf(stderr, WMCOMPD_PROG ": ");
	vfprintf(stderr, fmt, ap);
	fprintf(stderr, "\n");
	va_end(ap);
	exit(1);
}

static bool query_composite(void)
{
	xcb_composite_query_version_reply_t *rep;
	bool ok;

	rep = xcb_composite_query_version_reply(g.conn,
						xcb_composite_query_version(g.conn,
									      0, 2),
						NULL);
	ok = rep && (rep->major_version > 0
		      || (rep->major_version == 0 && rep->minor_version >= 2));
	free(rep);
	return ok;
}

static bool query_damage(void)
{
	xcb_damage_query_version_reply_t *rep;
	bool ok = false;
	const xcb_query_extension_reply_t *xer;

	xer = xcb_get_extension_data(g.conn, &xcb_damage_id);
	if (!xer || !xer->present)
		return false;
	g.damage_event_base = xer->first_event;
	rep = xcb_damage_query_version_reply(g.conn,
					     xcb_damage_query_version(g.conn,
								      1, 1),
					     NULL);
	ok = rep != NULL;
	free(rep);
	return ok;
}

static bool query_render(void)
{
	xcb_render_query_version_reply_t *rep;
	bool ok;

	rep = xcb_render_query_version_reply(g.conn,
					     xcb_render_query_version(g.conn,
								     0, 11),
					     NULL);
	ok = rep != NULL;
	free(rep);
	return ok;
}

static void probe_soft_extensions(void)
{
	const xcb_query_extension_reply_t *xer;

	xer = xcb_get_extension_data(g.conn, &xcb_shape_id);
	g.shape_event_base = (xer && xer->present) ? xer->first_event : -1;

	xer = xcb_get_extension_data(g.conn, &xcb_xfixes_id);
	if (xer && xer->present) {
		xcb_xfixes_query_version_reply_t *vr;

		vr = xcb_xfixes_query_version_reply(g.conn,
						     xcb_xfixes_query_version(g.conn, 5, 0),
						     NULL);
		g.xfixes_event_base = vr ? xer->first_event : -1;
		free(vr);
	} else {
		g.xfixes_event_base = -1;
	}

	xer = xcb_get_extension_data(g.conn, &xcb_randr_id);
	g.randr_event_base = (xer && xer->present) ? xer->first_event : -1;

#ifdef HAVE_XCB_PRESENT
	xer = xcb_get_extension_data(g.conn, &xcb_present_id);
	g.present_major_opcode = (xer && xer->present) ? xer->major_opcode : -1;
	if (xer && xer->present) {
		xcb_present_query_version_reply_t *vr;

		vr = xcb_present_query_version_reply(g.conn,
							xcb_present_query_version(g.conn, 1, 0),
							NULL);
		g.present_supported = vr != NULL;
		free(vr);
	}
#else
	g.present_supported = false;
#endif
}

/* select RandR screen-change notifications on every root */
static void select_randr_events(void)
{
	struct root_screen *s;

	if (g.randr_event_base < 0)
		return;
	for (s = g.screens; s; s = s->next)
		xcb_randr_select_input(g.conn, s->root,
				       XCB_RANDR_NOTIFY_MASK_SCREEN_CHANGE
				       | XCB_RANDR_NOTIFY_MASK_CRTC_CHANGE
				       | XCB_RANDR_NOTIFY_MASK_OUTPUT_CHANGE);
}

/* ---- second-instance command forwarding ----------------------------- */

static int forward_ctrl(const char *msg)
{
	struct sockaddr_un addr;
	char *path;
	char buf[CTRL_BUF];
	int fd, rc;
	ssize_t sent;

	snprintf(buf, sizeof(buf), "%s", msg);

	path = comp_socket_path(NULL);
	if (!path)
		return 1;
	fd = socket(AF_UNIX, SOCK_DGRAM, 0);
	if (fd < 0) {
		wfree(path);
		return 1;
	}
	memset(&addr, 0, sizeof(addr));
	addr.sun_family = AF_UNIX;
	snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);
	sent = sendto(fd, buf, strlen(buf) + 1, 0,
		      (struct sockaddr *)&addr, sizeof(addr));
	rc = sent >= 0 ? 0 : 1;
	close(fd);
	wfree(path);
	if (rc != 0)
		fprintf(stderr, WMCOMPD_PROG ": no running compositor on this display\n");
	return rc;
}

static bool any_compositor_running(void)
{
	xcb_screen_iterator_t it = xcb_setup_roots_iterator(xcb_get_setup(g.conn));
	int number = 0;

	for (; it.rem; xcb_screen_next(&it), number++) {
		char name[32];
		xcb_atom_t sel;
		xcb_get_selection_owner_reply_t *owner;
		bool owned;

		snprintf(name, sizeof(name), "_NET_WM_CM_S%d", number);
		sel = intern_atom(g.conn, name);
		if (sel == XCB_ATOM_NONE)
			continue;
		owner = xcb_get_selection_owner_reply(g.conn,
						      xcb_get_selection_owner(g.conn, sel),
						      NULL);
		owned = owner && owner->owner != XCB_WINDOW_NONE;
		free(owner);
		if (owned)
			return true;
	}
	return false;
}

/* ---- main ------------------------------------------------------------ */

static void usage(FILE *out)
{
	fprintf(out,
		"Usage: " WMCOMPD_PROG " [--benchmark N] [--no-present] [--debug] [--metrics]\n"
		"       " WMCOMPD_PROG " [--write-pid-path PATH] [-h]\n"
		"       " WMCOMPD_PROG " --pause | --resume\n"
		"       " WMCOMPD_PROG " --version|-v\n"
		"  --benchmark N   paint N full frames per screen as fast as possible,\n"
		"                  print a timing summary, then exit\n"
		"  --no-present   force the refresh-limited fallback path\n"
		"  --force-swap   emulate a flip-style driver on the fallback path:\n"
		"                 only the frame damage leaves the buffer, the rest\n"
		"                 of the root keeps the previous buffer's content.\n"
		"                 Test knob for buffer-swap staleness\n"
		"  --debug        print runtime diagnostics to stderr\n"
		"  --metrics      log persistent frame, damage and event metrics\n"
		"  --write-pid-path PATH\n"
		"                  write the daemon pid to PATH while running,\n"
		"                  remove the file on exit\n"
		"  --pause        pause compositing until wmaker returns or --resume\n"
		"  --resume       re-enable compositing after a pause\n"
		"  -h, --help     show this message\n"
		"  --version, -v  print version information and exit\n");
}

static void cleanup(void)
{
	struct root_screen *s, *next;

	pid_file_remove();
	for (s = g.screens; s; s = next) {
		next = s->next;
		screen_shutdown(s);
		wfree(s);
	}
	wmc_shadow_cache_destroy(&g.shadow_cache);
#ifdef HAVE_INOTIFY
	if (g.inotify_fd >= 0)
		close(g.inotify_fd);
#endif
	close(g.sig_pipe[0]);
	close(g.sig_pipe[1]);
	xcb_disconnect(g.conn);
}

static void handle_hup(int sig)
{
	on_signal(sig);
}

int main(int argc, char **argv)
{
	struct option long_options[] = {
		{ "no-present", no_argument, NULL, 'n' },
		{ "force-swap", no_argument, NULL, 264 },
		{ "debug", no_argument, NULL, 'd' },
		{ "metrics", no_argument, NULL, 'm' },
		{ "benchmark", required_argument, NULL, 262 },
		{ "write-pid-path", required_argument, NULL, 263 },
		{ "pause", no_argument, NULL, 260 },
		{ "resume", no_argument, NULL, 261 },
		{ "help", no_argument, NULL, 'h' },
		{ "version", no_argument, NULL, 'v' },
		{ NULL, 0, NULL, 0 }
	};
	const char *display;
	int opt;
	xcb_timestamp_t ts;

	memset(&g, 0, sizeof(g));
	g.sig_pipe[0] = g.sig_pipe[1] = -1;
	g.damage_event_base = -1;
	g.shape_event_base = -1;
	g.present_major_opcode = -1;
	g.xfixes_event_base = -1;
	g.randr_event_base = -1;
#ifdef HAVE_INOTIFY
	g.inotify_fd = -1;
	g.inotify_wd_user = -1;
	g.inotify_wd_global = -1;
#endif
	wmc_shadow_cache_init(&g.shadow_cache);
	wmc_config_defaults(&g.cfg);

	while ((opt = getopt_long(argc, argv, "dmnhz:v", long_options, NULL)) != -1) {
		switch (opt) {
		case 'n':
			g.opt_no_present = true;
			break;
		case 264:
			g.opt_force_swap = true;
			break;
		case 'd':
			g.opt_debug = true;
			break;
		case 'm':
			g.opt_metrics = true;
			break;
		case 262: {
			char *end;
			long val = strtol(optarg, &end, 10);

			if (!end || *end != '\0' || val < 1 || val > 1000000)
				fatal("--benchmark needs a frame count between 1 and 1000000");
			g.opt_benchmark = (int)val;
			break;
		}
		case 263:
			g.opt_pid_path = optarg;
			break;
		case 260:
			g.opt_pause = true;
			break;
		case 261:
			g.opt_resume = true;
			break;
		case 'h':
			usage(stdout);
			printf("\n" WMCOMPD_PROG " " PACKAGE_VERSION "\n");
			return 0;
		case 'v':
			printf(WMCOMPD_PROG " " PACKAGE_VERSION "\n");
			return 0;
		default:
			usage(stderr);
			return 1;
		}
	}

	display = getenv("DISPLAY");
	if (!display || !*display)
		display = ":0";
	g.conn = xcb_connect(display, NULL);
	if (xcb_connection_has_error(g.conn))
		fatal("cannot open display %s", display);

	/* the second invocation only forwards control commands */
	if (g.opt_pause || g.opt_resume) {
		int rc = forward_ctrl(g.opt_pause ? "pause" : "resume");

		xcb_disconnect(g.conn);
		return rc;
	}

	/* if another compositor owns a CM selection, refuse to start */
	if (any_compositor_running()) {
		fprintf(stderr, WMCOMPD_PROG ": a compositor is already running\n");
		xcb_disconnect(g.conn);
		return 1;
	}

	if (pipe(g.sig_pipe) < 0)
		fatal("pipe failed: %s", strerror(errno));
	fcntl(g.sig_pipe[0], F_SETFL, O_NONBLOCK);
	fcntl(g.sig_pipe[1], F_SETFL, O_NONBLOCK);

	{
		struct sigaction sa;

		/* a peer closing its IPC end must not kill the compositor,
		 * sends fail with EPIPE and the reconnect path handles it */
		sa.sa_handler = SIG_IGN;
		sigemptyset(&sa.sa_mask);
		sa.sa_flags = 0;
		sigaction(SIGPIPE, &sa, NULL);
		sa.sa_handler = on_signal;
		sigemptyset(&sa.sa_mask);
		sa.sa_flags = 0;
		sigaction(SIGTERM, &sa, NULL);
		sigaction(SIGINT, &sa, NULL);
		sa.sa_handler = handle_hup;
		sigaction(SIGHUP, &sa, NULL);
		sa.sa_handler = on_signal;
		sigaction(SIGUSR1, &sa, NULL);
	}

	/* extension probes */
	if (!query_composite())
		fatal("Composite extension (>= 0.2) is not available");
	if (!query_damage())
		fatal("Damage extension is not available");
	if (!query_render())
		fatal("Render extension is not available");
	probe_soft_extensions();
	debug_log("extension bases: damage=%d shape=%d randr=%d xfixes=%d present=%d",
		  g.damage_event_base, g.shape_event_base, g.randr_event_base,
		  g.xfixes_event_base, g.present_major_opcode);

	intern_atoms();

	/* per-screen _NET_WM_CM_S<n> atoms */
	{
		xcb_screen_iterator_t it = xcb_setup_roots_iterator(xcb_get_setup(g.conn));

		g.cm_atom_count = 0;
		for (; it.rem && g.cm_atom_count < 32; xcb_screen_next(&it)) {
			char name[32];

			snprintf(name, sizeof(name), "_NET_WM_CM_S%d",
				 g.cm_atom_count);
			g.cm_atoms[g.cm_atom_count] = intern_atom(g.conn, name);
			g.cm_atom_count++;
		}
	}

	/* load the WMCompositor domain */
	(void)wmc_config_load(&g.cfg);

#ifdef HAVE_INOTIFY
	g.inotify_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
	if (g.inotify_fd >= 0)
		inotify_watch_update();
#endif

	ts = get_server_time();

	/* manage every screen of this display */
	conn_setup_screens(ts);
	sync_disable_composite();

	select_randr_events();

	/* one control socket per screen is bound inside screen_manage */

	g.start_ms = monotonic_ms();
	g.no_wmaker_deadline_ms = monotonic_ms()
		+ (long long)g.cfg.exit_without_wmaker_minutes * 60000;

	if (g.opt_pid_path)
		pid_file_write();

	if (g.opt_benchmark > 0)
		run_benchmark(g.opt_benchmark);
	else
		main_loop();

	cleanup();
	return 0;
}
