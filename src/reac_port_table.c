// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>

/* See reac_port_table.h. */
#include "reac_port_table.h"
#include "reac_io_ready.h"
#include "reac_link_alias.h"
#include "reac_link_owner.h"
#include "reac_port_block.h"

#include <reac/transport/reac_ifscan.h>
#include <pipewire/pipewire.h>

#include <errno.h>
#include <net/if.h>
#include <stdio.h>
#include <string.h>

#define MS 1000000ull
/* A link we took down ourselves is back within the PHY's own negotiation. After this it is
 * somebody else's edge: a cable moved while it was down. */
#define OUR_EDGE_NS (10000ull * MS)
/* The alias of a port the operator released, so the root half forgets it. */
#define RELEASED_ALIAS "reac-pw:released"
/* One pass for the cards the conf ignores, and one more for a name the interface watch had not
 * told of yet: a rename is in its queue by the time the kernel answers for the filter. */
#define SWEEP_PASSES 2

static const char *vlan_of(uint16_t vid, char out[16])
{
	if (vid)
		snprintf(out, 16, "VLAN %u", (unsigned)vid);
	else
		snprintf(out, 16, "untagged");
	return out;
}

static void mac_text(const uint8_t m[6], char out[18])
{
	snprintf(out, 18, "%02x:%02x:%02x:%02x:%02x:%02x", m[0], m[1], m[2], m[3], m[4], m[5]);
}

void reac_ptab_open(struct reac_ptab *ps, const struct reac_ptab_host *host)
{
	memset(ps, 0, sizeof *ps);
	ps->host = *host;
	ps->open = 1;
	ps->sweep = SWEEP_PASSES;                /* what a killed daemon left */
}

static void on_ear(void *data, int fd, uint32_t mask)
{
	struct reac_ptab *ps = data;
	if (!reac_io_ready(mask))
		return;
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	for (int i = 0; i < REAC_PTAB_MAX; i++)
		if (ps->port[i].name[0] && ps->port[i].ear.fd == fd)
			reac_port_ear_drain(&ps->port[i].ear, ps->host.own,
			                    (uint64_t)ts.tv_sec * 1000 * MS + (uint64_t)ts.tv_nsec);
}

static void ear_shut(struct reac_ptab *ps, struct reac_ptab_port *p)
{
	if (p->io)
		pw_loop_destroy_source(ps->host.loop, p->io);
	p->io = NULL;
	reac_port_ear_close(&p->ear);
}

static void ear_open(struct reac_ptab *ps, struct reac_ptab_port *p)
{
	uint8_t mac[6] = { 0 };
	const int r = reac_port_ear_open(&p->ear, p->name, mac);
	if (r == 0 && ps->host.loop)
		p->io = pw_loop_add_io(ps->host.loop, p->ear.fd, SPA_IO_IN, false, on_ear, ps);
	if (r != 0 && !p->ear_said) {
		p->ear_said = 1;
		fprintf(stderr, "reac-pw: [%s] this port cannot be listened to (%s), so nothing is "
		        "sent on it or on any VLAN of it\n", p->name, strerror(-r));
	}
	if (r == 0)
		p->ear_said = 0;
}

static void silence_starts(struct reac_ptab_port *p)
{
	/* The base is read one poll later: a frame already queued when the drop went in left
	 * before the port was silent, not after. */
	p->base_wait = 1;
	p->have_base = 0;
	p->sent = p->sent_before = p->dropped = 0;
	p->lost = 0;
}

/* A netdev by this name we have not met: what the kernel remembers of it, and the setting. */
static void port_meet(struct reac_ptab *ps, struct reac_ptab_port *p,
                      const struct reac_port_link *l, uint64_t now)
{
	const int again = p->ifindex != 0;       /* a replug: the daemon's own memory rules */
	p->ifindex = l->ifindex;
	p->present = 1;
	p->latch_on = p->hold_on = 0;
	if (!again) {
		reac_port_guard_init(&p->guard, reac_segconf_port_setting(ps->host.conf, p->name));
		p->said_state = REAC_PORT_LISTENING;
		if (p->guard.state == REAC_PORT_IS_LISTENER)
			silence_starts(p);
	} else {
		reac_port_guard_link(&p->guard, 0, 0, now);
	}
	/* A replugged Listener is a new netdev and its counter starts at nothing, so whatever
	 * is on it by now left a port that was already silent. */
	if (again && p->guard.state == REAC_PORT_IS_LISTENER) {
		p->base_wait = 0;
		p->base_tx = 0;
		p->have_base = 1;
		p->sent_before = p->sent;
	}
	ear_shut(ps, p);
	ear_open(ps, p);
}

static int seg_find(const struct reac_ptab *ps, const char *ifname)
{
	for (int i = 0; i < ps->n_seg; i++)
		if (strcmp(ps->seg[i].name, ifname) == 0)
			return i;
	return -1;
}

