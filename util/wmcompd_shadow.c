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
 */

#include "config.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "wmcompd_shadow.h"

#define MASK_DIM(w) ((int64_t)(w) + 2 * WMC_SHADOW_RADIUS)

static uint64_t mask_bytes(int w, int h)
{
	uint64_t mw = (uint64_t)MASK_DIM(w);
	uint64_t mh = (uint64_t)MASK_DIM(h);
	int stride;

	if (mw == 0 || mh == 0)
		return 0;
	if (mw > 0xffffffffULL / mh) /* refuse absurd sizes */
		return 0;
	/* charge the aligned A8 stride, not the packed row width */
	stride = cairo_format_stride_for_width(CAIRO_FORMAT_A8, (int)mw);
	if (stride <= 0)
		return 0;
	if ((uint64_t)(uint32_t)stride > 0xffffffffULL / mh)
		return 0;
	return (uint64_t)(uint32_t)stride * mh + sizeof(WmcShadowMask);
}

static double quantize_opacity(double opacity)
{
	int q;

	if (opacity <= 0.0)
		return 0.0;
	if (opacity >= 1.0)
		return 1.0;
	q = (int)(opacity * WMC_SHADOW_OPACITY_STEPS + 0.5);
	if (q < 0)
		q = 0;
	else if (q > WMC_SHADOW_OPACITY_STEPS)
		q = WMC_SHADOW_OPACITY_STEPS;
	return (double)q / WMC_SHADOW_OPACITY_STEPS;
}

void wmc_shadow_cache_init(WmcShadowCache *cache)
{
	memset(cache, 0, sizeof(*cache));
}

static void lru_link(WmcShadowCache *cache, WmcShadowMask *mask)
{
	mask->newer = NULL;
	mask->older = cache->newest;
	if (cache->newest)
		cache->newest->newer = mask;
	cache->newest = mask;
	if (!cache->oldest)
		cache->oldest = mask;
}

static void lru_unlink(WmcShadowCache *cache, WmcShadowMask *mask)
{
	if (mask->newer)
		mask->newer->older = mask->older;
	else
		cache->newest = mask->older;
	if (mask->older)
		mask->older->newer = mask->newer;
	else
		cache->oldest = mask->newer;
}

static void mask_free(WmcShadowCache *cache, WmcShadowMask *mask)
{
	lru_unlink(cache, mask);
	if (cache->bytes >= mask->bytes)
		cache->bytes -= mask->bytes;
	else
		cache->bytes = 0;
	if (mask->surface)
		cairo_surface_destroy(mask->surface);
	free(mask);
}

/* normalized weight of the outermost kernel element at distance r.
 * For a normalized one-dimensional kernel this equals the sum of the
 * outer row of the outer-product two-dimensional kernel */
static double kernel_edge_weight(int r, double sigma)
{
	double edge = exp(-(double)(r * r) / (2.0 * sigma * sigma));
	double sum = 0.0;
	int i;

	for (i = -r; i <= r; i++)
		sum += exp(-(double)(i * i) / (2.0 * sigma * sigma));
	return edge / sum;
}

/* smoothness of the shadow falloff in (0, 2r]: pick the largest
 * sigma whose one-dimensional erf tails at the mask edge stay
 * imperceptible, the edge weight grows monotonically with sigma */
static double shadow_sigma(int r)
{
	const double limit = 0.5 / 256.0;
	double lo = 0.0, hi = 2.0 * (double)r;
	int it;

	if (kernel_edge_weight(r, hi) <= limit)
		return hi;
	for (it = 0; it < 60 && hi - lo > 1e-3; it++) {
		double mid = (lo + hi) / 2.0;

		if (kernel_edge_weight(r, mid) > limit)
			hi = mid;
		else
			lo = mid;
	}
	return (lo + hi) / 2.0;
}

/* exact one-dimensional Gaussian mass between a and b seen from x:
 * integral of g(t - x) over [a, b], g being the normalized N(0, sigma)
 * density. Evaluated with erf so the tails are exact instead of
 * kernel-truncated */
static double gaussian_span(double a, double b, double x, double sigma)
{
	double z0 = (a - x) / (sigma * sqrt(2.0));
	double z1 = (b - x) / (sigma * sqrt(2.0));

	return 0.5 * (erf(z1) - erf(z0));
}

/* build a shadow mask: a filled w x h rect blurred by a Gaussian,
 * scaled to opacity. The 2-D Gaussian factorizes, so the mask is the
 * outer product of two one-dimensional spans; the whole mask costs
 * O(w + h) erf evaluations plus one multiply per pixel and no
 * workspaces */
