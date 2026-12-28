// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>

/* The head-amp door when one write carries more cells than the sender queues.
 *
 * The door hands each accepted cell to the pacer's command ring and records it in the
 * table `reac.headamp.asserted` is rendered from. The ring holds REAC_HEADAMP_CMD_RING
 * cells between two frames and refuses the rest; one Props object can carry every cell of
 * the head-amp space, which is more. A cell the ring refused was recorded all the same, so
 * the property named a phantom, pad or gain value that was in no send table and would never
 * reach a box, and a client that reads the property back to check its write was told the
 * write had landed.
 *
 * The postconditions, on the real door (this file includes the sink node to reach it):
 *   1. after a write, a cell is asserted if and only if the send table holds it;
 *   2. a cell the ring refused is not lost: the next publish hands it over, and from then
 *      on it is asserted;
 *   3. a newer value written for a waiting cell is the one that lands;
 *   4. every cell the door accepted is in the store a restart starts from, the waiting ones
 *      too, and a cell nobody wrote is not;
 *   5. a cell belongs to the box it was written for: another box that joins is asserted
 *      nothing of it, and before any box has joined the door takes none;
 *   6. a cell that may have been in a lost frame is queued again, one that has not gone out
 *      yet is not (reac_headamp_carry.h). */
#include "reac_sink_node.c"

#include <stdio.h>
#pragma GCC diagnostic ignored "-Wunused-function"

#define CHK(c) do { if (!(c)) { fprintf(stderr, "FAIL: %s (line %d)\n", #c, __LINE__); return 1; } } while (0)

#define NCELLS (REAC_HEADAMP_MAX_CH * REAC_HEADAMP_NPARAMS)

static const char *const PARAM_KEY[REAC_HEADAMP_NPARAMS] = { "phantom", "pad", "sens" };

/* The value this file writes to a cell: on for the two switches, a gain step that differs
 * from channel to channel for the third. */
static int cell_value(int ch, int param)
{
	return param == REAC_HEADAMP_SENS ? 1 + ch % REAC_HEADAMP_SENS_MAX : 1;
}

/* One Props object carrying every cell of the head-amp space, in channel order. */
static const struct spa_pod *every_cell(uint8_t *buf, size_t cap)
{
	struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, (uint32_t)cap);
	struct spa_pod_frame obj, st;
	spa_pod_builder_push_object(&b, &obj, SPA_TYPE_OBJECT_Props, SPA_PARAM_Props);
	spa_pod_builder_prop(&b, SPA_PROP_params, 0);
	spa_pod_builder_push_struct(&b, &st);
	for (int ch = 0; ch < REAC_HEADAMP_MAX_CH; ch++)
		for (int p = 0; p < REAC_HEADAMP_NPARAMS; p++) {
			char key[64];
			snprintf(key, sizeof key, "%s%d.%s", REAC_HEADAMP_PROP_PREFIX, ch, PARAM_KEY[p]);
			spa_pod_builder_string(&b, key);
			spa_pod_builder_int(&b, cell_value(ch, p));
		}
	spa_pod_builder_pop(&b, &st);
	return spa_pod_builder_pop(&b, &obj);
}

static const struct spa_pod *one_cell(uint8_t *buf, size_t cap, int ch, int param, int value)
{
	struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, (uint32_t)cap);
	struct spa_pod_frame obj, st;
	char key[64];
	spa_pod_builder_push_object(&b, &obj, SPA_TYPE_OBJECT_Props, SPA_PARAM_Props);
	spa_pod_builder_prop(&b, SPA_PROP_params, 0);
	spa_pod_builder_push_struct(&b, &st);
	snprintf(key, sizeof key, "%s%d.%s", REAC_HEADAMP_PROP_PREFIX, ch, PARAM_KEY[param]);
	spa_pod_builder_string(&b, key);
	spa_pod_builder_int(&b, value);
	spa_pod_builder_pop(&b, &st);
	return spa_pod_builder_pop(&b, &obj);
}

/* Two boxes of one model, packed. */
#define BOX_A 0x0040ab010101ull
#define BOX_B 0x0040ab060606ull

/* The cells asserted that the send table does not hold with the same value, and the other
 * way round. 0 = the two tables say the same thing. */
static int disagreements(const struct reac_sink_node *n)
{
	struct reac_headamp_cells a;
	int bad = 0;
	reac_headamp_bank_cells(&n->ha_asserted, n->pacer.headamp_mac, &a);
	for (int ch = 0; ch < REAC_HEADAMP_MAX_CH; ch++)
		for (int p = 0; p < REAC_HEADAMP_NPARAMS; p++) {
			const int said = a.set[ch][p];
			const int held = n->pacer.headamp.set[ch][p];
			if (said != held ||
			    (said && a.value[ch][p] != n->pacer.headamp.value[ch][p]))
				bad++;
		}
	return bad;
}

