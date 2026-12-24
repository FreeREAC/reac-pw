// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>

/* reac_sink_node — the REAC-master TX sink node (reac:playback).
 *
 * FUNCTIONAL:
 *   - pw_filter registered Audio/Sink with N INPUT mono ports (the channel count)
 *   - realtime process() de-stages each quantum into 12-sample REAC frames,
 *     encodes them with reac_downstream_build (libreac), and SUBMITS them to the SCHED_FIFO cadence
 *     pacer (reac_pacer) — NO syscall on the RT graph thread.
 *   - the pacer thread clocks the wire at a fixed pps and stamps the master
 *     JOIN/HOLD handshake (reac_master: probe -> cdea 04 03 grant -> established
 *     cdea 01 03 channel-map + cfea announce ~1/s) onto the downstream broadcast,
 *     so a real Roland stagebox slaves to us. PipeWire resamples the app rate
 *     INTO our advertised REAC rate.
 *
 * Verified by construction + loopback (a tone reaches the wire FILLER audio); a
 * real desk LINKING is the hardware-verify gate (no desk on the bench). See
 * DESIGN.md S2 (master handshake) + S6 (pacer) + the hardware-verify gate.
 */
#ifndef REAC_SINK_NODE_H
#define REAC_SINK_NODE_H

#include <stdint.h>
#include "reac_wake.h"   /* struct reac_wake_obs — what the wake ladder reads from here */

#include <stddef.h>
#include <reac/reac.h>   /* REAC_FRAME_BYTES, the knock's answer frames */
#include <reac/transport/reac_ring.h>

struct reac_rx;   /* reac_rx.h — the BOX clock reference measurement source (#75) */
struct reac_pacer;             /* reac_pacer.h — the cadence + the clock discipline */

struct pw_loop;
struct reac_sink_node;
struct reac_source_node;       /* reac_source_node.h — the peer reac-capture node (#208) */
struct reac_box_model;         /* reac_ctrl.h — the autodetected box (in/out widths) */
struct reac_headamp_setting;   /* reac_headamp_tx.h — optional master head-amp table */

/* THE CLOCK DISCIPLINE SHIPS ON (0.5.0).
 *
 * A daemon that OWNS a segment's pace and free-runs it is misconfigured in principle:
 * every box on the wire locks to our rhythm, so that rhythm has to be worth propagating.
 * Free-run becomes the fallback that is REPORTED, never the silent normal.
 *
 * The rig gate ENV-KNOBS.md set for the promotion has been walked: the live master rig
 * has run with REACPW_CLOCK_FOLLOW=1 and REACPW_CLOCK_REF=Babyface continuously since
 * 2026-09-07 20:55 with no incident, the transcript naming the reference on every change
 * (`locked to graph clock (api.alsa.0)`, applied correction settling in the tens of ppm,
 * `acquiring box counter slope` when the graph clock is not there). Every safety the
 * knob shipped with is unchanged and is what makes the default safe: a structurally
 * unusable reference (a display sink, a software timer) is refused whatever is
 * designated, measured instability outranks the operator's designation, the period is
 * only ever slewed and never phase-stepped, and with no reference at all the pacer
 * free-runs AND SAYS SO. REACPW_CLOCK_FOLLOW=0 opts out. */
#define REAC_CLOCK_FOLLOW_DEFAULT 1

