// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>

/* See reac_port_policy.h: the one place that decides what a heard master does. */
#include "reac_port_policy.h"

const char *reac_port_setting_name(enum reac_port_setting s)
{
	switch (s) {
	case REAC_PORT_LISTENER: return "listener";
	case REAC_PORT_FREE:     return "free";
	case REAC_PORT_AUTO:     break;
	}
	return "auto";
}

enum reac_port_act reac_port_policy_on_master(const struct reac_port_heard *w)
{
	/* `listener` is stronger than any segment's role. */
	if (w->setting == REAC_PORT_LISTENER)
		return REAC_PORT_SILENCE_PORT;
	/* The two ways an operator says "join it". */
	if (w->setting == REAC_PORT_FREE)
		return REAC_PORT_PERMIT;
	if (w->intent == REAC_ROLE_INTENT_SLAVE || w->intent == REAC_ROLE_INTENT_BOX)
		return REAC_PORT_PERMIT;
	/* A VLAN pinned `tap` was declared to carry somebody else's master: that says nothing
	 * about its siblings. And a box of ours on another VLAN keeps its audio. */
	if (w->other_box || (w->vid != 0 && w->intent == REAC_ROLE_INTENT_TAP))
		return REAC_PORT_SILENCE_VLAN;
	return REAC_PORT_SILENCE_PORT;
}
