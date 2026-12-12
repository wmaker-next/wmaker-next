/* osdview.c - generic single-line on-screen-display popup
 *
 *  Window Maker window manager
 *
 *  Copyright (c) 2000 Alfredo K. Kojima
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

#include <cairo.h>
#include <math.h>
#include <pango/pangocairo.h>
#include <strings.h>

#ifdef USE_XSHAPE
#include <xcb/shape.h>
#endif

#include <WINGs/WINGsP.h>

#include "WindowMaker.h"
#include "window.h"
#include "screen.h"
#include "misc.h"
#include "xinerama.h"
#include "config_values.h"
#include "geometry.h"
#include "osdview.h"

#define OSDVIEW_PAD_W 8
#define OSDVIEW_PAD_H 6

/* Control layout sizes are logical units. layoutControl() multiplies
 * them by the screen UI scale so the box keeps its physical size. */
#define CTRL_PAD_W 10
#define CTRL_PAD_H 8
#define CTRL_ICON 48
#define CTRL_GAP 10
#define CTRL_MIN_W 280
#define CTRL_TEXT_MAX_W 240
#define CTRL_BAR_MIN_W 140
#define CTRL_BAR_H 10
#define CTRL_VBAR_H 96
#define CTRL_LINE_GAP 4
#define CTRL_BAR_GAP 6

struct W_OSDView {
	W_Class widgetClass;
	WMView *view;

	WMColor *color;
	WMColor *white;
	WMColor *bgColor;

	WMFont *font;
	WMFont *bold_font;
	double ui_scale;

	char *text;
	WMSize text_size;

	unsigned control_active:1;
	unsigned control_vertical:1;
	WOSDControlKind control_kind;
	char *control_title;
	char *control_subtitle;
	char *control_status;
	int control_value;
	int control_value2;
	RImage *control_art;

	char *disp_title;
	char *disp_subtitle;
	char *disp_status;
	char *disp_contrast;
	int ctrl_width;
	int ctrl_height;
	int ctrl_icon_x;
	int ctrl_icon_y;
	int ctrl_icon;
	int ctrl_text_x;
	int ctrl_title_y;
	int ctrl_sub_y;
	int ctrl_status_y;
	int ctrl_contrast_y;
	int ctrl_bar1_y;
	int ctrl_bar2_y;
	int ctrl_bar_w;
	int ctrl_vbar_x1;
	int ctrl_vbar_x2;
	int ctrl_vbar_y;
	int ctrl_vbar_h;

	WCairoSurface *csurf;

	/* whole-frame opacity applied in paint(), 1.0 unless the caller
	 * is running a fade (only the workspace-name OSD does). Values
	 * below 1.0 are only visually meaningful when view->flags.argb
	 * held after realize, otherwise the RGB24 blit just darkens. */
	double alpha;

	unsigned transparent:1;
	unsigned fixed_size:1;
	unsigned type_published:1;
	unsigned shape_dirty:1;
};

static void handleEvents(xcb_generic_event_t *event, void *clientData);
static void paint(WOSDView *osd);

static int ctrlScale(WOSDView *osd, int logical)
{
	int v = (int)(logical * osd->ui_scale + 0.5);

	return v < 1 ? 1 : v;
}

static int utf8Step(const unsigned char *s)
{
	unsigned char c = *s;

	if (c < 0x80)
		return 1;
	if ((c & 0xe0) == 0xc0)
		return 2;
	if ((c & 0xf0) == 0xe0)
		return 3;
	if ((c & 0xf8) == 0xf0)
		return 4;
	return 1;
}

static char *ellipsizeText(WMFont *font, const char *text, int max_w)
{
	static const char ellipsis[] = "\xe2\x80\xa6";
	int len, ell_w, i, prefix;
	char *out;

	if (!text)
		text = "";
	len = (int)strlen(text);
	if (WMWidthOfString(font, text, len) <= max_w)
		return wstrdup(text);

	ell_w = WMWidthOfString(font, ellipsis, 3);
	prefix = 0;
	i = 0;
	while (i < len) {
		int step = utf8Step((const unsigned char *)text + i);

		if (i + step > len)
			break;
		if (WMWidthOfString(font, text, i + step) + ell_w > max_w)
			break;
		i += step;
		prefix = i;
	}
	out = wmalloc(prefix + 3 + 1);
	memcpy(out, text, prefix);
	memcpy(out + prefix, ellipsis, 3);
	out[prefix + 3] = '\0';
	return out;
}

static void clearControlContent(WOSDView *osd)
{
	osd->control_active = 0;
	osd->control_kind = WOSD_CONTROL_NONE;
	osd->control_value = -1;
	osd->control_value2 = -1;
	if (osd->control_title)
		wfree(osd->control_title);
	osd->control_title = NULL;
	if (osd->control_subtitle)
		wfree(osd->control_subtitle);
	osd->control_subtitle = NULL;
	if (osd->control_status)
		wfree(osd->control_status);
	osd->control_status = NULL;
	if (osd->disp_title)
		wfree(osd->disp_title);
	osd->disp_title = NULL;
	if (osd->disp_subtitle)
		wfree(osd->disp_subtitle);
	osd->disp_subtitle = NULL;
	if (osd->disp_status)
		wfree(osd->disp_status);
	osd->disp_status = NULL;
	if (osd->disp_contrast)
		wfree(osd->disp_contrast);
	osd->disp_contrast = NULL;
	if (osd->control_art) {
		RReleaseImage(osd->control_art);
		osd->control_art = NULL;
	}
}

