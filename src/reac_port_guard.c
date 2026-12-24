// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>

/* See reac_port_guard.h. */
#include "reac_port_guard.h"

#include <stdio.h>
#include <string.h>

const char *reac_port_state_name(enum reac_port_state s)
{
	return s == REAC_PORT_IS_LISTENER ? "listener" : s == REAC_PORT_CLEAR ? "clear" : "listening";
}

const char *reac_port_reason_name(enum reac_port_reason r)
{
	switch (r) {
	case REAC_PORT_WHY_SET:      return "set";
	case REAC_PORT_WHY_HEARD:    return "heard";
	case REAC_PORT_WHY_CONFLICT: return "conflict";
	case REAC_PORT_WHY_NONE:     break;
	}
	return "none";
}

/* Start over: silent until the window has passed on the link as it is now. */
static void listen_afresh(struct reac_port_guard *g, uint64_t now)
{
	g->state = REAC_PORT_LISTENING;
	g->reason = REAC_PORT_WHY_NONE;
	g->have_master = 0;
	memset(&g->master, 0, sizeof g->master);
	g->up_ns = now;
}

void reac_port_guard_init(struct reac_port_guard *g, enum reac_port_setting setting)
{
	memset(g, 0, sizeof *g);
	g->setting = setting;
	if (setting == REAC_PORT_LISTENER) {
		g->state = REAC_PORT_IS_LISTENER;
		g->reason = REAC_PORT_WHY_SET;
	}
}

void reac_port_guard_restore(struct reac_port_guard *g, enum reac_port_reason why,
                             const struct reac_port_master *m)
{
	if (g->setting == REAC_PORT_FREE)
		return;
	/* A Listener only because the setting said so, and it no longer does. */
	if (why == REAC_PORT_WHY_SET && g->setting != REAC_PORT_LISTENER)
		return;
	g->state = REAC_PORT_IS_LISTENER;
	g->reason = why;
	if (m) {
		g->master = *m;
		g->have_master = 1;
	}
}

void reac_port_guard_set(struct reac_port_guard *g, enum reac_port_setting s, uint64_t now)
{
	const enum reac_port_setting was = g->setting;
	if (s == was)
		return;
	g->setting = s;
	if (s == REAC_PORT_LISTENER) {
		if (g->state != REAC_PORT_IS_LISTENER) {
			g->state = REAC_PORT_IS_LISTENER;
			g->reason = REAC_PORT_WHY_SET;
		}
		return;
	}
	/* `free` ends every latch; `auto` ends only one the setting itself made, and a port
	 * coming back from `free` is heard again before it is trusted. */
	if (s == REAC_PORT_FREE ? g->state == REAC_PORT_IS_LISTENER
	                        : was == REAC_PORT_FREE || g->reason == REAC_PORT_WHY_SET)
		listen_afresh(g, now);
}

void reac_port_guard_link(struct reac_port_guard *g, int up, int ours, uint64_t now)
{
	if (!!up == g->up)
		return;
	g->up = !!up;
	if (up)
		g->up_ns = now;
	if (!ours && g->state == REAC_PORT_CLEAR)
		g->state = REAC_PORT_LISTENING;
}

void reac_port_guard_step(struct reac_port_guard *g, int undecided, uint64_t now)
{
	if (g->state == REAC_PORT_LISTENING && g->up && !undecided &&
	    now >= g->up_ns && now - g->up_ns >= REAC_PORT_WINDOW_NS)
		g->state = REAC_PORT_CLEAR;
}

int reac_port_guard_latch(struct reac_port_guard *g, const struct reac_port_master *m, int driving)
{
	/* Whose master it is stays current even where the latch was made by something else. */
	if (g->state == REAC_PORT_IS_LISTENER) {
		if (!g->have_master || g->reason == REAC_PORT_WHY_SET) {
			g->master = *m;
			g->have_master = 1;
		}
		return 0;
	}
	g->state = REAC_PORT_IS_LISTENER;
	g->reason = driving ? REAC_PORT_WHY_CONFLICT : REAC_PORT_WHY_HEARD;
	g->master = *m;
	g->have_master = 1;
	return 1;
}

int reac_port_guard_may_send(const struct reac_port_guard *g)
{
	return g->state == REAC_PORT_CLEAR;
}

void reac_port_latch_format(const struct reac_port_guard *g, char *out, size_t cap)
{
	const uint8_t *m = g->master.mac;
	if (g->have_master)
		snprintf(out, cap, REAC_PORT_LISTENER_ALIAS "%s:%02x:%02x:%02x:%02x:%02x:%02x:%u",
		         reac_port_reason_name(g->reason), m[0], m[1], m[2], m[3], m[4], m[5],
		         (unsigned)g->master.vid);
	else
		snprintf(out, cap, REAC_PORT_LISTENER_ALIAS "%s", reac_port_reason_name(g->reason));
}

int reac_port_latch_parse(const char *alias, enum reac_port_reason *why,
                          struct reac_port_master *m, int *have_master, int *damaged)
{
	const size_t pre = sizeof REAC_PORT_LISTENER_ALIAS - 1;
	*have_master = 0;
	*damaged = 0;
	*why = REAC_PORT_WHY_HEARD;
	memset(m, 0, sizeof *m);
	if (!alias || strncmp(alias, REAC_PORT_LISTENER_ALIAS, pre) != 0)
		return 0;
	static const enum reac_port_reason all[] = {
		REAC_PORT_WHY_SET, REAC_PORT_WHY_HEARD, REAC_PORT_WHY_CONFLICT };
	const char *p = alias + pre;
	*damaged = 1;
	for (size_t i = 0; i < sizeof all / sizeof all[0]; i++) {
		const char *n = reac_port_reason_name(all[i]);
		const size_t len = strlen(n);
		if (strncmp(p, n, len) != 0 || (p[len] && p[len] != ':'))
			continue;
		*why = all[i];
		if (!p[len]) {
			*damaged = 0;
			return 1;
		}
		unsigned b[6], vid;
		int used = 0;
		if (sscanf(p + len, ":%2x:%2x:%2x:%2x:%2x:%2x:%4u%n", &b[0], &b[1], &b[2], &b[3],
		           &b[4], &b[5], &vid, &used) == 7 && !p[len + (size_t)used] && vid <= 4094) {
			for (int k = 0; k < 6; k++)
				m->mac[k] = (uint8_t)b[k];
			m->vid = (uint16_t)vid;
			m->kind = REAC_RIVAL_UNKNOWN;
			*have_master = 1;
			*damaged = 0;
		}
		return 1;
	}
	/* A latch whose reason cannot be read is still a latch: silence is the safe reading. */
	return 1;
}
