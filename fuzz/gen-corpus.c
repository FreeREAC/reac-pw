// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>

/* THE SEED CORPUS OF fuzz/, WRITTEN FROM THIS FILE ALONE (make fuzz-corpus; make
 * fuzz-corpus-check compares). Each seed is spelled in the input grammar its harness's
 * header documents, by the helpers below, and named for what it carries; the names are
 * the `input:` lines of the records. Nothing here reads a network, a capture or the
 * clock, so the corpus is the same bytes on every machine.
 *
 * Usage: gen-corpus <directory>   (writes <directory>/<harness>/<seed>) */
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static const char *g_dir;

struct g {
	uint8_t b[16384];
	size_t n;
};

static void put8(struct g *g, unsigned v)
{
	if (g->n < sizeof g->b)
		g->b[g->n++] = (uint8_t)v;
}

static void put16(struct g *g, unsigned v)
{
	put8(g, v & 0xff);
	put8(g, v >> 8 & 0xff);
}

static void put32(struct g *g, uint32_t v)
{
	put16(g, v & 0xffff);
	put16(g, v >> 16);
}

static void puts_(struct g *g, const char *s)
{
	while (*s)
		put8(g, (uint8_t)*s++);
}


static int g_failed;

static void emit(const char *harness, const char *name, const struct g *g)
{
	char path[512];
	snprintf(path, sizeof path, "%s/%s", g_dir, harness);
	if (mkdir(path, 0755) != 0 && errno != EEXIST) {
		perror(path);
		g_failed = 1;
		return;
	}
	snprintf(path, sizeof path, "%s/%s/%s", g_dir, harness, name);
	FILE *f = fopen(path, "wb");
	if (!f || fwrite(g->b, 1, g->n, f) != g->n || fclose(f) != 0) {
		perror(path);
		g_failed = 1;
	}
}

/* ---- fuzz_pin: [flags][spec] ---------------------------------------------------------- */

static void pin(const char *name, unsigned flags, const char *spec)
{
	struct g g = { .n = 0 };
	put8(&g, flags);
	puts_(&g, spec);
	emit("pin", name, &g);
}

static void gen_pin(void)
{
	pin("s1608-left", 0, "s1608:Left");
	pin("s0808", 0, "s0808");
	pin("prefix-s16", 0, "s16:Stage");
	pin("s1608-empty-label", 0, "s1608:");
	pin("s4000s-0832-colons", 0, "s4000s-0832:Stage: left");
	pin("unknown-model", 0, "s9999:x");
	pin("token-with-more", 0, "s1608x");
	pin("colon-only", 0, ":Label");
	pin("empty", 0, "");
	pin("null-spec", 1, "s1608");
	pin("null-outs", 6, "s1608:Left");
}

/* ---- the Props object of fuzz/pod.h --------------------------------------------------- */

/* A Props object with one SPA_PROP_params Struct of `count` pods; the pods follow. */
static void props(struct g *g, unsigned shape, unsigned count)
{
	put8(g, shape);
	put8(g, 1);       /* one property */
	put8(g, 1);       /* SPA_PROP_params, a Struct */
	put8(g, count);
}

/* the pods, as ent_build reads them */
static void hkey(struct g *g, unsigned ch, unsigned param)
{
	put8(g, 0);
	put8(g, ch);
	put8(g, param);
}

static void voc(struct g *g, unsigned i)
{
	put8(g, 1);
	put8(g, i);
}

static void vint(struct g *g, int32_t v)
{
	put8(g, 2);
	put8(g, 1);
	put32(g, (uint32_t)v);
}

static void vflt(struct g *g, float v)
{
	uint32_t bits;
	memcpy(&bits, &v, 4);
	put8(g, 3);
	put8(g, 1);
	put32(g, bits);
}

static void vbool(struct g *g, unsigned v)
{
	put8(g, 4);
	put8(g, v);
}

/* the byte after the object: no overwrite */
static void tail(struct g *g)
{
	put8(g, 0);
}

/* The vocabulary of ent_build's kind 1, by index. */
enum { V_RATE, V_ROLE, V_HA_PREFIX, V_RATE_SP, V_RATE_UP, V_OTHER, V_HA_NODOT, V_ROLE_X,
       V_RAT };
/* The params of ent_headamp_key, by index; | 0x80 leaves the '.' out. */
enum { P_PHANTOM, P_PAD, P_SENS, P_PAD_UP, P_SENSX, P_EMPTY, P_PHANTOM_X, P_SENS_SP };
/* The odd channels of ent_headamp_key: a channel byte of 200 or more picks odd_ch[c % 14]. */
#define CH_MINUS_ONE 210
#define CH_PLUS_THREE 211
#define CH_HEX_ONE 208

/* ---- fuzz_headamp: [flags][cap][object] ------------------------------------------------ */