static void layoutControl(WOSDView *osd)
{
	int pad_w = ctrlScale(osd, CTRL_PAD_W);
	int pad_h = ctrlScale(osd, CTRL_PAD_H);
	int icon = ctrlScale(osd, CTRL_ICON);
	int gap = ctrlScale(osd, CTRL_GAP);
	int bar_h = ctrlScale(osd, CTRL_BAR_H);
	int line_gap = ctrlScale(osd, CTRL_LINE_GAP);
	int bar_gap = ctrlScale(osd, CTRL_BAR_GAP);
	int max_text_w = ctrlScale(osd, CTRL_TEXT_MAX_W);
	int bold_h = WMFontHeight(osd->bold_font);
	int reg_h = WMFontHeight(osd->font);
	int has_bar2 = osd->control_kind == WOSD_CONTROL_DISPLAY && osd->control_value2 >= 0;
	int has_bar1 = osd->control_kind == WOSD_CONTROL_AUDIO ||
		(osd->control_kind == WOSD_CONTROL_DISPLAY &&
		 (osd->control_value >= 0 || osd->control_value2 < 0));
	int bar_count = (has_bar1 ? 1 : 0) + (has_bar2 ? 1 : 0);
	int bar_col_w = 0;
	int labeled = !((osd->control_kind == WOSD_CONTROL_DISPLAY ||
			osd->control_kind == WOSD_CONTROL_AUDIO) &&
		       (osd->control_value >= 0 || osd->control_value2 >= 0));
	int text_w, col_w, total_w, cur;

	if (osd->disp_title)
		wfree(osd->disp_title);
	if (osd->disp_subtitle)
		wfree(osd->disp_subtitle);
	if (osd->disp_status)
		wfree(osd->disp_status);
	if (osd->disp_contrast)
		wfree(osd->disp_contrast);
	if (!labeled) {
		int extent = bar_count * bar_h + (bar_count > 1 ? bar_gap : 0);

		osd->disp_title = NULL;
		osd->disp_subtitle = NULL;
		osd->disp_status = NULL;
		osd->disp_contrast = NULL;
		osd->ctrl_icon = icon;
		osd->ctrl_title_y = -1;
		osd->ctrl_sub_y = -1;
		osd->ctrl_status_y = -1;
		osd->ctrl_contrast_y = -1;
		osd->ctrl_bar1_y = -1;
		osd->ctrl_bar2_y = -1;
		osd->ctrl_vbar_x1 = -1;
		osd->ctrl_vbar_x2 = -1;
		osd->ctrl_vbar_y = 0;
		osd->ctrl_vbar_h = 0;
		osd->ctrl_bar_w = 0;
		if (osd->control_vertical) {
			int vbar_h = ctrlScale(osd, CTRL_VBAR_H);
			int content_w = icon > extent ? icon : extent;
			int bx = pad_w + (content_w - extent) / 2;

			osd->ctrl_width = pad_w + content_w + pad_w;
			osd->ctrl_height = pad_h + vbar_h + gap + icon + pad_h;
			osd->ctrl_text_x = pad_w;
			osd->ctrl_icon_x = pad_w + (content_w - icon) / 2;
			osd->ctrl_icon_y = pad_h + vbar_h + gap;
			osd->ctrl_vbar_y = pad_h;
			osd->ctrl_vbar_h = vbar_h;
			if (has_bar1) {
				osd->ctrl_vbar_x1 = bx;
				bx += bar_h + bar_gap;
			}
			if (has_bar2)
				osd->ctrl_vbar_x2 = bx;
		} else {
			int inner_h = icon > extent ? icon : extent;
			int by = pad_h + (inner_h - extent) / 2;

			osd->ctrl_width = pad_w + icon + gap +
				ctrlScale(osd, CTRL_BAR_MIN_W) + pad_w;
			if (osd->ctrl_width < ctrlScale(osd, CTRL_MIN_W))
				osd->ctrl_width = ctrlScale(osd, CTRL_MIN_W);
			osd->ctrl_height = inner_h + 2 * pad_h;
			osd->ctrl_text_x = pad_w + icon + gap;
			osd->ctrl_bar_w = osd->ctrl_width -
				(pad_w + icon + gap + pad_w);
			osd->ctrl_icon_x = pad_w;
			osd->ctrl_icon_y = pad_h + (inner_h - icon) / 2;
			if (has_bar1) {
				osd->ctrl_bar1_y = by;
				by += bar_h + bar_gap;
			}
			if (has_bar2)
				osd->ctrl_bar2_y = by;
		}
		return;
	}
	osd->disp_title = ellipsizeText(osd->bold_font, osd->control_title, max_text_w);
	osd->disp_subtitle = ellipsizeText(osd->font, osd->control_subtitle, max_text_w);
	osd->disp_status = ellipsizeText(osd->font, osd->control_status, max_text_w);
	osd->disp_contrast = has_bar2 && osd->control_value >= 0
		? ellipsizeText(osd->font, _("Contrast"), max_text_w) : NULL;

	text_w = WMWidthOfString(osd->bold_font, osd->disp_title, (int)strlen(osd->disp_title));
	if (osd->disp_subtitle) {
		int w = WMWidthOfString(osd->font, osd->disp_subtitle, (int)strlen(osd->disp_subtitle));

		if (w > text_w)
			text_w = w;
	}
	if (osd->disp_status) {
		int w = WMWidthOfString(osd->font, osd->disp_status, (int)strlen(osd->disp_status));

		if (w > text_w)
			text_w = w;
	}
	if (osd->disp_contrast) {
		int w = WMWidthOfString(osd->font, osd->disp_contrast, (int)strlen(osd->disp_contrast));

		if (w > text_w)
			text_w = w;
	}

	col_w = text_w;
	if (!osd->control_vertical &&
	    (osd->control_kind == WOSD_CONTROL_DISPLAY || osd->control_kind == WOSD_CONTROL_AUDIO)) {
		int bar_min = ctrlScale(osd, CTRL_BAR_MIN_W);

		if (bar_min > col_w)
			col_w = bar_min;
	}
	if (osd->control_vertical && bar_count > 0)
		bar_col_w = gap + bar_count * bar_h + (bar_count > 1 ? bar_gap : 0);
	total_w = pad_w + icon + gap + col_w + bar_col_w + pad_w;
	if (total_w < ctrlScale(osd, CTRL_MIN_W))
		total_w = ctrlScale(osd, CTRL_MIN_W);
	col_w = total_w - (pad_w + icon + gap + bar_col_w + pad_w);
	if (col_w < 1)
		col_w = 1;

	osd->ctrl_width = total_w;
	osd->ctrl_text_x = pad_w + icon + gap;
	osd->ctrl_icon = icon;
	osd->ctrl_bar_w = col_w;
	osd->ctrl_title_y = pad_h;
	osd->ctrl_sub_y = -1;
	osd->ctrl_status_y = -1;
	osd->ctrl_contrast_y = -1;
	osd->ctrl_bar1_y = -1;
	osd->ctrl_bar2_y = -1;
	osd->ctrl_vbar_x1 = -1;
	osd->ctrl_vbar_x2 = -1;
	osd->ctrl_vbar_y = 0;
	osd->ctrl_vbar_h = 0;

	cur = pad_h + bold_h;
	if (osd->control_kind == WOSD_CONTROL_MEDIA) {
		cur += line_gap;
		osd->ctrl_sub_y = cur;
		cur += reg_h + line_gap;
		osd->ctrl_status_y = cur;
		cur += reg_h;
	} else if (osd->control_kind == WOSD_CONTROL_AUDIO) {
		if (!osd->control_vertical) {
			cur += bar_gap;
			osd->ctrl_bar1_y = cur;
			cur += bar_h + line_gap;
		} else
			cur += line_gap;
		osd->ctrl_status_y = cur;
		cur += reg_h;
	} else if (!osd->control_vertical) {
		if (osd->control_value >= 0 || osd->control_value2 < 0) {
			cur += bar_gap;
			osd->ctrl_bar1_y = cur;
			cur += bar_h;
		}
		if (has_bar2) {
			cur += bar_gap;
			if (osd->disp_contrast) {
				osd->ctrl_contrast_y = cur;
				cur += reg_h + line_gap;
			}
			osd->ctrl_bar2_y = cur;
			cur += bar_h;
		}
	} else if (has_bar2 && osd->disp_contrast) {
		cur += line_gap;
		osd->ctrl_contrast_y = cur;
		cur += reg_h;
	}

	osd->ctrl_height = cur + pad_h;
	if (osd->ctrl_height < icon + 2 * pad_h)
		osd->ctrl_height = icon + 2 * pad_h;
	if (osd->control_vertical && bar_count > 0) {
		int bx = pad_w + icon + gap + col_w + gap;

		osd->ctrl_vbar_y = pad_h;
		osd->ctrl_vbar_h = osd->ctrl_height - 2 * pad_h;
		if (has_bar1) {
			osd->ctrl_vbar_x1 = bx;
			bx += bar_h + bar_gap;
		}
		if (has_bar2)
			osd->ctrl_vbar_x2 = bx;
	}
	osd->ctrl_icon_x = pad_w;
	osd->ctrl_icon_y = (osd->ctrl_height - icon) / 2;
}

