// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>

/* reac:playback — Audio/Sink that encodes the graph's PCM into REAC downstream
 * frames and hands them to the SCHED_FIFO cadence pacer (reac_pacer), which is
 * the REAC MASTER:
 *
 *   - registers an Audio/Sink with `channels` mono DSP input ports, so apps
 *     (Rhythmbox, pw-play, ...) and the graph can play INTO it;
 *   - process() de-stages each quantum into 12-sample REAC frames, encodes them
 *     with libreac's reac_downstream_build, and SUBMITS them to the pacer's TX ring (a lock-free
 *     non-blocking push — NO syscall on the RT graph thread);
 *   - the pacer thread emits frames at a rock-steady pps (8000/4000/3675) and
 *     stamps the master JOIN/HOLD control sequence (probe -> grant -> established
 *     channel-map + cfea announce) onto the downstream broadcast, so a real
 *     Roland stagebox slaves to us. See NATIVE-REAC-DESIGN.md §2 (master
 *     handshake) + §6 (the pacer).
 *
 * The earlier first cut emitted a zero-control-block FILLER straight from
 * process() via reac_tx_emit (no handshake, sendto on the RT thread). A real
 * desk does not link to FILLER and clicks on graph-thread cadence jitter; the
 * pacer + master FSM close both gaps. Loopback (reac:playback -> reac:capture)
 * still works: the established stream carries audio FILLER our reac:capture
 * decodes, with the cdea/cfea control frames interspersed ~1/s. */

#include "reac_sink_node.h"
#include "reac_graph_driver.h"   /* naming a driver whose clock has no name (#159) */
#include "reac_pace_trim.h"      /* the master holds its TX ring with its own pace (#160) */
#include "reac_knock_credit.h"
#include <reac/transport/reac_segment_ident.h> /* REAC_PROP_SEGMENT — the segment names itself */
#include "reac_source_node.h" /* peer reac-capture badge push (#208) */
#include "reac_node_graph.h"   /* the shared is-it-on-the-graph reading */
#include <reac/transport/reac_tx.h>
#include <reac/transport/reac_pacer.h>
#include "reac_gain.h"
#include "reac_rt_planes.h"   /* what the RT callback may trust about a buffer */
#include <spa/utils/result.h>
#include <spa/node/io.h>   /* struct spa_io_rate_match + SPA_IO_RateMatch */
#include "reac_headamp_prop.h"   /* live head-amp control parse */
#include "reac_headamp_state.h"  /* the head-amp door's READ side: asserted + refusal */
#include "reac_headamp_carry.h"  /* ... whether a frame that left carried a cell */
#include "reac_headamp_store.h"  /* ... and where an accepted cell is kept */
#include "reac_node_caps.h"     /* omx.caps: the enrolled box's capabilities on the door */
#include "reac_rate_cfg.h"       /* live reac.cfg.rate parse + decision core */
#include "reac_facts_pw.h"       /* the protocol's numbers, from their one declaration */
#include "reac_sink_format.h"    /* the Format pod + renegotiate decision (#4.3) */
#include <reac/reac_role.h>           /* enum reac_role — this node is MASTER-only */
#include "reac_role_cfg.h"       /* live reac.cfg.role parse + decision core */
#include <reac/transport/reac_role_swap.h>      /* the swap's LIFECYCLE answer (arbitration §8) */
#include <reac/reac_link_state.h>
#include <reac/transport/reac_linkmon.h>   /* the RTM_NEWLINK carrier watch (#95) */
#include "reac_node_ensure.h"    /* the shared same-box-or-rebuild decision (§ below) */
#include "reac_box_row.h"        /* matched row, or one built from the declared widths */
#include <reac/reac_arbitration.h>
#include "reac_io_ready.h"
#include "reac_lat.h"        /* ProcessLatency smoothing */
#include "reac_qdisc.h"      /* the daemon owns the etf qdisc on the device it binds */
#include "reac_launch_report.h"
#include <reac/transport/reac_etf_qdisc.h> /* REAC_ETF_QDISC_DELTA_NS — the lead's other term */
#include <reac/reac_ctrl.h>       /* struct reac_box_model (recognized-box props) */
#include <reac/transport/reac_mac.h>
#include <reac/transport/reac_rx.h>      /* the BOX clock reference measurement source (#75) */

#include <reac/reac.h>
#include <reac/reac_encode.h>  /* reac_downstream_build — libreac owns the frame layout */
#include "reac_libreac_sizes.h"   /* one step only: the calls pass the size of the buffer */
#include <reac/reac_ports.h>   /* the head-amp base law: strap byte 7 x 0x10 (0.5.5) */
#include <pipewire/pipewire.h>
#include <pipewire/stream.h>
#include <spa/param/param.h>
#include <spa/param/props.h>
#include <spa/param/latency-utils.h>
#include <spa/param/audio/raw.h>
#include <spa/pod/builder.h>
#include <spa/pod/iter.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <stdatomic.h>

/* Volume ramp length: how long a level change (or mute/unmute) glides so it does
 * not zipper. ~15 ms is the usual de-click window — long enough to be inaudible
 * as a step, short enough that an operator move feels immediate. Converted to a
 * per-sample linear increment from the wire rate at construction. */
#define REAC_GAIN_RAMP_MS   15.0f

/* Advertised upper bound of the volume range (linear). 10.0 == +20 dB of
 * over-amplification headroom, matching the range PipeWire sinks commonly expose;
 * the encoder's f32->s24 clamp still bounds the actual wire sample, so a boosted
 * gain saturates cleanly rather than wrapping. */
#define REAC_GAIN_VOL_MAX   10.0f

/* Graph->wire delay. reac:playback is the audio endpoint (the wire),
 * so the delay a sample sees is the 12-sample staging accumulator plus the pacer
 * frame-ring depth — each queued frame is REAC_SAMPLES_PER_PKT samples clocked
 * out one per slot. We advertise it as SPA_PARAM_ProcessLatency so PipeWire's
 * latency algorithm accounts for it (A/V sync, `pw-top`), which the node did not
 * do before (it published an empty ProcessLatency). The ring depth SAWTOOTHS with
 * each producer burst (measured live ~38..113 frames), so the value is SMOOTHED
 * (reac_lat: an EMA of the drain-observed depth, converging to the sawtooth mean)
 * and re-advertised only on a material sustained step — see reac_lat.h. */

struct port_in { /* per-port user data PipeWire hands back */
	int channel;
};

struct reac_sink_node {
	/* AN ADAPTER, NOT A RAW FILTER (2026-08-21). A filter's ports are raw DSP ports
	 * at the GRAPH rate with no audioconvert, so the node could only run at the
	 * graph's pace and we made up the difference by TRIMMING the ring — 224978 frames
	 * discarded in one measured run, audible as granulated, saturated sound. The REAC
	 * pace and the rig pace are independent and conversion belongs here, in the
	 * adapter, so this is a pw_stream declaring the REAC rate in its FORMAT and
	 * PipeWire resamples. */
	struct pw_stream *stream;
	struct reac_pacer pacer;
	int pacer_open;
	/* The qdisc this node put on its TX device, so the destroy takes away
	 * exactly what the create put there and nothing else. */
	struct reac_qdisc qdisc;
	int channels;             /* current filter port count; 0 = no filter yet */
	int sample_rate;
	_Atomic int reopen_role;  /* accepted reac.cfg.role change awaiting main's clean
	                           * segment re-open, stored as role+1 (0 = none). The
	                           * master<->slave engine swap is a full listener re-open,
	                           * exactly like a rate change (2026-08-27). */
	_Atomic int reopen_rate;  /* accepted reac.cfg.rate awaiting main's clean
	                           * segment re-open (0 = none); see param_changed */
	uint8_t src[6];           /* our master MAC */
	struct pw_loop *loop;
	const char *inst;         /* per-instance node suffix (for filter (re)build) */
	/* THE SEGMENT this node belongs to, as the instance name the daemon gave it at
	 * create: reac.segment is reac_segment_name(seg_inst). Kept apart from `inst`
	 * because a box names its own node pair (trunk-VLAN spec §11) and the segment
	 * must not move when it does. */
	const char *seg_inst;
	char inst_buf[64];        /* the box's suffix once reac_sink_node_set_inst gave one */
	char label[64];           /* effective box label on the node description ("" = none) */
	char clock_ref[64];       /* operator-designated clock reference (#77); "" = none.
	                           * OWN copy, not the caller's pointer: it is read from
	                           * the RT graph thread on every quantum. Const after
	                           * construction, so no synchronisation is needed. */
	struct spa_source *log_timer;  /* 200 ms event-log drain on the main loop */
	/* THE CABLE WATCH (#95). A stagebox leaves BOOT for ANNOUNCE on PHY LINK-UP and on
	 * nothing else (REAC-PROTOCOL-FROM-SOURCE §10.2), so carrier returning is the one
	 * instant a box ever enrols on — and the instant this FSM is least likely to be ready,
	 * because it may still hold a departed peer and an ESTABLISHED badge for hardware that
	 * is not there. Netlink, not the 200 ms poll beside it: a PHY that bounces inside one
	 * poll interval is invisible to a poll, and the kernel will simply hand us the edge.
	 * Read on the MAIN LOOP — a socket read is not RT-safe and never touches the pacer
	 * thread; the re-establish crosses over as a lock-free request. */
	struct reac_linkmon linkmon;
	struct spa_source *link_src;   /* netlink readability on the main loop; NULL = no watch */
	/* SPA_IO_Position, captured via io_changed — the stream's equivalent of the
	 * argument pw_filter handed process(). */
	const struct spa_io_position *position;

	/* 12-sample-per-channel staging accumulator: a PipeWire quantum is not a
	 * multiple of REAC_SAMPLES_PER_PKT, so we carry the remainder across cycles
	 * and emit a frame each time the stage fills. */
	float stage[REAC_MAX_CHANNELS][REAC_SAMPLES_PER_PKT];
	int staged; /* 0..REAC_SAMPLES_PER_PKT-1 */

	/* Output-gain state (SPA_PROP volume/mute; see reac_gain.h for the scale).
	 * Split by thread ownership, no locks:
	 *   - chan_vol[] + muted: MAIN-LOOP shadow, written only by param_changed;
	 *     the linear per-channel volume + the mute flag as the controller set
	 *     them. Also used to re-advertise the current Props.
	 *   - chan_target[]: the effective per-channel gain (mute folded in) the RT
	 *     thread ramps toward. Written by param_changed (main loop), read by the
	 *     RT process() — a single relaxed atomic per channel, the SPSC pattern
	 *     the source node uses for its telemetry.
	 *   - chan_cur[]: RT-ONLY running ramp gain; only process() touches it.
	 *   - ramp_step: per-sample linear increment, const after construction. */
	float chan_vol[REAC_MAX_CHANNELS];
	bool muted;
	_Atomic float chan_target[REAC_MAX_CHANNELS];
	float chan_cur[REAC_MAX_CHANNELS];
	float ramp_step;

	/* reac.link-state / reac.box-model / reac.box-width (stagebox-
	 * badge need): MAIN-LOOP-only shadow of what was last stamped into the
	 * filter's node properties, so on_log_timer only calls
	 * pw_filter_update_properties when something actually changed. Sourced from
	 * the pacer's cross-thread-safe atomics (fsm_state, drops[], recognized_box)
	 * — never touched from on_process (RT). */
	enum reac_link_state link_state_last;
	uint64_t link_drops_seen;               /* sum of pacer.drops[] last poll */
	const struct reac_box_model *box_model_last;
	struct reac_box_rows box_rows;          /* the box as its frames say (reac_box_row.h) */
	int      decl_in_seen, decl_out_seen;   /* the declaration box_decl_since times */
	uint64_t box_decl_since_ns;             /* when it was first seen; 0 = none */
	struct reac_identity box_identity_last; /* last-published identity, for the change guard */
	/* reac.box.mac, packed. In the guard on its own account: a box can be
	 * REPLACED by another of the same model between two polls, which moves the
	 * address while link-state, model and width all hold steady. 0 = no box, the
	 * value the create-time "none" seed stands for. */
	uint64_t box_mac_last;

	/* reac.rate / reac.rate.source / reac.cfg.rate.state / reac.cfg.rate.refused
	 * (2026-08-26-reac-runtime-config): same shadow-and-compare pattern as
	 * the link-state trio above, so sink_publish_rate_props only re-stamps the
	 * filter's properties when the pacer's rate atomics actually moved. */
	int rate_hz_last;
	int rate_asserted_last;
	int rate_reestablishing_last;
	enum reac_rate_refuse rate_refused_last;

	/* THE HEAD-AMP DOOR'S READ SIDE (2026-09-14-headamp-as-node-params §3a):
	 * reac.headamp.asserted / .state / .refused. MAIN-LOOP-only, like the role
	 * trio and for the same reason — on_param_changed decides the answer and
	 * sink_publish_headamp_props stamps it, both on the loop thread, so plain
	 * fields are enough and no second copy of the send table crosses to RT.
	 *
	 * ha_asserted mirrors the cells the door ACCEPTED and the pacer TOOK, box by box:
	 * a copy of the pacer's own bank, which is the pacer thread's. It starts from the
	 * same values and has one writer, sink_headamp_send: a cell enters it only when
	 * reac_pacer_headamp_set returned 1 for it, so it cannot drift from the tables
	 * the pacer sends at establishment. A box's cells survive its drop deliberately —
	 * they are what is sent to it when it is back, and to no other box.
	 * ha_box is the box last seen on the segment (packed; 0 = none since the start),
	 * and reac.headamp.asserted is its table, less the changes ha_carry still has open.
	 *
	 * ha_write_refused is the LAST WRITE's outcome and only ever carries
	 * NONE / BAD_KEY / OUT_OF_RANGE; the capability codes (no-box, box-master,
	 * no-base) are recomputed on every publish from the segment's live facts,
	 * because they are true whether or not anybody has written.
	 * *_last are the shadows, seeded to values no real answer equals. */
	struct reac_headamp_bank ha_asserted;
	uint64_t ha_box;
	/* The accepted cells the pacer's command ring had no room for (it holds
	 * REAC_HEADAMP_CMD_RING between two frames), under the box each is for. They are
	 * in no send table yet, so they are not in ha_asserted either; sink_headamp_flush
	 * hands them over at the next publish. MAIN-LOOP-only. */
	struct reac_headamp_bank ha_waiting;
	/* The cells handed over that no frame is known to have carried yet. MAIN-LOOP-only. */
	struct reac_headamp_carry ha_carry;
	struct reac_headamp_store *ha_store;   /* reac_sink_cfg.headamp_store */
	enum reac_headamp_refuse ha_write_refused;
	enum reac_headamp_refuse ha_refused_last;
	const char *ha_state_last;
	char ha_asserted_last[REAC_HEADAMP_ASSERTED_MAX];

	/* Set around sink_reconnect_rate's pw_stream_disconnect/connect pair
	 * (increment 4). MAIN-LOOP-only write; on_process (RT, a different
	 * thread under PW_STREAM_FLAG_RT_PROCESS) reads it as the FIRST check,
	 * relaxed load, as a second, cheap line of defense on top of the
	 * load-bearing guarantee that already covers this: PipeWire does not
	 * invoke process() on a disconnected stream (the same guarantee
	 * reac_sink_node_ensure's destroy+rebuild has relied on since the
	 * box-width path landed). See sink_reconnect_rate for why this window
	 * is otherwise harmless even without the flag. */
	_Atomic int rate_reconnecting;

	/* reac.role / reac.cfg.role.state / reac.cfg.role.refused
	 * (2026-08-26-reac-runtime-config, the ROLE half): MAIN-LOOP-only,
	 * unlike the rate trio above this needs no cross-thread atomic — this
	 * increment's role apply never touches the pacer/RT thread at all (see
	 * reac_role_cfg.h's HONESTY note), so on_param_changed (which decides the
	 * answer) and sink_publish_role_props (which stamps it) are both
	 * main-loop-only and can share plain fields, the same way chan_vol/muted
	 * already do. role_state/role_refused are the CURRENT answer;
	 * *_last are the shadow sink_publish_role_props compares against, seeded
	 * to values the real answer can never equal so the very first publish
	 * always fires. */
	const char *role_state;
	enum reac_role_refuse role_refused;
	const char *role_state_last;
	enum reac_role_refuse role_refused_last;

	/* The SEGMENT's role lifecycle, borrowed from the listener that owns it
	 * (main.c wires it with reac_sink_node_set_role_swap). It outlives this
	 * node deliberately: a swap DESTROYS this node, so a record kept here
	 * could never answer for the half of the swap that happens after it. NULL
	 * when nothing wired one (a unit harness), and then role_state is the
	 * decision core's own answer, unchanged. */
	struct reac_role_swap *role_swap;

	/* #208: the peer reac-capture node's SLOT (main's `&src`), so the same log-timer
	 * that keeps THIS sink's badge live also drives the source's — that node has no
	 * pacer handle of its own. A SLOT (not the node) so a source rebuilt on a live
	 * box-width change is followed automatically. NULL when no peer was wired. */
	struct reac_source_node **peer_src;

	/* The RX feeder, borrowed from main, as the BOX clock reference's measurement
	 * source (#75). NULL when the caller wired none — the box tier is then simply
	 * never available. box_ppm_seq is the last estimate we forwarded, so a stalled
	 * feeder stops publishing instead of re-vouching for its last number. */
	struct reac_rx *rate_src;
	uint32_t box_ppm_seq;

	/* reac.discovery.*: MAIN-LOOP-only shadow of the seq last stamped into
	 * the filter's node properties, so on_log_timer re-publishes only when the discovery
	 * table actually changed — the reac.link-state pattern above, keyed on seq.
	 * Initialised to 0 to match the "0"/"[]" seeded at node creation: seq 0 is a REAL,
	 * published state ("listening, nothing seen yet"), which a reader must be able to
	 * tell apart from reac-pw publishing no discovery keys at all. */
	uint32_t disco_seq_last;
	/* THE AGGREGATE'S OWN SHADOW, beside the sighting sequence.
	 *
	 * THE SEQ IS THE RIGHT SPAM GUARD FOR THE DEVICE LIST AND THE WRONG ONE FOR THE
	 * ARBITRATION THAT TRAVELS WITH IT, and both halves of that were measured. On a wire
	 * with nothing on it the seq never moves, so a master segment with no box published
	 * no reac.master.state at all — the create-time seeds carry the link/box/discovery
	 * keys and not these (Q5 door, 2026-09-14). And on a wire with a box on it the seq
	 * stops moving once the roster settles, while the PACE goes on changing: the DLL
	 * locks to the box's counter slope minutes into a session, which is neither a new
	 * sighting nor a new master state. The row then keeps whatever it last stamped, for
	 * ever. Measured in the 1.0.3 RPM's %check: the door read `free-run` beside
	 * `reac-clock: locked to box counter slope (S-1608)` in the very same journal —
	 * which is the 2026-09-08 rig defect this key exists to make impossible.
	 *
	 * So the guard watches EVERYTHING this publish carries, not a proxy for it. -1 /
	 * UINT64_MAX are "nothing published yet" and are not values of their fields. */
	int arb_state_last;
	int arb_pace_last;
	int arb_rival_last;
	int arb_conflict_last;
	uint64_t arb_mac_last;
	const char *disco_ifname;               /* the segment we can honestly speak for */

	/* ProcessLatency smoother: EMA of the drain-observed ring depth +
	 * re-advertise hysteresis, driven from the 200 ms log timer. See reac_lat.h. */
	struct reac_lat lat;

	/* TX RATE MATCHING (workstream CLK). The area PipeWire's adapter resampler
	 * reads; NULL until the graph gives us one (and forever if the link needs no
	 * resampler). Written on the RT process() thread, read there too. */
	struct spa_io_rate_match *rate_match;
	int rate_match_off;              /* const after open; REACPW_RATE_MATCH=0 */
	/* 0.5.6: the slave's upstream carrier. Non-NULL = no pacer, no socket; process()
	 * writes planar PCM here and reac_slave puts it on the wire. */
	struct reac_ring *upstream_ring;
	_Atomic uint32_t *upstream_quantum;   /* the slave's graph_quantum, or NULL */
	/* Cycles on_process skipped because the stream buffer was not what it needs
	 * (reac_rt_planes.h). RT increments, main reads (reac_sink_node_bad_buffers). */
	_Atomic uint32_t rt_bad_buffers;
	/* Audio frames (samples per channel) the RT callback staged but the downstream ring
	 * refused: a short reac_ring_write on the slave's upstream ring, or a
	 * reac_pacer_submit that returned 0. RT increments, main reads
	 * (reac_sink_node_dropped_frames). */
	_Atomic uint32_t rt_dropped_frames;
	int64_t bad_buffers_last;       /* what the door last showed; -1 = nothing yet */
	int64_t dropped_last;           /* same, for rt_dropped_frames */
	/* The correction currently applied, in milli-ppm. Written by the RT thread,
	 * read by the 200 ms property poll — one relaxed atomic each way. */
	_Atomic int rate_match_milli_ppm;
	/* Have we ever been handed a rate-match area? Distinguishes "no resampler on
	 * this link" from "a resampler we are steering to zero". */
	_Atomic int rate_match_present;
	/* The level loop behind that correction (reac_rate_match.h): RT-owned. Its clamp
	 * count is mirrored for the main loop, which publishes it beside the figure. */
	struct reac_fill_loop fill_loop;
	_Atomic uint32_t rate_match_clamped;
	int rate_match_engaged;         /* RT: set_rate has raised the flag on this link */
	/* THE MASTER'S PACE TRIM (reac_pace_trim.h): the TX ring steers the pacer's period
	 * through the GRAPH reference. Shared with this segment's capture node, which reads
	 * `engaged`. pace_trim_off is const after open (REACPW_PACER_TRIM=0). */
	struct reac_pace_trim trim;
	int pace_trim_off;
	/* Silent FILLER frames the pacer sent between two cycles that both carried audio
	 * (reac-pw#160): RT counts, the health window reports. ur_* are RT-only. */
	_Atomic uint64_t rt_tx_underruns;
	/* Silent frames the prime put into the TX ring ahead of audio (see on_process). */
	_Atomic uint64_t rt_tx_primed;
	uint64_t ur_last;               /* the ring's underrun counter at the last cycle */
	uint64_t ur_nsec;               /* graph time of the last cycle that carried audio */
	int ur_fed;                     /* the last cycle carried audio */
	uint64_t tx_underruns_last;     /* main loop: the count at the last health window */
	/* An unnamed graph driver, identified by its node (reac_graph_driver.h, #159). */
	struct reac_graph_driver gdrv;
	char gdrv_name[64];             /* RT scratch for the composed name */