static void gen_headamp(void)
{
	struct g g;

	g.n = 0;
	put8(&g, 0);
	put8(&g, 8);
	props(&g, 0, 12);
	hkey(&g, 5, P_PHANTOM); vint(&g, 1);
	hkey(&g, 5, P_SENS); vint(&g, 0x10);
	hkey(&g, 6, P_PAD); vbool(&g, 1);
	voc(&g, V_OTHER); vint(&g, 99);
	hkey(&g, 48, P_PHANTOM); vint(&g, 1);
	hkey(&g, 7, P_SENS); vint(&g, 0x38);
	tail(&g);
	emit("headamp", "cells-and-refusals", &g);

	g.n = 0;
	put8(&g, 0);
	put8(&g, 1);
	props(&g, 0, 4);
	hkey(&g, 1, P_PHANTOM); vint(&g, 1);
	hkey(&g, 2, P_PHANTOM); vint(&g, 1);
	tail(&g);
	emit("headamp", "cap-one-two-cells", &g);

	g.n = 0;
	put8(&g, 0);
	put8(&g, 8);
	props(&g, 0, 2);
	hkey(&g, 48, P_PHANTOM); vint(&g, 1);
	tail(&g);
	emit("headamp", "channel-48", &g);

	g.n = 0;
	put8(&g, 0);
	put8(&g, 8);
	props(&g, 0, 2);
	hkey(&g, 3, P_PHANTOM); vint(&g, 2);
	tail(&g);
	emit("headamp", "phantom-two", &g);

	g.n = 0;
	put8(&g, 0);
	put8(&g, 8);
	props(&g, 0, 2);
	hkey(&g, 3, P_PHANTOM); vint(&g, 256);
	tail(&g);
	emit("headamp", "phantom-256", &g);

	g.n = 0;
	put8(&g, 0);
	put8(&g, 8);
	props(&g, 0, 4);
	hkey(&g, 3, P_SENS); vint(&g, 0x37);
	hkey(&g, 4, P_SENS); vflt(&g, 255.5f);
	tail(&g);
	emit("headamp", "sens-edges", &g);

	g.n = 0;
	put8(&g, 0);
	put8(&g, 8);
	props(&g, 0, 2);
	hkey(&g, CH_HEX_ONE, P_PHANTOM); vint(&g, 1);
	tail(&g);
	emit("headamp", "hex-channel", &g);

	g.n = 0;
	put8(&g, 0);
	put8(&g, 8);
	props(&g, 0, 6);
	hkey(&g, 3, P_SENSX); vint(&g, 1);
	hkey(&g, 48, P_PHANTOM); vint(&g, 1);
	hkey(&g, 2, P_PHANTOM); vint(&g, 1);
	tail(&g);
	emit("headamp", "refusal-order", &g);

	g.n = 0;
	put8(&g, 0);
	put8(&g, 8);
	props(&g, 0, 4);
	hkey(&g, 3, P_SENSX); vint(&g, 1);
	hkey(&g, 48, P_PHANTOM); vint(&g, 1);
	tail(&g);
	emit("headamp", "refused-only", &g);

	g.n = 0;
	put8(&g, 0);
	put8(&g, 8);
	props(&g, 6, 2);
	hkey(&g, 1, P_PHANTOM); vint(&g, 1);
	tail(&g);
	emit("headamp", "not-props", &g);

	g.n = 0;
	put8(&g, 0);
	put8(&g, 8);
	put8(&g, 0);
	put8(&g, 1);
	put8(&g, 0x11);   /* SPA_PROP_params whose value is an Int */
	tail(&g);
	emit("headamp", "params-not-a-struct", &g);

	g.n = 0;
	put8(&g, 1);
	put8(&g, 8);
	props(&g, 0, 2);
	hkey(&g, 1, P_PHANTOM); vint(&g, 1);
	tail(&g);
	emit("headamp", "null-object", &g);

	g.n = 0;
	put8(&g, 0);
	put8(&g, 8);
	props(&g, 0, 8);
	hkey(&g, 4, P_PHANTOM); vflt(&g, 0.49999997f);
	hkey(&g, 8, P_SENS); vflt(&g, 12.4f);
	hkey(&g, 5, P_PHANTOM);
	put8(&g, 3); put8(&g, 254);   /* a NaN */
	hkey(&g, CH_PLUS_THREE, P_PAD); vflt(&g, 1.0f);
	tail(&g);
	emit("headamp", "float-cells", &g);

	/* a key slot holding a non-String re-syncs on the next String; and pods of every
	 * other shape */
	g.n = 0;
	put8(&g, 0);
	put8(&g, 9);
	props(&g, 0, 16);
	vint(&g, 1234);
	hkey(&g, 3, P_PHANTOM); vint(&g, 1);
	put8(&g, 5); put8(&g, 5); puts_(&g, "abcde");       /* a String of raw bytes */
	put8(&g, 6); put8(&g, 0); put32(&g, 1); put32(&g, 0);   /* a Long */
	put8(&g, 7); put8(&g, 8); put8(&g, 3); puts_(&g, "abc");   /* String type, size 3 */
	put8(&g, 8); put8(&g, 3);                         /* a String with no body */
	put8(&g, 9);                                      /* a Struct */
	hkey(&g, 9, P_PAD | 0x80); vint(&g, 1);
	hkey(&g, CH_MINUS_ONE, P_PAD); vint(&g, 1);
	voc(&g, V_HA_PREFIX); vint(&g, 1);
	put8(&g, 135); put8(&g, 4); puts_(&g, "abcd");   /* a String with no NUL */
	tail(&g);
	emit("headamp", "pods-of-every-shape", &g);

	g.n = 0;
	put8(&g, 0);
	put8(&g, 8);
	props(&g, 0, 4);
	hkey(&g, 1, P_PHANTOM); vint(&g, 1);
	hkey(&g, 2, P_SENS); vint(&g, 5);
	put8(&g, 15); put16(&g, 20); put8(&g, 4); put32(&g, 0xffffffffu);
	emit("headamp", "overwritten", &g);

	/* a head-amp key whose value is no number */
	g.n = 0;
	put8(&g, 0);
	put8(&g, 8);
	props(&g, 0, 2);
	hkey(&g, 3, P_PHANTOM); voc(&g, V_OTHER);
	tail(&g);
	emit("headamp", "value-a-string", &g);
}

/* A Props object whose params Struct is one key and one value; `shape` 6 is PropInfo. */
struct kv {
	int key;           /* a vocabulary index, or -1 for none */
	int kind;          /* 'i' Int, 'f' Float, 'b' Bool, 's' a String */
	int32_t i;
	float f;
	const char *s;
};

static void kvs(struct g *g, unsigned shape, const struct kv *p, int n)
{
	props(g, shape, (unsigned)(2 * n));
	for (int k = 0; k < n; k++) {
		voc(g, (unsigned)p[k].key);
		switch (p[k].kind) {
		case 'i': vint(g, p[k].i); break;
		case 'f': vflt(g, p[k].f); break;
		case 'b': vbool(g, (unsigned)p[k].i); break;
		default:
			put8(g, 5);
			put8(g, (unsigned)strlen(p[k].s));
			puts_(g, p[k].s);
			break;
		}
	}
	tail(g);
}

static void params_int(struct g *g)
{
	put8(g, 0);
	put8(g, 1);
	put8(g, 0x11);
	tail(g);
}

/* ---- fuzz_saved: [flags][cells][channel, param, value]...[text] ------------------------ */

#define SEALED 1            /* the harness ends the text with its checksum */
#define BOX_1 "box 00:40:ab:01:02:03 "
#define BOX_2 "box 00:40:ab:0a:0b:0c "
#define FILE_1 "reac-pw-headamp 1\n"

/* One configured cell, or none with a param of -1. */
struct conf {
	int ch, param, value;
};
static const struct conf NO_CONF = { 0, -1, 0 };

static void saved(const char *name, unsigned flags, struct conf a, struct conf b, const char *text)
{
	struct g g = { .n = 0 };
	put8(&g, flags);
	put8(&g, (unsigned)((a.param >= 0) + (b.param >= 0)));
	for (int i = 0; i < 2; i++) {
		const struct conf c = i ? b : a;
		if (c.param < 0)
			continue;
		put8(&g, (unsigned)c.ch);
		put8(&g, (unsigned)c.param);
		put8(&g, (unsigned)c.value);
	}
	puts_(&g, text);
	emit("saved", name, &g);
}

/* A file of `n` boxes, a cell on each. */
static void saved_boxes(const char *name, int n)
{
	char text[1024];
	size_t at = (size_t)snprintf(text, sizeof text, FILE_1);
	for (int i = 1; i <= n; i++)
		at += (size_t)snprintf(text + at, sizeof text - at, "box 00:40:ab:00:00:%02x 35:0=1\n", i);
	snprintf(text + at, sizeof text - at, "conf \n");
	saved(name, SEALED, NO_CONF, NO_CONF, text);
}