#ifdef USE_XSHAPE
static void applyTextShape(WOSDView *osd, int width, int height)
{
	cairo_surface_t *surface;
	cairo_t *cr;
	xcb_rectangle_t *rectangles;
	int rectangle_count;
	int x, y;

	if (!osd->transparent || osd->view->flags.argb) {
		xcb_shape_mask(wdisp->conn, XCB_SHAPE_SO_SET, XCB_SHAPE_SK_BOUNDING,
			       W_VIEW_DRAWABLE(osd->view), 0, 0, XCB_NONE);
		return;
	}

	surface = cairo_image_surface_create(CAIRO_FORMAT_A8, width, height);
	cr = cairo_create(surface);
	cairo_set_source_rgba(cr, 0, 0, 0, 0);
	cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
	cairo_paint(cr);
	cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
	if (osd->text) {
		pango_layout_set_text(osd->font->layout, osd->text, -1);
		pango_cairo_update_layout(cr, osd->font->layout);
		cairo_set_source_rgb(cr, 1, 1, 1);
		cairo_move_to(cr,
			      (width - osd->text_size.width) / 2,
			      (height - osd->text_size.height) / 2);
		pango_cairo_show_layout(cr, osd->font->layout);
	}
	cairo_destroy(cr);
	cairo_surface_flush(surface);

	rectangles = wmalloc(sizeof(*rectangles) * (size_t)width * height);
	rectangle_count = 0;
	for (y = 0; y < height; y++) {
		const unsigned char *row = cairo_image_surface_get_data(surface)
			+ y * cairo_image_surface_get_stride(surface);
		for (x = 0; x < width;) {
			int start;

			while (x < width && row[x] == 0)
				x++;
			start = x;
			while (x < width && row[x] > 0)
				x++;
			if (x > start) {
				rectangles[rectangle_count].x = start;
				rectangles[rectangle_count].y = y;
				rectangles[rectangle_count].width = x - start;
				rectangles[rectangle_count].height = 1;
				rectangle_count++;
			}
		}
	}

	xcb_shape_rectangles(wdisp->conn, XCB_SHAPE_SO_SET, XCB_SHAPE_SK_BOUNDING,
			     3, W_VIEW_DRAWABLE(osd->view),
			     0, 0, rectangle_count, rectangles);
	xcb_flush(wdisp->conn);
	wfree(rectangles);
	cairo_surface_destroy(surface);
}
#endif