static struct reac_ptab_port *port_named(struct reac_ptab *ps, const char *name, int make)
{
	struct reac_ptab_port *spare = NULL;
	for (int i = 0; i < REAC_PTAB_MAX; i++) {
		struct reac_ptab_port *p = &ps->port[i];
		if (p->name[0] && strcmp(p->name, name) == 0)
			return p;
		if (!p->name[0] && (!spare || spare->name[0]))
			spare = p;
		/* Full: a port that is gone and holds nothing the operator should know. */
		else if (!spare && !p->present && p->guard.state != REAC_PORT_IS_LISTENER)
			spare = p;
	}
	if (!make || !spare) {
		if (make && !ps->full_said++)
			fprintf(stderr, "reac-pw: [%s] more than %d physical ports: this one is not "
			        "guarded, so nothing is sent on it\n", name, REAC_PTAB_MAX);
		return NULL;
	}
	ear_shut(ps, spare);
	memset(spare, 0, sizeof *spare);
	spare->ear.fd = -1;
	snprintf(spare->name, sizeof spare->name, "%s", name);
	return spare;
}

static void port_apply(struct reac_ptab *ps, struct reac_ptab_port *p, int read_back);

void reac_ptab_see(struct reac_ptab *ps, const char *ifname, uint64_t now)
{
	struct reac_port_link l;
	char port[IF_NAMESIZE];
	if (!ps->open || reac_ifscan_is_wireless(NULL, ifname))
		return;
	int s = seg_find(ps, ifname);
	/* Already met, and still the same netdev: one name lookup and out. */
	if (s >= 0 && ps->port[ps->seg[s].port].present &&
	    (int)if_nametoindex(ifname) == ps->seg[s].ifindex)
		return;
	if (reac_port_link_read(ifname, &l) != 0)
		return;
	const int ifindex = l.ifindex;
	const uint16_t vid = l.vid;
	snprintf(port, sizeof port, "%s", ifname);
	if (l.lower && (!if_indextoname((unsigned)l.lower, port) ||
	                reac_port_link_read(port, &l) != 0))
		return;
	struct reac_ptab_port *p = port_named(ps, port, 1);
	if (!p)
		return;
	if (s < 0) {
		if (ps->n_seg == REAC_PTAB_SEGMENTS) {
			/* Give up one whose netdev is gone. */
			for (int i = 0; i < ps->n_seg && s < 0; i++)
				if (!if_nametoindex(ps->seg[i].name))
					s = i;
			if (s < 0)
				return;
		} else {
			s = ps->n_seg++;
		}
		snprintf(ps->seg[s].name, sizeof ps->seg[s].name, "%s", ifname);
	}
	ps->seg[s].port = (int)(p - ps->port);
	ps->seg[s].vid = vid;
	ps->seg[s].ifindex = ifindex;
	/* A VLAN drop a crashed run left behind belongs to nobody now. */
	if (vid && reac_port_block_read(ifindex, REAC_PORT_BLOCK_LATCH, NULL) == 1)
		reac_port_block_set(ifindex, REAC_PORT_BLOCK_LATCH, 0);
	if (!p->present || p->ifindex != l.ifindex) {
		port_meet(ps, p, &l, now);
		reac_port_guard_link(&p->guard, l.carrier, 0, now);
		port_apply(ps, p, 1);
	}
}

void reac_ptab_see_declared(struct reac_ptab *ps, uint64_t now)
{
	for (int i = 0; i < ps->host.conf->n_ports; i++)
		if (reac_segconf_port_setting(ps->host.conf, ps->host.conf->port[i].name) !=
		    REAC_PORT_AUTO)
			reac_ptab_see(ps, ps->host.conf->port[i].name, now);
}

static struct reac_ptab_vlan *vlan_find(struct reac_ptab_port *p, uint16_t vid)
{
	for (int i = 0; i < p->n_vlan; i++)
		if (p->vlan[i].vid == vid)
			return &p->vlan[i];
	return NULL;
}

static void block_failed_say(const char *name, int want, int r, const char *then)
{
	fprintf(stderr, "reac-pw: [%s] the kernel's drop could not be %s (%s)%s\n",
	        name, want ? "installed" : "removed", strerror(-r), then);
}

/* Put one drop where it is wanted, and remember what the kernel says. */
static void drop_want(struct reac_ptab_port *p, enum reac_port_block which, int want, int *is,
                      int read_back, uint64_t *packets)
{
	if (read_back || want != *is) {
		const int r = reac_port_block_read(p->ifindex, which, packets);
		if (want && *is && r == 0) {
			p->lost++;
			fprintf(stderr, "reac-pw: [%s] the kernel's drop was taken off this silent "
			        "port by something else: putting it back\n", p->name);
		}
		*is = r == 1;
	}
	if (want == *is)
		return;
	const int r = reac_port_block_set(p->ifindex, which, want);
	if (r == 0) {
		*is = want;
		p->block_err = 0;
	} else {
		if (p->block_err != r)
			block_failed_say(p->name, want, r,
			                 want ? ": reac-pw itself still sends nothing here" : "");
		p->block_err = r;
	}
}

/* A LATCH WE DID NOT PUT THERE, on a port that is not a Listener here: a crashed run's, or
 * the root half's, which works from its own list and may reach a new netdev after we have met
 * it. It is this port's memory and is obeyed at whatever moment it is found, except by a port
 * set `free` and after a release of our own, which are both newer than any list. */
