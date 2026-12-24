/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com> */

/* reac_qdisc — THE DAEMON OWNS THE QDISC ON THE DEVICE IT BINDS.
 *
 * WHOSE SETTING. An app owns its own configuration: reac-pw decides which pacing
 * backend runs on a segment, so reac-pw is what must make that segment's qdisc
 * match. Leaving it to an operator's `tc` line is the two-ledger shape — two doors
 * on one setting, neither announcing the other — and the rig has already paid for
 * it once from each side:
 *
 *   ETF BACKEND, NO QDISC. Every frame carries a SCM_TXTIME launch time and the
 *   kernel ignores every one of them. reac_repacer ran like that for months and it
 *   was found by an operator's ear.
 *
 *   THREAD BACKEND, LEFTOVER QDISC. With skip_sock_check the etf qdisc drops every
 *   frame that carries NO launch time, so the daemon transmits NOTHING. Measured
 *   2026-09-14 on the rig: 0 packets in a 60 s window and the box lost its master.
 *
 * So this is not "install a qdisc when we want one". It is: on every start, make the
 * device match the backend — install for etf, and REMOVE A LEFTOVER ETF for thread —
 * and on every clean exit, take away exactly what we put there.
 *
 * WE REMOVE ONLY WHAT WE INSTALLED, AND ONLY AFTER LOOKING. A delete is verified
 * before it is issued, never after: `armed` remembers the ifindex we actually added
 * a qdisc to, and the leftover sweep removes a root qdisc only when the netlink read
 * says it is an `etf`. A device carrying somebody else's fq_codel is never stripped
 * by us.
 *
 * The mechanism is libreac-transport's (<reac/transport/reac_etf_qdisc.h>): plain C
 * over rtnetlink, no tc(8), no subprocess. What lives here is the POLICY. */
#ifndef REAC_QDISC_H
#define REAC_QDISC_H

#include <stdint.h>
#include <stddef.h>

/* What the daemon did to one device's qdisc, so the exit can undo exactly that. Zero
 * initialised means "we touched nothing", which is what every non-master path is. */
struct reac_qdisc {
	int  ifindex;     /* the device we installed on; 0 = none */
	char ifname[16];  /* IFNAMSIZ, for the journal after the index may have gone */
	int  installed;   /* 1 once the add was ACKed by the kernel */
	int  offload;     /* 1 when what we installed is the HARDWARE form (mqprio + etf
	                   * offload): the NIC launches. What the health line says is read
	                   * back from the kernel (reac_qdisc_launch), never from this. */
	uint32_t hold;    /* the pacer's hold that was answered last (reac_qdisc_follow_clock) */
};

/* ---- the hardware launch (reac-pw#98, libreac docs/ETF-PACING.md) ---------- *
 *
 * On a NIC with a PTP hardware clock and a launch-time engine (i210/i225/i226), the
 * etf qdisc can hand each frame to the NIC with its launch time and the NIC sends it at
 * that instant of ITS OWN CLOCK. Three conditions, all read, none assumed:
 *
 *   1. the device exposes a PHC (ETHTOOL_GET_TS_INFO phc_index >= 0) and stamps on
 *      transmit;
 *   2. that PHC carries CLOCK_TAI, within REAC_QDISC_PHC_ALIGN_NS: the NIC compares
 *      the launch time (TAI) against the PHC, so a PHC nobody aligned holds every
 *      frame for the wrong instant. ONE OWNER OF THE PHC: where ptp4l runs (AES67),
 *      ptp4l owns it and phc2sys aligns the system clock to it; elsewhere reac-pw's
 *      phc2sys unit aligns the PHC to CLOCK_TAI. Either way this reads the result;
 *   3. the kernel accepts `etf ... offload` on the device's launch queue
 *      (reac_etf_qdisc_install_offload, all or nothing).
 *
 * Any one missing: today's software ETF, and ONE line naming which condition failed. */
#define REAC_QDISC_PHC_ALIGN_NS 1000000ll   /* 1 ms: an aligned PHC is tens of ns off,
                                              * a free-running one seconds to years */

