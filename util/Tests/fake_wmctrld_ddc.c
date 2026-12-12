/*
 *  fake_wmctrld_ddc.c - libddcutil test double for wmctrld-service.py.
 *  Fakes two DDC displays and logs opens, reads and writes to the
 *  file named by FAKE_DDC_LOG.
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

#include <ddcutil_c_api.h>
#include <ddcutil_status_codes.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int display_ref;
static int display_ref2;
static int brightness = 50;
static int contrast = 40;

static void record(const char *event, int code, int value)
{
	const char *path = getenv("FAKE_DDC_LOG");
	FILE *fp;

	if (!path)
		return;
	fp = fopen(path, "a");
	if (!fp)
		return;
	fprintf(fp, "%s %ld %d %d\n", event, (long)getpid(), code, value);
	fclose(fp);
}

DDCA_Output_Level ddca_set_output_level(DDCA_Output_Level level)
{
	return level;
}

DDCA_Status ddca_init(const char *options, DDCA_Syslog_Level syslog, DDCA_Init_Options flags)
{
	struct timespec delay = { 0, 800000000 };

	(void)options;
	(void)syslog;
	(void)flags;
	record("init", 0, 0);
	nanosleep(&delay, NULL);
	record("ready", 0, 0);
	return DDCRC_OK;
}

DDCA_Status ddca_redetect_displays(void)
{
	const char *fail = getenv("FAKE_DDC_FAIL");

	record("redetect", 0, 0);
	if (fail)
		unlink(fail);
	return DDCRC_OK;
}

DDCA_Status ddca_get_display_refs(bool include_invalid, DDCA_Display_Ref **refs)
{
	(void)include_invalid;
	*refs = calloc(3, sizeof(**refs));
	if (!*refs)
		return DDCRC_INTERNAL_ERROR;
	(*refs)[0] = &display_ref;
	(*refs)[1] = &display_ref2;
	return DDCRC_OK;
}

DDCA_Status ddca_get_display_info2(DDCA_Display_Ref ref, DDCA_Display_Info2 **info)
{
	(void)ref;
	*info = calloc(1, sizeof(**info));
	if (!*info)
		return DDCRC_INTERNAL_ERROR;
	if (ref == &display_ref2) {
		(*info)->dispno = 2;
		strcpy((*info)->drm_card_connector, "card0-DP-2");
	} else {
		(*info)->dispno = 1;
		strcpy((*info)->drm_card_connector, "card0-DP-1");
	}
	return DDCRC_OK;
}

void ddca_free_display_info2(DDCA_Display_Info2 *info)
{
	free(info);
}

DDCA_Status ddca_open_display2(DDCA_Display_Ref ref, bool wait, DDCA_Display_Handle *handle)
{
	const char *fail = getenv("FAKE_DDC_FAIL");

	(void)wait;
	if (fail && access(fail, F_OK) == 0)
		return DDCRC_INTERNAL_ERROR;
	record("open", ref == &display_ref2 ? 2 : 1, 0);
	*handle = ref;
	return DDCRC_OK;
}

DDCA_Status ddca_close_display(DDCA_Display_Handle handle)
{
	(void)handle;
	return DDCRC_OK;
}

DDCA_Status ddca_get_non_table_vcp_value(DDCA_Display_Handle handle, DDCA_Vcp_Feature_Code code,
					DDCA_Non_Table_Vcp_Value *value)
{
	int current = code == 0x12 ? contrast : brightness;

	(void)handle;
	value->mh = 0;
	value->ml = 100;
	value->sh = 0;
	value->sl = (uint8_t)current;
	record("read", code, current);
	return DDCRC_OK;
}

DDCA_Status ddca_set_non_table_vcp_value(DDCA_Display_Handle handle, DDCA_Vcp_Feature_Code code,
					uint8_t hi, uint8_t lo)
{
	int value = (hi << 8) | lo;

	(void)handle;
	if (code == 0x12)
		contrast = value;
	else
		brightness = value;
	record("set", code, value);
	return DDCRC_OK;
}
