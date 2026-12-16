/*
 *  wmctrld - system control helper for the Window Maker control OSD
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
 *  The helper is the only component that talks to backlight hardware,
 *  wpctl or the session bus. It links libWUtil for the IPC client and
 *  nothing else in the base build. Every external program is spawned
 *  with an argv vector and results are reported back over WIPC.
 */

#include "wconfig.h"

#include <errno.h>
#include <fcntl.h>
#include <dirent.h>
#include <getopt.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include <WINGs/WUtil.h>
#include <WINGs/WIPC.h>
#ifdef HAVE_WMCTRLD_DBUS
#include <dbus/dbus.h>
#endif
#ifdef HAVE_WMCTRLD_ALSA
#include <alsa/asoundlib.h>
#endif
#ifdef HAVE_WMCTRLD_LIBDDCUTIL
#include <ddcutil_c_api.h>
#include <ddcutil_status_codes.h>
#endif

#include "wmctrld_core.h"

static const char *prog_name = "wmctrld";
static const char *socket_path_opt;
static int persistent_service;
static int no_media_watch;

typedef struct {
	const char *group;
	const char *verb;
	int step;
	int set_value;
} Operation;

static void usage(FILE *stream)
{
	fprintf(stream, "Usage: %s [-s SOCKET] [GROUP VERB [options]]\n", prog_name);
	fprintf(stream, "       %s --help\n", prog_name);
	fprintf(stream, "\n");
	fprintf(stream, "Groups and verbs:\n");
	fprintf(stream, "  brightness up|down [--step N]\n");
	fprintf(stream, "  brightness set N\n");
	fprintf(stream, "  contrast up|down [--step N]\n");
	fprintf(stream, "  contrast set N\n");
	fprintf(stream, "  volume up|down [--step N]\n");
	fprintf(stream, "  volume mute|unmute|toggle\n");
	fprintf(stream, "  volume set N\n");
	fprintf(stream, "  media play-pause|play|pause|stop|next|prev|status\n");
	fprintf(stream, "\nWithout a group, stay running and handle display requests and media updates unless --no-media-watch is given.\n");
	fprintf(stream, "\nOptions:\n");
	fprintf(stream, "  -h, --help  Show this help and exit\n");
	fprintf(stream, "  --no-media-watch  Service mode only. Do not watch media players\n");
	fprintf(stream, "  -s SOCKET   Window Maker IPC socket path\n");
	fprintf(stream, "  --step N    Step percent for step verbs (default 5)\n");
}

static uint64_t monotonicMs(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static void wmctrldRuntimeDir(char *buf, size_t size)
{
	const char *runtime = getenv("XDG_RUNTIME_DIR");

	if (runtime && runtime[0])
		snprintf(buf, size, "%s/wmaker", runtime);
	else
		snprintf(buf, size, "/tmp/wmaker-%u", (unsigned int)getuid());
}

static bool ensureRuntimeDir(const char *dir)
{
	struct stat st;

	if (mkdir(dir, 0700) != 0 && errno != EEXIST)
		return false;
	if (lstat(dir, &st) != 0 || !S_ISDIR(st.st_mode) ||
	    st.st_uid != getuid() || (st.st_mode & 077) != 0)
		return false;
	return true;
}

/* Per-backend lock under the runtime dir. Returns a locked fd, -1 on
 * IO error (caller continues unlocked) or -2 when the lock stayed busy
 * past 200 ms (caller skips this update). */
static int lockBackend(const char *classname)
{
	char dir[1024];
	char path[1200];
	int fd;
	uint64_t deadline;

	wmctrldRuntimeDir(dir, sizeof(dir));
	if (!ensureRuntimeDir(dir))
		return -1;
	snprintf(path, sizeof(path), "%s/wmctrld-%s.lock", dir, classname);
	fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
	if (fd < 0)
		return -1;
	deadline = monotonicMs() + 200;
	for (;;) {
		if (flock(fd, LOCK_EX | LOCK_NB) == 0)
			return fd;
		if (errno != EWOULDBLOCK) {
			close(fd);
			return -1;
		}
		if (monotonicMs() >= deadline) {
			close(fd);
			return -2;
		}
		{
			struct timespec pause_ts;

			pause_ts.tv_sec = 0;
			pause_ts.tv_nsec = 10 * 1000 * 1000;
			nanosleep(&pause_ts, NULL);
		}
	}
}

static void unlockBackend(int fd)
{
	if (fd >= 0) {
		flock(fd, LOCK_UN);
		close(fd);
	}
}

/* Send one COMMAND frame and consume its reply. The exchange is
 * time-bounded so a wedged WM cannot strand a lock holder. */
static int sendOSD(const char *const *items, int count)
{
	char *path;
	int fd;
	struct timeval timeout;
	int sent;
	uint32_t rtype;
	uint32_t rlen;
	char *rbuf;
	WMPropList *reply;

	path = socket_path_opt ? wstrdup(socket_path_opt) : wIPCSocketPath(NULL);
	fd = wIPCConnect(path);
	wfree(path);
	if (fd < 0)
		return -1;
	timeout.tv_sec = 2;
	timeout.tv_usec = 0;
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
	sent = wIPCSendCommandArray(fd, items, count) == 0 ? 0 : -1;
	if (sent != 0) {
		close(fd);
		return -1;
	}
	rbuf = NULL;
	rtype = 0;
	rlen = 0;
	if (wIPCRecv(fd, &rtype, &rbuf, &rlen) != 0) {
		close(fd);
		return -1;
	}
	close(fd);
	if (rtype != WIPC_COMMAND || !rbuf) {
		if (rbuf)
			wfree(rbuf);
		return -1;
	}
	reply = WMCreatePropListFromDescription(rbuf);
	wfree(rbuf);
	if (reply && WMIsPLDictionary(reply)) {
		WMPropList *key = WMCreatePLString("success");
		WMPropList *ok = WMGetFromPLDictionary(reply, key);
		int accepted = !ok || !WMIsPLString(ok) ||
			       strcmp(WMGetFromPLString(ok), "YES") == 0;

		WMReleasePropList(key);
		if (!accepted) {
			WMReleasePropList(reply);
			return -1;
		}
	}
	if (reply)
		WMReleasePropList(reply);
	return 0;
}

static int sendDisplay(int brightness, int contrast, const char *output,
		       const char *label)
{
	char bright_buf[16];
	char contrast_buf[16];
	const char *items[5];

	snprintf(bright_buf, sizeof(bright_buf), "%d", brightness);
	snprintf(contrast_buf, sizeof(contrast_buf), "%d", contrast);
	items[0] = "osd-display";
	items[1] = brightness >= 0 ? bright_buf : "-";
	items[2] = contrast >= 0 ? contrast_buf : "-";
	items[3] = output ? output : "-";
	items[4] = label ? label : "-";
	return sendOSD(items, 5);
}

static int sendAudio(int volume, int mute, const char *label)
{
	char volume_buf[16];
	const char *items[4];

	snprintf(volume_buf, sizeof(volume_buf), "%d", volume);
	items[0] = "osd-audio";
	items[1] = volume >= 0 ? volume_buf : "-";
	items[2] = mute > 0 ? "YES" : mute == 0 ? "NO" : "-";
	items[3] = label ? label : "-";
	return sendOSD(items, 4);
}

static const char *wpctlProgram(void)
{
	const char *prog = getenv("WMCTRLD_WPCTL");

	return prog && prog[0] ? prog : "wpctl";
}

static char *runCaptureDeadline(char *const *argv, int timeout_ms, size_t max_len,
				int *exit_status);

static char *runCapture(char *const *argv, int *exit_status)
{
	return runCaptureDeadline(argv, 5000, 4096, exit_status);
}

static int wpctlGetVolume(const char *prog, double *fraction, int *muted)
{
	char *argv[4];
	char *output;
	int status;
	int ok;

	argv[0] = (char *)prog;
	argv[1] = "get-volume";
	argv[2] = "@DEFAULT_AUDIO_SINK@";
	argv[3] = NULL;
	status = -1;
	output = runCapture(argv, &status);
	if (!output)
		return 0;
	ok = status == 0 && wmctrld_parse_wpctl(output, fraction, muted);
	wfree(output);
	return ok;
}

static int wpctlSetVolume(const char *prog, double fraction)
{
	char value[32];
	char *argv[5];
	char *output;
	int status;

	snprintf(value, sizeof(value), "%.2f", fraction);
	argv[0] = (char *)prog;
	argv[1] = "set-volume";
	argv[2] = "@DEFAULT_AUDIO_SINK@";
	argv[3] = value;
	argv[4] = NULL;
	status = -1;
	output = runCapture(argv, &status);
	if (output)
		wfree(output);
	return output && status == 0;
}

static int wpctlSetMute(const char *prog, const char *mode)
{
	char *argv[5];
	char *output;
	int status;

	argv[0] = (char *)prog;
	argv[1] = "set-mute";
	argv[2] = "@DEFAULT_AUDIO_SINK@";
	argv[3] = (char *)mode;
	argv[4] = NULL;
	status = -1;
	output = runCapture(argv, &status);
	if (output)
		wfree(output);
	return output && status == 0;
}

#ifdef HAVE_WMCTRLD_ALSA
static int alsaReadState(snd_mixer_elem_t *elem, int *percent, int *muted)
{
	long minimum;
	long maximum;
	long volume;
	int switch_value;
	int channel;

	if (snd_mixer_selem_get_playback_volume_range(elem, &minimum, &maximum) < 0 ||
	    maximum <= minimum)
		return 0;
	volume = minimum;
	for (channel = 0; channel < SND_MIXER_SCHN_LAST; channel++) {
		long value;

		if (snd_mixer_selem_get_playback_volume(elem, (snd_mixer_selem_channel_id_t)channel,
						       &value) == 0) {
			volume = value;
			break;
		}
	}
	*percent = wmctrld_clamp_percent(
		(int)(((long long)(volume - minimum) * 100 + (maximum - minimum) / 2) /
		      (maximum - minimum)));
	*muted = 1;
	if (snd_mixer_selem_has_playback_switch(elem)) {
		for (channel = 0; channel < SND_MIXER_SCHN_LAST; channel++) {
			if (snd_mixer_selem_get_playback_switch(
				    elem, (snd_mixer_selem_channel_id_t)channel,
				    &switch_value) == 0) {
				*muted = switch_value == 0;
				break;
			}
		}
	}
	return 1;
}

static snd_mixer_elem_t *alsaFindElement(snd_mixer_t *mixer)
{
	static const char *const names[] = { "Master", "PCM", "Speaker", "Headphone", NULL };
	snd_mixer_elem_t *elem;
	int i;

	snd_mixer_selem_register(mixer, NULL, NULL);
	snd_mixer_load(mixer);
	for (i = 0; names[i]; i++) {
		elem = snd_mixer_first_elem(mixer);
		while (elem) {
			const char *name = snd_mixer_selem_get_name(elem);

			if (name && strcmp(name, names[i]) == 0 &&
			    snd_mixer_selem_has_playback_volume(elem))
				return elem;
			elem = snd_mixer_elem_next(elem);
		}
	}
	return NULL;
}

static int alsaApplyVolume(const char *verb, int step, int set_value)
{
	snd_mixer_t *mixer;
	snd_mixer_elem_t *elem;
	long minimum;
	long maximum;
	int percent;
	int muted;
	int applied;

	mixer = NULL;
	if (snd_mixer_open(&mixer, 0) < 0)
		return -1;
	if (snd_mixer_attach(mixer, "default") < 0) {
		snd_mixer_close(mixer);
		return -1;
	}
	elem = alsaFindElement(mixer);
	if (!elem || !alsaReadState(elem, &percent, &muted)) {
		snd_mixer_close(mixer);
		return -1;
	}
	applied = 0;
	if (strcmp(verb, "mute") == 0 || strcmp(verb, "unmute") == 0 ||
	    strcmp(verb, "toggle") == 0) {
		int turn_on = strcmp(verb, "unmute") == 0 ||
			      (strcmp(verb, "toggle") == 0 && muted);

		applied = snd_mixer_selem_set_playback_switch_all(elem, turn_on) == 0;
	} else {
		int target = percent;

		if (strcmp(verb, "set") == 0)
			target = set_value;
		else if (strcmp(verb, "up") == 0)
			target = wmctrld_clamp_percent(percent + step);
		else
			target = wmctrld_clamp_percent(percent - step);
		if (snd_mixer_selem_get_playback_volume_range(elem, &minimum, &maximum) == 0 &&
		    maximum > minimum) {
			long volume = minimum + (long long)(maximum - minimum) * target / 100;

			applied = snd_mixer_selem_set_playback_volume_all(elem, volume) == 0;
		}
	}
	if (applied && alsaReadState(elem, &percent, &muted))
		sendAudio(percent, muted, "Volume");
	snd_mixer_close(mixer);
	return applied ? 0 : -1;
}
#else
static int alsaApplyVolume(const char *verb, int step, int set_value)
{
	(void)verb;
	(void)step;
	(void)set_value;
	return -1;
}
#endif

/* Run a child with stdout captured under a monotonic deadline. The
 * child is killed on expiry or when the output cap is exceeded. */
static char *runCaptureDeadline(char *const *argv, int timeout_ms, size_t max_len,
				int *exit_status)
{
	int pipefd[2];
	pid_t pid;
	char *output;
	size_t length;
	uint64_t deadline;
	int status;

	*exit_status = -1;
	output = NULL;
	if (pipe(pipefd) != 0)
		return NULL;
	pid = fork();
	if (pid < 0) {
		close(pipefd[0]);
		close(pipefd[1]);
		return NULL;
	}
	if (pid == 0) {
		int devnull;

		close(pipefd[0]);
		devnull = open("/dev/null", O_WRONLY);
		if (devnull >= 0) {
			dup2(devnull, STDERR_FILENO);
			if (devnull > STDERR_FILENO)
				close(devnull);
		}
		dup2(pipefd[1], STDOUT_FILENO);
		close(pipefd[1]);
		execvp(argv[0], argv);
		_exit(127);
	}
	close(pipefd[1]);
	output = wmalloc(max_len + 1);
	length = 0;
	deadline = monotonicMs() + (uint64_t)timeout_ms;
	status = -1;
	for (;;) {
		struct pollfd pfd;
		uint64_t now;
		int remaining;
		int ready;

		now = monotonicMs();
		if (now >= deadline) {
			kill(pid, SIGKILL);
			break;
		}
		remaining = (int)(deadline - now);
		pfd.fd = pipefd[0];
		pfd.events = POLLIN;
		pfd.revents = 0;
		ready = poll(&pfd, 1, remaining);
		if (ready < 0) {
			if (errno == EINTR)
				continue;
			kill(pid, SIGKILL);
			break;
		}
		if (ready == 0)
			continue;
		if (pfd.revents & (POLLIN | POLLHUP | POLLERR)) {
			char chunk[1024];
			ssize_t n = read(pipefd[0], chunk, sizeof(chunk));

			if (n < 0) {
				if (errno == EINTR)
					continue;
				kill(pid, SIGKILL);
				break;
			}
			if (n == 0)
				break;
			if (length + (size_t)n > max_len) {
				kill(pid, SIGKILL);
				break;
			}
			memcpy(output + length, chunk, (size_t)n);
			length += (size_t)n;
		}
	}
	close(pipefd[0]);
	for (;;) {
		pid_t reaped = waitpid(pid, &status, WNOHANG);
		struct timespec pause_ts = { 0, 5 * 1000 * 1000 };

		if (reaped == pid) {
			*exit_status = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
			break;
		}
		if (reaped < 0 && errno != EINTR) {
			*exit_status = -1;
			break;
		}
		if (reaped < 0)
			continue;
		if (monotonicMs() >= deadline) {
			kill(pid, SIGKILL);
			while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
				;
			*exit_status = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
			break;
		}
		nanosleep(&pause_ts, NULL);
	}
	output[length] = '\0';
	return output;
}

static void freeStringList(char **list, int count)
{
	int i;

	for (i = 0; i < count; i++)
		wfree(list[i]);
	if (list)
		wfree(list);
}

static int cmpDrmName(const void *a, const void *b)
{
	const char *const *sa = (const char *const *)a;
	const char *const *sb = (const char *const *)b;

	return strcmp(*sa, *sb);
}

static int readStatusFile(const char *root, const char *entry)
{
	char path[1024];
	char buf[64];
	FILE *fp;
	size_t len;

	snprintf(path, sizeof(path), "%s/%s/status", root, entry);
	fp = fopen(path, "r");
	if (!fp)
		return 0;
	if (!fgets(buf, sizeof(buf), fp)) {
		fclose(fp);
		return 0;
	}
	fclose(fp);
	len = strlen(buf);
	while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r' ||
			  buf[len - 1] == ' ' || buf[len - 1] == '\t'))
		buf[--len] = '\0';
	return strcmp(buf, "connected") == 0;
}