	/* Health window snapshot, refreshed by the 200 ms poll and published as node
	 * properties when a window closes. */
	struct reac_pacer_health health;
	/* ETF: the lead this segment is running (0 = not on the ETF backend). It is the
	 * BUDGET the wake lateness is measured against, so the health line carries it
	 * beside the figure — a number with no budget beside it is a number an operator
	 * has to guess at, and guessing at this one is what put 19-41 "late"/s in front
	 * of a wire whose release instant was exact to 1.1 us. */
	unsigned etf_lead_us;
	/* Previous window's etf qdisc counters, so the line can report a RATE. `ok` is
	 * 0 until a dump has succeeded once: an unreadable dump prints "n/a", never a 0
	 * that would read as "nothing was dropped". */
	struct reac_etf_qdisc_stats health_qd;
	int health_qd_ok;
};

/* REALTIME. Pull this quantum's PCM from the input ports, accumulate into the
 * 12-sample stage, encode a REAC frame for every full group, and SUBMIT it to the
 * pacer's TX ring. No syscall here: the lock-free push hands the frame to the
 * SCHED_FIFO pacer thread, which clocks the wire at a fixed pps. The counter and
 * the master control block are NOT stamped here — the pacer owns the master FSM
 * and stamps them on egress, so the cadence + handshake stay authoritative even
 * across a graph stall. */
static void on_process(void *data)
{
	struct reac_sink_node *n = data;
	/* WHO IS DOWNSTREAM OF THIS CALLBACK. In the master role it is the pacer, and a
	 * node whose pacer never opened has nowhere to put a frame. On a segment JOINED to
	 * a box master (0.5.6) there is no pacer at all — the slave engine owns the wire —
	 * and the PCM goes into its upstream ring instead, so THAT is the thing to require
	 * here. Requiring the pacer on both paths is what left the box master's outputs
	 * silent with the tone linked and the ports patched. */
	if (!n->pacer_open && !n->upstream_ring)
		return;
	/* Mid a rate reconnect (sink_reconnect_rate, increment 4): the stream is
	 * disconnected right now, so dequeuing a buffer below would hand back
	 * nothing anyway and this callback should not even be reached — PipeWire
	 * does not drive process() on a disconnected stream. This check is
	 * belt-and-braces documentation of that fact, not the mechanism that
	 * makes it true. Either way: no dequeue, no encode, no submit to the
	 * pacer this cycle — it free-runs FILLER exactly as it already does
	 * whenever nothing is linked (the have == 0 path below). */
	if (atomic_load_explicit(&n->rate_reconnecting, memory_order_relaxed))
		return;
	const struct spa_io_position *position = n->position;
	if (!position)
		return;                 /* no position yet — nothing to pace against */
	struct pw_buffer *pwb = pw_stream_dequeue_buffer(n->stream);
	if (!pwb)
		return;                 /* nothing queued this cycle */
	struct spa_buffer *sbuf = pwb->buffer;
	/* PLANE 0's CHUNK SIZES THE CYCLE, so a buffer without a planes array or without that
	 * chunk costs the whole cycle (counted); every other fault costs only its own plane,
	 * below. (reac_rt_planes.h) */
	if (!reac_rt_buffer_usable(sbuf) || sbuf->datas[0].chunk == NULL) {
		atomic_fetch_add_explicit(&n->rt_bad_buffers, 1, memory_order_relaxed);
		pw_stream_queue_buffer(n->stream, pwb);
		return;
	}
	/* BOUNDED BY THE PLANE, NOT BY THE QUANTUM. With the resampler active (reac-pw#158)
	 * an equal-rate link hands over the quantum plus or minus a sample, and clamping a
	 * 257-frame chunk to a 256 quantum threw a sample away every time the resampler
	 * gave one more: a click per slip, at the rate of the correction. The plane's own
	 * capacity is the only bound that is about memory. */
	uint32_t nframes = sbuf->datas[0].chunk->size / (uint32_t)sizeof(float);
	uint32_t plane_cap = sbuf->datas[0].maxsize / (uint32_t)sizeof(float);
	if (nframes > plane_cap)
		nframes = plane_cap;

	/* Publish the graph quantum so the pacer's depth guard sizes its band off the
	 * ACTUAL producer burst (up to one quantum of frames pushed per callback), not
	 * a guessed steady state. A single relaxed atomic store; RT-safe. */
	atomic_store_explicit(&n->pacer.graph_quantum, nframes, memory_order_relaxed);
	if (n->upstream_quantum)   /* the same, for the slave that empties our ring */
		atomic_store_explicit(n->upstream_quantum, nframes, memory_order_relaxed);

	const float *in[REAC_MAX_CHANNELS];
	int have = 0;
	int bad_plane = 0;
	for (int c = 0; c < n->channels; c++) {
		/* A plane the buffer does not have, or that cannot hold this cycle by its OWN
		 * size, is read as silence and the others play; the cycle is counted once. */
		float *b = reac_rt_plane_ok(sbuf, c, nframes * (uint32_t)sizeof(float), true)
		           ? sbuf->datas[c].data : NULL;
		in[c] = b;            /* NULL if this port is unlinked or bad this cycle */
		if (b)
			have++;
		else
			bad_plane = 1;
	}
	if (bad_plane)
		atomic_fetch_add_explicit(&n->rt_bad_buffers, 1, memory_order_relaxed);
	/* GRAPH CLOCK REFERENCE (#75). This callback is the one place that sees the
	 * elected driver's spa_io_clock, and on this rig that driver is the RME the
	 * operator bought for its PLL — the expected configuration, not a fallback.
	 * PipeWire has already done the measurement for us: rate_diff is the driver
	 * clock's speed as a ratio of CLOCK_MONOTONIC, filtered by its own DLL, so we
	 * publish it rather than build a second estimator.
	 *
	 * ADMITTED ONLY WHEN IT IS A REAL, INDEPENDENT CLOCK. A freewheeling graph is
	 * not a clock at all, and a `clock.system.*` driver (PipeWire's dummy timer,
	 * elected when no hardware is in the graph) is timed by CLOCK_MONOTONIC itself
	 * — following it would be following our own free-run through a longer pipe and
	 * would let us report lock while nothing external disciplines anything. Both
	 * are rejected here, which makes the pacer fall back to the box counter slope
	 * or to an honest free-run.
	 *
	 * ADMITTED IS NOT THE SAME AS GOOD ENOUGH (#77). "There is an oscillator
	 * behind this" and "that oscillator is fit to own a REAC segment" are two
	 * questions, and an HDMI sink answers yes to the first and no to the second.
	 * So we also GRADE the device here — this callback is the only place that
	 * holds the driver's name — and publish the grade beside the sample. The
	 * grading itself is deliberately incapable of promoting an unrecognised
	 * device; see reac_clock_name_quality. An operator designation
	 * (REACPW_CLOCK_REF) outranks it, and the DLL's measured stability outranks
	 * them both — that ranking lives in reac_clock_quality_apply, not here.
	 *
	 * Guarded by the knob so the default path costs one predictable branch and not
	 * a single store. RT-safe when it does run: a handful of bounded scans over a
	 * 64-byte name plus four relaxed atomics, no allocation and no syscall.
	 *
	 * THE MASTER'S PACE TRIM (reac_pace_trim.h, reac-pw#160) is the one exception to the
	 * refusal above, and it is not following a timer through a longer pipe: where the
	 * gate holds, the sample this node publishes is the held feedforward PLUS the TX
	 * ring's level loop, so what the pacer follows is the GRAPH as the ring measures it,
	 * where it meets the wire. A host-timed graph has no feedforward (it runs on the
	 * pacer's own clock) and is followed by the ring alone. Otherwise the plain graph
	 * sample, exactly as before. */
	int pace_holds = 0;
	int trim_want = 0;
	uint32_t trim_target = 0;
	{
		const struct spa_io_clock *c = &position->clock;
		/* An unnamed driver (an ALSA PCM opened by card id) is named by its node, or
		 * stays "" and is refused (#159). */
		const char *gname = reac_graph_driver_name(&n->gdrv, c, n->gdrv_name,
		                                           sizeof n->gdrv_name);
		int freewheel = (c->flags & SPA_IO_CLOCK_FLAG_FREEWHEEL) != 0;
		int hardware = reac_clock_name_is_hardware(gname);
		enum reac_clock_quality q = hardware ? reac_clock_grade_name(gname, n->clock_ref)
		                                     : REAC_CLOCK_Q_UNGRADED;
		int host_timed = !hardware && strncmp(gname, "clock.system.", 13) == 0;
		int designated_elsewhere = n->clock_ref[0] && q != REAC_CLOCK_Q_DESIGNATED;
		int want = reac_pace_trim_want(n->pacer_open && !n->upstream_ring,
		                               n->pacer.clock_follow,
		                               !n->rate_match_off && !n->pace_trim_off,
		                               have > 0, freewheel,
		                               hardware && q >= REAC_CLOCK_Q_MARGINAL,
		                               host_timed, designated_elsewhere);
		trim_want = want;
		{
			uint32_t qf = nframes / (uint32_t)REAC_SAMPLES_PER_PKT;
			/* The setpoint #157 measured: two producer bursts (see below). */
			trim_target = qf * 2 > 8 ? qf * 2 : 8;
		}

		/* UNDERRUNS WHILE AUDIO FLOWS (reac-pw#160). An empty TX ring at a slot makes the
		 * pacer send a silent FILLER with the next counter: the wire looks continuous and
		 * 12 samples of the graph's audio are replaced by silence. libreac counts every
		 * such slot, but an unlinked sink underruns on every slot by design, so the count
		 * only means something between two cycles that both carried audio. Counted here,
		 * published on the health line and as reac.health.tx-underruns. A gap of more
		 * than a second between two fed cycles is a relink, not a run, and is not
		 * charged. */
		int prime = 0;
		if (n->pacer_open && !n->upstream_ring) {
			uint64_t ur = atomic_load_explicit(&n->pacer.ring.underruns, memory_order_relaxed);
			if (have > 0) {
				int run = n->ur_fed && position->clock.nsec - n->ur_nsec < 1000000000ull;
				if (run && ur > n->ur_last)
					atomic_fetch_add_explicit(&n->rt_tx_underruns, ur - n->ur_last,
					                          memory_order_relaxed);
				/* Audio starts, or the ring ran dry under it: see the prime below. */
				prime = !run || ur > n->ur_last;
				n->ur_fed = 1;
				n->ur_nsec = position->clock.nsec;
			} else {
				n->ur_fed = 0;
			}
			n->ur_last = ur;
		}

		/* THE PRIME (reac-pw#160). Where the pace holds the TX ring, its trim moves the
		 * ring by a few frames a minute, by design: it is frequency modulation of the box.
		 * An EMPTY ring is a different case - audio has just started into a ring that
		 * filler slots kept at zero, or the graph stalled and the pacer sent fillers
		 * under it - and left to the trim it would sit below one producer burst for a
		 * minute, sending a filler every time the graph's cycle jittered: a 12-sample
		 * hole each time, spread through the music. So at those two moments only, the
		 * ring is brought straight to the setpoint with silent frames, BEFORE this
		 * cycle's audio and before the trim reads the ring (which then sees a held ring,
		 * not the hole): the silence lands where the audio had already stopped (a stall)
		 * or not yet begun (a start), in one block. Counted, and shown on the health
		 * line. */
		if (prime && trim_want && trim_target) {
			uint32_t depth = reac_frame_ring_readable(&n->pacer.ring);
			if (depth < trim_target) {
				static float zero[REAC_SAMPLES_PER_PKT];
				float *zp[REAC_MAX_CHANNELS];
				for (int ch = 0; ch < n->channels; ch++)
					zp[ch] = zero;
				uint8_t zf[REAC_FRAME_BYTES] = { 0 };
				reac_downstream_build(zf, sizeof zf, zp, n->channels, REAC_SAMPLES_PER_PKT, 0, n->src);
				uint32_t put = 0;
				for (uint32_t i = depth; i < trim_target; i++)
					if (reac_pacer_submit(&n->pacer, zf, REAC_FRAME_BYTES))
						put++;
				atomic_fetch_add_explicit(&n->rt_tx_primed, put, memory_order_relaxed);
			}
		}

		if (want) {
			double ff = hardware
				? reac_ff_hold_step(&n->trim.ff,
				                    reac_clock_ppm_from_rate_diff(c->rate_diff), c->nsec)
				: 0.0;
			uint32_t depth = reac_frame_ring_readable(&n->pacer.ring);
			uint32_t target = trim_target;
			double trim = reac_pace_trim_step(&n->trim,
			                                  (double)depth * REAC_SAMPLES_PER_PKT,
			                                  (double)target * REAC_SAMPLES_PER_PKT,
			                                  (double)n->sample_rate, c->nsec);
			reac_pacer_clock_publish(&n->pacer, REAC_CLOCK_SRC_GRAPH, 1,
			                         (int)lround((ff + trim) * 1000.0), gname, q, c->nsec);
			atomic_store_explicit(&n->trim.milli_ppm, (int)lround(trim * 1000.0),
			                      memory_order_relaxed);
			atomic_store_explicit(&n->trim.ff_milli, (int)lround(ff * 1000.0),
			                      memory_order_relaxed);
			atomic_store_explicit(&n->trim.clamped, n->trim.loop.clamped,
			                      memory_order_relaxed);
			atomic_store_explicit(&n->trim.holds, n->trim.ff.holds, memory_order_relaxed);
			atomic_store_explicit(&n->trim.engaged, 1, memory_order_release);
			/* The ring is the pace's to hold only while the discipline FOLLOWS the
			 * reference the trim rides on; the pacer mirrors its selection here. */
			pace_holds = (atomic_load_explicit(&n->pacer.clock_pace, memory_order_relaxed)
			              & 0xffu) == (uint32_t)REAC_CLOCK_SRC_GRAPH;
		} else {
			atomic_store_explicit(&n->trim.engaged, 0, memory_order_release);
			reac_pacer_clock_publish_graph(&n->pacer, gname, freewheel,
			                               c->rate_diff, c->nsec, n->clock_ref);
		}
	}

	/* ---- TX RATE MATCHING (workstream CLK) ------------------------------------
	 *
	 * ABSORB THE DIFFERENCE INSTEAD OF DISCARDING IT. The producer (this callback,
	 * clocked by the graph) and the consumer (the pacer, clocked by its own
	 * deadline grid) will never agree exactly, and the frame ring is where the
	 * disagreement accumulates. Until now the only thing that ever removed it was
	 * the depth guard, which does so by cutting 256 frames — 64 ms of audio — out
	 * of the ring in one step, silently, with no xrun raised because preventing the
	 * xrun is precisely its job.
	 *
	 * The signal is the ring's own depth against the guard's TARGET, not an
	 * estimate of anyone's oscillator. That is deliberate: a level loop corrects
	 * the error that is actually there, whatever caused it, and it is the same
	 * error the guard was about to correct with a machete.
	 *
	 * A LEVEL LOOP, BOUNDED, AND HONEST ABOUT WHAT IT IS. It does not abolish
	 * drift, it moves it into the resampler, so the correction it is applying is
	 * published (reac.health.rate-match-ppm) for an operator to watch. A large and
	 * steady correction is a FAULT REPORT, not a success: it means something
	 * upstream is losing frames and this loop is the only reason it is inaudible.
	 * That is why the pacer's own transmit deficit is fixed at source as well —
	 * see the slot-debt branch in reac_pacer.c. */
	/* EQUAL-RATE LINKS ONLY. Across a rate change (a 192 kHz graph into a 96 kHz wire)
	 * PipeWire 1.6.11's input-direction converter runs in split mode: it emits exactly one
	 * duration per cycle and consumes whatever input that takes, and with the ratio moving
	 * it lost a 64-sample block of graph input every ~22 s (omx, 2026-12-04: 18 slips in
	 * 600 s on the TX tone, none with a counter gap, where main showed none). Until that
	 * path can take a moving ratio the sink leaves a cross-rate link at its fixed ratio,
	 * reports "n/a", and the TX ring is the pacer's and the guard's as before. The capture
	 * node's output direction (merge mode) is not affected and keeps its loop. */
	int same_rate = position->clock.rate.denom == (uint32_t)n->sample_rate;
	/* AND NOT WHERE THE PACE HOLDS THE RING (reac_pace_trim.h): a master whose TX ring
	 * steers its own pacer hands the graph's samples to the wire untouched. The
	 * resampler takes over only while the discipline is NOT following the reference the
	 * trim rides on (a PHC, a designated box, a refused graph). */
	if (pace_holds)
		same_rate = 0;   /* the fixed-ratio branch below drops the resampler's flag */
	if (n->rate_match && !n->rate_match_off && !same_rate && n->rate_match_engaged) {
		pw_stream_set_rate(n->stream, 0.0);        /* <= 0: fixed ratio, flag down */
		n->fill_loop = (struct reac_fill_loop){ 0 };
		n->rate_match_engaged = 0;
		atomic_store_explicit(&n->rate_match_present, 0, memory_order_relaxed);
	}
	if (n->rate_match && !n->rate_match_off && same_rate) {
		/* THE RING THIS NODE FILLS, in samples per channel: the pacer's on a master, the
		 * slave's upstream ring where another device has the clock. A node on an upstream
		 * ring has no pacer, and that ring's depth reads 0 for ever: the loop would ask
		 * for its most samples and fill the real ring until it drops audio. */
		uint32_t depth  = n->upstream_ring
			? reac_ring_readable(n->upstream_ring)
			: reac_frame_ring_readable(&n->pacer.ring) * (uint32_t)REAC_SAMPLES_PER_PKT;
		uint32_t qf     = nframes / (uint32_t)REAC_SAMPLES_PER_PKT;
		/* THE SETPOINT IS NOT THE GUARD'S TARGET. The guard's TARGET is 256 frames
		 * (64 ms), a place to drain TO after a pathological excursion, not a depth the
		 * ring should sit at. With the pacer keeping up (measured: 22-62 frames) a loop
		 * that servoed to 256 would ADD 50 ms of latency to make room for itself. The
		 * setpoint is what the ring needs: two producer bursts, a burst plus the one
		 * behind it (2 x 21 = 42 frames = 10.5 ms at a 256 quantum) - the middle of
		 * where the ring settles on its own. The loop HOLDS the ring there.
		 *
		 * THE LOOP AND ITS APPLICATION: reac_rate_match.h. Closed on the ring, so what it
		 * integrates is the wire against the GRAPH (reac-pw#157), and handed over through
		 * pw_stream_set_rate, the only call that also raises
		 * SPA_IO_RATE_MATCH_FLAG_ACTIVE (reac-pw#158): with the flag down audioconvert
		 * reads none of it. The reported figure is stored only once set_rate took it. */
		uint32_t target = qf * 2 > 8 ? qf * 2 : 8;
		double ppm = reac_fill_loop_step(&n->fill_loop,
		                                 (double)depth,
		                                 (double)target * REAC_SAMPLES_PER_PKT,
		                                 (double)n->sample_rate, position->clock.nsec);
		if (pw_stream_set_rate(n->stream, reac_rate_match_ratio(ppm)) == 0) {
			n->rate_match_engaged = 1;
			atomic_store_explicit(&n->rate_match_milli_ppm, (int)lround(ppm * 1000.0),
			                      memory_order_relaxed);
			atomic_store_explicit(&n->rate_match_present, 1, memory_order_relaxed);
		}
		atomic_store_explicit(&n->rate_match_clamped, n->fill_loop.clamped,
		                      memory_order_relaxed);
	}

	if (have == 0) {
		pw_stream_queue_buffer(n->stream, pwb);
		return;               /* nothing feeding us — pacer free-runs silent FILLER */
	}

	float *planar[REAC_MAX_CHANNELS];
	for (int c = 0; c < n->channels; c++)
		planar[c] = n->stage[c];

	/* MUST be zeroed: reac_downstream_build only encodes n->channels of the 40 downstream
	 * slots, so the unused slots would otherwise carry uninitialized stack memory
	 * onto the wire. A real M-200 sends CLEAN ZEROS in every FILLER's audio region
	 * while hunting (measured: 100% zero vs our 100% non-zero) — #130. */
	uint8_t frame[REAC_FRAME_BYTES] = { 0 };
	for (uint32_t s = 0; s < nframes; s++) {
		for (int c = 0; c < n->channels; c++)
			n->stage[c][n->staged] = in[c] ? in[c][s] : 0.0f;
		if (++n->staged == REAC_SAMPLES_PER_PKT) {
			/* Apply the SPA_PROP output gain to each channel's full 12-sample
			 * stage before encoding — a per-sample linear ramp toward the
			 * controller's latest target so a volume/mute move glides instead of
			 * clicking. reac_gain_ramp_block is pure (no atomic/alloc/syscall);
			 * we only load the target atomic (relaxed) and carry chan_cur. This
			 * is the only volume between the graph and the box: the adapter's
			 * applies none (sink_tell_adapter). */
			for (int c = 0; c < n->channels; c++) {
				float target = atomic_load_explicit(&n->chan_target[c],
				                                     memory_order_relaxed);
				n->chan_cur[c] = reac_gain_ramp_block(n->stage[c],
				                                      REAC_SAMPLES_PER_PKT,
				                                      n->chan_cur[c], target,
				                                      n->ramp_step);
			}
			if (n->upstream_ring) {
				/* THE SLAVE'S UPSTREAM (0.5.6). No frame is built here: the
				 * engine owns the wire, places these channels at the box's
				 * slots and unicasts them at the master's cadence. The ring
				 * wants ONE contiguous planar block, ch-major — the same
				 * layout reac_rx.c fills the capture ring with. */
				float blk[REAC_MAX_CHANNELS * REAC_SAMPLES_PER_PKT];
				for (int c = 0; c < n->channels; c++)
					memcpy(&blk[c * REAC_SAMPLES_PER_PKT], n->stage[c],
					       REAC_SAMPLES_PER_PKT * sizeof(float));
				uint32_t took = reac_ring_write(n->upstream_ring, blk,
				                                REAC_SAMPLES_PER_PKT,
				                                (uint32_t)n->channels);
				/* A full ring writes what fits and drops the newest rest. COUNT it:
				 * a relaxed add, no log, no allocation (RT thread). */
				if (took < REAC_SAMPLES_PER_PKT)
					atomic_fetch_add_explicit(&n->rt_dropped_frames,
					                          REAC_SAMPLES_PER_PKT - took,
					                          memory_order_relaxed);
			} else {
				/* Encode audio + L2 header; counter/control are stamped by the
				 * pacer. Counter 0 is a placeholder (overwritten on egress). */
				reac_downstream_build(frame, sizeof frame, planar, n->channels,
				                      REAC_SAMPLES_PER_PKT, 0, n->src);
				if (!reac_pacer_submit(&n->pacer, frame, REAC_FRAME_BYTES))
					atomic_fetch_add_explicit(&n->rt_dropped_frames,
					                          REAC_SAMPLES_PER_PKT,
					                          memory_order_relaxed);
			}
			n->staged = 0;
		}
	}

	/* RETURN THE BUFFER. Every dequeue owes a queue, and this path — the one with
	 * audio actually linked — used to fall out of the function still holding it.
	 * The pool drains within a few quanta, dequeue_buffer then returns NULL
	 * forever, and the early return above turns into the whole steady state: the
	 * sink stops submitting and the pacer free-runs on FILLER.
	 *
	 * Nothing about that looks wrong from outside. Frames keep going out at the
	 * right rate, the pacer's timing still measures clean, the link stays
	 * established, the box stays enrolled — and no audio reaches it. The only
	 * symptom is silence downstream, which is exactly the signal least likely to
	 * be attributed to the sender. It survived because every measurement on this
	 * path reads the box's CAPTURE side, which does not touch this buffer at all. */
	pw_stream_queue_buffer(n->stream, pwb);
}

