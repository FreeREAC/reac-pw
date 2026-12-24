// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>

/* libFuzzer harness: THE STORED PREAMP VALUES (src/reac_headamp_saved.c), the file a
 * segment's 48 V, pad and gain are kept in from one run of the daemon to the next, and the
 * rule that puts the configured table beside them.
 *
 * Input:  [0] flags: bit 0, the harness ends the text with the right checksum line (else
 *             the text is the input's own to the last byte);
 *         [1] the configured cells, mod 5;
 *         then three bytes for each: channel mod 64, param mod 4, value mod 64;
 *         then the text of the file.
 *
 * The expectations come from the harness's own reading of the format
 * (src/reac_headamp_saved.h:18-30), strict where the reader is loose: the reader takes a
 * text apart and then asks whether it would have written it, the harness reads the one
 * spelling each table has and stops at the first byte that is another.
 *
 * Properties, each an abort():
 *   - what is handed on is a table a master can start with: at most eight boxes, each with
 *     an address of its own and one cell or more, and each cell a value its param takes;
 *   - a text is accepted exactly when it is the one spelling of a table, and refused for
 *     what is wrong with it;
 *   - the cells handed on are the ones the text names, each for the box whose line it is on;
 *   - of a refused text nothing is handed on;
 *   - the configured table is for every box, and a stored cell stands on its box unless the
 *     configured value of that cell is new or another than when the file was written; the
 *     same table configured again changes nothing;
 *   - and what the writer makes of the tables is their one spelling, as the harness reads
 *     it. */
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "reac_headamp_saved.h"

#include "fuzz.h"

/* contract: facts/reac_facts.h:1080 (REAC_HEADAMP_CH_SPAN 0x30: the head-amp channel
 * space, 0x00..0x2f) */
#define HA_CHANNELS 0x30
/* contract: facts/reac_facts.h:1074 (REAC_HEADAMP_SENS_MAX 0x37) */
#define HA_SENS_MAX 0x37
/* contract: libreac include/reac/reac_ctrlblk.h (phantom 0, pad 1, sens 2) */
#define HA_SENS     2
#define HA_PARAMS   3
/* contract: libreac include/reac/reac_headamp_bank.h (REAC_HEADAMP_BANK_BOXES) */
#define BOXES       8

#define CONF_MAX    4

/* A table as the harness keeps one: -1 where no cell is set. */
struct table {
	int v[HA_CHANNELS][HA_PARAMS];
};

struct model {
	enum reac_headamp_saved_fault fault;
	int either;                   /* refused, for one of two reasons; see model_read */
	int n;
	uint64_t mac[BOXES];
	struct table box[BOXES], every;
};

static void none(struct table *t)
{
	for (int c = 0; c < HA_CHANNELS; c++)
		for (int p = 0; p < HA_PARAMS; p++)
			t->v[c][p] = -1;
}

static int count(const struct table *t)
{
	int n = 0;
	for (int c = 0; c < HA_CHANNELS; c++)
		for (int p = 0; p < HA_PARAMS; p++)
			n += t->v[c][p] >= 0;
	return n;
}

static int top(int param)
{
	return param == HA_SENS ? HA_SENS_MAX : 1;
}

/* CRC-32 as IEEE 802.3 has it, by table: the reader does it a bit at a time. */
static uint32_t crc(const char *p, size_t n)
{
	static uint32_t t[256];
	if (!t[1])
		for (uint32_t i = 0; i < 256; i++) {
			uint32_t c = i;
			for (int k = 0; k < 8; k++)
				c = c & 1 ? c >> 1 ^ 0xedb88320u : c >> 1;
			t[i] = c;
		}
	uint32_t c = 0xffffffffu;
	while (n--)
		c = c >> 8 ^ t[(c ^ (uint8_t)*p++) & 0xff];
	return ~c;
}

/* The line "sum 01234567\n" of the n bytes at p. */
#define SUM_LEN 13
static void sum_line(char out[SUM_LEN], const char *p, size_t n)
{
	static const char HEX[] = "0123456789abcdef";
	uint32_t c = crc(p, n);
	memcpy(out, "sum ", 4);
	for (int i = 0; i < 8; i++)
		out[4 + i] = HEX[c >> (28 - 4 * i) & 15];
	out[12] = '\n';
}

/* The text left to read. */
struct cur {
	const char *p, *end;
};

static int is(struct cur *c, const char *w)
{
	size_t n = strlen(w);
	if ((size_t)(c->end - c->p) < n || memcmp(c->p, w, n) != 0)
		return 0;
	c->p += n;
	return 1;
}

/* The digits at the cursor, three at most, and what they say; *plain is cleared for a zero
 * in front of another digit. -1 for no digit. */
