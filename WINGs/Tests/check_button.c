/*
 *  check_button - unit tests for WMPerformButtonClick when the button
 *  action destroys the window that holds the button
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

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <WINGs/WINGs.h>
#include <WINGs/WINGsP.h>
#include "check_common.h"

static int badDrawablePutImage;

static void errorHook(xcb_connection_t *dpy, unsigned int error_code,
		      unsigned int major_opcode, unsigned int minor_opcode,
		      unsigned long resource_id, unsigned long serial)
{
	(void)dpy;
	(void)minor_opcode;
	(void)resource_id;
	(void)serial;

	/* 9 is BadDrawable and 72 is X_PutImage */
	if (error_code == 9 && major_opcode == 72)
		badDrawablePutImage++;
}

struct destroyCtx {
	xcb_connection_t *conn;
	xcb_window_t wrapper;
	WMWindow *window;
};

static void destroyWindowAction(WMWidget *self, void *data)
{
	struct destroyCtx *ctx = data;

	(void)self;
	/* mirror the docked app settings panel close, the WINGs window
	 * goes first and the wrapper X window holding it right after */
	WMDestroyWidget(ctx->window);
	xcb_destroy_window(ctx->conn, ctx->wrapper);
}

static void drainEvents(xcb_connection_t *conn, int handle)
{
	xcb_generic_event_t *ev;
	int guard;

	for (guard = 0; guard < 1000; guard++) {
		if (!WXEvqPending(conn))
			break;
		if (!WXEvqNext(conn, &ev))
			break;
		if (handle && ev)
			WMHandleEvent(ev);
		free(ev);
	}
}

static void test_perform_click_destroys_window(WMScreen *screen, xcb_connection_t *conn, int retainToplevel)
{
	struct destroyCtx ctx;
	WMWindow *window;
	WMBox *box;
	WMButton *button;
	WMView *toplevel = NULL;

	memset(&ctx, 0, sizeof(ctx));
	window = WMCreateWindow(screen, "check-button-destroy");
	WMResizeWidget(window, 300, 200);
	box = WMCreateBox(window);
	WMResizeWidget(box, 280, 180);
	WMMoveWidget(box, 10, 10);
	button = WMCreateCommandButton(box);
	WMSetButtonText(button, "Cancel");
	WMResizeWidget(button, 80, 24);
	WMMoveWidget(button, 10, 10);

	ctx.conn = conn;
	ctx.window = window;
	WMSetButtonAction(button, destroyWindowAction, &ctx);

	WMRealizeWidget(window);
	WMMapSubwidgets(window);
	WMMapSubwidgets(box);
	WMMapWidget(button);
	WMMapWidget(window);

	ctx.wrapper = xcb_generate_id(conn);
	xcb_create_window(conn, XCB_COPY_FROM_PARENT, ctx.wrapper,
			  screen->rootWin, 0, 0, 300, 200, 0,
			  XCB_WINDOW_CLASS_COPY_FROM_PARENT, XCB_COPY_FROM_PARENT,
			  XCB_CW_BACK_PIXEL | XCB_CW_BORDER_PIXEL, (const uint32_t[]){ 0, 0 });
	xcb_reparent_window(conn, WMWidgetXID(window), ctx.wrapper, 0, 0);
	xcb_flush(conn);
	usleep(100000);
	drainEvents(conn, 1);

	badDrawablePutImage = 0;
	if (retainToplevel) {
		/* the key event dispatch retains the toplevel across the
		 * ESC handler that performs this click */
		toplevel = WMWidgetView(window);
		W_RetainView(toplevel);
	}
	WMPerformButtonClick(button);
	xcb_flush(conn);
	usleep(100000);
	drainEvents(conn, 0);
	CHECK(badDrawablePutImage == 0);

	if (toplevel) {
		W_ReleaseView(toplevel);
		xcb_flush(conn);
		usleep(100000);
		drainEvents(conn, 0);
	}
}

int main(int argc, char **argv)
{
	xcb_connection_t *connection;
	WMScreen *screen;
	int screen_number;

	WMInitializeApplication("CheckButton", &argc, argv);
	connection = xcb_connect(NULL, &screen_number);
	if (xcb_connection_has_error(connection)) {
		fprintf(stderr, "SKIP: no display\n");
		xcb_disconnect(connection);
		return 77;
	}
	WXEvqSetErrorHook(errorHook);
	screen = WMCreateScreen(connection, screen_number);
	if (!screen) {
		fprintf(stderr, "FAIL: cannot create WINGs screen\n");
		xcb_disconnect(connection);
		return 1;
	}

	test_perform_click_destroys_window(screen, connection, 1);
	test_perform_click_destroys_window(screen, connection, 0);

	WMShutdownScreen(screen);
	WMShutdownFonts();
	wutil_shutdown();
	xcb_disconnect(connection);
	return check_report("button destroy in perform click");
}
