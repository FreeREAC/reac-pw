/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
 *
 * reac_headamp_carry — was a preamp cell carried by a frame that left?
 *
 * A cell goes to the box in one record of one frame, and the box does not answer. The
 * sender can lose that frame: the kernel drops one that is handed over after its launch
 * time, and says so later, on a queue the sender reads eight times a second. It says how
 * many it dropped, not which. So a cell stays OPEN until its record went out and no frame
 * was lost from before it was handed over until REAC_HEADAMP_CARRY_NS after. When one was,
 * the cell is sent again. A cell that was carried is never sent again: a value set at the
 * box's own panel stays.
 *
 * This says what left this machine, not what the box did with it.
 *
 * Pure: no clock, no pacer, no PipeWire. One thread. */
#ifndef REAC_HEADAMP_CARRY_H
#define REAC_HEADAMP_CARRY_H

#include <reac/reac_headamp_bank.h>
#include <stdint.h>

/* The sender reads the kernel's list every 125 ms; the rest is for the frame's own launch
 * and a late thread. The sink asks every 200 ms, so a cell is known carried on the second
 * look: within 0.4 s of a change that was not lost. */
#define REAC_HEADAMP_CARRY_NS (160ull * 1000000ull)

enum reac_headamp_carry_kind {
	REAC_HEADAMP_CARRIED = 0,
	REAC_HEADAMP_OPEN_SCENE,        /* sent by an establishment; still shown as asserted */
	REAC_HEADAMP_OPEN_CHANGE,       /* a client's change: not asserted before it is carried */
};

/* All zero is: no box, nothing open. */
struct reac_headamp_carry {
	uint64_t mac48;                 /* the box the cells are for */
	uint64_t session;               /* the establishment they are in; 0 = none */
	uint64_t lost;                  /* the sender's count of lost frames at the last look */
	struct reac_headamp_carry_cell {
		uint64_t lost;          /* that count from before the cell was handed over */
		uint64_t sent_ns;       /* the first look that found it sent; 0 = not yet */
		uint8_t kind;           /* reac_headamp_carry_kind */
	} cell[REAC_HEADAMP_MAX_CH][REAC_HEADAMP_NPARAMS];
};

/* A change was handed to the sender for the box `mac48`.
 *
 * PRE:  ch and param are a cell of the table; `lost` was read BEFORE the hand-over.
 * POST: the cell is open. Cells of another box are forgotten: that box gets its whole
 *       table when it is back. */
void reac_headamp_carry_change(struct reac_headamp_carry *c, uint64_t mac48, uint8_t ch,
                               uint8_t param, uint64_t lost);

/* Look at the segment, before the cells.
 *
 * PRE:  `session` is 0 when no box is established, and another number for each
 *       establishment; `set` is the table of the box `mac48`.
 * POST: a new establishment opens every set cell, from the count of the look before it,
 *       because it sends each once. Outside an establishment no cell counts as sent. */
void reac_headamp_carry_look(struct reac_headamp_carry *c, uint64_t mac48, uint64_t session,
                             uint64_t lost, const struct reac_headamp_cells *set);

/* One open cell. `queued`: its record has not gone out yet.
 *
 * PRE:  reac_headamp_carry_look was called with this `lost`.
 * POST: returns 1 when it has to be sent again; the caller hands it over and calls
 *       reac_headamp_carry_again, or leaves it, and is asked again. Returns 0 otherwise,
 *       and the cell is REAC_HEADAMP_CARRIED once it is known to have left. */
int reac_headamp_carry_step(struct reac_headamp_carry *c, uint8_t ch, uint8_t param,
                            int queued, uint64_t now_ns);

/* The cell was handed over again.
 * PRE:  as reac_headamp_carry_change.   POST: open as before, and not sent yet. */
void reac_headamp_carry_again(struct reac_headamp_carry *c, uint8_t ch, uint8_t param,
                              uint64_t lost);

/* Take the changes that are still open out of a table that is to be shown.
 * PRE:  `t` is the table of the box `mac48`.   POST: `t` holds no open change. */
void reac_headamp_carry_hide(const struct reac_headamp_carry *c, uint64_t mac48,
                             struct reac_headamp_cells *t);

#endif /* REAC_HEADAMP_CARRY_H */