WOSDView *WCreateOSDView(WMScreen *scr)
{
	WOSDView *osd;
	static W_Class widgetClass = 0;

	if (!widgetClass)
		widgetClass = W_RegisterUserWidget();

	osd = wmalloc(sizeof(WOSDView));
	osd->widgetClass = widgetClass;

	osd->view = W_CreateUnmanagedTopView(scr);
	if (!osd->view) {
		wfree(osd);
		return NULL;
	}
	osd->view->self = osd;
	osd->alpha = 1.0;
	osd->shape_dirty = 1;

	/* opt into the depth-32 visual so WSetOSDViewAlpha() can ramp a
	 * real alpha channel. Only when a compositor owns _NET_WM_CM_Sn,
	 * else alpha=0 pixels would render as opaque black. W_RealizeView()
	 * clears the flag again if the server has no depth-32 visual, and
	 * paint() reads it back to pick the surface format. */
	if (scr->rcontext->xvisual_argb && scr->compositor_running)
		osd->view->flags.argb = 1;

	/* The Floating MoveDisplay/ResizeDisplay mode moves this window
	 * (wMouseMoveWindow) on every motion step while the non-opaque
	 * move/resize loop
	 * holds wXGrabServer(), so client repaints for the area it vacates are
	 * blocked and a blue trail accumulates over any window the pointer
	 * crosses. With save_under the X server restores the obscured pixels
	 * itself on each move so no client repaint is needed under the grab,
	 * the window is small and never resized so the saved pixmap cost is
	 * negligible, and under a compositor save_under is a no-op. */
	osd->view->attribFlags |= XCB_CW_SAVE_UNDER;
	osd->view->attribs.save_under = true;

	osd->ui_scale = WMScreenUIScale(scr);
	osd->font = WMSystemFontOfSize(scr, 12);
	if (!osd->font) {
		W_DestroyView(osd->view);
		wfree(osd);
		return NULL;
	}
	osd->bold_font = WMBoldSystemFontOfSize(scr, 12);
	if (!osd->bold_font)
		osd->bold_font = WMRetainFont(osd->font);
	osd->control_value = -1;
	osd->control_value2 = -1;

	osd->bgColor = WMGrayColor(scr);
	osd->color = WMBlackColor(scr);
	osd->white = WMWhiteColor(scr);

	WMCreateEventHandler(osd->view, XCB_EVENT_MASK_EXPOSURE, handleEvents, osd);

	WMSetWidgetBackgroundColor(osd, osd->bgColor);

	/* W_RealizeView() asserts on a zero-sized view, so give the widget a
	 * minimal nonzero size now in case the caller realizes it before the
	 * first WSetOSDViewText() / WSetOSDViewFixedTemplate() call. */
	W_ResizeView(osd->view, OSDVIEW_PAD_W, WMFontHeight(osd->font) + OSDVIEW_PAD_H);

	return osd;
}

