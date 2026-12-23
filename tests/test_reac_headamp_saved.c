// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>

/* The text one segment's preamp values are kept in, and who wins when a value is both
 * stored and configured (src/reac_headamp_saved.h). Offline: no file, no clock, no node.
 *
 * The texts here are written out by hand with the checksum another program computed
 * (python3 zlib.crc32), so this file is a second reading of the format and not a parse of
 * what the renderer made. */
#include "reac_headamp_saved.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHK(c) do { if (!(c)) { fprintf(stderr, "FAIL: %s (line %d)\n", #c, __LINE__); return 1; } } while (0)

/* Two boxes of one model, packed. */
#define BOX_A 0x0040ab010203ull
#define BOX_B 0x0040ab0a0b0cull
#define NCELLS (REAC_HEADAMP_MAX_CH * REAC_HEADAMP_NPARAMS)

static const char GOOD[] =
	"reac-pw-headamp 1\n"
	"box 00:40:ab:01:02:03 35:0=1,35:2=42,36:1=0\n"
	"box 00:40:ab:0a:0b:0c 35:0=0\n"
	"conf 35:2=20\n"
	"sum 1a08ad6d\n";

static enum reac_headamp_saved_fault fault_of(const char *text, struct reac_headamp_bank *s)
{
	/* An allocation of the exact length: a read past the end is a report of the sanitizer. */
	size_t len = strlen(text);
	char *exact = malloc(len ? len : 1);
	if (!exact)
		exit(2);
	memcpy(exact, text, len);
	enum reac_headamp_saved_fault f = reac_headamp_saved_parse(exact, len, s);
	free(exact);
	return f;
}

static int cells(const struct reac_headamp_cells *c)
{
	int n = 0;
	for (int ch = 0; ch < REAC_HEADAMP_MAX_CH; ch++)
		for (int p = 0; p < REAC_HEADAMP_NPARAMS; p++)
			n += c->set[ch][p];
	return n;
}

/* The highest step libreac takes for a gain: the range is its own. */
static uint8_t sens_top(void)
{
	uint8_t v = UINT8_MAX;
	while (v && !reac_headamp_cell_ok(0, REAC_HEADAMP_SENS, v))
		v--;
	return v;
}

/* The cells of every table of `s`. */
static int held(const struct reac_headamp_bank *s)
{
	int n = cells(&s->every);
	for (int i = 0; i < s->n; i++)
		n += cells(&s->box[i].own);
	return n;
}

static int test_the_text(void)
{
	struct reac_headamp_bank s;
	char buf[REAC_HEADAMP_SAVED_MAX];

	CHK(fault_of(GOOD, &s) == REAC_HEADAMP_SAVED_OK);
	CHK(held(&s) == 5 && s.n == 2);
	const struct reac_headamp_cells *a = reac_headamp_bank_box(&s, BOX_A);
	const struct reac_headamp_cells *b = reac_headamp_bank_box(&s, BOX_B);
	CHK(a && b && cells(a) == 3 && cells(b) == 1);
	CHK(a->set[35][REAC_HEADAMP_PHANTOM] && a->value[35][REAC_HEADAMP_PHANTOM] == 1);
	CHK(a->set[35][REAC_HEADAMP_SENS] && a->value[35][REAC_HEADAMP_SENS] == 42);
	CHK(a->set[36][REAC_HEADAMP_PAD] && a->value[36][REAC_HEADAMP_PAD] == 0);
	CHK(b->set[35][REAC_HEADAMP_PHANTOM] && b->value[35][REAC_HEADAMP_PHANTOM] == 0);
	CHK(s.every.set[35][REAC_HEADAMP_SENS] && s.every.value[35][REAC_HEADAMP_SENS] == 20);
	CHK(reac_headamp_saved_render(&s, buf, sizeof buf) == sizeof GOOD - 1);
	CHK(strcmp(buf, GOOD) == 0);

	/* THE LONGEST TEXT FITS, and reads back: every cell set, on every box and for all. */
	memset(&s, 0, sizeof s);
	for (uint64_t box = 0; box <= REAC_HEADAMP_BANK_BOXES; box++)
		for (int ch = 0; ch < REAC_HEADAMP_MAX_CH; ch++)
			for (int p = 0; p < REAC_HEADAMP_NPARAMS; p++)
				CHK(reac_headamp_bank_set(&s, box ? 0xf040ab000000ull + box : 0,
				                          (uint8_t)ch, (uint8_t)p,
				                          p == REAC_HEADAMP_SENS ? sens_top() : 1) == 0);
	size_t n = reac_headamp_saved_render(&s, buf, sizeof buf);
	CHK(n < sizeof buf && buf[n - 1] == '\n' && strlen(buf) == n);
	CHK(fault_of(buf, &s) == REAC_HEADAMP_SAVED_OK);
	CHK(held(&s) == (REAC_HEADAMP_BANK_BOXES + 1) * NCELLS);

	/* THE BOX SET LAST IS THE LAST LINE, and it stays so over a restart: a bank that is
	 * full forgets the same box before and after. */
	CHK(reac_headamp_bank_set(&s, 0xf040ab000001ull, 0, REAC_HEADAMP_PAD, 0) == 0);
	reac_headamp_saved_render(&s, buf, sizeof buf);
	CHK(fault_of(buf, &s) == REAC_HEADAMP_SAVED_OK);
	CHK(reac_headamp_bank_set(&s, BOX_A, 0, REAC_HEADAMP_PAD, 1) == 0);
	CHK(reac_headamp_bank_box(&s, 0xf040ab000001ull));
	CHK(!reac_headamp_bank_box(&s, 0xf040ab000002ull));
	return 0;
}

