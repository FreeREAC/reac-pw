// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>

/* The port's three states over time: arbitration spec §2d, every sentence of "Listen first"
 * and "The latch". */
#include "reac_port_guard.h"
#include <stdio.h>
#include <string.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL %s:%d ", __FILE__, __LINE__); \
	printf(__VA_ARGS__); printf("\n"); fails++; } } while (0)

#define S 1000000000ull
static const struct reac_port_master DESK = { { 0, 0x40, 0xab, 1, 2, 3 }, 14, REAC_RIVAL_DESK };

static struct reac_port_guard fresh(enum reac_port_setting s)
{
	struct reac_port_guard g;
	reac_port_guard_init(&g, s);
	return g;
}

int main(void)
{
	struct reac_port_guard g = fresh(REAC_PORT_AUTO);
	/* SILENT WITH NO LINK, FOR EVER. */
	reac_port_guard_step(&g, 0, 100 * S);
	CHECK(!reac_port_guard_may_send(&g), "a port with no link may send");
	reac_port_guard_link(&g, 1, 0, 100 * S);
	reac_port_guard_step(&g, 0, 102 * S);
	CHECK(!reac_port_guard_may_send(&g), "it spoke inside the window");
	/* A master that has not said what it is holds the window open. */
	reac_port_guard_step(&g, 1, 104 * S);
	CHECK(!reac_port_guard_may_send(&g), "it spoke over an undecided master");
	reac_port_guard_step(&g, 0, 104 * S);
	CHECK(reac_port_guard_may_send(&g), "a wire with no master stayed shut");

	/* OUR OWN WAKE EDGE IS NOT A NEW WIRE; anybody else's is. */
	reac_port_guard_link(&g, 0, 1, 105 * S);
	reac_port_guard_link(&g, 1, 1, 106 * S);
	CHECK(reac_port_guard_may_send(&g), "our own edge started a new window");
	reac_port_guard_link(&g, 0, 0, 107 * S);
	CHECK(!reac_port_guard_may_send(&g), "a link that went away may send");
	reac_port_guard_link(&g, 1, 0, 200 * S);
	reac_port_guard_link(&g, 1, 0, 202 * S);   /* a level, not an edge */
	reac_port_guard_step(&g, 0, 203 * S);
	CHECK(reac_port_guard_may_send(&g), "a repeated level moved the window");

	/* A SECOND MASTER WHERE WE DROVE: a conflict, latched, and it stays. */
	CHECK(reac_port_guard_latch(&g, &DESK, 1) == 1, "the latch was not news");
	CHECK(g.state == REAC_PORT_IS_LISTENER && g.reason == REAC_PORT_WHY_CONFLICT, "not a conflict");
	CHECK(reac_port_guard_latch(&g, &DESK, 0) == 0 && g.reason == REAC_PORT_WHY_CONFLICT,
	      "the same master was news twice");
	reac_port_guard_link(&g, 0, 0, 300 * S);
	reac_port_guard_link(&g, 1, 0, 301 * S);
	reac_port_guard_step(&g, 0, 400 * S);
	CHECK(!reac_port_guard_may_send(&g), "a replug undid the latch");
	reac_port_guard_set(&g, REAC_PORT_AUTO, 400 * S);
	CHECK(!reac_port_guard_may_send(&g), "`auto` undid the latch");
	/* Setting it `listener` and back keeps what was HEARD. */
	reac_port_guard_set(&g, REAC_PORT_LISTENER, 401 * S);
	reac_port_guard_set(&g, REAC_PORT_AUTO, 402 * S);
	CHECK(g.state == REAC_PORT_IS_LISTENER, "the setting took a heard latch with it");
	/* `free` ends it, and still listens first. */
	reac_port_guard_set(&g, REAC_PORT_FREE, 403 * S);
	CHECK(g.state == REAC_PORT_LISTENING && !g.have_master, "free did not release");
	reac_port_guard_step(&g, 0, 405 * S);
	CHECK(!reac_port_guard_may_send(&g), "free skipped the window");
	reac_port_guard_step(&g, 0, 406 * S);
	CHECK(reac_port_guard_may_send(&g), "free never opened");
	reac_port_guard_set(&g, REAC_PORT_AUTO, 407 * S);
	CHECK(!reac_port_guard_may_send(&g), "free -> auto did not listen afresh");
	reac_port_guard_step(&g, 0, 410 * S);
	reac_port_guard_set(&g, REAC_PORT_FREE, 411 * S);
	CHECK(reac_port_guard_may_send(&g), "freeing a clear port silenced it");

	/* A LISTENER ONLY BECAUSE IT WAS SET, ends when the setting does. */
	g = fresh(REAC_PORT_LISTENER);
	reac_port_guard_link(&g, 1, 0, S);
	reac_port_guard_step(&g, 0, 50 * S);
	CHECK(!reac_port_guard_may_send(&g) && g.reason == REAC_PORT_WHY_SET, "listener = yes may send");
	reac_port_guard_latch(&g, &DESK, 0);
	CHECK(g.reason == REAC_PORT_WHY_SET && g.have_master, "the master heard is not named");
	reac_port_guard_set(&g, REAC_PORT_AUTO, 51 * S);
	CHECK(g.state == REAC_PORT_LISTENING && !g.have_master, "it did not listen first");

	/* A RESTART: what the kernel says is taken over, unless the operator freed the port. */
	g = fresh(REAC_PORT_AUTO);
	reac_port_guard_restore(&g, REAC_PORT_WHY_HEARD, &DESK);
	CHECK(g.state == REAC_PORT_IS_LISTENER && g.master.vid == 14, "the latch was not restored");
	g = fresh(REAC_PORT_AUTO);
	reac_port_guard_restore(&g, REAC_PORT_WHY_SET, NULL);
	CHECK(g.state == REAC_PORT_LISTENING, "a setting that is gone was restored");
	g = fresh(REAC_PORT_FREE);
	reac_port_guard_restore(&g, REAC_PORT_WHY_HEARD, &DESK);
	CHECK(g.state == REAC_PORT_LISTENING, "a freed port was latched by its past");

	/* THE LATCH AS TEXT. */
	g = fresh(REAC_PORT_AUTO);
	reac_port_guard_latch(&g, &DESK, 1);
	char a[64];
	enum reac_port_reason why; struct reac_port_master m; int have, bad;
	reac_port_latch_format(&g, a, sizeof a);
	CHECK(!strcmp(a, "reac-pw:listener:conflict:00:40:ab:01:02:03:14"), "alias is '%s'", a);
	CHECK(reac_port_latch_parse(a, &why, &m, &have, &bad) && !bad && have && m.vid == 14 &&
	      why == REAC_PORT_WHY_CONFLICT && !memcmp(m.mac, DESK.mac, 6), "it does not read back");
	CHECK(reac_port_latch_parse("reac-pw:listener:set", &why, &m, &have, &bad) && !bad && !have &&
	      why == REAC_PORT_WHY_SET, "a set latch does not read back");
	static const char *not_latches[] = { "", "reac-pw:served", "reac-pw:minted", "stage left" };
	for (unsigned i = 0; i < 4; i++)
		CHECK(!reac_port_latch_parse(not_latches[i], &why, &m, &have, &bad), "'%s' is a latch",
		      not_latches[i]);
	static const char *broken[] = { "reac-pw:listener:", "reac-pw:listener:heard:00:40",
		"reac-pw:listener:heard:00:40:ab:01:02:03:9999", "reac-pw:listener:heardx",
		"reac-pw:listener:heard:00:40:ab:01:02:03:14x" };
	for (unsigned i = 0; i < 5; i++)
		CHECK(reac_port_latch_parse(broken[i], &why, &m, &have, &bad) && bad && !have,
		      "'%s' was not a damaged latch", broken[i]);

	printf(fails ? "FAIL %d\n" : "OK\n", fails);
	return fails != 0;
}