/* Whether `ifname` can take the hardware form, and why not: 1 capable, 0 not (with
 * `why` filled), and `*phc_off_ns` the PHC - CLOCK_TAI offset read (0 when no PHC). */
int reac_qdisc_hw_capable(const char *ifname, long long *phc_off_ns, char *why, size_t cap);

/* Remove every hardware form this daemon installed and still holds. Registered with
 * atexit on the first install; callable directly (the test does). */
void reac_qdisc_release_all(void);

/* What launches this device's frames, read from the kernel: "hardware" (an etf with
 * offload on), "software" (an etf without), "none" (no etf), "unreadable". */
const char *reac_qdisc_launch(int ifindex);

/* Make `ifname`'s qdisc match `want_etf`, and say what happened on stderr.
 *
 *   want_etf != 0  — install `etf clockid CLOCK_TAI delta 300000 skip_sock_check` as
 *                    the root qdisc (del-then-add; etf has no change operation).
 *   want_etf == 0  — remove an etf root if one is there, and say so. A device that
 *                    carries no etf is left exactly as it is.
 *
 * Returns 0 when the device now matches the backend, or -errno. A FAILURE IS NOT
 * FATAL AND IS NOT SILENT: the ETF default falls back to the thread backend when the
 * pacer's own probe then finds no qdisc, so the caller logs and continues — but the
 * errno and its fix are named here, once, loudly, because "cannot install" and "will
 * not run ETF" are the same event seen from two layers.
 *
 * THE RECORD IS THE VERDICT. `q->installed` is set only by an install the kernel ACKed
 * and the read-back confirmed, so a caller that later needs to know whether THIS
 * daemon put an etf on the device reads `q`, not a remembered return value. And a
 * record of our own install SURVIVES a `want_etf == 0` call whose removal FAILED: the
 * qdisc is still there and still ours, so reac_qdisc_release must try again at exit
 * rather than skip a qdisc it thinks is gone (#109). Only ours — an etf we found and
 * could not remove is never adopted. */
int reac_qdisc_arm(struct reac_qdisc *q, const char *ifname, int want_etf);

/* THE BACKEND THAT OPENED IS NOT THE ONE THE QDISC WAS ARMED FOR. ETF was wanted, the
 * arm ran for it, and reac_pacer_open then REFUSED ETF (the kernel's TAI offset is 0 on
 * a machine chrony has not disciplined yet — every cold boot, for the first seconds)
 * and runs the thread backend. Under an etf qdisc that backend transmits nothing:
 * skip_sock_check drops every unstamped frame (desk 2026-09-23 13:43:40, both masters:
 * tx=0, tx_errors=8000/s, 3.46 M frames refused over seven minutes while the journal
 * counted 145 "COMPLETED" pushes). So the device is made to match the thread backend
 * NOW, not at exit — and the line says what is true of THIS daemon: an etf it installed
 * is "REMOVED again"; when the install itself had been refused (no CAP_NET_ADMIN) it
 * installed nothing and says so, and only sweeps for somebody else's leftover (#109).
 * `refusal` is the pacer's reason, for the line; NULL is accepted. Returns 0 when the
 * device now carries no etf, or -errno — and then `q` keeps its record for the exit. */
int reac_qdisc_disarm(struct reac_qdisc *q, const char *ifname, const char *refusal);

/* THE SYSTEM CLOCK WAS SET BACK, AND THE QUEUE FOLLOWS IT. sch_etf refuses a launch time
 * earlier than the last it released, so after a set back it takes nothing, and libreac's
 * pacer times its own frames until the clock has caught up (reac_pacer_launch_queue_stale).
 * The frames of one lead are still in the queue, and would leave then with the counter, the
 * audio and the head-amp records they were given before the set. So the queue this daemon
 * installed is replaced, which drops them, and the pacer is told.
 *
 * Call it from the main loop. It costs one atomic read while the clock is not set back, and
 * answers each hold once. Returns 0 when there is nothing to do or the queue was renewed;
 * -ENOENT when the queue is not ours; -ENOTSUP for the hardware form, which is left alone
 * (replacing it resets the NIC, and the NIC compares launch times with its own clock, which
 * no renewal sets back: not measured); or the kernel's -errno. After any of these the pacer
 * goes back to launch times by itself when the clock has caught up. */