static int test_what_is_refused(void)
{
	static const struct {
		const char *text;
		enum reac_headamp_saved_fault want;
	} T[] = {
		{ "", REAC_HEADAMP_SAVED_DAMAGED },
		{ "reac-pw-headamp ", REAC_HEADAMP_SAVED_DAMAGED },
		{ "reac-pw-headamp 1", REAC_HEADAMP_SAVED_DAMAGED },
		{ "reac-pw-headamp 1\n", REAC_HEADAMP_SAVED_DAMAGED },
		{ "reac-pw-headamp 0\nconf \nsum 00000000\n",
		  REAC_HEADAMP_SAVED_DAMAGED },
		{ "another-daemon 1\nconf \nsum 00000000\n",
		  REAC_HEADAMP_SAVED_DAMAGED },
		/* one bit of one value, the sum left as it was */
		{ "reac-pw-headamp 1\nbox 00:40:ab:01:02:03 35:0=0,35:2=42,36:1=0\nbox 00:40:ab:0a:0b:0c 35:0=0\nconf 35:2=20\nsum 1a08ad6d\n",
		  REAC_HEADAMP_SAVED_DAMAGED },
		/* one bit of the box's address: 48 V would go to another box */
		{ "reac-pw-headamp 1\nbox 00:40:ab:01:02:02 35:0=1,35:2=42,36:1=0\nbox 00:40:ab:0a:0b:0c 35:0=0\nconf 35:2=20\nsum 1a08ad6d\n",
		  REAC_HEADAMP_SAVED_DAMAGED },
		/* cut short, at the last byte */
		{ "reac-pw-headamp 1\nbox 00:40:ab:01:02:03 35:0=1,35:2=42,36:1=0\nbox 00:40:ab:0a:0b:0c 35:0=0\nconf 35:2=20\nsum 1a08ad6d",
		  REAC_HEADAMP_SAVED_DAMAGED },
		/* a later version, whatever comes after it */
		{ "reac-pw-headamp 2\nbox x\n",
		  REAC_HEADAMP_SAVED_VERSION_OTHER },
		{ "reac-pw-headamp 999\n",
		  REAC_HEADAMP_SAVED_VERSION_OTHER },
		/* From here every sum is right, so it is the lines that are refused. */
		{ "reac-pw-headamp 1\nconf \nsum eef644e7\n",
		  REAC_HEADAMP_SAVED_OK },
		{ "reac-pw-headamp 1\nbox 00:40:ab:01:02:03 35:2=55\nconf \nsum 2b4becff\n",
		  REAC_HEADAMP_SAVED_OK },
		{ "reac-pw-headamp 1\nbox 00:40:ab:01:02:03 35:2=56\nconf \nsum a5c4eb1c\n",
		  REAC_HEADAMP_SAVED_OUT_OF_RANGE },
		{ "reac-pw-headamp 1\nbox 00:40:ab:01:02:03 35:0=2\nconf \nsum 81fbb512\n",
		  REAC_HEADAMP_SAVED_OUT_OF_RANGE },
		{ "reac-pw-headamp 1\nbox 00:40:ab:01:02:03 48:0=1\nconf \nsum eca8b547\n",
		  REAC_HEADAMP_SAVED_OUT_OF_RANGE },
		{ "reac-pw-headamp 1\nbox 00:40:ab:01:02:03 35:3=1\nconf \nsum e44309f2\n",
		  REAC_HEADAMP_SAVED_OUT_OF_RANGE },
		{ "reac-pw-headamp 1\nbox 00:40:ab:01:02:03 35:0=257\nconf \nsum 859594f0\n",
		  REAC_HEADAMP_SAVED_OUT_OF_RANGE },
		{ "reac-pw-headamp 1\nbox 00:40:ab:01:02:03 291:0=1\nconf \nsum 2dc3d66b\n",
		  REAC_HEADAMP_SAVED_OUT_OF_RANGE },
		{ "reac-pw-headamp 1\nconf 35:2=56\nsum 6987ee89\n",
		  REAC_HEADAMP_SAVED_OUT_OF_RANGE },
		/* two cells the wrong way round, a cell twice, a leading zero, a comma at the end,
		 * a line more, a line less, no value */
		{ "reac-pw-headamp 1\nbox 00:40:ab:01:02:03 36:0=1,35:0=1\nconf \nsum 3fa5b073\n",
		  REAC_HEADAMP_SAVED_DAMAGED },
		{ "reac-pw-headamp 1\nbox 00:40:ab:01:02:03 35:0=0,35:0=1\nconf \nsum 2508ed32\n",
		  REAC_HEADAMP_SAVED_DAMAGED },
		{ "reac-pw-headamp 1\nbox 00:40:ab:01:02:03 035:0=1\nconf \nsum f5f44f9f\n",
		  REAC_HEADAMP_SAVED_DAMAGED },
		{ "reac-pw-headamp 1\nbox 00:40:ab:01:02:03 35:0=1,\nconf \nsum 4d3f2e32\n",
		  REAC_HEADAMP_SAVED_DAMAGED },
		{ "reac-pw-headamp 1\nbox 00:40:ab:01:02:03 35:0=\nconf \nsum f079e0d6\n",
		  REAC_HEADAMP_SAVED_DAMAGED },
		{ "reac-pw-headamp 1\nbox 00:40:ab:01:02:03 35:0=1\nconf \nmore\nsum 7da04ac9\n",
		  REAC_HEADAMP_SAVED_DAMAGED },
		{ "reac-pw-headamp 1\nbox 00:40:ab:01:02:03 35:0=1\nsum a2e303e3\n",
		  REAC_HEADAMP_SAVED_DAMAGED },
		/* the box: none, with no cell, twice, no box's address, capitals, another separator,
		 * a digit that is none, cut short, and a cell line that names none at all */
		{ "reac-pw-headamp 1\nbox \nconf \nsum 7514ff2b\n",
		  REAC_HEADAMP_SAVED_DAMAGED },
		{ "reac-pw-headamp 1\nbox 00:40:ab:01:02:03 \nconf \nsum added2e3\n",
		  REAC_HEADAMP_SAVED_DAMAGED },
		{ "reac-pw-headamp 1\nbox 00:40:ab:01:02:03 35:0=1\nbox 00:40:ab:01:02:03 36:0=1\nconf \nsum 4d675788\n",
		  REAC_HEADAMP_SAVED_DAMAGED },
		{ "reac-pw-headamp 1\nbox 00:00:00:00:00:00 35:0=1\nconf \nsum 44eda1ff\n",
		  REAC_HEADAMP_SAVED_DAMAGED },
		{ "reac-pw-headamp 1\nbox 00:40:AB:01:02:03 35:0=1\nconf \nsum 418c0257\n",
		  REAC_HEADAMP_SAVED_DAMAGED },
		{ "reac-pw-headamp 1\nbox 00-40-ab-01-02-03 35:0=1\nconf \nsum 48c1e075\n",
		  REAC_HEADAMP_SAVED_DAMAGED },
		{ "reac-pw-headamp 1\nbox 00:40:ab:01:02:0g 35:0=1\nconf \nsum 0b9133a0\n",
		  REAC_HEADAMP_SAVED_DAMAGED },
		{ "reac-pw-headamp 1\nbox 00:40:ab:01:02 35:0=1\nconf \nsum d19e19d8\n",
		  REAC_HEADAMP_SAVED_DAMAGED },
		{ "reac-pw-headamp 1\nset 35:0=1\nconf \nsum 7045ee81\n",
		  REAC_HEADAMP_SAVED_DAMAGED },
		{ "reac-pw-headamp 1\nconf \nbox 00:40:ab:01:02:03 35:0=1\nsum bb42d1a4\n",
		  REAC_HEADAMP_SAVED_DAMAGED },
		/* and one box more than a daemon keeps */
		{ "reac-pw-headamp 1\nbox 00:40:ab:00:00:01 35:0=1\nbox 00:40:ab:00:00:02 35:0=1\nbox 00:40:ab:00:00:03 35:0=1\nbox 00:40:ab:00:00:04 35:0=1\nbox 00:40:ab:00:00:05 35:0=1\nbox 00:40:ab:00:00:06 35:0=1\nbox 00:40:ab:00:00:07 35:0=1\nbox 00:40:ab:00:00:08 35:0=1\nbox 00:40:ab:00:00:09 35:0=1\nconf \nsum 81c661f1\n",
		  REAC_HEADAMP_SAVED_DAMAGED },
		{ "reac-pw-headamp 1\nbox 00:40:ab:00:00:01 35:0=1\nbox 00:40:ab:00:00:02 35:0=1\nbox 00:40:ab:00:00:03 35:0=1\nbox 00:40:ab:00:00:04 35:0=1\nbox 00:40:ab:00:00:05 35:0=1\nbox 00:40:ab:00:00:06 35:0=1\nbox 00:40:ab:00:00:07 35:0=1\nbox 00:40:ab:00:00:08 35:0=1\nconf \nsum 42f4a1c8\n",
		  REAC_HEADAMP_SAVED_OK },
	};
	struct reac_headamp_bank s = { 0 };

	for (size_t i = 0; i < sizeof T / sizeof T[0]; i++) {
		reac_headamp_bank_set(&s, BOX_A, 1, 0, 1);   /* what a caller must not find again */
		enum reac_headamp_saved_fault f = fault_of(T[i].text, &s);
		if (f != T[i].want || (f != REAC_HEADAMP_SAVED_OK && held(&s) != 0)) {
			fprintf(stderr, "FAIL: text %zu is '%s', not '%s', with %d cells\n%s\n", i,
			        reac_headamp_saved_fault_text(f), reac_headamp_saved_fault_text(T[i].want),
			        held(&s), T[i].text);
			return 1;
		}
	}
	/* EVERY PREFIX of a good text is refused: a cut never reads as a shorter table. */
	char cut[sizeof GOOD];
	for (size_t n = 0; n < sizeof GOOD - 1; n++) {
		memcpy(cut, GOOD, n);
		cut[n] = '\0';
		CHK(fault_of(cut, &s) == REAC_HEADAMP_SAVED_DAMAGED);
	}
	return 0;
}