static int digits(struct cur *c, int *plain)
{
	const char *s = c->p;
	int v = 0;
	while (c->p < c->end && c->p - s < 3 && *c->p >= '0' && *c->p <= '9')
		v = v * 10 + (*c->p++ - '0');
	if (c->p - s > 1 && *s == '0')
		*plain = 0;
	return c->p == s ? -1 : v;
}

/* One line's cells to its newline: 1 when they are the one spelling of a table, the cells in
 * order with a comma between; 0 with *range set when what stopped the reading is a value its
 * param does not take, or a cell there is none of. */
static int model_cells(struct cur *c, struct table *t, int *range)
{
	int last = -1;
	if (is(c, "\n"))
		return 1;
	do {
		int plain = 1;
		int ch = digits(c, &plain);
		if (ch < 0 || !is(c, ":"))
			return 0;
		int param = digits(c, &plain);
		if (param < 0 || !is(c, "="))
			return 0;
		int v = digits(c, &plain);
		if (v < 0 || !plain)
			return 0;
		if (ch >= HA_CHANNELS || param >= HA_PARAMS || v > top(param)) {
			*range = 1;
			return 0;
		}
		if (ch * HA_PARAMS + param <= last)
			return 0;
		last = ch * HA_PARAMS + param;
		t->v[ch][param] = v;
	} while (is(c, ","));
	return is(c, "\n");
}

/* Six pairs of small hexadecimal digits, a ':' between, a blank after: packed, or 0. */
static uint64_t model_mac(struct cur *c)
{
	uint64_t mac = 0;
	for (int i = 0; i < 18; i++) {
		if (c->p >= c->end)
			return 0;
		char d = *c->p++;
		if (i % 3 == 2) {
			if (d != (i == 17 ? ' ' : ':'))
				return 0;
		} else if (d >= '0' && d <= '9') {
			mac = mac << 4 | (uint64_t)(d - '0');
		} else if (d >= 'a' && d <= 'f') {
			mac = mac << 4 | (uint64_t)(d - 'a' + 10);
		} else {
			return 0;
		}
	}
	return mac;
}

/* The file's text, read by the format. A text whose lines are another spelling is refused,
 * and `either` says that the reason may be a value out of range further on in it: the reader
 * looks at the spelling last. */
static void model_read(const char *text, size_t len, struct model *m)
{
	struct cur c = { text, text + len };
	int plain = 1, range = 0;

	memset(m, 0, sizeof *m);
	none(&m->every);
	m->fault = REAC_HEADAMP_SAVED_DAMAGED;
	if (!is(&c, "reac-pw-headamp "))
		return;
	int version = digits(&c, &plain);
	if (version < 1 || !is(&c, "\n"))
		return;
	if (version != 1) {
		m->fault = REAC_HEADAMP_SAVED_VERSION_OTHER;
		return;
	}
	char sum[SUM_LEN];
	if (c.end - c.p < SUM_LEN)
		return;
	sum_line(sum, text, len - SUM_LEN);
	if (memcmp(c.end - SUM_LEN, sum, SUM_LEN) != 0)
		return;
	c.end -= SUM_LEN;
	int good = plain;
	while (good && is(&c, "box ")) {
		uint64_t mac = model_mac(&c);
		struct table t;
		none(&t);
		good = mac != 0 && m->n < BOXES;
		for (int i = 0; good && i < m->n; i++)
			good = m->mac[i] != mac;
		good = good && model_cells(&c, &t, &range) && count(&t) > 0;
		if (good) {
			m->mac[m->n] = mac;
			m->box[m->n++] = t;
		}
	}
	good = good && is(&c, "conf ") && model_cells(&c, &m->every, &range) && c.p == c.end;
	if (good)
		m->fault = REAC_HEADAMP_SAVED_OK;
	else if (range)
		m->fault = REAC_HEADAMP_SAVED_OUT_OF_RANGE;
	else
		m->either = 1;
}

static int table_same(const struct reac_headamp_cells *c, const struct table *t)
{
	for (int ch = 0; ch < HA_CHANNELS; ch++)
		for (int p = 0; p < HA_PARAMS; p++)
			if (c->set[ch][p] != (t->v[ch][p] >= 0) ||
			    c->value[ch][p] != (t->v[ch][p] >= 0 ? t->v[ch][p] : 0))
				return 0;
	return 1;
}

static int bank_same(const struct reac_headamp_bank *b, const struct model *m)
{
	if (b->n != m->n || !table_same(&b->every, &m->every))
		return 0;
	for (int i = 0; i < m->n; i++)
		if (b->box[i].mac48 != m->mac[i] || !table_same(&b->box[i].own, &m->box[i]))
			return 0;
	return 1;
}