/* Build the node's param pods into `b`: the three PropInfo descriptors (volume,
 * mute, channelVolumes) that let a controller discover the controls, plus a Props
 * object carrying the CURRENT state (volume/mute/channelVolumes/channelMap). Used
 * both to advertise at connect and to re-advertise after a change so controllers
 * (and WirePlumber's state store) always see the live values. Returns the count.
 *
 * MAIN LOOP only: reads chan_vol[]/muted, which only param_changed writes. */
static uint32_t sink_build_params(struct reac_sink_node *n, struct spa_pod_builder *b,
                                  const struct spa_pod *params[5])
{
	params[0] = spa_pod_builder_add_object(b,
		SPA_TYPE_OBJECT_PropInfo, SPA_PARAM_PropInfo,
		SPA_PROP_INFO_id,          SPA_POD_Id(SPA_PROP_volume),
		SPA_PROP_INFO_description, SPA_POD_String("Volume"),
		SPA_PROP_INFO_type,        SPA_POD_CHOICE_RANGE_Float(1.0f, 0.0f, REAC_GAIN_VOL_MAX));

	params[1] = spa_pod_builder_add_object(b,
		SPA_TYPE_OBJECT_PropInfo, SPA_PARAM_PropInfo,
		SPA_PROP_INFO_id,          SPA_POD_Id(SPA_PROP_mute),
		SPA_PROP_INFO_description, SPA_POD_String("Mute"),
		SPA_PROP_INFO_type,        SPA_POD_CHOICE_Bool(false));

	params[2] = spa_pod_builder_add_object(b,
		SPA_TYPE_OBJECT_PropInfo, SPA_PARAM_PropInfo,
		SPA_PROP_INFO_id,          SPA_POD_Id(SPA_PROP_channelVolumes),
		SPA_PROP_INFO_description, SPA_POD_String("Channel Volumes"),
		SPA_PROP_INFO_type,        SPA_POD_CHOICE_RANGE_Float(1.0f, 0.0f, REAC_GAIN_VOL_MAX),
		SPA_PROP_INFO_container,   SPA_POD_Id(SPA_TYPE_Array));

	/* SPA_PROP_params is the one extensible (key,value) bag both the head-amp
	 * control and the runtime rate control
	 * (2026-08-26-reac-runtime-config) ride — one PropInfo per underlying
	 * SPA prop id, so both keys are named in this single entry rather than
	 * two competing PropInfo objects with the same id. Advertised alongside
	 * volume/mute; the SET paths are on_param_changed -> reac_headamp_prop_parse
	 * -> the pacer's head-amp command ring, and on_param_changed ->
	 * reac_rate_prop_parse -> reac_rate_cfg_decide -> reac_pacer_request_rate.
	 * Neither is echoed in the Props state object below: head-amp is
	 * write-through control re-asserted on the wire by the DMX scheduler, and
	 * rate reads back on reac.rate/reac.cfg.rate.* node properties instead
	 * (sink_publish_rate_props) — the same split link-state already uses. */
	params[3] = spa_pod_builder_add_object(b,
		SPA_TYPE_OBJECT_PropInfo, SPA_PARAM_PropInfo,
		SPA_PROP_INFO_id,          SPA_POD_Id(SPA_PROP_params),
		SPA_PROP_INFO_description, SPA_POD_String(
			"REAC head-amp: \"reac.headamp.<ch>.{phantom,pad,sens}\" = value; "
			"REAC rate: \"reac.cfg.rate\" = " REACPW_RATES_BAR "; "
			"REAC role: \"reac.cfg.role\" = 0 (master) | 1 (slave)"),
		SPA_PROP_INFO_type,        SPA_POD_String(
			"reac.headamp.<ch>.<param> | reac.cfg.rate | reac.cfg.role"));

	/* Current state. The channelMap mirrors the AUX ports (playback_NN -> AUXc),
	 * so a controller's per-channel sliders line up with the box outputs; `volume`
	 * is the mono view (mean of the per-channel gains). */
	float vols[REAC_MAX_CHANNELS];
	uint32_t map[REAC_MAX_CHANNELS];
	float sum = 0.0f;
	for (int c = 0; c < n->channels; c++) {
		vols[c] = n->chan_vol[c];
		map[c]  = SPA_AUDIO_CHANNEL_AUX0 + c;
		sum    += n->chan_vol[c];
	}
	float vmean = n->channels > 0 ? sum / (float)n->channels : 1.0f;

	params[4] = spa_pod_builder_add_object(b,
		SPA_TYPE_OBJECT_Props, SPA_PARAM_Props,
		SPA_PROP_volume,         SPA_POD_Float(vmean),
		SPA_PROP_mute,           SPA_POD_Bool(n->muted),
		SPA_PROP_channelVolumes, SPA_POD_Array(sizeof(float), SPA_TYPE_Float,
		                                       n->channels, vols),
		SPA_PROP_channelMap,     SPA_POD_Array(sizeof(uint32_t), SPA_TYPE_Id,
		                                       n->channels, map));
	return 5;
}

/* ONE VOLUME, AND IT IS OURS. PipeWire's adapter in front of this stream has a volume of
 * its own, takes the same Props and is what a controller reads first. So it is told the
 * volume to show, and softVolumes of 1, which it applies in place of the one it shows.
 * Ours glides (reac_gain.h); the adapter's would step.
 *
 * PRE:  MAIN LOOP; the stream is connected. A connect makes a new adapter, so this follows
 *       every connect.
 * POST: the adapter shows chan_vol and muted, and its own gain is 1. Called from inside
 *       on_param_changed it replaces the object being set: the adapter drops that one. */
static void sink_tell_adapter(struct reac_sink_node *n)
{
	float vols[REAC_MAX_CHANNELS], unity[REAC_MAX_CHANNELS];
	for (int c = 0; c < n->channels; c++) {
		vols[c] = n->chan_vol[c];
		unity[c] = 1.0f;
	}
	uint8_t buf[1024];
	struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof buf);
	int res = pw_stream_set_param(n->stream, SPA_PARAM_Props, spa_pod_builder_add_object(&b,
		SPA_TYPE_OBJECT_Props, SPA_PARAM_Props,
		SPA_PROP_volume,         SPA_POD_Float(1.0f),
		SPA_PROP_mute,           SPA_POD_Bool(n->muted),
		SPA_PROP_channelVolumes, SPA_POD_Array(sizeof(float), SPA_TYPE_Float,
		                                       n->channels, vols),
		SPA_PROP_softMute,       SPA_POD_Bool(false),
		SPA_PROP_softVolumes,    SPA_POD_Array(sizeof(float), SPA_TYPE_Float,
		                                       n->channels, unity)));
	if (res < 0)
		pw_log_warn("reac:playback — the volume could not be given to the adapter: %s",
		            spa_strerror(res));
}

/* Push the current per-channel gain (mute folded in) to the RT thread and
 * re-advertise the Props so controllers see the live state. MAIN LOOP only. */
static void sink_publish(struct reac_sink_node *n)
{
	for (int c = 0; c < n->channels; c++) {
		float t = n->muted ? 0.0f : n->chan_vol[c];
		atomic_store_explicit(&n->chan_target[c], t, memory_order_relaxed);
	}
	if (!n->stream)
		return;
	sink_tell_adapter(n);
	uint8_t buf[2048];
	struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof buf);
	const struct spa_pod *params[5];
	uint32_t np = sink_build_params(n, &b, params);
	pw_stream_update_params(n->stream, params, np);
}

/* THE BOX THIS SEGMENT IS SIZED AND NAMED FROM, as its frames say (reac_box_row.h): the
 * widths the box DECLARED in its config-announce cells, and the name libreac derives from
 * them and the identity page. libreac keeps the widths in the pacer's declared_in /
 * declared_out, written on the pacer thread as plain aligned ints; they are read here
 * with atomic loads and taken only when two reads agree. The identity page crosses its
 * seqlock (reac_pacer_read_identity). The name waits for the page at most
 * REACPW_BOX_NAME_WAIT_NS after the declaration, because a relabel rebuilds the nodes.
 * MAIN LOOP only. */
#define REACPW_BOX_NAME_WAIT_NS (3ull * 1000000000ull)

static uint64_t sink_mono_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static const struct reac_box_model *sink_box_row(struct reac_sink_node *n)
{
	int in_ch = 0, out_ch = 0;
	for (int tries = 0; tries < 8; tries++) {
		in_ch = __atomic_load_n(&n->pacer.declared_in, __ATOMIC_ACQUIRE);
		out_ch = __atomic_load_n(&n->pacer.declared_out, __ATOMIC_ACQUIRE);
		if (__atomic_load_n(&n->pacer.declared_in, __ATOMIC_ACQUIRE) == in_ch &&
		    __atomic_load_n(&n->pacer.declared_out, __ATOMIC_ACQUIRE) == out_ch)
			break;
	}
	uint64_t now = sink_mono_ns();
	if (in_ch != n->decl_in_seen || out_ch != n->decl_out_seen) {
		n->decl_in_seen = in_ch;
		n->decl_out_seen = out_ch;
		n->box_decl_since_ns = (in_ch || out_ch) ? now : 0;
	}
	int wait_over = n->box_decl_since_ns &&
	                now - n->box_decl_since_ns >= REACPW_BOX_NAME_WAIT_NS;
	struct reac_identity id;
	reac_pacer_read_identity(&n->pacer, &id);
	return reac_box_row_resolve(&n->box_rows,
	        atomic_load_explicit(&n->pacer.recognized_box, memory_order_acquire),
	        in_ch, out_ch, &id, wait_over);
}

/* THE SEGMENT'S HEAD-AMP CAPABILITY, as this node can see it right now. One place,
 * read by both the write door (on_param_changed, to decide whether a cell may go to
 * the wire) and the publisher (sink_publish_headamp_props, to compose the standing
 * answer), so the control and the property it answers with can never disagree.
 *
 * The three inputs, and where each comes from:
 *   - box_master: this node carries an upstream ring, which is set only on a segment
 *     a stagebox masters. There is no pacer behind it and no head-amp record exists
 *     on that wire in either direction.
 *   - channels:   the recognised model's INPUT width. A node whose pacer never opened
 *     has no recogniser either, so it reports none rather than reading a zeroed
 *     atomic and calling it a measurement.
 *   - base:       the box's announced chassis strap, or -1. Never derived from the
 *     width: a chassis whose strap and width are not collinear has no such function.
 *
 * MAIN LOOP only — it reads the pacer's cross-thread atomics, never the RT path. */
static enum reac_headamp_refuse sink_headamp_capability(struct reac_sink_node *n)
{
	if (n->upstream_ring)
		return REAC_HEADAMP_REFUSE_BOX_MASTER;
	if (!n->pacer_open)
		return REAC_HEADAMP_REFUSE_NO_BOX;

	const struct reac_box_model *bm = sink_box_row(n);
	int base = atomic_load_explicit(&n->pacer.recognized_headamp_base,
	                                memory_order_acquire);
	enum reac_headamp_refuse r = reac_headamp_cfg_decide(0, bm ? bm->in_ch : 0, base);
	/* A CELL IS SET ON A BOX, so there is no door before there is one: a box pinned by
	 * --box, or one that declared itself and has not joined, has no address to keep the
	 * cell under. The door opens at the join, and a client is told by the state. */
	return r == REAC_HEADAMP_REFUSE_NONE && !reac_pacer_box_mac48(&n->pacer)
	       ? REAC_HEADAMP_REFUSE_NO_BOX : r;
}

/* MAIN LOOP: a controller changed our node params. We only care about node-global
 * Props (port_data == NULL). Parse volume / mute / channelVolumes and re-publish.
 * channelVolumes is authoritative per-channel; a bare `volume` scalar sets all
 * channels (so both a mono and a per-channel controller work). Values are linear
 * (reac_gain.h); negatives clamp to silence.
 *
 * POST: chan_vol is the whole gain of each output and what every Props object says of it:
 *       the adapter, handed this same object, does not apply it too (sink_tell_adapter). */
static void sink_door_assert(struct reac_sink_node *n, const struct spa_pod *param);

static void on_param_changed(void *data, uint32_t id, const struct spa_pod *param)
{
	struct reac_sink_node *n = data;
	if (id != SPA_PARAM_Props || param == NULL)
		return;

	const struct spa_pod_object *obj = (const struct spa_pod_object *)param;
	const struct spa_pod_prop *prop;
	float chanvols[REAC_MAX_CHANNELS];
	uint32_t nchv = 0;
	bool have_chanvol = false, changed = false;

	SPA_POD_OBJECT_FOREACH(obj, prop) {
		switch (prop->key) {
		case SPA_PROP_mute: {
			bool m;
			if (spa_pod_get_bool(&prop->value, &m) == 0) {
				n->muted = m;
				changed = true;
			}
			break;
		}
		case SPA_PROP_volume: {
			float v;
			if (spa_pod_get_float(&prop->value, &v) == 0) {
				if (v < 0.0f)
					v = 0.0f;
				for (int c = 0; c < n->channels; c++)
					n->chan_vol[c] = v;
				changed = true;
			}
			break;
		}
		case SPA_PROP_channelVolumes:
			nchv = spa_pod_copy_array(&prop->value, SPA_TYPE_Float,
			                          chanvols, REAC_MAX_CHANNELS);
			if (nchv > 0)
				have_chanvol = true;
			break;
		case SPA_PROP_softMute:
		case SPA_PROP_softVolumes:
			changed = true;   /* the adapter's own gain: sink_publish puts it back to 1 */
			break;
		default:
			break;
		}
	}

	/* channelVolumes wins over a same-object `volume` scalar (applied last). */
	if (have_chanvol) {
		for (uint32_t c = 0; c < nchv && c < (uint32_t)n->channels; c++)
			n->chan_vol[c] = chanvols[c] < 0.0f ? 0.0f : chanvols[c];
		changed = true;
	}

	sink_door_assert(n, param);

	if (changed)
		sink_publish(n);
}

/* The frames this master handed to the kernel that did not leave, as far as is known. */
static uint64_t sink_frames_lost(struct reac_sink_node *n)
{
	return atomic_load_explicit(&n->pacer.tx_errors, memory_order_relaxed);
}

/* ONE ACCEPTED CELL TO THE SENDER, recorded in ha_asserted only when the sender took it, and
 * shown there once a frame that left carried it (sink_headamp_carry).
 * The pacer's command ring holds REAC_HEADAMP_CMD_RING cells between two frames and
 * refuses the rest. A refused cell waits in ha_waiting and sink_headamp_flush hands it
 * over at the next publish; a cell written again while it waits is replaced, so the
 * newest value is the only one that goes to the wire. MAIN LOOP only.
 *
 * Before: the door accepted the cell (reac_headamp_prop_parse_result's bounds); mac48 is
 *         the box it is for, not 0.
 * After:  returns 1 and the cell is in ha_asserted and queued for the send table, or
 *         returns 0 and the cell is in ha_waiting and in neither of the other two. In both
 *         cases ha_store has it: a cell that waits when the daemon stops was still set. */
static int sink_headamp_send(struct reac_sink_node *n, uint64_t mac48, uint8_t ch,
                             uint8_t param, uint8_t value)
{
	if (!reac_headamp_cell_ok(ch, param, value))
		return 0;
	reac_headamp_store_note(n->ha_store, mac48, ch, param, value);
	for (int i = 0; i < n->ha_waiting.n; i++)
		if (n->ha_waiting.box[i].mac48 == mac48)
			n->ha_waiting.box[i].own.set[ch][param] = 0;
	const uint64_t lost = sink_frames_lost(n);   /* before the hand-over, or a loss is missed */
	if (reac_pacer_headamp_set(&n->pacer, mac48, ch, param, value) == 1) {
		reac_headamp_bank_set(&n->ha_asserted, mac48, ch, param, value);
		if (mac48 == reac_pacer_box_mac48(&n->pacer))
			reac_headamp_carry_change(&n->ha_carry, mac48, ch, param, lost);
		return 1;
	}
	reac_headamp_bank_set(&n->ha_waiting, mac48, ch, param, value);
	return 0;
}

/* The cells the sender had no room for, handed over again. MAIN LOOP only, on every
 * publish. It stops at the first cell the sender still refuses: the rest wait for the
 * next publish.
 *
 * After: every cell that left ha_waiting is in ha_asserted and queued for the send table. */
static void sink_headamp_flush(struct reac_sink_node *n)
{
	if (!n->pacer_open || !n->ha_waiting.n)
		return;
	const struct reac_headamp_bank w = n->ha_waiting;   /* a refused cell goes back into it */
	for (int i = 0; i < w.n; i++)
		for (int ch = 0; ch < REAC_HEADAMP_MAX_CH; ch++)
			for (int p = 0; p < REAC_HEADAMP_NPARAMS; p++)
				if (w.box[i].own.set[ch][p] &&
				    !sink_headamp_send(n, w.box[i].mac48, (uint8_t)ch, (uint8_t)p,
				                       w.box[i].own.value[ch][p]))
					return;
	memset(&n->ha_waiting, 0, sizeof n->ha_waiting);
}

/* A LOST CELL IS SENT AGAIN. A preamp cell travels in one frame, once: when the kernel drops
 * that frame the box keeps its old value, and nothing on the wire says so. MAIN LOOP only,
 * on every publish. The send table is the pacer thread's; only single bytes of it are read
 * here, and a stale one is read again at the next publish.
 *
 * After: every open cell whose record may have been in a lost frame is queued again, as far
 *        as the ring takes it. ha_asserted and the store are as they were: the value is. */
static void sink_headamp_carry(struct reac_sink_node *n)
{
	if (!n->pacer_open)
		return;
	const uint64_t box = reac_pacer_box_mac48(&n->pacer), lost = sink_frames_lost(n);
	struct reac_headamp_tx *t = &n->pacer.headamp;
	struct reac_headamp_cells set;
	uint64_t session = 0;

	/* A box that is lost and back between two looks is another establishment: a drop was counted. */
	if (box && atomic_load_explicit(&n->pacer.fsm_state, memory_order_acquire) == REAC_M_ESTABLISHED) {
		session = 1;
		for (size_t i = 0; i < sizeof n->pacer.drops / sizeof n->pacer.drops[0]; i++)
			session += atomic_load_explicit(&n->pacer.drops[i], memory_order_relaxed);
	}
	reac_headamp_bank_cells(&n->ha_asserted, box, &set);
	reac_headamp_carry_look(&n->ha_carry, box, session, lost, &set);

	const int scene = __atomic_load_n(&t->replay_width, __ATOMIC_RELAXED) != 0;
	const uint64_t now = sink_mono_ns();
	for (int ch = 0; ch < REAC_HEADAMP_MAX_CH; ch++)
		for (int p = 0; p < REAC_HEADAMP_NPARAMS; p++) {
			if (!set.set[ch][p])
				continue;
			const uint8_t v = set.value[ch][p];
			const int queued = scene || __atomic_load_n(&t->dirty[ch][p], __ATOMIC_RELAXED) ||
				__atomic_load_n(&t->value[ch][p], __ATOMIC_RELAXED) != v;
			if (!reac_headamp_carry_step(&n->ha_carry, (uint8_t)ch, (uint8_t)p, queued, now))
				continue;
			if (reac_pacer_headamp_set(&n->pacer, box, (uint8_t)ch, (uint8_t)p, v) != 1)
				return;          /* the ring is full: the rest at the next publish */
			reac_headamp_carry_again(&n->ha_carry, (uint8_t)ch, (uint8_t)p, lost);
		}
}

/* ANOTHER BOX ON THE SEGMENT, said once. MAIN LOOP only, on every publish.
 *
 * After: ha_box is the box that is there, or the last one that was. */
static void sink_headamp_follow_box(struct reac_sink_node *n)
{
	const uint64_t box = reac_pacer_box_mac48(&n->pacer);
	uint8_t m[6];

	if (!box || box == n->ha_box)
		return;
	n->ha_box = box;
	if (!n->ha_asserted.n)
		return;                          /* nothing was ever set on any box */
	reac_mac48_unpack(box, m);
	fprintf(stderr, "reac-pw: head-amp: box %02x:%02x:%02x:%02x:%02x:%02x %s\n",
	        m[0], m[1], m[2], m[3], m[4], m[5],
	        reac_headamp_bank_box(&n->ha_asserted, box)
	        ? "is sent the 48 V, pad and gain that were set on it"
	        : "is not a box these values were set on: it is sent none of them. 48 V is off "
	          "on every input the configuration does not name, until a client sets it");
}

