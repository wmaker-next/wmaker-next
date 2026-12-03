/*
 *  check_wmcompd_shadow - unit tests for the wmcompd shadow mask cache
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
 *  Verifies that the cache charges the actual Cairo A8 stride times the
 *  mask height instead of the packed row width, that the running total
 *  over unique sizes matches the sum of the per-mask charges, and that
 *  the LRU eviction keeps the total within budget once the pool is
 *  filled past WMC_SHADOW_CACHE_LIMIT.
 */

#include <stdio.h>
#include <stdint.h>

#include <cairo.h>

#include "wmcompd_shadow.h"
#include "check_common.h"

static uint64_t expected_bytes(int w, int h)
{
	int stride;

	stride = cairo_format_stride_for_width(CAIRO_FORMAT_A8,
					      w + 2 * WMC_SHADOW_RADIUS);
	if (stride <= 0)
		return 0;
	return (uint64_t)(uint32_t)stride * (uint64_t)(h + 2 * WMC_SHADOW_RADIUS)
		+ sizeof(WmcShadowMask);
}

static int count_entries(const WmcShadowCache *cache)
{
	const WmcShadowMask *m;
	int n = 0;

	for (m = cache->oldest; m; m = m->newer)
		n++;
	return n;
}

static void test_stride_charge(void)
{
	static const int dims[][2] = {
		{ 1, 1 }, { 2, 3 }, { 5, 2 }, { 13, 7 }, { 16, 16 },
		{ 17, 9 }, { 33, 31 }, { 100, 40 }, { 127, 63 }, { 255, 129 }
	};
	WmcShadowCache cache;
	size_t i;

	wmc_shadow_cache_init(&cache);
	for (i = 0; i < sizeof(dims) / sizeof(dims[0]); i++) {
		WmcShadowMask *mask;

		mask = wmc_shadow_mask_get(&cache, dims[i][0], dims[i][1], 0.5);
		CHECK(mask != NULL);
		if (!mask)
			continue;
		CHECK(mask->bytes == expected_bytes(dims[i][0], dims[i][1]));
		wmc_shadow_mask_unref(&cache, mask);
	}
	wmc_shadow_cache_destroy(&cache);
}

static void test_aggregate_sum(void)
{
	WmcShadowCache cache;
	uint64_t sum = 0;
	int inserted = 0;
	int w, h;

	wmc_shadow_cache_init(&cache);
	for (w = 1; w <= 40; w += 3)
		for (h = 1; h <= 40; h += 4) {
			WmcShadowMask *mask = wmc_shadow_mask_get(&cache, w, h, 0.5);

			CHECK(mask != NULL);
			if (!mask)
				continue;
			sum += expected_bytes(w, h);
			inserted++;
			CHECK(cache.bytes == sum);
			wmc_shadow_mask_unref(&cache, mask);
		}
	CHECK(cache.bytes == sum);
	CHECK(count_entries(&cache) == inserted);
	wmc_shadow_cache_destroy(&cache);
}

static void test_eviction(void)
{
	WmcShadowCache cache;
	int inserted = 0, h;

	wmc_shadow_cache_init(&cache);
	/* unique ~1 MiB sizes so the 32 MiB budget forces eviction */
	for (h = 1024; h <= 1024 + 39; h++) {
		WmcShadowMask *mask = wmc_shadow_mask_get(&cache, 1024, h, 0.5);

		CHECK(mask != NULL);
		if (!mask)
			break;
		inserted++;
		wmc_shadow_mask_unref(&cache, mask);
		CHECK(cache.bytes <= WMC_SHADOW_CACHE_LIMIT);
	}
	CHECK(inserted == 40);
	CHECK(cache.bytes <= WMC_SHADOW_CACHE_LIMIT);
	CHECK(count_entries(&cache) < inserted);
	wmc_shadow_cache_destroy(&cache);
}

int main(void)
{
	test_stride_charge();
	test_aggregate_sum();
	test_eviction();
	return check_report("wmcompd_shadow");
}