void WSetOSDViewFont(WOSDView *osd, WMFont *font)
{
	if (font == NULL || font == osd->font)
		return;

	WMReleaseFont(osd->font);
	osd->font = WMRetainFont(font);

	if (osd->text) {
		osd->text_size.width = WMWidthOfString(osd->font, osd->text, strlen(osd->text));
		osd->text_size.height = WMFontHeight(osd->font);
	}
	if (osd->control_active) {
		layoutControl(osd);
		W_ResizeView(osd->view, osd->ctrl_width, osd->ctrl_height);
	}
	if (!osd->fixed_size)
		W_ResizeView(osd->view, osd->text_size.width + OSDVIEW_PAD_W,
			     WMFontHeight(osd->font) + OSDVIEW_PAD_H);

	osd->shape_dirty = 1;

	if (W_VIEW_MAPPED(osd->view))
		paint(osd);
}

void WSetOSDViewFixedTemplate(WOSDView *osd, const char *tmpl)
{
	int w, h;

	w = WMWidthOfString(osd->font, tmpl, strlen(tmpl));
	h = WMFontHeight(osd->font);

	osd->fixed_size = 1;
	W_ResizeView(osd->view, w + OSDVIEW_PAD_W, h + OSDVIEW_PAD_H);
	osd->shape_dirty = 1;
}

void WSetOSDViewText(WOSDView *osd, const char *text)
{
	if (osd->control_active)
		clearControlContent(osd);
	if (osd->text)
		wfree(osd->text);
	osd->text = wstrdup(text);

	osd->text_size.width = WMWidthOfString(osd->font, osd->text, strlen(osd->text));
	osd->text_size.height = WMFontHeight(osd->font);

	if (!osd->fixed_size)
		W_ResizeView(osd->view, osd->text_size.width + OSDVIEW_PAD_W,
			     osd->text_size.height + OSDVIEW_PAD_H);

	osd->shape_dirty = 1;
	paint(osd);
}

void WSetOSDViewControl(WOSDView *osd, const WOSDControl *content)
{
	if (!osd || !content)
		return;
	if (osd->text) {
		wfree(osd->text);
		osd->text = NULL;
	}
	osd->text_size.width = 0;
	osd->text_size.height = 0;
	if (osd->control_title)
		wfree(osd->control_title);
	if (osd->control_subtitle)
		wfree(osd->control_subtitle);
	if (osd->control_status)
		wfree(osd->control_status);
	osd->control_title = content->title ? wstrdup(content->title) : NULL;
	osd->control_subtitle = content->subtitle ? wstrdup(content->subtitle) : NULL;
	osd->control_status = content->status ? wstrdup(content->status) : NULL;
	osd->control_kind = content->kind;
	osd->control_value = content->value;
	osd->control_value2 = content->value2;
	osd->control_vertical = content->vertical_bar != 0;
	osd->control_active = content->kind != WOSD_CONTROL_NONE;
	osd->fixed_size = 1;
	if (osd->control_active) {
		layoutControl(osd);
		W_ResizeView(osd->view, osd->ctrl_width, osd->ctrl_height);
	} else {
		clearControlContent(osd);
	}
	osd->shape_dirty = 1;
	paint(osd);
}

void WSetOSDViewControlArt(WOSDView *osd, struct RImage *image)
{
	if (!osd)
		return;
	if (osd->control_art) {
		RReleaseImage(osd->control_art);
		osd->control_art = NULL;
	}
	if (image)
		osd->control_art = RRetainImage(image);
	osd->shape_dirty = 1;
	if (W_VIEW_MAPPED(osd->view))
		paint(osd);
}

void WClearOSDViewControl(WOSDView *osd)
{
	if (!osd)
		return;
	clearControlContent(osd);
	osd->shape_dirty = 1;
	if (W_VIEW_MAPPED(osd->view))
		paint(osd);
}

WOSDControlKind WGetOSDViewControlKind(WOSDView *view)
{
	if (!view || !view->control_active)
		return WOSD_CONTROL_NONE;
	return view->control_kind;
}

void WSetOSDViewTransparent(WOSDView *osd, bool transparent)
{
	osd->transparent = transparent != false;
	osd->shape_dirty = 1;
	if (W_VIEW_MAPPED(osd->view))
		paint(osd);
}

void WSetOSDViewAlpha(WOSDView *osd, double alpha)
{
	if (alpha < 0.0)
		alpha = 0.0;
	else if (alpha > 1.0)
		alpha = 1.0;
	osd->alpha = alpha;
	if (W_VIEW_MAPPED(osd->view))
		paint(osd);
}

void WRebuildOSDView(WOSDView *osd)
{
	WMScreen *scr = W_VIEW_SCREEN(osd->view);
	int w = W_VIEW_WIDTH(osd->view);
	int h = W_VIEW_HEIGHT(osd->view);
	int x = osd->view->pos.x;
	int y = osd->view->pos.y;
	bool mapped = W_VIEW_MAPPED(osd->view);
	bool argb_wanted;

	argb_wanted = scr->rcontext->xvisual_argb != NULL && scr->compositor_running;
	if (osd->view->flags.argb == (argb_wanted ? 1u : 0u))
		return;

	if (osd->csurf) {
		WCairoSurfaceDestroy(osd->csurf);
		osd->csurf = NULL;
	}
	osd->type_published = 0;
	osd->shape_dirty = 1;
	W_DestroyView(osd->view);

	osd->view = W_CreateUnmanagedTopView(scr);
	if (!osd->view)
		wwarning(_("could not recreate OSD view after compositor change"));
	else {
		osd->view->self = osd;
		osd->view->flags.argb = argb_wanted ? 1 : 0;
		osd->view->attribFlags |= XCB_CW_SAVE_UNDER;
		osd->view->attribs.save_under = true;
		WMCreateEventHandler(osd->view, XCB_EVENT_MASK_EXPOSURE, handleEvents, osd);
		W_MoveView(osd->view, x, y);
		W_ResizeView(osd->view, w, h);
		W_RealizeView(osd->view);
		if (mapped)
			WMMapWidget(osd);
		paint(osd);
	}
}