/* Connected DRM connector names in sorted order. The display number
 * handed to ddcutil is the 1-based index into this list. */
static char **listDrmConnectors(const char *root, int *count_out)
{
	DIR *dir;
	struct dirent *entry;
	char **names;
	int count;
	int capacity;

	*count_out = 0;
	dir = opendir(root);
	if (!dir)
		return NULL;
	names = NULL;
	count = 0;
	capacity = 0;
	while ((entry = readdir(dir)) != NULL) {
		const char *dash = strchr(entry->d_name, '-');
		char *connector;

		if (!dash || dash[1] == '\0')
			continue;
		if (!readStatusFile(root, entry->d_name))
			continue;
		if (count == capacity) {
			capacity = capacity ? capacity * 2 : 8;
			names = wrealloc(names, (size_t)capacity * sizeof(*names));
		}
		connector = wstrdup(dash + 1);
		names[count++] = connector;
	}
	closedir(dir);
	if (count > 1)
		qsort(names, (size_t)count, sizeof(*names), cmpDrmName);
	*count_out = count;
	return names;
}

static int ddcRunVcp(const char *prog, int display_no, const char *command,
		     const char *vcp_text, const char *value_text, int *percent)
{
	char display_text[16];
	char *argv[8];
	char *output;
	int status;
	int argc;
	int ok;

	argc = 0;
	argv[argc++] = (char *)prog;
	if (display_no > 0) {
		snprintf(display_text, sizeof(display_text), "%d", display_no);
		argv[argc++] = "--display";
		argv[argc++] = display_text;
	}
	argv[argc++] = (char *)command;
	argv[argc++] = (char *)vcp_text;
	if (value_text)
		argv[argc++] = (char *)value_text;
	else
		argv[argc++] = "--brief";
	argv[argc] = NULL;
	status = -1;
	output = runCaptureDeadline(argv, 10000, 8192, &status);
	if (!output)
		return 0;
	ok = status == 0;
	if (ok && percent && !wmctrld_parse_ddcutil_vcp(output, (int)strtol(vcp_text, NULL, 16),
							percent))
		ok = 0;
	wfree(output);
	return ok;
}

/* Last confirmed DDC value per VCP code, with the raw maximum for
 * the library backend. Step operations read the cache when present
 * and skip one get round trip. The cache is rewritten from the
 * re-read after every successful change, and all access happens
 * under the display lock. */
