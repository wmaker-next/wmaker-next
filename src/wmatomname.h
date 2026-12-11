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

#ifndef WMATOMNAME_H_
#define WMATOMNAME_H_

#include <stddef.h>
#include <xcb/xcb.h>

typedef struct WAtomNameCache WAtomNameCache;

WAtomNameCache *wAtomNameCacheCreate(xcb_connection_t *connection);
void wAtomNameCacheDestroy(WAtomNameCache *cache);

/* Each successful result is independently owned and freed with wfree(). */
void wAtomNameCacheGet(WAtomNameCache *cache, const xcb_atom_t *atoms,
		       size_t count, char **names);

#endif