static void drawDisplayGlyph(cairo_t *cr, double cx, double cy, double s)
{
	int i;

	cairo_arc(cr, cx, cy, s * 0.17, 0, 2 * G_PI);
	cairo_fill(cr);
	cairo_set_line_width(cr, s * 0.06);
	cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
	for (i = 0; i < 8; i++) {
		double a = i * G_PI / 4.0;
		double c = cos(a);
		double sn = sin(a);

		cairo_move_to(cr, cx + c * s * 0.26, cy + sn * s * 0.26);
		cairo_line_to(cr, cx + c * s * 0.40, cy + sn * s * 0.40);
	}
	cairo_stroke(cr);
}

static void drawContrastGlyph(cairo_t *cr, double cx, double cy, double s)
{
	cairo_set_line_width(cr, s * 0.06);
	cairo_arc(cr, cx, cy, s * 0.34, 0, 2 * G_PI);
	cairo_stroke(cr);
	cairo_arc(cr, cx, cy, s * 0.34, G_PI / 2, 3 * G_PI / 2);
	cairo_close_path(cr);
	cairo_fill(cr);
}

static void drawAudioGlyph(cairo_t *cr, double cx, double cy, double s, int muted)
{
	cairo_move_to(cr, cx - s * 0.30, cy - s * 0.08);
	cairo_line_to(cr, cx - s * 0.14, cy - s * 0.08);
	cairo_line_to(cr, cx + s * 0.08, cy - s * 0.30);
	cairo_line_to(cr, cx + s * 0.08, cy + s * 0.30);
	cairo_line_to(cr, cx - s * 0.14, cy + s * 0.08);
	cairo_line_to(cr, cx - s * 0.30, cy + s * 0.08);
	cairo_close_path(cr);
	cairo_fill(cr);
	if (muted) {
		cairo_set_line_width(cr, s * 0.06);
		cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
		cairo_move_to(cr, cx + s * 0.18, cy - s * 0.16);
		cairo_line_to(cr, cx + s * 0.36, cy + s * 0.16);
		cairo_move_to(cr, cx + s * 0.18, cy + s * 0.16);
		cairo_line_to(cr, cx + s * 0.36, cy - s * 0.16);
		cairo_stroke(cr);
	} else {
		cairo_set_line_width(cr, s * 0.05);
		cairo_arc(cr, cx + s * 0.08, cy, s * 0.16, -0.9, 0.9);
		cairo_stroke(cr);
		cairo_arc(cr, cx + s * 0.08, cy, s * 0.26, -0.9, 0.9);
		cairo_stroke(cr);
	}
}

static void drawMediaGlyph(cairo_t *cr, double cx, double cy, double s, const char *status)
{
	double r = s * 0.09;

	cairo_arc(cr, cx - s * 0.18, cy + s * 0.24, r, 0, 2 * G_PI);
	cairo_fill(cr);
	cairo_arc(cr, cx + s * 0.20, cy + s * 0.18, r, 0, 2 * G_PI);
	cairo_fill(cr);
	cairo_set_line_width(cr, s * 0.05);
	cairo_move_to(cr, cx - s * 0.11, cy + s * 0.22);
	cairo_line_to(cr, cx - s * 0.11, cy - s * 0.28);
	cairo_move_to(cr, cx + s * 0.27, cy + s * 0.16);
	cairo_line_to(cr, cx + s * 0.27, cy - s * 0.34);
	cairo_stroke(cr);
	cairo_move_to(cr, cx - s * 0.11, cy - s * 0.28);
	cairo_line_to(cr, cx + s * 0.27, cy - s * 0.34);
	cairo_line_to(cr, cx + s * 0.27, cy - s * 0.16);
	cairo_line_to(cr, cx - s * 0.11, cy - s * 0.10);
	cairo_close_path(cr);
	cairo_fill(cr);

	if (status && strcasecmp(status, "playing") == 0) {
		double bx = cx + s * 0.08;
		double by = cy + s * 0.10;

		cairo_move_to(cr, bx, by);
		cairo_line_to(cr, bx, by + s * 0.24);
		cairo_line_to(cr, bx + s * 0.20, by + s * 0.12);
		cairo_close_path(cr);
		cairo_fill(cr);
	} else if (status && strcasecmp(status, "stopped") == 0) {
		cairo_rectangle(cr, cx + s * 0.10, cy + s * 0.10, s * 0.20, s * 0.20);
		cairo_fill(cr);
	} else {
		cairo_rectangle(cr, cx + s * 0.10, cy + s * 0.08, s * 0.07, s * 0.24);
		cairo_fill(cr);
		cairo_rectangle(cr, cx + s * 0.22, cy + s * 0.08, s * 0.07, s * 0.24);
		cairo_fill(cr);
	}
}