static void latch_found(struct reac_ptab_port *p, const char *alias)
{
	enum reac_port_reason why;
	struct reac_port_master m;
	int have, damaged;
	if (p->guard.state == REAC_PORT_IS_LISTENER) {
		p->released = 0;
		return;
	}
	const int marked = reac_port_latch_parse(alias, &why, &m, &have, &damaged);
	const int drop = reac_port_block_read(p->ifindex, REAC_PORT_BLOCK_LATCH, NULL) == 1;
	if (p->released || (!marked && !drop))
		return;
	/* A drop with no mark (a port the operator named has no room for one) is a latch. */
	reac_port_guard_restore(&p->guard, marked ? why : REAC_PORT_WHY_HEARD,
	                        marked && have ? &m : NULL);
	if (p->guard.state != REAC_PORT_IS_LISTENER) {
		p->released = 1;
		return;
	}
	p->latch_on = drop;
	silence_starts(p);
	fprintf(stderr, "reac-pw: [%s] this port was a Listener before and still is one: it sends "
	        "nothing\n", p->name);
}

/* The machine's own network is on this port, or may be: a drop would cut the machine off. */
static void port_owner(struct reac_ptab_port *p, const char *alias)
{
	const int r = reac_link_port_in_use(p->name);
	/* REMEMBERED: an address goes with the cable or the lease, and has to be able to come
	 * back. A failed read counts now and is not remembered. */
	if (r == 1)
		p->host = 1;
	/* Before its first address, NetworkManager's word is all there is; a wire we marked is
	 * one of ours, whatever it was before. */
	p->in_use = p->host || r < 0 ||
	            (strncmp(alias, "reac-pw:", 8) != 0 && reac_link_nm_managed(p->ifindex));
}

static void latch_text(struct reac_ptab_port *p, const char *have)
{
	char want[64];
	const int latched = strncmp(have, REAC_PORT_LISTENER_ALIAS,
	                            sizeof REAC_PORT_LISTENER_ALIAS - 1) == 0;
	snprintf(p->host_alias, sizeof p->host_alias, "%s",
	         strncmp(have, "reac-pw:", 8) != 0 ? have : "");
	/* THE MACHINE'S OWN NETWORK PORT IS NOT MARKED: a `reac-pw:` alias takes the port away
	 * from NetworkManager (reac-pw-nm-unmanaged), and this one was left open on purpose. */
	if (p->guard.state == REAC_PORT_IS_LISTENER && !p->latch_on && p->in_use)
		return;
	if (p->guard.state == REAC_PORT_IS_LISTENER)
		reac_port_latch_format(&p->guard, want, sizeof want);
	else if (latched && p->released)
		snprintf(want, sizeof want, RELEASED_ALIAS);
	else
		return;
	if (!p->host_alias[0] && strcmp(have, want) != 0)
		reac_link_alias_write(p->name, want);
}

/* A master whose launch queue refuses sends past it, and past the drop. It goes on running
 * while its port listens, and for a moment after its port went silent. */
static void past_queue(struct reac_ptab *ps, const struct reac_ptab_port *p)
{
	for (int i = 0; ps->host.past_queue && i < ps->n_seg; i++)
		if (&ps->port[ps->seg[i].port] == p)
			ps->host.past_queue(ps->seg[i].name,
			                    reac_ptab_may_pass_queue(ps, ps->seg[i].name));
}

static void port_apply(struct reac_ptab *ps, struct reac_ptab_port *p, int read_back)
{
	if (!p->present)
		return;
	char alias[256] = "";
	const int read = read_back &&
	                 reac_link_alias_read(p->name, NULL, 0, alias, sizeof alias) == 0;
	if (read_back)
		port_owner(p, alias);
	if (read)
		latch_found(p, alias);
	const int silent = p->guard.state == REAC_PORT_IS_LISTENER;
	/* THE MACHINE'S OWN NETWORK PORT is only cut off when the operator asked for it by
	 * setting; a drop that is already there is not taken off for an address that came later. */
	const int latch = silent && (p->guard.setting == REAC_PORT_LISTENER || !p->in_use ||
	                             p->latch_on);
	const int hold = p->guard.state == REAC_PORT_LISTENING && !p->in_use;
	past_queue(ps, p);                       /* before a drop is on */
	/* On before off: there is no instant with neither. */
	uint64_t n = p->dropped;
	if (latch) {
		drop_want(p, REAC_PORT_BLOCK_LATCH, 1, &p->latch_on, read_back, &n);
		drop_want(p, REAC_PORT_BLOCK_HOLD, 0, &p->hold_on, read_back, NULL);
	} else {
		drop_want(p, REAC_PORT_BLOCK_HOLD, hold, &p->hold_on, read_back, NULL);
		/* Only one of ours comes off: one that appeared since it was looked for is
		 * latch_found's to judge at the next read. */
		if (p->latch_on || p->released)
			drop_want(p, REAC_PORT_BLOCK_LATCH, 0, &p->latch_on, read_back, NULL);
	}
	if (silent)
		p->dropped = n;
	if (read)
		latch_text(p, alias);
	/* A VLAN silenced on its own carries the drop itself, where it has a netdev. */
	for (int i = 0; read_back && i < ps->n_seg; i++) {
		if (&ps->port[ps->seg[i].port] != p || !ps->seg[i].vid)
			continue;
		const int want = vlan_find(p, ps->seg[i].vid) != NULL;
		const int is = reac_port_block_read(ps->seg[i].ifindex, REAC_PORT_BLOCK_LATCH, NULL);
		ps->seg[i].drop_on = is == 1;
		if (is >= 0 && is != want &&
		    reac_port_block_set(ps->seg[i].ifindex, REAC_PORT_BLOCK_LATCH, want) == 0)
			ps->seg[i].drop_on = want;
	}
	past_queue(ps, p);                       /* after a drop is off */
}