static int cells_valid(const struct reac_headamp_cells *c)
{
	for (int ch = 0; ch < HA_CHANNELS; ch++)
		for (int p = 0; p < HA_PARAMS; p++)
			if (c->set[ch][p] > 1 || c->value[ch][p] > (c->set[ch][p] ? top(p) : 0))
				return 0;
	return 1;
}

/* A bank whose tables, addresses and count are ones a master can be given. */
static int bank_valid(const struct reac_headamp_bank *b)
{
	if (b->n < 0 || b->n > BOXES || !cells_valid(&b->every))
		return 0;
	for (int i = 0; i < b->n; i++) {
		if (!b->box[i].mac48 || b->box[i].mac48 >> 48 || !cells_valid(&b->box[i].own) ||
		    !memchr(b->box[i].own.set, 1, sizeof b->box[i].own.set))
			return 0;
		for (int j = 0; j < i; j++)
			if (b->box[j].mac48 == b->box[i].mac48)
				return 0;
	}
	return 1;
}

static FUZZ_NOINLINE void check_verdict(enum reac_headamp_saved_fault got, const struct model *m)
{
	/* A text is accepted exactly when it is the one spelling of a table, and a refused one
	 * is refused for what is wrong with it: another version before anything else, then the
	 * checksum, then a value out of range.
	 * contract: src/reac_headamp_saved.h:18-30 (the text; one table has one text), :52-58
	 * mutant: src/reac_headamp_saved.c:142 `memcmp(end - sl, sum, sl) != 0` -> `0`
	 * input: gain-56-sum-wrong
	 * mutant: src/reac_headamp_saved.c:133 `version != REAC_HEADAMP_SAVED_VERSION` -> `0`
	 * input: version-two
	 * mutant: src/reac_headamp_saved.c:88 `return REAC_HEADAMP_SAVED_OUT_OF_RANGE;` -> `return REAC_HEADAMP_SAVED_DAMAGED;`
	 * input: gain-56
	 * mutant: src/reac_headamp_saved.c:161 `memcmp(again, text, len) != 0` -> `0`
	 * input: capital-address
	 * mutant: src/reac_headamp_saved.c:37 `0xedb88320u` -> `0xedb88321u`
	 * input: two-boxes
	 * mutant: src/reac_headamp_saved.c:50 `n < 3 && ` -> ``
	 * input: version-0002 */
	if (got != m->fault && !(m->either && got == REAC_HEADAMP_SAVED_OUT_OF_RANGE))
		abort();
}

static FUZZ_NOINLINE void check_refused(const struct reac_headamp_bank *b)
{
	static const struct reac_headamp_bank empty;
	/* Of a refused text nothing is handed on, not the cells before the bad one either.
	 * contract: src/reac_headamp_saved.h:67-68 (no cell of a refused file is ever used)
	 * mutant: src/reac_headamp_saved.c:125 `memset(out, 0, sizeof *out);` -> ``
	 * input: gain-56
	 * mutant: src/reac_headamp_saved.c:150 `return f;` -> `return *out = b, f;`
	 * input: good-then-bad */
	if (memcmp(b, &empty, sizeof empty) != 0)
		abort();
}

static FUZZ_NOINLINE void check_valid(const struct reac_headamp_bank *b)
{
	/* What an accepted text hands on is a table a master can start with: no value a send
	 * table would refuse, no box without an address, none twice, none empty.
	 * contract: src/reac_headamp_saved.h:26-28 (a line for each box a cell was set on)
	 * mutant: src/reac_headamp_saved.c:163 `*out = b;` -> `*out = b; out->n++;`
	 * input: two-boxes */
	if (!bank_valid(b))
		abort();
}

static FUZZ_NOINLINE void check_cells(const struct reac_headamp_bank *b, const struct model *m)
{
	/* The cells handed on are the ones the text names: on the box whose line they are on,
	 * the boxes in the text's order, and the configured ones apart.
	 * contract: src/reac_headamp_saved.h:18-30, :66-67
	 * mutant: src/reac_headamp_saved.c:163 `*out = b;` -> `out->n = b.n; memcpy(out->box, b.box, sizeof b.box);`
	 * input: two-boxes */
	if (!bank_same(b, m))
		abort();
}