/* THE SEGMENT'S WRITE DOOR: the reac.headamp.* / reac.cfg.rate / reac.cfg.role
 * assertions a Props object carries under SPA_PROP_params. Reached from this node's
 * own Props, and from reac-capture's when the box has no outputs and the door lives
 * there (sink_door_follow). MAIN LOOP only. */
static void sink_door_assert(struct reac_sink_node *n, const struct spa_pod *param)
{

	/* LIVE head-amp control: the SAME Props object may carry per-channel
	 * phantom/pad/sens changes under SPA_PROP_params ("reac.headamp.<ch>.<param>").
	 * Parse them (pure, no state touched here) and hand each to the pacer's lock-free
	 * command ring — the RT pacer thread applies them to the head-amp DMX send table,
	 * so a mixer knob reaches the real box preamp live.
	 *
	 * THE ANSWER IS PUBLISHED, NOT SWALLOWED (2026-09-14-headamp-as-node-params
	 * §3a). Until this ruling a dropped cell and a cell written to a segment with no
	 * preamps at all both returned nothing and the caller saw a successful set-param.
	 * Now the CAPABILITY is decided first — a box on M, no box, no announced strap —
	 * and on a refusal NOTHING reaches the pacer, which is also what keeps a
	 * box-master node (no pacer at all, reac_sink_node_new returns before opening
	 * one) from being handed a cell it has no thread to apply. Otherwise the parse's
	 * own refusal stands as the last write's answer, and every ACCEPTED cell is
	 * mirrored into ha_asserted by the statement that sends it and only when the
	 * sender took it (sink_headamp_send); it is shown once a frame that left carried it
	 * (sink_headamp_carry), so the readback cannot claim a cell the
	 * wire never carried. sink_publish_headamp_props stamps
	 * all of it on the next 200 ms tick. */
	struct reac_headamp_setting ha[REAC_HEADAMP_MAX_CH * REAC_HEADAMP_NPARAMS];
	struct reac_headamp_prop_result hres;
	int nha = reac_headamp_prop_parse_result(param, ha,
	                                         (int)(sizeof ha / sizeof ha[0]), &hres);
	if (hres.keys > 0) {
		/* THE BOX IS READ ONCE, for every cell of the write. */
		const uint64_t box = reac_pacer_box_mac48(&n->pacer);
		if (sink_headamp_capability(n) == REAC_HEADAMP_REFUSE_NONE && box) {
			n->ha_write_refused = hres.refusal;
			int waiting = 0;
			for (int i = 0; i < nha; i++)
				waiting += !sink_headamp_send(n, box, ha[i].ch, ha[i].param,
				                              ha[i].value);
			if (waiting)
				fprintf(stderr, "reac-pw: head-amp: %d of the %d cells of one write "
				        "did not fit the sender's queue. They are sent "
				        "from the next publish on\n", waiting, nha);
		}
		/* A capability refusal needs no record here: it is a standing fact of
		 * the segment that the publisher re-derives, and it must not be cleared
		 * by a later well-formed write that is refused for the same reason. */
	}

	/* LIVE rate control (2026-08-26-reac-runtime-config): the same Props
	 * object may carry a `reac.cfg.rate` assertion under SPA_PROP_params. The
	 * DECISION (reac_rate_cfg_decide) is pure and runs right here on the main
	 * loop; only an ACCEPTED rate crosses to the RT pacer thread
	 * (reac_pacer_request_rate), which is the only thing that actually needs
	 * to run there (period_ns/fps/the master FSM are pacer-thread-owned state,
	 * same reasoning as the head-amp table above). This node exists ONLY in
	 * the master role (reac_sink_node_new is never called for a slave), so
	 * REAC_ROLE_MASTER is a fact of this call site, not a read of some stored
	 * role — a slave's own REFUSE_ROLE_SLAVE answer is exercised at the
	 * decision-core level (test_reac_rate_cfg.c), because a slave has no
	 * props-carrying node to assert it through at all yet. */
	int req_hz;
	int rate_parsed = reac_rate_prop_parse(param, &req_hz);
	if (rate_parsed != 0) {
		enum reac_rate_refuse refusal = rate_parsed < 0
			? REAC_RATE_REFUSE_MALFORMED
			: reac_rate_cfg_decide(REAC_ROLE_MASTER, req_hz, n->pacer.drivable_mask);
		atomic_store_explicit(&n->pacer.rate_refused, (int)refusal, memory_order_relaxed);
		if (refusal == REAC_RATE_REFUSE_NONE && req_hz != n->sample_rate)
			/* Accepted REAC pace change: re-clocks the segment, box re-enrolls
			 * (operator 2026-08-26: re-establishment is acceptable). Stash it for
			 * main's poll timer to apply as a CLEAN segment re-open (listener
			 * close+open at the new rate = fresh pacer/ring/nodes, the fresh-launch
			 * state) instead of the in-place reconnect that left the ring deep and
			 * jittering ~1 min (2026-08-26-rate-change-jitter). */
			atomic_store_explicit(&n->reopen_rate, req_hz, memory_order_relaxed);
		/* A refusal moves nothing: no request reaches the pacer, so fps,
		 * period_ns and the master FSM are untouched — the refused prop
		 * above is the only thing that changes. */
	}

	/* LIVE role control (2026-08-26-reac-runtime-config, the ROLE half):
	 * the same Props object may carry a `reac.cfg.role` assertion under
	 * SPA_PROP_params. This node exists ONLY in the master role
	 * (reac_sink_node_new is never called for a slave), so REAC_ROLE_MASTER
	 * is a fact of this call site exactly as it is for rate above — a
	 * slave's own answer is exercised at the decision-core level
	 * (test_reac_role_cfg.c), because a slave has no props-carrying node to
	 * assert it through at all yet.
	 *
	 * Unlike rate, applying the decision never reaches the pacer/RT thread:
	 * asserting the role we already are is a genuine no-op answered
	 * "applied"; asserting the other role is accepted as well-formed but the
	 * cross-engine swap it would take (tear down this master engine, bring
	 * up a slave one) is not performed here — see reac_role_cfg.h's HONESTY
	 * note for why, and REAC_CFG_ROLE_STATE_PENDING for the answer
	 * that says so instead of a fake "applied". */
	enum reac_role req_role;
	int role_parsed = reac_role_prop_parse(param, &req_role);
	if (role_parsed != 0) {
		n->role_refused = role_parsed < 0 ? REAC_ROLE_REFUSE_MALFORMED
		                                  : REAC_ROLE_REFUSE_NONE;
		if (n->role_refused == REAC_ROLE_REFUSE_NONE) {
			/* THE ASSERTION IS RECORDED ON THE SEGMENT, NOT ON THIS NODE. A role
			 * change destroys this node (the swap tears the master engine down),
			 * so an answer stored here would vanish exactly when it is owed. The
			 * listener's record survives both engines and reac_role_swap_state
			 * derives the answer from it on every publish. */
			if (n->role_swap) {
				if (reac_role_swap_request(n->role_swap, req_role))
					atomic_store_explicit(&n->reopen_role, (int)req_role + 1,
					                      memory_order_relaxed);
			} else {
				/* No listener behind this node (a unit harness): the decision
				 * core's own answer, which never claims a swap happened. */
				n->role_state = reac_role_cfg_apply_state(REAC_ROLE_MASTER, req_role);
				if (reac_role_cfg_changes(REAC_ROLE_MASTER, req_role))
					atomic_store_explicit(&n->reopen_role, (int)req_role + 1,
					                      memory_order_relaxed);
			}
		}
		/* A refusal leaves the answer exactly as it was: the malformed write
		 * changed nothing about the running role, so its answer should not
		 * look like it did either. */
	}
}

/* The stream hands us its SPA_IO areas as it is configured. The sink needs
 * SPA_IO_Position for two things the filter got as a process() argument: the graph
 * quantum (which sizes the pacer's depth guard) and the driver's clock, which is the
 * graph-clock reference the #75 bridge grades and publishes. */
static void on_io_changed(void *data, uint32_t id, void *area, uint32_t size)
{
	struct reac_sink_node *n = data;
	if (id == SPA_IO_Position)
		n->position = (size >= sizeof(struct spa_io_position)) ? area : NULL;
	/* THE SINK HAD NO RATE MATCHING AT ALL, and that is why a discard was the only
	 * place the drift could go. The source node has published io_rate_match since
	 * the Tier-A clock bridge landed; the sink published nothing, so when the graph
	 * handed us more audio per second than we could put on the wire, the frame ring
	 * grew until the depth guard cut 256 frames out of it in one step. PipeWire's
	 * resampler is already in this node's adapter — the graph runs 192 kHz and the
	 * node runs 48 — and it will absorb a rate error continuously if we tell it
	 * one. It cannot be told by a node that never claims a rate.
	 *
	 * NULL when the link carries no resampler (a same-rate graph). We then publish
	 * "n/a" rather than a zero, because a correction that is not being applied and
	 * a correction of zero are different facts. */
	if (id == SPA_IO_RateMatch)
		n->rate_match = (size >= sizeof(struct spa_io_rate_match)) ? area : NULL;
}

static const struct pw_stream_events stream_events = {
	PW_VERSION_STREAM_EVENTS,
	.io_changed = on_io_changed,
	.process = on_process,
	.param_changed = on_param_changed,
};

/* The reac_prop_set_fn adapter the badge composers stamp through: one line, so the
 * composition itself is testable without libpipewire (reac_link_state.h). */
static void sink_prop_set(void *ctx, const char *key, const char *value)
{
	pw_properties_set(ctx, key, value);
}

/* WHERE THE SEGMENT'S DOOR IS. reac-playback while it exists; without it (a box
 * that declares no outputs gets no reac-playback, reac_box_row_has_playback) the
 * door is reac-capture, as it is for a slave, and every answer below is stamped
 * there. NULL when neither node exists (no box), and then nothing is published:
 * a segment with no box has no node (2026-09-16). */
static struct reac_source_node *sink_door_capture(struct reac_sink_node *n)
{
	if (n->stream || !n->peer_src || !*n->peer_src)
		return NULL;
	return *n->peer_src;
}

static int sink_has_door(struct reac_sink_node *n)
{
	return n->stream != NULL || sink_door_capture(n) != NULL;
}

static void sink_door_update(struct reac_sink_node *n, const struct spa_dict *dict)
{
	if (n->stream)
		pw_stream_update_properties(n->stream, dict);
	else
		reac_source_node_update_props(sink_door_capture(n), dict);
}

/* Every publisher's shadow back to a value no live answer equals, so the next tick
 * stamps the whole door afresh. A new node starts blank: a rebuilt reac-playback,
 * or a reac-capture that has just become the door. */
static void sink_door_shadows_reset(struct reac_sink_node *n)
{
	n->link_state_last = REAC_LINK_PROBING;
	n->box_model_last = NULL;
	n->box_mac_last = 0;
	n->rate_hz_last = 0;
	n->role_state_last = NULL;
	n->role_refused_last = (enum reac_role_refuse)-1;
	n->ha_refused_last = (enum reac_headamp_refuse)-1;
	n->ha_state_last = NULL;
	n->ha_asserted_last[0] = '\0';
	n->disco_seq_last = 0;
	n->arb_state_last = -1;
	n->arb_pace_last = -1;
	n->arb_rival_last = -1;
	n->arb_conflict_last = -1;
	n->arb_mac_last = UINT64_MAX;
	n->bad_buffers_last = -1;
	n->dropped_last = -1;
}

static void sink_door_from_capture(void *ctx, const struct spa_pod *param)
{
	sink_door_assert(ctx, param);
}

/* A reac-capture that has become the door and is not yet bound: bind its Props to
 * sink_door_assert, stamp the constants reac-playback carries from its creation
 * (the head-amp travel and capability set), and reset the shadows so this tick's
 * publishers stamp everything else. MAIN LOOP, before the publishers. */
static void sink_door_follow(struct reac_sink_node *n)
{
	struct reac_source_node *cap = sink_door_capture(n);
	if (!cap || reac_source_node_door_bound(cap))
		return;
	reac_source_node_set_door(cap, sink_door_from_capture, n);
	sink_door_shadows_reset(n);
	char ha_sens_max[8];
	snprintf(ha_sens_max, sizeof ha_sens_max, "%d", REAC_HEADAMP_SENS_MAX);
	struct pw_properties *props = pw_properties_new(
		REAC_PROP_HEADAMP_CAPS,     REAC_HEADAMP_CAPS_DEFAULT,
		REAC_PROP_HEADAMP_SENS_MAX, ha_sens_max,
		NULL);
	if (props) {
		reac_source_node_update_props(cap, &props->dict);
		pw_properties_free(props);
	}
}

/* The door's `omx.caps` for the box this tick sees (FreeREAC/reac-pw#27, spec
 * 2026-10-17-uniform-node-capabilities §4b): its inputs on the reac-capture this segment
 * builds, or "" with no box, so a departed box's document is overwritten (update_properties
 * merges). Recomposed whenever the badge is, because it changes with the same facts: the
 * box's row (width, name) and its address. */
static void sink_caps_document(const struct reac_sink_node *n, const struct reac_box_model *bm,
                               uint64_t box_mac, char *out, size_t cap)
{
	char capture[96];
	reac_capture_node_name(n->inst, capture, sizeof capture);
	struct reac_node_caps_box box = {
		.model = bm ? bm->display : NULL,
		.mac48 = box_mac,
		.inputs = bm ? bm->in_ch : 0,
		.capture_node = capture,
	};
	reac_node_caps_compose(bm ? &box : NULL, out, cap);
}

/* MAIN LOOP: stamp reac.link-state / reac.box-model / reac.box-width (task
 * #154's stagebox-badge need) from the pacer's cross-thread-safe snapshot,
 * re-advertising via pw_filter_update_properties only when something actually
 * changed since the last poll — the node-properties analogue of sink_publish's
 * SPA_PARAM_Props re-advertise. Reads ONLY atomics the pacer thread already
 * publishes for cross-thread use (fsm_state, drops[], recognized_box); never
 * touches the RT process() path. Called from on_log_timer, the pacer's
 * existing non-RT drain hook — see reac_link_state.h for the mapping + the
 * "dropped" one-shot-overlay rationale. */
static void sink_publish_link_props(struct reac_sink_node *n)
{
	/* A box that declares NO OUTPUTS has no reac-playback node (main never builds one
	 * for it), and its reac-capture still needs the badge this function mirrors onto
	 * it. So without a stream the shadows are still kept and the peer still stamped;
	 * only this node's own property update is skipped. */

	uint64_t drops_total = 0;
	for (int i = 0; i < 8; i++)
		drops_total += atomic_load_explicit(&n->pacer.drops[i], memory_order_relaxed);
	int just_dropped = (drops_total != n->link_drops_seen);
	n->link_drops_seen = drops_total;

	enum reac_master_state st = (enum reac_master_state)
		atomic_load_explicit(&n->pacer.fsm_state, memory_order_acquire);
	enum reac_link_state ls = reac_link_state_from_master(st, just_dropped);

	const struct reac_box_model *bm = sink_box_row(n);

	/* The box's OWN identity (firmware / hw block) off the identity-page replies,
	 * lifted across the seqlock. Folded into the change guard so a firmware
	 * arriving after establishment re-publishes even when link+model held steady. */
	struct reac_identity id;
	reac_pacer_read_identity(&n->pacer, &id);

	/* The enrolled box's OWN address, as the master latched it from the JOIN. */
	uint64_t box_mac = reac_pacer_box_mac48(&n->pacer);

	/* A reac-capture rebuilt since the last stamp (a box whose configuration changed
	 * is re-sized, so its capture node is new) is blank: no address, no identity. The
	 * guard below sees nothing changed on this side, so the blank node is its own
	 * reason to stamp. */
	int peer_blank = n->peer_src && *n->peer_src &&
	                 !reac_source_node_badge_stamped(*n->peer_src);

	if (!peer_blank && ls == n->link_state_last && bm == n->box_model_last &&
	    box_mac == n->box_mac_last &&
	    memcmp(&id, &n->box_identity_last, sizeof id) == 0)
		return; /* unchanged: do not spam pw_filter_update_properties */
	n->link_state_last = ls;
	n->box_model_last = bm;
	n->box_mac_last = box_mac;
	n->box_identity_last = id;

	/* Head-amp preamp count follows the recognized model's INPUT width (each box
	 * input is a mic preamp); "0" until a model is recognized, mirroring the
	 * box-width "0x0" seed. The `caps` key is a constant seeded at create, so it
	 * is not re-stamped here (update_properties merges — untouched keys persist). */
	char ha_channels[16];
	snprintf(ha_channels, sizeof ha_channels, "%d", bm ? bm->in_ch : 0);

	/* The head-amp BASE, read from what the master published. It USED to be
	 * derived here by running the grant allocator over the recognized model's
	 * width, on the reasoning that the allocator was pure and total for a matrix
	 * width — so calling it was "reading the master's decision, not re-deciding
	 * it". That reasoning is retired: the base was never the master's decision.
	 * It is the box's own chassis strap, announced on the wire, and no function
	 * of the width can return it for a chassis whose strap and width are not
	 * collinear. It now crosses on its own atomic because it genuinely cannot be
	 * recomputed from anything else on this side. -1 means no box. */
	char ha_base[16];
	int base = atomic_load_explicit(&n->pacer.recognized_headamp_base,
	                                memory_order_acquire);
	if (base >= 0)
		snprintf(ha_base, sizeof ha_base, "%d", base);
	else
		snprintf(ha_base, sizeof ha_base, "%s", REAC_BOX_SOURCE_NONE);

	char caps[REAC_NODE_CAPS_MAX];
	sink_caps_document(n, bm, box_mac, caps, sizeof caps);

	if (n->stream) {
		struct pw_properties *props = pw_properties_new(
			REAC_PROP_BOX_SOURCE,      bm ? REAC_BOX_SOURCE_WIRE : REAC_BOX_SOURCE_NONE,
			REAC_PROP_HEADAMP_CHANNELS, ha_channels,
			REAC_PROP_HEADAMP_BASE,    ha_base,
			REAC_PROP_NODE_CAPS,       caps,
			NULL);
		if (props) {
			/* Link state, model, width, reac.box.mac and the identity page
			 * (reac.box-firmware, reac.box.reac_version, reac.box-hw) through the
			 * one composer reac-capture is stamped with too, so the two nodes cannot
			 * format the same fact two ways. Every key is STAMPED EVEN WHEN EMPTY so
			 * a box drop (which resets the accumulator) CLEARS a stale value —
			 * update_properties merges, so an unstamped key would keep the departed
			 * box's version. */
			reac_box_row_badge_publish(bm, reac_link_state_name(ls), box_mac, &id,
			                           sink_prop_set, props);
			pw_stream_update_properties(n->stream, &props->dict);
			pw_properties_free(props);
		}
	} else if (sink_door_capture(n)) {
		/* The door is reac-capture: the badge reaches it below, and what
		 * reac-playback would have carried beside the badge goes there too. */
		struct pw_properties *props = pw_properties_new(
			REAC_PROP_BOX_SOURCE,      bm ? REAC_BOX_SOURCE_WIRE : REAC_BOX_SOURCE_NONE,
			REAC_PROP_HEADAMP_CHANNELS, ha_channels,
			REAC_PROP_HEADAMP_BASE,    ha_base,
			REAC_PROP_NODE_CAPS,       caps,
			NULL);
		if (props) {
			sink_door_update(n, &props->dict);
			pw_properties_free(props);
		}
	}

	/* #208: keep the reac-capture (source) badge in lock-step with this playback side.
	 * Reached when ls/bm/MAC/identity CHANGED or the capture node is blank. A box that
	 * declares no outputs has no reac-playback (no stream above), and this is then the
	 * only node its identity reaches. Slot-deref follows the current node; same main
	 * loop, so this is thread-safe. */
	if (n->peer_src && *n->peer_src)
		reac_source_node_publish_link(*n->peer_src, reac_link_state_name(ls), bm,
		                              box_mac, &id);
}

/* MAIN LOOP: force the live adapter to actually present `hz`, closing the
 * gap increment 3 left (2026-08-26-rate-change-node-format-gap's correction).
 * `pw_stream_update_params(EnumFormat)` on an already-
 * connected, streaming node advertises a new SUPPORTED set; it does not
 * renegotiate the ACTIVE format — measured live: the update call ran, `pw-
 * dump` Format.rate did not move. The robust trigger is the same shape as a
 * graph-side node re-establish: disconnect, then connect again with the
 * new-rate Format — the sink's equivalent of the wire's own re-establish the
 * pacer already performs in reac_pacer_apply_rate.
 *
 * SAME STREAM OBJECT, not a destroy+recreate. reac_sink_node_ensure's box-
 * width path destroys and calls sink_open_filter to build a brand new
 * pw_stream (a new node identity is correct there — the box itself changed).
 * A rate change is not that: the node should stay the SAME node (same id,
 * same reac.link-state/box-model/discovery properties, which live on the
 * stream object and are set once at pw_stream_new_simple — a destroy+
 * recreate would flash them back to the "probing"/"none" connect-time seed
 * for one registry update, which is honest for a box swap and dishonest
 * here). Disconnect+connect on the SAME object renegotiates only the Format/
 * Props params and leaves everything else on the node untouched.
 *
 * RT FEED SAFETY. on_process runs on the stream's own RT data thread
 * (PW_STREAM_FLAG_RT_PROCESS); PipeWire does not invoke it while the stream
 * is disconnected — the same guarantee reac_sink_node_ensure's destroy+
 * rebuild already depends on ("no RT race" — see reac_sink_node_ensure's own
 * comment). on_process also carries a belt-and-braces rate_reconnecting
 * check as its first line (set here, cleared below) for defense in depth.
 * Either way, a cycle skipped during the reconnect window costs nothing
 * dangerous: the pacer's frame ring is fed independently of this stream's
 * lifecycle and simply free-runs FILLER for the gap, exactly the existing
 * have == 0 fallback already does whenever nothing is linked.
 *
 * n->position / n->rate_match are cleared across the gap: they point at SPA_
 * IO areas the graph handed us via io_changed, and a fresh connect gets a
 * fresh (possibly different) area — reading the old pointer in the interim
 * would be reading a stale binding, not a use-after-free (PipeWire owns that
 * memory for the node's lifetime), but stale all the same until io_changed
 * fires again on the new connection.
 *
 * Returns 0 and adopts `hz` on success. On failure it re-asserts the OLD
 * rate (`prev_hz`, still known-good) so the sink does not end up silently
 * disconnected until some unrelated event (a box swap) happens to rebuild
 * it, and returns -1 — reac_sink_format_rate_after_attempt is what decides
 * n->sample_rate honestly either way. */