static void port_link(struct reac_ptab *ps, struct reac_ptab_port *p, uint64_t now)
{
	struct reac_port_link l;
	if (!p->name[0])
		return;
	if (reac_port_link_read(p->name, &l) != 0 || l.ifindex != p->ifindex) {
		if (p->present) {
			p->present = 0;
			p->latch_on = p->hold_on = 0;
			ps->sweep = SWEEP_PASSES;        /* gone, or renamed with its hold */
			reac_port_guard_link(&p->guard, 0, 0, now);
			reac_port_ear_forget(&p->ear);
		}
		return;
	}
	const int ours = p->ours_until_ns && now < p->ours_until_ns;
	if (l.carrier != p->guard.up) {
		reac_port_guard_link(&p->guard, l.carrier, ours, now);
		if (l.carrier || !ours)
			p->ours_until_ns = 0;
		if (!l.carrier && !ours)
			reac_port_ear_forget(&p->ear);
	}
	/* WHAT LEFT SINCE IT WENT SILENT, from the kernel's own counter. */
	if (p->guard.state != REAC_PORT_IS_LISTENER)
		return;
	if (p->base_wait) {
		p->base_wait = 0;
		p->base_tx = l.tx_packets;
		p->have_base = 1;
	} else if (p->have_base) {
		if (l.tx_packets < p->base_tx) {         /* the counter started over */
			p->base_tx = l.tx_packets;
			p->sent_before = p->sent;
		}
		p->sent = p->sent_before + l.tx_packets - p->base_tx;
	}
}

void reac_ptab_links(struct reac_ptab *ps, uint64_t now)
{
	for (int i = 0; ps->open && i < REAC_PTAB_MAX; i++) {
		struct reac_ptab_port *p = &ps->port[i];
		const int base = p->base_wait;
		p->base_wait = 0;                        /* the poll's business, not an edge's */
		port_link(ps, p, now);
		p->base_wait = base;
		port_apply(ps, p, 0);
	}
}

/* Named by the operator, or not ignored, itself or by a VLAN that is on it now. */
static int port_ours(const struct reac_ptab *ps, const struct reac_ptab_port *p)
{
	const struct reac_segconf *c = ps->host.conf;
	if (reac_segconf_port_setting(c, p->name) != REAC_PORT_AUTO ||
	    !reac_segconf_ignored(c, p->name))
		return 1;
	for (int i = 0; i < ps->n_seg; i++)
		if (&ps->port[ps->seg[i].port] == p && ps->seg[i].vid &&
		    !reac_segconf_ignored(c, ps->seg[i].name) &&
		    (int)if_nametoindex(ps->seg[i].name) == ps->seg[i].ifindex)
			return 1;
	return 0;
}

/* Take our hold off every card no port has; `all`: off every card. Returns how many are left. */
static int holds_sweep(struct reac_ptab *ps, int all)
{
	struct if_nameindex *ifs = if_nameindex();
	int left = ifs == NULL;
	for (int i = 0; ifs && ifs[i].if_index; i++) {
		const int ifindex = (int)ifs[i].if_index;
		int owned = 0;
		for (int k = 0; k < REAC_PTAB_MAX; k++)
			owned |= ps->port[k].present && ps->port[k].ifindex == ifindex;
		if (!all && (owned || (ps->sweep > 1 &&
		                       !reac_segconf_ignored(ps->host.conf, ifs[i].if_name))))
			continue;
		const int is = reac_port_block_read(ifindex, REAC_PORT_BLOCK_HOLD, NULL);
		left += is < 0 && is != -ENODEV;         /* not known: asked again */
		if (is != 1)
			continue;
		const int r = reac_port_block_set(ifindex, REAC_PORT_BLOCK_HOLD, 0);
		if (r != 0) {
			left++;
			if (!ps->sweep_said++)
				block_failed_say(ifs[i].if_name, 0, r, ": trying again");
		} else if (!owned) {
			fprintf(stderr, "reac-pw: [%s] our hold was still on this card and is taken "
			        "off: it is not a port of ours\n", ifs[i].if_name);
		}
	}
	if (ifs)
		if_freenameindex(ifs);
	return left;
}

void reac_ptab_settle(struct reac_ptab *ps)
{
	if (!ps->open)
		return;
	for (int i = 0; i < REAC_PTAB_MAX; i++) {
		struct reac_ptab_port *p = &ps->port[i];
		if (!p->name[0])
			continue;
		/* ONLY IN ITS WINDOW: that is what puts a hold on. A port that is past it, or a
		 * Listener, has none, and goes on as it is until its link changes. */
		if (p->present && p->guard.state == REAC_PORT_LISTENING && !port_ours(ps, p)) {
			p->present = 0;
			p->latch_on = p->hold_on = 0;
			ps->sweep = SWEEP_PASSES;
		}
		/* The ear is on the card, whatever its name is now: it would go on hearing for a
		 * port that is gone. */
		if (!p->present && p->ear.fd >= 0)
			ear_shut(ps, p);
	}
	if (ps->sweep) {
		const int left = holds_sweep(ps, 0);
		if (ps->sweep > 1 || !left)
			ps->sweep--;
	}
	if (!ps->sweep)
		ps->sweep_said = 0;
}

