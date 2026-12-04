// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>

#include "reac_source_node.h"
#include <reac/reac_link_state.h>
#include "reac_node_ensure.h"  /* the shared same-box-or-rebuild decision */
#include "reac_rate_match.h"   /* the ring level loop and its resampler ratio */
#include "reac_pace_trim.h"    /* a master holds its rings with its own pace (#160) */
#include "reac_graph_driver.h" /* naming a driver whose clock has no name (#159) */
#include "reac_node_graph.h"   /* the shared is-it-on-the-graph reading */
#include "reac_rt_planes.h"   /* what the RT callback may trust about a buffer */
#include "reac_sink_format.h"  /* the shared Format pod builder + renegotiate decision
                                 * ("one wire, one rate" — see
                                 * reac_sink_format.h's revised SCOPE note) */
#include "reac_role_cfg.h"    /* the `reac.cfg.role` parse + refusal codes */
#include "reac_rate_cfg.h"    /* REAC_PROP_RATE — the wire pace this segment locked to */
#include <reac/transport/reac_segment_ident.h> /* the segment identity + the slave answer set */
#include <reac/transport/reac_role_swap.h>   /* the swap's lifecycle answer (arbitration §8) */

#include <reac/reac.h>
#include <spa/param/param.h>   /* SPA_PARAM_Props — the role write door */
#include <spa/param/latency-utils.h>
#include <spa/pod/builder.h>
#include <spa/node/io.h>   /* struct spa_io_rate_match + SPA_IO_RateMatch */
#include <reac/transport/reac_pacer.h>   /* the segment's clock discipline: the graph-clock door */
#include <reac/transport/reac_conf.h>    /* REAC_DEBUG: layered, so it can be set in reac-pw.env too */
#include <reac/reac_clock.h>   /* reac_clock_name_is_hardware, for the REAC_DEBUG line */

#include <pipewire/pipewire.h>
#include <pipewire/stream.h>

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>
#include <stdio.h>
#include "reac_facts_pw.h"   /* the protocol's numbers, from their one declaration */

/* The largest quantum we ever expect from the graph. The scratch buffer (used
 * to swallow reads for unlinked ports) is sized to this; if the graph ever asks
 * for more, on_process clamps the read to it so we never write past it. */
#define REAC_MAX_QUANTUM 8192

/* THIS NODE IS AN ADAPTER, NOT A RAW FILTER (2026-08-21). A pw_filter's ports are
 * raw DSP ports at the GRAPH rate with no audioconvert in the path, so a filter
 * could only ever run at the graph's pace — `node.rate` was a REQUEST for the graph
 * to switch, which an RME-driven 96 kHz graph refuses. The REAC pace and the rig
 * pace are independent (2026-08-21-reac-adapter-pace-and-port-contract), so this is a
 * pw_stream: it declares the REAC rate in its FORMAT and
 * PipeWire's own resampler bridges the two. Conversion happens here, in the adapter,
 * and nowhere else — the console is never asked to change pace for a box.
 *
 * The stream is F32 PLANAR with AUX0.. positions, which is the same planar layout
 * the ring hands back, so the RT path still writes straight into the buffer planes. */
struct reac_source_node {
	struct pw_stream *stream;
	struct spa_hook listener;
	struct reac_ring *ring;
	struct reac_rx *rx;
	int sample_rate;
	int channels;
	char label[64];   /* effective box label on node.description, "" = none (mirrors
	                   * reac_sink_node's own n->label — the ensure() identity check
	                   * needs it to tell a width-preserving relabel from a no-op) */
	int badge_stamped;   /* publish_link has reached this node since it was built */
	int debug;   /* REAC_DEBUG env: emit per-second ring read peak/fill telemetry */
	char nodename[80];              /* what this node is called, for its own messages */
	/* The graph-clock reference, published from the RT callback into the segment's
	 * pacer. See reac_source_node_cfg's own comment for why this node has it too.
	 * A fixed buffer, copied at construction (mirrors reac_sink_node.c's own
	 * n->clock_ref[64]): the caller's string is REACPW_CLOCK_REF resolved through
	 * reac_knobs_resolve, whose storage does not outlive that one call, and this
	 * node outlives it (2026-09-17 — the copy that removed the last env-only
	 * knob exception, reac-pw's 2026-09-17-knobs-codes-and-test-ratchets §6). */
	struct reac_pacer *pacer;
	char clock_ref[64];
	struct spa_io_position *position;   /* SPA_IO_Position area; NULL until configured */
	char graph_clock[64];               /* last driver clock name seen (REAC_DEBUG line) */
	uint32_t graph_clock_id;            /* and its driver's node id; SPA_ID_INVALID = none */
	/* An unnamed driver, identified by its node (reac_graph_driver.h, #159). */
	struct reac_graph_driver gdrv;
	char gdrv_name[64];                 /* RT scratch for the composed name */
	/* One diagnostic line, composed by the RT callback and printed by the main loop.
	 * The flag is the whole handshake: RT writes the buffer only while it is 0 and then
	 * sets it; main reads only while it is 1 and then clears it. */
	_Atomic int log_pending;
	/* Cycles on_process skipped because the stream buffer was not what it needs
	 * (reac_rt_planes.h). RT increments, main reads (reac_source_node_bad_buffers). */
	_Atomic uint32_t rt_bad_buffers;
	int64_t bad_buffers_last;       /* what the node last showed; -1 = nothing yet */
	char log_line[160];
	float scratch[REAC_MAX_QUANTUM]; /* sink for absent planes; never read back */

	/* Set around source_reconnect_rate's pw_stream_disconnect/connect pair —
	 * the same belt-and-braces pattern as reac_sink_node.c's rate_reconnecting
	 * (see that field's comment for the full reasoning: on_process is not
	 * invoked by PipeWire on a disconnected stream, so this is a second, cheap
	 * line of defense on top of that guarantee, not the mechanism that makes
	 * a skipped cycle safe). MAIN-LOOP-only write; on_process (RT) reads it as
	 * the first check, relaxed load. */
	_Atomic int rate_reconnecting;
	/* THE RX RING'S LEVEL LOOP (reac_rate_match.h, reac-pw#157). RT-owned; what the main
	 * loop shows of it goes through the three atomics below. rate_match_off is const
	 * after construction (REACPW_RATE_MATCH=0). */
	struct reac_fill_loop fill_loop;
	int rate_match_off;
	/* THE MASTER'S PACE TRIM (reac_pace_trim.h), owned by the segment's sink. While it is
	 * engaged the sink publishes the GRAPH reference (this node does not), and while the
	 * discipline follows it the wire runs at the graph's rate and this ring holds with no
	 * resampler. Borrowed like `pacer`; NULL on a slave. pace_held is RT-only: 1 while
	 * this node keeps its resampler at the fixed ratio for that reason. */
	const struct reac_pace_trim *pace_trim;
	int pace_held;
	/* The RX prime (on_process): RT-only state, and the samples of silence it gave the
	 * graph instead of a read, cumulative (shown on the REAC_DEBUG ring line). */
	int rx_priming;
	int rx_short;              /* the last read came up short of the quantum */
	_Atomic uint64_t rx_primed;
	/* The correction set_rate last took, in milli-ppm, and whether it ever took one:
	 * "never" is a link with no resampler, which reads "n/a", not 0. */
	_Atomic int rate_match_milli_ppm;
	_Atomic int rate_match_present;
	/* Samples the loop pinned at +-REAC_RATE_MATCH_MAX_PPM, cumulative. RT writes;
	 * uint32_t so it is lock-free on 32-bit targets. */
	_Atomic uint32_t rate_clamped;
	int64_t rate_match_last;     /* milli-ppm last stamped on the node; INT64_MIN = none,
	                              * INT64_MAX = "n/a" (main loop) */
	uint64_t rate_match_stamp_ns;/* when it was stamped (main loop) */
	uint64_t rate_match_log_ns;  /* when REAC_DEBUG last printed it (main loop) */

	/* THE SLAVE ROLE'S ONLY DOOR. A slave has no reac-playback node — main.c's
	 * listener_open builds reac_sink_node for the master branch alone — so this
	 * capture node is the one place a `reac.cfg.role` assertion can reach a
	 * recorder, and the one place its answer can be published. The record is the
	 * listener's (reac_role_swap.h); NULL when none is wired, and then this door
	 * is inert and reads nothing.
	 *
	 * WHAT THE CONSOLE CAN AND CANNOT REACH THROUGH IT: a console addresses a
	 * segment by its `reac-playback[.<inst>]` node, so it can drive a swap TO
	 * the recorder end but cannot yet drive one back — the return door needs the
	 * slave-side playback node that docs/SLAVE-EMULATION-SCOPE.md's W1 owns.
	 * The mechanism below is complete and reversible; its console reach is not,
	 * and nothing here pretends otherwise. */
	struct reac_role_swap *role_swap;
	_Atomic int reopen_role;   /* accepted reac.cfg.role awaiting main's clean
	                            * segment re-open, as role+1 (0 = none) */

	/* A MASTER'S DOOR, when its box has no outputs (reac_source_node_set_door). NULL
	 * on every other node; while set, a Props write is the sink's to decide. */
	reac_source_door_fn door_fn;
	void *door_ctx;
	/* Every key the door stamped here (reac_source_node_update_props), so unbinding
	 * can take them off again. NULL until the first stamp. */
	struct pw_properties *door_keys;
};

/* REALTIME. Pull one quantum per channel from the ring into the port buffers,
 * then nudge the resampler ratio from the feeder's measured ppm error. */
static void on_process(void *data)
{
	struct reac_source_node *n = data;
	/* Mid a rate reconnect (source_reconnect_rate): the stream is disconnected
	 * right now, so dequeuing a buffer below would hand back nothing anyway and
	 * this callback should not even be reached — PipeWire does not drive
	 * process() on a disconnected stream. Belt-and-braces documentation of that
	 * fact, not the mechanism that makes it true (see reac_sink_node.c's
	 * identical guard on rate_reconnecting for the full reasoning). A skipped
	 * cycle costs nothing dangerous: the ring keeps filling from the RX feeder
	 * independently of this stream's lifecycle and simply holds the frames for
	 * the next cycle once reconnected. */
	/* THE GRAPH-CLOCK SAMPLE, taken BEFORE any early return, because it is a fact
	 * about the graph and not about this cycle's buffer: a cycle with nothing to
	 * dequeue still had a driver, and that driver is the reference we are grading.
	 * Inert unless the segment has a pacer and it is following (reac_pacer.h). */
	int trim_engaged = n->pace_trim &&
	                   atomic_load_explicit(&n->pace_trim->engaged, memory_order_acquire);
	if (n->pacer && n->position && !trim_engaged) {
		const struct spa_io_clock *c = &n->position->clock;
		/* The driver's own clock name, or for an unnamed one the name its node earns
		 * (an ALSA PCM opened by card id, #159), or "" — which the pacer refuses. */
		const char *gname = reac_graph_driver_name(&n->gdrv, c, n->gdrv_name,
		                                           sizeof n->gdrv_name);
		reac_pacer_clock_publish_graph(n->pacer, gname,
		                               (c->flags & SPA_IO_CLOCK_FLAG_FREEWHEEL) != 0,
		                               c->rate_diff, c->nsec, n->clock_ref);
		/* REAC_DEBUG only, and only when the DRIVER CHANGES: which clock is driving
		 * this node is the one fact that decides whether a reference exists at all,
		 * and it was previously invisible — the sink published the same sample from a
		 * callback that a suspended node never runs, so "no reference" and "nobody
		 * asked" read identically. One bounded string compare per cycle, a line per
		 * change, exactly like this node's existing ring telemetry. */
		/* THE RT CALLBACK DOES NOT PRINT (this file's own law, and reac_pacer.h's).
		 * The line is COMPOSED here into a fixed buffer — bounded, no allocation, no
		 * syscall — and handed to the main loop through one atomic flag, which is the
		 * same shape as the pacer's event ring in miniature. One line per driver
		 * change, only under REAC_DEBUG, and dropped rather than queued twice if the
		 * main loop has not drained the last one. */
		/* KEYED ON THE DRIVER'S ID AS WELL AS THE NAME: an unnamed clock compared equal
		 * to the empty initial name, so the one driver this line most needed to report
		 * was the one it never printed (#159). */
		if (n->debug && (c->id != n->graph_clock_id ||
		                 strncmp(n->graph_clock, gname, sizeof n->graph_clock - 1) != 0) &&
		    atomic_load_explicit(&n->log_pending, memory_order_acquire) == 0) {
			n->graph_clock_id = c->id;
			snprintf(n->graph_clock, sizeof n->graph_clock, "%s", gname);
			if (gname[0])
				snprintf(n->log_line, sizeof n->log_line,
				         "reac-pw: %s: graph clock = %s (%s)\n", n->nodename, gname,
				         reac_clock_name_is_hardware(gname)
				                 ? "a hardware clock" : "refused: not a hardware clock");
			else
				snprintf(n->log_line, sizeof n->log_line,
				         "reac-pw: %s: graph clock unnamed (driver node %u): refused "
				         "until it is identified\n", n->nodename, c->id);
			atomic_store_explicit(&n->log_pending, 1, memory_order_release);
		}
	}
	if (atomic_load_explicit(&n->rate_reconnecting, memory_order_relaxed))
		return;
	struct pw_buffer *pwb = pw_stream_dequeue_buffer(n->stream);
	if (!pwb)
		return;                 /* no buffer this cycle — leave the ring untouched */
	struct spa_buffer *buf = pwb->buffer;
	/* A BUFFER WITHOUT A PLANES ARRAY costs the cycle (counted; the ring keeps its frames
	 * for the next one). Every other fault costs only its own plane, below.
	 * (reac_rt_planes.h) */
	if (!reac_rt_buffer_usable(buf)) {
		atomic_fetch_add_explicit(&n->rt_bad_buffers, 1, memory_order_relaxed);
		pw_stream_queue_buffer(n->stream, pwb);
		return;
	}
	/* How many frames the consumer wants, bounded by what the plane can hold. A
	 * stream buffer is sized by the ADAPTER at OUR rate, so this is already the
	 * REAC-pace frame count — PipeWire resamples it to the graph on the way out. */
	uint32_t cap = buf->datas[0].maxsize / (uint32_t)sizeof(float);
	uint32_t nframes = pwb->requested ? (uint32_t)pwb->requested : cap;
	if (nframes > cap)
		nframes = cap;
	if (nframes > REAC_MAX_QUANTUM)
		nframes = REAC_MAX_QUANTUM; /* never write past a plane/scratch buffer */

	/* The ring has ONE shared read cursor across all channels, so we must read
	 * every channel each cycle or the planes desync. Unlinked ports (no buffer
	 * this cycle) get pointed at the per-node scratch sink: their samples are
	 * read out of the ring and discarded, keeping all planes aligned and never
	 * dereferencing a NULL port buffer in the RT path. */
	float *dst[REAC_MAX_CHANNELS];
	bool plane_ok[REAC_MAX_CHANNELS];
	int got_ports = 0;
	for (int c = 0; c < n->channels; c++) {
		/* A plane the adapter did not give us, or that cannot hold this cycle by its OWN
		 * size, is discarded into scratch, so the ring's ONE shared read cursor stays
		 * aligned across channels, the RT path never dereferences NULL or writes past
		 * the plane, and every other plane plays. */
		plane_ok[c] = reac_rt_plane_ok(buf, c, nframes * (uint32_t)sizeof(float), false);
		if (plane_ok[c]) {
			dst[c] = buf->datas[c].data;
			got_ports++;
		} else {
			dst[c] = n->scratch;
		}
	}
	if (got_ports < n->channels)
		atomic_fetch_add_explicit(&n->rt_bad_buffers, 1, memory_order_relaxed);
	if (got_ports == 0) {
		pw_stream_queue_buffer(n->stream, pwb);
		return;                 /* no planes — leave the ring for a real consumer */
	}

	/* Bound latency + keep audio fresh: if the producer over-filled (it paces to
	 * the wire and can outrun a just-started/quantum-bursty consumer), drop the
	 * oldest excess down to a few quanta. Without this the ring pegs full and the
	 * producer's drop-newest chops the stream once per cycle (a quantum-rate buzz).
	 * SPSC-safe — the consumer owns tail. The clock loop handles fine drift; this
	 * only catches gross over-fill. */
	/* WHERE THE PACE HOLDS THIS RING (see the loop below): only on an equal-rate link, and
	 * only while the discipline follows the reference the sink's trim rides on. */
	int hold_by_pace = trim_engaged && n->pacer && n->position &&
	                   n->position->clock.rate.denom == (uint32_t)n->sample_rate &&
	                   (atomic_load_explicit(&n->pacer->clock_pace, memory_order_relaxed)
	                    & 0xffu) == (uint32_t)REAC_CLOCK_SRC_GRAPH;
	/* THE RX PRIME (reac-pw#160), the TX prime's twin. Held by the pace, this ring keeps
	 * the level it had when the pace took it over - whatever the start or the last
	 * resampled cycle left - and nothing moves it back. So when the pace takes it over,
	 * and after a read the ring could not fill, the graph gets SILENCE instead of a read
	 * until the ring holds three reads' worth (the level the resampler held it at, two
	 * left after the read): one block of silence where the audio was starting or had
	 * just broken, instead of a ring sitting a few milliseconds from empty. Counted. */
	if (!hold_by_pace)
		n->rx_priming = 0;
	else if (!n->pace_held || n->rx_short)
		n->rx_priming = 1;
	int primed_now = 0;
	if (n->rx_priming) {
		if (reac_ring_readable(n->ring) < 3 * nframes) {
			for (int ch = 0; ch < n->channels; ch++)
				memset(dst[ch], 0, nframes * sizeof(float));
			atomic_fetch_add_explicit(&n->rx_primed, nframes, memory_order_relaxed);
			primed_now = 1;
		} else {
			n->rx_priming = 0;
		}
	}

	reac_ring_trim(n->ring, nframes * 4);

	if (!primed_now)
		n->rx_short = reac_ring_read_planar(n->ring, dst, n->channels, nframes) < nframes;

	/* Opt-in telemetry (REAC_DEBUG): publish the last ring-read peak/fill into the
	 * rx diagnostics for the NON-RT feeder thread to print — no fprintf on the RT
	 * path. Distinguishes "ring starved" (peak ~0, fill < quantum = producer/graph
	 * clock drift, #131) from "read fine, consumer wrong". */
	if (n->debug) {
		float peak = 0.0f; int active = 0;
		for (int ch = 0; ch < n->channels; ch++) {
			if (dst[ch] == n->scratch) continue;
			float m = 0.0f;
			for (uint32_t s = 0; s < nframes; s++) {
				float a = dst[ch][s] < 0 ? -dst[ch][s] : dst[ch][s];
				if (a > m) m = a;
			}
			if (m > 1e-6f) active++;
			if (m > peak) peak = m;
		}
		atomic_store_explicit(&n->rx->src_peak_micro, (int)(peak * 1e6f), memory_order_relaxed);
		atomic_store_explicit(&n->rx->src_active_ch, active, memory_order_relaxed);
		atomic_store_explicit(&n->rx->src_fill, (int)reac_ring_readable(n->ring), memory_order_relaxed);
	}

	/* HOLD THE RING, AGAINST THE GRAPH (reac-pw#157). What is left in the ring after this
	 * read is the integral of the wire's rate against the graph's, and nothing else, so
	 * the level loop closes on it (reac_rate_match.h) and its integrator is the boundary
	 * rate measured where it acts. The feeder's counter slope is NOT used: it is the wire
	 * against CLOCK_MONOTONIC, and on a graph a real card drives it read the card's own
	 * -47.7 ppm offset where the boundary was about -2 ppm.
	 *
	 * THE SETPOINT is two reads' worth left after the read (three before it), under the
	 * trim above at four: the trim stays a ceiling the held ring never reaches, and a
	 * quantum of wire jitter still leaves a full read behind it.
	 *
	 * APPLIED THROUGH pw_stream_set_rate (reac-pw#158), the one call that also raises
	 * SPA_IO_RATE_MATCH_FLAG_ACTIVE; with the flag down audioconvert ignores the rate and
	 * an equal-rate link is a passthrough. The figure is published only once set_rate
	 * took it. REACPW_RATE_MATCH=0 leaves the resampler alone and the ring to the trim. */
	/* NOT WHERE THE PACE HOLDS IT (reac_pace_trim.h, reac-pw#160). A master whose TX ring
	 * steers its pacer runs the wire at the graph's rate, and the box, slaved to that
	 * pace, returns its inputs at the same rate: this ring holds with the TX ring and the
	 * samples reach the graph untouched. Only on an equal-rate link, and only while the
	 * discipline really follows the reference the trim rides on; anywhere else (a slave,
	 * a graph at another rate than the wire, a PHC or a designated box) the loop below
	 * runs as before. */
	if (hold_by_pace && !n->pace_held) {
		pw_stream_set_rate(n->stream, 0.0);   /* <= 0: fixed ratio, flag down */
		n->fill_loop = (struct reac_fill_loop){ 0 };
		atomic_store_explicit(&n->rate_match_present, 0, memory_order_relaxed);
	}
	n->pace_held = hold_by_pace;
	if (!n->rate_match_off && !hold_by_pace) {
		double ppm = reac_fill_loop_step(&n->fill_loop, (double)reac_ring_readable(n->ring),
		                                 2.0 * (double)nframes, (double)n->sample_rate,
		                                 n->position ? n->position->clock.nsec : 0);
		if (pw_stream_set_rate(n->stream, reac_rate_match_ratio(ppm)) == 0) {
			atomic_store_explicit(&n->rate_match_milli_ppm, (int)lround(ppm * 1000.0),
			                      memory_order_relaxed);
			atomic_store_explicit(&n->rate_match_present, 1, memory_order_relaxed);
		}
		atomic_store_explicit(&n->rate_clamped, n->fill_loop.clamped, memory_order_relaxed);
	}

	/* Tell the adapter how much of each plane we filled: every plane that was written
	 * carries the same frame count (the ring's read is planar and aligned by
	 * construction); a plane that was not written says zero bytes. A plane with no chunk
	 * has nothing to stamp. */
	for (uint32_t c = 0; c < buf->n_datas; c++) {
		if (buf->datas[c].chunk == NULL)
			continue;
		bool written = c < (uint32_t)n->channels && plane_ok[c];
		buf->datas[c].chunk->offset = 0;
		buf->datas[c].chunk->stride = (int32_t)sizeof(float);
		buf->datas[c].chunk->size = written ? nframes * (uint32_t)sizeof(float) : 0;
	}
	pw_stream_queue_buffer(n->stream, pwb);
}

/* Cycles on_process skipped for a stream buffer it could not trust. Any thread. */
uint32_t reac_source_node_bad_buffers(const struct reac_source_node *n)
{
	return n ? atomic_load_explicit(&n->rt_bad_buffers, memory_order_relaxed) : 0;
}

/* MAIN LOOP, every tick: the count above, as the node property
 * REACPW_PROP_HEALTH_RT_BAD_BUFFERS, stamped when it moves (and once at 0 on a fresh
 * node); and the RX ring's applied correction (reac-pw#157/#158) as
 * REAC_PROP_HEALTH_RATE_MATCH, the key the sink already carries, at most once a second
 * and only when it moved by 0.1 ppm — "n/a" while no resampler ever took one. Under
 * REAC_DEBUG the same figure goes to stderr every 10 s with what it holds. */
void reac_source_node_publish_health(struct reac_source_node *n)
{
	if (!n || !n->stream)
		return;
	uint32_t v = atomic_load_explicit(&n->rt_bad_buffers, memory_order_relaxed);
	if (n->bad_buffers_last != (int64_t)v) {
		char val[16];
		snprintf(val, sizeof val, "%u", v);
		struct pw_properties *props = pw_properties_new(REACPW_PROP_HEALTH_RT_BAD_BUFFERS,
		                                                val, NULL);
		if (props) {
			reac_source_node_update_props(n, &props->dict);
			pw_properties_free(props);
			n->bad_buffers_last = (int64_t)v;
		}
	}

	/* Identify a driver whose clock has no name, once per driver (#159). */
	reac_graph_driver_poll(&n->gdrv, n->stream);

	uint64_t now = reac_pacer_mono_ns();
	if (now - n->rate_match_stamp_ns < 1000000000ull)
		return;
	int present = atomic_load_explicit(&n->rate_match_present, memory_order_relaxed);
	int milli = atomic_load_explicit(&n->rate_match_milli_ppm, memory_order_relaxed);
	int64_t key = present ? (int64_t)milli : INT64_MAX;   /* INT64_MAX = "n/a" */
	char rm[24];
	if (present)
		snprintf(rm, sizeof rm, "%.1f", milli / 1000.0);
	else
		snprintf(rm, sizeof rm, "n/a");
	if (n->debug && now - n->rate_match_log_ns >= 10000000000ull) {
		n->rate_match_log_ns = now;
		fprintf(stderr, "reac-pw: %s: rate-match %s ppm (wire vs graph, clamped %u) "
		        "holding the RX ring at %u frames%s (primed %llu samples)\n", n->nodename,
		        rm, atomic_load_explicit(&n->rate_clamped, memory_order_relaxed),
		        reac_ring_readable(n->ring),
		        n->pace_trim && atomic_load_explicit(&n->pace_trim->engaged,
		                                             memory_order_relaxed)
		        ? ", the TX ring's pace trim engaged" : "",
		        (unsigned long long)atomic_load_explicit(&n->rx_primed,
		                                                 memory_order_relaxed));
	}
	if (n->rate_match_last != INT64_MIN &&
	    (key == n->rate_match_last ||
	     (present && n->rate_match_last != INT64_MAX && llabs(key - n->rate_match_last) < 100)))
		return;
	struct pw_properties *props = pw_properties_new(REAC_PROP_HEALTH_RATE_MATCH, rm, NULL);
	if (!props)
		return;
	reac_source_node_update_props(n, &props->dict);
	pw_properties_free(props);
	n->rate_match_last = key;
	n->rate_match_stamp_ns = now;
}

/* PipeWire hands us the SPA_IO areas as the stream is configured. The position is the
 * graph clock this node samples; the rate-match area is not kept, because the only
 * correct way to drive it is pw_stream_set_rate (reac-pw#158), which finds it itself and
 * answers -ENOTSUP while there is none. */
static void on_io_changed(void *data, uint32_t id, void *area, uint32_t size)
{
	struct reac_source_node *n = data;
	if (id == SPA_IO_Position)
		n->position = (size >= sizeof(struct spa_io_position)) ? area : NULL;
}

/* MAIN LOOP. The Props write door — the slave role's only one (see the struct's
 * role_swap comment). A `reac.cfg.role` assertion is DECIDED by the pure core
 * and FILED against the segment's record; carrying it out is main's poll timer,
 * as a clean listener re-open in the other engine, exactly as the master's own
 * door does it. Nothing here touches the RT path.
 *
 * A malformed value is refused and changes nothing — the running role is
 * untouched, so its answer must not move either. */
static void on_param_changed(void *data, uint32_t id, const struct spa_pod *param)
{
	struct reac_source_node *n = data;
	if (id != SPA_PARAM_Props || !param)
		return;
	if (n->door_fn) {
		n->door_fn(n->door_ctx, param);
		return;
	}
	if (!n->role_swap)
		return;

	enum reac_role req_role;
	int parsed = reac_role_prop_parse(param, &req_role);
	if (parsed <= 0)
		return;                  /* absent, or unusable: nothing asserted here */
	if (reac_role_swap_request(n->role_swap, req_role))
		atomic_store_explicit(&n->reopen_role, (int)req_role + 1, memory_order_relaxed);
}

/* MAIN LOOP. A NODE THAT DID NOT APPEAR HAS TO SAY SO.
 *
 * There was no state handler here at all, so a stream that errored on connect — or one
 * PipeWire refused for any reason — left the daemon reporting "autodetected S-1608 ->
 * reac-capture 16 in" over a graph that held no such node, and nothing anywhere said
 * otherwise. That is the shape of a silent failure this project refuses: nine minutes of
 * dead input patches on 2026-09-08 with a journal that read like success. ERROR is
 * printed with PipeWire's own reason; the other transitions are debug-only, because a
 * healthy stream walks through several of them on every rebuild. */
static void on_state_changed(void *data, enum pw_stream_state old,
                             enum pw_stream_state state, const char *error)
{
	struct reac_source_node *n = data;
	if (state == PW_STREAM_STATE_ERROR)
		fprintf(stderr, "reac-pw: %s: stream ERROR — %s (this node is NOT in the graph; "
		        "its patches cannot exist)\n", n->nodename, error ? error : "no reason given");
	else if (n->debug)
		fprintf(stderr, "reac-pw: %s: stream %s -> %s\n", n->nodename,
		        pw_stream_state_as_string(old), pw_stream_state_as_string(state));
}

static const struct pw_stream_events stream_events = {
	PW_VERSION_STREAM_EVENTS,
	.state_changed = on_state_changed,
	.process = on_process,
	.io_changed = on_io_changed,
	.param_changed = on_param_changed,
};

struct reac_source_node *reac_source_node_new(struct pw_loop *loop,
                                              struct reac_ring *ring,
                                              struct reac_rx *rx,
                                              int sample_rate,
                                              int channels,
                                              const char *inst,
                                              const char *segment,
                                              const char *label,
                                              int master_role,
                                              struct reac_pacer *pacer,
                                              const char *clock_ref,
                                              int rate_match_off,
                                              const struct reac_pace_trim *pace_trim)
{
	struct reac_source_node *n = calloc(1, sizeof *n);
	if (!n)
		return NULL;
	/* BEFORE pw_stream_connect, which can have the RT callback running by the time
	 * this function returns: a field the RT path reads is never filled by the caller
	 * afterwards. */
	n->pacer = pacer;
	n->pace_trim = pace_trim;
	n->rate_match_off = rate_match_off != 0;
	if (clock_ref) {
		snprintf(n->clock_ref, sizeof n->clock_ref, "%s", clock_ref);
		n->clock_ref[sizeof n->clock_ref - 1] = '\0';
	}
	atomic_init(&n->log_pending, 0);
	n->bad_buffers_last = -1;
	n->rate_match_last = INT64_MIN;
	n->ring = ring;
	n->rx = rx;
	n->sample_rate = sample_rate;
	/* Expose the box's real input width; fall back to the full fabric. */
	n->channels = (channels > 0 && channels <= REAC_MAX_CHANNELS)
	              ? channels : REAC_MAX_CHANNELS;
	snprintf(n->label, sizeof n->label, "%s", label ? label : "");
	{
		char v[16];
		n->debug = reac_conf_lookup("REAC_DEBUG", NULL, NULL, v, sizeof v) != REAC_CONF_NONE;
	}
	atomic_init(&n->rate_reconnecting, 0);
	atomic_init(&n->rate_clamped, 0);
	/* Before the connect, like every field the RT path reads. n->nodename is filled
	 * below and lives as long as the node, which is all `who` needs. */
	n->graph_clock_id = SPA_ID_INVALID;
	reac_graph_driver_init(&n->gdrv, n->nodename);

	char rate_str[16];
	snprintf(rate_str, sizeof rate_str, "1/%d", sample_rate);

	/* Per-instance node name so one master per REAC VLAN/segment coexists. Kept on the
	 * node so its own failures can name themselves (on_state_changed). */
	char *nodename = n->nodename;
	if (inst && *inst)
		snprintf(n->nodename, sizeof n->nodename, "reac-capture.%s", inst);
	else
		snprintf(n->nodename, sizeof n->nodename, "reac-capture");
	char desc[128];
	if (label && *label)
		snprintf(desc, sizeof desc, "%s — %d ch (REAC box inputs)", label, n->channels);
	else
		snprintf(desc, sizeof desc, "REAC %dch capture (%s)", n->channels,
		         rx && rx->cfg.accept == REAC_RX_ACCEPT_UPSTREAM
		           ? "box mic inputs" : "master downstream");

	struct pw_properties *props = pw_properties_new(
		PW_KEY_MEDIA_TYPE, "Audio",
		PW_KEY_MEDIA_CATEGORY, "Capture",  /* a source produces audio */
		PW_KEY_MEDIA_CLASS, "Audio/Source",
		PW_KEY_MEDIA_ROLE, "Production",
		PW_KEY_NODE_NAME, nodename,
		PW_KEY_NODE_DESCRIPTION, desc,
		/* Follower (default): the DAC/PHC drives the graph and PipeWire
		 * async-resamples our REAC clock into it. To make REAC the graph
		 * DRIVER instead, add PW_KEY_NODE_DRIVER "true" + a clock rate and
		 * register a clock source — see NATIVE-REAC-DESIGN.md Section 3.4. */
		/* NO node.rate. On a filter that was a REQUEST for the graph to run at the
		 * REAC rate, which an RME-driven graph refuses; the rate that matters is the
		 * one in our FORMAT below, which the adapter resamples from. */
		NULL);
	/* CREATE-TIME-ONLY badge props, master role only — see the
	 * header doc for why: no live update here (this node has no pacer handle),
	 * and the slave-role link state is a different FSM entirely. */
	if (props && master_role) {
		pw_properties_set(props, REAC_PROP_LINK_STATE,
		                  reac_link_state_name(REAC_LINK_PROBING));
		pw_properties_set(props, REAC_PROP_BOX_MODEL, "none");
		pw_properties_set(props, REAC_PROP_BOX_WIDTH, "0x0");
		pw_properties_set(props, REAC_PROP_BOX_MAC, REAC_BOX_MAC_NONE);
	}
	/* THE SEGMENT'S IDENTITY, ON BOTH NODES OF THE PAIR. It used to be published on
	 * the slave's capture node and on the master's playback node only — "exactly one
	 * node per segment answers to it" — and that reading cost the console its grip on
	 * a box: it keys a stagebox off the reac.* identity of the nodes it finds, and a
	 * capture node whose reac.segment read `null` (measured on the rig 2026-09-08,
	 * reac-capture.enp131s0) belongs to no segment as far as any client can tell.
	 * A segment's two nodes are two halves of ONE thing and carry the same identity;
	 * which node is the WRITE door is a different question, and role_swap still
	 * answers it (see the role_swap field's comment). */
	if (props)
		pw_properties_set(props, REAC_PROP_SEGMENT,
		                  reac_segment_name(segment && *segment ? segment : inst));

	n->stream = pw_stream_new_simple(loop, "reac:capture", props, &stream_events, n);
	if (!n->stream) {
		free(n);
		return NULL;
	}

	/* ONE format, not one port per channel: the adapter builds the ports from it.
	 * F32 PLANAR keeps the ring's layout, and AUX0..AUXN marks each REAC input as a
	 * DISCRETE mono mic so no graph tool guesses FL/FR and pairs them as stereo.
	 * PipeWire names the resulting ports capture_AUX0.. — which is why the physical
	 * input a port carries is DECLARED by the consumer's contract rather than parsed
	 * out of the name. Built by reac_sink_format_build (shared with
	 * reac:playback) so a later renegotiation (source_reconnect_rate) produces
	 * the exact same pod shape as this initial connect, rather than a second
	 * hand-copied one — the same reasoning reac_sink_node.c's sink_open_filter
	 * already documents for the sink side. */
	uint8_t fbuf[1024];
	struct spa_pod_builder fb = SPA_POD_BUILDER_INIT(fbuf, sizeof fbuf);
	const struct spa_pod *params[1] = {
		reac_sink_format_build(&fb, n->channels, n->sample_rate),
	};

	if (pw_stream_connect(n->stream, PW_DIRECTION_OUTPUT, PW_ID_ANY,
	                      PW_STREAM_FLAG_MAP_BUFFERS | PW_STREAM_FLAG_RT_PROCESS,
	                      params, 1) < 0) {
		reac_graph_driver_reset(&n->gdrv);
		pw_stream_destroy(n->stream);
		free(n);
		return NULL;
	}
	return n;
}

void reac_source_node_destroy(struct reac_source_node *n)
{
	if (!n)
		return;
	if (n->stream) {
		/* Explicit disconnect before destroy — see reac_sink_node.c's ensure()
		 * comment for why this ordering matters when a caller (reac_source_node_
		 * ensure below) immediately queues a replacement stream's connect in the
		 * same call: the two requests must reach the daemon in the order sent. */
		pw_stream_disconnect(n->stream);
		reac_graph_driver_reset(&n->gdrv);
		pw_stream_destroy(n->stream);
	}
	pw_properties_free(n->door_keys);
	free(n);
}

/* See the header: the sink's main-loop timer drives this so the capture badge follows
 * the box. pw_stream_update_properties MERGES — only the keys we set change; the ports,
 * rate, media.* seeded at create persist untouched. A NULL arg skips that key. */
/* The reac_prop_set_fn adapter, as on the sink: the composer writes through this
 * so a test can drive the same call with a recording fake. */
static void source_prop_set(void *ctx, const char *key, const char *value)
{
	pw_properties_set(ctx, key, value);
}

void reac_source_node_publish_link(struct reac_source_node *n,
                                   const char *link_state,
                                   const struct reac_box_model *bm,
                                   uint64_t box_mac48,
                                   const struct reac_identity *id)
{
	if (!n || !n->stream)
		return;
	struct pw_properties *props = pw_properties_new(NULL, NULL);
	if (!props)
		return;
	/* The whole badge through the composer the sink stamps with, the identity page
	 * included: a box with no outputs has no reac-playback, and this node is then the
	 * only place its firmware, hw block and address can be read. */
	reac_box_row_badge_publish(bm, link_state, box_mac48, id, source_prop_set, props);
	pw_stream_update_properties(n->stream, &props->dict);
	pw_properties_free(props);
	n->badge_stamped = 1;
}

int reac_source_node_badge_stamped(const struct reac_source_node *n)
{
	return n && n->badge_stamped;
}

/* See the header: the receive-only join's identity, composed and stamped by the ONE
 * composer (reac_link_state.c) through this node's own pw_properties adapter. Same MERGE
 * semantics as publish_link above. */
void reac_source_node_publish_box_master(struct reac_source_node *n,
                                         unsigned width, uint64_t mac48, int locked)
{
	if (!n || !n->stream)
		return;
	struct pw_properties *props = pw_properties_new(NULL, NULL);
	if (!props)
		return;
	reac_box_master_identity_publish(width, mac48, locked, source_prop_set, props);
	pw_stream_update_properties(n->stream, &props->dict);
	pw_properties_free(props);
}

/* MAIN LOOP: the SLAVE segment's whole published answer, in one update. In the
 * MASTER role the sink publishes all of this on reac-playback and this is never
 * called; in the SLAVE role there is no sink node at all, so this is the only
 * place the segment answers for itself.
 *
 * ONE UPDATE, NOT TWO. The role trio and the reac.master.* aggregate move
 * together — the hunt ending is simultaneously `applied` and a master appearing —
 * and a reader that caught one without the other would compute a disagreement
 * that never existed. Same MERGE semantics as publish_link above: only the keys
 * set here change, and the create-time identity/ports/format persist untouched.
 *
 * WHAT IS NOT HERE IS NOT AN OMISSION. A slave publishes no reac.discovery.*
 * (it runs no disco classifier), no reac.link-state / reac.box-* (a different
 * FSM), no reac.rate.drivable (it drives no pace) and no reac.headamp.* (a box
 * is told what its preamps do). Each absence is a fact a consumer reads as one;
 * a default would be a claim. */
void reac_source_node_publish_segment(struct reac_source_node *n,
                                      const char *role,
                                      const char *state,
                                      const char *refused,
                                      const struct reac_segment_answer *answer)
{
	if (!n || !n->stream)
		return;
	struct pw_properties *props = pw_properties_new(NULL, NULL);
	if (!props)
		return;
	if (role)
		pw_properties_set(props, REAC_PROP_ROLE, role);
	if (state)
		pw_properties_set(props, REAC_PROP_ROLE_STATE, state);
	if (refused)
		pw_properties_set(props, REAC_PROP_ROLE_REFUSED, refused);
	if (answer) {
		pw_properties_set(props, REAC_PROP_MASTER_STATE, answer->master_state);
		pw_properties_set(props, REAC_PROP_MASTER_MAC, answer->master_mac);
		pw_properties_set(props, REAC_PROP_PACE_SOURCE, answer->pace_source);
		pw_properties_set(props, REAC_PROP_MASTER_CONFLICT, answer->conflict);
		pw_properties_set(props, REAC_PROP_RIVAL_KIND, answer->rival_kind);
		pw_properties_set(props, REAC_PROP_REFUSAL, answer->refusal);
		pw_properties_set(props, REAC_PROP_RATE, answer->rate);
	}
	pw_stream_update_properties(n->stream, &props->dict);
	pw_properties_free(props);
}

/* Wire the SEGMENT's role lifecycle record — see the struct's own comment for
 * why the slave's door lives on this node. NULL detaches. */
void reac_source_node_set_role_swap(struct reac_source_node *n, struct reac_role_swap *swap)
{
	if (n)
		n->role_swap = swap;
}

void reac_source_node_set_door(struct reac_source_node *n, reac_source_door_fn fn, void *ctx)
{
	if (!n)
		return;
	n->door_fn = fn;
	n->door_ctx = fn ? ctx : NULL;
	if (fn || !n->door_keys)
		return;
	/* UNBOUND, THE DOOR'S KEYS GO TOO. reac-playback has come (back) and is the door
	 * again; a reac-capture still carrying reac.master.state, reac.cfg.* and the
	 * head-amp shape would be a second door, frozen at the moment it stopped being
	 * stamped, that a console ranks beside the live one. Each key is EMPTIED, not
	 * removed: a stream's property update merges on the server, so a key sent with no
	 * value stays at its old one there (measured, 2026-10-08). An empty value is no
	 * answer, and no reader takes it for one. */
	uint32_t nk = n->door_keys->dict.n_items, i = 0;
	struct spa_dict_item *items = calloc(nk ? nk : 1, sizeof *items);
	if (items) {
		const struct spa_dict_item *it;
		spa_dict_for_each(it, &n->door_keys->dict)
			items[i++] = SPA_DICT_ITEM_INIT(it->key, "");
		struct spa_dict d = SPA_DICT_INIT(items, i);
		if (n->stream && i)
			pw_stream_update_properties(n->stream, &d);
		free(items);
	}
	pw_properties_free(n->door_keys);
	n->door_keys = NULL;
}

int reac_source_node_door_bound(const struct reac_source_node *n)
{
	return n && n->door_fn != NULL;
}

void reac_source_node_update_props(struct reac_source_node *n, const struct spa_dict *dict)
{
	if (!n || !n->stream || !dict)
		return;
	if (!n->door_keys)
		n->door_keys = pw_properties_new(NULL, NULL);
	if (n->door_keys) {
		const struct spa_dict_item *it;
		spa_dict_for_each(it, dict)
			pw_properties_set(n->door_keys, it->key, "");
	}
	pw_stream_update_properties(n->stream, dict);
}

/* Take (read+clear) the pending accepted reac.cfg.role for a clean listener
 * re-open in the other engine, or -1 if none. Main's poll timer calls this —
 * the capture-node twin of reac_sink_node_take_reopen_role. */
int reac_source_node_take_reopen_role(struct reac_source_node *n)
{
	int r = n ? atomic_exchange_explicit(&n->reopen_role, 0, memory_order_relaxed) : 0;
	return r ? r - 1 : -1;
}

/* MAIN LOOP: force the live adapter to actually present `hz`, the reac-
 * capture mirror of reac_sink_node.c's sink_reconnect_rate — see that
 * function's comment for the full reasoning (a bare pw_stream_update_params
 * advertises a new supported set but never renegotiates the ACTIVE format;
 * the robust trigger is a same-object disconnect + connect at a fresh Format
 * pod). Same-stream-object, not a destroy+recreate, for the same reason: a
 * rate change is not a box change, so the node identity (name, description,
 * badge props seeded at create) must not flash back to a connect-time seed.
 *
 * RT FEED SAFETY mirrors the sink exactly: on_process runs on the stream's
 * own RT data thread under PW_STREAM_FLAG_RT_PROCESS, PipeWire does not
 * invoke it while disconnected, and rate_reconnecting is the belt-and-braces
 * second check on top of that guarantee. A skipped cycle costs nothing
 * dangerous — the ring keeps filling independently of this stream and simply
 * holds the frames for the next cycle.
 *
 * Adopts `hz` only on a successful reconnect (reac_sink_format_rate_after_
 * attempt, shared with the sink); on failure it re-asserts the OLD rate so
 * the node is not left silently disconnected, and returns -1. */
static int source_reconnect_rate(struct reac_source_node *n, int hz)
{
	if (!n->stream)
		return -1;
	int prev_hz = n->sample_rate;

	atomic_store_explicit(&n->rate_reconnecting, 1, memory_order_relaxed);
	pw_stream_disconnect(n->stream);
	/* A new rate is a new ring regime: the loop starts unprimed (process() is not
	 * running across this gap, see above). */
	n->fill_loop = (struct reac_fill_loop){ 0 };

	uint8_t fbuf[1024];
	struct spa_pod_builder fb = SPA_POD_BUILDER_INIT(fbuf, sizeof fbuf);
	const struct spa_pod *params[1] = {
		reac_sink_format_build(&fb, n->channels, hz),
	};

	int ok = pw_stream_connect(n->stream, PW_DIRECTION_OUTPUT, PW_ID_ANY,
	                          PW_STREAM_FLAG_MAP_BUFFERS | PW_STREAM_FLAG_RT_PROCESS,
	                          params, 1) >= 0;
	if (!ok) {
		pw_log_warn("reac:capture — rate reconnect to %d Hz failed; "
		            "re-asserting %d Hz so the source is not left disconnected",
		            hz, prev_hz);
		uint8_t fbuf2[1024];
		struct spa_pod_builder fb2 = SPA_POD_BUILDER_INIT(fbuf2, sizeof fbuf2);
		const struct spa_pod *fallback[1] = {
			reac_sink_format_build(&fb2, n->channels, prev_hz),
		};
		if (pw_stream_connect(n->stream, PW_DIRECTION_OUTPUT, PW_ID_ANY,
		                      PW_STREAM_FLAG_MAP_BUFFERS | PW_STREAM_FLAG_RT_PROCESS,
		                      fallback, 1) < 0)
			pw_log_warn("reac:capture — fallback reconnect to %d Hz ALSO failed; "
			            "source is disconnected until the next box/format event", prev_hz);
	}
	atomic_store_explicit(&n->rate_reconnecting, 0, memory_order_relaxed);

	n->sample_rate = reac_sink_format_rate_after_attempt(hz, prev_hz, ok);
	return ok ? 0 : -1;
}

void reac_source_node_publish_rate(struct reac_source_node *n, int hz)
{
	if (!n || !n->stream)
		return;
	/* False on a byte-identical poll (hz already matches what this node
	 * presents) and on a non-positive hz (never a real accepted rate) — same
	 * pure decision the sink already relies on, so a normal single-rate boot
	 * or an already-caught-up node never reconnects at all. */
	if (reac_sink_format_needs_update(n->sample_rate, hz))
		source_reconnect_rate(n, hz);
}

void reac_source_node_drain_log(struct reac_source_node *n, FILE *out)
{
	if (!n || !out)
		return;
	if (atomic_load_explicit(&n->log_pending, memory_order_acquire) != 1)
		return;
	fputs(n->log_line, out);
	atomic_store_explicit(&n->log_pending, 0, memory_order_release);
}

int reac_source_node_on_graph(const struct reac_source_node *n, const char **why)
{
	/* ONE READING FOR BOTH DIRECTIONS (reac_node_graph.h) — the UNCONNECTED case of
	 * 2026-09-23 lives there, once, for this node and reac-playback alike. */
	return reac_node_on_graph(n ? n->stream : NULL, why);
}

int reac_source_node_ensure(struct reac_source_node **slot,
                            const struct reac_source_node_cfg *cfg,
                            int channels, const char *label)
{
	if (!slot || !cfg)
		return -1;
	/* Normalise to the same width reac_source_node_new would settle on, so the
	 * "same box?" test compares like with like (a startup channels=0 becomes 40).
	 * A REAC box input width is USUALLY model-unique (8=S-0808, 16=S-1608,
	 * 32=S-4000S), but width alone is not the whole identity: reac_sink_node_
	 * ensure has always also compared the LABEL (a same-width swap to a
	 * differently-labelled box, or a re-enrolled pin with a new operator label,
	 * is still a real change) — this one drifted to width-only, so a label-only
	 * change left reac-capture's node.description/badges stamped with the OLD
	 * box's identity forever (reac_node_ensure.h's own header documents this as
	 * the bug the shared decision fixes). want_label mirrors reac_sink_node_
	 * ensure's own want_label seeding (label ? label : ""). */
	int want = (channels > 0 && channels <= REAC_MAX_CHANNELS) ? channels
	                                                           : REAC_MAX_CHANNELS;
	char want_label[64];
	snprintf(want_label, sizeof want_label, "%s", label ? label : "");
	struct reac_source_node *cur = *slot;
	if (!reac_node_ensure_needs_rebuild(cur != NULL, cur ? cur->channels : 0,
	                                    cur ? cur->label : NULL, want, want_label))
		return 0;
	/* Absent, or a real change (a live box swap, or a same-width relabel): the old
	 * box's identity no longer applies, so tear the stale node down first, then
	 * build fresh at the new width/label via the unchanged create API. The RX ring
	 * is shared + unchanged, so the new node reads the same planes the feeder keeps
	 * filling. */
	if (cur) {
		reac_source_node_destroy(cur);
		*slot = NULL;
	}
	/* The clock door travels with every rebuild — a resized node is a NEW stream, and a
	 * graph-clock sample that stopped at the first box swap would be a reference that
	 * quietly disappeared — and it is set INSIDE the constructor, before the connect. */
	*slot = reac_source_node_new(cfg->loop, cfg->ring, cfg->rx, cfg->sample_rate,
	                             want, cfg->inst, cfg->segment, label, cfg->master_role,
	                             cfg->pacer, cfg->clock_ref, cfg->rate_match_off,
	                             cfg->pace_trim);
	return *slot ? 0 : -1;
}
