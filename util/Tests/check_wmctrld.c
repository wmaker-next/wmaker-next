/*
 *  check_wmctrld.c - tests for the pure wmctrld core helpers with a
 *  fake sysfs backlight tree. No root, i2c, wpctl or PipeWire needed.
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

#include "wconfig.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "wmctrld_core.h"

#include "check_common.h"

static int writeTextFile(const char *path, const char *text)
{
	FILE *fp = fopen(path, "w");

	if (!fp)
		return 0;
	fputs(text, fp);
	return fclose(fp) == 0;
}

static int readTextFile(const char *path, char *buf, size_t size)
{
	FILE *fp = fopen(path, "r");
	size_t len;

	if (!fp)
		return 0;
	len = fread(buf, 1, size - 1, fp);
	buf[len] = '\0';
	fclose(fp);
	return 1;
}

static int makeDevice(const char *root, const char *name, const char *max_value,
		      const char *brightness)
{
	char path[1024];

	snprintf(path, sizeof(path), "%s/%s", root, name);
	if (mkdir(path, 0755) != 0)
		return 0;
	snprintf(path, sizeof(path), "%s/%s/max_brightness", root, name);
	if (!writeTextFile(path, max_value))
		return 0;
	snprintf(path, sizeof(path), "%s/%s/brightness", root, name);
	return writeTextFile(path, brightness);
}

static void test_parse_long(void)
{
	long value;

	CHECK(wmctrld_parse_long("42", &value) && value == 42);
	CHECK(wmctrld_parse_long("-7", &value) && value == -7);
	CHECK(!wmctrld_parse_long("", &value));
	CHECK(!wmctrld_parse_long("4x", &value));
	CHECK(!wmctrld_parse_long("99999999999999999999", &value));
	CHECK(wmctrld_clamp_percent(-3) == 0);
	CHECK(wmctrld_clamp_percent(55) == 55);
	CHECK(wmctrld_clamp_percent(101) == 100);
}

static void test_backlight(void)
{
	char root[] = "/tmp/wmctrld-test-XXXXXX";
	char device[256];
	char path[1024];
	char buf[64];
	int percent;

	CHECK(mkdtemp(root) != NULL);
	CHECK(makeDevice(root, "a-device", "0\n", "0\n"));
	CHECK(makeDevice(root, "b-device", "255\n", "128\n"));
	CHECK(makeDevice(root, "c-device", "100\n", "50\n"));

	CHECK(wmctrld_backlight_pick(root, device, sizeof(device)));
	CHECK_STR(device, "b-device");
	CHECK(wmctrld_backlight_read(root, "b-device", &percent) == 0);
	CHECK(percent == 50);
	CHECK(wmctrld_backlight_write(root, "b-device", 100) == 0);
	snprintf(path, sizeof(path), "%s/b-device/brightness", root);
	CHECK(readTextFile(path, buf, sizeof(buf)));
	CHECK_STR(buf, "255\n");
	CHECK(wmctrld_backlight_write(root, "b-device", 0) == 0);
	CHECK(readTextFile(path, buf, sizeof(buf)));
	CHECK_STR(buf, "0\n");
	CHECK(wmctrld_backlight_read(root, "missing", &percent) != 0);

	{
		char empty[] = "/tmp/wmctrld-empty-XXXXXX";

		CHECK(mkdtemp(empty) != NULL);
		CHECK(!wmctrld_backlight_pick(empty, device, sizeof(device)));
		rmdir(empty);
	}

	snprintf(path, sizeof(path), "%s/a-device/max_brightness", root);
	unlink(path);
	snprintf(path, sizeof(path), "%s/a-device/brightness", root);
	unlink(path);
	snprintf(path, sizeof(path), "%s/a-device", root);
	rmdir(path);
	snprintf(path, sizeof(path), "%s/b-device/max_brightness", root);
	unlink(path);
	snprintf(path, sizeof(path), "%s/b-device/brightness", root);
	unlink(path);
	snprintf(path, sizeof(path), "%s/b-device", root);
	rmdir(path);
	snprintf(path, sizeof(path), "%s/c-device/max_brightness", root);
	unlink(path);
	snprintf(path, sizeof(path), "%s/c-device/brightness", root);
	unlink(path);
	snprintf(path, sizeof(path), "%s/c-device", root);
	rmdir(path);
	rmdir(root);
}

static void test_wpctl(void)
{
	double fraction;
	int muted;

	CHECK(wmctrld_parse_wpctl("Volume: 0.42", &fraction, &muted));
	CHECK(fabs(fraction - 0.42) < 1e-9);
	CHECK(muted == 0);
	CHECK(wmctrld_wpctl_percent(fraction) == 42);
	CHECK(wmctrld_parse_wpctl("Volume: 1.00 [MUTED]", &fraction, &muted));
	CHECK(muted == 1);
	CHECK(wmctrld_wpctl_percent(fraction) == 100);
	CHECK(wmctrld_parse_wpctl("Volume: 1.25", &fraction, &muted));
	CHECK(wmctrld_wpctl_percent(fraction) == 100);
	CHECK(!wmctrld_parse_wpctl("nothing here", &fraction, &muted));
	CHECK(fabs(wmctrld_volume_step(0.42, 5) - 0.47) < 1e-9);
	CHECK(fabs(wmctrld_volume_step(0.99, 5) - 1.0) < 1e-9);
	CHECK(fabs(wmctrld_volume_step(0.03, -5) - 0.0) < 1e-9);
}

static void test_file_url(void)
{
	char *path;

	path = wmctrld_file_url_to_path("file:///tmp/a%20b.png");
	CHECK(path && strcmp(path, "/tmp/a b.png") == 0);
	free(path);
	path = wmctrld_file_url_to_path("file://localhost/tmp/x.png");
	CHECK(path && strcmp(path, "/tmp/x.png") == 0);
	free(path);
	CHECK(wmctrld_file_url_to_path("https://example.com/x.png") == NULL);
	CHECK(wmctrld_file_url_to_path("file://evil.example/tmp/x.png") == NULL);
	CHECK(wmctrld_file_url_to_path("file:///tmp/%zz.png") == NULL);
	CHECK(wmctrld_file_url_to_path("/tmp/plain.png") == NULL);
}

static void test_ddcutil_parse(void)
{
	int percent;

	CHECK(wmctrld_parse_ddcutil_vcp("VCP 10 C [70 / 100]\n", 0x10, &percent));
	CHECK(percent == 70);
	CHECK(wmctrld_parse_ddcutil_vcp("VCP 12 C [30 / 100]\n", 0x12, &percent));
	CHECK(percent == 30);
	CHECK(!wmctrld_parse_ddcutil_vcp("VCP 12 C [30 / 100]\n", 0x10, &percent));
	CHECK(!wmctrld_parse_ddcutil_vcp("no vcp here\n", 0x10, &percent));
}

int main(void)
{
	test_parse_long();
	test_backlight();
	test_wpctl();
	test_file_url();
	test_ddcutil_parse();
	return check_report("check_wmctrld");
}
