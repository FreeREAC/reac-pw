/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com> */

/* reac_port_table: EVERY PHYSICAL PORT THIS DAEMON TOUCHES, AND WHETHER IT MAY SEND.
 *
 * The one table that joins the ear (reac_port_ear.h), what a heard master means
 * (reac_port_policy.h), the port's state (reac_port_guard.h) and the kernel's drop
 * (reac_port_block.h), and reads the result back. The daemon asks it one question before
 * anything of ours transmits on a segment, reac_ptab_may_send, and tells it one thing, what
 * each segment is doing. Arbitration spec §2d. */
#ifndef REAC_PORT_TABLE_H
#define REAC_PORT_TABLE_H

#include "reac_own_macs.h"
#include "reac_port_ear.h"
#include "reac_port_guard.h"
#include "reac_roster.h"
#include "reac_segconf.h"
#include <stdint.h>

struct pw_loop;
struct spa_source;

#define REAC_PTAB_MAX      REAC_SEGCONF_PORTS
#define REAC_PTAB_SEGMENTS 64
#define REAC_PTAB_VLANS    8
/* What `reac.port.*` can hold: every field of every port, and the count. */
#define REAC_PTAB_KV_MAX   (REAC_PTAB_MAX * 12 + 1)

/* What one segment is doing now, as the daemon that runs it knows it. */
struct reac_ptab_segment {
	enum reac_role_intent intent;   /* what the conf pins it to                 */
	int driving;                    /* a master engine of ours runs on it       */
	int enrolled;                   /* and a box is on that master              */
};

struct reac_ptab_host {
	struct pw_loop *loop;
	struct reac_segconf *conf;
	const struct reac_own_macs *own;
	void (*segment)(const char *name, struct reac_ptab_segment *out);
	/* What reac_ptab_may_pass_queue answers for this segment now. Said before a drop is
	 * installed, and again after one is taken off. */
	void (*past_queue)(const char *name, int allowed);
};

/* One VLAN silenced on its own, while the rest of the port goes on. */
struct reac_ptab_vlan {
	uint16_t vid;
	int latched;                 /* 0: only while that master is heard (a port set `free`) */
	int conflict;                /* it appeared where we were driving                      */
	struct reac_port_master master;
};

struct reac_ptab_port {
	char name[16];               /* "" = free slot */
	int present, ifindex;
	int in_use;                  /* the machine's own network is on it, or may be */
	int host;                    /* it was seen there once: remembered while we run */
	int released;                /* we took this port's latch off: one found later is stale */
	struct reac_port_guard guard;
	struct reac_port_ear ear;
	struct spa_source *io;
	int ear_said;
	struct reac_ptab_vlan vlan[REAC_PTAB_VLANS];
	int n_vlan;
	int crowded;                 /* more VLANs on it than can be listened to      */
	uint64_t ours_until_ns;      /* we took the link down: its edges are ours until here */
	int latch_on, hold_on;       /* the kernel's answer at the last read          */
	int block_err;               /* -errno of the last drop that would not go in  */
	char host_alias[64];         /* the operator's own name for it: the latch has no text */
	unsigned lost;               /* times the drop was missing and was put back   */
	/* THE READ-BACK. tx_packets as it was once the port had gone silent. */
	int base_wait, have_base;
	uint64_t base_tx, sent, dropped;
	uint64_t sent_before;        /* on the netdevs this port had before a replug  */
	uint64_t free_conflict_ns;   /* a second master on a port set `free`, last heard */
	struct reac_port_master free_conflict;
	enum reac_port_state said_state;
};

struct reac_ptab {
	int open;
	struct reac_ptab_host host;
	struct reac_ptab_port port[REAC_PTAB_MAX];
	struct { char name[16]; int port; uint16_t vid; int ifindex, drop_on; } seg[REAC_PTAB_SEGMENTS];
	int n_seg;
	unsigned polls;
	int sweep;                   /* passes still to make over the holds of cards no port has */
	int sweep_said;              /* one of those would not come off, and it was said        */
	int full_said;
	int keeper;                  /* the root half that keeps a latch is running   */
	struct reac_roster_kv said[REAC_PTAB_KV_MAX];
	int n_said;
};