static int ddcCacheRead(int vcp, int *percent, int *max_out)
{
	char dir[1024];
	char path[1200];
	char line[128];
	FILE *fp;
	long lcode;
	long lvalue;
	long lmaximum;
	int found;
	int fields;

	wmctrldRuntimeDir(dir, sizeof(dir));
	if (!ensureRuntimeDir(dir))
		return 0;
	snprintf(path, sizeof(path), "%s/wmctrld-ddc-cache", dir);
	fp = fopen(path, "r");
	if (!fp)
		return 0;
	found = 0;
	while (fgets(line, sizeof(line), fp)) {
		lmaximum = 0;
		fields = sscanf(line, "%ld %ld %ld", &lcode, &lvalue, &lmaximum);
		if ((fields == 2 || fields == 3) && lcode == vcp &&
		    lvalue >= 0 && lvalue <= 100) {
			*percent = (int)lvalue;
			if (max_out)
				*max_out = (lmaximum >= 0 && lmaximum <= 65535) ?
					(int)lmaximum : 0;
			found = 1;
			break;
		}
	}
	fclose(fp);
	return found;
}

static void ddcCacheWrite(int vcp, int percent, int maximum)
{
	char dir[1024];
	char path[1200];
	FILE *fp;
	int codes[8];
	int values[8];
	int maxima[8];
	int count;
	int replaced;
	int code;
	int value;
	int max_existing;
	int i;

	wmctrldRuntimeDir(dir, sizeof(dir));
	if (!ensureRuntimeDir(dir))
		return;
	snprintf(path, sizeof(path), "%s/wmctrld-ddc-cache", dir);
	count = 0;
	replaced = 0;
	fp = fopen(path, "r");
	if (fp) {
		char line[128];

		while (count < 8 && fgets(line, sizeof(line), fp)) {
			long lcode;
			long lvalue;
			long lmaximum = 0;
			int fields = sscanf(line, "%ld %ld %ld", &lcode, &lvalue,
					    &lmaximum);

			if (fields != 2 && fields != 3)
				continue;
			if (lcode < 0 || lcode > 255 || lvalue < 0 || lvalue > 100 ||
			    lmaximum < 0 || lmaximum > 65535)
				continue;
			code = (int)lcode;
			value = (int)lvalue;
			max_existing = (int)lmaximum;
			if (fields == 2)
				max_existing = 0;
			if (code == vcp) {
				value = percent;
				if (maximum > 0)
					max_existing = maximum;
				replaced = 1;
			}
			codes[count] = code;
			values[count] = value;
			maxima[count] = max_existing;
			count++;
		}
		fclose(fp);
	}
	if (!replaced && count < 8) {
		codes[count] = vcp;
		values[count] = percent;
		maxima[count] = maximum;
		count++;
	}
	fp = fopen(path, "w");
	if (!fp)
		return;
	for (i = 0; i < count; i++)
		fprintf(fp, "%d %d %d\n", codes[i], values[i], maxima[i]);
	fclose(fp);
}

static int ddcVcpFor(const char *what)
{
	return strcmp(what, "contrast") == 0 ? 0x12 : 0x10;
}

static int ddcTargetFor(const char *verb, int step, int set_value, int current)
{
	if (strcmp(verb, "set") == 0)
		return set_value;
	if (strcmp(verb, "up") == 0)
		return wmctrld_clamp_percent(current + step);
	return wmctrld_clamp_percent(current - step);
}

static int ddcReportDisplay(const char *what, int actual)
{
	if (strcmp(what, "contrast") == 0)
		return sendDisplay(-1, actual, NULL, "Contrast");
	return sendDisplay(actual, -1, NULL, "Brightness");
}

static void ddcParseDisplayEnv(const char *display_env, int *dispno, const char **conn)
{
	long parsed;

	*dispno = 0;
	*conn = NULL;
	if (!display_env || !display_env[0])
		return;
	if (wmctrld_parse_long(display_env, &parsed) && parsed >= 1 && parsed <= 32)
		*dispno = (int)parsed;
	else
		*conn = display_env;
}

typedef struct {
	int (*read)(void *ctx, int vcp, int *percent, int *maximum);
	int (*write)(void *ctx, int vcp, int percent, int maximum);
	int needs_maximum;
	void *ctx;
} DdcBackend;

static int ddcApplyViaBackend(DdcBackend *backend, const char *what, const char *verb,
			      int step, int set_value)
{
	int vcp;
	int handled;
	int osd_status;
	int attempt;

	vcp = ddcVcpFor(what);
	handled = 0;
	osd_status = 0;
	for (attempt = 0; attempt < 2 && !handled; attempt++) {
		int current;
		int maximum;
		int target;
		int actual;
		int actual_max;
		int reread;
		int reread_max;

		current = 0;
		maximum = 0;
		if (attempt > 0) {
			struct timespec pause_ts;

			pause_ts.tv_sec = 0;
			pause_ts.tv_nsec = 150 * 1000 * 1000;
			nanosleep(&pause_ts, NULL);
		}
		if (strcmp(verb, "set") == 0 && !backend->needs_maximum) {
			target = set_value;
		} else {
			if (!ddcCacheRead(vcp, &current, &maximum) ||
			    (backend->needs_maximum && maximum <= 0)) {
				if (!backend->read(backend->ctx, vcp, &current, &maximum))
					continue;
			}
			target = ddcTargetFor(verb, step, set_value, current);
		}
		if (!backend->write(backend->ctx, vcp, target, maximum))
			continue;
		handled = 1;
		actual = target;
		actual_max = backend->needs_maximum ? maximum : 0;
		reread = target;
		reread_max = maximum;
		if (backend->read(backend->ctx, vcp, &reread, &reread_max)) {
			actual = reread;
			if (backend->needs_maximum)
				actual_max = reread_max;
		}
		ddcCacheWrite(vcp, actual, actual_max);
		osd_status = ddcReportDisplay(what, actual);
	}
	return handled ? (osd_status == 0 ? 0 : 1) : -1;
}

#ifdef HAVE_WMCTRLD_LIBDDCUTIL
static int ddc_initialized;
static char **ddc_connectors;
static int ddc_connector_count;
static int ddc_connectors_known;
static uint64_t ddc_connector_identity;

static int ddcLibInit(void)
{
	if (ddc_initialized)
		return 0;
	ddca_set_output_level(DDCA_OL_TERSE);
	if (ddca_init("", DDCA_SYSLOG_NEVER, DDCA_INIT_OPTIONS_NONE) != DDCRC_OK)
		return -1;
	ddc_initialized = 1;
	return 0;
}

static int ddcLibRedetect(void)
{
	char dir[1024];
	char path[1200];

	if (ddca_redetect_displays() != DDCRC_OK)
		return -1;
	wmctrldRuntimeDir(dir, sizeof(dir));
	if (!ensureRuntimeDir(dir))
		return -1;
	snprintf(path, sizeof(path), "%s/wmctrld-ddc-cache", dir);
	if (unlink(path) != 0 && errno != ENOENT)
		fprintf(stderr, "%s: cannot invalidate DDC cache: %s\n", prog_name, strerror(errno));
	return 0;
}

static uint64_t ddcLibConnectorIdentity(const char *root)
{
	DIR *dir;
	struct dirent *entry;
	char path[1024];
	const unsigned char *p;
	unsigned char edid[256];
	FILE *fp;
	size_t n;
	size_t i;
	uint64_t hash;
	uint64_t identity;

	dir = opendir(root);
	if (!dir)
		return 0;
	identity = 0;
	while ((entry = readdir(dir)) != NULL) {
		if (!strchr(entry->d_name, '-') || !readStatusFile(root, entry->d_name))
			continue;
		hash = UINT64_C(14695981039346656037);
		for (p = (const unsigned char *)entry->d_name; *p; p++)
			hash = (hash ^ *p) * UINT64_C(1099511628211);
		snprintf(path, sizeof(path), "%s/%s/edid", root, entry->d_name);
		fp = fopen(path, "rb");
		if (fp) {
			n = fread(edid, 1, sizeof(edid), fp);
			fclose(fp);
			for (i = 0; i < n; i++)
				hash = (hash ^ edid[i]) * UINT64_C(1099511628211);
		}
		identity ^= hash;
	}
	closedir(dir);
	return identity;
}

static int ddcLibUpdateConnectors(const char *root, char **connectors, int count)
{
	uint64_t identity;
	int changed;
	int i;

	if (!persistent_service)
		return 0;
	identity = ddcLibConnectorIdentity(root);
	changed = ddc_connectors_known &&
		  (count != ddc_connector_count || identity != ddc_connector_identity);
	for (i = 0; ddc_connectors_known && !changed && i < count; i++) {
		if (strcmp(connectors[i], ddc_connectors[i]) != 0)
			changed = 1;
	}
	if (changed && ddcLibRedetect() != 0)
		return -1;
	freeStringList(ddc_connectors, ddc_connector_count);
	ddc_connectors = NULL;
	ddc_connector_count = count;
	if (count > 0) {
		ddc_connectors = wmalloc((size_t)count * sizeof(*ddc_connectors));
		for (i = 0; i < count; i++)
			ddc_connectors[i] = wstrdup(connectors[i]);
	}
	ddc_connectors_known = 1;
	ddc_connector_identity = identity;
	return 0;
}

static int ddcLibRead(DDCA_Display_Handle dh, int vcp, int *percent, int *max_out)
{
	DDCA_Non_Table_Vcp_Value val;
	int cur;
	int mx;

	if (ddca_get_non_table_vcp_value(dh, (DDCA_Vcp_Feature_Code)vcp, &val) != DDCRC_OK)
		return 0;
	cur = (val.sh << 8) | val.sl;
	mx = (val.mh << 8) | val.ml;
	if (mx <= 0)
		return 0;
	*percent = wmctrld_clamp_percent((cur * 100 + mx / 2) / mx);
	if (max_out)
		*max_out = mx;
	return 1;
}

static void ddcLibStripCard(const char *connector, char *buf, size_t size)
{
	const char *name;
	const char *dash;

	buf[0] = '\0';
	if (!connector || !connector[0])
		return;
	name = connector;
	if (strncmp(connector, "card", 4) == 0) {
		dash = strchr(connector, '-');
		if (dash && dash[1])
			name = dash + 1;
	}
	snprintf(buf, size, "%s", name);
}

