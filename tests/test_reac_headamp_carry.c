/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
 *
 * reac_headamp_carry.h's contract: a cell is sent again while its frame may be one of the
 * lost ones, it is never sent again after, and an open change is not shown. */
#include "reac_headamp_carry.h"

#include <stdio.h>
#include <string.h>

static int failures;
#define CHK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

#define BOX_A 0x0040abc408bcull
#define BOX_B 0x0040ab060606ull
#define TICK (200ull * 1000000ull)
enum { CH = 35, P = REAC_HEADAMP_PHANTOM, LAST = REAC_HEADAMP_MAX_CH - 1 };

static struct reac_headamp_carry c;
static struct reac_headamp_cells set;
static uint64_t now = 1;

static int look(uint64_t mac, uint64_t session, uint64_t lost, int queued)
{
	now += TICK;
	reac_headamp_carry_look(&c, mac, session, lost, &set);
	return reac_headamp_carry_step(&c, CH, P, queued, now);
}
static int shown(uint64_t mac)
{
	struct reac_headamp_cells t = set;
	reac_headamp_carry_hide(&c, mac, &t);
	return t.set[CH][P];
}

int main(void)
{
	set.set[CH][P] = set.value[CH][P] = 1;

	/* The first scene: open, shown, and carried on the second look after it went out. */
	CHK(!look(BOX_A, 0, 4, 0) && !c.cell[CH][P].kind);      /* no box established */
	CHK(!look(BOX_A, 1, 4, 1) && c.cell[CH][P].kind == REAC_HEADAMP_OPEN_SCENE && shown(BOX_A));
	CHK(!c.cell[LAST][P].kind);                             /* a cell nobody set is not ours */
	CHK(!look(BOX_A, 1, 4, 0) && c.cell[CH][P].kind);
	/* Too early a second look says nothing: the loss may still be unread. */
	CHK(!reac_headamp_carry_step(&c, CH, P, 0, now + REAC_HEADAMP_CARRY_NS - 1) && c.cell[CH][P].kind);
	CHK(!look(BOX_A, 1, 4, 0) && !c.cell[CH][P].kind);
	/* Carried is final: a later loss is another frame's. */
	CHK(!look(BOX_A, 1, 5, 0));

	/* A change: hidden, asked for again at every loss, also one while it was queued. */
	reac_headamp_carry_change(&c, BOX_A, CH, P, 5);
	CHK(!shown(BOX_A) && shown(BOX_B));
	CHK(!look(BOX_A, 1, 6, 1));
	CHK(look(BOX_A, 1, 6, 0) && look(BOX_A, 1, 6, 0));      /* until the caller sends it */
	reac_headamp_carry_again(&c, CH, P, 6);
	CHK(!look(BOX_A, 1, 6, 0));
	CHK(look(BOX_A, 1, 7, 0));                              /* seen sent, and then the loss */
	reac_headamp_carry_again(&c, CH, P, 7);
	CHK(!look(BOX_A, 1, 7, 0) && !shown(BOX_A));
	CHK(!look(BOX_A, 1, 7, 0) && shown(BOX_A));

	/* Another establishment sends every set cell once: open again, from the count of the look
	 * before it. A change that was open stays one. */
	CHK(look(BOX_A, 2, 8, 0) && shown(BOX_A));
	reac_headamp_carry_change(&c, BOX_A, CH, P, 8);
	CHK(!look(BOX_A, 3, 8, 1) && !shown(BOX_A));

	/* Out of the session nothing counts as sent; another box forgets the first one's cells. */
	CHK(!look(BOX_A, 0, 9, 0) && c.cell[CH][P].kind);
	set.set[CH][P] = 0;
	CHK(!look(BOX_B, 4, 9, 0) && !c.cell[CH][P].kind);
	/* The table's last cell. */
	reac_headamp_carry_change(&c, BOX_B, LAST, REAC_HEADAMP_NPARAMS - 1, 9);
	set.set[LAST][REAC_HEADAMP_NPARAMS - 1] = 1;
	struct reac_headamp_cells t = set;
	reac_headamp_carry_hide(&c, BOX_B, &t);
	CHK(!t.set[LAST][REAC_HEADAMP_NPARAMS - 1]);

	if (!failures)
		puts("test_reac_headamp_carry: ok");
	return failures != 0;
}