static int sink_reconnect_rate(struct reac_sink_node *n, int hz)
{
	if (!n->stream)
		return -1;
	int prev_hz = n->sample_rate;

	atomic_store_explicit(&n->rate_reconnecting, 1, memory_order_relaxed);
	pw_stream_disconnect(n->stream);
	n->position = NULL;
	n->rate_match = NULL;
	/* A new rate is a new ring regime: the loop starts unprimed and owes nothing to
	 * the old one (process() is not running across this gap, see above). */
	n->fill_loop = (struct reac_fill_loop){ 0 };
	n->rate_match_engaged = 0;
	/* And so does the pace trim: its loop and its feedforward start over. */
	n->trim.loop = (struct reac_fill_loop){ 0 };
	n->trim.ff = (struct reac_ff_hold){ 0 };
	atomic_store_explicit(&n->trim.engaged, 0, memory_order_release);
	n->ur_fed = 0;

	uint8_t fbuf[1024];
	struct spa_pod_builder fb = SPA_POD_BUILDER_INIT(fbuf, sizeof fbuf);
	uint8_t pbuf[2048];
	struct spa_pod_builder pb = SPA_POD_BUILDER_INIT(pbuf, sizeof pbuf);
	const struct spa_pod *cparams[5];
	uint32_t ncp = sink_build_params(n, &pb, cparams);

	const struct spa_pod *sparams[8];
	uint32_t nsp = 0;
	sparams[nsp++] = reac_sink_format_build(&fb, n->channels, hz);
	for (uint32_t i = 0; i < ncp && nsp < 8; i++)
		sparams[nsp++] = cparams[i];

	int ok = pw_stream_connect(n->stream, PW_DIRECTION_INPUT, PW_ID_ANY,
	                          PW_STREAM_FLAG_MAP_BUFFERS | PW_STREAM_FLAG_RT_PROCESS,
	                          sparams, nsp) >= 0;
	if (!ok) {
		pw_log_warn("reac:playback — rate reconnect to %d Hz failed; "
		            "re-asserting %d Hz so the sink is not left disconnected",
		            hz, prev_hz);
		uint8_t fbuf2[1024];
		struct spa_pod_builder fb2 = SPA_POD_BUILDER_INIT(fbuf2, sizeof fbuf2);
		const struct spa_pod *fallback = reac_sink_format_build(&fb2, n->channels, prev_hz);
		const struct spa_pod *fsparams[8];
		uint32_t fnsp = 0;
		fsparams[fnsp++] = fallback;
		for (uint32_t i = 0; i < ncp && fnsp < 8; i++)
			fsparams[fnsp++] = cparams[i];
		if (pw_stream_connect(n->stream, PW_DIRECTION_INPUT, PW_ID_ANY,
		                      PW_STREAM_FLAG_MAP_BUFFERS | PW_STREAM_FLAG_RT_PROCESS,
		                      fsparams, fnsp) < 0)
			pw_log_warn("reac:playback — fallback reconnect to %d Hz ALSO failed; "
			            "sink is disconnected until the next box/format event", prev_hz);
	}
	atomic_store_explicit(&n->rate_reconnecting, 0, memory_order_relaxed);
	sink_tell_adapter(n);

	/* link/box/disco properties live on the stream object across a same-
	 * object disconnect+connect (unlike sink_open_filter's destroy+recreate,
	 * this never resets their shadows, so they need no re-stamp here).
	 * ProcessLatency IS rate-dependent, but on_log_timer — this function's
	 * only caller — already calls sink_publish_latency right after
	 * sink_publish_rate_props on the same 200 ms tick, so the figure is
	 * re-derived for whichever rate we ended up presenting without a second
	 * call here. */
	n->sample_rate = reac_sink_format_rate_after_attempt(hz, prev_hz, ok);
	return ok ? 0 : -1;
}

/* MAIN LOOP: stamp reac.rate / reac.rate.source / reac.rate.drivable /
 * reac.cfg.rate.state / reac.cfg.rate.refused (2026-08-26-reac-runtime-config §0/§1)
 * — the read side of the `reac.cfg.rate` write door
 * on_param_changed answers below. Reads only the pacer's cross-thread-safe
 * rate atomics (never on_process/RT); re-stamps only when one of them
 * actually moved, same shadow-and-compare pattern as sink_publish_link_props.
 * drivable_mask is read-only after reac_pacer_open, so it needs no shadow —
 * it can only ever agree with itself. */
static void sink_publish_rate_props(struct reac_sink_node *n)
{
	if (!sink_has_door(n))
		return;

	int hz = atomic_load_explicit(&n->pacer.rate_hz, memory_order_acquire);
	int asserted = atomic_load_explicit(&n->pacer.rate_asserted, memory_order_relaxed);
	int reest = atomic_load_explicit(&n->pacer.rate_reestablishing, memory_order_acquire);
	enum reac_rate_refuse refused = (enum reac_rate_refuse)
		atomic_load_explicit(&n->pacer.rate_refused, memory_order_relaxed);

	if (hz == n->rate_hz_last && asserted == n->rate_asserted_last &&
	    reest == n->rate_reestablishing_last && refused == n->rate_refused_last)
		return;                          /* unchanged: do not spam the update */
	n->rate_hz_last = hz;
	n->rate_asserted_last = asserted;
	n->rate_reestablishing_last = reest;
	n->rate_refused_last = refused;

	/* Renegotiate the node's presented Format when the pacer's accepted rate has
	 * moved past what we last built/pushed — the exact gap
	 * 2026-08-26-rate-change-node-format-gap measured: `reac_pacer_apply_rate`
	 * re-clocks the WIRE, but a bare `pw_stream_update_params(EnumFormat)` never
	 * renegotiated the pw_stream node's ACTIVE format, so pw-top kept reading the
	 * boot rate (increment 3, measured not-working live). sink_reconnect_rate is
	 * increment 4's fix: a disconnect+connect re-establish, the trigger that
	 * actually forces it. MAIN LOOP only, same as this whole function —
	 * pw_stream_disconnect/connect are never safe off the loop thread, which is
	 * why this reads the pacer's rate_hz ATOMIC on the timer poll rather than
	 * being invoked FROM the SCHED_FIFO pacer thread that set it (the same
	 * cross-thread pattern sink_publish_link_props/_disco_props already use).
	 * reac_sink_format_needs_update is false on a normal single-rate boot (n-
	 * >sample_rate was seeded from the very same rate at construction) and false
	 * again once sink_reconnect_rate has caught the node up, so a boot or an
	 * already-caught-up node never reconnects at all — no churn where nothing
	 * moved. n->sample_rate is updated INSIDE sink_reconnect_rate, honestly
	 * (reac_sink_format_rate_after_attempt), only once the attempt's outcome is
	 * known — never optimistically ahead of what pw_stream_connect actually did. */
	if (n->stream && reac_sink_format_needs_update(n->sample_rate, hz))
		sink_reconnect_rate(n, hz);

	/* ONE WIRE, ONE RATE (2026-08-26-clock-tabs-and-reac-pace-coupling §1b):
	 * push the same accepted rate onto the peer reac-capture node so it
	 * presents the same Format the wire is actually running at — the gap that
	 * left reac-capture's Format stuck at boot rate while reac-playback's
	 * followed. This is not a second decision: `hz` (the pacer's rate_hz) IS
	 * the wire rate for a master, and peer_src is wired only in the master
	 * role (main.c calls reac_sink_node_set_peer_source only for c->role ==
	 * REAC_ROLE_MASTER), so this call is reached only where that fact holds.
	 * reac_source_node_publish_rate is itself idempotent (its own reac_sink_
	 * format_needs_update check), so calling it here — inside the branch that
	 * already gates on THIS node's rate having moved — costs nothing extra on
	 * a poll where nothing changed. */
	if (n->peer_src && *n->peer_src)
		reac_source_node_publish_rate(*n->peer_src, hz);

	char rate_s[16];
	snprintf(rate_s, sizeof rate_s, "%d", hz);
	char drivable[32];
	reac_rate_drivable_csv(n->pacer.drivable_mask, drivable, sizeof drivable);

	struct pw_properties *props = pw_properties_new(
		REAC_PROP_RATE,          rate_s,
		REAC_PROP_RATE_SOURCE,   asserted ? REAC_RATE_SOURCE_ASSERTED : REAC_RATE_SOURCE_CONVENTION,
		REAC_PROP_RATE_DRIVABLE, drivable,
		REAC_PROP_RATE_STATE,    reest ? REAC_RATE_STATE_PENDING : REAC_RATE_STATE_APPLIED,
		REAC_PROP_RATE_REFUSED,  reac_rate_refuse_code(refused),
		NULL);
	if (props) {
		sink_door_update(n, &props->dict);
		pw_properties_free(props);
	}
}

/* MAIN LOOP: stamp reac.role / reac.cfg.role.state / reac.cfg.role.refused
 * (2026-08-26-reac-runtime-config, the ROLE half) — the read side of the
 * `reac.cfg.role` write door on_param_changed answers below. Plain-field
 * shadow-and-compare, same pattern as sink_publish_rate_props above; no
 * cross-thread atomic to read because this increment's role apply never
 * reaches the pacer/RT thread at all (reac_role_cfg.h's HONESTY note).
 *
 * reac.role reports the FACT that this node is running, never the console's
 * latest reac.cfg.role request: this node exists ONLY in the master role
 * (reac_sink_node_new is never called for a slave), so while it is alive the
 * running role IS master — even while reac.cfg.role.state says a change is
 * owed. Publishing anything else here would be the "fake success"
 * reac_role_cfg.h refuses to produce.
 *
 * reac.cfg.role.state is DERIVED on every publish, from the listener's swap
 * record and this master's own FSM (reac_role_swap.h) — never a string frozen
 * at the moment the assertion was parsed. A master performs its role by pacing
 * its wire, so PROBING onward reads `applied`; the sub-millisecond IDLE
 * transient before the first frame, and every window in which the wrong engine
 * (or none) owns the segment, read honestly instead. */
static void sink_publish_role_props(struct reac_sink_node *n)
{
	if (!sink_has_door(n))
		return;

	const char *state = n->role_state;
	if (n->role_swap) {
		enum reac_master_state fsm = (enum reac_master_state)
			atomic_load_explicit(&n->pacer.fsm_state, memory_order_acquire);
		state = reac_role_swap_state(n->role_swap,
		                             reac_role_engine_of_master(n->pacer_open, fsm));
	}

	if (state == n->role_state_last && n->role_refused == n->role_refused_last)
		return;                          /* unchanged: do not spam the update */
	n->role_state_last = state;
	n->role_refused_last = n->role_refused;

	char role_s[4];
	snprintf(role_s, sizeof role_s, "%d", REAC_CFG_ROLE_VALUE_MASTER);

	struct pw_properties *props = pw_properties_new(
		REAC_PROP_ROLE,         role_s,
		REAC_PROP_ROLE_STATE,   state,
		REAC_PROP_ROLE_REFUSED, reac_role_refuse_code(n->role_refused),
		NULL);
	if (props) {
		sink_door_update(n, &props->dict);
		pw_properties_free(props);
	}
}

/* MAIN LOOP: stamp reac.headamp.asserted / .state / .refused
 * (2026-09-14-headamp-as-node-params §3a) — the read side of the
 * `reac.headamp.<ch>.<param>` write door. Shadow-and-compare on the same 200 ms
 * tick as the rate and role pairs, so a knob turn costs one property update and a
 * quiet desk costs a string compare.
 *
 * THE REFUSAL IS COMPOSED, NOT REMEMBERED. The capability half is re-derived from
 * the segment's live facts on every publish, because a box enrolling or dropping
 * changes the honest answer with nobody having written anything; the write half is
 * the last write's own outcome, and it is reported ONLY where the capability
 * stands, since a bad key on a segment that has no preamps is not the thing a
 * surface needs to be told about. `reac.headamp.sens.max` and `reac.headamp.caps`
 * are constants seeded at node creation and are not re-stamped here
 * (update_properties merges — an untouched key persists).
 *
 * `asserted` IS ONE BOX'S TABLE: the box that is there. When it drops, its table stays,
 * because it is what the pacer sends when that box is back, and `state` going
 * `unavailable` beside it is what says the cells are not currently reaching anything.
 * Another box in its place has its own table, and `asserted` is that one from then on.
 * Before any box it is the configured table. */
static void sink_publish_headamp_props(struct reac_sink_node *n)
{
	if (!sink_has_door(n))
		return;

	sink_headamp_flush(n);
	sink_headamp_follow_box(n);
	sink_headamp_carry(n);

	enum reac_headamp_refuse cap = sink_headamp_capability(n);
	enum reac_headamp_refuse refused =
		cap != REAC_HEADAMP_REFUSE_NONE ? cap : n->ha_write_refused;
	const char *state = cap == REAC_HEADAMP_REFUSE_NONE
		? REAC_HEADAMP_STATE_APPLIED
		: REAC_HEADAMP_STATE_UNAVAILABLE;

	char asserted[REAC_HEADAMP_ASSERTED_MAX];
	struct reac_headamp_cells ha_cells;
	reac_headamp_bank_cells(&n->ha_asserted, n->ha_box, &ha_cells);
	reac_headamp_carry_hide(&n->ha_carry, n->ha_box, &ha_cells);
	reac_headamp_asserted_render(&ha_cells, asserted, sizeof asserted);

	if (refused == n->ha_refused_last && state == n->ha_state_last &&
	    strcmp(asserted, n->ha_asserted_last) == 0)
		return;                          /* unchanged: do not spam the update */
	n->ha_refused_last = refused;
	n->ha_state_last = state;
	snprintf(n->ha_asserted_last, sizeof n->ha_asserted_last, "%s", asserted);

	struct pw_properties *props = pw_properties_new(
		REAC_PROP_HEADAMP_ASSERTED, asserted,
		REAC_PROP_HEADAMP_STATE,    state,
		REAC_PROP_HEADAMP_REFUSED,  reac_headamp_refuse_code(refused),
		NULL);
	if (props) {
		sink_door_update(n, &props->dict);
		pw_properties_free(props);
	}
}

/* MAIN LOOP: stamp reac.discovery.* — WHAT IS ON THIS SEGMENT, as opposed to what this
 * master joined. The engine cannot do this itself: a console may run as a
 * `systemctl --user` unit whose node has no CAP_NET_RAW (measured: CapEff 0), a user
 * manager cannot grant a capability it does not hold, and setcap on the shared `node`
 * binary would arm every Node process on the box. reac-pw already holds the capability
 * and already decodes the frames, so it publishes what it sees and the engine reads it
 * off the registry — the same seam reac.link-state already travels on.
 *
 * Publishes four keys, and the honesty of the set rests on all four:
 *   scope   — the ONE interface these results speak for. Silence about a NIC we never
 *             watched must never read as "nothing is there".
 *   state   — "listening": passive only. reac-pw's discovery TRANSMITS NOTHING; it reads
 *             frames the promiscuous socket already receives. That is what makes it safe
 *             on the operator's live segment, where active-probing could disturb a
 *             joined box.
 *   seq     — bumped on every real change. A frozen seq lets a reader detect a wedged
 *             publisher instead of trusting a stale list.
 *   devices — the JSON snapshot, all-or-nothing.
 *
 * Reads p->disco, which is MAIN-THREAD-ONLY (built by reac_pacer_log_drain, called from
 * this same timer just above) — no atomics needed and none used. */
static void sink_publish_disco_props(struct reac_sink_node *n)
{
	if (!sink_has_door(n))
		return;
	/* THE AGGREGATE IS DECIDED FIRST, because it is half of what this publish is for and
	 * the guard has to be able to see it move. */
	struct reac_arbitration arb;
	reac_arbitrate(&n->pacer.disco, n->pacer.master.src, n->pacer.master.state,
	               reac_pacer_pace_source(&n->pacer), reac_pacer_mono_ns(), &arb);
	uint64_t arb_mac = arb.have_mac ? reac_mac48_pack(arb.mac) : 0;
	if (n->pacer.disco.seq == n->disco_seq_last &&
	    (int)arb.state == n->arb_state_last &&
	    (int)arb.pace == n->arb_pace_last &&
	    (int)arb.rival == n->arb_rival_last &&
	    arb.conflict == n->arb_conflict_last &&
	    arb_mac == n->arb_mac_last)
		return;   /* unchanged: do not spam pw_filter_update_properties */

	char devices[REAC_DISCO_JSON_MAX];
	if (reac_disco_table_json(&n->pacer.disco, reac_pacer_mono_ns(), devices, sizeof devices) < 0)
		return;   /* would not fit: publish NOTHING rather than a truncated list that
		           * still parses — as a shorter, wrong set of devices. Leave the last
		           * good snapshot standing and retry on the next change. */

	char seq[16];
	snprintf(seq, sizeof seq, "%u", n->pacer.disco.seq);

	/* THE SEGMENT AGGREGATE, computed from the same sightings and our own FSM state, and
	 * published in the SAME update as them — the atomicity the spec asks for is simply that
	 * they move together with the seq. Passive: reac_arbitrate decides nothing, and nothing
	 * downstream acts on it yet.
	 *
	 * The pace source is what we ARE running on, not what we would prefer — and until 0.5.4
	 * it was neither. The constant REAC_PACE_FREE_RUN was written in here, true under the
	 * 2026-08-21 config of record in which clock-follow was OFF and false since 0.5.0 made
	 * following the default: on the rig, 2026-09-08/09, the journal read `locked to graph
	 * clock (api.alsa.0)` while this row read `free-run`. It is ASKED of the pacer now,
	 * which is the only thing that knows what the DLL is steering to — and only a LOCKED
	 * discipline names a reference, so a claim is never dressed up as a lock. */
	char master_mac[24];
	if (arb.have_mac)
		snprintf(master_mac, sizeof master_mac, "%02x:%02x:%02x:%02x:%02x:%02x",
		         arb.mac[0], arb.mac[1], arb.mac[2], arb.mac[3], arb.mac[4], arb.mac[5]);
	else
		snprintf(master_mac, sizeof master_mac, "none");

	struct pw_properties *props = pw_properties_new(
		REAC_PROP_DISCO_SCOPE,   n->disco_ifname ? n->disco_ifname : "",
		REAC_PROP_DISCO_STATE,   REAC_DISCO_STATE_LISTENING,
		REAC_PROP_DISCO_SEQ,     seq,
		REAC_PROP_DISCO_DEVICES, devices,
		REAC_PROP_MASTER_STATE,  reac_segment_master_name(arb.state),
		REAC_PROP_MASTER_MAC,    master_mac,
		REAC_PROP_PACE_SOURCE,   reac_pace_source_name(arb.pace),
		REAC_PROP_MASTER_CONFLICT, arb.conflict ? "1" : "0",
		REAC_PROP_RIVAL_KIND,    reac_rival_kind_name(arb.rival),
		/* The segment's coded refusal, not only the rival's: a box heard but never joining is
		 * the state auto-spine §3b insists the operator must SEE rather than watch a spinner
		 * for. Read from the pacer's own counters — the same facts the journal line uses. */
		REAC_PROP_REFUSAL,       reac_segment_refusal(
		                             arb.rival,
		                             (enum reac_master_state)atomic_load_explicit(
		                                 &n->pacer.fsm_state, memory_order_acquire)
		                                 == REAC_M_PROBING,
		                             atomic_load_explicit(&n->pacer.rx_box_frames,
		                                                  memory_order_relaxed) > 0,
		                             atomic_load_explicit(&n->pacer.rx_joins,
		                                                  memory_order_relaxed)),
		NULL);
	if (props) {
		sink_door_update(n, &props->dict);
		pw_properties_free(props);
		n->disco_seq_last = n->pacer.disco.seq;
		n->arb_state_last = (int)arb.state;
		n->arb_pace_last = (int)arb.pace;
		n->arb_rival_last = (int)arb.rival;
		n->arb_conflict_last = arb.conflict;
		n->arb_mac_last = arb_mac;
	}
}

int reac_sink_node_rival_box(struct reac_sink_node *n, uint8_t mac[6], unsigned *channels)
{
	if (!n)
		return 0;
	/* The SAME computation the property publisher above makes, from the same table, the
	 * same FSM state and the same pace — asked rather than displayed. Duplicating the
	 * reasoning here would be a second opinion about one segment. */
	struct reac_arbitration arb;
	reac_arbitrate(&n->pacer.disco, n->pacer.master.src, n->pacer.master.state,
	               reac_pacer_pace_source(&n->pacer), reac_pacer_mono_ns(), &arb);
	if (arb.state != REAC_SEGMENT_FOREIGN || arb.rival != REAC_RIVAL_BOX || !arb.have_mac)
		return 0;
	if (mac)
		memcpy(mac, arb.mac, 6);
	if (channels)
		*channels = arb.rival_channels;
	return 1;
}

/* MAIN LOOP: publish the daemon's own health onto the node, so the console can
 * see the fault it is otherwise structurally unable to see.
 *
 * THE 64 ms DISCARD RAISES NO XRUN. That is not an oversight in the guard, it is
 * the guard's purpose: PipeWire never starves, so no xrun counter moves, no
 * telemetry row changes, and the console draws a healthy graph while audio goes
 * missing in 64 ms blocks. Every other symptom of this fault is also absent by
 * construction. So the daemon says it in numbers, on the one doorway it already
 * has to the console — its own node properties, beside reac.link-state.
 *
 * Published only when a health window closes (10 s), and every value is a rate
 * over that window, so a consumer that skips updates loses resolution and nothing
 * else. That is what a console's telemetry contract asks for: latest-wins, skip when late, never accumulate. */
/* reac-pw's own health keys, beside libreac's REAC_PROP_HEALTH_* (reac_link_state.h).
 * The library owns the figures every backend has; these four exist because the ETF
 * backend split `late` into a wire fault and a thread figure, and a consumer reading
 * either one needs the budget that decides whether it matters. */