static int ddcLibBackendRead(void *ctx, int vcp, int *percent, int *maximum)
{
	return ddcLibRead((DDCA_Display_Handle)ctx, vcp, percent, maximum);
}

static int ddcLibBackendWrite(void *ctx, int vcp, int percent, int maximum)
{
	long raw;

	raw = ((long)percent * maximum + 50) / 100;
	return ddca_set_non_table_vcp_value((DDCA_Display_Handle)ctx,
					    (DDCA_Vcp_Feature_Code)vcp,
					    (uint8_t)(raw >> 8),
					    (uint8_t)(raw & 0xff)) == DDCRC_OK;
}

static int ddcLibApplyDisplayInner(const char *what, const char *verb, int step, int set_value)
{
	const char *drm_root = getenv("WMCTRLD_DRM_ROOT");
	const char *display_env = getenv("WMCTRLD_DDC_DISPLAY");
	const char *wanted_conn = NULL;
	char **connectors;
	int connector_count;
	int wanted_dispno;
	DDCA_Display_Ref *refs;
	DDCA_Display_Ref best;
	DDCA_Display_Info2 *best_info;
	DDCA_Display_Handle dh;
	DdcBackend backend;
	int rc;
	int i;

	if (!drm_root || !drm_root[0])
		drm_root = "/sys/class/drm";
	connectors = listDrmConnectors(drm_root, &connector_count);
	ddcParseDisplayEnv(display_env, &wanted_dispno, &wanted_conn);
	best = NULL;
	best_info = NULL;
	if (ddcLibInit() != 0 || ddcLibUpdateConnectors(drm_root, connectors, connector_count) != 0) {
		freeStringList(connectors, connector_count);
		return -1;
	}
	refs = NULL;
	if (ddca_get_display_refs(false, &refs) != DDCRC_OK || !refs) {
		freeStringList(connectors, connector_count);
		return -1;
	}
	for (i = 0; refs[i]; i++) {
		DDCA_Display_Info2 *info;
		char conn_name[64];
		int matches_first;
		int matches_wanted;

		info = NULL;
		if (ddca_get_display_info2(refs[i], &info) != DDCRC_OK || !info)
			continue;
		ddcLibStripCard(info->drm_card_connector, conn_name, sizeof(conn_name));
		matches_first = connector_count > 0 && conn_name[0] &&
				strcmp(conn_name, connectors[0]) == 0;
		matches_wanted = wanted_conn && conn_name[0] &&
				strcmp(conn_name, wanted_conn) == 0;
		if (!best && wanted_conn) {
			if (matches_wanted) {
				best = refs[i];
				best_info = info;
			} else {
				ddca_free_display_info2(info);
			}
		} else if (!best && (wanted_dispno == 0 || info->dispno == wanted_dispno) &&
		    (wanted_dispno > 0 || matches_first || i == 0 ||
		     refs[i + 1] == NULL)) {
			best = refs[i];
			best_info = info;
		} else {
			ddca_free_display_info2(info);
		}
	}
	free(refs);
	if (!best) {
		freeStringList(connectors, connector_count);
		return -1;
	}
	dh = NULL;
	if (ddca_open_display2(best, false, &dh) != DDCRC_OK || !dh) {
		ddca_free_display_info2(best_info);
		freeStringList(connectors, connector_count);
		return -1;
	}

	backend.read = ddcLibBackendRead;
	backend.write = ddcLibBackendWrite;
	backend.needs_maximum = 1;
	backend.ctx = dh;
	rc = ddcApplyViaBackend(&backend, what, verb, step, set_value);
	ddca_close_display(dh);
	ddca_free_display_info2(best_info);
	freeStringList(connectors, connector_count);
	return rc;
}

/* The library prints retry diagnostics to stdout whenever it is a
 * TTY and ignores the output level for them. Hide both streams. */
static int ddcLibApplyDisplay(const char *what, const char *verb, int step, int set_value)
{
	int saved_out;
	int saved_err;
	int devnull;
	int rc;

	saved_out = dup(STDOUT_FILENO);
	saved_err = dup(STDERR_FILENO);
	devnull = open("/dev/null", O_WRONLY);
	if (devnull >= 0) {
		if (saved_out >= 0)
			dup2(devnull, STDOUT_FILENO);
		if (saved_err >= 0)
			dup2(devnull, STDERR_FILENO);
		close(devnull);
	}
	rc = ddcLibApplyDisplayInner(what, verb, step, set_value);
	if (rc < 0 && persistent_service && ddc_initialized && ddcLibRedetect() == 0)
		rc = ddcLibApplyDisplayInner(what, verb, step, set_value);
	if (saved_out >= 0) {
		dup2(saved_out, STDOUT_FILENO);
		close(saved_out);
	}
	if (saved_err >= 0) {
		dup2(saved_err, STDERR_FILENO);
		close(saved_err);
	}
	return rc;
}
#endif

typedef struct {
	const char *prog;
	int display_no;
} DdcProgramContext;

static int ddcProgramRead(void *ctx, int vcp, int *percent, int *maximum)
{
	DdcProgramContext *context;
	char vcp_text[8];

	(void)maximum;
	context = (DdcProgramContext *)ctx;
	snprintf(vcp_text, sizeof(vcp_text), "%02x", (unsigned int)vcp);
	return ddcRunVcp(context->prog, context->display_no, "getvcp", vcp_text, NULL, percent);
}

static int ddcProgramWrite(void *ctx, int vcp, int percent, int maximum)
{
	DdcProgramContext *context;
	char vcp_text[8];
	char value_text[16];

	(void)maximum;
	context = (DdcProgramContext *)ctx;
	snprintf(vcp_text, sizeof(vcp_text), "%02x", (unsigned int)vcp);
	snprintf(value_text, sizeof(value_text), "%d", percent);
	return ddcRunVcp(context->prog, context->display_no, "setvcp", vcp_text, value_text, NULL);
}

static int ddcApplyDisplay(const char *what, const char *verb, int step, int set_value)
{
	const char *prog_env = getenv("WMCTRLD_DDCUTIL");
	const char *prog = prog_env && prog_env[0] ? prog_env : "ddcutil";
	const char *drm_root = getenv("WMCTRLD_DRM_ROOT");

#ifdef HAVE_WMCTRLD_LIBDDCUTIL
	if (!prog_env || !prog_env[0]) {
		int rc = ddcLibApplyDisplay(what, verb, step, set_value);

		if (rc >= 0) {
			if (rc != 0)
				fprintf(stderr, "%s: display changed but OSD report failed\n", prog_name);
			return rc;
		}
	}
#endif
	const char *display_env = getenv("WMCTRLD_DDC_DISPLAY");
	const char *wanted_conn;
	char **connectors;
	int connector_count;
	int display_no;
	DdcProgramContext context;
	DdcBackend backend;
	int rc;
	int i;

	if (!drm_root || !drm_root[0])
		drm_root = "/sys/class/drm";
	connectors = listDrmConnectors(drm_root, &connector_count);
	ddcParseDisplayEnv(display_env, &display_no, &wanted_conn);
	if (wanted_conn) {
		for (i = 0; i < connector_count; i++) {
			if (strcmp(connectors[i], wanted_conn) == 0) {
				display_no = i + 1;
				break;
			}
		}
	} else if (!display_no && connector_count > 0)
		display_no = 1;

	if (display_env && display_env[0] && !display_no) {
		freeStringList(connectors, connector_count);
		return -1;
	}

	context.prog = prog;
	context.display_no = display_no;
	backend.read = ddcProgramRead;
	backend.write = ddcProgramWrite;
	backend.needs_maximum = 0;
	backend.ctx = &context;
	rc = ddcApplyViaBackend(&backend, what, verb, step, set_value);
	freeStringList(connectors, connector_count);
	if (rc == 1)
		fprintf(stderr, "%s: display changed but OSD report failed\n", prog_name);
	return rc;
}

static int applyVolume(const Operation *op)
{
	const char *prog = wpctlProgram();
	double fraction;
	double target;
	int muted;
	int ok;
	int applied;

	fraction = 0.0;
	muted = 0;
	applied = 0;
	ok = wpctlGetVolume(prog, &fraction, &muted);
	if (ok) {
		if (strcmp(op->verb, "mute") == 0) {
			ok = wpctlSetMute(prog, "1");
		} else if (strcmp(op->verb, "unmute") == 0) {
			ok = wpctlSetMute(prog, "0");
		} else if (strcmp(op->verb, "toggle") == 0) {
			ok = wpctlSetMute(prog, "toggle");
		} else {
			if (strcmp(op->verb, "set") == 0)
				target = op->set_value / 100.0;
			else if (strcmp(op->verb, "up") == 0)
				target = wmctrld_volume_step(fraction, op->step);
			else
				target = wmctrld_volume_step(fraction, -op->step);
			ok = wpctlSetVolume(prog, target);
		}
		applied = ok;
	}
	if (ok && wpctlGetVolume(prog, &fraction, &muted)) {
		if (sendAudio(wmctrld_wpctl_percent(fraction), muted, "Volume") == 0)
			return 0;
		return 1;
	}
	if (!applied && alsaApplyVolume(op->verb, op->step, op->set_value) == 0)
		return 0;
	sendAudio(-1, -1, "Volume unavailable");
	return 1;
}