/* The value a box is sent for a cell, or -1 for its default. */
static int value(const struct reac_headamp_bank *b, uint64_t box, int ch, int param)
{
	struct reac_headamp_cells c;
	reac_headamp_bank_cells(b, box, &c);
	return c.set[ch][param] ? c.value[ch][param] : -1;
}

static int test_who_wins(void)
{
	struct reac_headamp_bank s = { 0 }, was;
	const struct reac_headamp_setting same[] = { { 35, REAC_HEADAMP_PHANTOM, 0 },
	                                             { 41, REAC_HEADAMP_PAD, 1 } };
	const struct reac_headamp_setting other[] = { { 35, REAC_HEADAMP_PHANTOM, 1 },
	                                              { 41, REAC_HEADAMP_PAD, 1 } };
	const struct reac_headamp_setting twice[] = { { 40, REAC_HEADAMP_SENS, 3 },
	                                              { 40, REAC_HEADAMP_SENS, 9 } };

	/* Nothing stored: the configured table, for every box, and nothing else. */
	reac_headamp_saved_configure(&s, NULL, 0);
	CHK(held(&s) == 0);
	reac_headamp_saved_configure(&s, same, 2);
	CHK(held(&s) == 2 && s.n == 0);
	CHK(value(&s, BOX_A, 35, REAC_HEADAMP_PHANTOM) == 0 && value(&s, BOX_B, 41, REAC_HEADAMP_PAD) == 1);

	/* A client sets 48 V on after that, on box A: the stored cell wins over the same
	 * configuration, there. Box B is sent the configured one. */
	reac_headamp_bank_set(&s, BOX_A, 35, REAC_HEADAMP_PHANTOM, 1);
	reac_headamp_bank_set(&s, BOX_A, 36, REAC_HEADAMP_SENS, 42);
	reac_headamp_saved_configure(&s, same, 2);
	CHK(value(&s, BOX_A, 35, REAC_HEADAMP_PHANTOM) == 1);
	CHK(value(&s, BOX_A, 36, REAC_HEADAMP_SENS) == 42);
	CHK(value(&s, BOX_A, 41, REAC_HEADAMP_PAD) == 1);
	CHK(value(&s, BOX_B, 35, REAC_HEADAMP_PHANTOM) == 0);
	CHK(value(&s, BOX_B, 36, REAC_HEADAMP_SENS) == -1);

	/* The client sets it off, and the configuration is CHANGED to on: configured wins, for
	 * that cell and no other, on every box, now and at the start after. */
	reac_headamp_bank_set(&s, BOX_A, 35, REAC_HEADAMP_PHANTOM, 0);
	reac_headamp_bank_set(&s, BOX_B, 35, REAC_HEADAMP_PHANTOM, 0);
	for (int again = 0; again < 2; again++) {
		reac_headamp_saved_configure(&s, other, 2);
		CHK(value(&s, BOX_A, 35, REAC_HEADAMP_PHANTOM) == 1);
		CHK(value(&s, BOX_B, 35, REAC_HEADAMP_PHANTOM) == 1);
		CHK(value(&s, BOX_A, 36, REAC_HEADAMP_SENS) == 42);
		CHK(s.n == 1 && !reac_headamp_bank_box(&s, BOX_B));   /* nothing of B is left */
	}
	/* Taken out of the configuration, it is nobody's any more: the box gets the default. */
	reac_headamp_saved_configure(&s, other + 1, 1);
	CHK(value(&s, BOX_A, 35, REAC_HEADAMP_PHANTOM) == -1 && held(&s) == 2);

	/* NEW in the configuration is changed too: the stored 42 was set before it was there. */
	const struct reac_headamp_setting fresh = { 36, REAC_HEADAMP_SENS, 7 };
	reac_headamp_saved_configure(&s, &fresh, 1);
	CHK(value(&s, BOX_A, 36, REAC_HEADAMP_SENS) == 7 && held(&s) == 1 && s.n == 0);

	/* The boxes left keep their order, and the places after them are empty. */
	memset(&s, 0, sizeof s);
	reac_headamp_bank_set(&s, 1, 36, REAC_HEADAMP_SENS, 1);
	reac_headamp_bank_set(&s, 2, 1, REAC_HEADAMP_PAD, 1);
	reac_headamp_bank_set(&s, 3, 2, REAC_HEADAMP_PAD, 1);
	reac_headamp_saved_configure(&s, &fresh, 1);
	CHK(s.n == 2 && s.box[0].mac48 == 2 && s.box[1].mac48 == 3 && s.box[2].mac48 == 0);
	was = s;
	reac_headamp_saved_configure(&s, &fresh, 1);
	CHK(memcmp(&was, &s, sizeof s) == 0);

	/* Configured twice, the last one counts, as in the sender's own table. */
	memset(&s, 0, sizeof s);
	reac_headamp_saved_configure(&s, twice, 2);
	CHK(held(&s) == 1 && value(&s, BOX_A, 40, REAC_HEADAMP_SENS) == 9);
	reac_headamp_bank_set(&s, BOX_A, 40, REAC_HEADAMP_SENS, 20);
	reac_headamp_saved_configure(&s, twice, 2);
	CHK(value(&s, BOX_A, 40, REAC_HEADAMP_SENS) == 20);
	return 0;
}

