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
	/* A BOX NEVER DEFERS (2026-09-17), and neither does a slave or a tap: a desk on the
	 * wire is who a box or a recorder is there for, and a tap already is one. */
	if (!hunt || intent == REAC_ROLE_INTENT_SLAVE || intent == REAC_ROLE_INTENT_TAP ||
	    intent == REAC_ROLE_INTENT_BOX)
		return 0;
	return hunt->arb.state == REAC_SEGMENT_FOREIGN && hunt->arb.rival == REAC_RIVAL_DESK;
}

#endif /* REAC_DESK_DEFER_H */