static cairo_surface_t *mask_build(int w, int h, double opacity)
{
	const int R = WMC_SHADOW_RADIUS;
	const int sw = w + 2 * R, sh = h + 2 * R;
	cairo_surface_t *surface;
	double sigma = shadow_sigma(R);
	double *fx, *fy;
	uint8_t *data;
	int x, y;
	double norm = opacity;
	int stride;

	fx = malloc((size_t)sw * sizeof(*fx));
	fy = malloc((size_t)sh * sizeof(*fy));
	surface = cairo_image_surface_create(CAIRO_FORMAT_A8, sw, sh);
	if (!fx || !fy || cairo_surface_status(surface) != CAIRO_STATUS_SUCCESS) {
		free(fx);
		free(fy);
		if (surface)
			cairo_surface_destroy(surface);
		return NULL;
	}

	for (x = 0; x < sw; x++)
		fx[x] = gaussian_span((double)R, (double)(R + w), (double)x, sigma);
	for (y = 0; y < sh; y++)
		fy[y] = gaussian_span((double)R, (double)(R + h), (double)y, sigma);

	data = cairo_image_surface_get_data(surface);
	stride = cairo_image_surface_get_stride(surface);
	for (y = 0; y < sh; y++) {
		uint8_t *dst_row = data + (size_t)y * (size_t)stride;
		double fyv = fy[y] * norm * 255.0;

		for (x = 0; x < sw; x++) {
			double sum = fx[x] * fyv;

			if (sum <= 0.0)
				dst_row[x] = 0;
			else if (sum >= 255.0)
				dst_row[x] = 255;
			else
				dst_row[x] = (uint8_t)(sum + 0.5);
		}
	}
	cairo_surface_mark_dirty(surface);

	free(fy);
	free(fx);
	return surface;
}

static uint64_t mask_key(int w, int h, int qop)
{
	return ((uint64_t)(uint32_t)w << 32)
	       | ((uint64_t)(uint32_t)h << 8)
	       | (uint64_t)(uint32_t)(qop & 0xff);
}

static WmcShadowMask *find_mask(WmcShadowCache *cache, int w, int h, int qop)
{
	uint64_t key = mask_key(w, h, qop);
	WmcShadowMask *m;

	for (m = cache->newest; m; m = m->older)
		if (m->key == key)
			return m;
	return NULL;
}

static void cache_evict_to_budget(WmcShadowCache *cache, uint64_t needed)
{
	while (cache->bytes + needed > WMC_SHADOW_CACHE_LIMIT) {
		WmcShadowMask *m;

		for (m = cache->oldest; m; m = m->newer) {
			if (m->refcount == 0) {
				mask_free(cache, m);
				break;
			}
		}
		if (!m)
			break; /* nothing evictable, caller deals with it */
	}
}

WmcShadowMask *wmc_shadow_mask_get(WmcShadowCache *cache, int w, int h,
				    double opacity)
{
	uint64_t bytes;
	int qop;
	WmcShadowMask *mask = NULL;

	if (w <= 0 || h <= 0)
		return NULL;
	if (w > WMC_SHADOW_MAX_DIM || h > WMC_SHADOW_MAX_DIM)
		return NULL;

	qop = (int)(quantize_opacity(opacity) * WMC_SHADOW_OPACITY_STEPS + 0.5);
	bytes = mask_bytes(w, h);
	if (bytes == 0 || bytes > WMC_SHADOW_CACHE_LIMIT)
		return NULL;

	mask = find_mask(cache, w, h, qop);
	if (mask) {
		mask->refcount++;
		lru_unlink(cache, mask);
		lru_link(cache, mask);
		return mask;
	}

	cache_evict_to_budget(cache, bytes);
	if (cache->bytes + bytes > WMC_SHADOW_CACHE_LIMIT)
		return NULL; /* no room even after eviction */

	mask = calloc(1, sizeof(*mask));
	if (!mask)
		return NULL;
	mask->key = mask_key(w, h, qop);
	mask->w = w;
	mask->h = h;
	mask->opacity = (double)qop / WMC_SHADOW_OPACITY_STEPS;
	mask->bytes = bytes;
	mask->refcount = 1;
	mask->surface = mask_build(w, h, mask->opacity);
	if (!mask->surface) {
		free(mask);
		return NULL;
	}
	lru_link(cache, mask);
	cache->bytes += bytes;
	return mask;
}

void wmc_shadow_mask_unref(WmcShadowCache *cache, WmcShadowMask *mask)
{
	(void)cache;

	if (!mask)
		return;
	if (mask->refcount > 0)
		mask->refcount--;
	/* refcount reaches zero: the mask stays cached and is evicted
	 * LRU once the budget requires */
}

void wmc_shadow_mask_paint_cairo(cairo_t *cr, const WmcShadowMask *mask,
				  double dx, double dy, uint32_t rgb)
{
	if (!mask || !mask->surface)
		return;
	cairo_save(cr);
	cairo_set_source_rgb(cr,
			     ((double)((rgb >> 16) & 0xff)) / 255.0,
			     ((double)((rgb >> 8) & 0xff)) / 255.0,
			     ((double)(rgb & 0xff)) / 255.0);
	cairo_mask_surface(cr, mask->surface, dx, dy);
	cairo_restore(cr);
}

uint64_t wmc_shadow_cache_clear(WmcShadowCache *cache)
{
	uint64_t freed = 0;
	WmcShadowMask *m, *next;

	for (m = cache->oldest; m; m = next) {
		next = m->newer;
		if (m->refcount == 0) {
			freed += m->bytes;
			mask_free(cache, m);
		}
	}
	return freed;
}

void wmc_shadow_cache_destroy(WmcShadowCache *cache)
{
	WmcShadowMask *m, *next;

	for (m = cache->oldest; m; m = next) {
		next = m->newer;
		mask_free(cache, m);
	}
	cache->bytes = 0;
	cache->newest = cache->oldest = NULL;
}
