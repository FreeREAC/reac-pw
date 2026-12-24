// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>

/* reac_graph_driver — WHICH DEVICE DRIVES THE GRAPH, WHEN ITS CLOCK HAS NO NAME
 * (reac-pw#159).
 *
 * The graph-clock reference (#75) is admitted and graded by the driver's spa_io_clock
 * name, and SPA's ALSA PCM names its clock after the card index (`api.alsa.c-1`). A PCM
 * opened by card ID (`api.alsa.path = "hw:CODEC"`) gives SPA no index, and the name stays
 * EMPTY. An empty name is "not a hardware clock" to the admission rule, so the segment
 * fell to the box counter slope, which on a box locked to us is our own pace handed back:
 * measured 2026-12-04, the wire wandered -8 to -153 ppm and lost 12 frames and 39 slots in
 * 600 s, with no line saying why. Nodes WirePlumber makes carry the number and were never
 * affected.
 *
 * So an unnamed driver is identified by what it IS, not by what its clock is called: the
 * RT callback hands the driver's node id (spa_io_clock.id is the driver's global id) to
 * the main loop, which binds that node and reads its properties. An ALSA PCM is named
 * from its device path and node name, so the grading still sees "hdmi" in an HDMI sink's
 * name and still refuses it; anything else stays unnamed and is REFUSED BY NAME in the
 * journal, once per driver, because an unnamed clock we cannot identify may be a software
 * timer, and following one is following our own free-run while reporting lock.
 *
 * One per node (each node's stream has its own core). RT-safe on the RT side: two relaxed
 * or acquire atomics and a bounded seqlock copy, no allocation, no syscall. */
#ifndef REAC_GRAPH_DRIVER_H
#define REAC_GRAPH_DRIVER_H

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

#include <spa/node/io.h>
#include <spa/utils/dict.h>
#include <spa/utils/hook.h>

struct pw_stream;
struct pw_registry;
struct pw_proxy;

/* PURE. The clock name for an unnamed driver whose node properties are `props`: an ALSA
 * PCM (factory.name api.alsa.pcm.*, or an api.alsa.path) is named
 * "api.alsa.<path>:<node.name>", truncated to `cap`. Returns 1 and fills `out`; returns 0
 * otherwise and points `*why` at a static reason.
 * pre:  out != NULL, cap >= 16; props may be NULL (refused); why may be NULL.
 * post: on 1, out is a NUL-terminated name that reac_clock_name_is_hardware accepts; on
 *       0, out is "" and *why is set. */
int reac_graph_driver_label(const struct spa_dict *props, char *out, size_t cap,
                            const char **why);

struct reac_graph_driver {
	/* RT -> main: the id of the unnamed driver last seen; SPA_ID_INVALID = none. */
	_Atomic uint32_t want_id;
	/* main -> RT: the id whose name is in `label`; SPA_ID_INVALID while it is written.
	 * Its own 64 bytes, as long as spa_io_clock.name: the pacer's 28-byte label would cut
	 * an HDMI sink's node name before the "hdmi" the grading refuses it by. */
	_Atomic uint32_t named_id;
	_Atomic uint32_t label_seq;     /* odd = being written */
	char label[64];
	/* Main loop only. */
	uint32_t asked_id;              /* the id bound (or settled); SPA_ID_INVALID = none */
	struct pw_registry *registry;
	struct pw_proxy *node;
	struct spa_hook node_listener;
	struct spa_hook proxy_listener;
	int drop_pending;               /* the node answered; drop its proxy on the next poll */
	const char *who;                /* the node's own name, for its journal lines */
};

/* MAIN LOOP. A zeroed struct is not ready: call this before the stream can run.
 * post: want_id == named_id == asked_id == SPA_ID_INVALID, nothing bound. */
void reac_graph_driver_init(struct reac_graph_driver *gd, const char *who);

/* REALTIME. The name to grade the driver of `c` by: its own clock name when it has one;
 * else, when the main loop has identified this driver, the name it composed (copied into
 * buf); else "" (refused downstream). An unnamed driver's id is handed to the main loop.
 * pre:  c != NULL, buf != NULL, cap >= sizeof gd->label; gd may be NULL.
 * post: never NULL; returns c->name, buf, or "". */
const char *reac_graph_driver_name(struct reac_graph_driver *gd,
                                   const struct spa_io_clock *c, char *buf, size_t cap);

/* MAIN LOOP, on the node's timer. Binds the driver the RT side asked about, once per id,
 * on `stream`'s core, and logs what it found (a name, or a refusal by name).
 * pre:  gd initialised; stream may be NULL (nothing happens). */
void reac_graph_driver_poll(struct reac_graph_driver *gd, struct pw_stream *stream);

/* MAIN LOOP. Drops every proxy; call BEFORE the stream (and its core) is destroyed.
 * post: as after init, the label kept (nothing reads it until a new id is named). */
void reac_graph_driver_reset(struct reac_graph_driver *gd);

#endif /* REAC_GRAPH_DRIVER_H */