#define REACPW_PROP_HEALTH_LAUNCH_MISS_PS "reac.health.launch-miss-per-s"
#define REACPW_PROP_HEALTH_QDISC_DROPS    "reac.health.qdisc-drops"
#define REACPW_PROP_HEALTH_WAKE_LATE_US   "reac.health.wake-late-us"
#define REACPW_PROP_HEALTH_WAKE_LEAD_US   "reac.health.wake-lead-us"
/* reac-pw#160: silent FILLER frames sent while audio was linked (cumulative), and the
 * master's pace trim (reac_pace_trim.h), "n/a" while the TX ring does not steer the pace. */
#define REACPW_PROP_HEALTH_TX_UNDERRUNS   "reac.health.tx-underruns"
#define REACPW_PROP_HEALTH_PACE_TRIM_PPM  "reac.health.pace-trim-ppm"
/* WHAT LAUNCHES THE FRAMES under ETF: "hardware" (the NIC, mqprio + etf offload),
 * "software" (the kernel's hrtimer), read back from the kernel's own qdisc flags every
 * window; "n/a" on the thread backend. */
#define REACPW_PROP_PACE_LAUNCH           "reac.pace.launch"

/* The sink's door, in the shape reac_rt_counter_publish stamps through. */
static void sink_counter_stamp(void *node, const struct spa_dict *dict)
{
	sink_door_update(node, dict);
}

/* MAIN LOOP, every tick: one RT-callback counter onto the door under `key`, through the
 * one publisher (reac_rt_planes.h); only a sink with a door has anything to stamp. */
static void sink_publish_counter(struct reac_sink_node *n, const _Atomic uint32_t *counter,
				 int64_t *last, const char *key)
{
	if (!sink_has_door(n))
		return;
	reac_rt_counter_publish(n, sink_counter_stamp, counter, last, key);
}

/* The count of cycles the RT callback met a bad stream buffer in (reac_rt_planes.h). */
static void sink_publish_bad_buffers(struct reac_sink_node *n)
{
	sink_publish_counter(n, &n->rt_bad_buffers, &n->bad_buffers_last,
			     REACPW_PROP_HEALTH_RT_BAD_BUFFERS);
}

/* The audio frames the RT callback handed to the downstream ring and the ring refused,
 * beside rt-bad-buffers. */
static void sink_publish_dropped_frames(struct reac_sink_node *n)
{
	sink_publish_counter(n, &n->rt_dropped_frames, &n->dropped_last,
			     REACPW_PROP_HEALTH_RT_DROPPED_FRAMES);
}

static void sink_publish_health(struct reac_sink_node *n)
{
	/* THE PACER IS THE GATE, NOT THE NODE. This read `!n->stream || !n->pacer_open`, and
	 * since the no-node ruling (2026-09-16) a master PROBING an empty wire has no stream —
	 * so the whole health window went silent, INCLUDING its stderr half, on exactly the
	 * segment whose only remaining home is the journal. The properties below need a node
	 * and are skipped without one; the LINE does not, and is printed either way. */
	if (!n->pacer_open)
		return;
	if (!reac_pacer_health_poll(&n->pacer, reac_pacer_mono_ns(), &n->health))
		return;   /* window still open */

	const struct reac_pacer_health *h = &n->health;
	char drift[24], dfps[24], dms[24], txe[24], lw[24], lwps[24];
	char cups[24], drps[24], rfr[24], rms[24], rmatch[24], dmax[24];
	char lmiss[32], qdrp[32], wlus[24], wlead[24];
	snprintf(drift,  sizeof drift,  "%.1f", h->drift_ppm);
	snprintf(dfps,   sizeof dfps,   "%.3f", h->discard_fps);
	snprintf(dms,    sizeof dms,    "%.3f", h->discard_ms_per_s);
	snprintf(txe,    sizeof txe,    "%llu", (unsigned long long)h->tx_errors);
	snprintf(lw,     sizeof lw,     "%llu", (unsigned long long)h->late_wakes);
	snprintf(lwps,   sizeof lwps,   "%.2f", h->late_wakes_ps);
	snprintf(cups,   sizeof cups,   "%.2f", h->slots_catchup_ps);
	snprintf(drps,   sizeof drps,   "%.2f", h->slots_dropped_ps);
	snprintf(rfr,    sizeof rfr,    "%u",   h->ring_frames);
	snprintf(dmax,   sizeof dmax,   "%u",   h->slot_debt_max);
	snprintf(rms,    sizeof rms,    "%.2f", h->ring_ms);
	/* "n/a" is not decoration. A link with no resampler gives us no rate-match
	 * area, and reporting 0 there would claim we are steering something we cannot
	 * reach — the same lie as a soft meter reading a hardware state. */
	if (atomic_load_explicit(&n->rate_match_present, memory_order_relaxed))
		snprintf(rmatch, sizeof rmatch, "%.1f",
		         atomic_load_explicit(&n->rate_match_milli_ppm,
		                              memory_order_relaxed) / 1000.0);
	else
		snprintf(rmatch, sizeof rmatch, "n/a");
	/* Samples the level loop pinned at +-REAC_RATE_MATCH_MAX_PPM, cumulative. Not
	 * zero means a clock outside anything a resampler should be asked to bridge. */
	unsigned rm_clamped = atomic_load_explicit(&n->rate_match_clamped, memory_order_relaxed);

	/* THE PACE TRIM, when the TX ring steers the pacer (reac_pace_trim.h): the trim, the
	 * feedforward it rides on, and how often each was bounded. "n/a" otherwise. */
	char ptrim[24], ptrim_line[128];
	if (atomic_load_explicit(&n->trim.engaged, memory_order_acquire)) {
		double tr = atomic_load_explicit(&n->trim.milli_ppm, memory_order_relaxed) / 1000.0;
		double ff = atomic_load_explicit(&n->trim.ff_milli, memory_order_relaxed) / 1000.0;
		snprintf(ptrim, sizeof ptrim, "%.1f", tr);
		snprintf(ptrim_line, sizeof ptrim_line,
		         "pace-trim %+.1f ppm on ff %+.1f (held %u, clamped %u)", tr, ff,
		         atomic_load_explicit(&n->trim.holds, memory_order_relaxed),
		         atomic_load_explicit(&n->trim.clamped, memory_order_relaxed));
	} else {
		snprintf(ptrim, sizeof ptrim, "n/a");
		snprintf(ptrim_line, sizeof ptrim_line, "pace-trim n/a");
	}
	/* UNDERRUNS WITH AUDIO LINKED, this window and in all (reac-pw#160). */
	uint64_t txu = atomic_load_explicit(&n->rt_tx_underruns, memory_order_relaxed);
	uint64_t txu_win = txu - n->tx_underruns_last;
	n->tx_underruns_last = txu;
	char txund[24];
	snprintf(txund, sizeof txund, "%llu", (unsigned long long)txu);
	unsigned long long primed = atomic_load_explicit(&n->rt_tx_primed, memory_order_relaxed);

	/* WHICH BACKEND IS REALLY ON THE WIRE, AND WHY. Read off the pacer's handle,
	 * never off the knob: a pacer whose ETF arming was refused must not be able to
	 * report the backend that was asked for. ETF is the default since 2026-09-14,
	 * so `thread` here is either the operator's choice or a refusal, and the second
	 * row is the difference. A fallback the operator cannot see is the silent no-op
	 * the whole backend exists to avoid. */
	const char *backend = reac_pacer_backend_name(reac_pacer_backend(&n->pacer));
	const char *refusal = reac_pacer_backend_refusal(&n->pacer);
	char pacer_line[384];
	/* AND UNDER ETF, WHO LAUNCHES: read from the kernel's own TCA_ETF_PARMS flags
	 * every window, never from what this daemon remembers asking for, so a qdisc
	 * that lost its offload (or never had it) reads as what it is. */
	const char *launch = reac_pacer_backend(&n->pacer) == REAC_PACER_BACKEND_ETF
		? reac_qdisc_launch(n->qdisc.ifindex) : "n/a";
	if (refusal)
		snprintf(pacer_line, sizeof pacer_line, "%s (ETF refused: %s)",
		         backend, refusal);
	else if (reac_pacer_backend(&n->pacer) == REAC_PACER_BACKEND_ETF)
		reac_launch_health_line(pacer_line, sizeof pacer_line, backend, launch,
		                        n->qdisc.offload);
	else
		snprintf(pacer_line, sizeof pacer_line, "%s", backend);
	/* The instrument of record, when armed (REACPW_LAUNCH_STAMPS): the NIC's TX stamp
	 * minus the frame's launch time, over `n` sampled frames, cumulative. */
	struct reac_pacer_launch_stamps ls;
	if (reac_pacer_launch_stamps(&n->pacer, &ls) == 0) {
		size_t l = strlen(pacer_line);
		const struct reac_launch_figures f = {
			.paired = ls.paired, .unpaired = ls.unpaired, .outside = ls.outside,
			.every = ls.every, .mean_ns = ls.mean_ns, .sd_ns = ls.sd_ns,
			.p50_ns = ls.p50_ns, .p99_ns = ls.p99_ns, .p999_ns = ls.p999_ns,
			.min_ns = ls.min_ns, .max_ns = ls.max_ns,
		};
		reac_launch_stamps_line(pacer_line + l, sizeof pacer_line - l,
		                        n->qdisc.ifname[0] ? n->qdisc.ifname : "?", &f);
	}

	/* THE ETF SPLIT. `late_wakes` counts one thing — the pacer THREAD waking more
	 * than a slot period after its target — and under the two backends that one
	 * thing means opposite things.
	 *
	 *   thread   the wake IS the egress instant. A late wake is a late frame, and
	 *            `late/s (catchup/s, dropped/s, worst debt)` is the honest line. It
	 *            is left exactly as it was.
	 *
	 *   etf      the thread wakes a LEAD (2500 us) before the launch time it stamps,
	 *            and the kernel releases the frame at that instant. A wake up to
	 *            lead-minus-delta late changes nothing on the wire. Measured in the
	 *            namespace, same load, same 25 s: the thread arm's wire carried
	 *            sd 12.1 us and the etf arm's 3.2 us while BOTH reported 10-20
	 *            late/s. So under ETF this line reports the thing that did move —
	 *            the frames sch_etf refused to launch — and reports the wake
	 *            lateness beside it as what it is, with the budget it is spent
	 *            against.
	 *
	 * The launch misses are read from the QDISC, not inferred from the pacer: the
	 * kernel is the only party that knows a launch time had already passed when the
	 * frame reached it, and it counts them. Proven to move: shrinking the lead to
	 * 400 us took the drops from 11/25 s to 153/21 s while `late/s` did not budge
	 * (tests/etf-late-is-the-wake.sh). */
	char etf_line[224] = { 0 };
	if (reac_pacer_backend(&n->pacer) == REAC_PACER_BACKEND_ETF) {
		struct reac_etf_qdisc_stats qd;
		int qrc = n->qdisc.ifindex > 0
			? reac_etf_qdisc_stats_read(n->qdisc.ifindex, &qd)
			: -ENODEV;
		char miss[32], qdrops[32];
		if (qrc == 0 && qd.qdiscs > 0) {
			double dt_s = h->window_s > 0.0 ? h->window_s : 1.0;
			if (n->health_qd_ok && qd.drops >= n->health_qd.drops)
				snprintf(miss, sizeof miss, "%.2f",
				         (double)(qd.drops - n->health_qd.drops) / dt_s);
			else
				snprintf(miss, sizeof miss, "%.2f", 0.0);
			snprintf(qdrops, sizeof qdrops, "%llu", qd.drops);
			n->health_qd    = qd;
			n->health_qd_ok = 1;
		} else {
			/* UNREADABLE IS NOT ZERO. */
			snprintf(miss, sizeof miss, "n/a");
			snprintf(qdrops, sizeof qdrops, "unreadable");
			n->health_qd_ok = 0;
		}
		/* A debt of D slots means the wake landed in [(D-1), D) periods late, so
		 * the honest statement is an UPPER BOUND, spelled as one. */
		double us_per_slot = n->sample_rate > 0
			? 1e6 / ((double)n->sample_rate / REAC_SAMPLES_PER_PKT) : 0.0;
		snprintf(etf_line, sizeof etf_line,
		         "launch-miss %s/s (qdisc drops %s) | wake-late %.2f/s "
		         "(worst %u slots, under %.0f us of a %u us lead; re-base %.2f/s)",
		         miss, qdrops, h->late_wakes_ps,
		         h->slot_debt_max, h->slot_debt_max * us_per_slot,
		         n->etf_lead_us, h->slots_dropped_ps);
		snprintf(lmiss, sizeof lmiss, "%s", miss);
		snprintf(qdrp,  sizeof qdrp,  "%s", qdrops);
		snprintf(wlus,  sizeof wlus,  "%.0f", h->slot_debt_max * us_per_slot);
		snprintf(wlead, sizeof wlead, "%u", n->etf_lead_us);
	} else {
		snprintf(lmiss, sizeof lmiss, "n/a");
		snprintf(qdrp,  sizeof qdrp,  "n/a");
		snprintf(wlus,  sizeof wlus,  "n/a");
		snprintf(wlead, sizeof wlead, "n/a");
	}

	struct pw_properties *props = pw_properties_new(
		REAC_PROP_PACE_BACKEND,       backend,
		REAC_PROP_PACE_REFUSAL,       refusal ? refusal : "none",
		REACPW_PROP_PACE_LAUNCH,      launch,
		REAC_PROP_HEALTH_DRIFT_PPM,   drift,
		REAC_PROP_HEALTH_DISCARD_FPS, dfps,
		REAC_PROP_HEALTH_DISCARD_MS,  dms,
		REAC_PROP_HEALTH_TX_ERRORS,   txe,
		REAC_PROP_HEALTH_LATE_WAKES,  lw,
		REAC_PROP_HEALTH_LATE_PS,     lwps,
		REAC_PROP_HEALTH_CATCHUP_PS,  cups,
		REAC_PROP_HEALTH_DROPPED_PS,  drps,
		REAC_PROP_HEALTH_DEBT_MAX,    dmax,
		REAC_PROP_HEALTH_RING_FRAMES, rfr,
		REAC_PROP_HEALTH_RING_MS,     rms,
		REAC_PROP_HEALTH_RATE_MATCH,  rmatch,
		/* reac-pw's OWN keys, beside libreac's. They exist only because the ETF
		 * backend split one figure into two, and they carry the budget with the
		 * measurement so a consumer never has to know the default to read it.
		 * "n/a" on the thread backend, which has neither a qdisc nor a lead —
		 * the same refusal-to-invent as rate-match above. */
		REACPW_PROP_HEALTH_LAUNCH_MISS_PS, lmiss,
		REACPW_PROP_HEALTH_QDISC_DROPS,    qdrp,
		REACPW_PROP_HEALTH_WAKE_LATE_US,   wlus,
		REACPW_PROP_HEALTH_WAKE_LEAD_US,   wlead,
		REACPW_PROP_HEALTH_TX_UNDERRUNS,   txund,
		REACPW_PROP_HEALTH_PACE_TRIM_PPM,  ptrim,
		NULL);
	if (props) {
		/* No node on a segment with no box, and the properties have nowhere to go —
		 * but the window still closed and the line below still prints. */
		if (sink_has_door(n))
			sink_door_update(n, &props->dict);
		pw_properties_free(props);
	}

	/* The same window on stderr, because the journal is where a fault is read
	 * after the fact and a property only ever shows the latest value. */
	if (etf_line[0])
		fprintf(stderr,
		        "reac-health: drift %+.1f ppm | discard %.3f frames/s (%.3f ms/s) | "
		        "ring %u frames (%.2f ms) | %s | tx_errors %llu | "
		        "rate-match %s ppm (clamped %u) | %s | tx-underruns %llu (%llu in all, "
		        "primed %llu) | pacer %s\n",
		        h->drift_ppm, h->discard_fps, h->discard_ms_per_s,
		        h->ring_frames, h->ring_ms, etf_line,
		        (unsigned long long)h->tx_errors, rmatch, rm_clamped, ptrim_line,
		        (unsigned long long)txu_win, (unsigned long long)txu, primed, pacer_line);
	else
		fprintf(stderr,
		        "reac-health: drift %+.1f ppm | discard %.3f frames/s (%.3f ms/s) | "
		        "ring %u frames (%.2f ms) | late %.2f/s (catchup %.2f/s, dropped %.2f/s, "
		        "worst debt %u slots) | tx_errors %llu | rate-match %s ppm (clamped %u) | "
		        "%s | tx-underruns %llu (%llu in all, primed %llu) | pacer %s\n",
		        h->drift_ppm, h->discard_fps, h->discard_ms_per_s,
		        h->ring_frames, h->ring_ms, h->late_wakes_ps,
		        h->slots_catchup_ps, h->slots_dropped_ps, h->slot_debt_max,
		        (unsigned long long)h->tx_errors, rmatch, rm_clamped, ptrim_line,
		        (unsigned long long)txu_win, (unsigned long long)txu, primed, pacer_line);
	/* A FILLER IN AUDIO IS NEVER SILENT HERE AGAIN. The counter on the wire is unbroken
	 * across one, so nothing downstream of us can see it; this line is where it shows. */
	if (txu_win)
		fprintf(stderr,
		        "reac-pw: TX ring ran dry %llu time(s) in the last %.1f s with audio linked: "
		        "%llu silent filler frame(s), %llu samples per channel replaced by silence "
		        "under an unbroken counter (reac.health.tx-underruns)\n",
		        (unsigned long long)txu_win, h->window_s, (unsigned long long)txu_win,
		        (unsigned long long)txu_win * REAC_SAMPLES_PER_PKT);
}

/* MAIN LOOP: advertise the node's graph->wire delay as SPA_PARAM_ProcessLatency
 * so PipeWire's latency algorithm folds it into the graph latency (the default
 * pw_filter latency handling applies a node ProcessLatency — we do NOT set
 * PW_FILTER_FLAG_CUSTOM_LATENCY). The instantaneous ring depth sawtooths with the
 * producer bursts, so reporting it raw churns the graph every poll; instead feed
 * the drain-observed depth through the reac_lat EMA smoother, which yields a
 * STABLE contract latency and re-advertises only on a material sustained step
 * (see reac_lat.h). reac_frame_ring_readable is a 2-atomic load, safe on the
 * non-RT path. Returns immediately (no update_params) when the value is stable. */
static void sink_publish_latency(struct reac_sink_node *n)
{
	if (!n->stream)
		return;

	uint32_t depth = n->pacer_open ? reac_frame_ring_readable(&n->pacer.ring) : 0;
	int64_t lat_ns;
	if (!reac_lat_poll(&n->lat, depth, n->sample_rate, &lat_ns))
		return;   /* smoothed latency unchanged: no re-advertise, no churn */

	uint32_t lat_samples = n->sample_rate > 0
		? (uint32_t)((double)lat_ns * (double)n->sample_rate / 1e9 + 0.5)
		: 0;
	struct spa_process_latency_info pl = {
		.quantum = 0.0f,
		.rate = (int32_t)lat_samples,   /* samples at the node (wire) rate */
		.ns = lat_ns,
	};
	uint8_t buf[512];
	struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof buf);
	const struct spa_pod *param =
		spa_process_latency_build(&b, SPA_PARAM_ProcessLatency, &pl);
	pw_stream_update_params(n->stream, &param, 1);
}

/* MAIN LOOP (non-RT): drain the pacer's FSM event ring to stderr, then
 * re-stamp the link-state node properties from the same non-RT cadence. The
 * pacer thread is SCHED_FIFO and must not touch stdio (or PipeWire API); it
 * logs into a lock-free ring and this 200 ms timer formats it — so a live
 * power-cycle prints the complete establishment transcript (presence edges,
 * JOIN hex dumps, transitions) AND keeps reac.link-state live. */
/* BOX CLOCK REFERENCE (#75). MAIN LOOP only — no RT path touched.
 *
 * The measurement already exists: reac_rx is the rate authority and tracks the
 * box's byte-14/15 counter slope against CLOCK_MONOTONIC, publishing a filtered
 * ppm error. We publish that as a candidate reference rather than adding a second
 * estimator.
 *
 * IT IS THE LAST REFERENCE, AND A BOX NEVER SETS THE CLOCK. A PHC or a sound card that
 * drives the graph comes before it. The box is slaved to US: it recovers its word clock
 * from our cadence, so its counter slope measured against the host clock is exactly our
 * own applied correction handed back. The loop's residual is identically zero, it parks
 * where it is, and the cadence cannot run away (pinned in libreac's test_reac_pacer_clock).
 *
 * Present only once the master is ESTABLISHED with a box AND reac_rx has actually
 * closed a slope window — ppm_error_milli reads 0 both before the first estimate
 * and when the slope is genuinely zero, and steering off the former would be
 * mistaking "no information" for "the reference agrees with us". */
static void sink_publish_box_clock(struct reac_sink_node *n)
{
	if (!n->pacer.clock_follow || !n->rate_src)
		return;
	uint32_t seq = atomic_load_explicit(&n->rate_src->ppm_seq, memory_order_acquire);
	int established = atomic_load_explicit(&n->pacer.fsm_state,
	                                       memory_order_relaxed) == REAC_M_ESTABLISHED;
	if (!established || seq == 0 || seq == n->box_ppm_seq) {
		/* Not established, no estimate yet, or no NEW estimate since the last
		 * poll. Withdraw rather than re-vouch for a stale number; the pacer's
		 * staleness ageing would catch a silent publisher anyway, this is just the
		 * earlier and more explicit half of the same honesty. */
		if (!established || seq == 0)
			reac_pacer_clock_publish(&n->pacer, REAC_CLOCK_SRC_BOX, 0, 0, NULL,
			                         REAC_CLOCK_Q_UNGRADED, 0);
		return;
	}
	n->box_ppm_seq = seq;
	const struct reac_box_model *bm = sink_box_row(n);
	const char *label = bm ? bm->display : "box";
	/* A stagebox is a stagebox: the name heuristic has nothing to say about one
	 * (it grades UNGRADED, as intended), but the operator CAN designate a box
	 * that is itself the segment's clock master — the case the issue calls a
	 * first-class alternative to the RME. Measurement never promotes this tier;
	 * see the closed-loop asymmetry in reac_clock.h. */
	reac_pacer_clock_publish(&n->pacer, REAC_CLOCK_SRC_BOX, 1,
	                         atomic_load_explicit(&n->rate_src->ppm_error_milli,
	                                              memory_order_relaxed),
	                         label, reac_clock_grade_name(label, n->clock_ref),
	                         reac_pacer_mono_ns());
}

