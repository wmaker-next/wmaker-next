/*
 *  check_tabview - unit tests for the tab view removal and selection
 *  paths whose delegate callbacks destroy the tab view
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

#include <WINGs/WINGs.h>
#include "check_common.h"

struct destroy_ctx {
	int calls;
};

static void didSelectDestroy(WMTabViewDelegate *self, WMTabView *tabView, WMTabViewItem *item)
{
	struct destroy_ctx *ctx = self->data;

	(void) item;
	ctx->calls++;
	WMDestroyWidget(tabView);
}

static void didChangeDestroy(WMTabViewDelegate *self, WMTabView *tabView)
{
	struct destroy_ctx *ctx = self->data;

	ctx->calls++;
	WMDestroyWidget(tabView);
}

static WMTabViewItem *make_item(WMWindow *window, WMTabView *tabv, int identifier, const char *label)
{
	WMFrame *frame;
	WMTabViewItem *item;

	frame = WMCreateFrame(window);
	WMSetFrameRelief(frame, WRFlat);
	WMResizeWidget(frame, 200, 150);

	item = WMCreateTabViewItemWithIdentifier(identifier);
	WMSetTabViewItemView(item, WMWidgetView(frame));
	WMAddItemInTabView(tabv, item);
	WMSetTabViewItemLabel(item, label);

	return item;
}

static void test_remove_selected_destroys(WMScreen *screen)
{
	WMWindow *window;
	WMTabView *tabv;
	WMTabViewItem *first, *second;
	WMTabViewDelegate delegate;
	struct destroy_ctx ctx;

	memset(&delegate, 0, sizeof(delegate));
	memset(&ctx, 0, sizeof(ctx));
	delegate.didSelectItem = didSelectDestroy;
	delegate.data = &ctx;

	window = WMCreateWindow(screen, "check-tabview-remove");
	WMResizeWidget(window, 400, 300);
	tabv = WMCreateTabView(window);
	WMResizeWidget(tabv, 350, 250);

	first = make_item(window, tabv, 1, "first");
	second = make_item(window, tabv, 2, "second");
	(void) second;

	WMSetTabViewDelegate(tabv, &delegate);
	WMRealizeWidget(window);

	WMRemoveTabViewItem(tabv, first);

	CHECK(ctx.calls == 1);

	/* the frame is a child of the tab view, so it died with it */
	WMSetTabViewItemView(first, NULL);
	WMDestroyTabViewItem(first);
	WMDestroyWidget(window);
}

static void test_explicit_select_destroys(WMScreen *screen)
{
	WMWindow *window;
	WMTabView *tabv;
	WMTabViewItem *first, *second;
	WMTabViewDelegate delegate;
	struct destroy_ctx ctx;

	memset(&delegate, 0, sizeof(delegate));
	memset(&ctx, 0, sizeof(ctx));
	delegate.didSelectItem = didSelectDestroy;
	delegate.data = &ctx;

	window = WMCreateWindow(screen, "check-tabview-select");
	WMResizeWidget(window, 400, 300);
	tabv = WMCreateTabView(window);
	WMResizeWidget(tabv, 350, 250);

	first = make_item(window, tabv, 1, "first");
	second = make_item(window, tabv, 2, "second");

	WMSetTabViewDelegate(tabv, &delegate);
	WMRealizeWidget(window);

	WMSelectTabViewItem(tabv, second);
	(void) first;

	CHECK(ctx.calls == 1);

	WMDestroyWidget(window);
}

static void test_add_destroys(WMScreen *screen)
{
	WMWindow *window;
	WMTabView *tabv;
	WMFrame *frame;
	WMTabViewItem *item;
	WMTabViewDelegate delegate;
	struct destroy_ctx ctx;

	memset(&delegate, 0, sizeof(delegate));
	memset(&ctx, 0, sizeof(ctx));
	delegate.didChangeNumberOfItems = didChangeDestroy;
	delegate.data = &ctx;

	window = WMCreateWindow(screen, "check-tabview-add");
	WMResizeWidget(window, 400, 300);
	tabv = WMCreateTabView(window);
	WMResizeWidget(tabv, 350, 250);
	WMSetTabViewDelegate(tabv, &delegate);
	WMRealizeWidget(window);

	frame = WMCreateFrame(window);
	WMSetFrameRelief(frame, WRFlat);
	WMResizeWidget(frame, 200, 150);
	item = WMCreateTabViewItemWithIdentifier(1);
	WMSetTabViewItemView(item, WMWidgetView(frame));
	WMSetTabViewItemLabel(item, "first");
	WMAddItemInTabView(tabv, item);

	CHECK(ctx.calls == 1);

	/* the tab view destructor freed the item with the tab view */
	(void)item;
	WMDestroyWidget(window);
}

int main(int argc, char **argv)
{
	xcb_connection_t *connection;
	WMScreen *screen;
	int screen_number;

	WMInitializeApplication("CheckTabView", &argc, argv);
	connection = xcb_connect(NULL, &screen_number);
	if (xcb_connection_has_error(connection)) {
		fprintf(stderr, "SKIP: no display\n");
		xcb_disconnect(connection);
		return 77;
	}
	screen = WMCreateScreen(connection, screen_number);
	if (!screen) {
		fprintf(stderr, "FAIL: cannot create WINGs screen\n");
		xcb_disconnect(connection);
		return 1;
	}

	test_remove_selected_destroys(screen);
	test_explicit_select_destroys(screen);
	test_add_destroys(screen);

	WMShutdownScreen(screen);
	WMShutdownFonts();
	wutil_shutdown();
	xcb_disconnect(connection);
	return check_report("tabview destroy in delegate");
}