void reac_ptab_open(struct reac_ptab *ps, const struct reac_ptab_host *host);

/* This interface exists and is not ignored: guard its port, silent from here on until it has
 * been listened to. Safe to call on every poll. */
void reac_ptab_see(struct reac_ptab *ps, const char *ifname, uint64_t now);
/* The ports the conf names, whether or not anything is served on them. */
void reac_ptab_see_declared(struct reac_ptab *ps, uint64_t now);

/* THE HOLD BELONGS TO A CARD, NOT TO A NAME: udev renames a new card in the middle of its
 * window, and the conf may start to ignore one. Call it after every round of reac_ptab_see, from
 * the loop's own thread.
 *
 * PRE:  every interface that exists and is not ignored was given to reac_ptab_see in this round.
 * POST: a port in its window that the conf now ignores, itself and every VLAN met on it, is let
 *       go: not present, not heard, and nothing may be sent on it.
 * POST: a card no port has, whose name is ignored, carries no hold of ours. That is one renamed
 *       in its window, and one a killed daemon held. One whose name is not ignored may be a
 *       rename the interface watch has not told of yet: it keeps its hold for one more round.
 * POST: the hold of a card a port has, every latch, and every filter that is not our drop are as
 *       they were. A hold that would not come off is tried again in the next round. */
void reac_ptab_settle(struct reac_ptab *ps);

/* Read the links and put the drops where they belong. Touches no loop source, so it may be
 * called from the netlink watch's own callback: the hold goes on as the carrier goes away. */
void reac_ptab_links(struct reac_ptab *ps, uint64_t now);
/* The whole turn: links, what the ears heard, the policy, the drops, the read-back. */
void reac_ptab_poll(struct reac_ptab *ps, uint64_t now);

/* The daemon is about to take this link down itself (a wake edge). */
void reac_ptab_bounce(struct reac_ptab *ps, const char *ifname, uint64_t now);

/* A master another part of the daemon recognised on this segment, before it acts on it. */
void reac_ptab_heard(struct reac_ptab *ps, const char *ifname, const uint8_t mac[6],
                      enum reac_rival_kind kind);

/* May anything of ours transmit on this segment? 0 while its port is listening, when the
 * port or this VLAN is a Listener, and when the port could not be guarded at all. */
int  reac_ptab_may_send(struct reac_ptab *ps, const char *ifname);
/* May its master send past the launch queue, when the queue refuses because the system
 * clock was set back (libreac reac_pacer_launch_queue_bypass)? Not while a drop is on: a
 * frame past the queue is past the drop. */
int  reac_ptab_may_pass_queue(struct reac_ptab *ps, const char *ifname);
/* Is this segment a Listener: to be served as a tap and never driven? */
int  reac_ptab_silent(struct reac_ptab *ps, const char *ifname);
/* Is the kernel dropping what this port is asked to send? */
int  reac_ptab_blocked(struct reac_ptab *ps, const char *ifname);
/* Is it a Listener left without the drop because the machine's own network uses it? */
int  reac_ptab_hosts_own(struct reac_ptab *ps, const char *ifname);

/* What changed in `reac.port.*` since the last commit, for the roster node. */
int  reac_ptab_delta(struct reac_ptab *ps, struct reac_roster_kv *kv, int max);
void reac_ptab_commit(struct reac_ptab *ps, const struct reac_roster_kv *kv, int n);
void reac_ptab_forget(struct reac_ptab *ps);

/* The clean exit: every hold in this network namespace comes off, whoever has the card, and every
 * latch stays. */
void reac_ptab_close(struct reac_ptab *ps);

#endif
