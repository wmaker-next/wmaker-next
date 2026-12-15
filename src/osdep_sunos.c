/*
 *  osdep_sunos.c
 *
 *  Window Maker window manager
 *
 *  Copyright (c) 2026 Window Maker Team
 *
 *  This program is free software; you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  this program; if not, see <https://www.gnu.org/licenses/>.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License along
 *  with this program; if not, see <https://www.gnu.org/licenses/>.
 */

#include <sys/types.h>
#include <sys/procfs.h>

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include <WINGs/WUtil.h>

#include "wconfig.h"
#include "osdep.h"

static bool getPsInfo(pid_t pid, prpsinfo_t *info)
{
	char path[64];
	FILE *f;
	size_t got;

	snprintf(path, sizeof(path), "/proc/%d/psinfo", (int)pid);
	f = fopen(path, "rb");
	if (!f)
		return false;
	got = fread(info, 1, sizeof(*info), f);
	fclose(f);

	return got == sizeof(*info);
}

static const char *baseName(const char *path)
{
	const char *base = strrchr(path, '/');

	return base ? base + 1 : path;
}

/*
 * copy argc and argv for an existing process identified by `pid'
 * into suitable storage given in ***argv and *argc.
 *
 * subsequent calls use the same static area for argv and argc.
 *
 * illumos procfs has no cmdline file. pr_psargs holds the initial
 * characters of the argument list with the arguments joined by
 * spaces, truncated to PRARGSZ, so arguments containing spaces
 * cannot be recovered exactly.
 *
 * returns false for failure, in which case argc := 0 and argv := NULL
 */
bool GetCommandForPid(int pid, char ***argv, int *argc)
{
	static char buf[PRARGSZ];
	prpsinfo_t info;
	char *p;
	int count = 0;
	int j;

	*argv = NULL;
	*argc = 0;

	if (!getPsInfo(pid, &info) || info.pr_psargs[0] == '\0')
		return false;

	memcpy(buf, info.pr_psargs, sizeof(buf));
	buf[sizeof(buf) - 1] = '\0';

	if (buf[0] == '\0')
		return false;

	for (p = buf; *p; p++) {
		if ((*p == ' ' || *p == '\t') && p[1] != '\0' &&
		    p[1] != ' ' && p[1] != '\t')
			count++;
	}
	count++;

	*argv = (char **)wmalloc(sizeof(char *) * (count + 1));
	(*argv)[0] = buf;
	j = 1;
	for (p = buf; *p; p++) {
		if ((*p == ' ' || *p == '\t') && p[1] != '\0' &&
		    p[1] != ' ' && p[1] != '\t') {
			*p = '\0';
			if (j < count)
				(*argv)[j++] = p + 1;
		}
	}
	(*argv)[j] = NULL;
	*argc = count;

	return true;
}

/*
 * isAncestorPid--
 * Returns True if 'ancestor' is a parent (or grandparent, ...) of 'pid'
 * by walking the process tree via /proc/<pid>/psinfo.
 */
bool IsProcessAncestor(pid_t ancestor, pid_t pid)
{
	prpsinfo_t info;

	while (pid > 1) {
		if (!getPsInfo(pid, &info))
			return false;
		if (info.pr_ppid == ancestor)
			return true;
		pid = info.pr_ppid;
	}
	return false;
}

/*
 * isProcessBackground--
 * illumos procfs does not expose the controlling terminal foreground
 * process group, so this cannot be answered here.
 */
int IsBackgroundProcess(pid_t pid)
{
	(void)pid;

	return -1;
}

/*
 * findDescendantByCmd--
 * Scan /proc for a process whose execed file name matches 'cmd' and
 * that is a descendant of 'parent'. Returns the pid or 0 if not found.
 * pr_fname holds at most PRFNSZ-1 characters, so longer names are
 * compared truncated.
 */
pid_t FindDescendantPidByCmdName(pid_t parent, const char *cmd)
{
	DIR *d;
	struct dirent *entry;
	prpsinfo_t info;
	pid_t pid = 0;
	const char *cmd_base;
	size_t cmd_len;

	if (!cmd)
		return 0;
	cmd_base = baseName(cmd);
	cmd_len = strlen(cmd_base);

	d = opendir("/proc");
	if (!d)
		return 0;

	while ((entry = readdir(d)) != NULL) {
		char *end;
		long cand_long;
		pid_t cand;
		bool match;

		if (!isdigit((unsigned char)entry->d_name[0]))
			continue;

		errno = 0;
		cand_long = strtol(entry->d_name, &end, 10);
		if (errno != 0 || *end != '\0' || cand_long <= 0)
			continue;
		cand = (pid_t)cand_long;
		if ((long)cand != cand_long)
			continue;

		if (!getPsInfo(cand, &info))
			continue;

		if (cmd_len >= sizeof(info.pr_fname))
			match = strncasecmp(info.pr_fname, cmd_base,
					    sizeof(info.pr_fname) - 1) == 0;
		else
			match = strcasecmp(info.pr_fname, cmd_base) == 0;
		if (match && IsProcessAncestor(parent, cand)) {
			pid = cand;
			break;
		}
	}

	closedir(d);
	return pid;
}