struct reac_sink_cfg {
	const char *ifname;   /* TX NIC (raw AF_PACKET 0x8819) */
	int channels;         /* the box's input count (<= 40) */
	int sample_rate;      /* fixed pps authority: 44100/48000/96000 */
	const uint8_t *src_mac;   /* stable Roland-OUI src MAC for the virtual box */
	const uint8_t *master_mac;/* unicast destination once linked */
	uint8_t pace_code;    /* the impersonated mixer profile's default pace
	                           * code (0 = 48 kHz, 1 = 96 kHz); the pacer
	                           * overwrites cfea[19] + ENROLL from --rate before
	                           * either reaches the wire (see reac_pace_code,
	                           * <reac/reac.h>).                                */
	const char *inst;         /* per-instance node suffix -> "reac-playback.<inst>"
	                           * so one master per REAC VLAN coexists. NULL = bare. */
	const char *label;        /* operator box name for the node description        */
	/* Optional MASTER head-amp values, for every box and for each one known, copied by
	 * the pacer. */
	const struct reac_headamp_bank *headamps;
	/* Where a cell the door accepts is kept past this node (reac_headamp_store.h), or NULL
	 * for nowhere. It outlives the node, and the table above already holds what is in it. */
	struct reac_headamp_store *headamp_store;
	/* Clock discipline (#75), forwarded to the pacer. 0 = the pacer free-runs on
	 * CLOCK_MONOTONIC and no reference is ever read; 1 = the best-reference ladder
	 * disciplines the cadence. THE SHIPPED DEFAULT IS ON — REAC_CLOCK_FOLLOW_DEFAULT
	 * below, docs/ENV-KNOBS.md (REACPW_CLOCK_FOLLOW). A zero-initialised cfg still
	 * means OFF: main.c carries the default because a default is a product decision,
	 * not a property of a struct a test may zero. */
	int clock_follow;
	/* 1 when the opening rate was ASSERTED (--rate / conf) — see reac_pacer_cfg. */
	int rate_asserted;
	/* Operator-DESIGNATED clock reference (#77): a case-insensitive SUBSTRING of
	 * the device name ("Babyface"), from REACPW_CLOCK_REF. A device that matches
	 * outranks every name heuristic — the operator knows their hardware and we do
	 * not. NULL/empty (the default) designates nothing, and nothing about the
	 * grading or the selection changes. Inert unless clock_follow is set. */
	const char *clock_ref;
	/* Slot-debt catch-up budget, passed straight through to the pacer. 0 = the
	 * measured default, -1 = off. See reac_pacer.h. */
	int catchup_max_slots;
	/* TX rate matching. Nonzero = OFF, which is the shipping default and the
	 * state a zero-initialised cfg does NOT get — callers must say what they
	 * want, because this one is not a safe-by-omission choice in either
	 * direction. main.c sets it from REACPW_RATE_MATCH (=1 opts in). The reason
	 * the default is off is written where it is set, in main.c: the loop's sign
	 * is verified on hardware and its measurement phase is not. */
	int rate_match_off;
	/* Nonzero = REACPW_PACER_TRIM=0: a master holds its TX ring with the resampler
	 * (reac-pw#157) instead of its own pace (reac_pace_trim.h, reac-pw#160). */
	int pace_trim_off;
	/* THE SLAVE'S UPSTREAM CARRIER (0.5.6). Set on a segment JOINED to a box master:
	 * this node runs with NO pacer and NO socket of its own, and its process() writes
	 * the graph's PCM into this planar ring for `reac_slave` to place in the box's
	 * slots and unicast at the wire rate. It is the same node an operator patches in
	 * the master role — same ports, same gain staging, same identity — because a
	 * second playback node would be a second answer to "where do this segment's
	 * outputs come from". NULL = the master role: the pacer owns the wire.
	 *
	 * 0.5.5 sent a DESK'S DOWNSTREAM here instead, which the ground-truth capture
	 * retired: a box on M grants a SLAVE and never announces, so what reaches its
	 * outputs is an upstream at ITS width, unicast to it (DESIGN.md 0.5.6). */
	struct reac_ring *upstream_ring;
	/* Where the slave reads how much one graph cycle puts into that ring, in samples
	 * (reac_slave.graph_quantum): it keeps the ring as short as that allows. Written by
	 * the RT thread. NULL = nobody asks. */
	_Atomic uint32_t *upstream_quantum;
	/* WHAT THE BOX ANSWERED THE KNOCK WITH (#40, reac_knock_wire.h). A cold box answers
	 * one complete scene transfer with its declaration, ONCE, and then waits for the
	 * ENROLL of the master it reported to; the knock's master is not the pacer's, so the
	 * pacer's master is handed the answer before its thread starts (reac_pacer_rx_ingest
	 * is pacer-thread-only, and before reac_pacer_start no pacer thread exists). It holds
	 * the edge until its own push completes, then grants. NULL / 0 = nothing answered. */
	const uint8_t (*knock_answer)[REAC_FRAME_BYTES];
	const size_t *knock_answer_len;
	int n_knock_answer;
	/* HOW MANY WHOLE SCENE TRANSFERS THE KNOCK DELIVERED before it was answered (#58).
	 * The box answered one of them with its commit report and its JOIN, so the master
	 * that is handed that answer starts with the transfer already delivered and grants
	 * the carried JOIN on its first slot — it does not re-push and hold the grant for the
	 * 0.7 s its own transfer takes. 0 = the box answered a control knock with no push
	 * complete, and the master pushes first, as before. */
	uint64_t knock_pushes;
};

