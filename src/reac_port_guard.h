/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com> */

/* reac_port_guard: MAY THIS PHYSICAL PORT SEND, AND IF NOT, WHY (arbitration spec §2d).
 *
 * PURE: no socket, no clock of its own. It is told the setting, the link edges, the time and
 * which master the ear named, and answers one word. Three states:
 *
 *   LISTENING  nothing leaves. The link is down, or has been up for less than the window.
 *   CLEAR      the window passed with no master: the roles decide.
 *   LISTENER   nothing leaves, and nothing but the operator ends it.
 *
 * What a master heard does is reac_port_policy.h's answer, not this file's. */
#ifndef REAC_PORT_GUARD_H
#define REAC_PORT_GUARD_H

#include "reac_port_policy.h"
#include <reac/reac_hunt.h>
#include <stddef.h>
#include <stdint.h>

/* Three desk announce periods, the bar the hunt uses for "nothing decides this wire". */
#define REAC_PORT_WINDOW_NS REAC_HUNT_WINDOW_NS

enum reac_port_state { REAC_PORT_LISTENING = 0, REAC_PORT_CLEAR, REAC_PORT_IS_LISTENER };

enum reac_port_reason {
	REAC_PORT_WHY_NONE = 0,
	REAC_PORT_WHY_SET,        /* `listener = yes`                                    */
	REAC_PORT_WHY_HEARD,      /* a master was heard before we drove anything          */
	REAC_PORT_WHY_CONFLICT,   /* a second master appeared where we were driving       */
};

const char *reac_port_state_name(enum reac_port_state s);     /* listening|clear|listener */
const char *reac_port_reason_name(enum reac_port_reason r);   /* none|set|heard|conflict  */

/* The other end's master, as the console names it. */
struct reac_port_master {
	uint8_t  mac[6];
	uint16_t vid;                /* 0 = untagged */
	enum reac_rival_kind kind;
};

struct reac_port_guard {
	enum reac_port_setting setting;
	enum reac_port_state   state;
	enum reac_port_reason  reason;
	struct reac_port_master master;
	int      have_master;
	int      up;
	uint64_t up_ns;              /* when this link came up */
};

void reac_port_guard_init(struct reac_port_guard *g, enum reac_port_setting setting);

/* A latch found in the kernel at start. Honoured unless the operator set the port `free`. */
void reac_port_guard_restore(struct reac_port_guard *g, enum reac_port_reason why,
                             const struct reac_port_master *m /* NULL = not known */);

/* The setting as the conf reads now. Safe to call every second. */
void reac_port_guard_set(struct reac_port_guard *g, enum reac_port_setting s, uint64_t now);

/* The link as the kernel has it now. `ours` = we took it down ourselves (a wake edge): the
 * wire was heard moments ago and is not listened to again. Only edges count. */
void reac_port_guard_link(struct reac_port_guard *g, int up, int ours, uint64_t now);

/* `undecided` = a master is on the wire that has not yet said what it is: keep listening. */
void reac_port_guard_step(struct reac_port_guard *g, int undecided, uint64_t now);

/* A master the policy answered REAC_PORT_SILENCE_PORT for. `driving` = we were the master of
 * that segment. Returns 1 when this made the port a Listener. */
int reac_port_guard_latch(struct reac_port_guard *g, const struct reac_port_master *m, int driving);

int reac_port_guard_may_send(const struct reac_port_guard *g);

/* THE LATCH AS TEXT, for the interface alias: `reac-pw:listener:<why>:<mac>:<vid>`, or
 * `reac-pw:listener:<why>` when no master is known. The alias outlives the daemon, and the
 * root half (packaging/reac-pw-listener) carries it across a replug and a reboot. */
#define REAC_PORT_LISTENER_ALIAS "reac-pw:listener:"
void reac_port_latch_format(const struct reac_port_guard *g, char *out, size_t cap);
/* 1 and the parts when `alias` is a latch, 0 for anything else. A latch that cannot be read
 * in full is still one (*damaged is then 1): the port stays silent, its master unknown. */
int reac_port_latch_parse(const char *alias, enum reac_port_reason *why,
                          struct reac_port_master *m, int *have_master, int *damaged);

#endif
