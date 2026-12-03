// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>

/* reac_desk_defer — does this segment DEFER to a foreign desk as a TAP?
 *
 * One predicate, read at the serve, in the hunt's journal line and at a yield, so the
 * sentence and the act cannot drift apart (they did once: the journal said "joining as
 * SLAVE" over a segment served as a TAP). Pure: an intent and the hunt's arbitration.
 *
 * Pre: `hunt` may be NULL (no verdict yet: nothing defers). Post: 1 only when the hunt
 * reads a FOREIGN master classified as a DESK and the intent is one that defers. */
#ifndef REAC_DESK_DEFER_H
#define REAC_DESK_DEFER_H

#include <reac/reac_hunt.h>
#include <reac/reac_role.h>

static inline int reac_segment_defers_as_tap(enum reac_role_intent intent,
                                             const struct reac_hunt *hunt)
{
	/* ONLY A PINNED MASTER DEFERS. `auto` JOINS a foreign desk as a box (operator
	 * ruling 2026-12-03, arbitration §2): audio both ways, no pin. The 2026-09-14 option
	 * C made `auto` tap instead, because a COURTING slave of ours had kept a desk's own
	 * S-1608 from enrolling for 180 s; libreac's courtship is now bounded (4 s, then 10 s
	 * off the wire) and the slave answers the desk's identity poll at once. `tap` stays the
	 * explicit listen-only role. A slave and a box never defer (2026-09-17). A segment
	 * pinned MASTER still defers beside a desk, the only thing it can do that is not a
	 * fight, until the desk is gone. */
	if (!hunt || intent != REAC_ROLE_INTENT_MASTER)
		return 0;
	return hunt->arb.state == REAC_SEGMENT_FOREIGN && hunt->arb.rival == REAC_RIVAL_DESK;
}

#endif /* REAC_DESK_DEFER_H */