/* Create the sink node = the REAC MASTER ENGINE: opens the AF_PACKET 0x8819 TX
 * socket on cfg->ifname (needs CAP_NET_RAW), starts the SCHED_FIFO cadence pacer
 * (which drives establishment AND recognizes the box on the wire) and the main-
 * loop event/log drain. The pw_filter GRAPH NODE is NOT created here — it is
 * DEFERRED to reac_sink_node_ensure so nothing is exposed in the graph until a
 * box is autodetected (or the caller sizes it explicitly). Returns NULL (and
 * logs) if the TX socket can't open. `tx_ring` is reserved for the future
 * slot-pacer cut; the direct-emit path ignores it. cfg->channels is ignored (the
 * width comes from ensure); cfg->label seeds the first ensure's label. */
struct reac_sink_node *reac_sink_node_new(struct pw_loop *loop,
                                          struct reac_ring *tx_ring,
                                          const struct reac_sink_cfg *cfg);

/* THE OTHER DOOR OF A BOX-MASTER SEGMENT SAYS THE SAME THING (0.5.6-8).
 *
 * A segment joined to a stagebox on M has two nodes and a console folds them into one row,
 * so a pair that disagrees reads as a resync in progress. Measured on the rig: after the
 * engine reached ESTABLISHED the capture door published `reac.link-state=established` and
 * this node was still at its create-time `probing`, because on that path the sink runs with
 * no pacer and therefore no badge timer to move it.
 *
 * So main pushes the same answer here that it publishes on the door, through the SAME
 * composer (`reac_box_master_identity_publish`) the capture node uses — one function writes
 * `reac.link-state` / `reac.box-model` / `reac.box-width` / `reac.box.mac` in this daemon,
 * and a second spelling of them is exactly what produced the mismatch. Idempotent: PipeWire
 * merges, and the values only move when the engine's state does.
 *
 * MASTER-ROLE NODES NEVER REACH THIS. There the badge timer owns those keys off the pacer's
 * own FSM, and two writers on one fact is the thing being fixed. */
void reac_sink_node_publish_box_master(struct reac_sink_node *n,
                                       unsigned width, uint64_t mac48, int enrolled);

/* Bring the reac-playback GRAPH NODE to `channels` INPUT ports labelled `label`,
 * WITHOUT disturbing the running pacer/master (the sink owns the recognizer, so it
 * must never be torn down to resize). ONE entry point, callable from the
 * recognition path:
 *   - `channels` == 0                  -> no node: take it down if it is up
 *       (reac_sink_node_unpublish). A zero-width stream is not portless; the graph
 *       gives it a stereo pair, so a box with no outputs has no reac-playback.
 *   - no filter yet                    -> create it at `channels`/`label`.
 *   - exists, same width AND label      -> no-op (identical box).
 *   - exists, width OR label changed    -> destroy + rebuild the pw_filter (the
 *       pacer keeps running throughout). A rebuild is used even when only the label
 *       changes (a same-out-width swap, e.g. S-1608 -> S-4000S) because
 *       pw_filter_update_properties does NOT re-stamp a live node's node.description
 *       / box-model / discovery props to the registry — only a fresh filter's
 *       creation-time props propagate.
 * Gain state + the pacer persist across a rebuild; the fresh filter's badge props
 * (link-state / box-model / discovery / latency) are stamped from the pacer
 * snapshot. Returns 0, or -1 on a failed (re)build. */
int reac_sink_node_ensure(struct reac_sink_node *n, int channels, const char *label);

/* TAKE THE reac-playback GRAPH NODE OFF THE GRAPH, leaving the pacer, the master engine
 * and the recognizer running. The counterpart to _ensure, for the one case that needs it:
 * the box that this segment was serving has LEFT (the FSM cleared recognized_box), and a
 * node that outlives its box is a device the console keeps patching into
 * (2026-09-16-segments-and-roles-are-autodetected, amendment). The
 * engine keeps driving the wire — that is how the next box is found — and the next
 * _ensure builds a fresh filter at its width. Idempotent; a node that is not there is
 * not an error. */
