/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
 *
 * See reac_headamp_carry.h. */
#include "reac_headamp_carry.h"

#include <string.h>

#define FOR_EACH_CELL(ch, p) \
	for (int ch = 0; ch < REAC_HEADAMP_MAX_CH; ch++) \
		for (int p = 0; p < REAC_HEADAMP_NPARAMS; p++)

static void cell_open(struct reac_headamp_carry *c, int ch, int p, uint8_t kind, uint64_t lost)
{
	c->cell[ch][p] = (struct reac_headamp_carry_cell){ .lost = lost, .kind = kind };
}

static void box_is(struct reac_headamp_carry *c, uint64_t mac48)
{
	if (c->mac48 == mac48)
		return;
	memset(c->cell, 0, sizeof c->cell);
	c->mac48 = mac48;
	c->session = 0;
}

void reac_headamp_carry_change(struct reac_headamp_carry *c, uint64_t mac48, uint8_t ch,
                               uint8_t param, uint64_t lost)
{
	box_is(c, mac48);
	cell_open(c, ch, param, REAC_HEADAMP_OPEN_CHANGE, lost);
}

void reac_headamp_carry_look(struct reac_headamp_carry *c, uint64_t mac48, uint64_t session,
                             uint64_t lost, const struct reac_headamp_cells *set)
{
	box_is(c, mac48);
	if (session && session != c->session)
		FOR_EACH_CELL(ch, p)
			if (set->set[ch][p])
				cell_open(c, ch, p, c->cell[ch][p].kind ? c->cell[ch][p].kind
				                                        : REAC_HEADAMP_OPEN_SCENE, c->lost);
	c->session = session;
	c->lost = lost;
}

int reac_headamp_carry_step(struct reac_headamp_carry *c, uint8_t ch, uint8_t param,
                            int queued, uint64_t now_ns)
{
	struct reac_headamp_carry_cell *k = &c->cell[ch][param];

	if (!k->kind || !c->session || queued)
		return 0;
	if (k->lost != c->lost)
		return 1;
	if (!k->sent_ns)
		k->sent_ns = now_ns;
	else if (now_ns - k->sent_ns >= REAC_HEADAMP_CARRY_NS)
		k->kind = REAC_HEADAMP_CARRIED;
	return 0;
}

void reac_headamp_carry_again(struct reac_headamp_carry *c, uint8_t ch, uint8_t param,
                              uint64_t lost)
{
	cell_open(c, ch, param, c->cell[ch][param].kind, lost);
}

void reac_headamp_carry_hide(const struct reac_headamp_carry *c, uint64_t mac48,
                             struct reac_headamp_cells *t)
{
	if (c->mac48 != mac48)
		return;
	FOR_EACH_CELL(ch, p)
		if (c->cell[ch][p].kind == REAC_HEADAMP_OPEN_CHANGE)
			t->set[ch][p] = 0;
}