static void gen_saved(void)
{
	const struct conf no = NO_CONF;
	static const char TWO[] = FILE_1 BOX_1 "35:0=1,35:2=42,36:1=0\n" BOX_2 "35:0=0\nconf 35:2=20\n";

	/* a file of two boxes and a configured gain, started with nothing configured; the same
	 * with one bit of a value changed after the sum was made; and cut short by a byte */
	saved("two-boxes", SEALED, no, no, TWO);
	saved("one-bit", 0, no, no,
	      FILE_1 BOX_1 "35:0=0,35:2=42,36:1=0\n" BOX_2 "35:0=0\nconf 35:2=20\nsum 1a08ad6d\n");
	saved("cut-short", 0, no, no,
	      FILE_1 BOX_1 "35:0=1,35:2=42,36:1=0\n" BOX_2 "35:0=0\nconf 35:2=20\nsum 1a08ad6d");
	saved_boxes("eight-boxes", 8);
	saved_boxes("nine-boxes", 9);

	/* no file yet, and two configured cells; and a file that is not this daemon's */
	saved("first-start", 0, (struct conf){ 35, 2, 20 }, (struct conf){ 41, 1, 1 }, "");
	saved("not-ours", SEALED, no, no, "another-daemon 1\nconf \n");
	saved("no-version", SEALED, no, no, "reac-pw-headamp \nconf \n");
	saved("version-two", SEALED, no, no, "reac-pw-headamp 2\nconf \n");
	saved("version-01", SEALED, no, no, "reac-pw-headamp 01\nconf \n");
	saved("version-0002", SEALED, no, no, "reac-pw-headamp 0002\nconf \n");
	saved("only-a-version", 0, no, no, FILE_1);

	/* values a send table refuses, the first also in a file whose sum is wrong: then the
	 * sum is what is said */
	saved("gain-56", SEALED, no, no, FILE_1 BOX_1 "35:2=56\nconf \n");
	saved("gain-56-sum-wrong", 0, no, no, FILE_1 BOX_1 "35:2=56\nconf \nsum 00000000\n");
	saved("pad-two", SEALED, no, no, FILE_1 BOX_1 "35:1=2\nconf \n");
	saved("channel-48", SEALED, no, no, FILE_1 BOX_1 "48:0=1\nconf \n");
	saved("param-three", SEALED, no, no, FILE_1 BOX_1 "35:3=1\nconf \n");
	saved("value-257", SEALED, no, no, FILE_1 BOX_1 "35:0=257\nconf \n");
	saved("value-1000", SEALED, no, no, FILE_1 BOX_1 "35:0=1000\nconf \n");
	saved("configured-gain-56", SEALED, no, no, FILE_1 "conf 35:2=56\n");
	saved("good-then-bad", SEALED, no, no, FILE_1 BOX_1 "35:0=1\n" BOX_2 "35:2=56\nconf \n");

	/* other spellings of a table: each is refused */
	saved("capital-address", SEALED, no, no, FILE_1 "box 00:40:AB:01:02:03 35:0=1\nconf \n");
	saved("address-with-dashes", SEALED, no, no, FILE_1 "box 00-40-ab-01-02-03 35:0=1\nconf \n");
	saved("no-address", SEALED, no, no, FILE_1 "box 00:00:00:00:00:00 35:0=1\nconf \n");
	saved("address-cut-short", SEALED, no, no, FILE_1 "box 00:40:ab");
	saved("box-twice", SEALED, no, no, FILE_1 BOX_1 "35:0=1\n" BOX_1 "36:0=1\nconf \n");
	saved("box-with-no-cell", SEALED, no, no, FILE_1 BOX_1 "\nconf \n");
	saved("cells-out-of-order", SEALED, no, no, FILE_1 BOX_1 "36:0=1,35:0=1\nconf \n");
	saved("cell-twice", SEALED, no, no, FILE_1 BOX_1 "35:0=0,35:0=1\nconf \n");
	saved("leading-zero", SEALED, no, no, FILE_1 BOX_1 "035:0=1\nconf \n");
	saved("comma-at-the-end", SEALED, no, no, FILE_1 BOX_1 "35:0=1,\nconf \n");
	saved("no-value", SEALED, no, no, FILE_1 BOX_1 "35:0=\nconf \n");
	saved("no-param", SEALED, no, no, FILE_1 BOX_1 "35:=1\nconf \n");
	saved("no-channel", SEALED, no, no, FILE_1 BOX_1 ":0=1\nconf \n");
	saved("no-configured-line", SEALED, no, no, FILE_1 BOX_1 "35:0=1\n");
	saved("a-line-after", SEALED, no, no, FILE_1 BOX_1 "35:0=1\nconf \nmore\n");
	saved("no-newline", SEALED, no, no, FILE_1 BOX_1 "35:0=1\nconf 35:0=1");

	/* who wins. 48 V is stored on for the first box and off for the second; the start
	 * configures it off for the first time, or on where it was off, or as it was; it takes
	 * the last cell a box had; and it names a cell no table has, and one cell twice */
	saved("configured-new", SEALED, (struct conf){ 35, 0, 0 }, no, TWO);
	saved("configured-changed", SEALED, (struct conf){ 35, 2, 7 }, no, TWO);
	saved("configured-changed-second", SEALED, (struct conf){ 36, 0, 1 }, no,
	      FILE_1 BOX_1 "35:0=1\n" BOX_2 "36:0=0\nconf \n");
	saved("configured-as-it-was", SEALED, (struct conf){ 35, 2, 20 }, no, TWO);
	saved("configured-last-cell", SEALED, (struct conf){ 35, 0, 1 }, no,
	      FILE_1 BOX_1 "35:0=0\n" BOX_2 "36:0=1\nconf \n");
	saved("configured-no-such-cell", SEALED, (struct conf){ 48, 0, 1 }, (struct conf){ 35, 2, 56 }, TWO);
	saved("configured-twice", SEALED, (struct conf){ 40, 2, 3 }, (struct conf){ 40, 2, 9 }, TWO);
}

/* ---- fuzz_rate: [flags][mask][buflen][u32 other][object] ------------------------------- */

static void rate(const char *name, unsigned flags, unsigned mask, unsigned buflen,
                 uint32_t other, unsigned shape, const struct kv *p, int n)
{
	struct g g = { .n = 0 };
	put8(&g, flags);
	put8(&g, mask);
	put8(&g, buflen);
	put32(&g, other);
	if (n < 0)
		params_int(&g);
	else
		kvs(&g, shape, p, n);
	emit("rate", name, &g);
}

static void gen_rate(void)
{
	const struct kv r48[] = { { V_RATE, 'i', 48000, 0, 0 } };
	const struct kv r96[] = { { V_RATE, 'i', 96000, 0, 0 } };
	const struct kv r44[] = { { V_RATE, 'i', 44100, 0, 0 } };
	const struct kv neg[] = { { V_RATE, 'f', 0, -0.7f, 0 } };
	const struct kv after[] = { { V_OTHER, 'i', 7, 0, 0 }, { V_RATE, 'i', 48000, 0, 0 } };
	const struct kv huge[] = { { V_RATE, 'f', 0, -1e10f, 0 } };
	const struct kv boolv[] = { { V_RATE, 'b', 1, 0, 0 } };
	const struct kv near[] = { { V_RAT, 'i', 48000, 0, 0 }, { V_RATE_SP, 'i', 1, 0, 0 },
	                           { V_RATE_UP, 'i', 1, 0, 0 } };
	const struct kv half[] = { { V_RATE, 'f', 0, 47999.5f, 0 } };
	const struct kv first[] = { { V_RATE, 'i', 44100, 0, 0 }, { V_RATE, 'i', 96000, 0, 0 } };
	const struct kv str[] = { { V_RATE, 's', 0, 0, "48000" } };
	const struct kv inf[] = { { V_RATE, 'f', 0, __builtin_inff(), 0 } };
	rate("rate-48000", 0, 7, 3, 44100, 0, r48, 1);
	rate("rate-96000", 0, 7, 20, 96000, 0, r96, 1);
	rate("rate-44100", 0, 7, 0, 44100, 0, r44, 1);
	rate("rate-not-drivable", 0, 5, 20, 1, 0, r48, 1);
	rate("slave-asks-48000", 2, 7, 6, 48000, 0, r48, 1);
	rate("rate-float-negative", 0, 7, 8, 0, 0, neg, 1);
	rate("rate-after-other-key", 0, 2, 8, 0, 0, after, 2);
	rate("rate-float-huge", 0, 7, 8, 0, 0, huge, 1);
	rate("rate-float-infinite", 0, 7, 8, 0, 0, inf, 1);
	rate("rate-bool", 0, 7, 8, 0, 0, boolv, 1);
	rate("rate-string", 0, 7, 8, 0, 0, str, 1);
	rate("not-props-rate", 0, 7, 8, 0, 6, r48, 1);
	rate("params-not-a-struct", 0, 7, 8, 0, 0, NULL, -1);
	rate("near-keys", 0, 7, 8, 0, 0, near, 3);
	rate("rate-float-half", 0, 3, 23, 0, 0, half, 1);
	rate("rate-first-wins", 1, 0, 1, 48000, 0, first, 2);
}

/* ---- fuzz_role: [flags][object] -------------------------------------------------------- */