void reac_sink_node_unpublish(struct reac_sink_node *n);

/* The row the box on this segment is sized from, or NULL while no box has declared
 * itself: the fixed-matrix row its config-announce matched, or — for a declaration no
 * row matches — a row built from its declared widths (reac_box_row.h). The main-loop
 * autodetect watcher polls this to decide the reac-capture (in_ch) / reac-playback
 * (out_ch) widths. MAIN LOOP only. */
const struct reac_box_model *reac_sink_node_recognized_box(struct reac_sink_node *n);

/* Take (read+clear) the pending accepted reac.cfg.rate for a clean segment re-open,
 * 0 if none. Main's poll timer calls this; see reac_sink_node.c param_changed. */
int reac_sink_node_take_reopen_rate(struct reac_sink_node *n);
/* Cycles the RT callback skipped because the stream buffer had too few planes, an absent
 * data or chunk pointer, or a plane shorter than the cycle (reac_rt_planes.h). */
uint32_t reac_sink_node_bad_buffers(const struct reac_sink_node *n);
/* Audio frames (samples per channel) the RT callback handed to the downstream ring
 * (the slave's upstream ring, or the pacer's frame ring) and the ring refused. */
uint32_t reac_sink_node_dropped_frames(const struct reac_sink_node *n);

/* Take the pending accepted reac.cfg.role for a clean re-open in the other engine
 * (master<->slave), or -1 if none. Main's poll timer calls this. */
int reac_sink_node_take_reopen_role(struct reac_sink_node *n);

/* Wire the SEGMENT's role lifecycle record (reac_role_swap.h), owned by the
 * listener. A role change destroys this node, so the record that answers for the
 * swap has to outlive it; this node borrows it to publish
 * reac.cfg.role.state and to file an accepted assertion against it. NULL detaches
 * — the node then answers with the decision core alone, which never claims a swap
 * happened. */
struct reac_role_swap;
/* THE BOX NAMES ITS NODE PAIR (trunk-VLAN spec §11): set the suffix the NEXT filter
 * build uses, "reac-playback.<inst>". Pre: `inst` non-empty and shorter than 64 bytes.
 * Post: 0, and the published node (if any) is untouched until the caller unpublishes
 * and ensures again; -1 and nothing changed otherwise. reac.segment does not move: it
 * stays the segment the cfg named at create. Main loop only. */
int reac_sink_node_set_inst(struct reac_sink_node *n, const char *inst);

void reac_sink_node_set_role_swap(struct reac_sink_node *n, struct reac_role_swap *swap);

/* Wire the peer reac-capture node's SLOT (#208) so the sink's main-loop badge timer
 * also keeps the source node's reac.link-state / box-model / box-width in sync — the
 * capture node has no pacer handle of its own. Pass the address of main's source-node
 * pointer (`&src`) so a source rebuilt on a live box-width change is followed. Call once
 * after both nodes exist; pass NULL slot to detach. */
void reac_sink_node_set_peer_source(struct reac_sink_node *n,
                                    struct reac_source_node **src_slot);

/* THE PEER reac-capture NODE WAS REPLACED — stamp the live badges onto the new one NOW.
 *
 * The badge push rides a CHANGE guard (link-state / model / width / box MAC), which is
 * right for a poll and wrong for a rebuild: a capture node rebuilt because it never
 * reached the graph comes back at the create-time seed — box-model "none", width "0x0",
 * no MAC — and nothing has changed from the sink's point of view, so the guard keeps it
 * that way until the box next drops or swaps. Measured 2026-09-08 in the veth job proof,
 * on the recovery path that exists to fix exactly this class of silence. Main loop only. */
void reac_sink_node_restamp_peer(struct reac_sink_node *n);

/* The segment's clock discipline, so the OTHER node of the pair can publish the
 * graph-clock sample into it (reac_source_node_cfg.pacer). Borrowed: it lives as long as
 * this sink does, which outlives every source rebuild. NULL for a sink that is not a
 * master engine. */