static int test_the_directory(void)
{
	static const struct { const char *sd, *xdg, *home, *want; } T[] = {
		{ "/run/s/reac-pw", "/x", "/h", "/run/s/reac-pw" },
		{ "/a/reac-pw:/b/other", "/x", "/h", "/a/reac-pw" },
		{ NULL, "/x", "/h", "/x/reac-pw" },
		{ "", "/x", "/h", "/x/reac-pw" },
		{ "relative", "/x", "/h", "/x/reac-pw" },
		{ NULL, NULL, "/h", "/h/.local/state/reac-pw" },
		{ NULL, "", "/h", "/h/.local/state/reac-pw" },
		{ NULL, "relative", "/h", "/h/.local/state/reac-pw" },
		{ NULL, NULL, NULL, NULL },
		{ NULL, NULL, "", NULL },
		{ NULL, NULL, "relative", NULL },
		{ NULL, NULL, "/a-home-whose-path-does-not-fit-in-the-buffer", NULL },
	};
	for (size_t i = 0; i < sizeof T / sizeof T[0]; i++) {
		char buf[40] = "before";
		int rc = reac_headamp_saved_dir(buf, sizeof buf, T[i].sd, T[i].xdg, T[i].home);
		if (rc != (T[i].want ? 0 : -1) || strcmp(buf, T[i].want ? T[i].want : "") != 0) {
			fprintf(stderr, "FAIL: directory %zu is %d '%s', not '%s'\n", i, rc, buf,
			        T[i].want ? T[i].want : "");
			return 1;
		}
	}
	return 0;
}

int main(void)
{
	if (test_the_text() || test_what_is_refused() || test_who_wins() || test_the_directory())
		return 1;
	printf("reac_headamp_saved: OK\n");
	return 0;
}
