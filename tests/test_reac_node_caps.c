// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>

/* The enrolled box's `omx.caps` document (FreeREAC/reac-pw#27; the console's
 * node-capabilities reference, spec 2026-10-17-uniform-node-capabilities §4b, §4c, §8a).
 *
 * READ BACK, NOT STRING-COMPARED. The document is parsed with PipeWire's own JSON reader
 * (spa_json, what a graph client reading the property uses) and every field asserted by
 * VALUE: a 32-input box carries count 32 on its capture node, gain 0..55 in 1 dB steps
 * with the come-up 32 dB `measured`, phantom, and a 20 dB pad. The numbers are the
 * protocol's declaration (reac_facts_pw.h) and libreac's arming default, so a perturbed
 * fact set moves both sides together and a literal left in the composer goes red.
 *
 * And the edges: no box (no inputs), no capture node and a buffer too small each give ""
 * (the value the door stamps so a departed box's document is overwritten, and that a
 * reader takes as no document); an unlatched MAC leaves key and address out rather than
 * inventing one; a model name with a quote in it is escaped, never breaks the JSON. */
#include "reac_node_caps.h"
#include "reac_facts_pw.h"

#include <reac/reac_ctrl.h>
#include <reac/reac_headamp_tx.h>
#include <spa/utils/json.h>

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
	fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

/* The value at a dotted path ("inputs.groups.0.controls.gain.max"): a numeric segment
 * indexes an array, any other names an object key. Returns the value's length and points
 * `*val` at it, or -1 when the path does not exist. */
static int at(const char *doc, const char *path, const char **val)
{
	const char *cur = doc;
	int len = (int)strlen(doc);
	char seg[64];
	while (*path) {
		const char *dot = strchr(path, '.');
		size_t n = dot ? (size_t)(dot - path) : strlen(path);
		if (n >= sizeof seg)
			return -1;
		memcpy(seg, path, n);
		seg[n] = '\0';
		path += n + (dot ? 1 : 0);

		struct spa_json top, sub;
		spa_json_init(&top, cur, strlen(cur));
		const char *v = NULL;
		int l = -1;
		char *end;
		long idx = strtol(seg, &end, 10);
		if (*end == '\0') {
			if (spa_json_enter_array(&top, &sub) <= 0)
				return -1;
			for (long i = 0; i <= idx; i++)
				if ((l = spa_json_next(&sub, &v)) <= 0)
					return -1;
		} else {
			if (spa_json_enter_object(&top, &sub) <= 0)
				return -1;
			char key[64];
			int found = 0;
			while (spa_json_get_string(&sub, key, sizeof key) > 0) {
				if ((l = spa_json_next(&sub, &v)) <= 0)
					return -1;
				if (strcmp(key, seg) == 0) {
					found = 1;
					break;
				}
			}
			if (!found)
				return -1;
		}
		cur = v;
		len = l;
	}
	*val = cur;
	return len;
}

static double num(const char *doc, const char *path)
{
	const char *v;
	int l = at(doc, path, &v);
	float f;
	if (l <= 0 || spa_json_parse_float(v, l, &f) <= 0)
		return NAN;
	return f;
}

static const char *str(const char *doc, const char *path, char *buf, size_t cap)
{
	const char *v;
	int l = at(doc, path, &v);
	if (l <= 0 || !spa_json_is_string(v, l) || spa_json_parse_stringn(v, l, buf, (int)cap) <= 0)
		return NULL;
	return buf;
}

static int has(const char *doc, const char *path)
{
	const char *v;
	return at(doc, path, &v) > 0;
}