static void showOSDLine(cairo_t *cr, WMFont *font, const char *text, int x, int y)
{
	if (!text || !*text)
		return;
	pango_layout_set_text(font->layout, text, -1);
	pango_cairo_update_layout(cr, font->layout);
	cairo_move_to(cr, x, y);
	pango_cairo_show_layout(cr, font->layout);
}

static void drawOSDBar(cairo_t *cr, WOSDView *osd, int x, int y, int w, int h, int value)
{
	cairo_set_source_rgba(cr, 0, 0, 0, 0.35);
	cairo_rectangle(cr, x, y, w, h);
	cairo_fill(cr);
	if (value >= 0) {
		int fw = w * value / 100;

		if (fw > 0) {
			W_SetSourceColor(cr, osd->color);
			cairo_rectangle(cr, x, y, fw, h);
			cairo_fill(cr);
		}
	}
}

static void drawOSDVerticalBar(cairo_t *cr, WOSDView *osd, int x, int y, int w, int h, int value)
{
	cairo_set_source_rgba(cr, 0, 0, 0, 0.35);
	cairo_rectangle(cr, x, y, w, h);
	cairo_fill(cr);
	if (value >= 0) {
		int fh = h * value / 100;

		if (fh > 0) {
			W_SetSourceColor(cr, osd->color);
			cairo_rectangle(cr, x, y + h - fh, w, fh);
			cairo_fill(cr);
		}
	}
}

static void paintControl(WOSDView *osd, cairo_t *cr)
{
	int icon = osd->ctrl_icon;
	double cx = osd->ctrl_icon_x + icon / 2.0;
	double cy = osd->ctrl_icon_y + icon / 2.0;
	int muted = osd->control_status && strcasecmp(osd->control_status, "Muted") == 0;
	int drawn = 0;

	if (osd->control_art) {
		cairo_surface_t *surf = RImageCairoSurface(osd->control_art);

		if (surf) {
			int ox = osd->ctrl_icon_x + (icon - (int)osd->control_art->width) / 2;
			int oy = osd->ctrl_icon_y + (icon - (int)osd->control_art->height) / 2;

			cairo_save(cr);
			cairo_rectangle(cr, osd->ctrl_icon_x, osd->ctrl_icon_y, icon, icon);
			cairo_clip(cr);
			cairo_set_source_surface(cr, surf, ox, oy);
			cairo_paint(cr);
			cairo_restore(cr);
			cairo_surface_destroy(surf);
			drawn = 1;
		}
	}
	if (!drawn) {
		W_SetSourceColor(cr, osd->color);
		if (osd->control_kind == WOSD_CONTROL_DISPLAY &&
		    osd->control_value < 0 && osd->control_value2 >= 0)
			drawContrastGlyph(cr, cx, cy, icon);
		else if (osd->control_kind == WOSD_CONTROL_DISPLAY)
			drawDisplayGlyph(cr, cx, cy, icon);
		else if (osd->control_kind == WOSD_CONTROL_AUDIO)
			drawAudioGlyph(cr, cx, cy, icon, muted);
		else
			drawMediaGlyph(cr, cx, cy, icon, osd->control_status);
	}

	W_SetSourceColor(cr, osd->color);
	if (osd->ctrl_title_y >= 0)
		showOSDLine(cr, osd->bold_font, osd->disp_title, osd->ctrl_text_x, osd->ctrl_title_y);
	if (osd->ctrl_sub_y >= 0)
		showOSDLine(cr, osd->font, osd->disp_subtitle, osd->ctrl_text_x, osd->ctrl_sub_y);
	if (osd->ctrl_status_y >= 0)
		showOSDLine(cr, osd->font, osd->disp_status, osd->ctrl_text_x, osd->ctrl_status_y);
	if (osd->ctrl_contrast_y >= 0)
		showOSDLine(cr, osd->font, osd->disp_contrast, osd->ctrl_text_x, osd->ctrl_contrast_y);

	if (osd->control_vertical) {
		int bar_w = ctrlScale(osd, CTRL_BAR_H);

		if (osd->ctrl_vbar_x1 >= 0)
			drawOSDVerticalBar(cr, osd, osd->ctrl_vbar_x1, osd->ctrl_vbar_y,
					   bar_w, osd->ctrl_vbar_h, osd->control_value);
		if (osd->ctrl_vbar_x2 >= 0)
			drawOSDVerticalBar(cr, osd, osd->ctrl_vbar_x2, osd->ctrl_vbar_y,
					   bar_w, osd->ctrl_vbar_h, osd->control_value2);
	} else {
		if (osd->ctrl_bar1_y >= 0)
			drawOSDBar(cr, osd, osd->ctrl_text_x, osd->ctrl_bar1_y, osd->ctrl_bar_w,
				   ctrlScale(osd, CTRL_BAR_H), osd->control_value);
		if (osd->ctrl_bar2_y >= 0)
			drawOSDBar(cr, osd, osd->ctrl_text_x, osd->ctrl_bar2_y, osd->ctrl_bar_w,
				   ctrlScale(osd, CTRL_BAR_H), osd->control_value2);
	}
}

