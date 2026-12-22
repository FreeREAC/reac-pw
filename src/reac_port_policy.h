/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com> */

/* reac_port_policy: WHAT A MASTER HEARD ON A PORT DOES TO THE PORT.
 *
 * Operator, 2026-12-22 (openmixer arbitration spec §2d): a port stays silent until it has
 * listened, and a master heard keeps it silent. Joining a master transmits, so it is a
 * deliberate choice: a segment pinned `slave` or `box`, or a port set `listener = no`.
 *
 * THIS FILE IS THE WHOLE OF THAT CHOICE. Making `auto` join a master again is a change to
 * reac_port_policy_on_master and to nothing else. */
#ifndef REAC_PORT_POLICY_H
#define REAC_PORT_POLICY_H

#include <reac/reac_role.h>
#include <stdint.h>

/* `[port <nic>] listener =` in reac-pw.conf: absent, yes, no. */
enum reac_port_setting {
	REAC_PORT_AUTO = 0,   /* listen first; a master heard makes the port a Listener */
	REAC_PORT_LISTENER,   /* always a Listener, whatever a segment's role says      */
	REAC_PORT_FREE,       /* released by the operator: listen first, then the roles */
};

const char *reac_port_setting_name(enum reac_port_setting s);

/* Where a master was heard, as the policy needs it. */
struct reac_port_heard {
	enum reac_port_setting setting;
	enum reac_role_intent intent;  /* what the conf pins the segment it was heard on to   */
	uint16_t vid;                  /* 0 = untagged                                        */
	int other_ours;                /* ANOTHER segment of the port drives an enrolled box,
	                                * or the conf pins it to a role that sends            */
};

enum reac_port_act {
	REAC_PORT_PERMIT = 0,      /* the roles decide, joining included      */
	REAC_PORT_SILENCE_VLAN,    /* that VLAN alone becomes a Listener      */
	REAC_PORT_SILENCE_PORT,    /* the port and every VLAN on it           */
};

/* PURE. */
enum reac_port_act reac_port_policy_on_master(const struct reac_port_heard *w);

#endif