static void say_silent(const struct reac_ptab_port *p, const char *what,
                       const struct reac_port_master *m, int conflict)
{
	char mac[18], v[16];
	mac_text(m->mac, mac);
	fprintf(stderr, "reac-pw: [%s] %s %s masters this wire (%s)%s: %s sends nothing from now "
	        "on%s\n", p->name, reac_rival_kind_name(m->kind), mac, vlan_of(m->vid, v),
	        conflict ? " and we were driving it" : "", what,
	        p->guard.setting == REAC_PORT_FREE
	            ? ", until that master is gone"
	            : ". `[port] listener = no` in " REAC_SEGCONF_FILE " releases the port");
}

/* A role the operator pinned that puts our frames on the wire. */
static int sends(enum reac_role_intent r)
{
	return r == REAC_ROLE_INTENT_MASTER || r == REAC_ROLE_INTENT_SLAVE ||
	       r == REAC_ROLE_INTENT_BOX;
}

/* The segment that is this VLAN of this port, as the conf and the daemon name it. */
static void segment_name(const struct reac_ptab *ps, const struct reac_ptab_port *p, uint16_t vid,
                         char out[32])
{
	snprintf(out, 32, vid ? "%s.%u" : "%s", p->name, (unsigned)vid);
	for (int i = 0; i < ps->n_seg; i++)
		if (&ps->port[ps->seg[i].port] == p && ps->seg[i].vid == vid)
			snprintf(out, 32, "%s", ps->seg[i].name);
}

/* Does the conf pin a segment of this port to a role that sends, on another VLAN than `vid`?
 * Asked of the conf and not of the segments met: right after a restart no box has enrolled,
 * and the VLAN may have no netdev yet. */
static int pinned_beside(const struct reac_ptab *ps, const struct reac_ptab_port *p, uint16_t vid)
{
	const struct reac_segconf *c = ps->host.conf;
	const size_t len = strlen(p->name);
	for (int i = 0; i < c->n; i++) {
		unsigned v = 0;
		int used = 0;
		const char *rest = c->seg[i].name + len;
		if (!c->seg[i].role_set || !sends(c->seg[i].role) ||
		    strncmp(c->seg[i].name, p->name, len) != 0)
			continue;
		if (*rest && (sscanf(rest, ".%4u%n", &v, &used) != 1 || rest[used]))
			continue;
		if (v != vid)
			return 1;
	}
	return 0;
}

/* One master heard on one VLAN of one port. */
static void master_heard(struct reac_ptab *ps, struct reac_ptab_port *p,
                         const struct reac_port_master *m, uint64_t now)
{
	struct reac_ptab_segment here = { 0 }, s;
	char name[32];
	segment_name(ps, p, m->vid, name);
	int other = pinned_beside(ps, p, m->vid);
	for (int i = 0; i < ps->n_seg; i++) {
		if (&ps->port[ps->seg[i].port] != p || ps->seg[i].vid == m->vid)
			continue;
		ps->host.segment(ps->seg[i].name, &s);
		other |= s.enrolled || sends(s.intent);
	}
	ps->host.segment(name, &here);
	const struct reac_port_heard w = { .setting = p->guard.setting, .intent = here.intent,
	                                   .vid = m->vid, .other_ours = other };
	struct reac_ptab_vlan *v = vlan_find(p, m->vid);
	switch (reac_port_policy_on_master(&w)) {
	case REAC_PORT_SILENCE_PORT:
		if (reac_port_guard_latch(&p->guard, m, here.driving || (v && v->conflict))) {
			silence_starts(p);
			say_silent(p, "the port, with every VLAN on it,", m, here.driving);
		}
		return;
	case REAC_PORT_SILENCE_VLAN:
		if (v) {
			v->latched = 1;
			return;
		}
		break;
	case REAC_PORT_PERMIT:
		if (p->guard.setting != REAC_PORT_FREE || (!here.driving && !v))
			return;
		/* A SECOND MASTER ON A PORT SET `free`: said, and not latched. An unpinned
		 * segment yields by the watch it already has, and a box is joined; one pinned
		 * master would drive over a desk, so it stands aside while that desk is there. */
		p->free_conflict_ns = now;
		p->free_conflict = *m;
		if (v || here.intent != REAC_ROLE_INTENT_MASTER || m->kind != REAC_RIVAL_DESK)
			return;
		break;
	}
	if (p->n_vlan == REAC_PTAB_VLANS) {
		/* No room to silence one: silence them all rather than none. */
		if (reac_port_guard_latch(&p->guard, m, here.driving))
			silence_starts(p);
		return;
	}
	v = &p->vlan[p->n_vlan++];
	*v = (struct reac_ptab_vlan){ .vid = m->vid, .latched = p->guard.setting != REAC_PORT_FREE,
	                               .conflict = here.driving, .master = *m };
	say_silent(p, m->vid ? "that VLAN" : "the untagged segment", m, here.driving);
}

