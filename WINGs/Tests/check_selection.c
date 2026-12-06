/*
 *  WindowMaker headless unit tests for the selection format-32 repack
 *  core (W_XSelectionFormat32Repack) extracted from selection.c's
 *  writeSelection: a format-32 WMData is a long[] on LP64 and the wire
 *  wants one uint32 per item.  A producer that hands the property
 *  writer a uint32-sized array (the TARGETS bug class) halves the item
 *  count on LP64, which these tests pin.
 *
 *  Never opens a Display or a connection.
 *
 *  Copyright (c) 2026 Window Maker Team
 *
 *  This library is free software; you can redistribute it and/or
 *  modify it under the terms of the GNU Library General Public
 *  License as published by the Free Software Foundation; either
 *  version 2 of the License, or (at your option) any later version.
 *
 *  This library is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 *  Library General Public License for more details.
 *
 *  You should have received a copy of the GNU Library General Public
 *  License along with this library; if not, see <https://www.gnu.org/licenses/>.
 */

#include "wconfig.h"
#include <stdbool.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <xcb/xproto.h>

#include <WINGs/WUtil.h>
#include <WINGs/WINGsP.h>

static int failures;

static void check(const char *what, bool ok)
{
	printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
	if (!ok)
		failures++;
}

/* the TARGETS shape every format-32 producer must build: long-sized
 * items so writeSelection's sizeof(long) sizing sees the full list */
static void test_long_sized_targets(void)
{
	unsigned long atoms[4] = { 71, 83, 130, 1 };
	uint32_t *wire;
	size_t n;

	n = W_XSelectionFormat32Repack((const unsigned char *)atoms,
				       sizeof(atoms), &wire);
	check("four long-sized items survive the repack", n == 4);
	check("item 0 narrowed exactly", n == 4 && wire && wire[0] == 71);
	check("item 1 narrowed exactly", n == 4 && wire && wire[1] == 83);
	check("item 2 narrowed exactly", n == 4 && wire && wire[2] == 130);
	check("item 3 narrowed exactly", n == 4 && wire && wire[3] == 1);
	wfree(wire);
}

/* what the TARGETS bug class produces: a uint32-sized array half the
 * expected byte length, the repack sees two items and the wire loses
 * STRING and COMPOUND_TEXT — the test pins that this must fail loudly
 * at the item count, never silently pass with shifted atoms */
static void test_underlong_producer_detected(void)
{
	uint32_t atoms[4] = { 71, 83, 130, 1 };
	uint32_t *wire;
	size_t n;

	n = W_XSelectionFormat32Repack((const unsigned char *)atoms,
				       sizeof(atoms), &wire);
	check("a uint32-sized producer halves the item count (4 bytes each -> 2 items)", n == 2);
	check("each surviving item is two merged atoms (the shifted-list symptom)",
	      n == 2 && wire && wire[0] == 71UL && wire[1] == 130UL);
	wfree(wire);
}

/* high atoms: the long carries the full 32 bits, values above the
 * signed range must not sign-extend through the narrowing cast */
static void test_high_atom_values(void)
{
	unsigned long atoms[2] = { 0xFFFFFF80UL, 0x7FFFFFFFUL };
	uint32_t *wire;
	size_t n;

	n = W_XSelectionFormat32Repack((const unsigned char *)atoms,
				       sizeof(atoms), &wire);
	check("two high-value items survive", n == 2);
	check("0xFFFFFF80 survives the narrowing", n == 2 && wire &&
	      wire[0] == 0xFFFFFF80U);
	check("0x7FFFFFFF survives the narrowing", n == 2 && wire &&
	      wire[1] == 0x7FFFFFFFU);
	wfree(wire);
}

/* a trailing partial long is truncated, matching the byte-length-aware
 * sizing contract (4 bytes cannot make an item) */
static void test_partial_trailing_long(void)
{
	unsigned long atoms[2] = { 5, 6 };
	uint32_t *wire;
	size_t n;

	n = W_XSelectionFormat32Repack((const unsigned char *)atoms,
				       sizeof(atoms) - 4, &wire);
	check("four leftover bytes make no item", n == 1);
	check("the whole item survives", n == 1 && wire && wire[0] == 5);
	wfree(wire);
}

/* nothing to send: zero items, *out stays NULL */
static void test_empty_payload(void)
{
	uint32_t *wire = (uint32_t *) 0x1;

	check("a four-byte payload makes no item",
	      W_XSelectionFormat32Repack((const unsigned char *)"abcd", 4, &wire) == 0);
	check("*out is NULL when there is nothing to send", wire == NULL);
	wire = (uint32_t *) 0x1;
	check("a zero-byte payload makes no item",
	      W_XSelectionFormat32Repack((const unsigned char *)"", 0, &wire) == 0);
	check("*out is NULL for the empty payload", wire == NULL);
}

/* the WMData round trip: the way producers actually build the payload
 * (WMCreateDataWithBytes over a long array + WMSetDataFormat(32)),
 * the byte length must be a whole number of longs */
