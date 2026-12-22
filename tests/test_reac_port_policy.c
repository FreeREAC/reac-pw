// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>

/* The whole table of what a heard master does to a port (arbitration spec §2d). */
#include "reac_port_policy.h"
#include <stdio.h>
#include <string.h>

int main(void)
{
	static const struct { struct reac_port_heard w; enum reac_port_act want; const char *why; } t[] = {
		{ { REAC_PORT_AUTO, REAC_ROLE_INTENT_AUTO, 0, 0 }, REAC_PORT_SILENCE_PORT, "auto never joins" },
		{ { REAC_PORT_AUTO, REAC_ROLE_INTENT_AUTO, 14, 0 }, REAC_PORT_SILENCE_PORT, "a tagged master silences the port" },
		{ { REAC_PORT_AUTO, REAC_ROLE_INTENT_MASTER, 0, 0 }, REAC_PORT_SILENCE_PORT, "a master pin does not outrank the wire" },
		{ { REAC_PORT_AUTO, REAC_ROLE_INTENT_SLAVE, 0, 0 }, REAC_PORT_PERMIT, "slave was asked for" },
		{ { REAC_PORT_AUTO, REAC_ROLE_INTENT_BOX, 0, 0 }, REAC_PORT_PERMIT, "box was asked for" },
		{ { REAC_PORT_AUTO, REAC_ROLE_INTENT_TAP, 0, 0 }, REAC_PORT_SILENCE_PORT, "an untagged tap is the port" },
		{ { REAC_PORT_AUTO, REAC_ROLE_INTENT_TAP, 14, 0 }, REAC_PORT_SILENCE_VLAN, "a tapped VLAN spares its siblings" },
		{ { REAC_PORT_AUTO, REAC_ROLE_INTENT_AUTO, 14, 1 }, REAC_PORT_SILENCE_VLAN, "our box on another VLAN keeps its audio" },
		{ { REAC_PORT_LISTENER, REAC_ROLE_INTENT_SLAVE, 0, 0 }, REAC_PORT_SILENCE_PORT, "listener beats a slave pin" },
		{ { REAC_PORT_LISTENER, REAC_ROLE_INTENT_AUTO, 14, 1 }, REAC_PORT_SILENCE_PORT, "listener beats our own box" },
		{ { REAC_PORT_FREE, REAC_ROLE_INTENT_AUTO, 0, 0 }, REAC_PORT_PERMIT, "free joins" },
		{ { REAC_PORT_FREE, REAC_ROLE_INTENT_MASTER, 14, 1 }, REAC_PORT_PERMIT, "free never latches" },
	};
	int fails = 0;
	for (unsigned i = 0; i < sizeof t / sizeof t[0]; i++) {
		const enum reac_port_act got = reac_port_policy_on_master(&t[i].w);
		if (got != t[i].want) {
			printf("FAIL %s: got %d want %d\n", t[i].why, (int)got, (int)t[i].want);
			fails++;
		}
	}
	if (strcmp(reac_port_setting_name(REAC_PORT_AUTO), "auto") ||
	    strcmp(reac_port_setting_name(REAC_PORT_LISTENER), "listener") ||
	    strcmp(reac_port_setting_name(REAC_PORT_FREE), "free")) {
		printf("FAIL setting names\n");
		fails++;
	}
	printf(fails ? "FAIL %d\n" : "OK\n", fails);
	return fails != 0;
}