static void port_poll(struct reac_ptab *ps, struct reac_ptab_port *p, uint64_t now, int second)
{
	const enum reac_port_setting set = reac_segconf_port_setting(ps->host.conf, p->name);
	if (set != p->guard.setting) {
		fprintf(stderr, "reac-pw: [%s] the port is set `%s` (it was `%s`)\n", p->name,
		        reac_port_setting_name(set), reac_port_setting_name(p->guard.setting));
		const int was = p->guard.state == REAC_PORT_IS_LISTENER;
		reac_port_guard_set(&p->guard, set, now);
		if (was && p->guard.state != REAC_PORT_IS_LISTENER)
			p->released = 1;
		if (!was && p->guard.state == REAC_PORT_IS_LISTENER)
			silence_starts(p);
		/* Released, or heard afresh: neither carries a VLAN's old verdict. */
		if (set != REAC_PORT_LISTENER && p->guard.state != REAC_PORT_IS_LISTENER)
			p->n_vlan = 0;
		p->free_conflict_ns = 0;
	}
	if (p->ear.fd < 0 && p->present && second)
		ear_open(ps, p);
	reac_port_ear_drain(&p->ear, ps->host.own, now);
	struct reac_port_master m[REAC_PORT_EAR_VIDS];
	int undecided = 0;
	const int n = reac_port_ear_masters(&p->ear, now, m, REAC_PORT_EAR_VIDS, &undecided);
	for (int i = 0; i < n; i++)
		master_heard(ps, p, &m[i], now);
	/* A VLAN that only stood aside comes back when its master is no longer heard. */
	for (int i = 0; i < p->n_vlan; i++) {
		int here = p->vlan[i].latched;
		for (int k = 0; k < n; k++)
			here |= m[k].vid == p->vlan[i].vid;
		if (!here)
			p->vlan[i--] = p->vlan[--p->n_vlan];
	}
	if (p->free_conflict_ns && now - p->free_conflict_ns > 2 * REAC_DISCO_STALE_NS)
		p->free_conflict_ns = 0;
	/* A port that cannot be heard, or not all of it, is never cleared. */
	p->crowded = reac_port_ear_crowded(&p->ear, now);
	reac_port_guard_step(&p->guard, undecided || p->crowded || p->ear.fd < 0, now);
	if (p->guard.state != p->said_state) {
		if (p->guard.state == REAC_PORT_CLEAR)
			fprintf(stderr, "reac-pw: [%s] no master heard in %llu s, untagged or on any "
			        "VLAN: the port may send\n", p->name,
			        (unsigned long long)(REAC_PORT_WINDOW_NS / (1000 * MS)));
		else if (p->guard.state == REAC_PORT_LISTENING)
			fprintf(stderr, "reac-pw: [%s] listening before anything is sent on this port "
			        "or its VLANs\n", p->name);
		else if (p->guard.reason == REAC_PORT_WHY_SET)
			fprintf(stderr, "reac-pw: [%s] this port is a Listener by its setting: it "
			        "sends nothing\n", p->name);
		p->said_state = p->guard.state;
	}
	port_apply(ps, p, second);
}

void reac_ptab_poll(struct reac_ptab *ps, uint64_t now)
{
	if (!ps->open)
		return;
	const int second = ps->polls++ % 5 == 0;
	if (second)
		ps->keeper = reac_port_keeper_running();
	for (int i = 0; i < REAC_PTAB_MAX; i++) {
		if (!ps->port[i].name[0])
			continue;
		port_link(ps, &ps->port[i], now);
		port_poll(ps, &ps->port[i], now, second);
	}
}

static struct reac_ptab_port *port_of(struct reac_ptab *ps, const char *ifname, uint16_t *vid)
{
	const int s = seg_find(ps, ifname);
	if (s < 0)
		return NULL;
	*vid = ps->seg[s].vid;
	return &ps->port[ps->seg[s].port];
}

void reac_ptab_bounce(struct reac_ptab *ps, const char *ifname, uint64_t now)
{
	uint16_t vid;
	struct reac_ptab_port *p = port_of(ps, ifname, &vid);
	/* A VLAN netdev taken down moves no carrier of the port's. */
	if (p && !vid)
		p->ours_until_ns = now + OUR_EDGE_NS;
}

void reac_ptab_heard(struct reac_ptab *ps, const char *ifname, const uint8_t mac[6],
                      enum reac_rival_kind kind)
{
	uint16_t vid;
	struct reac_ptab_port *p = port_of(ps, ifname, &vid);
	if (!p)
		return;
	struct reac_port_master m = { .vid = vid, .kind = kind };
	memcpy(m.mac, mac, 6);
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	master_heard(ps, p, &m, (uint64_t)ts.tv_sec * 1000 * MS + (uint64_t)ts.tv_nsec);
	port_apply(ps, p, 0);
}

int reac_ptab_may_send(struct reac_ptab *ps, const char *ifname)
{
	uint16_t vid;
	if (!ps->open)
		return 1;                   /* nothing is heard, so nothing is guarded: --live */
	const struct reac_ptab_port *p = port_of(ps, ifname, &vid);
	if (!p)
		return reac_ifscan_is_wireless(NULL, ifname);   /* never watched, as before */
	return p->present && reac_port_guard_may_send(&p->guard) &&
	       !vlan_find((struct reac_ptab_port *)p, vid);
}

int reac_ptab_may_pass_queue(struct reac_ptab *ps, const char *ifname)
{
	const int s = ps->open ? seg_find(ps, ifname) : -1;
	const struct reac_ptab_port *p = s < 0 ? NULL : &ps->port[ps->seg[s].port];
	return reac_ptab_may_send(ps, ifname) &&
	       !(p && (p->latch_on || p->hold_on || ps->seg[s].drop_on));
}

int reac_ptab_silent(struct reac_ptab *ps, const char *ifname)
{
	uint16_t vid;
	struct reac_ptab_port *p = ps->open ? port_of(ps, ifname, &vid) : NULL;
	return p && (p->guard.state == REAC_PORT_IS_LISTENER || vlan_find(p, vid));
}