static void test_wmdata_contract(void)
{
	WMData *data;
	unsigned long atoms[2] = { XCB_ATOM_STRING, XCB_ATOM_ATOM };
	uint32_t *wire;
	size_t n;

	data = WMCreateDataWithBytes(atoms, sizeof(atoms));
	WMSetDataFormat(data, 32);
	check("the long-sized WMData byte length is a whole number of longs",
	      WMGetDataLength(data) % sizeof(long) == 0);
	n = W_XSelectionFormat32Repack(WMDataBytes(data), WMGetDataLength(data), &wire);
	check("the WMData-shaped payload repacks to two items", n == 2);
	check("the atoms ride through in order", n == 2 && wire &&
	      wire[0] == XCB_ATOM_STRING && wire[1] == XCB_ATOM_ATOM);
	wfree(wire);
	WMReleaseData(data);
}

/* an unterminated payload, the shape of a raw application/X-color drop:
 * the copy must see exactly the bytes given, then stop */
static void test_unterminated_payload(void)
{
	const unsigned char raw[] = { 'r', 'g', 'b', ':', 'f', 'f', '/', '0', '0', '/', '0', '0' };
	/* deliberately not NUL-terminated */
	unsigned char *buf = wmalloc(sizeof(raw));
	WMData *data;
	char *s;

	memcpy(buf, raw, sizeof(raw));
	data = WMCreateDataWithBytesNoCopy(buf, sizeof(raw), wfree);
	s = W_StringFromData(data);
	check("unterminated payload yields a copy", s != NULL);
	check("copy is byte-identical and NUL-terminated",
	      s != NULL && memcmp(s, raw, sizeof(raw)) == 0 && s[sizeof(raw)] == '\0');
	wfree(s);
	WMReleaseData(data);
}

/* embedded NULs in the payload: the copy keeps them, the string API
 * consumers see a truncated but in-bounds name */
static void test_embedded_nul(void)
{
	const unsigned char raw[] = { 'r', 'g', 'b', '\0', 'x', 'x' };
	WMData *data;
	char *s;

	data = WMCreateDataWithBytes(raw, sizeof(raw));
	s = W_StringFromData(data);
	check("embedded NUL payload yields a copy", s != NULL);
	check("copy length keeps the whole payload",
	      s != NULL && memcmp(s, raw, sizeof(raw)) == 0 && s[sizeof(raw)] == '\0');
	wfree(s);
	WMReleaseData(data);
}

static void test_empty_payload_data(void)
{
	WMData *data;
	WMData *nobytes;

	data = WMCreateDataWithBytes("", 0);
	check("zero-length payload yields NULL", W_StringFromData(data) == NULL);
	WMReleaseData(data);

	nobytes = WMCreateDataWithCapacity(0);
	check("byte-less payload yields NULL", W_StringFromData(nobytes) == NULL);
	WMReleaseData(nobytes);
}

/* the client-side numeric colour forms: malformed ones must be
 * rejected before the server is ever consulted */
static void test_numeric_color_invalid(void)
{
	WXColor color;

	check("not-a-colour is rejected", !WXParseNumericColor("not-a-color", &color));
	check("bad rgb: component is rejected", !WXParseNumericColor("rgb:zz/00/00", &color));
	check("truncated rgb: is rejected", !WXParseNumericColor("rgb:ff/00", &color));
	check("bad # digits rejected", !WXParseNumericColor("#GG0000", &color));
	check("wrong # group count rejected", !WXParseNumericColor("#ff00", &color));
	check("empty string rejected", !WXParseNumericColor("", &color));
	check("NULL rejected", !WXParseNumericColor(NULL, &color));
}

/* the binary application/X-color transport: a raw big-endian device-RGB
 * triple, optionally followed by a big-endian alpha word */
static void test_binary_color_payload(void)
{
	unsigned char triplet[] = { 0x12, 0x34, 0xab, 0xcd, 0xff, 0x00 };
	unsigned char quad[] = { 0x12, 0x34, 0xab, 0xcd, 0xff, 0x00, 0x77, 0x88 };
	unsigned short r, g, b, a;

	check("6-byte triple parses",
	      W_ParseBinaryColorData(triplet, sizeof(triplet), &r, &g, &b, &a));
	check("channels are big-endian words",
	      r == 0x1234 && g == 0xabcd && b == 0xff00);
	check("alpha defaults to full when no alpha word",
	      a == 0xffff);
	check("8-byte payload parses and carries alpha",
	      W_ParseBinaryColorData(quad, sizeof(quad), &r, &g, &b, &a));
	check("alpha is the fourth big-endian word", a == 0x7788);
	check("5-byte payload rejected",
	      !W_ParseBinaryColorData(triplet, sizeof(triplet) - 1, &r, &g, &b, &a));
	check("7-byte payload rejected",
	      !W_ParseBinaryColorData(quad, 7, &r, &g, &b, &a));
	check("NULL bytes rejected",
	      !W_ParseBinaryColorData(NULL, 6, &r, &g, &b, &a));
}

