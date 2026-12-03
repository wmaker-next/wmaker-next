/*
 *  wmakermsg - send commands to and receive events from a running
 *  Window Maker over its Unix-socket IPC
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
 *  Exit status: 0 success, 1 transport failure (connect/read/write/
 *  protocol), 2 server replied success=NO to a COMMAND or SUBSCRIBE.
 */

#include <errno.h>
#include <stdbool.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <WINGs/WUtil.h>
#include <WINGs/WIPC.h>

static const char *prog;

static void usage(FILE *out)
{
	fprintf(out,
		"Usage: %s [-s SOCKET] [-q] VERB [ARG...]\n"
		"       %s [-s SOCKET] get_version|get_workspaces|get_windows|get_window_tree\n"
		"       %s [-s SOCKET] send_tick PAYLOAD\n"
		"       %s [-s SOCKET] -m EVENT [EVENT...]\n"
		"       %s --get-socketpath\n",
		prog, prog, prog, prog, prog);
	fputs("Options:\n"
	      "  -s SOCKET          connect to SOCKET instead of the resolved path\n"
	      "  -q                 suppress the reply body, exit status reflects success\n"
	      "  -m                 subscribe to the named EVENT types and stream to stdout\n"
	      "  --json             print the reply as JSON instead of proplist text\n"
	      "  --get-socketpath   print the resolved socket path and exit\n"
	      "  --help             show this message\n",
	      out);
}

static int reply_is_success(const char *body)
{
	WMPropList *pl, *k, *v;
	int ok = 0;

	if (!body || !*body)
		return 0;
	pl = WMCreatePropListFromDescription(body);
	if (!pl)
		return 0;
	/* a single COMMAND returns a dict, multiple commands return an
	 * array of dicts and the CLI only ever sends one */
	if (WMIsPLDictionary(pl)) {
		k = WMCreatePLString("success");
		v = WMGetFromPLDictionary(pl, k);
		WMReleasePropList(k);
		if (v && WMIsPLString(v) && strcmp(WMGetFromPLString(v), "YES") == 0)
			ok = 1;
	}
	WMReleasePropList(pl);
	return ok;
}

static int do_monitor(int fd, int argc, char **argv, int quiet)
{
	uint32_t type, len;
	char *body;
	int rc;

	rc = wIPCSendStringArray(fd, WIPC_SUBSCRIBE, (const char *const *)argv, argc);
	if (rc < 0) {
		fprintf(stderr, "%s: subscribe send: %s\n", prog, strerror(errno));
		return 1;
	}

	/* surface the subscribe reply; a refused subscription would
	 * otherwise leave the event stream silent forever */
	if (wIPCRecv(fd, &type, &body, &len) < 0) {
		fprintf(stderr, "%s: subscribe recv: %s\n", prog, strerror(errno));
		return 1;
	}
	if (!reply_is_success(body)) {
		fprintf(stderr, "%s: subscribe failed: %s\n", prog,
			body && *body ? body : "(empty reply)");
		wfree(body);
		return 2;
	}
	wfree(body);

	/* one event per line, flushed, so a `| while read -r` consumer
	 * never stalls on stdio buffering when stdout is a pipe, any
	 * non-event frame is dropped so the documented "events only"
	 * output shape holds */
	for (;;) {
		if (wIPCRecv(fd, &type, &body, &len) < 0)
			return errno == ECONNRESET ? 0 : 1;
		if (!quiet && (type & WIPC_EVENT_BIT) && body) {
			printf("%s\n", body);
			fflush(stdout);
		}
		wfree(body);
	}
}