int reac_ptab_blocked(struct reac_ptab *ps, const char *ifname)
{
	uint16_t vid;
	const struct reac_ptab_port *p = ps->open ? port_of(ps, ifname, &vid) : NULL;
	return p && (p->latch_on || p->hold_on);
}

int reac_ptab_hosts_own(struct reac_ptab *ps, const char *ifname)
{
	uint16_t vid;
	const struct reac_ptab_port *p = ps->open ? port_of(ps, ifname, &vid) : NULL;
	return p && p->guard.state == REAC_PORT_IS_LISTENER && p->in_use && !p->latch_on;
}

/* ---- WHAT THE CONSOLE READS ---------------------------------------------------------- */

/* A segment pinned `master` that a heard master silenced: its pin does nothing, and only the
 * operator can say which of the two is meant. NULL, or the segment's name in `seg`. */
static const char *pin_silenced(const struct reac_ptab *ps, const struct reac_ptab_port *p,
                                const struct reac_port_master **m, char seg[32])
{
	struct reac_ptab_segment s;
	if (p->guard.setting != REAC_PORT_AUTO)
		return NULL;
	*m = NULL;
	if (p->guard.state == REAC_PORT_IS_LISTENER) {
		if (p->guard.have_master)
			*m = &p->guard.master;
		for (int i = 0; i < ps->n_seg; i++) {
			if (&ps->port[ps->seg[i].port] != p)
				continue;
			ps->host.segment(ps->seg[i].name, &s);
			if (s.intent == REAC_ROLE_INTENT_MASTER) {
				snprintf(seg, 32, "%s", ps->seg[i].name);
				return seg;
			}
		}
		return NULL;
	}
	for (int i = 0; i < p->n_vlan; i++) {
		segment_name(ps, p, p->vlan[i].vid, seg);
		ps->host.segment(seg, &s);
		*m = &p->vlan[i].master;
		if (s.intent == REAC_ROLE_INTENT_MASTER)
			return seg;
	}
	return NULL;
}

/* What is wrong with this port: one word for the console, one sentence for a person. */
static const char *port_fault(const struct reac_ptab *ps, const struct reac_ptab_port *p,
                              char *out, size_t cap)
{
	char mac[18], v[16];
	const struct reac_port_master *m = NULL;
	int stands = 0;
	const int silent = p->guard.state == REAC_PORT_IS_LISTENER;
	if (silent && p->in_use && !p->latch_on && p->guard.setting != REAC_PORT_LISTENER) {
		/* The host's own frames leave a port that was left open for them. */
		snprintf(out, cap, p->host
		         ? "the machine's own network is on this port: reac-pw is silent, other "
		           "programs are not"
		         : "NetworkManager manages this port, so only reac-pw is silent. Set it to "
		           "Listener if it is a REAC wire");
		return "host-network";
	}
	if (silent) {
		if (p->have_base && p->sent) {
			snprintf(out, cap, "%llu frame%s left this silent port, counted since reac-pw "
			         "started", (unsigned long long)p->sent, p->sent == 1 ? "" : "s");
			return "sent";
		}
		if (!p->latch_on && p->block_err) {
			snprintf(out, cap, "the kernel's drop is missing: %s",
			         strerror(-p->block_err));
			return "drop-missing";
		}
		if (p->lost) {
			snprintf(out, cap, "the kernel's drop was removed %u time%s and put back",
			         p->lost, p->lost == 1 ? "" : "s");
			return "drop-lost";
		}
		if (p->guard.reason == REAC_PORT_WHY_CONFLICT)
			m = &p->guard.master;
	}
	for (int i = 0; !m && i < p->n_vlan; i++)
		if (p->vlan[i].conflict)
			m = &p->vlan[i].master;
	if (!m && p->free_conflict_ns) {
		m = &p->free_conflict;
		stands = 1;
	}
	if (!m) {
		char seg[32];
		if (pin_silenced(ps, p, &m, seg)) {
			if (m)
				mac_text(m->mac, mac);
			snprintf(out, cap, "%.15s is set to master, but %s%s%s%s masters this wire. "
			         "Free releases the port", seg, m ? mac : "another device",
			         m ? " (" : "", m ? vlan_of(m->vid, v) : "", m ? ")" : "");
			return "pinned-master";
		}
		if (p->crowded) {
			snprintf(out, cap, "more than %d VLANs are in use on this port, so a master on "
			         "one of them may go unheard", REAC_PORT_EAR_VIDS - 1);
			return "crowded";
		}
		if (silent && !ps->keeper) {
			snprintf(out, cap, "reac-pw-listener is not running: this port may send after "
			         "a reboot or a replug");
			return "keeper-stopped";
		}
		if (silent && p->host_alias[0]) {
			snprintf(out, cap, "the interface has its own alias \"%.24s\": not kept "
			         "silent over a reboot or a replug", p->host_alias);
			return "not-kept";
		}
		snprintf(out, cap, "none");
		return "none";
	}
	mac_text(m->mac, mac);
	snprintf(out, cap, "a second master, %s (%s), where we were driving%s", mac,
	         vlan_of(m->vid, v), stands ? "" : ": we stopped");
	return "second-master";
}