struct reac_pacer *reac_sink_node_pacer(struct reac_sink_node *n);

/* The segment's pace trim (reac_pace_trim.h), so the capture node knows when the GRAPH
 * reference and the RX ring are held by the pace. Borrowed, same lifetime as the pacer
 * above; NULL for a NULL sink. */
struct reac_pace_trim;
const struct reac_pace_trim *reac_sink_node_pace_trim(const struct reac_sink_node *n);

/* IS A STAGEBOX MASTERING THE WIRE WE ARE DRIVING, with nobody enrolled to us?
 *
 * The segment aggregate this node already publishes, asked as a question instead of
 * rendered as a property (`sink_publish_disco_props` composes it from the same call). It
 * exists for the 2026-09-09 ruling: a wire the operator pinned MASTER with a box on M
 * mastering it is REFUSED, and a daemon that serves a pin on link — which it must, since a
 * cold box cannot speak first — can only learn that afterwards, from the engine it already
 * started. There is no second sniffer and no second classifier: this is the pacer's own
 * discovery table read through reac_arbitrate.
 *
 * Returns 1 (and fills `mac` with the RIVAL's address and `channels` with the width it was
 * classified from) only when ALL of these hold: the aggregate is FOREIGN — which
 * reac_arbitrate reports only while we are neither established nor granting, so a segment
 * that HAS enrolled a box is never torn down for a second box's misconfiguration — and the
 * rival's geometry is a box's. 0 otherwise, including for a desk and for a rival nobody can
 * read (§4: a frame kind nobody has captured must not flip a pinned segment's topology).
 *
 * Main-loop only, like every other reader of the disco table. NULL-safe. */
int reac_sink_node_rival_box(struct reac_sink_node *n, uint8_t mac[6], unsigned *channels);

/* Wire the RX feeder as the BOX clock reference's measurement source (#75): the
 * sink's existing main-loop timer forwards reac_rx's filtered counter-slope ppm to
 * the pacer's discipline. Borrowed pointer, main-loop use only, no RT path
 * touched. Never wired -> the box tier is simply never available, and with clock
 * following disabled the forward is not even attempted. */
void reac_sink_node_set_rate_source(struct reac_sink_node *n, struct reac_rx *rx);

/* WHAT THE WAKE LADDER SEES, filled from the pacer this node owns. main.c asks the
 * question; this is the only place that can read the answer, because `struct reac_pacer`
 * is opaque outside the two node files and a segment's engine is not main's to reach into.
 *
 * Fills `o->probing`, `o->rx_box_frames` and `o->scene_pushes` and leaves every other
 * field alone — the carrier and the siblings are facts about the WIRE and the daemon's
 * roster, not about this engine, and the caller owns both. Returns 0 and touches nothing
 * for a node with no master engine. Main-loop only. */
int reac_sink_node_wake_obs(struct reac_sink_node *n, struct reac_wake_obs *o);

/* Is this master past PROBING — granting or established? The one thing a NEIGHBOUR needs
 * to know about a segment before its port is bounced: a master that has a box is carrying
 * something, and nothing is broken to wake something else. 0 for a node with no engine. */
int reac_sink_node_past_probing(struct reac_sink_node *n);

/* Is the reac-playback node REALLY on the graph — connected, with a node id, not in
 * error? The mirror of reac_source_node_on_graph, asked on the same tick, because the pair
 * dies together when the PipeWire server does and a rebuild that took only the capture
 * side would leave a segment with one node (2026-09-23). `*why` names the reason when it
 * is not; NULL is accepted. */
int reac_sink_node_on_graph(const struct reac_sink_node *n, const char **why);

void reac_sink_node_destroy(struct reac_sink_node *n);

/* The bound on the correction handed to PipeWire's resampler is REAC_RATE_MATCH_MAX_PPM
 * (reac_rate_match.h), shared with the source node, and so is the level loop that
 * computes it. A loop with an integrator holds the ring AT its setpoint whatever the
 * steady drift, so the bound is about clocks, not about where the depth settles; if it
 * is ever REACHED the loop has lost authority, which is why the applied correction and
 * its clamp count are published rather than assumed. */
#include "reac_rate_match.h"

#endif /* REAC_SINK_NODE_H */