/* Carrier changed on our own segment. Both edges drive the SAME internal re-establish
 * (reac_pacer_request_reestablish -> reac_pacer_apply_rate), because both leave the master
 * holding a peer it no longer has: on DOWN the box is gone whatever the badge says, and on
 * UP the box is about to announce itself and must arrive into a clean establishment rather
 * than into a grant sweep sized for the box that left.
 *
 * BEFORE #95 NEITHER EDGE PRODUCED ANYTHING AT ALL. `ip link set <nic> down; sleep 3; ip
 * link set <nic> up` logged nothing on either a USB AX88179 or a PCIe r8169, the FSM stayed
 * ESTABLISHED across it, and a box that had gone quiet needed a daemon restart — so the
 * console was told a segment was healthy for hardware that was not there. */
static void on_link_io(void *data, int fd, uint32_t mask)
{
	(void)fd;
	struct reac_sink_node *n = data;
	if (!reac_io_ready(mask))
		return;
	enum reac_link_edge e = reac_linkmon_drain(&n->linkmon);
	if (e == REAC_LINK_EDGE_NONE)
		return;
	const char *ifname = n->linkmon.ifname;
	if (e == REAC_LINK_EDGE_UP) {
		fprintf(stderr, "reac-master: LINK-UP on %s — re-establishing. A box leaves "
		        "BOOT only on its own PHY link-up, so this is the instant it enrols; "
		        "the FSM restarts at IDLE so its announce meets a clean master.\n",
		        ifname);
		reac_pacer_request_reestablish(&n->pacer, REAC_PEV_CAUSE_LINK_UP);
	} else {
		fprintf(stderr, "reac-master: LINK-DOWN on %s — the peer is gone whatever the "
		        "last badge said. Dropping to PROBING; the cable is out at OUR end, so "
		        "nothing resolves until it returns.\n", ifname);
		reac_pacer_request_reestablish(&n->pacer, REAC_PEV_CAUSE_LINK_DOWN);
	}
}

static void on_log_timer(void *data, uint64_t expirations)
{
	(void)expirations;
	struct reac_sink_node *n = data;
	/* THE RX FOLLOWS THE DECLARED BOX. The upstream gate latches the first
	 * box-shaped source it sees and had no way back out, so after a hot swap it
	 * kept decoding the departed box's MAC: every frame from the new box failed
	 * the compare, frames_ok stopped advancing, and reac-capture published
	 * silence while the wire carried a live microphone (rig 2026-08-21, S-1608
	 * out / S-0808 in — the box synced, the graph was patched, and MAIN measured
	 * digital silence). Box identity belongs to the MASTER; the gate mirrors it
	 * rather than keeping a second, older opinion. Idempotent, so it costs a
	 * compare per tick once they agree. */
	/* Idempotent backstop only. The reset that MATTERS happens in
	 * note_transition, the instant the session changes; this catches a receiver
	 * attached after a transition and costs one compare once they agree. */
	if (n->rate_src && reac_master_has_box(&n->pacer.master))
		reac_rx_peer_reset(n->rate_src, n->pacer.master.box_mac,
		                   n->pacer.master.session_seq);
	reac_graph_driver_poll(&n->gdrv, n->stream);   /* name an unnamed driver (#159) */
	sink_publish_box_clock(n);     /* before the drain, so a change prints now */
	(void)reac_qdisc_follow_clock(&n->qdisc, &n->pacer);
	reac_pacer_log_drain(&n->pacer, stderr);
	sink_door_follow(n);           /* before the publishers: a new door starts blank */
	sink_publish_link_props(n);
	sink_publish_rate_props(n);
	sink_publish_role_props(n);
	sink_publish_headamp_props(n);
	sink_publish_disco_props(n);   /* strictly AFTER the drain: it builds pacer.disco */
	sink_publish_latency(n);
	sink_publish_health(n);
	sink_publish_bad_buffers(n);
	sink_publish_dropped_frames(n);
}

/* Build the node DESCRIPTION for `channels` outputs labelled `label` (NULL/"" ->
 * the role-default text). Single formatter used at (re)build AND relabel. */
static void sink_build_desc(char *desc, size_t sz, const char *label, int channels)
{
	if (label && *label)
		snprintf(desc, sz, "%s — %d ch (REAC box outputs)", label, channels);
	else
		snprintf(desc, sz, "REAC %dch playback (downstream master TX)", channels);
}

/* Build (or rebuild) the reac-playback pw_filter at n->channels INPUT ports
 * labelled `label`, connect it, and stamp the live badge props onto the fresh
 * node. THE PACER IS NOT TOUCHED — this manages only the graph filter, so a resize
 * never disturbs the running master/recognizer. On a rebuild the caller has already
 * destroyed the old filter and nulled n->ports; the badge-prop shadows are reset to
 * the create-time seeds here and immediately re-published from the pacer snapshot,
 * so a rebuilt node shows the live link-state/box-model/discovery/latency at once
 * (not only after the next 200 ms poll). Returns 0, or -1 (n->filter left NULL). */
static int sink_open_filter(struct reac_sink_node *n, const char *label)
{
	char rate_str[16];
	snprintf(rate_str, sizeof rate_str, "1/%d", n->sample_rate);

	char nodename[64];
	if (n->inst && *n->inst)
		snprintf(nodename, sizeof nodename, "reac-playback.%s", n->inst);
	else
		snprintf(nodename, sizeof nodename, "reac-playback");

	snprintf(n->label, sizeof n->label, "%s", label ? label : "");
	char desc[128];
	sink_build_desc(desc, sizeof desc, n->label[0] ? n->label : NULL, n->channels);

	/* NO HEAD-AMP CAPABILITIES ON A BOX-MASTER SEGMENT (0.5.6, DESIGN.md). 0.5.5
	 * published channels=8/base=0 for a joined box master from the model row. The
	 * console's write then reached the node and the real S-0808's preamp did not move
	 * — floor -91.4 dBFS at gain 32, 52 and 32 again, against +18.9 dB on an enrolled
	 * S-1608 by the same path — and the ground-truth capture says why: on a wire a box
	 * masters there is NO head-amp record in either direction, ever. Publishing a
	 * capability the wire cannot carry is a control an operator can move and a box that
	 * never hears it. So these stay at the master role's empties unless a box is
	 * enrolled WITH US. */
	char ha_seed_channels[16] = "0";
	char ha_seed_base[16] = REAC_BOX_SOURCE_NONE;

	/* The head-amp door's read side, correct from the node's first instant rather
	 * than from the first 200 ms tick — a box-master node has no log timer at all
	 * (reac_sink_node_new returns before starting one), so for that role these
	 * seeds are the whole of the answer and `box-master` has to be right here.
	 * The travel is published rather than compiled into a client: a model with a
	 * different range then needs no new client (spec §4 ruling 1). */
	char ha_sens_max[8];
	snprintf(ha_sens_max, sizeof ha_sens_max, "%d", REAC_HEADAMP_SENS_MAX);
	enum reac_headamp_refuse ha_seed_cap = sink_headamp_capability(n);
	char ha_seed_asserted[REAC_HEADAMP_ASSERTED_MAX];
	struct reac_headamp_cells ha_seed_cells;
	reac_headamp_bank_cells(&n->ha_asserted, n->ha_box, &ha_seed_cells);
	reac_headamp_carry_hide(&n->ha_carry, n->ha_box, &ha_seed_cells);
	reac_headamp_asserted_render(&ha_seed_cells, ha_seed_asserted,
	                             sizeof ha_seed_asserted);


	n->stream = pw_stream_new_simple(
		n->loop,
		"reac:playback",
		pw_properties_new(
			PW_KEY_MEDIA_TYPE, "Audio",
			PW_KEY_MEDIA_CATEGORY, "Playback", /* a sink consumes audio */
			PW_KEY_MEDIA_CLASS, "Audio/Sink",  /* shows up as an output device */
			PW_KEY_NODE_NAME, nodename,
			PW_KEY_NODE_DESCRIPTION, desc,
			/* THE SEGMENT'S IDENTITY (reac_segment_ident.h). This node is the
			 * master role's door — it accepts reac.cfg.rate / reac.cfg.role and
			 * publishes the answer — so it is the node that names the segment.
			 * A console keys its row on this value instead of parsing the node
			 * name, which is what makes the same segment addressable when the
			 * role swaps and the reac-capture node carries the key instead. */
			REAC_PROP_SEGMENT, reac_segment_name(n->seg_inst),
			/* NO node.rate: on a filter that was a REQUEST for the graph to run at
			 * the REAC rate, which an RME-driven graph refuses. The rate that matters
			 * is the one in our FORMAT, which the adapter resamples from. */
			/* NO SESSION MANAGER PUTS AN OLD VOLUME BACK: these are the outputs of a
			 * stage box, they start at unity. */
			"state.restore-props", "false",
			/* Correct-at-(re)build badge props: seeded to the "probing/
			 * none/0x0" baseline and immediately re-stamped from the pacer below.
			 * Kept live by sink_publish_link_props on the 200 ms log-timer. */
			REAC_PROP_LINK_STATE, reac_link_state_name(REAC_LINK_PROBING),
			REAC_PROP_BOX_MODEL, "none",
			REAC_PROP_BOX_WIDTH, "0x0",
			REAC_PROP_BOX_SOURCE, REAC_BOX_SOURCE_NONE,
			REAC_PROP_BOX_MAC, REAC_BOX_MAC_NONE,
			REAC_PROP_HEADAMP_BASE, ha_seed_base,
			/* Head-amp CAPABILITIES, published on THIS node because it
			 * is the one that consumes the reac.headamp.<ch>.<param> control keys
			 * (on_param_changed -> reac_headamp_prop_parse), so a consumer sees the
			 * box's preamp shape and drives it on ONE node. `channels` seeds "0" and
			 * is bumped to the model's input width by sink_publish_link_props on
			 * recognition; `caps` is the constant phantom/pad/sens trio. */
			REAC_PROP_HEADAMP_CHANNELS, ha_seed_channels,
			REAC_PROP_HEADAMP_CAPS, REAC_HEADAMP_CAPS_DEFAULT,
			/* The head-amp READ side (2026-09-14-headamp-as-node-params §3a):
			 * the travel, what this daemon is asserting, and whether a write can
			 * reach the wire at all. Kept live by sink_publish_headamp_props. */
			REAC_PROP_HEADAMP_SENS_MAX, ha_sens_max,
			REAC_PROP_HEADAMP_ASSERTED, ha_seed_asserted,
			REAC_PROP_HEADAMP_STATE,
				ha_seed_cap == REAC_HEADAMP_REFUSE_NONE
					? REAC_HEADAMP_STATE_APPLIED
					: REAC_HEADAMP_STATE_UNAVAILABLE,
			REAC_PROP_HEADAMP_REFUSED, reac_headamp_refuse_code(ha_seed_cap),
			/* Correct-at-(re)build discovery: from this node's t=0 we are
			 * listening on this NIC; seq "0"/"[]" is re-stamped from the pacer's disco
			 * table below. Kept live by sink_publish_disco_props on the log-timer. */
			REAC_PROP_DISCO_SCOPE, n->disco_ifname ? n->disco_ifname : "",
			REAC_PROP_DISCO_STATE, REAC_DISCO_STATE_LISTENING,
			REAC_PROP_DISCO_SEQ, "0",
			REAC_PROP_DISCO_DEVICES, "[]",
			NULL),
		&stream_events, n);
	if (!n->stream)
		return -1;

	/* Shadows to the seeds just published; then re-publish from the live pacer state
	 * so a (re)built node converges within this call rather than after a 200 ms poll.
	 * link_drops_seen tracks the CURRENT cumulative drops so the rebuild does not
	 * flash a spurious "dropped" overlay. */
	sink_door_shadows_reset(n);
	n->link_drops_seen = 0;
	for (int i = 0; i < 8; i++)
		n->link_drops_seen += atomic_load_explicit(&n->pacer.drops[i],
		                                            memory_order_relaxed);
	reac_lat_init(&n->lat);

	/* ONE format, not one port per channel — the adapter builds the ports from it.
	 * F32 PLANAR keeps the stage's layout; AUX0..AUXN marks each box output as a
	 * DISCRETE mono send so no graph tool pairs them as stereo. The rate is THE REAC
	 * PACE, and PipeWire resamples the graph's pace into it: that is the whole point
	 * of being an adapter, and it is what removes the ring-trim discards. Built by
	 * reac_sink_format_build so a later renegotiation (sink_publish_rate_props,
	 * #4.3) shares this exact shape rather than a second hand-copied one. */
	uint8_t fbuf[1024];
	struct spa_pod_builder fb = SPA_POD_BUILDER_INIT(fbuf, sizeof fbuf);

	/* Advertise the volume/mute PropInfo + the current (persisted) Props at connect,
	 * so a controller sees the controls the moment the node appears and standard
	 * volume tools drive the box outputs (the raw filter has no audioadapter, so
	 * without this wpctl/desktop volume would be silently ignored). */
	uint8_t pbuf[2048];
	struct spa_pod_builder pb = SPA_POD_BUILDER_INIT(pbuf, sizeof pbuf);
	const struct spa_pod *cparams[5];
	uint32_t ncp = sink_build_params(n, &pb, cparams);

	const struct spa_pod *sparams[8];
	uint32_t nsp = 0;
	sparams[nsp++] = reac_sink_format_build(&fb, n->channels, n->sample_rate);
	for (uint32_t i = 0; i < ncp && nsp < 8; i++)
		sparams[nsp++] = cparams[i];
	if (pw_stream_connect(n->stream, PW_DIRECTION_INPUT, PW_ID_ANY,
	                      PW_STREAM_FLAG_MAP_BUFFERS | PW_STREAM_FLAG_RT_PROCESS,
	                      sparams, nsp) < 0) {
		reac_graph_driver_reset(&n->gdrv);
		pw_stream_destroy(n->stream);
		n->stream = NULL;
		return -1;
	}
	sink_tell_adapter(n);

	/* reac-playback IS THE DOOR AGAIN. A reac-capture that carried it while this node
	 * was missing (a box with no outputs never gets here; a playback node that failed
	 * to build or was rebuilt by the recovery ladder does) is unbound, and its door
	 * keys go with it. */
	if (n->peer_src && *n->peer_src && reac_source_node_door_bound(*n->peer_src))
		reac_source_node_set_door(*n->peer_src, NULL, NULL);

	/* Stamp the live badges + graph->wire latency onto the fresh node now (the
	 * shadows above were reset to the seeds, so these publish the current pacer
	 * state immediately). */
	sink_publish_link_props(n);
	sink_publish_rate_props(n);
	sink_publish_role_props(n);
	sink_publish_headamp_props(n);
	sink_publish_disco_props(n);
	sink_publish_latency(n);
	return 0;
}

/* main's rate-reopen poll reads and CLEARS the pending accepted rate here; nonzero
 * means "re-open this segment at this Hz". Atomic-exchange so a second poll before
 * the re-open completes cannot act on it twice. */
/* Cycles on_process skipped for a stream buffer it could not trust (reac_rt_planes.h).
 * Any thread; the RT thread only ever increments it. */
uint32_t reac_sink_node_bad_buffers(const struct reac_sink_node *n)
{
	return n ? atomic_load_explicit(&n->rt_bad_buffers, memory_order_relaxed) : 0;
}

/* Frames the RT callback staged and the downstream ring refused. Any thread; the RT
 * thread only ever increments it. */
uint32_t reac_sink_node_dropped_frames(const struct reac_sink_node *n)
{
	return n ? atomic_load_explicit(&n->rt_dropped_frames, memory_order_relaxed) : 0;
}

int reac_sink_node_take_reopen_rate(struct reac_sink_node *n)
{
	return n ? atomic_exchange_explicit(&n->reopen_rate, 0, memory_order_relaxed) : 0;
}

/* Take (read+clear) the pending accepted reac.cfg.role for a clean listener re-open in
 * the other engine (master<->slave). Returns the reac_role, or -1 if none pending. */
int reac_sink_node_take_reopen_role(struct reac_sink_node *n)
{
	int r = n ? atomic_exchange_explicit(&n->reopen_role, 0, memory_order_relaxed) : 0;
	return r ? r - 1 : -1;
}

void reac_sink_node_set_role_swap(struct reac_sink_node *n, struct reac_role_swap *swap)
{
	if (n)
		n->role_swap = swap;
}