static FUZZ_NOINLINE void check_configured(const struct reac_headamp_bank *b,
                                           const struct model *m)
{
	/* The configured table is this start's, for every box. A stored cell stands unless this
	 * start configures that cell and the file was written without it, or with another
	 * value; and a box left with no cell is gone, the others in their order. The same
	 * table a second time changes nothing.
	 * contract: src/reac_headamp_saved.h:80-89
	 * mutant: src/reac_headamp_saved.c:198 `!b->every.set[ch][p] ||` -> `0 ||`
	 * input: configured-new
	 * mutant: src/reac_headamp_saved.c:199 `b->every.value[ch][p] != now.every.value[ch][p]` -> `0`
	 * input: configured-changed
	 * mutant: src/reac_headamp_saved.c:197 `now.every.set[ch][p] &&` -> ``
	 * input: two-boxes
	 * mutant: src/reac_headamp_saved.c:201 `memchr(kept->own.set, 1, sizeof kept->own.set)` -> `1`
	 * input: configured-last-cell */
	if (!bank_same(b, m))
		abort();
}

static FUZZ_NOINLINE void check_written(const struct model *again, const struct reac_headamp_bank *b,
                                        size_t n)
{
	/* What the writer makes of the tables is the one spelling of them: the harness reads the
	 * text as a file, and finds the tables. It ends inside the size every buffer for one has.
	 * contract: src/reac_headamp_saved.h:18-30, :73-77
	 * mutant: src/reac_headamp_saved.c:179 `reac_headamp_asserted_render(&b->every, buf + n, buflen - n)` -> `reac_headamp_asserted_render(&b->box[0].own, buf + n, buflen - n)`
	 * input: first-start
	 * mutant: src/reac_headamp_saved.c:181 `crc32_of(buf, n)` -> `crc32_of(buf, n - 1)`
	 * input: first-start */
	if (n >= REAC_HEADAMP_SAVED_MAX || again->fault != REAC_HEADAMP_SAVED_OK ||
	    !bank_same(b, again))
		abort();
}

/* This start's configured cells over the tables of a text. */
static void model_configure(struct model *m, const struct reac_headamp_setting *conf, int n)
{
	struct table now;
	int kept = 0;

	none(&now);
	for (int i = 0; i < n; i++)
		if (conf[i].ch < HA_CHANNELS && conf[i].param < HA_PARAMS &&
		    conf[i].value <= top(conf[i].param))
			now.v[conf[i].ch][conf[i].param] = conf[i].value;
	for (int i = 0; i < m->n; i++) {
		struct table t = m->box[i];
		for (int c = 0; c < HA_CHANNELS; c++)
			for (int p = 0; p < HA_PARAMS; p++)
				if (now.v[c][p] >= 0 && now.v[c][p] != m->every.v[c][p])
					t.v[c][p] = -1;
		if (!count(&t))
			continue;
		m->mac[kept] = m->mac[i];
		m->box[kept++] = t;
	}
	m->n = kept;
	m->every = now;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	if (size >= FUZZ_INPUT_MAX)
		return 0;
	struct fuzz_in in = fuzz_in(data, size);
	int seal = fuzz_u8(&in) & 1;
	int n_conf = fuzz_u8(&in) % (CONF_MAX + 1);
	struct reac_headamp_setting conf[CONF_MAX];
	for (int i = 0; i < n_conf; i++) {
		conf[i].ch = fuzz_u8(&in) % 64;
		conf[i].param = fuzz_u8(&in) % 4;
		conf[i].value = fuzz_u8(&in) % 64;
	}

	const uint8_t *own;
	size_t len = fuzz_take(&in, in.n, &own);
	char *text = malloc(len + SUM_LEN);
	struct reac_headamp_bank *b = malloc(sizeof *b);
	struct model *m = malloc(sizeof *m);
	char *again = malloc(REAC_HEADAMP_SAVED_MAX);
	/* not a property: the harness's own allocation failed */
	if (!text || !b || !m || !again)
		abort();
	if (len)
		memcpy(text, own, len);
	if (seal) {
		sum_line(text + len, text, len);
		len += SUM_LEN;
	}
	/* the reader is given an allocation of the text's own length */
	uint8_t *exact = fuzz_dup(text, len);

	model_read(text, len, m);
	memset(b, 0xa5, sizeof *b);
	enum reac_headamp_saved_fault got = reac_headamp_saved_parse((const char *)exact, len, b);
	check_verdict(got, m);
	if (got == REAC_HEADAMP_SAVED_OK) {
		check_valid(b);
		check_cells(b, m);
	} else {
		check_refused(b);
		memset(m, 0, sizeof *m);
		none(&m->every);
	}

	/* two starts with this configuration */
	model_configure(m, conf, n_conf);
	for (int i = 0; i < 2; i++) {
		reac_headamp_saved_configure(b, conf, n_conf);
		check_configured(b, m);
	}
	size_t n = reac_headamp_saved_render(b, again, REAC_HEADAMP_SAVED_MAX);
	model_read(again, n < REAC_HEADAMP_SAVED_MAX ? n : 0, m);
	check_written(m, b, n);

	free(exact);
	free(again);
	free(m);
	free(b);
	free(text);
	return 0;
}