struct reac_pacer;
int reac_qdisc_follow_clock(struct reac_qdisc *q, struct reac_pacer *p);

/* Take away what reac_qdisc_arm installed, if anything, and clear `q`. Safe on a
 * zeroed struct and safe to call twice. A device that has gone since (the cable, the
 * VLAN un-minted) is not an error: there is no qdisc left to own. */
void reac_qdisc_release(struct reac_qdisc *q);

/* ---- what the qdisc DID is libreac's to read -------------------------------- *
 *
 * THE ONE NUMBER THAT SAYS A FRAME DID NOT LEAVE. Under ETF the pacer thread only
 * has to be EARLY: it hands the kernel a launch time a lead ahead (2500 us by
 * default) and the qdisc releases the frame at that instant. So the thread being
 * late is not a transmission fault — the LAUNCH TIME BEING IN THE PAST when the
 * frame reaches the qdisc is, and sch_etf answers that by dropping the packet and
 * counting it. Measured in tests/etf-late-is-the-wake.sh, one namespace, one load:
 *
 *   lead 2500 us   qdisc drops 11 in 25 s (0.44/s)   wire sd 3.2 us   8000.0 pps
 *   lead  400 us   qdisc drops 153 in 21 s (7.3/s)   wire sd 13.5 us  7992.9 pps
 *
 * and the pacer's own `late_wakes` read 12-46/s in BOTH — it does not move when the
 * wire breaks, and this does. That is why the health line reports this figure for
 * the ETF backend and why the wake lateness is reported beside it as a separate,
 * budgeted number rather than as "late".
 *
 * The read is reac_etf_qdisc_stats_read() and struct reac_etf_qdisc_stats, in
 * <reac/transport/reac_etf_qdisc.h>: one RTM_GETQDISC dump, only `etf` qdiscs summed,
 * UNREADABLE IS NOT ZERO (a dump that could not be made returns -errno and leaves the
 * counters untouched, and the health line then says "n/a"). The daemon used to keep
 * a copy of that walker here, on the argument that the counters are the daemon's
 * question; ONE HOME retired it in 1.0.42, and libreac 1.10.0 fuzzes the one reader. */

/* ---- the catch-up budget under ETF ---------------------------------------- *
 *
 * The pacer repays overslept slots by staying on its grid, up to a budget, and
 * re-bases past it. libreac's default budget is 1000 us of MEASURED WAKE TAIL —
 * the right number for the thread backend, where an overslept slot is an egress
 * instant already lost.
 *
 * ETF MOVED THE REFERENCE THAT BUDGET IS MEASURED AGAINST. The thread now sleeps to
 * `launch - lead` and everything up to `lead - delta` of lateness still hands the
 * qdisc a launch time in the future: nothing is lost, and the debt is repayable by
 * definition. With the shipped defaults that is 2500 - 300 = 2200 us, more than
 * twice the budget in force — so a wake 1250 us late (worst debt 10 slots at 8000
 * fps, seen in the namespace run) re-based a launch grid that had 20 slots of lead
 * still in hand, and booked every one of those slots as abandoned. The budget was
 * right and its yardstick was stale.
 *
 * So under ETF the budget IS the lead the operator is running, minus the qdisc's
 * own delta, in slots. 2500 us at 8000 fps -> 17 slots; at 4000 fps -> 8. Rounds
 * down, and never below 1. An operator who SET REACPW_CATCHUP_MAX_SLOTS keeps
 * exactly what they set (and -1 still means "never repay"); this resolves only the
 * 0 that means "the default". */
int reac_qdisc_etf_catchup_slots(unsigned lead_us, int fps);

#endif /* REAC_QDISC_H */