static int applyBrightness(const Operation *op)
{
	const char *root = getenv("WMCTRLD_SYSFS_ROOT");
	const char *device_env = getenv("WMCTRLD_BACKLIGHT_DEVICE");
	char device[256];
	int current;
	int target;
	int actual;
	int ddc_rc;

	if (!root || !root[0])
		root = "/sys/class/backlight";
	device[0] = '\0';
	if (device_env && device_env[0]) {
		snprintf(device, sizeof(device), "%s", device_env);
	} else if (!wmctrld_backlight_pick(root, device, sizeof(device))) {
		ddc_rc = ddcApplyDisplay("brightness", op->verb, op->step, op->set_value);
		if (ddc_rc >= 0)
			return ddc_rc;
		sendDisplay(-1, -1, NULL, "Brightness unavailable");
		return 1;
	}
	if (wmctrld_backlight_read(root, device, &current) != 0) {
		sendDisplay(-1, -1, NULL, "Brightness unavailable");
		return 1;
	}
	if (strcmp(op->verb, "set") == 0)
		target = op->set_value;
	else if (strcmp(op->verb, "up") == 0)
		target = wmctrld_clamp_percent(current + op->step);
	else
		target = wmctrld_clamp_percent(current - op->step);
	if (wmctrld_backlight_write(root, device, target) != 0) {
		sendDisplay(-1, -1, NULL, "Brightness unavailable");
		return 1;
	}
	actual = target;
	if (wmctrld_backlight_read(root, device, &actual) != 0)
		actual = target;
	if (sendDisplay(actual, -1, NULL, "Brightness") == 0)
		return 0;
	return 1;
}

static int applyContrast(const Operation *op)
{
	int rc = ddcApplyDisplay("contrast", op->verb, op->step, op->set_value);

	if (rc >= 0)
		return rc;
	sendDisplay(-1, -1, NULL, "Contrast unavailable");
	return 1;
}

static const char *const display_env_names[] = {
	"WMCTRLD_SYSFS_ROOT", "WMCTRLD_BACKLIGHT_DEVICE", "WMCTRLD_DRM_ROOT",
	"WMCTRLD_DDCUTIL", "WMCTRLD_DDC_DISPLAY"
};

#define DISPLAY_ENV_COUNT (sizeof(display_env_names) / sizeof(display_env_names[0]))
#define DISPLAY_REQUEST_COUNT (4 + DISPLAY_ENV_COUNT)

static char *serviceSocketPath(void)
{
	char *wm_path;
	char *path;

	wm_path = socket_path_opt ? wstrdup(socket_path_opt) : wIPCSocketPath(NULL);
	path = wstrconcat(wm_path, ".ctrld");
	wfree(wm_path);
	return path;
}

static int setSocketTimeout(int fd, int seconds, int microseconds)
{
	struct timeval timeout;

	timeout.tv_sec = seconds;
	timeout.tv_usec = microseconds;
	if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) != 0 ||
	    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) != 0)
		return -1;
	return 0;
}

/* -1 means no service or a configuration mismatch, not a failed request. */
static int sendDisplayRequest(const Operation *op)
{
	struct sockaddr_un addr;
	const char *items[DISPLAY_REQUEST_COUNT];
	char step[16];
	char value[16];
	char *path;
	char *reply;
	uint32_t type;
	uint32_t length;
	size_t i;
	int fd;
	int rc;

	path = serviceSocketPath();
	if (strlen(path) >= sizeof(addr.sun_path)) {
		fprintf(stderr, "%s: display service socket path is too long, using direct control\n", prog_name);
		wfree(path);
		return -1;
	}
	fd = wIPCConnect(path);
	wfree(path);
	if (fd < 0) {
		if (errno == ENOENT || errno == ECONNREFUSED)
			return -1;
		fprintf(stderr, "%s: cannot connect to display service: %s\n", prog_name, strerror(errno));
		return 1;
	}
	if (setSocketTimeout(fd, 30, 0) != 0) {
		fprintf(stderr, "%s: cannot set display service timeout: %s\n", prog_name, strerror(errno));
		close(fd);
		return 1;
	}
	snprintf(step, sizeof(step), "%d", op->step);
	snprintf(value, sizeof(value), "%d", op->set_value);
	items[0] = op->group;
	items[1] = op->verb;
	items[2] = step;
	items[3] = value;
	for (i = 0; i < DISPLAY_ENV_COUNT; i++) {
		items[4 + i] = getenv(display_env_names[i]);
		if (!items[4 + i])
			items[4 + i] = "";
	}
	reply = NULL;
	rc = 1;
	if (wIPCSendStringArray(fd, WIPC_COMMAND, items, (int)DISPLAY_REQUEST_COUNT) == 0 &&
	    wIPCRecv(fd, &type, &reply, &length) == 0 &&
	    type == WIPC_COMMAND && length == 1) {
		if (reply[0] == '0')
			rc = 0;
		else if (reply[0] == '2')
			rc = -1;
		else if (reply[0] == '1')
			fprintf(stderr, "%s: display service request failed\n", prog_name);
		else
			fprintf(stderr, "%s: invalid display service reply\n", prog_name);
	} else {
		fprintf(stderr, "%s: display service request failed\n", prog_name);
	}
	if (reply)
		wfree(reply);
	close(fd);
	return rc;
}

static int serviceListen(char **path_out, int *lock_out)
{
	struct sockaddr_un addr;
	struct stat st;
	char dir[1024];
	char *path;
	char *parent;
	char *slash;
	char *lock_path;
	int lockfd;
	int fd;
	int flags;

	*path_out = NULL;
	*lock_out = -1;
	wmctrldRuntimeDir(dir, sizeof(dir));
	if (mkdir(dir, 0700) != 0 && errno != EEXIST) {
		fprintf(stderr, "%s: cannot create runtime directory: %s\n", prog_name, strerror(errno));
		return -1;
	}
	path = serviceSocketPath();
	if (strlen(path) >= sizeof(addr.sun_path)) {
		fprintf(stderr, "%s: display service socket path is too long\n", prog_name);
		wfree(path);
		return -1;
	}
	parent = wstrdup(path);
	slash = strrchr(parent, '/');
	if (slash) {
		if (slash == parent)
			slash[1] = '\0';
		else
			*slash = '\0';
	} else {
		wfree(parent);
		parent = wstrdup(".");
	}
	if (lstat(parent, &st) != 0 || !S_ISDIR(st.st_mode) ||
	    st.st_uid != getuid() || (st.st_mode & 077) != 0) {
		fprintf(stderr, "%s: display service directory must be private and owned by the user: %s\n",
			prog_name, parent);
		wfree(parent);
		wfree(path);
		return -1;
	}
	wfree(parent);
	lock_path = wstrconcat(path, ".lock");
	flags = O_RDWR | O_CREAT | O_CLOEXEC;
#ifdef O_NOFOLLOW
	flags |= O_NOFOLLOW;
#endif
	lockfd = open(lock_path, flags, 0600);
	wfree(lock_path);
	if (lockfd < 0 || fstat(lockfd, &st) != 0 || !S_ISREG(st.st_mode) ||
	    st.st_uid != getuid() || (st.st_mode & 077) != 0 ||
	    flock(lockfd, LOCK_EX | LOCK_NB) != 0) {
		fprintf(stderr, "%s: cannot acquire display service lock\n", prog_name);
		if (lockfd >= 0)
			close(lockfd);
		wfree(path);
		return -1;
	}
	if (lstat(path, &st) == 0) {
		if (!S_ISSOCK(st.st_mode) || st.st_uid != getuid() || unlink(path) != 0) {
			fprintf(stderr, "%s: cannot remove stale display service socket\n", prog_name);
			close(lockfd);
			wfree(path);
			return -1;
		}
	} else if (errno != ENOENT) {
		fprintf(stderr, "%s: cannot inspect display service socket: %s\n", prog_name, strerror(errno));
		close(lockfd);
		wfree(path);
		return -1;
	}
	fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0) {
		fprintf(stderr, "%s: cannot create display service socket: %s\n", prog_name, strerror(errno));
		close(lockfd);
		wfree(path);
		return -1;
	}
	if (fcntl(fd, F_SETFD, FD_CLOEXEC) != 0) {
		fprintf(stderr, "%s: cannot configure display service socket: %s\n", prog_name, strerror(errno));
		close(fd);
		close(lockfd);
		wfree(path);
		return -1;
	}
	memset(&addr, 0, sizeof(addr));
	addr.sun_family = AF_UNIX;
	strncpy(addr.sun_path, path, sizeof(addr.sun_path) - 1);
	if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
		fprintf(stderr, "%s: cannot bind display service socket: %s\n", prog_name, strerror(errno));
		close(fd);
		close(lockfd);
		wfree(path);
		return -1;
	}
	if (chmod(path, 0600) != 0 || listen(fd, 8) != 0) {
		fprintf(stderr, "%s: cannot start display service socket: %s\n", prog_name, strerror(errno));
		close(fd);
		unlink(path);
		close(lockfd);
		wfree(path);
		return -1;
	}
	*path_out = path;
	*lock_out = lockfd;
	return fd;
}