static void role(const char *name, unsigned flags, unsigned shape, const struct kv *p, int n)
{
	struct g g = { .n = 0 };
	put8(&g, flags);
	if (n < 0)
		params_int(&g);
	else
		kvs(&g, shape, p, n);
	emit("role", name, &g);
}

static void gen_role(void)
{
	const struct kv m[] = { { V_ROLE, 'i', 0, 0, 0 } };
	const struct kv s[] = { { V_ROLE, 'f', 0, 1.0f, 0 } };
	const struct kv below[] = { { V_ROLE, 'f', 0, 0.49999997f, 0 } };
	const struct kv two[] = { { V_ROLE, 'i', 2, 0, 0 } };
	const struct kv neg[] = { { V_ROLE, 'f', 0, -0.7f, 0 } };
	const struct kv one[] = { { V_ROLE, 'i', 1, 0, 0 } };
	const struct kv near[] = { { V_ROLE_X, 'i', 1, 0, 0 }, { V_RATE, 'i', 1, 0, 0 } };
	const struct kv str[] = { { V_ROLE, 's', 0, 0, "master" } };
	role("role-master", 0, 0, m, 1);
	role("role-slave-float", 2, 0, s, 1);
	role("role-float-below-half", 2, 0, below, 1);
	role("role-two", 0, 0, two, 1);
	role("role-float-negative", 0, 0, neg, 1);
	role("not-props-role", 0, 6, one, 1);
	role("params-not-a-struct", 0, 0, NULL, -1);
	role("near-role-keys", 0, 0, near, 2);
	role("role-string", 0, 0, str, 1);
	role("null-object", 1, 0, one, 1);
	{
		const struct kv nan[] = { { V_ROLE, 'f', 0, __builtin_nanf(""), 0 } };
		role("role-nan", 0, 0, nan, 1);
	}
}

/* ---- fuzz_qdisc: [reads] then per read [ifindex][flags][errno][end errno][chunks] -------- */

/* ---- qdisc: the catch-up budget, [u8 budgets][u32 lead][u8 fps selector]... ---- */
static void qbudget(struct g *g, unsigned lead_us, unsigned fps_sel)
{
	put32(g, lead_us);
	put8(g, fps_sel);
}
static void gen_qdisc(void)
{
	struct g g;

	/* the shipped lead at the two rig rates */
	g.n = 0;
	put8(&g, 2);
	qbudget(&g, 2500, 0);
	qbudget(&g, 2500, 1);
	emit("qdisc", "lead-2500-at-8000", &g);

	/* a lead at and inside the qdisc's delta: no repayable debt, the floor of 1 */
	g.n = 0;
	put8(&g, 3);
	qbudget(&g, 300, 0);
	qbudget(&g, 50, 0);
	qbudget(&g, 400, 1);
	emit("qdisc", "lead-inside-delta", &g);

	g.n = 0;
	put8(&g, 1);
	qbudget(&g, 2500, 2);
	emit("qdisc", "no-rate", &g);

	g.n = 0;
	put8(&g, 1);
	qbudget(&g, 2500, 3);
	emit("qdisc", "negative-rate", &g);

	/* the ceiling: the largest lead at the largest rate */
	g.n = 0;
	put8(&g, 2);
	qbudget(&g, 0xffffffffu, 5);
	qbudget(&g, 0xffffffffu, 4);
	emit("qdisc", "lead-max-at-max-rate", &g);

	/* a lead past what 16 bits hold, below the ceiling */
	g.n = 0;
	put8(&g, 1);
	qbudget(&g, 100000, 0);
	emit("qdisc", "lead-past-16-bits", &g);

	/* a 96 kHz segment at the shipped lead, and no budget at all */
	g.n = 0;
	put8(&g, 1);
	qbudget(&g, 2500, 4);
	emit("qdisc", "lead-2500-at-96k", &g);

	g.n = 0;
	put8(&g, 0);
	emit("qdisc", "no-budget", &g);
}

/* ---- fuzz_link: operations, each [op] then its fields and the kernel ------------------- */

/* The texts of fuzz_link.c's `texts`, by index. */
enum { T_EMPTY, T_SERVED, T_MINTED, T_HOST, T_PREFIX, T_SERVED2, T_REACPW, T_VLAN, T_VETH,
       T_VLANX, T_VLA };
/* attribute kinds of msg_build */
enum { A_ALIAS, A_LONG_ALIAS, A_KIND, A_KIND_DATA, A_IFNAME, A_OTHER };

/* the attribute byte of `type` holding text `t`; `bare` leaves its NUL off */
static void lattr(struct g *g, unsigned type, unsigned t, int bare)
{
	for (unsigned a = 0; a < 128; a++)
		if (a % 6 == type && (a >> 3) % 11 == t) {
			put8(g, a | (bare ? 0x80u : 0));
			return;
		}
}

/* the kernel of one operation: no failure, ENOBUFS once the replies end, `n` chunks */
static void lkernel(struct g *g, unsigned flags, unsigned n)
{
	put8(g, flags);
	put8(g, 0);
	put8(g, 0);
	put8(g, n);
}

/* a chunk holding one RTM_NEWLINK with `nattr` attributes to follow */
static void lnewlink(struct g *g, unsigned nattr)
{
	put8(g, 0);
	put8(g, 1);
	put8(g, 0);
	put8(g, nattr);
}

/* a chunk holding one ACK */
static void lack(struct g *g)
{
	put8(g, 0);
	put8(g, 1);
	put8(g, 1);
}

/* a chunk holding one error, by msg_build's code byte */
static void lerror(struct g *g, unsigned c)
{
	put8(g, 0);
	put8(g, 1);
	put8(g, 2);
	put8(g, c);
}

static void lread(struct g *g, unsigned name, unsigned kc, unsigned ac)
{
	put8(g, 0);
	put8(g, name);
	put8(g, kc);
	put8(g, ac);
}

static void lmark(struct g *g, unsigned name)
{
	put8(g, 2);
	put8(g, name);
}