static void paint(WOSDView *osd)
{
	cairo_t *cr;
	int w, h, flags;

	if (!W_VIEW_REALIZED(osd->view))
		return;

	/* publish the notification type once per realized view so a
	 * compositor can classify OSD windows */
	if (!osd->type_published) {
		wPublishWindowType(W_VIEW_DRAWABLE(osd->view),
				   "_NET_WM_WINDOW_TYPE_NOTIFICATION");
		osd->type_published = 1;
	}

	w = W_VIEW_WIDTH(osd->view);
	h = W_VIEW_HEIGHT(osd->view);

	/* the surface is bound to the view's window for its lifetime (a
	 * WOSDView is never destroyed), the resize below is a no-op when
	 * the view size has not changed */
	if (!osd->csurf) {
		flags = WCairoBuffered;
		if (osd->view->flags.argb)
			flags |= WCairoARGB;
		osd->csurf = WCairoSurfaceCreate(W_VIEW_SCREEN(osd->view),
						 W_VIEW_DRAWABLE(osd->view),
						 w, h, flags);
	} else {
		WCairoSurfaceResize(osd->csurf, w, h);
	}

	cr = WCairoBegin(osd->csurf);

	/* SOURCE so the fill replaces the previous frame instead of
	 * blending over its alpha, then back to OVER for text/relief. */
	cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
	if (osd->transparent)
		cairo_set_source_rgba(cr, 0, 0, 0, 0);
	else
		W_SetSourceColor(cr, osd->bgColor);
	cairo_paint(cr);
	cairo_set_operator(cr, CAIRO_OPERATOR_OVER);

	if (osd->control_active) {
		paintControl(osd, cr);
	} else if (osd->text) {
		/* the layout was already measured with this text by
		 * WSetOSDViewText()/WSetOSDViewFont(), so this is a
		 * cheap same-string set */
		pango_layout_set_text(osd->font->layout, osd->text, -1);
		pango_cairo_update_layout(cr, osd->font->layout);
		W_SetSourceColor(cr, osd->transparent ? osd->white : osd->color);
		cairo_move_to(cr,
			      (w - osd->text_size.width) / 2,
			      (h - osd->text_size.height) / 2);
		pango_cairo_show_layout(cr, osd->font->layout);
	}

	if (!osd->transparent)
		W_DrawRelief(cr, W_VIEW_SCREEN(osd->view), 0, 0, w, h, WRSimple);

	if (osd->alpha < 1.0) {
		/* scale the whole opaque frame by alpha in place: DEST_IN
		 * multiplies every channel of the destination by the source
		 * alpha. On the ARGB32 back buffer that yields premultiplied
		 * (r*a, g*a, b*a, a) and on the RGB24 fallback it darkens
		 * toward black, which is the intended non-composited look. */
		cairo_set_operator(cr, CAIRO_OPERATOR_DEST_IN);
		cairo_set_source_rgba(cr, 0, 0, 0, osd->alpha);
		cairo_paint(cr);
	}

	WCairoEnd(cr);

#ifdef USE_XSHAPE
	if (osd->shape_dirty) {
		if (osd->control_active) {
			xcb_shape_rectangles(wdisp->conn, XCB_SHAPE_SO_SET, XCB_SHAPE_SK_INPUT,
					     XCB_CLIP_ORDERING_UNSORTED, W_VIEW_DRAWABLE(osd->view),
					     0, 0, 0, NULL);
			xcb_shape_mask(wdisp->conn, XCB_SHAPE_SO_SET, XCB_SHAPE_SK_BOUNDING,
				       W_VIEW_DRAWABLE(osd->view), 0, 0, XCB_NONE);
		} else {
			applyTextShape(osd, w, h);
		}
		osd->shape_dirty = 0;
	}
#endif
}

static void handleEvents(xcb_generic_event_t *event, void *clientData)
{
	WOSDView *osd = (WOSDView *)clientData;

	switch ((event->response_type & 0x7f)) {
	case XCB_EXPOSE:
		paint(osd);
		break;
	}
}

void wPlaceOSDOnHeadAt(WScreen *scr, WOSDView *osd, int head, int wd_pos, int pad)
{
	WMRect rect;
	WMPoint p;

	if (head < 0)
		head = wGetHeadForPointerLocation(scr);
	rect = wGetRectForHead(scr, head);
	p = wGetOSDPointToPlaceRect(rect, wd_pos, W_VIEW_WIDTH(osd->view),
				    W_VIEW_HEIGHT(osd->view), pad);
	W_MoveView(osd->view, p.x, p.y);
}

void wPlaceOSDOnHead(WScreen *scr, WOSDView *osd, int wd_pos, int pad)
{
	wPlaceOSDOnHeadAt(scr, osd, -1, wd_pos, pad);
}