static int serviceRequest(int fd)
{
	WMPropList *request;
	WMPropList *item;
	const char *items[DISPLAY_REQUEST_COUNT];
	const char *env;
	char *payload;
	uint32_t type;
	uint32_t length;
	long step;
	long value;
	Operation op;
	size_t i;
	char *saved_display;
	int lockfd;
	int rc;

	if (setSocketTimeout(fd, 0, 500000) != 0) {
		fprintf(stderr, "%s: cannot set request timeout: %s\n", prog_name, strerror(errno));
		return 1;
	}
	payload = NULL;
	if (wIPCRecv(fd, &type, &payload, &length) != 0 || type != WIPC_COMMAND ||
	    length > 32768) {
		if (payload)
			wfree(payload);
		return 1;
	}
	request = WMCreatePropListFromDescription(payload);
	wfree(payload);
	if (!request || !WMIsPLArray(request) ||
	    WMGetPropListItemCount(request) != (int)DISPLAY_REQUEST_COUNT) {
		if (request)
			WMReleasePropList(request);
		return 1;
	}
	rc = 1;
	for (i = 0; i < DISPLAY_REQUEST_COUNT; i++) {
		item = WMGetFromPLArray(request, (int)i);
		if (!item || !WMIsPLString(item))
			goto done;
		items[i] = WMGetFromPLString(item);
	}
	if ((strcmp(items[0], "brightness") != 0 && strcmp(items[0], "contrast") != 0) ||
	    (strcmp(items[1], "up") != 0 && strcmp(items[1], "down") != 0 &&
	     strcmp(items[1], "set") != 0) ||
	    !wmctrld_parse_long(items[2], &step) || step < 1 || step > 100 ||
	    !wmctrld_parse_long(items[3], &value) || value < -1 || value > 100 ||
	    (strcmp(items[1], "set") == 0 ? value < 0 : value != -1))
		goto done;
	for (i = 0; i < DISPLAY_ENV_COUNT; i++) {
		if (strcmp(display_env_names[i], "WMCTRLD_DDC_DISPLAY") == 0)
			continue;
		env = getenv(display_env_names[i]);
		if (strcmp(items[4 + i], env ? env : "") != 0) {
			rc = 2;
			goto done;
		}
	}
	op.group = items[0];
	op.verb = items[1];
	op.step = (int)step;
	op.set_value = (int)value;
	saved_display = NULL;
	if (items[8][0]) {
		env = getenv("WMCTRLD_DDC_DISPLAY");
		if (env)
			saved_display = wstrdup(env);
		setenv("WMCTRLD_DDC_DISPLAY", items[8], 1);
	}
	lockfd = lockBackend("display");
	if (lockfd == -2) {
		rc = 0;
	} else if (lockfd < 0) {
		fprintf(stderr, "%s: cannot lock display backend: %s\n", prog_name, strerror(errno));
	} else {
		rc = strcmp(op.group, "brightness") == 0 ? applyBrightness(&op) : applyContrast(&op);
		unlockBackend(lockfd);
	}
	if (saved_display) {
		setenv("WMCTRLD_DDC_DISPLAY", saved_display, 1);
		wfree(saved_display);
	} else if (items[8][0]) {
		unsetenv("WMCTRLD_DDC_DISPLAY");
	}
done:
	WMReleasePropList(request);
	return rc;
}

static void serviceAccept(int listenfd)
{
	char reply;
	int fd;
	int rc;

	fd = accept(listenfd, NULL, NULL);
	if (fd < 0) {
		if (errno != EINTR)
			fprintf(stderr, "%s: display service accept failed: %s\n", prog_name, strerror(errno));
		return;
	}
	if (fcntl(fd, F_SETFD, FD_CLOEXEC) != 0) {
		fprintf(stderr, "%s: cannot configure display request socket: %s\n", prog_name, strerror(errno));
		close(fd);
		return;
	}
	rc = serviceRequest(fd);
	reply = (char)('0' + rc);
	if (wIPCSend(fd, WIPC_COMMAND, &reply, 1) != 0)
		fprintf(stderr, "%s: display service reply failed: %s\n", prog_name, strerror(errno));
	close(fd);
}

static volatile sig_atomic_t watch_stop;

static void watchSignalHandler(int signo)
{
	(void)signo;
	watch_stop = 1;
}

#ifdef HAVE_WMCTRLD_DBUS
#define MPRIS_PATH "/org/mpris/MediaPlayer2"
#define MPRIS_PLAYER_IFACE "org.mpris.MediaPlayer2.Player"
#define MPRIS_PREFIX "org.mpris.MediaPlayer2."

typedef struct {
	char *status;
	char *title;
	char *artist;
	char *album;
	char *art_url;
} MediaState;

static void freeMediaState(MediaState *state)
{
	if (state->status)
		wfree(state->status);
	if (state->title)
		wfree(state->title);
	if (state->artist)
		wfree(state->artist);
	if (state->album)
		wfree(state->album);
	if (state->art_url)
		wfree(state->art_url);
	memset(state, 0, sizeof(*state));
}

static int copyMediaState(const MediaState *src, MediaState *dst)
{
	memset(dst, 0, sizeof(*dst));
	dst->status = src->status ? wstrdup(src->status) : NULL;
	dst->title = src->title ? wstrdup(src->title) : NULL;
	dst->artist = src->artist ? wstrdup(src->artist) : NULL;
	dst->album = src->album ? wstrdup(src->album) : NULL;
	dst->art_url = src->art_url ? wstrdup(src->art_url) : NULL;
	return dst->status != NULL;
}

static int stringEqual(const char *a, const char *b)
{
	if (!a || !b)
		return a == b;
	return strcmp(a, b) == 0;
}

static int mediaStateEqual(const MediaState *a, const MediaState *b)
{
	return stringEqual(a->status, b->status) && stringEqual(a->title, b->title) &&
	       stringEqual(a->artist, b->artist) && stringEqual(a->album, b->album) &&
	       stringEqual(a->art_url, b->art_url);
}

static int reportMedia(const MediaState *state)
{
	char *art_path;
	const char *items[6];
	struct stat st;
	int rc;

	art_path = NULL;
	if (state->art_url) {
		art_path = wmctrld_file_url_to_path(state->art_url);
		if (art_path && (stat(art_path, &st) != 0 || !S_ISREG(st.st_mode) ||
				 st.st_size < 0 || st.st_size > 4 * 1024 * 1024)) {
			wfree(art_path);
			art_path = NULL;
		}
	}
	items[0] = "osd-media";
	items[1] = state->status ? state->status : "stopped";
	items[2] = state->title ? state->title : "-";
	items[3] = state->artist ? state->artist : "-";
	items[4] = state->album ? state->album : "-";
	items[5] = art_path ? art_path : "-";
	rc = sendOSD(items, 6);
	if (art_path)
		wfree(art_path);
	return rc;
}

static int dbusGetPropertyString(DBusConnection *conn, const char *dest,
				 const char *iface, const char *property, char **value)
{
	DBusMessage *call;
	DBusMessage *reply;
	DBusError error;
	DBusMessageIter iter;
	const char *text;

	*value = NULL;
	call = dbus_message_new_method_call(dest, MPRIS_PATH,
					    "org.freedesktop.DBus.Properties", "Get");
	if (!call)
		return 0;
	dbus_message_append_args(call, DBUS_TYPE_STRING, &iface,
				 DBUS_TYPE_STRING, &property, DBUS_TYPE_INVALID);
	dbus_error_init(&error);
	reply = dbus_connection_send_with_reply_and_block(conn, call, 2000, &error);
	dbus_message_unref(call);
	if (!reply) {
		dbus_error_free(&error);
		return 0;
	}
	if (dbus_message_get_type(reply) == DBUS_MESSAGE_TYPE_METHOD_RETURN &&
	    dbus_message_iter_init(reply, &iter)) {
		DBusMessageIter variant;

		if (dbus_message_iter_get_arg_type(&iter) == DBUS_TYPE_VARIANT &&
		    (dbus_message_iter_recurse(&iter, &variant),
		     dbus_message_iter_get_arg_type(&variant) == DBUS_TYPE_STRING)) {
			dbus_message_iter_get_basic(&variant, &text);
			*value = wstrdup(text);
		}
	}
	dbus_message_unref(reply);
	return *value != NULL;
}

static char *readArtistValue(DBusMessageIter *variant)
{
	DBusMessageIter array;
	char *joined;
	size_t capacity;
	size_t length;

	if (dbus_message_iter_get_arg_type(variant) != DBUS_TYPE_ARRAY)
		return NULL;
	if (dbus_message_iter_get_element_type(variant) != DBUS_TYPE_STRING)
		return NULL;
	dbus_message_iter_recurse(variant, &array);
	capacity = 64;
	length = 0;
	joined = wmalloc(capacity);
	joined[0] = '\0';
	while (dbus_message_iter_get_arg_type(&array) == DBUS_TYPE_STRING) {
		const char *name;
		size_t extra;

		dbus_message_iter_get_basic(&array, &name);
		extra = strlen(name) + (length ? 2 : 0);
		while (length + extra + 1 > capacity) {
			capacity *= 2;
			joined = wrealloc(joined, capacity);
		}
		if (length)
			strcat(joined, ", ");
		strcat(joined, name);
		length += extra;
		dbus_message_iter_next(&array);
	}
	return length ? joined : (wfree(joined), NULL);
}

static int dbusReadMetadata(DBusConnection *conn, const char *dest, MediaState *state)
{
	DBusMessage *call;
	DBusMessage *reply;
	DBusError error;
	DBusMessageIter iter;
	const char *iface = MPRIS_PLAYER_IFACE;
	const char *property = "Metadata";

	call = dbus_message_new_method_call(dest, MPRIS_PATH,
					    "org.freedesktop.DBus.Properties", "Get");
	if (!call)
		return 0;
	dbus_message_append_args(call, DBUS_TYPE_STRING, &iface,
				 DBUS_TYPE_STRING, &property, DBUS_TYPE_INVALID);
	dbus_error_init(&error);
	reply = dbus_connection_send_with_reply_and_block(conn, call, 2000, &error);
	dbus_message_unref(call);
	if (!reply) {
		dbus_error_free(&error);
		return 0;
	}
	if (dbus_message_get_type(reply) == DBUS_MESSAGE_TYPE_METHOD_RETURN &&
	    dbus_message_iter_init(reply, &iter) &&
	    dbus_message_iter_get_arg_type(&iter) == DBUS_TYPE_VARIANT) {
		DBusMessageIter dict;

		dbus_message_iter_recurse(&iter, &dict);
		if (dbus_message_iter_get_arg_type(&dict) == DBUS_TYPE_ARRAY &&
		    dbus_message_iter_get_element_type(&dict) == DBUS_TYPE_DICT_ENTRY) {
			DBusMessageIter array;

			dbus_message_iter_recurse(&dict, &array);
			while (dbus_message_iter_get_arg_type(&array) == DBUS_TYPE_DICT_ENTRY) {
				DBusMessageIter entry;
				DBusMessageIter value;
				const char *key;

				dbus_message_iter_recurse(&array, &entry);
				dbus_message_iter_get_basic(&entry, &key);
				dbus_message_iter_next(&entry);
				dbus_message_iter_recurse(&entry, &value);
				if (strcmp(key, "xesam:title") == 0 &&
				    dbus_message_iter_get_arg_type(&value) == DBUS_TYPE_STRING) {
					const char *text;

					dbus_message_iter_get_basic(&value, &text);
					wfree(state->title);
					state->title = wstrdup(text);
				} else if (strcmp(key, "xesam:album") == 0 &&
					   dbus_message_iter_get_arg_type(&value) == DBUS_TYPE_STRING) {
					const char *text;

					dbus_message_iter_get_basic(&value, &text);
					wfree(state->album);
					state->album = wstrdup(text);
				} else if (strcmp(key, "xesam:artist") == 0) {
					wfree(state->artist);
					state->artist = readArtistValue(&value);
				} else if (strcmp(key, "mpris:artUrl") == 0 &&
					   dbus_message_iter_get_arg_type(&value) == DBUS_TYPE_STRING) {
					const char *text;

					dbus_message_iter_get_basic(&value, &text);
					wfree(state->art_url);
					state->art_url = wstrdup(text);
				}
				dbus_message_iter_next(&array);
			}
		}
	}
	dbus_message_unref(reply);
	return 1;
}

