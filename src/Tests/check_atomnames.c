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

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <WINGs/WUtil.h>

#include "wmatomname.h"
#include "check_common.h"

static xcb_atom_t requested[512];
static unsigned int request_count, reply_count, first_reply_after;

xcb_get_atom_name_cookie_t xcb_get_atom_name(xcb_connection_t *connection, xcb_atom_t atom)
{
	xcb_get_atom_name_cookie_t cookie;

	(void)connection;
	CHECK(request_count < wlengthof(requested));
	if (request_count < wlengthof(requested))
		requested[request_count] = atom;
	cookie.sequence = ++request_count;
	return cookie;
}

xcb_get_atom_name_reply_t *xcb_get_atom_name_reply(xcb_connection_t *connection,
						  xcb_get_atom_name_cookie_t cookie,
						  xcb_generic_error_t **error)
{
	xcb_get_atom_name_reply_t *reply;
	xcb_atom_t atom;
	char buf[32];
	size_t length;

	(void)connection;
	(void)error;
	if (reply_count++ == 0)
		first_reply_after = request_count;
	CHECK(cookie.sequence > 0 && cookie.sequence <= request_count);
	if (cookie.sequence == 0 || cookie.sequence > wlengthof(requested))
		return NULL;
	atom = requested[cookie.sequence - 1];
	if (atom == XCB_ATOM_NONE || atom == UINT32_MAX)
		return NULL;
	snprintf(buf, sizeof(buf), "atom-%u", atom);
	length = atom == 3000 || atom == 3001 ? 40000 : strlen(buf);
	if (atom == 3002)
		length = 3;
	reply = malloc(sizeof(*reply) + length);
	if (!reply)
		abort();
	reply->name_len = length;
	if (atom == 3000 || atom == 3001)
		memset(reply + 1, 'a' + atom - 3000, length);
	else if (atom == 3002)
		memcpy(reply + 1, "a\0b", length);
	else
		memcpy(reply + 1, buf, length);
	return reply;
}

char *xcb_get_atom_name_name(const xcb_get_atom_name_reply_t *reply)
{
	return (char *)(reply + 1);
}

int xcb_get_atom_name_name_length(const xcb_get_atom_name_reply_t *reply)
{
	return reply->name_len;
}

static void resetRequests(void)
{
	request_count = 0;
	reply_count = 0;
	first_reply_after = 0;
}

static void freeNames(char **names, size_t count)
{
	size_t i;

	for (i = 0; i < count; i++)
		wfree(names[i]);
}

static void testBatchAndReuse(void)
{
	WAtomNameCache *cache = wAtomNameCacheCreate(NULL);
	xcb_atom_t atoms[35];
	char *names[35];
	char expected[32];
	size_t i;

	for (i = 0; i < 32; i++)
		atoms[i] = i + 1;
	atoms[32] = atoms[0];
	atoms[33] = UINT32_MAX;
	atoms[34] = UINT32_MAX;
	resetRequests();
	wAtomNameCacheGet(cache, atoms, 35, names);
	CHECK(request_count == 33);
	CHECK(first_reply_after == 33 && reply_count == 33);
	for (i = 0; i < 32; i++) {
		snprintf(expected, sizeof(expected), "atom-%u", atoms[i]);
		CHECK_STR(names[i], expected);
	}
	CHECK_STR(names[32], "atom-1");
	CHECK(names[32] != names[0]);
	CHECK(names[33] == NULL);
	CHECK(names[34] == NULL);
	freeNames(names, 35);

	resetRequests();
	wAtomNameCacheGet(cache, atoms, 35, names);
	CHECK(request_count == 1 && reply_count == 1);
	CHECK_STR(names[0], "atom-1");
	CHECK_STR(names[32], "atom-1");
	CHECK(names[33] == NULL);
	CHECK(names[34] == NULL);
	freeNames(names, 35);
	wAtomNameCacheDestroy(cache);
}

static void testEviction(void)
{
	WAtomNameCache *cache = wAtomNameCacheCreate(NULL);
	xcb_atom_t atoms[129], long_atoms[] = { 3000, 3001, 3000 };
	char *names[129];
	size_t i;

	for (i = 0; i < wlengthof(atoms); i++)
		atoms[i] = 1000 + i;
	resetRequests();
	wAtomNameCacheGet(cache, atoms, wlengthof(atoms), names);
	CHECK(request_count == wlengthof(atoms));
	freeNames(names, wlengthof(atoms));
	resetRequests();
	wAtomNameCacheGet(cache, atoms, 1, names);
	CHECK(request_count == 1);
	freeNames(names, 1);
	resetRequests();
	wAtomNameCacheGet(cache, atoms + 128, 1, names);
	CHECK(request_count == 0);
	freeNames(names, 1);
	wAtomNameCacheDestroy(cache);

	cache = wAtomNameCacheCreate(NULL);
	resetRequests();
	wAtomNameCacheGet(cache, long_atoms, 2, names);
	CHECK(request_count == 2);
	CHECK(names[0] && strlen(names[0]) == 40000);
	CHECK(names[1] && strlen(names[1]) == 40000);
	freeNames(names, 2);
	resetRequests();
	wAtomNameCacheGet(cache, long_atoms + 2, 1, names);
	CHECK(request_count == 1);
	freeNames(names, 1);
	wAtomNameCacheDestroy(cache);
}

static void testIndependentCachesAndBinaryName(void)
{
	WAtomNameCache *first = wAtomNameCacheCreate(NULL);
	WAtomNameCache *second = wAtomNameCacheCreate(NULL);
	xcb_atom_t atom = 3002;
	char *names[2];

	resetRequests();
	wAtomNameCacheGet(first, &atom, 1, names);
	wAtomNameCacheGet(first, &atom, 1, names + 1);
	CHECK(request_count == 1);
	CHECK(names[0] && names[1] && memcmp(names[0], "a\0b\0", 4) == 0);
	CHECK(names[0] && names[1] && memcmp(names[1], "a\0b\0", 4) == 0);
	freeNames(names, 2);
	resetRequests();
	wAtomNameCacheGet(second, &atom, 1, names);
	CHECK(request_count == 1);
	freeNames(names, 1);
	wAtomNameCacheDestroy(first);
	wAtomNameCacheDestroy(second);
}

int main(void)
{
	testBatchAndReuse();
	testEviction();
	testIndependentCachesAndBinaryName();
	return check_report("check_atomnames");
}
