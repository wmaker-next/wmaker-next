/*
 *  osdparse - pure parser for the osd-display/osd-audio/osd-media/osd-hide
 *  IPC verbs. No X11 or screen state is touched here so the unit tests
 *  can exercise validation headlessly.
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

#ifndef OSDPARSE_H
#define OSDPARSE_H

#include "osdview.h"

struct W_PropList;

typedef struct {
	WOSDControl control;
	char *output;
	char *art;
	int is_hide;
	int hide_all;
	WOSDControlKind hide_kind;
} WOSDParsedCommand;

/* Parse one command array whose element 0 is the verb string. On
 * success returns 1 and fills out with owned strings. On failure
 * returns 0, sets *err to an owned message and leaves out zeroed. */
int wOSDParseCommand(struct W_PropList *cmd, WOSDParsedCommand *out, char **err);

/* Release strings owned by a parsed command. */
void wOSDParsedFree(WOSDParsedCommand *parsed);

#endif /* OSDPARSE_H */