/* The one master the row names: a second one first, so `fault` and `master` agree. */
static const struct reac_port_master *port_master(const struct reac_ptab_port *p)
{
	if (p->guard.state == REAC_PORT_IS_LISTENER && p->guard.have_master)
		return &p->guard.master;
	for (int i = 0; i < p->n_vlan; i++)
		if (p->vlan[i].conflict)
			return &p->vlan[i].master;
	if (p->free_conflict_ns)
		return &p->free_conflict;
	return p->n_vlan ? &p->vlan[0].master : NULL;
}

static void put(struct reac_roster_kv *kv, int *n, int max, int i, const char *field,
                const char *val)
{
	if (*n >= max)
		return;
	memset(&kv[*n], 0, sizeof kv[*n]);
	if (i < 0)
		snprintf(kv[*n].key, sizeof kv[*n].key, "reac.port.%s", field);
	else
		snprintf(kv[*n].key, sizeof kv[*n].key, "reac.port.%d.%s", i, field);
	snprintf(kv[(*n)++].val, sizeof kv[0].val, "%s", val);
}

static int ports_kv(const struct reac_ptab *ps, struct reac_roster_kv *kv, int max)
{
	int n = 0, i = 0;
	char b[112], v[16];
	for (int k = 0; k < REAC_PTAB_MAX; k++) {
		const struct reac_ptab_port *p = &ps->port[k];
		if (!p->name[0])
			continue;
		const int silent = p->guard.state == REAC_PORT_IS_LISTENER;
		const struct reac_port_master *m = port_master(p);
		put(kv, &n, max, i, "name", p->name);
		put(kv, &n, max, i, "setting", reac_port_setting_name(p->guard.setting));
		put(kv, &n, max, i, "state",
		    !p->present ? (silent ? "listener" : "absent")
		    : !silent && p->n_vlan ? "vlan-listener" : reac_port_state_name(p->guard.state));
		put(kv, &n, max, i, "reason", reac_port_reason_name(p->guard.reason));
		if (m)
			mac_text(m->mac, b);
		put(kv, &n, max, i, "master", m ? b : "none");
		if (m)
			snprintf(v, sizeof v, "%u", (unsigned)m->vid);
		put(kv, &n, max, i, "vlan", m ? v : "none");
		put(kv, &n, max, i, "kind", m ? reac_rival_kind_name(m->kind) : "none");
		/* `host`: a silent port the machine's own network is on, left open on purpose. */
		put(kv, &n, max, i, "block",
		    !p->present ? "none" : p->latch_on ? "drop" : p->hold_on ? "hold"
		    : silent && p->in_use && p->guard.setting != REAC_PORT_LISTENER ? "host" : "none");
		if (silent && p->have_base)
			snprintf(b, sizeof b, "%llu", (unsigned long long)p->sent);
		put(kv, &n, max, i, "sent", silent && p->have_base ? b : "none");
		snprintf(b, sizeof b, "%llu", (unsigned long long)p->dropped);
		put(kv, &n, max, i, "dropped", silent && p->latch_on ? b : "none");
		put(kv, &n, max, i, "fault", port_fault(ps, p, b, sizeof b));
		put(kv, &n, max, i, "fault.text", b);
		i++;
	}
	snprintf(b, sizeof b, "%d", i);
	put(kv, &n, max, -1, "n", b);
	return n;
}

int reac_ptab_delta(struct reac_ptab *ps, struct reac_roster_kv *kv, int max)
{
	static struct reac_roster_kv all[REAC_PTAB_KV_MAX];
	if (!ps->open)
		return 0;
	const int n = ports_kv(ps, all, REAC_PTAB_KV_MAX);
	int out = 0;
	for (int i = 0; i < n; i++) {
		int same = 0;
		for (int k = 0; k < ps->n_said && !same; k++)
			same = strcmp(ps->said[k].key, all[i].key) == 0 &&
			       strcmp(ps->said[k].val, all[i].val) == 0;
		if (!same && out < max)
			kv[out++] = all[i];
	}
	return out;
}

void reac_ptab_commit(struct reac_ptab *ps, const struct reac_roster_kv *kv, int n)
{
	for (int i = 0; i < n; i++) {
		int k = 0;
		while (k < ps->n_said && strcmp(ps->said[k].key, kv[i].key) != 0)
			k++;
		if (k == REAC_PTAB_KV_MAX)
			continue;
		ps->said[k] = kv[i];
		if (k == ps->n_said)
			ps->n_said++;
	}
}

void reac_ptab_forget(struct reac_ptab *ps)
{
	ps->n_said = 0;
}

void reac_ptab_close(struct reac_ptab *ps)
{
	for (int i = 0; ps->open && i < REAC_PTAB_MAX; i++) {
		struct reac_ptab_port *p = &ps->port[i];
		char alias[256];
		if (!p->name[0])
			continue;
		ear_shut(ps, p);
		if (!p->present)
			continue;
		if (reac_link_alias_read(p->name, NULL, 0, alias, sizeof alias) == 0 &&
		    strcmp(alias, RELEASED_ALIAS) == 0)
			reac_link_alias_write(p->name, "");
	}
	if (ps->open)
		holds_sweep(ps, 1);
	for (int i = 0; ps->open && i < ps->n_seg; i++)
		if (ps->seg[i].vid && vlan_find(&ps->port[ps->seg[i].port], ps->seg[i].vid))
			reac_port_block_set(ps->seg[i].ifindex, REAC_PORT_BLOCK_LATCH, 0);
	ps->open = 0;
}
