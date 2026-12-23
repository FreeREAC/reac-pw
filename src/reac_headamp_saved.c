// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>

#include "reac_headamp_saved.h"

#include <stdio.h>
#include <string.h>

#include <reac/reac_macaddr.h>   /* reac_mac48_pack / _unpack */
#include "reac_facts_pw.h"   /* the protocol's numbers, from their one declaration */

#define NAME "reac-pw-headamp "   /* the format's name, before the version word */

const char *reac_headamp_saved_fault_text(enum reac_headamp_saved_fault f)
{
	switch (f) {
	case REAC_HEADAMP_SAVED_OK:            return "good";
	case REAC_HEADAMP_SAVED_VERSION_OTHER: return "of a version this daemon does not read";
	case REAC_HEADAMP_SAVED_OUT_OF_RANGE:  return "holding a value out of range";
	case REAC_HEADAMP_SAVED_DAMAGED:
	default:
		return "damaged";
	}
}

/* CRC-32 as IEEE 802.3 has it (reflected, 0xedb88320), a bit at a time: a file is a few
 * kilobytes at most.
 *
 * Before: p holds len bytes.
 * After:  the checksum; 0 for no bytes at all. */
static uint32_t crc32_of(const char *p, size_t len)
{
	uint32_t c = 0xffffffffu;
	for (size_t i = 0; i < len; i++) {
		c ^= (uint8_t)p[i];
		for (int b = 0; b < 8; b++)
			c = (c >> 1) ^ (0xedb88320u & (0u - (c & 1u)));
	}
	return ~c;
}

/* A decimal number of one to three digits at *p, moved past it.
 *
 * Before: *p <= end.
 * After:  the number, 0..999, and *p is past its digits, or -1 and *p is where it was. */
static int number(const char **p, const char *end)
{
	int v = 0, n = 0;
	const char *q = *p;
	for (; q < end && n < 3 && *q >= '0' && *q <= '9'; q++, n++)
		v = v * 10 + (*q - '0');
	if (!n)
		return -1;
	*p = q;
	return v;
}

/* The word at *p, moved past it: 1, or 0 and *p is where it was. */
static int word(const char **p, const char *end, const char *w)
{
	size_t n = strlen(w);
	if ((size_t)(end - *p) < n || memcmp(*p, w, n) != 0)
		return 0;
	*p += n;
	return 1;
}

/* A line's cells, up to its newline, read into b as the cells of `mac48` (0: of every box).
 *
 * Before: *p <= end.
 * After:  REAC_HEADAMP_SAVED_OK and *p is past the newline, or the fault. */
static enum reac_headamp_saved_fault cells(const char **p, const char *end, uint64_t mac48,
                                           struct reac_headamp_bank *b)
{
	while (*p < end && **p != '\n') {
		int ch = number(p, end);
		if (ch < 0 || *p >= end || *(*p)++ != ':')
			return REAC_HEADAMP_SAVED_DAMAGED;
		int param = number(p, end);
		if (param < 0 || *p >= end || *(*p)++ != '=')
			return REAC_HEADAMP_SAVED_DAMAGED;
		int value = number(p, end);
		if (value < 0)
			return REAC_HEADAMP_SAVED_DAMAGED;
		if (ch > UINT8_MAX || param > UINT8_MAX || value > UINT8_MAX ||
		    reac_headamp_bank_set(b, mac48, (uint8_t)ch, (uint8_t)param,
		                          (uint8_t)value) != 0)
			return REAC_HEADAMP_SAVED_OUT_OF_RANGE;
		if (*p < end && **p == ',')
			(*p)++;
	}
	if (*p >= end)
		return REAC_HEADAMP_SAVED_DAMAGED;
	(*p)++;
	return REAC_HEADAMP_SAVED_OK;
}

/* A hexadecimal digit, or 0: the comparison at the end refuses what this misreads. */
static uint8_t nibble(char c)
{
	return (uint8_t)(c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : 0);
}

/* The box of a `box ` line, "00:40:ab:01:02:03 ", moved past it: packed, or 0. */
static uint64_t box_mac(const char **p, const char *end)
{
	uint8_t mac[6];
	if (end - *p < 18)
		return 0;
	for (int i = 0; i < 6; i++)
		mac[i] = (uint8_t)(nibble((*p)[3 * i]) << 4 | nibble((*p)[3 * i + 1]));
	*p += 18;
	return reac_mac48_pack(mac);
}

enum reac_headamp_saved_fault reac_headamp_saved_parse(const char *text, size_t len,
                                                       struct reac_headamp_bank *out)
{
	enum reac_headamp_saved_fault f;
	struct reac_headamp_bank b;
	char again[REAC_HEADAMP_SAVED_MAX];
	const char *p = text, *end = text + len;