int main(int argc, char **argv)
{
	const char *socket_path = NULL;
	uint32_t req_type = WIPC_COMMAND;
	uint32_t rtype, rlen;
	WMPropList *outer, *inner, *s, *pl;
	char *path, *body, *rbody, *js;
	int quiet = 0, monitor = 0, json = 0;
	int opt, fd, i, rc;

	prog = argv[0];

	for (i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--get-socketpath") == 0) {
			path = wIPCSocketPath(NULL);
			printf("%s\n", path ? path : "");
			wfree(path);
			return 0;
		}
		if (strcmp(argv[i], "--help") == 0) {
			usage(stdout);
			return 0;
		}
	}

	/* --json is a long option handled here rather than through getopt,
	 * so it can be removed from argv before option parsing; it may
	 * appear anywhere on the command line */
	for (i = 1; i < argc; ) {
		if (strcmp(argv[i], "--json") == 0) {
			json = 1;
			memmove(argv + i, argv + i + 1,
				sizeof(char *) * (size_t)(argc - i - 1));
			argc--;
		} else {
			i++;
		}
	}

	while ((opt = getopt(argc, argv, "s:qmh")) != -1) {
		switch (opt) {
		case 's':
			socket_path = optarg;
			break;
		case 'q':
			quiet = 1;
			break;
		case 'm':
			monitor = 1;
			break;
		case 'h':
			usage(stdout);
			return 0;
		default:
			usage(stderr);
			return 1;
		}
	}
	argc -= optind;
	argv += optind;

	if (argc < 1 && !monitor) {
		usage(stderr);
		return 1;
	}

	if (monitor) {
		int j, known;

		if (argc < 1) {
			fprintf(stderr, "%s: -m requires at least one EVENT\n", prog);
			usage(stderr);
			return 1;
		}
		for (i = 0; i < argc; i++) {
			known = 0;
			for (j = 0; j < WIPC_EV_COUNT; j++) {
				if (strcmp(argv[i], wIPCEventNames[j]) == 0) {
					known = 1;
					break;
				}
			}
			if (!known) {
				fprintf(stderr, "%s: unknown event \"%s\" (valid:", prog, argv[i]);
				for (j = 0; j < WIPC_EV_COUNT; j++)
					fprintf(stderr, "%s%s", j ? "," : "", wIPCEventNames[j]);
				fprintf(stderr, ")\n");
				return 1;
			}
		}
	}

	path = socket_path ? wstrdup(socket_path) : wIPCSocketPath(NULL);
	fd = wIPCConnect(path);
	if (fd < 0) {
		fprintf(stderr, "%s: cannot connect to %s: %s\n",
			prog, path ? path : "(null)", strerror(errno));
		wfree(path);
		return 1;
	}
	wfree(path);

	/* SIGPIPE on a dropped server should surface as a write error,
	 * not kill us before the exit-status convention can apply */
	signal(SIGPIPE, SIG_IGN);

	if (monitor)
		return do_monitor(fd, argc, argv, quiet);

	/* typed requests, everything else falls through to COMMAND */
	if (strcmp(argv[0], "get_version") == 0) {
		req_type = WIPC_GET_VERSION;
		body = wstrdup("");
	} else if (strcmp(argv[0], "get_workspaces") == 0) {
		req_type = WIPC_GET_WORKSPACES;
		body = wstrdup("");
	} else if (strcmp(argv[0], "get_windows") == 0) {
		req_type = WIPC_GET_WINDOWS;
		body = wstrdup("");
	} else if (strcmp(argv[0], "get_window_tree") == 0) {
		req_type = WIPC_GET_WINDOW_TREE;
		body = wstrdup("");
		json = 1;
	} else if (strcmp(argv[0], "send_tick") == 0) {
		req_type = WIPC_SEND_TICK;
		s = WMCreatePLString(argc > 1 ? argv[1] : "");
		body = WMGetPropListDescription(s, false);
		WMReleasePropList(s);
	} else {
		inner = WMCreatePLArray(NULL);
		for (i = 0; i < argc; i++) {
			s = WMCreatePLString(argv[i]);
			WMAddToPLArray(inner, s);
			WMReleasePropList(s);
		}
		outer = WMCreatePLArray(inner, NULL);
		WMReleasePropList(inner);
		body = WMGetPropListDescription(outer, false);
		WMReleasePropList(outer);
	}

	rc = wIPCSend(fd, req_type, body, strlen(body));
	wfree(body);
	if (rc < 0) {
		fprintf(stderr, "%s: send: %s\n", prog, strerror(errno));
		close(fd);
		return 1;
	}

	if (wIPCRecv(fd, &rtype, &rbody, &rlen) < 0) {
		fprintf(stderr, "%s: recv: %s\n", prog, strerror(errno));
		close(fd);
		return 1;
	}
	close(fd);

	if (!quiet && rlen) {
		if (json) {
			pl = WMCreatePropListFromDescription(rbody);
			if (!pl) {
				fprintf(stderr, "%s: reply is not a valid proplist:\n%s\n",
					prog, rbody);
				wfree(rbody);
				return 1;
			}
			js = WMGetPropListJSON(pl, false);
			printf("%s\n", js);
			wfree(js);
			WMReleasePropList(pl);
		} else {
			printf("%s\n", rbody);
		}
	}

	rc = 0;
	if (req_type == WIPC_COMMAND && !reply_is_success(rbody))
		rc = 2;
	wfree(rbody);
	return rc;
}
