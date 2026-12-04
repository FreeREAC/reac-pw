// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>

/* reac-pw#159: a graph driver whose clock has no name. The ALSA PCM opened by card id
 * (`hw:CODEC`) leaves spa_io_clock.name empty; reac-pw must name it from its node, grade
 * that name with the SAME rules as any other (an HDMI sink stays unusable), and refuse
 * anything it cannot identify. The file is #included to reach the main loop's writer.
 * No PipeWire server: the RT read and the pure naming are what is under test; the
 * binding is proven on the rig. */
#include "../src/reac_graph_driver.c"

#include <reac/reac_clock.h>

static int fails;
#define CHK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

static int label_of(const struct spa_dict_item *items, uint32_t n, char *out, size_t cap,
                    const char **why)
{
	struct spa_dict d = SPA_DICT_INIT(items, n);
	return reac_graph_driver_label(&d, out, cap, why);
}

int main(void)
{
	char out[64];
	const char *why = NULL;

	/* The measured case: the context.objects adapter opened by id. */
	const struct spa_dict_item codec[] = {
		{ "factory.name", "api.alsa.pcm.source" },
		{ "api.alsa.path", "hw:CODEC" },
		{ PW_KEY_NODE_NAME, "codec-in" },
	};
	CHK(label_of(codec, 3, out, sizeof out, &why) == 1);
	CHK(strcmp(out, "api.alsa.hw:CODEC:codec-in") == 0);
	CHK(reac_clock_name_is_hardware(out));
	CHK(reac_clock_name_quality(out) == REAC_CLOCK_Q_UNGRADED);

	/* An HDMI PCM opened by number but still unnamed: the node name carries "hdmi", and
	 * the grading must still refuse it. A 64-byte name keeps it; a 28-byte one did not. */
	const struct spa_dict_item hdmi[] = {
		{ "factory.name", "api.alsa.pcm.sink" },
		{ "api.alsa.path", "hw:0,3" },
		{ PW_KEY_NODE_NAME, "alsa_output.pci-0000_00_1f.3.hdmi-stereo" },
	};
	CHK(label_of(hdmi, 3, out, sizeof out, &why) == 1);
	CHK(reac_clock_name_quality(out) == REAC_CLOCK_Q_UNUSABLE);

	/* Not a PCM: refused, by name. */
	const struct spa_dict_item client[] = {
		{ "factory.name", "client-node" },
		{ PW_KEY_NODE_NAME, "some-app" },
	};
	why = NULL;
	CHK(label_of(client, 2, out, sizeof out, &why) == 0);
	CHK(out[0] == '\0' && why && why[0]);
	why = NULL;
	CHK(reac_graph_driver_label(NULL, out, sizeof out, &why) == 0 && why);
	CHK(reac_graph_driver_label(NULL, out, 4, NULL) == 0);

	/* The RT read. */
	struct reac_graph_driver gd;
	reac_graph_driver_init(&gd, "test");
	struct spa_io_clock c;
	memset(&c, 0, sizeof c);
	char buf[64];

	/* A named clock passes through untouched and asks the main loop for nothing. */
	snprintf(c.name, sizeof c.name, "api.alsa.c-1");
	c.id = 42;
	CHK(strcmp(reac_graph_driver_name(&gd, &c, buf, sizeof buf), "api.alsa.c-1") == 0);
	CHK(atomic_load(&gd.want_id) == SPA_ID_INVALID);

	/* Unnamed: refused ("") until identified, and its id is handed over. */
	c.name[0] = '\0';
	CHK(reac_graph_driver_name(&gd, &c, buf, sizeof buf)[0] == '\0');
	CHK(atomic_load(&gd.want_id) == 42);

	/* Identified: the composed name. */
	set_label(&gd, 42, "api.alsa.hw:CODEC:codec-in");
	CHK(strcmp(reac_graph_driver_name(&gd, &c, buf, sizeof buf),
	           "api.alsa.hw:CODEC:codec-in") == 0);

	/* A different unnamed driver does not inherit that name. */
	c.id = 43;
	CHK(reac_graph_driver_name(&gd, &c, buf, sizeof buf)[0] == '\0');
	CHK(atomic_load(&gd.want_id) == 43);

	/* Mid-write: a torn label is never returned. */
	c.id = 42;
	atomic_store(&gd.label_seq, atomic_load(&gd.label_seq) + 1);
	CHK(reac_graph_driver_name(&gd, &c, buf, sizeof buf)[0] == '\0');
	atomic_store(&gd.label_seq, atomic_load(&gd.label_seq) + 1);
	CHK(reac_graph_driver_name(&gd, &c, buf, sizeof buf)[0] != '\0');

	/* NULL resolver: the clock's own (empty) name, i.e. refused as before. */
	CHK(reac_graph_driver_name(NULL, &c, buf, sizeof buf)[0] == '\0');

	/* Reset forgets the answer. */
	reac_graph_driver_reset(&gd);
	CHK(reac_graph_driver_name(&gd, &c, buf, sizeof buf)[0] == '\0');

	if (fails) {
		fprintf(stderr, "test_reac_graph_driver: %d FAILED\n", fails);
		return 1;
	}
	printf("OK: an unnamed ALSA driver is named from its node and graded; HDMI stays "
	       "unusable; anything else is refused; the RT read never returns a torn name\n");
	return 0;
}