static void test_numeric_color_valid(void)
{
	WXColor color;

	check("rgb:ff/00/00 parses", WXParseNumericColor("rgb:ff/00/00", &color) &&
	      color.red == 0xffff && color.green == 0x0000 && color.blue == 0x0000);
	check("#abc parses", WXParseNumericColor("#abc", &color) &&
	      color.red == 0xaaaa && color.green == 0xbbbb && color.blue == 0xcccc);
	check("case-insensitive prefix parses (color strings are)",
	      WXParseNumericColor("RGB:AB/CD/EF", &color) &&
	      color.red == 0xabab && color.green == 0xcdcd && color.blue == 0xefef);
}

static void test_type_match_targets(void)
{
	wx_static_atoms[W_ATOM_TARGETS] = 1001;
	wx_static_atoms[W_ATOM_TEXT] = 1002;
	wx_static_atoms[W_ATOM_COMPOUND_TEXT] = 1003;
	wx_static_atoms[W_ATOM_UTF8_STRING] = 1004;

	check("TARGETS replies typed ATOM",
	      W_XSelectionTypeMatchesTarget(wx_static_atoms[W_ATOM_TARGETS], XCB_ATOM_ATOM));
	check("TARGETS replies equal to the target pass",
	      W_XSelectionTypeMatchesTarget(wx_static_atoms[W_ATOM_TARGETS],
					       wx_static_atoms[W_ATOM_TARGETS]));
	check("TARGETS replies typed INTEGER rejected",
	      !W_XSelectionTypeMatchesTarget(wx_static_atoms[W_ATOM_TARGETS], XCB_ATOM_INTEGER));

	check("TEXT replies typed STRING",
	      W_XSelectionTypeMatchesTarget(wx_static_atoms[W_ATOM_TEXT], XCB_ATOM_STRING));
	check("TEXT replies typed COMPOUND_TEXT",
	      W_XSelectionTypeMatchesTarget(wx_static_atoms[W_ATOM_TEXT],
					       wx_static_atoms[W_ATOM_COMPOUND_TEXT]));
	check("TEXT replies typed UTF8_STRING",
	      W_XSelectionTypeMatchesTarget(wx_static_atoms[W_ATOM_TEXT],
					       wx_static_atoms[W_ATOM_UTF8_STRING]));
	check("TEXT replies typed TEXT pass",
	      W_XSelectionTypeMatchesTarget(wx_static_atoms[W_ATOM_TEXT], wx_static_atoms[W_ATOM_TEXT]));
	check("TEXT replies typed ATOM rejected",
	      !W_XSelectionTypeMatchesTarget(wx_static_atoms[W_ATOM_TEXT], XCB_ATOM_ATOM));

	check("UTF8_STRING replies typed UTF8_STRING",
	      W_XSelectionTypeMatchesTarget(wx_static_atoms[W_ATOM_UTF8_STRING],
					       wx_static_atoms[W_ATOM_UTF8_STRING]));
	check("UTF8_STRING replies typed STRING rejected",
	      !W_XSelectionTypeMatchesTarget(wx_static_atoms[W_ATOM_UTF8_STRING], XCB_ATOM_STRING));

	check("STRING replies typed STRING",
	      W_XSelectionTypeMatchesTarget(XCB_ATOM_STRING, XCB_ATOM_STRING));
	check("STRING replies typed UTF8_STRING rejected",
	      !W_XSelectionTypeMatchesTarget(XCB_ATOM_STRING,
					     wx_static_atoms[W_ATOM_UTF8_STRING]));

	check("COMPOUND_TEXT replies typed COMPOUND_TEXT",
	      W_XSelectionTypeMatchesTarget(wx_static_atoms[W_ATOM_COMPOUND_TEXT],
					       wx_static_atoms[W_ATOM_COMPOUND_TEXT]));
	check("COMPOUND_TEXT replies typed STRING rejected",
	      !W_XSelectionTypeMatchesTarget(wx_static_atoms[W_ATOM_COMPOUND_TEXT],
					       XCB_ATOM_STRING));

	check("a custom mime target served as itself passes",
	      W_XSelectionTypeMatchesTarget(2001, 2001));
	check("a custom mime target served as STRING rejected",
	      !W_XSelectionTypeMatchesTarget(2001, XCB_ATOM_STRING));
}

int main(void)
{
	test_type_match_targets();
	test_long_sized_targets();
	test_underlong_producer_detected();
	test_high_atom_values();
	test_partial_trailing_long();
	test_empty_payload();
	test_wmdata_contract();
	test_unterminated_payload();
	test_embedded_nul();
	test_empty_payload_data();
	test_numeric_color_invalid();
	test_numeric_color_valid();
	test_binary_color_payload();

	if (failures) {
		printf("%d FAILURES\n", failures);
		return 1;
	}
	printf("check_selection: all tests passed\n");
	return 0;
}