static int dbusReadPlayer(DBusConnection *conn, const char *dest, MediaState *state)
{
	memset(state, 0, sizeof(*state));
	if (!dbusGetPropertyString(conn, dest, MPRIS_PLAYER_IFACE, "PlaybackStatus",
				   &state->status))
		return 0;
	dbusReadMetadata(conn, dest, state);
	return 1;
}

static int cmpStringPtr(const void *a, const void *b)
{
	const char *const *sa = (const char *const *)a;
	const char *const *sb = (const char *const *)b;

	return strcmp(*sa, *sb);
}

static int listPlayers(DBusConnection *conn, char ***names_out, int *count_out)
{
	DBusMessage *call;
	DBusMessage *reply;
	DBusError error;
	DBusMessageIter iter;
	DBusMessageIter array;
	char **names;
	int count;
	int capacity;
	const char *dest = "org.freedesktop.DBus";
	const char *path = "/org/freedesktop/DBus";

	*names_out = NULL;
	*count_out = 0;
	call = dbus_message_new_method_call(dest, path, dest, "ListNames");
	if (!call)
		return 0;
	dbus_error_init(&error);
	reply = dbus_connection_send_with_reply_and_block(conn, call, 2000, &error);
	dbus_message_unref(call);
	if (!reply) {
		dbus_error_free(&error);
		return 0;
	}
	names = NULL;
	count = 0;
	capacity = 0;
	if (dbus_message_get_type(reply) == DBUS_MESSAGE_TYPE_METHOD_RETURN &&
	    dbus_message_iter_init(reply, &iter)) {
		dbus_message_iter_recurse(&iter, &array);
		while (dbus_message_iter_get_arg_type(&array) == DBUS_TYPE_STRING) {
			const char *name;

			dbus_message_iter_get_basic(&array, &name);
			if (strncmp(name, MPRIS_PREFIX, strlen(MPRIS_PREFIX)) == 0) {
				if (count == capacity) {
					capacity = capacity ? capacity * 2 : 8;
					names = wrealloc(names, (size_t)capacity * sizeof(*names));
				}
				names[count++] = wstrdup(name);
			}
			dbus_message_iter_next(&array);
		}
	}
	dbus_message_unref(reply);
	if (count > 1)
		qsort(names, (size_t)count, sizeof(*names), cmpStringPtr);
	*names_out = names;
	*count_out = count;
	return count > 0;
}

static void freePlayerNames(char **names, int count)
{
	int i;

	for (i = 0; i < count; i++)
		wfree(names[i]);
	if (names)
		wfree(names);
}

static const char *selectPlayer(DBusConnection *conn, char **names, int count)
{
	const char *fallback;
	const char *paused;
	int i;

	fallback = names[0];
	paused = NULL;
	for (i = 0; i < count; i++) {
		char *status;

		if (!dbusGetPropertyString(conn, names[i], MPRIS_PLAYER_IFACE,
					   "PlaybackStatus", &status))
			continue;
		if (strcmp(status, "Playing") == 0) {
			wfree(status);
			return names[i];
		}
		if (strcmp(status, "Paused") == 0 && !paused)
			paused = names[i];
		wfree(status);
	}
	return paused ? paused : fallback;
}

static int callTransport(DBusConnection *conn, const char *dest, const char *method)
{
	DBusMessage *call;
	DBusMessage *reply;
	DBusError error;
	int ok;

	call = dbus_message_new_method_call(dest, MPRIS_PATH, MPRIS_PLAYER_IFACE, method);
	if (!call)
		return 0;
	dbus_error_init(&error);
	reply = dbus_connection_send_with_reply_and_block(conn, call, 2000, &error);
	dbus_message_unref(call);
	if (!reply) {
		dbus_error_free(&error);
		return 0;
	}
	ok = dbus_message_get_type(reply) == DBUS_MESSAGE_TYPE_METHOD_RETURN;
	dbus_message_unref(reply);
	return ok;
}

static DBusConnection *openSessionBus(void)
{
	DBusError error;
	DBusConnection *conn;

	dbus_error_init(&error);
	conn = dbus_bus_get(DBUS_BUS_SESSION, &error);
	if (!conn)
		dbus_error_free(&error);
	return conn;
}

static int runMediaCommand(const Operation *op)
{
	DBusConnection *conn;
	char **names;
	int count;
	const char *dest;
	MediaState before;
	MediaState current;
	const char *method;
	int rc;

	conn = openSessionBus();
	if (!conn) {
		fprintf(stderr, "%s: no session bus for media control\n", prog_name);
		return 1;
	}
	names = NULL;
	count = 0;
	if (!listPlayers(conn, &names, &count) || count == 0) {
		if (names)
			freePlayerNames(names, count);
		fprintf(stderr, "%s: no media player found\n", prog_name);
		return 1;
	}
	dest = selectPlayer(conn, names, count);
	memset(&before, 0, sizeof(before));
	memset(&current, 0, sizeof(current));
	if (!dbusReadPlayer(conn, dest, &before)) {
		freePlayerNames(names, count);
		fprintf(stderr, "%s: media player did not answer\n", prog_name);
		return 1;
	}
	copyMediaState(&before, &current);

	method = NULL;
	if (strcmp(op->verb, "play-pause") == 0)
		method = "PlayPause";
	else if (strcmp(op->verb, "play") == 0)
		method = "Play";
	else if (strcmp(op->verb, "pause") == 0)
		method = "Pause";
	else if (strcmp(op->verb, "stop") == 0)
		method = "Stop";
	else if (strcmp(op->verb, "next") == 0)
		method = "Next";
	else if (strcmp(op->verb, "prev") == 0)
		method = "Previous";

	if (method) {
		uint64_t deadline;

		if (!callTransport(conn, dest, method)) {
			fprintf(stderr, "%s: media %s call failed\n", prog_name, op->verb);
			freeMediaState(&before);
			freeMediaState(&current);
			freePlayerNames(names, count);
			return 1;
		}
		deadline = monotonicMs() + 250;
		while (monotonicMs() < deadline) {
			struct timespec pause_ts;

			pause_ts.tv_sec = 0;
			pause_ts.tv_nsec = 25 * 1000 * 1000;
			nanosleep(&pause_ts, NULL);
			freeMediaState(&current);
			if (!dbusReadPlayer(conn, dest, &current))
				break;
			if (!mediaStateEqual(&before, &current))
				break;
		}
		if (current.status) {
			freeMediaState(&before);
			copyMediaState(&current, &before);
		}
	}

	rc = reportMedia(&before) == 0 ? 0 : 1;
	freeMediaState(&before);
	freeMediaState(&current);
	freePlayerNames(names, count);
	return rc;
}

