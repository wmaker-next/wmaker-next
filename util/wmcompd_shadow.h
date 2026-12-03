/*
 *  wmcompd_shadow - bounded Gaussian shadow mask cache for wmcompd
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
 *  Rectangular Gaussian A8 masks are cached by (width, height, the
 *  fixed v1 radius, quantized opacity). The cache is refcounted,
 *  LRU-evicted and capped at 32 MiB across the whole process. Sizes
 *  are computed with checked 64-bit arithmetic and oversized masks are
 *  rejected so memory cannot be driven up by mapped window geometry.
 */

#ifndef WMCOMPD_SHADOW_H
#define WMCOMPD_SHADOW_H

#include <stdbool.h>
#include <stdint.h>

#include <cairo.h>

typedef struct WmcShadowMask {
	uint64_t key;		/* window w/h and quantized opacity bucket */
	int w, h;		/* window size the mask was built for */
	double opacity;		/* quantized opacity baked into the mask */
	uint64_t bytes;		/* charged against the cache budget */
	int refcount;
	cairo_surface_t *surface;	/* A8, (w+2R)x(h+2R) */
	struct WmcShadowMask *newer, *older;
} WmcShadowMask;

typedef struct {
	uint64_t bytes;
	WmcShadowMask *newest, *oldest;
} WmcShadowCache;

#define WMC_SHADOW_RADIUS 16
#define WMC_SHADOW_MAX_DIM 4096
#define WMC_SHADOW_CACHE_LIMIT ((uint64_t)32 * 1024 * 1024)
#define WMC_SHADOW_OPACITY_STEPS 16

void wmc_shadow_cache_init(WmcShadowCache *cache);
void wmc_shadow_cache_destroy(WmcShadowCache *cache);

/* Fetch (or build and cache) a mask for a w x h window at the given
 * opacity. The returned mask is refcounted by the caller. NULL means
 * the mask could not be provided within the budget or size limits and
 * the caller should fall back to a non-cached path or skip the
 * shadow. Opacity is quantized to 1/WMC_SHADOW_OPACITY_STEPS and the
 * result is cached under the quantized value. */
WmcShadowMask *wmc_shadow_mask_get(WmcShadowCache *cache, int w, int h,
				    double opacity);
void wmc_shadow_mask_unref(WmcShadowCache *cache, WmcShadowMask *mask);

/* paint the mask with the given RGB color using cairo. The mask
 * carries its own alpha coverage. dx/dy are the mask origin, which is
 * the window origin minus WMC_SHADOW_RADIUS */
void wmc_shadow_mask_paint_cairo(cairo_t *cr, const WmcShadowMask *mask,
				  double dx, double dy, uint32_t rgb);

/* drop every unrefcounted cached mask, returns the number of bytes
 * freed */
uint64_t wmc_shadow_cache_clear(WmcShadowCache *cache);

#endif /* WMCOMPD_SHADOW_H */