struct reac_sink_node *reac_sink_node_new(struct pw_loop *loop,
                                          struct reac_ring *tx_ring,
                                          const struct reac_sink_cfg *cfg)
{
	(void)tx_ring; /* the pacer owns its own frame ring (reac_pacer.ring) */

	struct reac_sink_node *n = calloc(1, sizeof *n);
	if (!n)
		return NULL;
	reac_graph_driver_init(&n->gdrv, "reac-playback");
	n->loop = loop;
	n->inst = cfg->inst;          /* used by every filter build; a box may rename it */
	n->seg_inst = cfg->inst;      /* stable for the process: the segment never moves */
	n->disco_ifname = cfg->ifname;
	n->upstream_ring = cfg->upstream_ring;
	n->upstream_quantum = cfg->upstream_quantum;
	n->channels = 0;              /* no graph filter yet — DEFERRED to reac_sink_node_ensure */
	n->sample_rate = cfg->sample_rate;
	snprintf(n->label, sizeof n->label, "%s", cfg->label ? cfg->label : "");

	/* Output gain starts at UNITY (calloc would leave it 0 == fully muted). The
	 * ramp step is one REAC_GAIN_RAMP_MS worth of samples at the wire rate; a
	 * safe fallback keeps it positive if the rate is somehow unset. Persisted across
	 * a filter rebuild (indexed by channel, so a resize keeps each channel's gain). */
	float ramp_samples = REAC_GAIN_RAMP_MS * (float)n->sample_rate / 1000.0f;
	n->ramp_step = ramp_samples > 1.0f ? 1.0f / ramp_samples : 1.0f;
	n->muted = false;
	for (int c = 0; c < REAC_MAX_CHANNELS; c++) {
		n->chan_vol[c] = 1.0f;
		n->chan_cur[c] = 1.0f;
		atomic_init(&n->chan_target[c], 1.0f);
	}
	atomic_init(&n->rate_reconnecting, 0);

	/* reac.cfg.role's standing answer: nothing has been asserted yet, so the
	 * fact is simply "applied" (we are already what we are) with no refusal.
	 * *_last is seeded to values the real answer can never equal (calloc left
	 * role_state_last NULL, which no REAC_ROLE_STATE_* string pointer is, and
	 * -1 is not a valid enum reac_role_refuse) so sink_publish_role_props's
	 * first call always publishes rather than reading a coincidental match. */
	n->role_state = REAC_CFG_ROLE_STATE_APPLIED;
	n->role_refused = REAC_ROLE_REFUSE_NONE;
	n->role_refused_last = (enum reac_role_refuse)-1;

	/* Our master src MAC. The caller (main.c master path) supplies the impersonated
	 * desk's MAC; absent that, derive the Roland-OUI + this-NIC's-host-part default
	 * from the one helper (reac_mac.h) rather than a scattered hard-coded host part. */
	if (cfg->src_mac)
		memcpy(n->src, cfg->src_mac, 6);
	else
		reac_mac_default_src(cfg->ifname, n->src);

	/* The pacer is the master + the cadence clock + the box RECOGNIZER. fps = rate/12
	 * (downstream is 12 samples/frame at every rate). It opens the AF_PACKET TX socket
	 * and, once started, probes + establishes + identifies the box on the wire — all
	 * INDEPENDENT of the graph filter, so recognition works before any node exists. */
	struct reac_pacer_cfg pcfg = {
		.ifname = cfg->ifname,
		.fps = n->sample_rate / REAC_SAMPLES_PER_PKT,
		.prio = 0,        /* default 79 */
		.cpu = -1,        /* no pin by default (set on a dedicated rig host) */
		.src_mac = n->src,
		/* The master's OWN identity, and NO BOX (2026-08-05). The box comes from
		 * the wire; pace_code here is the --mixer profile's default pace
		 * code (default m200, 48 kHz) — the pacer overwrites it from --rate
		 * before it reaches the wire. This line used to read
		 * REAC_CONSOLE_CFG_S1608, whose in_channels=16 was the real origin of
		 * every head-amp slot address until a box was recognized — a hard-coded
		 * box, reachable from no flag and visible in no log. */
		.console = REAC_CONSOLE_CFG_IDLE,
	};
	pcfg.console.pace_code = cfg->pace_code;
	pcfg.headamps = cfg->headamps;        /* master head-amp values (may be NULL) */
	pcfg.clock_follow = cfg->clock_follow;   /* #75; 0 = free-run exactly as before */
	pcfg.rate_asserted = cfg->rate_asserted; /* the source label starts truthful */
	pcfg.catchup_max_slots = cfg->catchup_max_slots;  /* 0 = the measured default */
	n->rate_match_off = cfg->rate_match_off != 0;
	n->pace_trim_off = cfg->pace_trim_off != 0;
	if (cfg->clock_ref) {                    /* #77; "" = designate nothing */
		strncpy(n->clock_ref, cfg->clock_ref, sizeof n->clock_ref - 1);
		n->clock_ref[sizeof n->clock_ref - 1] = '\0';
	}
	/* NO PACER ON THE SLAVE'S SIDE OF THE WIRE (0.5.6). reac_slave owns the socket,
	 * the cadence and the establishment there; a pacer here would be a second sender
	 * on one segment, which is the fault the seglock exists to make impossible. The
	 * node is then purely a graph door: ports, gain staging, identity, and a ring. */
	if (n->upstream_ring) {
		fprintf(stderr, "reac-pw: reac-playback (upstream carrier) — no pacer, no "
		        "socket: the slave engine puts these channels on the wire\n");
		/* NO PACER MEANS NO LAUNCH TIMES, WHICH MEANS A LEFTOVER ETF QDISC HERE
		 * EATS THE SLAVE'S UPSTREAM TOO. The backend is a master-role choice, but
		 * the hazard is the qdisc's and it does not care which role is sending:
		 * skip_sock_check drops every unstamped frame. Same sweep as the thread
		 * backend's, on the device this role binds. */
		(void)reac_qdisc_arm(&n->qdisc, cfg->ifname, 0);
		return n;
	}
	/* THE QDISC, BEFORE THE PACER — because the pacer's ETF arming REFUSES when the
	 * device carries no etf qdisc, and because the backend and the qdisc are one
	 * setting whose app owns it (reac_qdisc.h). The daemon resolves the backend
	 * itself here for exactly that reason: it has to know what to install before
	 * the pacer opens, and reac_pacer_open then reads the same knob through the
	 * same layers and gets the same answer.
	 *
	 * A failure here is logged with its errno and stepped over: the pacer probes
	 * the device for itself, and an ETF DEFAULT that finds no qdisc falls back to
	 * the thread backend and publishes the refusal. Refusing to carry audio because
	 * a kernel has no sch_etf would be a worse answer than a looser cadence. */
	int want_etf = 0;
	{
		enum reac_conf_layer qlay = REAC_CONF_NONE;
		int qunderstood = 1;
		enum reac_pacer_backend want =
			reac_pacer_backend_resolve(cfg->ifname, NULL, &qlay, &qunderstood);
		want_etf = want == REAC_PACER_BACKEND_ETF;
		/* ITS VERDICT IS THE RECORD. The errno was said inside; what the fallback
		 * below needs to know — did THIS daemon install an etf here? — is
		 * n->qdisc.installed, which only a confirmed install sets (reac_qdisc.h). */
		(void)reac_qdisc_arm(&n->qdisc, cfg->ifname, want_etf);

		/* THE CATCH-UP BUDGET IS MEASURED AGAINST A REFERENCE THE BACKEND MOVED.
		 * libreac's default is 1000 us of measured worst wake tail, which is the
		 * right budget for the thread backend, where an overslept slot is an
		 * egress instant already gone. Under ETF the thread sleeps to
		 * `launch - lead` and every microsecond of lateness up to lead-minus-delta
		 * still hands the qdisc a launch time in the future — nothing is lost, and
		 * the debt is repayable BY CONSTRUCTION. Running the thread's budget there
		 * re-bases the launch grid for hiccups the lead was bought to absorb: in
		 * the namespace run a worst debt of 10 slots (1250 us) against a 2500 us
		 * lead booked a grid re-base and counted the slots as abandoned.
		 *
		 * So the ETF budget is the LEAD, less the qdisc's delta, in slots. An
		 * operator who set REACPW_CATCHUP_MAX_SLOTS keeps what they set — this
		 * resolves only the 0 that means "the default". */
		if (want == REAC_PACER_BACKEND_ETF) {
			enum reac_conf_layer llay = REAC_CONF_NONE;
			int lunderstood = 1;
			n->etf_lead_us = reac_pacer_lead_us_resolve(cfg->ifname, NULL,
			                                            &llay, &lunderstood);
			if (pcfg.catchup_max_slots == 0) {
				pcfg.catchup_max_slots =
					reac_qdisc_etf_catchup_slots(n->etf_lead_us, pcfg.fps);
				fprintf(stderr, "reac-qdisc: ETF catch-up budget is the LEAD, "
				        "not the thread's wake tail — %d slots from a %u us "
				        "lead less the %u us qdisc delta at %d fps\n",
				        pcfg.catchup_max_slots, n->etf_lead_us,
				        REAC_ETF_QDISC_DELTA_NS / 1000u, pcfg.fps);
			}
		}
	}

	if (reac_pacer_open(&n->pacer, &pcfg) != 0) {
		pw_log_warn("reac:playback — cannot open AF_PACKET TX on '%s' "
		            "(needs CAP_NET_RAW + a valid interface); sink not created",
		            cfg->ifname);
		reac_qdisc_release(&n->qdisc);
		free(n);
		return NULL;
	}
	n->pacer_open = 1;

	/* THE QDISC FOLLOWS THE BACKEND THAT ACTUALLY OPENED, NOT THE ONE THAT WAS WANTED.
	 * The arm above installed etf for the default; reac_pacer_open may still REFUSE
	 * ETF (the kernel's TAI offset is 0 on a machine chrony has not disciplined yet —
	 * every cold boot, for the first seconds) and run the thread backend under it.
	 * That is reac_qdisc.h's "thread backend, leftover qdisc", made by our own hand:
	 * skip_sock_check drops every unstamped frame. Desk 2026-09-23 13:43:40, both
	 * masters: tx=0, tx_errors=8000/s, 3.46 M frames refused on enp128s20f0u6 over
	 * seven minutes while the journal counted 145 "COMPLETED" pushes, the wake ladder
	 * spent two PHY edges on a box that had never heard us, and only the operator's
	 * cable replug (a re-serve, a fresh pacer, by then TAI 37) brought the S-0808 back.
	 * So: ETF wanted and not running means the etf qdisc we installed goes again, now
	 * — and reac_qdisc_disarm says what is true of THIS daemon: "just installed" only
	 * when it was (an install refused for want of CAP_NET_ADMIN installed nothing), and
	 * a removal that fails keeps the record so the exit retries it (#109). */
	if (want_etf && reac_pacer_backend(&n->pacer) != REAC_PACER_BACKEND_ETF)
		(void)reac_qdisc_disarm(&n->qdisc, cfg->ifname,
		                        reac_pacer_backend_refusal(&n->pacer));

	/* AND THE READBACK STARTS WHERE THE SEND TABLE DOES. The CLI/conf table
	 * (--headamp, REAC_HEADAMP) went into the pacer's send table in the open
	 * above, without passing the Props door, so a reac.headamp.asserted built
	 * only from later writes would under-report exactly the cells that are on the
	 * wire from the first establishment — a readback silent about a lit 48 V pin.
	 * Below the early return, so it mirrors only a table that actually has a pacer
	 * to put it on the wire. */
	n->ha_store = cfg->headamp_store;
	if (cfg->headamps)
		n->ha_asserted = *cfg->headamps;


	/* Badge-prop shadows for the (yet-to-exist) filter. Seeded to the baseline so the
	 * first sink_open_filter re-stamps to the live pacer state. */
	n->link_state_last = REAC_LINK_PROBING;
	n->box_model_last = NULL;
	reac_box_rows_init(&n->box_rows);
	n->box_mac_last = 0;
	/* Seeded to answers no real one equals, so the first publish always fires
	 * rather than reading a coincidental match (the role pair's pattern). */
	n->ha_refused_last = (enum reac_headamp_refuse)-1;
	n->ha_state_last = NULL;
	n->ha_asserted_last[0] = '\0';
	n->disco_seq_last = 0;
	n->arb_state_last = -1;
	n->arb_pace_last = -1;
	n->arb_rival_last = -1;
	n->arb_conflict_last = -1;
	n->arb_mac_last = UINT64_MAX;
	n->bad_buffers_last = -1;
	n->dropped_last = -1;
	n->link_drops_seen = 0;
	reac_lat_init(&n->lat);

	/* THE KNOCK'S ANSWER, TO THE MASTER THAT WILL GRANT IT (#40). Single-threaded here:
	 * the pacer is open and its thread is not started, so this is the one moment the
	 * main loop may feed its master. */
	/* THE KNOCK'S TRANSFER IS THIS MASTER'S TRANSFER (#58, reac_knock_credit.h): a box
	 * that answered a whole push is granted on the JOIN it carried, not after a second
	 * push of the same scene. */
	if (cfg->n_knock_answer && cfg->knock_answer && cfg->knock_answer_len && cfg->knock_pushes > 0) {
		reac_knock_credit_transfer(&n->pacer.master);
		fprintf(stderr, "reac-pw: [%s] the knock's %llu whole scene transfer(s) are credited to this "
		        "master: PROBING -> GRANTING is taken on the carried CONFIG as it is ingested, not "
		        "on a push timer of the master's own\n", cfg->ifname, (unsigned long long)cfg->knock_pushes);
	}
	for (int i = 0; i < cfg->n_knock_answer && cfg->knock_answer && cfg->knock_answer_len; i++)
		reac_pacer_rx_ingest(&n->pacer, cfg->knock_answer[i], cfg->knock_answer_len[i]);

	/* Start the SCHED_FIFO pacer thread. The master FSM probes immediately and
	 * unconditionally (a real unlinked M-5000 always hunts) and only GRANTS on
	 * the box's own cold-connect — no presence assumption, no timer advance
	 * (defect #130). The graph node is created later (on recognition), but the
	 * pacer free-runs silent FILLER meanwhile, so establishment is unaffected. */
	/* THE INSTRUMENT OF RECORD, opt-in (libreac docs/ETF-PACING.md): every Nth frame
	 * asks the NIC for its TX hardware stamp. Off unless REACPW_LAUNCH_STAMPS (per
	 * segment through reac_conf's layers) names N; a refusal is said by libreac and
	 * the pacer runs unchanged. Armed before the start: the slot loop reads it
	 * without a lock. */
	if (reac_pacer_backend(&n->pacer) == REAC_PACER_BACKEND_ETF) {
		char v[24];
		if (reac_conf_lookup("REACPW_LAUNCH_STAMPS", cfg->ifname, NULL, v, sizeof v)
		    != REAC_CONF_NONE) {
			unsigned every = 0;
			if (reac_launch_stamps_parse(v, &every)) {
				/* Setup, once, before the pacer thread exists: not the RT path. A refusal
				 * libreac does not say itself (-EINVAL, -EBUSY, -ENOTSUP, -EALREADY,
				 * -ENOMEM) is said here by name. */
				int ar = reac_pacer_launch_stamps_arm(&n->pacer, every);
				const char *why = reac_launch_stamps_refusal(ar);
				if (why)
					fprintf(stderr, "reac-pw: [%s] launch stamps NOT armed: %s (%d)\n",
					        cfg->ifname, why, ar);
			} else
				fprintf(stderr, "reac-pw: [%s] REACPW_LAUNCH_STAMPS='%s' is not a "
				        "frame count in [1, 1000000]: launch stamps stay off\n",
				        cfg->ifname, v);
		}
	}

	if (reac_pacer_start(&n->pacer) != 0) {
		pw_log_warn("reac:playback — cannot start cadence pacer thread");
		reac_pacer_close(&n->pacer);
		reac_qdisc_release(&n->qdisc);
		free(n);
		return NULL;
	}

	/* The FSM/RX log drain: 200 ms period on the main loop we already hold. It also
	 * keeps the badge/discovery/latency props live once a filter exists (it no-ops
	 * on n->filter == NULL, so it is safe before recognition). */
	n->log_timer = pw_loop_add_timer(loop, on_log_timer, n);
	if (n->log_timer) {
		struct timespec first = { 0, 200 * 1000000L };
		struct timespec interval = { 0, 200 * 1000000L };
		pw_loop_update_timer(loop, n->log_timer, &first, &interval, false);
	}

	/* The cable watch (#95). A failure here costs one reaction, not a wire: the master
	 * still probes, still grants, still carries audio — it simply goes back to needing a
	 * restart after a box power-cycle. So it is reported and stepped over, never fatal.
	 * `close=false`: reac_linkmon_close owns the descriptor. */
	if (reac_linkmon_open(&n->linkmon, cfg->ifname) == 0) {
		n->link_src = pw_loop_add_io(loop, reac_linkmon_fd(&n->linkmon),
		                             SPA_IO_IN, false, on_link_io, n);
		if (!n->link_src) {
			reac_linkmon_close(&n->linkmon);
			pw_log_warn("reac:playback — could not watch link state on '%s'; a box "
			            "power-cycle will need a daemon restart", cfg->ifname);
		}
	} else {
		pw_log_warn("reac:playback — no netlink link watch on '%s'; a box power-cycle "
		            "will need a daemon restart", cfg->ifname);
	}

	pw_log_info("reac:playback MASTER engine on '%s' (%d Hz, %d fps pacer) — probing; "
	            "the reac-playback graph node appears sized to the box on recognition",
	            cfg->ifname, n->sample_rate, n->sample_rate / REAC_SAMPLES_PER_PKT);
	return n;
}

void reac_sink_node_publish_box_master(struct reac_sink_node *n,
                                       unsigned width, uint64_t mac48, int enrolled)
{
	if (!n || !n->stream || !n->upstream_ring)
		return;      /* the master role's badge timer owns these keys there */
	struct pw_properties *props = pw_properties_new(NULL, NULL);
	if (!props)
		return;
	reac_box_master_identity_publish(width, mac48, enrolled, sink_prop_set, props);
	pw_stream_update_properties(n->stream, &props->dict);
	pw_properties_free(props);
}

int reac_sink_node_ensure(struct reac_sink_node *n, int channels, const char *label)
{
	if (!n)
		return -1;
	int want = channels > REAC_MAX_CHANNELS ? REAC_MAX_CHANNELS : channels;
	/* ZERO OUTPUTS IS NO reac-playback. A stream built at zero channels is not a
	 * node without ports: the graph's adapter gives it a stereo pair, an Audio/Sink
	 * with two outputs the box does not have (msi, 2026-10-08: an S-4000S-4000,
	 * 40 in / 0 out, under a build that still asked for one). So a zero width takes
	 * the node down, and the segment's door is reac-capture (sink_door_follow).
	 * Every caller gets this, the pinned --box path included.
	 *
	 * Negative is a refusal — a caller's arithmetic error, never a width. */
	if (want < 0)
		return -1;
	if (want == 0) {
		reac_sink_node_unpublish(n);
		return 0;
	}
	char want_label[64];
	snprintf(want_label, sizeof want_label, "%s", label ? label : "");
	if (!reac_node_ensure_needs_rebuild(n->stream != NULL, n->channels, n->label,
	                                    want, want_label))
		return 0;   /* identical box (same width AND label): nothing to do */
	/* Absent, or a box change — either a different width OR a same-out-width swap that
	 * only changes the label (e.g. S-1608 -> S-4000S, both 8 out). Either way REBUILD
	 * the graph filter: pw_filter_update_properties does NOT re-stamp a live node's
	 * node.description / reac.box-model / discovery props to the registry (they stay at
	 * their connect-time values — verified on the rig), so relabelling a connected
	 * filter is not possible; only a fresh filter's CREATION-time props propagate.
	 * sink_open_filter re-stamps all of them. The pacer/recognizer is UNTOUCHED
	 * (pw_filter_destroy quiesces the data thread's process() before it returns, so
	 * n->channels / n->ports are swapped in a clean gap — no RT race), and the
	 * per-channel gain state persists across the rebuild.
	 *
	 * The old stream is EXPLICITLY disconnected before it is destroyed (not left to
	 * pw_stream_destroy's own implicit disconnect) so the server sees a distinct
	 * "this node is going away" request before this function goes on, in this same
	 * call, to queue the replacement's connect — the two requests reach the daemon
	 * over the same connection in the order sent, so the old global's removal is
	 * always processed ahead of the new one's creation. This closes the ordering gap
	 * 2026-08-26-duplicate-reac-node flagged as unverified; a
	 * live pw-dump count is still what proves the graph itself never shows both. */
	if (n->stream) {
		pw_stream_disconnect(n->stream);
		reac_graph_driver_reset(&n->gdrv);
		pw_stream_destroy(n->stream);
		n->stream = NULL;
	}
	n->position = NULL;   /* the old stream's io area dies with it */
	n->channels = want;
	return sink_open_filter(n, label);
}

int reac_sink_node_set_inst(struct reac_sink_node *n, const char *inst)
{
	if (!n || !inst || !*inst || strlen(inst) >= sizeof n->inst_buf)
		return -1;
	snprintf(n->inst_buf, sizeof n->inst_buf, "%s", inst);
	n->inst = n->inst_buf;
	return 0;
}

void reac_sink_node_unpublish(struct reac_sink_node *n)
{
	if (!n || !n->stream)
		return;
	/* THE SAME TEARDOWN THE REBUILD PATH DOES, and for the same reasons: disconnect
	 * EXPLICITLY before destroying, so the server sees a distinct "this node is going
	 * away" ahead of anything else this connection sends; the pacer and the recognizer
	 * are untouched, because the engine keeps driving the wire while no box is on it —
	 * that is how the next one is found. */
	pw_stream_disconnect(n->stream);
	reac_graph_driver_reset(&n->gdrv);
	pw_stream_destroy(n->stream);
	n->stream = NULL;
	n->position = NULL;
	n->channels = 0;
	n->label[0] = '\0';
}

int reac_sink_node_on_graph(const struct reac_sink_node *n, const char **why)
{
	/* THE SAME READING reac_source_node_on_graph TAKES, from the same function
	 * (reac_node_graph.h): the pair died together with the server on 2026-09-23 and
	 * only the capture side was ever asked. A playback node whose server has gone is
	 * not on the graph either, and the rebuild must take it too. */
	return reac_node_on_graph(n ? n->stream : NULL, why);
}

const struct reac_box_model *reac_sink_node_recognized_box(struct reac_sink_node *n)
{
	if (!n)
		return NULL;
	return sink_box_row(n);
}

void reac_sink_node_set_peer_source(struct reac_sink_node *n,
                                    struct reac_source_node **src_slot)
{
	if (n)
		n->peer_src = src_slot;
}

/* RT-path trampoline: the pacer announces a new session, the receiver drops what
 * it learned from the last one. Allocation-free and non-blocking by contract. */
static void sink_on_session(void *ctx, const uint8_t mac[6], unsigned session)
{
	if (mac)
		reac_rx_peer_reset((struct reac_rx *)ctx, mac, session);
	else
		reac_rx_session_end((struct reac_rx *)ctx);   /* the session ended */
}

void reac_sink_node_restamp_peer(struct reac_sink_node *n)
{
	if (!n || !n->peer_src || !*n->peer_src)
		return;
	/* From the SHADOWS, which are what is currently stamped on this sink — so the two
	 * nodes of the segment agree by construction rather than by a second derivation. */
	reac_source_node_publish_link(*n->peer_src, reac_link_state_name(n->link_state_last),
	                              n->box_model_last, n->box_mac_last,
	                              &n->box_identity_last);
}

int reac_sink_node_wake_obs(struct reac_sink_node *n, struct reac_wake_obs *o)
{
	if (!n || !o || !n->pacer_open)
		return 0;
	o->probing = atomic_load_explicit(&n->pacer.fsm_state, memory_order_acquire)
	             == REAC_M_PROBING;
	o->rx_box_frames = atomic_load_explicit(&n->pacer.rx_box_frames,
	                                        memory_order_relaxed);
	/* THE COUNT OF WHOLE TRANSFERS, read plainly and on purpose. It is written by the
	 * pacer thread and it is a public member of a public struct: giving it an atomic
	 * mirror would move every member behind it, which is the 1.1.1 ABI break that put 99
	 * SEGVs on this rig (libreac spec 2026-09-14 §5). A relaxed load of a counter that
	 * only ever grows is all the ladder needs — it compares against 3. */
	o->scene_pushes = __atomic_load_n(&n->pacer.master.scene_complete, __ATOMIC_RELAXED);
	/* CUMULATIVE frames that left the host; the caller turns it into "since the last
	 * observation", because the ladder wants to know whether we are sending NOW. */
	o->tx_frames = atomic_load_explicit(&n->pacer.tx_frames, memory_order_relaxed);
	return 1;
}

int reac_sink_node_past_probing(struct reac_sink_node *n)
{
	if (!n || !n->pacer_open)
		return 0;
	return atomic_load_explicit(&n->pacer.fsm_state, memory_order_acquire)
	       > REAC_M_PROBING;
}

struct reac_pacer *reac_sink_node_pacer(struct reac_sink_node *n)
{
	return n ? &n->pacer : NULL;
}

const struct reac_pace_trim *reac_sink_node_pace_trim(const struct reac_sink_node *n)
{
	return n ? &n->trim : NULL;
}

void reac_sink_node_set_rate_source(struct reac_sink_node *n, struct reac_rx *rx)
{
	if (n) {
		n->rate_src = rx;
		/* Reset the receiver AT the re-establishment, not a tick later. */
		n->pacer.session_ctx = rx;
	}
		n->pacer.on_session  = sink_on_session;
}

void reac_sink_node_destroy(struct reac_sink_node *n)
{
	if (!n)
		return;
	if (n->log_timer)
		pw_loop_destroy_source(n->loop, n->log_timer);
	/* Source first, then the descriptor: the loop must stop polling an fd before it is
	 * closed, or a recycled number is polled as if it were still the netlink socket. */
	if (n->link_src)
		pw_loop_destroy_source(n->loop, n->link_src);
	reac_linkmon_close(&n->linkmon);
	if (n->stream) {
		reac_graph_driver_reset(&n->gdrv);
		pw_stream_destroy(n->stream);   /* stops process() submits first */
	}
	if (n->pacer_open) {
		reac_pacer_stop(&n->pacer);     /* join the RT thread */
		/* Final drain + counters: the shutdown summary of the establishment. */
		reac_pacer_log_drain(&n->pacer, stderr);
		fprintf(stderr,
		        "reac-master: shutdown in %s — tx=%llu err=%llu late=%llu | "
		        "rx_box_frames=%llu rx_box_ctrl=%llu rx_joins=%llu "
		        "grant_attempts=%llu | drops: peer-gone=%llu bye=%llu "
		        "mac-change=%llu grant-timeout=%llu | log-drops=%llu\n",
		        reac_master_state_name(n->pacer.master.state),
		        (unsigned long long)n->pacer.tx_frames,
		        (unsigned long long)n->pacer.tx_errors,
		        (unsigned long long)n->pacer.late_wakes,
		        (unsigned long long)n->pacer.rx_box_frames,
		        (unsigned long long)n->pacer.rx_box_ctrl,
		        (unsigned long long)n->pacer.rx_joins,
		        (unsigned long long)n->pacer.grant_attempts,
		        (unsigned long long)n->pacer.drops[REAC_M_DROP_PEER_GONE],
		        (unsigned long long)n->pacer.drops[REAC_M_DROP_BYE],
		        (unsigned long long)n->pacer.drops[REAC_M_DROP_MAC_CHANGE],
		        (unsigned long long)n->pacer.drops[REAC_M_DROP_GRANT_TIMEOUT],
		        (unsigned long long)n->pacer.ev_drops);
		reac_pacer_close(&n->pacer);    /* close socket + free ring */
	}
	/* AND THE DEVICE GOES BACK AS WE FOUND IT. A qdisc left behind by an exiting
	 * daemon drops every frame the NEXT one sends on the thread backend. */
	reac_qdisc_release(&n->qdisc);
	free(n);
}