static void gen_link(void)
{
	struct g g;

	g.n = 0;
	lread(&g, 3, 20, 30);
	lkernel(&g, 0, 1);
	lnewlink(&g, 1); lattr(&g, A_ALIAS, T_SERVED, 0);
	emit("link", "read-served", &g);

	g.n = 0;
	lread(&g, 4, 20, 30);
	lkernel(&g, 0, 1);
	lnewlink(&g, 2); lattr(&g, A_KIND_DATA, T_VLAN, 0); lattr(&g, A_ALIAS, T_HOST, 0);
	emit("link", "read-vlan-with-data", &g);

	g.n = 0;
	lread(&g, 5, 10, 10);
	lkernel(&g, 0, 1);
	lnewlink(&g, 1); lattr(&g, A_IFNAME, T_EMPTY, 0);
	emit("link", "read-plain-nic", &g);

	g.n = 0;
	lread(&g, 5, 10, 10);
	lkernel(&g, 0, 1);
	lerror(&g, 192);   /* -EPERM, cut after its code */
	emit("link", "read-error-short", &g);

	/* a message of another type whose length is not padded ends the chunk */
	g.n = 0;
	lread(&g, 5, 10, 10);
	lkernel(&g, 0, 1);
	put8(&g, 1);
	put16(&g, 21);
	put32(&g, 21); put16(&g, 20); put16(&g, 0); put32(&g, 1); put32(&g, 0);
	puts_(&g, "abcde");
	emit("link", "read-unpadded-last", &g);

	g.n = 0;
	lread(&g, 6, 10, 20);
	lkernel(&g, 0, 1);
	put8(&g, 0); put8(&g, 2); put8(&g, 4);
	put8(&g, 0); put8(&g, 1); lattr(&g, A_ALIAS, T_HOST, 0);
	emit("link", "read-after-other", &g);

	g.n = 0;
	lread(&g, 7, 4, 10);
	lkernel(&g, 0, 1);
	lnewlink(&g, 3); lattr(&g, A_ALIAS, T_HOST, 0); lattr(&g, A_KIND, T_VLANX, 0);
	lattr(&g, A_LONG_ALIAS, T_EMPTY, 0);
	emit("link", "read-long-alias", &g);

	g.n = 0;
	lread(&g, 7, 20, 10);
	lkernel(&g, 0, 1);
	lnewlink(&g, 1); lattr(&g, A_ALIAS, T_HOST, 0);
	emit("link", "read-alias-fills-buffer", &g);

	/* no name, no index, then a socket and a send that fail */
	g.n = 0;
	lread(&g, 255, 5, 5);
	lkernel(&g, 0, 0);
	lread(&g, 15, 5, 5);
	lkernel(&g, 0, 0);
	lread(&g, 8, 5, 5);
	lkernel(&g, 1, 0);
	lread(&g, 8, 5, 5);
	lkernel(&g, 2, 0);
	emit("link", "read-refused", &g);

	g.n = 0;
	put8(&g, 1); put8(&g, 15); put8(&g, T_SERVED);
	lkernel(&g, 0, 0);
	emit("link", "write-no-index", &g);

	g.n = 0;
	put8(&g, 1); put8(&g, 3); put8(&g, 0x80); put16(&g, 256);
	for (int i = 0; i < 256; i++)
		put8(&g, 'b');
	lkernel(&g, 0, 1);
	lack(&g);
	put8(&g, 1); put8(&g, 3); put8(&g, 0x80); put16(&g, 255);
	for (int i = 0; i < 255; i++)
		put8(&g, 'b');
	lkernel(&g, 0, 1);
	lack(&g);
	emit("link", "write-alias-256", &g);

	g.n = 0;
	put8(&g, 1); put8(&g, 3); put8(&g, T_SERVED);
	lkernel(&g, 0, 1);
	lerror(&g, 0);   /* -EPERM */
	emit("link", "write-refused", &g);

	g.n = 0;
	lmark(&g, 3);
	lkernel(&g, 0, 2);
	lnewlink(&g, 0);
	lack(&g);
	emit("link", "mark-plain-nic", &g);

	g.n = 0;
	lmark(&g, 3);
	lkernel(&g, 0, 2);
	lnewlink(&g, 0);
	lerror(&g, 0);
	emit("link", "mark-write-refused", &g);

	g.n = 0;
	lmark(&g, 4);
	lkernel(&g, 0, 1);
	lnewlink(&g, 2); lattr(&g, A_ALIAS, T_MINTED, 0); lattr(&g, A_KIND, T_VLAN, 0);
	lmark(&g, 5);
	lkernel(&g, 0, 1);
	lnewlink(&g, 1); lattr(&g, A_KIND, T_VLAN, 0);
	lmark(&g, 6);
	lkernel(&g, 0, 1);
	lnewlink(&g, 1); lattr(&g, A_ALIAS, T_HOST, 0);
	emit("link", "mark-minted-vlan", &g);

	g.n = 0;
	for (int k = 0; k < 2; k++) {
		lmark(&g, 3);
		lkernel(&g, 0, 2);
		lnewlink(&g, 0);
		lack(&g);
	}
	emit("link", "mark-twice", &g);

	g.n = 0;
	lmark(&g, 3);
	lkernel(&g, 0, 2);
	lnewlink(&g, 0);
	lack(&g);
	lmark(&g, 4);
	lkernel(&g, 0, 1);
	lnewlink(&g, 1); lattr(&g, A_ALIAS, T_SERVED, 0);
	put8(&g, 3);
	lkernel(&g, 0, 3);
	lnewlink(&g, 1); lattr(&g, A_ALIAS, T_HOST, 0);
	lnewlink(&g, 1); lattr(&g, A_ALIAS, T_SERVED, 0);
	lack(&g);
	emit("link", "unmark-after-host-renamed", &g);

	g.n = 0;
	for (unsigned k = 0, n = 0; n < 40; k++) {
		if (k % 16 == 15)
			continue;
		lmark(&g, k);
		lkernel(&g, 0, 2);
		lnewlink(&g, 0);
		lack(&g);
		n++;
	}
	emit("link", "mark-forty", &g);
	/* then the unmark: a read of each of the 32 marks kept, every one of them sent */
	put8(&g, 3);
	lkernel(&g, 0, 0);
	emit("link", "unmark-forty", &g);

	g.n = 0;
	{
		static const unsigned pairs[][2] = {
			{ T_EMPTY, T_SERVED }, { T_EMPTY, T_REACPW }, { T_VLA, T_EMPTY },
			{ T_VLANX, T_EMPTY }, { T_VLAN, T_EMPTY }, { T_EMPTY, T_HOST },
			{ T_VETH, T_EMPTY }, { T_EMPTY, T_PREFIX }, { T_VLAN, T_SERVED2 },
		};
		for (size_t i = 0; i < sizeof pairs / sizeof pairs[0]; i++) {
			put8(&g, 4);
			put8(&g, pairs[i][0]);
			put8(&g, pairs[i][1]);
		}
	}
	emit("link", "decide-all", &g);

	g.n = 0;
	put8(&g, 5); put8(&g, 0);
	put8(&g, 5); put8(&g, 2);
	put8(&g, 5); put8(&g, 1);
	lmark(&g, 255);
	lkernel(&g, 0, 0);
	emit("link", "mark-refused", &g);

	/* a mark whose read fails, an unmark whose reads fail, a write answered with a link */
	g.n = 0;
	lmark(&g, 3);
	lkernel(&g, 1, 0);
	lmark(&g, 4);
	lkernel(&g, 0, 2);
	lnewlink(&g, 0);
	lack(&g);
	put8(&g, 3);
	lkernel(&g, 1, 0);
	put8(&g, 1); put8(&g, 5); put8(&g, T_HOST);
	lkernel(&g, 0, 1);
	lnewlink(&g, 1); lattr(&g, A_ALIAS, T_HOST, 0);
	emit("link", "reads-that-fail", &g);

	/* the kernel itself answers -ENODEV: a socket was opened, and that is no refusal */
	g.n = 0;
	lread(&g, 3, 5, 5);
	lkernel(&g, 0, 1);
	lerror(&g, 1);
	emit("link", "reply-says-enodev", &g);

	/* a mark whose reply carries nlmsgerr .error = INT_MIN, in the input's own bytes:
	 * netlink(7) puts no floor under that field, and negating INT_MIN is undefined */
	g.n = 0;
	lmark(&g, 0);
	lkernel(&g, 0, 1);
	put8(&g, 1);                      /* the chunk is the input's own bytes */
	put16(&g, 35);                    /* 1 + 35 = 36, the length of the chunk */
	put32(&g, 36); put16(&g, 2); put16(&g, 0); put32(&g, 1); put32(&g, 0);
	put32(&g, 0x80000000u);           /* struct nlmsgerr .error = INT_MIN */
	for (int i = 0; i < 16; i++)
		put8(&g, 0);              /* the request's header, as nlmsgerr carries it */
	emit("link", "mark-error-int-min", &g);
}

/* ---- fuzz_segconf: [cap][flags][files] then per file [label][u16 len][text] ------------- */

/* The files of one seed; the last is the hand-written file, read last. */
static void segc(const char *name, unsigned cap, unsigned flags, int nfiles,
                 const unsigned *label, const char *const *text)
{
	struct g g = { .n = 0 };
	put8(&g, cap);
	put8(&g, flags);
	put8(&g, (unsigned)(nfiles - 1));
	for (int f = 0; f < nfiles; f++) {
		put8(&g, label[f]);
		put16(&g, (unsigned)strlen(text[f]));
		puts_(&g, text[f]);
	}
	emit("segconf", name, &g);
}