static void enrolled_box(void)
{
	char doc[REAC_NODE_CAPS_MAX], b[128];
	struct reac_node_caps_box box = {
		.model = "S-4000S", .mac48 = 0x0000aabbccddeeffull, .inputs = 32,
		.capture_node = "reac-capture.stage",
	};
	size_t n = reac_node_caps_compose(&box, doc, sizeof doc);
	CHECK(n > 0 && n == strlen(doc), "an enrolled box gives a document (len %zu)", n);
	printf("omx.caps = %s\n", doc);

	const double step = REAC_HEADAMP_SENS_STEP_CDB / 100.0;
	CHECK(num(doc, "v") == REAC_NODE_CAPS_VERSION, "v is %d", REAC_NODE_CAPS_VERSION);
	CHECK(str(doc, "key", b, sizeof b) && strcmp(b, "reac:aa:bb:cc:dd:ee:ff") == 0, "key reads %s", has(doc, "key") ? b : "(none)");
	CHECK(str(doc, "address.mac", b, sizeof b) && strcmp(b, "aa:bb:cc:dd:ee:ff") == 0, "address.mac");
	CHECK(str(doc, "model", b, sizeof b) && strcmp(b, "S-4000S") == 0, "model");
	CHECK(str(doc, "inputs.node", b, sizeof b) && strcmp(b, "reac-capture.stage") == 0,
	      "inputs.node names the capture node the inputs arrive on");
	CHECK(num(doc, "inputs.groups.0.count") == 32, "count 32, read %g", num(doc, "inputs.groups.0.count"));
	CHECK(!has(doc, "inputs.groups.1"), "one group");
	CHECK(str(doc, "inputs.groups.0.connector", b, sizeof b) != NULL, "a connector (the console's parser needs one)");
	CHECK(has(doc, "inputs.groups.0.controls.phantom"), "phantom published");
	CHECK(num(doc, "inputs.groups.0.controls.pad.offsetDb") == REAC_HEADAMP_PAD_CDB / 100.0,
	      "pad offset %g dB, read %g", REAC_HEADAMP_PAD_CDB / 100.0, num(doc, "inputs.groups.0.controls.pad.offsetDb"));
	CHECK(num(doc, "inputs.groups.0.controls.gain.min") == 0, "gain min 0");
	CHECK(num(doc, "inputs.groups.0.controls.gain.max") == REAC_HEADAMP_SENS_MAX * step,
	      "gain max %g, read %g", REAC_HEADAMP_SENS_MAX * step, num(doc, "inputs.groups.0.controls.gain.max"));
	CHECK(num(doc, "inputs.groups.0.controls.gain.step") == step, "gain step %g", step);
	CHECK(str(doc, "inputs.groups.0.controls.gain.unit", b, sizeof b) && strcmp(b, "dB") == 0, "gain unit dB");
	CHECK(num(doc, "inputs.groups.0.controls.gain.default.db") == reac_headamp_default(REAC_HEADAMP_SENS) * step,
	      "come-up %g dB, read %g", reac_headamp_default(REAC_HEADAMP_SENS) * step,
	      num(doc, "inputs.groups.0.controls.gain.default.db"));
	CHECK(str(doc, "inputs.groups.0.controls.gain.default.provenance", b, sizeof b) && strcmp(b, "measured") == 0,
	      "provenance measured");
	CHECK(!has(doc, "outputs"), "no outputs side in this slice");
	/* the figures the console's REAC fixture reads, from the declarations above */
	CHECK(REAC_HEADAMP_SENS_MAX * step == 55 && reac_headamp_default(REAC_HEADAMP_SENS) * step == 32,
	      "the box's travel is 0..55 with come-up 32 (protocol facts + libreac)");
}

static void a_width_follows_the_box(void)
{
	char doc[REAC_NODE_CAPS_MAX];
	struct reac_node_caps_box box = { .model = "S-1608", .mac48 = 1, .inputs = 16, .capture_node = "reac-capture" };
	reac_node_caps_compose(&box, doc, sizeof doc);
	CHECK(num(doc, "inputs.groups.0.count") == 16, "a 16-input box reads count 16, read %g", num(doc, "inputs.groups.0.count"));
}

static void nothing_to_describe(void)
{
	char doc[REAC_NODE_CAPS_MAX];
	struct reac_node_caps_box none = { .model = "S-1608", .mac48 = 1, .inputs = 0, .capture_node = "reac-capture" };
	strcpy(doc, "stale");
	CHECK(reac_node_caps_compose(&none, doc, sizeof doc) == 0 && doc[0] == '\0', "no inputs: \"\"");
	struct reac_node_caps_box nocap = { .model = "S-1608", .mac48 = 1, .inputs = 16, .capture_node = NULL };
	strcpy(doc, "stale");
	CHECK(reac_node_caps_compose(&nocap, doc, sizeof doc) == 0 && doc[0] == '\0', "no capture node: \"\"");
	strcpy(doc, "stale");
	CHECK(reac_node_caps_compose(NULL, doc, sizeof doc) == 0 && doc[0] == '\0', "no box: \"\"");
	struct reac_node_caps_box box = { .model = "S-1608", .mac48 = 1, .inputs = 16, .capture_node = "reac-capture" };
	char tiny[40];
	CHECK(reac_node_caps_compose(&box, tiny, sizeof tiny) == 0 && tiny[0] == '\0', "too small: \"\", never a cut document");
}

static void unlatched_and_escaped(void)
{
	char doc[REAC_NODE_CAPS_MAX], b[128];
	struct reac_node_caps_box box = { .model = "Box \"A\"\\1", .mac48 = 0, .inputs = 8, .capture_node = "reac-capture" };
	CHECK(reac_node_caps_compose(&box, doc, sizeof doc) > 0, "composes");
	CHECK(!has(doc, "key") && !has(doc, "address"), "no MAC latched: no key, no address");
	CHECK(str(doc, "model", b, sizeof b) && strcmp(b, "Box \"A\"\\1") == 0, "model escaped and read back whole: %s", b);
	CHECK(num(doc, "inputs.groups.0.count") == 8, "still parses after the escaped name");
}

int main(void)
{
	enrolled_box();
	a_width_follows_the_box();
	nothing_to_describe();
	unlatched_and_escaped();
	if (failures) {
		fprintf(stderr, "test_reac_node_caps: %d failure(s)\n", failures);
		return 1;
	}
	printf("test_reac_node_caps: ok\n");
	return 0;
}
