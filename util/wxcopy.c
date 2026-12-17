/* wxcopy.c- copy stdin or file into cutbuffer
 *
 *  Copyright (c) 1997-2003 Alfredo K. Kojima
 *  Copyright (c) 2009-2026 Window Maker Team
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
 *  You should have received a copy of the GNU General Public License
 *  along with this program; if not, see <https://www.gnu.org/licenses/>.
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <xcb/xcb.h>
#include <xcb/xproto.h>

#include "xcconn.h"

#include "../src/wconfig.h"

#define LINESIZE	(4*1024)
#define MAXDATA		(64*1024)

static const char *prog_name;

static void print_help(void)
{
	printf("Usage: %s [OPTIONS] [FILE]\n", prog_name);
	puts("Copies data from FILE or stdin into X cut buffer.");
	puts("");
	puts("  -display <display>              display to use");
	puts("  --cutbuffer <number>            cutbuffer number to put data");
	puts("  --no-limit                      do not limit size of input data");
	puts("  --clear-selection               clears the current PRIMARY selection");
	puts("  -h, --help                      display this help and exit");
	puts("  -v, --version                   output version information and exit");
}

static int checked_request(xcb_connection_t *c, xcb_void_cookie_t ck)
{
	xcb_generic_error_t *err;

	err = xcb_request_check(c, ck);
	if (err) {
		fprintf(stderr, "%s: X request failed (error %u, opcode %u)\n",
			prog_name, err->error_code, err->major_code);
		free(err);
		return 0;
	}
	return 1;
}

int main(int argc, char **argv)
{
	xcb_connection_t *c;
	xcb_window_t root;
	int i;
	int buffer = -1;
	char *filename = NULL;
	FILE *file = stdin;
	char *buf = NULL;
	char *display_name = "";
	size_t l = 0;
	size_t buf_len = 0;
	int limit_check = 1;
	int clear_selection = 0;

	prog_name = argv[0];
	for (i = 1; i < argc; i++) {
		if (argv[i][0] == '-') {
			if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
				print_help();
				exit(0);
			} else if (strcmp(argv[i], "-v") == 0 || strcmp(argv[i], "--version") == 0) {
				printf("%s (Window Maker %s)\n", prog_name, VERSION);
				exit(0);
			} else if (strcmp(argv[i], "-cutbuffer") == 0 || strcmp(argv[i], "--cutbuffer") == 0) {
				if (i < argc - 1) {
					i++;
					if (sscanf(argv[i], "%i", &buffer) != 1) {
						fprintf(stderr, "%s: could not convert '%s' to int\n",
						        prog_name, argv[i]);
						exit(1);
					}
					if (buffer < 0 || buffer > 7) {
						fprintf(stderr, "%s: invalid buffer number %i\n", prog_name, buffer);
						exit(1);
					}
				} else {
					printf("%s: missing argument for '%s'\n", prog_name, argv[i]);
					printf("Try '%s --help' for more information\n", prog_name);
					exit(1);
				}
			} else if (strcmp(argv[i], "-display") == 0) {
				if (i < argc - 1) {
					display_name = argv[++i];
				} else {
					printf("%s: missing argument for '%s'\n", prog_name, argv[i]);
					printf("Try '%s --help' for more information\n", prog_name);
					exit(1);
				}
			} else if (strcmp(argv[i], "-clearselection") == 0
				   || strcmp(argv[i], "--clear-selection") == 0) {
				clear_selection = 1;
			} else if (strcmp(argv[i], "-nolimit") == 0 || strcmp(argv[i], "--no-limit") == 0) {
				limit_check = 0;
			} else {
				printf("%s: invalid argument '%s'\n", prog_name, argv[i]);
				printf("Try '%s --help' for more information\n", prog_name);
				exit(1);
			}
		} else {
			filename = argv[i];
		}
	}
	if (filename) {
		file = fopen(filename, "rb");
		if (!file) {
			fprintf(stderr, "%s: could not open \"%s\", %s\n",
			        prog_name, filename, strerror(errno));
			exit(1);
		}
	}

	c = xcconn_open(display_name, prog_name, 1, NULL);
	/* Xlib's XStoreBuffer always addresses screen 0's root */
	root = xcconn_root(c, 0);

	while (!feof(file)) {
		char *nbuf;
		char tmp[LINESIZE + 2];
		size_t nl = 0;

		/*
		 * Use read() instead of fgets() to preserve NULLs, since
		 * especially since there's no reason to read one line at a time.
		 */
		nl = fread(tmp, 1, LINESIZE, file);
		if (nl == 0) {
			break;
		}
		if (l > SIZE_MAX - nl - 1) {
			fprintf(stderr, "%s: out of memory\n", prog_name);
			exit(1);
		}
		if (buf_len == 0) {
			nbuf = malloc(buf_len = l + nl + 1);
		} else if (buf_len < l + nl + 1) {
			/*
			 * To avoid terrible performance on big input buffers,
			 * grow by doubling, not by the minimum needed for the
			 * current line.
			 */
			if (buf_len > (SIZE_MAX - nl - 1) / 2) {
				fprintf(stderr, "%s: out of memory\n", prog_name);
				exit(1);
			}
			buf_len = 2 * buf_len + nl + 1;
			/* some realloc implementations don't do malloc if buf==NULL */
			if (buf == NULL) {
				nbuf = malloc(buf_len);
			} else {
				nbuf = realloc(buf, buf_len);
			}
		} else {
			nbuf = buf;
		}
		if (!nbuf) {
			fprintf(stderr, "%s: out of memory\n", prog_name);
			exit(1);
		}
		buf = nbuf;
		/*
		 * Don't strcat, since it would make the algorithm n-squared.
		 * Don't use strcpy, since it stops on a NUL.
		 */
		memcpy(buf + l, tmp, nl);
		l += nl;
		if (limit_check && l >= MAXDATA) {
			fprintf
			    (stderr,
			     "%s: too much data in input - more than %d bytes\n"
			     "  use the -nolimit argument to remove the limit check.\n", prog_name, MAXDATA);
			exit(1);
		}
	}

	/* the read-error signal is ferror(), not ambient errno: the
	 * display open leaves errno dirty, so a successful copy must
	 * not depend on it */
	if (ferror(file)) {
		fprintf(stderr, "%s: error reading %s\n", prog_name,
		        filename ? filename : "stdin");
		exit(1);
	}

	if (buf && l > (size_t)xcb_get_maximum_request_length(c) * 4 - 1024) {
		fprintf(stderr,
			"%s: %lu bytes exceed the server's maximum request length\n",
			prog_name, (unsigned long)l);
		exit(1);
	}

	if (buffer < 0) {
		xcb_atom_t cutbufs[8];
		xcb_list_properties_cookie_t pck;
		xcb_list_properties_reply_t *prep;
		xcb_atom_t *props;
		int count;
		int exists[8] = { 0, 0, 0, 0, 0, 0, 0, 0 };

		for (i = 0; i < 8; i++)
			cutbufs[i] = XCB_ATOM_CUT_BUFFER0 + i;

		pck = xcb_list_properties(c, root);
		prep = xcb_list_properties_reply(c, pck, NULL);
		if (!prep) {
			fprintf(stderr, "%s: connection failed while listing cut buffers\n",
				prog_name);
			exit(1);
		}
		props = xcb_list_properties_atoms(prep);
		count = xcb_list_properties_atoms_length(prep);
		for (i = 0; i < count; i++) {
			if (props[i] >= XCB_ATOM_CUT_BUFFER0 &&
			    props[i] <= XCB_ATOM_CUT_BUFFER7)
				exists[props[i] - XCB_ATOM_CUT_BUFFER0] = 1;
		}
		free(prep);
		for (i = 0; i < 8; i++) {
			if (!exists[i] && !checked_request(c, xcb_change_property_checked(c, XCB_PROP_MODE_REPLACE,
					root, cutbufs[i], XCB_ATOM_STRING, 8, 0, "")))
				exit(1);
		}

		if (!checked_request(c, xcb_rotate_properties_checked(c, root, 8, 1, cutbufs)))
			exit(1);
		buffer = 0;
	}

	if (clear_selection && !checked_request(c, xcb_set_selection_owner_checked(c, XCB_NONE, XCB_ATOM_PRIMARY,
						XCB_CURRENT_TIME)))
		exit(1);
	if (buf) {
		if (!checked_request(c, xcb_change_property_checked(c, XCB_PROP_MODE_REPLACE, root,
				XCB_ATOM_CUT_BUFFER0 + buffer, XCB_ATOM_STRING, 8,
				(uint32_t) l, buf)))
			exit(1);
		if (xcb_connection_has_error(c)) {
			fprintf(stderr, "%s: connection failed while storing the cut buffer\n",
			        prog_name);
			exit(1);
		}
	}
	xcb_flush(c);
	xcb_disconnect(c);
	exit(buf == NULL);
}