static int cells_of(const struct reac_headamp_bank *b, uint64_t mac48)
{
	struct reac_headamp_cells a;
	int got = 0;
	reac_headamp_bank_cells(b, mac48, &a);
	for (int ch = 0; ch < REAC_HEADAMP_MAX_CH; ch++)
		for (int p = 0; p < REAC_HEADAMP_NPARAMS; p++)
			got += a.set[ch][p] != 0;
	return got;
}

/* What the store starts the next master with. */
static struct reac_headamp_bank kept(struct reac_sink_node *n)
{
	struct reac_headamp_bank b;
	reac_headamp_store_start(n->ha_store, NULL, 0, &b);
	return b;
}

/* A box joins: what the pacer thread publishes and loads when the master latches it. */
static void joins(struct reac_sink_node *n, uint64_t mac48)
{
	n->pacer.headamp_mac = mac48;
	reac_headamp_bank_load(&n->pacer.headamp_bank, mac48, &n->pacer.headamp);
	atomic_store(&n->pacer.recognized_box_mac, mac48);
}

int main(void)
{
	/* A master's sink with an S-1608 enrolled at strap 32 and its identity page read: the
	 * one state in which the door takes a head-amp write. No socket, no graph, no thread:
	 * this file drains the command ring itself, as the pacer does once per frame. */
	struct reac_sink_node *n = calloc(1, sizeof *n);
	if (!n)
		return 2;
	n->pacer_open = 1;
	n->box_rows.cur = -1;
	reac_headamp_tx_init(&n->pacer.headamp);
	const struct reac_box_model *box = reac_box_catalogue_by_width(REAC_BOX_S1608_IN);
	n->pacer.declared_in = box->in_ch;   /* the row's own widths, as the box declares them */
	n->pacer.declared_out = box->out_ch;
	n->pacer.rx_identity.has_reac_version = 1;
	atomic_store(&n->pacer.recognized_box, box);
	atomic_store(&n->pacer.recognized_headamp_base, 32);
	/* DECLARED BUT NOT JOINED: there is no address to keep a cell under. */
	CHK(sink_headamp_capability(n) == REAC_HEADAMP_REFUSE_NO_BOX);
	static uint8_t early[512];
	sink_door_assert(n, one_cell(early, sizeof early, 32, REAC_HEADAMP_PHANTOM, 1));
	CHK(reac_pacer_headamp_drain(&n->pacer) == 0 && !n->ha_waiting.n && !n->ha_asserted.n);
	joins(n, BOX_A);
	if (sink_headamp_capability(n) != REAC_HEADAMP_REFUSE_NONE) {
		fprintf(stderr, "the fixture does not open the door: nothing was tested\n");
		return 2;
	}

	static uint8_t buf[32768];
	const struct spa_pod *all = every_cell(buf, sizeof buf);
	if (!all)
		return 2;

	/* The store a restart starts from, with no directory: in memory only. */
	struct reac_headamp_stores *stores = reac_headamp_stores_new(NULL);
	n->ha_store = reac_headamp_stores_get(stores, "seg0");
	CHK(n->ha_store && kept(n).n == 0);

	/* 1. ONE WRITE, EVERY CELL, and no frame goes out while the door reads it. */
	sink_door_assert(n, all);
	CHK(n->ha_write_refused == REAC_HEADAMP_REFUSE_NONE);
	/* The case has to be the one this file is about: the ring refused some. */
	CHK(atomic_load(&n->pacer.ha_cmd_drops) == NCELLS - REAC_HEADAMP_CMD_RING);
	CHK(reac_pacer_headamp_drain(&n->pacer) == REAC_HEADAMP_CMD_RING);
	CHK(cells_of(&n->ha_asserted, BOX_A) == REAC_HEADAMP_CMD_RING);
	CHK(disagreements(n) == 0);
	/* 4. KEPT, ALL OF THEM, now that most still wait. */
	struct reac_headamp_bank k = kept(n);
	CHK(k.n == 1 && cells_of(&k, BOX_A) == NCELLS && cells_of(&k, BOX_B) == 0);
	for (int ch = 0; ch < REAC_HEADAMP_MAX_CH; ch++)
		for (int p = 0; p < REAC_HEADAMP_NPARAMS; p++)
			CHK(k.box[0].own.value[ch][p] == cell_value(ch, p));

	/* 2. THE REST IS NOT LOST. The next publish hands it over. */
	sink_headamp_flush(n);
	CHK(reac_pacer_headamp_drain(&n->pacer) == NCELLS - REAC_HEADAMP_CMD_RING);
	CHK(cells_of(&n->ha_asserted, BOX_A) == NCELLS);
	CHK(disagreements(n) == 0);
	for (int ch = 0; ch < REAC_HEADAMP_MAX_CH; ch++)
		for (int p = 0; p < REAC_HEADAMP_NPARAMS; p++)
			CHK(n->pacer.headamp.value[ch][p] == cell_value(ch, p));
	/* Nothing waits any more: another publish queues nothing. */
	sink_headamp_flush(n);
	CHK(reac_pacer_headamp_drain(&n->pacer) == 0);

	/* 3. A NEWER VALUE FOR A WAITING CELL WINS. Fill the ring again so the last cells
	 * wait, write phantom off for the very last channel while its `on` still waits, and
	 * let everything through: off is what the table and the property hold. */
	const int last = REAC_HEADAMP_MAX_CH - 1;
	sink_door_assert(n, all);
	CHK(reac_pacer_headamp_drain(&n->pacer) == REAC_HEADAMP_CMD_RING);
	static uint8_t one[512];
	sink_door_assert(n, one_cell(one, sizeof one, last, REAC_HEADAMP_PHANTOM, 0));
	sink_headamp_flush(n);
	reac_pacer_headamp_drain(&n->pacer);
	sink_headamp_flush(n);
	reac_pacer_headamp_drain(&n->pacer);
	CHK(n->pacer.headamp.value[last][REAC_HEADAMP_PHANTOM] == 0);
	CHK(n->ha_asserted.box[0].own.value[last][REAC_HEADAMP_PHANTOM] == 0);
	CHK(disagreements(n) == 0);
	k = kept(n);
	CHK(cells_of(&k, BOX_A) == NCELLS);
	CHK(k.box[0].own.value[last][REAC_HEADAMP_PHANTOM] == 0);

	/* 5. ANOTHER BOX JOINS while cells for the first one still wait. The door writes one
	 * cell to it; the ones that waited go to the box they were written for; and each table,
	 * the pacer's, the asserted one and the kept one, says so. */
	sink_door_assert(n, all);
	CHK(n->ha_waiting.n == 1);
	reac_pacer_headamp_drain(&n->pacer);
	joins(n, BOX_B);
	sink_headamp_follow_box(n);
	CHK(n->ha_box == BOX_B && cells_of(&n->ha_asserted, n->ha_box) == 0);
	CHK(!n->pacer.headamp.active);
	sink_door_assert(n, one_cell(one, sizeof one, 33, REAC_HEADAMP_PAD, 1));
	sink_headamp_flush(n);
	reac_pacer_headamp_drain(&n->pacer);
	CHK(n->ha_waiting.n == 0);
	CHK(cells_of(&n->ha_asserted, BOX_B) == 1 && disagreements(n) == 0);
	/* The cells of the box that is away do not count as open: no frame carries them now. */
	CHK(n->ha_carry.mac48 == BOX_B && n->ha_carry.cell[33][REAC_HEADAMP_PAD].kind == REAC_HEADAMP_OPEN_CHANGE);
	CHK(n->pacer.headamp.set[33][REAC_HEADAMP_PAD] == 1);
	CHK(cells_of(&n->ha_asserted, BOX_A) == NCELLS);
	k = kept(n);
	CHK(k.n == 2 && cells_of(&k, BOX_A) == NCELLS && cells_of(&k, BOX_B) == 1);
	joins(n, BOX_A);
	CHK(disagreements(n) == 0);
	CHK(n->pacer.headamp.value[last][REAC_HEADAMP_PHANTOM] == cell_value(last, REAC_HEADAMP_PHANTOM));

	/* 6. A LOSS WHILE EVERY CELL IS OPEN. The establishment opens the whole table; a frame is
	 * lost; every cell is sent once more, though the ring takes them in several publishes. */
	sink_headamp_carry(n);                   /* a look before it, as every 200 ms */
	atomic_store(&n->pacer.fsm_state, REAC_M_ESTABLISHED);
	memset(n->pacer.headamp.dirty, 0, sizeof n->pacer.headamp.dirty);
	atomic_fetch_add(&n->pacer.tx_errors, 1);
	/* Not yet sent by the scene, or by a change: neither is sent twice. */
	n->pacer.headamp.replay_width = 1;
	sink_headamp_carry(n);
	CHK(reac_pacer_headamp_drain(&n->pacer) == 0);
	n->pacer.headamp.replay_width = 0;
	memset(n->pacer.headamp.dirty, 1, sizeof n->pacer.headamp.dirty);
	sink_headamp_carry(n);
	CHK(reac_pacer_headamp_drain(&n->pacer) == 0);
	memset(n->pacer.headamp.dirty, 0, sizeof n->pacer.headamp.dirty);
	int again = 0, publishes = 0;
	for (int got = 1; got && publishes < NCELLS; publishes++) {
		sink_headamp_carry(n);
		again += got = reac_pacer_headamp_drain(&n->pacer);
	}
	CHK(again == NCELLS && publishes > 2);
	CHK(disagreements(n) == 0);
	/* Dropped and established again between two publishes: the scene was sent once more, so
	 * the table is open once more. */
	memset(n->ha_carry.cell, 0, sizeof n->ha_carry.cell);
	atomic_fetch_add(&n->pacer.drops[1], 1);
	sink_headamp_carry(n);
	CHK(n->ha_carry.cell[last][REAC_HEADAMP_PHANTOM].kind == REAC_HEADAMP_OPEN_SCENE);

	reac_headamp_stores_close(stores, 0);
	free(n);
	puts("test_reac_headamp_door: ok");
	return 0;
}