static int runMediaWatch(int listenfd)
{
	DBusConnection *conn;
	DBusError error;
	struct pollfd fds[2];
	MediaState last;
	MediaState current;
	char *recent;
	int have_state;
	int pending;
	int dbusfd;
	int ready;
	uint64_t last_send_ms;

	conn = no_media_watch ? NULL : openSessionBus();
	if (!conn) {
		if (!no_media_watch)
			fprintf(stderr, "%s: media updates unavailable without a session bus\n", prog_name);
	} else {
		dbus_connection_set_exit_on_disconnect(conn, FALSE);
		dbus_error_init(&error);
		dbus_bus_add_match(conn,
				   "type='signal',interface='org.freedesktop.DBus.Properties',"
				   "member='PropertiesChanged',path='/org/mpris/MediaPlayer2'",
				   &error);
		if (dbus_error_is_set(&error))
			fprintf(stderr, "%s: cannot watch media properties: %s\n", prog_name, error.message);
		dbus_error_free(&error);
		dbus_error_init(&error);
		dbus_bus_add_match(conn,
				   "type='signal',interface='org.freedesktop.DBus',"
				   "member='NameOwnerChanged'",
				   &error);
		if (dbus_error_is_set(&error))
			fprintf(stderr, "%s: cannot watch media players: %s\n", prog_name, error.message);
		dbus_error_free(&error);
	}

	memset(&last, 0, sizeof(last));
	memset(&current, 0, sizeof(current));
	recent = NULL;
	have_state = 0;
	pending = 0;
	last_send_ms = 0;

	while (!watch_stop) {
		DBusMessage *message;

		fds[0].fd = listenfd;
		fds[0].events = POLLIN;
		dbusfd = -1;
		if (conn)
			dbus_connection_get_unix_fd(conn, &dbusfd);
		fds[1].fd = dbusfd;
		fds[1].events = POLLIN;
		ready = poll(fds, 2, conn ? 100 : -1);
		if (ready < 0) {
			if (errno == EINTR)
				continue;
			fprintf(stderr, "%s: service poll failed: %s\n", prog_name, strerror(errno));
			break;
		}
		if (fds[0].revents & POLLIN)
			serviceAccept(listenfd);
		if (!conn)
			continue;
		if (!dbus_connection_read_write(conn, 0)) {
			fprintf(stderr, "%s: session bus disconnected, media updates stopped\n", prog_name);
			dbus_connection_unref(conn);
			conn = NULL;
			continue;
		}
		while (dbus_connection_get_dispatch_status(conn) == DBUS_DISPATCH_DATA_REMAINS) {
			if (!dbus_connection_dispatch(conn))
				break;
		}
		while ((message = dbus_connection_pop_message(conn)) != NULL) {
			if (dbus_message_is_signal(message, "org.freedesktop.DBus.Properties",
						   "PropertiesChanged")) {
				const char *sender = dbus_message_get_sender(message);

				if (sender) {
					if (recent)
						wfree(recent);
					recent = wstrdup(sender);
				}
			}
			dbus_message_unref(message);
		}

		{
			const char *dest;
			char **names;
			int count;
			int read_ok;
			uint64_t now;

			names = NULL;
			count = 0;
			dest = recent;
			if (!dest) {
				if (listPlayers(conn, &names, &count) && count > 0)
					dest = selectPlayer(conn, names, count);
			}
			freeMediaState(&current);
			read_ok = dest && dbusReadPlayer(conn, dest, &current);
			if (names)
				freePlayerNames(names, count);
			now = monotonicMs();
			if (!read_ok) {
				if (recent) {
					wfree(recent);
					recent = NULL;
				}
				if (have_state) {
					const char *hide_items[2];

					hide_items[0] = "osd-hide";
					hide_items[1] = "media";
					sendOSD(hide_items, 2);
					freeMediaState(&last);
					have_state = 0;
					pending = 0;
				}
				continue;
			}
			if (!have_state || !mediaStateEqual(&last, &current))
				pending = 1;
			if (pending && (last_send_ms == 0 || now - last_send_ms >= 500)) {
				if (reportMedia(&current) == 0) {
					freeMediaState(&last);
					copyMediaState(&current, &last);
					have_state = 1;
					pending = 0;
					last_send_ms = now;
				}
			}
		}
	}

	freeMediaState(&last);
	freeMediaState(&current);
	if (recent)
		wfree(recent);
	if (conn)
		dbus_connection_unref(conn);
	return watch_stop ? 0 : 1;
}
#else
static int runMediaCommand(const Operation *op)
{
	(void)op;
	fprintf(stderr, "%s: media support needs the dbus-1 backend\n", prog_name);
	return 1;
}

static int runMediaWatch(int listenfd)
{
	struct pollfd pfd;
	int ready;

	pfd.fd = listenfd;
	pfd.events = POLLIN;
	while (!watch_stop) {
		ready = poll(&pfd, 1, -1);
		if (ready < 0) {
			if (errno == EINTR)
				continue;
			fprintf(stderr, "%s: service poll failed: %s\n", prog_name, strerror(errno));
			return 1;
		}
		if (pfd.revents & POLLIN)
			serviceAccept(listenfd);
	}
	return 0;
}
#endif

static int runService(void)
{
	struct sigaction action;
#ifdef HAVE_WMCTRLD_LIBDDCUTIL
	const char *drm_root;
	const char *ddc_program;
	char **connectors;
	int connector_count;
#endif
	char *path;
	int lockfd;
	int listenfd;
	int rc;

	listenfd = serviceListen(&path, &lockfd);
	if (listenfd < 0)
		return 1;
	memset(&action, 0, sizeof(action));
	action.sa_handler = watchSignalHandler;
	sigemptyset(&action.sa_mask);
	sigaction(SIGTERM, &action, NULL);
	sigaction(SIGINT, &action, NULL);
	persistent_service = 1;
#ifdef HAVE_WMCTRLD_LIBDDCUTIL
	ddc_program = getenv("WMCTRLD_DDCUTIL");
	if (!ddc_program || !ddc_program[0]) {
		if (ddcLibInit() != 0) {
			fprintf(stderr, "%s: cannot initialize libddcutil\n", prog_name);
		} else {
			drm_root = getenv("WMCTRLD_DRM_ROOT");
			if (!drm_root || !drm_root[0])
				drm_root = "/sys/class/drm";
			connectors = listDrmConnectors(drm_root, &connector_count);
			ddcLibUpdateConnectors(drm_root, connectors, connector_count);
			freeStringList(connectors, connector_count);
		}
	}
#endif
	rc = runMediaWatch(listenfd);
	close(listenfd);
	if (unlink(path) != 0 && errno != ENOENT)
		fprintf(stderr, "%s: cannot remove display service socket: %s\n", prog_name, strerror(errno));
	close(lockfd);
	wfree(path);
	return rc;
}

static int parsePercentArg(const char *text, int *value)
{
	long parsed;

	if (!wmctrld_parse_long(text, &parsed) || parsed < 0 || parsed > 100)
		return 0;
	*value = (int)parsed;
	return 1;
}

static int parseOperation(int argc, char **argv, Operation *op)
{
	int is_set;
	int had_step;
	int i;

	had_step = 0;
	op->step = 5;
	op->set_value = -1;
	op->group = argv[0];
	op->verb = argv[1];
	is_set = strcmp(op->verb, "set") == 0;

	for (i = 2; i < argc; i++) {
		if (strcmp(argv[i], "--step") == 0) {
			long step;

			if (is_set || i + 1 >= argc ||
			    !wmctrld_parse_long(argv[++i], &step) || step < 1 || step > 100)
				return 0;
			op->step = (int)step;
			had_step = 1;
		} else if (strncmp(argv[i], "--step=", 7) == 0) {
			long step;

			if (is_set ||
			    !wmctrld_parse_long(argv[i] + 7, &step) || step < 1 || step > 100)
				return 0;
			op->step = (int)step;
			had_step = 1;
		} else if (argv[i][0] != '-') {
			int value;

			if (!is_set || op->set_value >= 0 || !parsePercentArg(argv[i], &value))
				return 0;
			op->set_value = value;
		} else {
			return 0;
		}
	}
	if (is_set && op->set_value < 0)
		return 0;

	if (strcmp(op->group, "brightness") == 0 || strcmp(op->group, "contrast") == 0) {
		return strcmp(op->verb, "up") == 0 || strcmp(op->verb, "down") == 0 ||
		       strcmp(op->verb, "set") == 0;
	}
	if (strcmp(op->group, "volume") == 0) {
		if (strcmp(op->verb, "up") == 0 || strcmp(op->verb, "down") == 0)
			return op->set_value < 0;
		if (strcmp(op->verb, "set") == 0)
			return 1;
		return !had_step && (strcmp(op->verb, "mute") == 0 ||
				    strcmp(op->verb, "unmute") == 0 ||
				    strcmp(op->verb, "toggle") == 0);
	}
	if (strcmp(op->group, "media") == 0) {
		if (op->set_value >= 0 || had_step)
			return 0;
		return strcmp(op->verb, "play-pause") == 0 || strcmp(op->verb, "play") == 0 ||
		       strcmp(op->verb, "pause") == 0 || strcmp(op->verb, "stop") == 0 ||
		       strcmp(op->verb, "next") == 0 || strcmp(op->verb, "prev") == 0 ||
		       strcmp(op->verb, "status") == 0;
	}
	return 0;
}

int main(int argc, char **argv)
{
	enum { OPT_NO_MEDIA_WATCH = 256 };

	static const struct option long_options[] = {
		{ "help", no_argument, NULL, 'h' },
		{ "no-media-watch", no_argument, NULL, OPT_NO_MEDIA_WATCH },
		{ NULL, 0, NULL, 0 }
	};
	Operation op;
	int opt;
	int lockfd;
	int rc;

	prog_name = argv[0];
	signal(SIGPIPE, SIG_IGN);

	while ((opt = getopt_long(argc, argv, "+hs:", long_options, NULL)) != -1) {
		switch (opt) {
		case 'h':
			usage(stdout);
			return 0;
		case 's':
			socket_path_opt = optarg;
			break;
		case OPT_NO_MEDIA_WATCH:
			no_media_watch = 1;
			break;
		default:
			usage(stderr);
			return 1;
		}
	}
	argc -= optind;
	argv += optind;
	if (argc == 0)
		return runService();
	if (no_media_watch || argc < 2 || !parseOperation(argc, argv, &op)) {
		usage(stderr);
		return 1;
	}

	if (strcmp(op.group, "media") == 0) {
		lockfd = lockBackend("media");
		if (lockfd == -2)
			return 0;
		if (lockfd < 0) {
			fprintf(stderr, "%s: cannot lock media backend: %s\n", prog_name, strerror(errno));
			return 1;
		}
		rc = runMediaCommand(&op);
		unlockBackend(lockfd);
		return rc;
	}

	if (strcmp(op.group, "brightness") == 0 || strcmp(op.group, "contrast") == 0) {
		rc = sendDisplayRequest(&op);
		if (rc >= 0)
			return rc;
	}
	lockfd = lockBackend(strcmp(op.group, "volume") == 0 ? "audio" : "display");
	if (lockfd == -2)
		return 0;
	if (lockfd < 0) {
		fprintf(stderr, "%s: cannot lock backend: %s\n", prog_name, strerror(errno));
		return 1;
	}
	if (strcmp(op.group, "volume") == 0)
		rc = applyVolume(&op);
	else if (strcmp(op.group, "brightness") == 0)
		rc = applyBrightness(&op);
	else
		rc = applyContrast(&op);
	unlockBackend(lockfd);
	return rc;
}
