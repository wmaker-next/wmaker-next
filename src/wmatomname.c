/*
 * Window Maker window manager
 *
 * Copyright (c) 2026 Window Maker Team
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, see <https://www.gnu.org/licenses/>.
 */

#include "wconfig.h"

#include <stdlib.h>
#include <string.h>

#include <WINGs/WUtil.h>

#include "wmatomname.h"

#define ATOM_NAME_CACHE_ENTRIES 128
#define ATOM_NAME_CACHE_BYTES (64 * 1024)

typedef struct {
	xcb_atom_t atom;
	char *name;
	size_t length;
} WAtomNameEntry;

struct WAtomNameCache {
	xcb_connection_t *connection;
	WAtomNameEntry entries[ATOM_NAME_CACHE_ENTRIES];
	size_t count;
	size_t bytes;
};

typedef struct {
	xcb_get_atom_name_cookie_t cookie;
	size_t duplicate;
	size_t length;
	bool pending;
} WAtomNameRequest;

static char *copyName(const char *name, size_t length)
{
	char *copy = wmalloc(length + 1);

	memcpy(copy, name, length);
	copy[length] = '\0';
	return copy;
}

WAtomNameCache *wAtomNameCacheCreate(xcb_connection_t *connection)
{
	WAtomNameCache *cache = wmalloc(sizeof(*cache));

	cache->connection = connection;
	return cache;
}

void wAtomNameCacheDestroy(WAtomNameCache *cache)
{
	size_t i;

	if (!cache)
		return;
	for (i = 0; i < cache->count; i++)
		wfree(cache->entries[i].name);
	wfree(cache);
}

static void cacheName(WAtomNameCache *cache, xcb_atom_t atom, const char *name, size_t length)
{
	WAtomNameEntry *entry;
	size_t bytes = length + 1;

	if (bytes > ATOM_NAME_CACHE_BYTES)
		return;
	while (cache->count == ATOM_NAME_CACHE_ENTRIES ||
	       cache->bytes + bytes > ATOM_NAME_CACHE_BYTES) {
		cache->bytes -= cache->entries[0].length + 1;
		wfree(cache->entries[0].name);
		cache->count--;
		memmove(cache->entries, cache->entries + 1,
			cache->count * sizeof(cache->entries[0]));
	}
	entry = &cache->entries[cache->count++];
	entry->atom = atom;
	entry->name = copyName(name, length);
	entry->length = length;
	cache->bytes += bytes;
}

void wAtomNameCacheGet(WAtomNameCache *cache, const xcb_atom_t *atoms,
		       size_t count, char **names)
{
	WAtomNameRequest *requests;
	size_t i, j;

	if (count == 0)
		return;
	requests = wmalloc(count * sizeof(*requests));
	for (i = 0; i < count; i++) {
		names[i] = NULL;
		requests[i].duplicate = i;
		for (j = 0; j < i; j++) {
			if (atoms[j] == atoms[i]) {
				requests[i].duplicate = j;
				break;
			}
		}
		if (j < i)
			continue;
		for (j = 0; j < cache->count; j++) {
			if (cache->entries[j].atom == atoms[i]) {
				requests[i].length = cache->entries[j].length;
				names[i] = copyName(cache->entries[j].name, requests[i].length);
				break;
			}
		}
		if (j == cache->count) {
			requests[i].cookie = xcb_get_atom_name(cache->connection, atoms[i]);
			requests[i].pending = true;
		}
	}
	for (i = 0; i < count; i++) {
		if (requests[i].duplicate != i) {
			j = requests[i].duplicate;
			if (names[j]) {
				requests[i].length = requests[j].length;
				names[i] = copyName(names[j], requests[i].length);
			}
		} else if (requests[i].pending) {
			xcb_get_atom_name_reply_t *reply;

			reply = xcb_get_atom_name_reply(cache->connection, requests[i].cookie, NULL);
			if (reply) {
				requests[i].length = xcb_get_atom_name_name_length(reply);
				names[i] = copyName(xcb_get_atom_name_name(reply), requests[i].length);
				cacheName(cache, atoms[i], names[i], requests[i].length);
				free(reply);
			}
		}
	}
	wfree(requests);
}