	memset(&b, 0, sizeof b);
	memset(out, 0, sizeof *out);
	/* THE VERSION BEFORE THE CHECKSUM: another version may keep its checksum elsewhere, and
	 * a file of a later daemon is not a damaged one. */
	if (!word(&p, end, NAME))
		return REAC_HEADAMP_SAVED_DAMAGED;
	int version = number(&p, end);
	if (version < 1 || p >= end || *p++ != '\n')
		return REAC_HEADAMP_SAVED_DAMAGED;
	if (version != REAC_HEADAMP_SAVED_VERSION)
		return REAC_HEADAMP_SAVED_VERSION_OTHER;
	/* THE CHECKSUM BEFORE THE CELLS: a value out of range in a file whose sum is right was
	 * written so, and one in a file whose sum is wrong says nothing. */
	char sum[16];
	const size_t sl = sizeof "sum 01234567\n" - 1;
	if ((size_t)(end - p) < sl)
		return REAC_HEADAMP_SAVED_DAMAGED;
	snprintf(sum, sizeof sum, "sum %08x\n", (unsigned)crc32_of(text, len - sl));
	if (memcmp(end - sl, sum, sl) != 0)
		return REAC_HEADAMP_SAVED_DAMAGED;
	end -= sl;
	while (word(&p, end, "box ")) {
		uint64_t mac48 = box_mac(&p, end);
		if (!mac48)
			return REAC_HEADAMP_SAVED_DAMAGED;
		if ((f = cells(&p, end, mac48, &b)) != REAC_HEADAMP_SAVED_OK)
			return f;
	}
	if (!word(&p, end, "conf "))
		return REAC_HEADAMP_SAVED_DAMAGED;
	if ((f = cells(&p, end, 0, &b)) != REAC_HEADAMP_SAVED_OK)
		return f;
	/* ONE TABLE, ONE TEXT. A cell or a box twice, cells out of order, a leading zero, a
	 * comma too many, a box with no cell or one more than a bank holds, a capital in an
	 * address or a line after the last: each is a text this module does not write, and one
	 * comparison refuses them all. */
	if (reac_headamp_saved_render(&b, again, sizeof again) != len ||
	    memcmp(again, text, len) != 0)
		return REAC_HEADAMP_SAVED_DAMAGED;
	*out = b;
	return REAC_HEADAMP_SAVED_OK;
}

size_t reac_headamp_saved_render(const struct reac_headamp_bank *b, char *buf, size_t buflen)
{
	size_t n = (size_t)snprintf(buf, buflen, NAME "%d\n", REAC_HEADAMP_SAVED_VERSION);
	for (int i = 0; i < b->n; i++) {
		uint8_t m[6];
		if (!memchr(b->box[i].own.set, 1, sizeof b->box[i].own.set))
			continue;
		reac_mac48_unpack(b->box[i].mac48, m);
		n += (size_t)snprintf(buf + n, buflen - n, "box %02x:%02x:%02x:%02x:%02x:%02x ",
		                      m[0], m[1], m[2], m[3], m[4], m[5]);
		n += reac_headamp_asserted_render(&b->box[i].own, buf + n, buflen - n);
		n += (size_t)snprintf(buf + n, buflen - n, "\n");
	}
	n += (size_t)snprintf(buf + n, buflen - n, "conf ");
	n += reac_headamp_asserted_render(&b->every, buf + n, buflen - n);
	n += (size_t)snprintf(buf + n, buflen - n, "\n");
	n += (size_t)snprintf(buf + n, buflen - n, "sum %08x\n", (unsigned)crc32_of(buf, n));
	return n;
}

void reac_headamp_saved_configure(struct reac_headamp_bank *b,
                                  const struct reac_headamp_setting *conf, int n_conf)
{
	struct reac_headamp_bank now = { 0 };

	for (int i = 0; i < n_conf; i++)   /* a cell no table holds is refused by the bank */
		reac_headamp_bank_set(&now, 0, conf[i].ch, conf[i].param, conf[i].value);
	for (int i = 0; i < b->n; i++) {
		struct reac_headamp_box *kept = &now.box[now.n];
		*kept = b->box[i];
		for (int ch = 0; ch < REAC_HEADAMP_MAX_CH; ch++)
			for (int p = 0; p < REAC_HEADAMP_NPARAMS; p++)
				if (now.every.set[ch][p] &&
				    (!b->every.set[ch][p] ||
				     b->every.value[ch][p] != now.every.value[ch][p]))
					kept->own.set[ch][p] = kept->own.value[ch][p] = 0;
		if (memchr(kept->own.set, 1, sizeof kept->own.set))
			now.n++;
		else
			memset(kept, 0, sizeof *kept);
	}
	*b = now;
}

int reac_headamp_saved_dir(char *buf, size_t buflen, const char *state_directory,
                           const char *xdg_state_home, const char *home)
{
	int n = -1;
	if (state_directory && state_directory[0] == '/')
		n = snprintf(buf, buflen, "%.*s", (int)strcspn(state_directory, ":"), state_directory);
	else if (xdg_state_home && xdg_state_home[0] == '/')
		n = snprintf(buf, buflen, "%s/reac-pw", xdg_state_home);
	else if (home && home[0] == '/')
		n = snprintf(buf, buflen, "%s/.local/state/reac-pw", home);
	if (n >= 0 && (size_t)n < buflen)
		return 0;
	if (buflen)
		buf[0] = '\0';
	return -1;
}