static void seg1(const char *name, unsigned cap, const char *text)
{
	const unsigned l[] = { 0 };
	const char *const t[] = { text };
	segc(name, cap, 0, 1, l, t);
}

static void gen_segconf(void)
{
	static char big[8192];
	size_t n;

	seg1("operator-file", 8,
	     "# ~/.config/reac-pw/reac-pw.conf\n"
	     "\n"
	     "[segment enp131s0.11]\n"
	     "role = tap          ; a switch mirror\n"
	     "\n"
	     "[segment enp131s0.12]\n"
	     "ignore = yes\n"
	     "\n"
	     "[segment enp131s0.1]\n"
	     "role = \"master\"\n"
	     "[segment enp131s0.2]\n"
	     "role = 'slave'\r\n");
	seg1("names-differ-in-case", 8, "[segment eth0]\nrole = tap\n[segment ETH0]\nrole = slave\n");
	n = 0;
	for (int i = 0; i < 33; i++)
		n += (size_t)snprintf(big + n, sizeof big - n, "[segment s%d]\nrole = tap\n", i);
	seg1("thirty-three-segments", 8, big);
	seg1("keyword-in-capitals", 8, "[SEGMENT eth0]\nrole = master\n[Segment eth1]\n");
	seg1("name-sixteen", 8, "[segment abcdefghijklmnop]\nrole = tap\n[segment abcdefghijklmno]\n");
	seg1("tab-after-keyword", 8, "[segment\teth0]\nrole = slave\n");
	seg1("text-after-header", 8, "[segment e0]\nrole = tap\n[segment e1] x\nrole = slave\n");
	seg1("role-in-capitals", 8, "[segment eth0]\nROLE = MASTER\n[segment eth1]\nRole = Box\n"
	     "Model = S1608\n");
	seg1("box-without-model", 8, "[segment eth0]\nrole = box\n[segment eth1]\nrole = box\n"
	     "model = s0808\n");
	n = (size_t)snprintf(big, sizeof big, "[segment e0]\nrole = tap\n[segment e1%*s]\n"
	                     "role = slave\n", 520, "x");
	seg1("long-header-line", 8, big);
	seg1("model-in-capitals", 8, "[segment e0]\nrole = box\nmodel = FR4000\n");
	seg1("model-on-a-tap", 8, "[segment e0]\nrole = tap\nmodel = s1608\n[segment e1]\n"
	     "model = s0808\nrole = box\n[segment e2]\nmodel = s9999\nrole = box\n");
	seg1("ignore-words", 8, "[segment a]\nignore = 1\n[segment b]\nignore = TRUE\n"
	     "[segment c]\nignore = yes\nignore = no\n[segment d]\nignore = 0\n[segment e]\n"
	     "ignore = maybe\n");
	{
		const unsigned l[] = { 50, 99, 0 };
		const char *const t[] = {
			"[segment eth0]\nrole = master\n[segment eth1]\nignore = yes\n",
			"[segment eth1]\nignore = no\n[segment eth3]\nrole = tap\n",
			"[segment eth0]\nrole = tap\n[segment eth2]\nrole = slave\n",
		};
		segc("dropin-overrides", 8, 0, 3, l, t);
	}
	{
		const unsigned l[] = { 0x80, 0 };
		const char *const t[] = { "[segment eth0]\nbogus = 1\nrole = master\n",
		                          "# the hand-written file\n" };
		segc("dropin-refusal", 8, 0, 2, l, t);
	}
	seg1("refusals-many", 8,
	     "role = master\n"
	     "[segment]\n"
	     "[nonsense eth0]\n"
	     "[segment eth0\n"
	     "[segment eth0]\n"
	     "just words\n"
	     "role = captain\n"
	     "model = s9999\n"
	     "ignore = perhaps\n"
	     "colour = red\n"
	     "[segment eth1]\n"
	     "role = box\n");
	seg1("header-twice-in-one-file", 8, "[segment eth0]\nrole = tap\n[segment eth0]\nignore = yes\n");
	seg1("absent-probes", 8, "[segment eth0]\nrole = tap\n");
	seg1("vlans", 8,
	     "[segment eth0.33]\n"
	     "[segment eth1.33]\n"
	     "[segment eth0.4095]\n"
	     "[segment eth0.4094]\n"
	     "[segment eth0.1a]\n"
	     "[segment eth2.7]\nignore = yes\n"
	     "[segment br@x.5]\n"
	     "[segment .5]\n"
	     "[segment eth0.]\n"
	     "[segment eth0.0]\n"
	     "[segment eth0.33]\n");
	{
		const unsigned l[] = { 0 };
		const char *const t[] = { "[segment enp1s0.33]\n[segment eth0.1]\n[segment eth0.2]\n"
		                          "[segment eth0.3]\n" };
		segc("vlans-full", 2, 1, 1, l, t);
	}
	/* THE TRUNK'S VLANS, DECLARED ONCE (reac-pw#99): the sections an operator writes, the
	 * list's every refusal, the headers' every refusal, the bounds, a drop-in replacing the
	 * list, and the cold table filling up */
	seg1("trunk-list", 8,
	     "[trunk enp131s0]\n"
	     "vlans = 11 12, 13\t14   ; four boxes on four access ports\n"
	     "[segment enp131s0.12]\n"
	     "ignore = yes\n"
	     "[TRUNK enp2s0]\n"
	     "VLANS = \"21\"\n"
	     "[trunk eth1]\n"
	     "[segment eth2]\n"
	     "vlans = 5\n"
	     "role = tap\n");
	seg1("trunk-ids", 8,
	     "[trunk eth0]\n"
	     "vlans = 11 4095\n"
	     "vlans = 11 11\n"
	     "vlans = 11 1a\n"
	     "vlans =\n"
	     "vlans = 00011\n"
	     "vlans = 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17\n"
	     "role = master\n"
	     "[trunk eth3]\n"
	     "vlans = 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16\n"
	     "vlans = 4094, 1\n"
	     "[trunk eth5]\n"
	     "vlans = 0\n"
	     "vlans = 7\n");
	seg1("trunk-headers", 8,
	     "[trunk]\n"
	     "[trunk abcdefghijk]\n"
	     "[trunk abcdefghij]\n"
	     "vlans = 4094\n"
	     "[trunk br@x]\n"
	     "[trunk eth0]\n"
	     "vlans = 1\n"
	     "[trunk ETH0]\n"
	     "vlans = 2\n"
	     "[trunk eth0]\n"
	     "vlans = 3\n"
	     "[trunkx eth0]\n"
	     "[trunk\teth4]\n"
	     "vlans = 4\n"
	     "[trunk eth0x]\n"
	     "vlans = 5\n");
	n = 0;
	for (int i = 0; i < 9; i++)
		n += (size_t)snprintf(big + n, sizeof big - n, "[trunk t%d]\nvlans = %d\n", i, i + 1);
	seg1("trunk-nine", 8, big);
	{
		const unsigned l[] = { 50, 0 };
		const char *const t[] = {
			"[trunk eth0]\nvlans = 31\n[trunk eth9]\n[trunk eth7]\nvlans = 70\n",
			"[trunk eth0]\nvlans = 11 12\n[segment eth0.12]\nignore = yes\n[trunk eth9]\nvlans = 9\n",
		};
		segc("trunk-overrides", 8, 0, 2, l, t);
	}
	{
		const unsigned l[] = { 0 };
		const char *const t[] = { "[trunk eth0]\nvlans = 1 2 3\n[segment eth0.2]\n" };
		segc("trunk-full", 2, 1, 1, l, t);
	}
	/* THE PHYSICAL PORT'S SETTING (openmixer arbitration spec 2d): the sections an operator
	 * writes, the key's every refusal, the headers' every refusal, the bound, and a drop-in
	 * giving way to the hand-written file */
	seg1("port-list", 8,
	     "[port enp131s0]\n"
	     "listener = yes   ; the venue's desk is the master\n"
	     "[port enp2s0]\n"
	     "LISTENER = \"No\"\n"
	     "[port eth1]\n"
	     "[port eth2]\n"
	     "listener = perhaps\n"
	     "role = tap\n"
	     "listener\n"
	     "[segment enp131s0.11]\n"
	     "listener = yes\n"
	     "role = tap\n");
	seg1("port-headers", 8,
	     "[port]\n"
	     "listener = yes\n"
	     "[port abcdefghijklmnop]\n"
	     "[port abcdefghijklmno]\n"
	     "listener = 1\n"
	     "[port eth0.11]\n"
	     "listener = yes\n"
	     "[port eth0.0]\n"
	     "[PORT eth0]\n"
	     "listener = true\n"
	     "[port ETH0]\n"
	     "listener = 0\n"
	     "[port eth0]\n"
	     "listener = false\n"
	     "[portx eth3]\n"
	     "[port\teth4]\n"
	     "listener = TRUE\n");
	n = 0;
	for (int i = 0; i < 17; i++)
		n += (size_t)snprintf(big + n, sizeof big - n, "[port p%d]\nlistener = yes\n", i);
	seg1("port-seventeen", 8, big);
	{
		const unsigned l[] = { 50, 0 };
		const char *const t[] = {
			"[port eth0]\nlistener = yes\n[port eth9]\nlistener = yes\n[port eth7]\n",
			"[port eth0]\nlistener = no\n[port eth7]\nlistener = yes\n",
		};
		segc("port-overrides", 8, 0, 2, l, t);
	}
	n = (size_t)snprintf(big, sizeof big, "[port e0]\nlistener = yes\n[port e1%*s]\n"
	                     "listener = no\n", 520, "x");
	seg1("port-long-header", 8, big);
	/* the CI crash of 2026-11-16 (fuzz-findings segconf-crash-e7e15674cd7b): a trunk named after the harness's own
	 * absent-name probe, which read a trunk the file had declared; kept as the fuzzer wrote it, the bytes outside
	 * ASCII included */
	seg1("trunk-nosuch0", 8, " = 'slb]an= 4\n[trunk nosuch0]\nvl\x9fns =?ve'\r\np31s0= '\x8dl\xa0ve' \r\n");
	seg1("empty", 0, "");
	seg1("comments-only", 3, "# nothing\n; nothing\n   \n\t# indented\nx#y = 1\n");
}

/* ---- the wire of fuzz_ear and fuzz_knock ---------------------------------------------- */

/* the type words of a REAC frame: audio only, a control block, a master's announce */
#define FILLER 0x0000
#define CONTROL 0xcdea
#define ANNOUNCE 0xcfea

static void put16be(struct g *g, unsigned v)
{
	put8(g, v >> 8 & 0xff);
	put8(g, v & 0xff);
}

/* A broadcast frame of `n` bytes from 00:40:ab:01:02:`peer`, or from the harness's own
 * address for peer 0: the counter, the type word, zeros and the end marker. `vid1` and
 * `vid2` are 802.1Q tags in front of its type, 0 for none; they come on top of `n`. */
static void frame(struct g *g, unsigned peer, unsigned vid1, unsigned vid2, unsigned ethertype,
                  unsigned counter, unsigned word, unsigned n)
{
	const uint8_t box[5] = { 0x00, 0x40, 0xab, 0x01, 0x02 }, own[5] = { 0x02, 0, 0, 0, 0 };
	for (int i = 0; i < 6; i++)
		put8(g, 0xff);
	for (int i = 0; i < 5; i++)
		put8(g, peer ? box[i] : own[i]);
	put8(g, peer ? peer : 1);
	if (vid1) {
		put16be(g, 0x8100);
		put16be(g, vid1);
	}
	if (vid2) {
		put16be(g, 0x8100);
		put16be(g, vid2);
	}
	put16be(g, ethertype);
	put16(g, counter);
	put16be(g, word);
	for (unsigned i = 18; i + 2 < n; i++)
		put8(g, 0);
	put16be(g, 0xc2ea);
}

/* ---- fuzz_ear: records of [flags][tci][ms][length][frame] ------------------------------- */

#define EAR_TCI 1
#define EAR_SCREEN 2
#define EAR_FORGET 4

static void ear_head(struct g *g, unsigned flags, unsigned tci, unsigned ms, unsigned n)
{
	put8(g, flags);
	put16(g, tci);
	put16(g, ms);
	put16(g, n);
}

/* a REAC frame whose tags are all in its bytes */
static void ear_frame(struct g *g, unsigned flags, unsigned ms, unsigned peer, unsigned vid1,
                      unsigned vid2, unsigned n)
{
	ear_head(g, flags, 0, ms, n + (vid1 ? 4 : 0) + (vid2 ? 4 : 0));
	frame(g, peer, vid1, vid2, 0x8819, 0x1234, FILLER, n);
}

/* a REAC frame whose tag the kernel took off */
static void ear_vlan(struct g *g, unsigned flags, unsigned ms, unsigned peer, unsigned vid,
                     unsigned word, unsigned n)
{
	ear_head(g, flags | EAR_TCI, vid, ms, n);
	frame(g, peer, 0, 0, 0x8819, 0x1234, word, n);
}

static void gen_ear(void)
{
	struct g g = { .n = 0 };
	ear_frame(&g, 0, 1, 3, 0, 0, 1492);
	emit("ear", "untagged", &g);

	g.n = 0;
	ear_frame(&g, 0, 1, 3, 11, 0, 1492);
	emit("ear", "tagged", &g);

	g.n = 0;
	ear_frame(&g, 0, 1, 3, 11, 12, 1492);
	emit("ear", "double-tagged", &g);

	g.n = 0;
	ear_vlan(&g, 0, 1, 3, 13, FILLER, 1492);
	emit("ear", "aux-tag", &g);

	/* the kernel's tag is a priority tag, which names no VLAN; the one in the bytes does */
	g.n = 0;
	ear_head(&g, EAR_TCI, 0xe000, 1, 628 + 4);
	frame(&g, 3, 14, 0, 0x8819, 0x1234, FILLER, 628);
	emit("ear", "priority-tag", &g);

	g.n = 0;
	ear_frame(&g, 0, 1, 3, 0, 0, 628);
	emit("ear", "box-return", &g);

	/* a frame that ends inside its tag, and tagged and untagged frames of another type */
	g.n = 0;
	ear_head(&g, 0, 0, 1, 17);
	for (int i = 0; i < 12; i++)
		put8(&g, i < 6 ? 0xff : 0x02);
	put16be(&g, 0x8100);
	put16be(&g, 11);
	put8(&g, 0x88);
	ear_head(&g, 0, 0, 1, 64);
	frame(&g, 3, 0, 0, 0x0806, 0, 0, 64);
	ear_head(&g, EAR_TCI, 11, 1, 64);
	frame(&g, 3, 0, 0, 0x0806, 0, 0, 64);
	emit("ear", "not-reac", &g);

	/* a box's frame, then two of ours looped back to us */
	g.n = 0;
	ear_frame(&g, EAR_SCREEN, 1, 3, 0, 0, 628);
	ear_frame(&g, EAR_SCREEN, 1, 0, 0, 0, 1492);
	ear_frame(&g, EAR_SCREEN, 1, 0, 0, 0, 1492);
	emit("ear", "own-echo", &g);

	g.n = 0;
	for (int i = 0; i < 4; i++)
		ear_vlan(&g, 0, 1, 3, 11 + (i & 1), FILLER, 628);
	emit("ear", "two-vlans", &g);

	/* 33 VLANs fill the table and the next six find no room; the port is crowded for three
	 * seconds from the last of them; once the first are five seconds stale, two more VLANs
	 * take their places */
	g.n = 0;
	for (unsigned v = 1; v <= 39; v++)
		ear_vlan(&g, 0, 1, 3, v, FILLER, 88);
	ear_head(&g, 0, 0, 3000, 0);
	ear_head(&g, 0, 0, 1, 0);
	ear_vlan(&g, 0, 1960, 3, 40, FILLER, 88);
	ear_vlan(&g, 0, 1, 3, 41, FILLER, 88);
	ear_vlan(&g, 0, 1, 3, 42, FILLER, 88);
	emit("ear", "many-vlans", &g);

	/* a crowded port, another cable on it, and the first VLAN again */
	g.n = 0;
	for (unsigned v = 1; v <= 34; v++)
		ear_vlan(&g, 0, 1, 3, v, FILLER, 88);
	ear_vlan(&g, EAR_FORGET, 1, 3, 1, FILLER, 88);
	emit("ear", "forget", &g);

	/* a master of its own on each of five VLANs, eight announces of each inside 40 ms */
	g.n = 0;
	for (int i = 0; i < 8; i++)
		for (unsigned v = 11; v <= 15; v++)
			ear_vlan(&g, 0, 1, v, v, ANNOUNCE, 88);
	emit("ear", "five-masters", &g);

	/* one announce, which is not yet a master that streams */
	g.n = 0;
	ear_vlan(&g, 0, 1, 3, 11, ANNOUNCE, 1492);
	emit("ear", "one-announce", &g);
}

/* ---- fuzz_knock: operations of [op][ms] and what the op takes --------------------------- */

static void kn_heard(struct g *g, unsigned ms, unsigned evidence, unsigned counter, unsigned word,
                     unsigned n)
{
	put8(g, 0);
	put16(g, ms);
	put8(g, evidence);
	put16(g, n);
	frame(g, 3, 0, 0, 0x8819, counter, word, n);
}

static void kn_step(struct g *g, unsigned ms, unsigned trunk)
{
	put8(g, 1);
	put16(g, ms);
	put8(g, trunk);
}

/* `times` runs, `ms` apart */
static void kn_run(struct g *g, unsigned ms, int times)
{
	for (int i = 0; i < times; i++) {
		put8(g, 2);
		put16(g, ms);
	}
}

static void kn_taken(struct g *g, unsigned ms)
{
	put8(g, 3);
	put16(g, ms);
}

static void gen_knock(void)
{
	/* a knock, slot by slot, and a step while it is open */
	struct g g = { .n = 0 };
	kn_step(&g, 600, 0);
	kn_run(&g, 1, 300);
	kn_step(&g, 1, 0);
	emit("knock", "knock", &g);

	/* a step before the wire was listened to for half a second, one at its end */
	g.n = 0;
	kn_step(&g, 100, 0);
	kn_run(&g, 1, 1);
	kn_step(&g, 398, 0);
	kn_step(&g, 1, 0);
	kn_run(&g, 1, 1);
	emit("knock", "early-step", &g);

	/* a whole cycle, every frame of its transfer in time, the next one's too late, and a
	 * frame in the rest after them */
	g.n = 0;
	kn_step(&g, 600, 0);
	kn_run(&g, 4, 700);
	kn_run(&g, 1500, 2);
	kn_heard(&g, 1, 0, 0x1234, FILLER, 628);
	kn_run(&g, 1, 1);
	emit("knock", "whole-cycle", &g);

	/* knock, rest and knock again, a second between two runs */
	g.n = 0;
	kn_step(&g, 600, 0);
	kn_run(&g, 1000, 40);
	emit("knock", "rest", &g);

	g.n = 0;
	kn_step(&g, 600, 0);
	for (int i = 0; i < 20; i++) {
		put8(&g, 2 | 4);
		put16(&g, 1);
	}
	kn_run(&g, 1, 20);
	emit("knock", "wire-refuses", &g);

	/* a frame first, no evidence of who sent it, and the knock waits half a second from it */
	g.n = 0;
	kn_heard(&g, 1, 0, 0x1234, FILLER, 1492);
	kn_step(&g, 499, 0);
	kn_run(&g, 1, 1);
	kn_step(&g, 2, 0);
	kn_run(&g, 1, 1);
	emit("knock", "heard-first", &g);

	/* the answer inside the scene transfer, runs after it, and the answer taken */
	g.n = 0;
	kn_step(&g, 600, 0);
	kn_run(&g, 1, 300);
	kn_heard(&g, 1, 1, 0x1234, CONTROL, 628);
	kn_run(&g, 1, 4);
	kn_taken(&g, 1);
	kn_step(&g, 600, 0);
	kn_run(&g, 5, 1);
	emit("knock", "answered", &g);

	g.n = 0;
	kn_step(&g, 600, 0);
	kn_run(&g, 1, 10);
	kn_heard(&g, 1, 1, 1, FILLER, 628);
	kn_heard(&g, 1, 1, 2, CONTROL, 340);
	emit("knock", "answer-in-filler", &g);

	g.n = 0;
	kn_step(&g, 600, 0);
	kn_run(&g, 1, 10);
	for (unsigned i = 1; i <= 5; i++)
		kn_heard(&g, 1, 1, i, CONTROL, 340);
	emit("knock", "five-answers", &g);

	/* an answer with the two bytes a capture leaves behind the end marker */
	g.n = 0;
	kn_step(&g, 600, 0);
	kn_run(&g, 1, 10);
	kn_heard(&g, 1, 1, 0x1234, CONTROL, 1494);
	emit("knock", "long-answer", &g);

	/* a box that floods filler has not answered: it is knocked on through the flood */
	g.n = 0;
	kn_step(&g, 600, 0);
	kn_run(&g, 1, 300);
	for (int i = 0; i < 8; i++) {
		kn_heard(&g, 1, 0, 0x1234, FILLER, 628);
		kn_run(&g, 1, 1);
	}
	emit("knock", "filler-flood", &g);

	/* a knock ended by tagged REAC, and the wire listened to again once the tags stop */
	g.n = 0;
	kn_step(&g, 600, 0);
	kn_run(&g, 1, 300);
	kn_step(&g, 1, 1);
	kn_run(&g, 1, 1);
	kn_step(&g, 1, 0);
	kn_step(&g, 600, 0);
	kn_run(&g, 1, 1);
	emit("knock", "trunk", &g);

	/* a trunk before any knock: a frame heard on it is a VLAN's, and the half second is
	 * counted from the end of the tags */
	g.n = 0;
	kn_step(&g, 100, 1);
	kn_step(&g, 1, 1);
	kn_heard(&g, 1, 1, 0x1234, CONTROL, 628);
	kn_step(&g, 500, 0);
	kn_step(&g, 1, 0);
	kn_run(&g, 1, 1);
	kn_step(&g, 498, 0);
	kn_run(&g, 1, 1);
	emit("knock", "trunk-first", &g);
}

int main(int argc, char **argv)
{
	if (argc != 2) {
		fprintf(stderr, "usage: gen-corpus <directory>\n");
		return 2;
	}
	g_dir = argv[1];
	if (mkdir(g_dir, 0755) != 0 && errno != EEXIST) {
		perror(g_dir);
		return 1;
	}
	gen_pin();
	gen_headamp();
	gen_saved();
	gen_rate();
	gen_role();
	gen_qdisc();
	gen_link();
	gen_segconf();
	gen_ear();
	gen_knock();
	return g_failed;
}
