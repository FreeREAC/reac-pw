// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>

/* THE PORT TABLE'S DECISIONS (arbitration spec §2d), with the kernel, the ear and the clock
 * replaced at link time. tests/listener-port-sends-nothing.sh counts real frames; this one
 * reaches the orders and the failures that a real machine shows once a year. */
#include "reac_link_alias.h"
#include "reac_link_owner.h"
#include "reac_port_block.h"
#include "reac_port_table.h"

#include <errno.h>
#include <net/if.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL %s:%d ", __FILE__, __LINE__); \
	printf(__VA_ARGS__); printf("\n"); fails++; } } while (0)

#define MS 1000000ull
#define MARK "reac-pw:listener:heard:00:40:ab:c9:cc:03:14"
static const uint8_t DESK[6] = { 0x00, 0x40, 0xab, 0xc9, 0xcc, 0x03 };

/* ---- the machine ---- */
struct dev {
	char name[16], alias[256];
	int up, lower, in_use, managed, on[3], sets;
	uint16_t vid;
	uint64_t tx;
	struct reac_port_master master;
	int heard, crowded;
	int stuck;                       /* which drop on it cannot be taken off */
	int blind;                       /* its filters cannot be read */
	int late;                        /* the interface watch has not told of its name yet */
	int master_runs, past;           /* a master of ours; it may pass its launch queue */
};
static struct dev dev[41];
static int keeper;
static uint64_t now;

static struct dev *by_name(const char *n)
{
	for (int i = 1; i < 41; i++)
		if (dev[i].name[0] && !strcmp(dev[i].name, n))
			return &dev[i];
	return NULL;
}

unsigned if_nametoindex(const char *n)
{
	const struct dev *d = by_name(n);
	return d ? (unsigned)(d - dev) : 0;
}

char *if_indextoname(unsigned i, char out[IF_NAMESIZE])
{
	return i < 41 && dev[i].name[0] ? strcpy(out, dev[i].name) : NULL;
}

struct if_nameindex *if_nameindex(void)
{
	struct if_nameindex *all = calloc(41, sizeof *all);
	int n = 0;
	for (int i = 1; i < 41; i++)
		if (dev[i].name[0])
			all[n++] = (struct if_nameindex){ (unsigned)i, dev[i].name };
	return all;
}

void if_freenameindex(struct if_nameindex *all) { free(all); }

int reac_port_link_read(const char *n, struct reac_port_link *l)
{
	const struct dev *d = by_name(n);
	memset(l, 0, sizeof *l);
	if (!d)
		return -ENODEV;
	*l = (struct reac_port_link){ .ifindex = (int)(d - dev), .lower = d->lower, .vid = d->vid,
	                              .carrier = d->up, .tx_packets = d->tx };
	snprintf(l->alias, sizeof l->alias, "%s", d->alias);
	return 0;
}

/* A FRAME PAST THE LAUNCH QUEUE IS PAST THE DROP, so none goes on, and none is on, while a
 * master that sends through that netdev may pass its queue. */
static int leaks;

static void leak_look(void)
{
	for (int i = 1; i < 41; i++)
		if (dev[i].name[0] && dev[i].master_runs && dev[i].past)
			for (int d = i; d; d = dev[d].lower)
				leaks += dev[d].on[1] || dev[d].on[2];
}

int reac_port_block_set(int i, enum reac_port_block w, int on)
{
	if (dev[i].stuck == (int)w && !on)
		return -EPERM;
	if (on) {
		dev[i].on[w] = 1;
		leak_look();
	}
	dev[i].on[w] = on;
	dev[i].sets++;
	return 0;
}

int reac_port_block_read(int i, enum reac_port_block w, uint64_t *n)
{
	if (n)
		*n = 0;
	return dev[i].blind ? -EIO : dev[i].on[w];
}

int reac_link_alias_read(const char *n, char *k, size_t kn, char *a, size_t an)
{
	(void)k, (void)kn;
	const struct dev *d = by_name(n);
	if (!d)
		return -ENODEV;
	snprintf(a, an, "%s", d->alias);
	return 0;
}

int reac_link_alias_write(const char *n, const char *a)
{
	snprintf(by_name(n)->alias, sizeof dev[0].alias, "%s", a);
	return 0;
}

int reac_link_port_in_use(const char *n) { return by_name(n)->in_use; }
int reac_link_nm_managed(int i) { return dev[i].managed; }
int reac_port_keeper_running(void) { return keeper; }

int reac_port_ear_open(struct reac_port_ear *e, const char *port, const uint8_t mac[6])
{
	(void)mac;
	memset(e, 0, sizeof *e);
	e->fd = 1000 + (int)if_nametoindex(port);
	return 0;
}
void reac_port_ear_close(struct reac_port_ear *e) { e->fd = -1; }
void reac_port_ear_forget(struct reac_port_ear *e) { (void)e; }
void reac_port_ear_drain(struct reac_port_ear *e, const struct reac_own_macs *o, uint64_t t)
{
	(void)e, (void)o, (void)t;
}
int reac_port_ear_masters(struct reac_port_ear *e, uint64_t t, struct reac_port_master *out,
                          int max, int *undecided)
{
	(void)t, (void)max;
	*undecided = 0;
	if (e->fd < 1000 || !dev[e->fd - 1000].heard)
		return 0;
	out[0] = dev[e->fd - 1000].master;
	return 1;
}
int reac_port_ear_crowded(const struct reac_port_ear *e, uint64_t t)
{
	(void)t;
	return e->fd >= 1000 && dev[e->fd - 1000].crowded;
}

/* ---- the daemon ---- */
static struct reac_ptab ps;
static struct reac_segconf conf;
static struct reac_ptab_segment doing;   /* what every pinned-nowhere segment is doing */

static void segment(const char *name, struct reac_ptab_segment *out)
{
	*out = doing;
	if (!reac_segconf_role(&conf, name, &out->intent))
		out->intent = REAC_ROLE_INTENT_AUTO;
}

static void past_queue(const char *name, int allowed)
{
	struct dev *d = by_name(name);
	if (d)
		d->past = allowed;
}

/* A master opens where the port may send, and goes on until it is closed: here never. */
static void masters_open(void)
{
	for (int i = 1; i < 41; i++)
		if (dev[i].name[0] && !dev[i].master_runs && reac_ptab_may_send(&ps, dev[i].name)) {
			dev[i].master_runs = 1;
			dev[i].past = reac_ptab_may_pass_queue(&ps, dev[i].name);
		}
}

static void set_conf(const char *text)
{
	reac_segconf_init(&conf);
	reac_segconf_parse(&conf, text);
}

static struct dev *plug(int i, const char *name)
{
	memset(&dev[i], 0, sizeof dev[i]);
	snprintf(dev[i].name, sizeof dev[i].name, "%s", name);
	dev[i].up = 1;
	return &dev[i];
}

static struct dev *vlan(int i, const char *name, int lower, uint16_t vid)
{
	struct dev *d = plug(i, name);
	d->lower = lower;
	d->vid = vid;
	return d;
}

/* What the root half's --apply does to a listed port. */
static void apply(struct dev *d, const char *mark)
{
	if (!strcmp(d->alias, "reac-pw:released"))
		return;
	d->on[REAC_PORT_BLOCK_LATCH] = 1;
	if (!d->alias[0])
		snprintf(d->alias, sizeof d->alias, "%s", mark);
}

static void hears(struct dev *d, uint16_t vid)
{
	d->heard = 1;
	d->master = (struct reac_port_master){ .vid = vid, .kind = REAC_RIVAL_DESK };
	memcpy(d->master.mac, DESK, 6);
}

static void see(void)
{
	for (int i = 1; i < 41; i++)
		if (dev[i].name[0] && !dev[i].late && !reac_segconf_ignored(&conf, dev[i].name))
			reac_ptab_see(&ps, dev[i].name, now);
	reac_ptab_see_declared(&ps, now);
	reac_ptab_settle(&ps);
}

static void run(int ms)
{
	for (int t = 0; t < ms; t += 200) {
		now += 200 * MS;
		see();
		reac_ptab_poll(&ps, now);
		masters_open();
		leak_look();
	}
}

static void start(void)
{
	memset(&doing, 0, sizeof doing);
	reac_ptab_open(&ps, &(struct reac_ptab_host){ .conf = &conf, .segment = segment,
	                                            .past_queue = past_queue });
	see();
	reac_ptab_poll(&ps, now);
}

static void fresh(const char *text)
{
	memset(dev, 0, sizeof dev);
	keeper = 1;
	now = 100000 * MS;
	set_conf(text);
}

static const char *field(int port, const char *f)
{
	static struct reac_roster_kv kv[REAC_PTAB_KV_MAX];
	static char key[48];
	snprintf(key, sizeof key, "reac.port.%d.%s", port, f);
	const int n = reac_ptab_delta(&ps, kv, REAC_PTAB_KV_MAX);
	for (int i = 0; i < n; i++)
		if (!strcmp(kv[i].key, key))
			return kv[i].val;
	return "(absent)";
}
#define IS(f, want) CHECK(!strcmp(field(0, f), want), "%s is '%s', wanted '%s'", f, \
                          field(0, f), want)

/* ---- a latch the daemon did not make itself ---- */
static void latches_found(void)
{
	static const int before[] = { 0, 1000, 6000 };   /* listening, listening, already clear */
	for (unsigned k = 0; k < 3; k++) {
		fresh("");
		struct dev *d = plug(1, "p0");
		start();
		run(before[k]);
		apply(d, MARK);
		run(8000);
		IS("state", "listener");
		IS("master", "00:40:ab:c9:cc:03");
		CHECK(d->on[1], "the drop --apply put back was taken off (%d ms)", before[k]);
		CHECK(!strcmp(d->alias, MARK), "the mark became '%s'", d->alias);
	}

	fresh("");                                       /* the other order */
	struct dev *d = plug(1, "p0");
	apply(d, MARK);
	start();
	run(8000);
	IS("state", "listener");
	CHECK(d->on[1] && !strcmp(d->alias, MARK), "--apply first: '%s'", d->alias);

	fresh("");                                       /* seen between the two halves */
	d = plug(1, "p0");
	start();
	d->on[1] = 1;
	run(2000);
	IS("state", "listener");
	CHECK(d->on[1], "a drop without a mark was taken off");

	/* Released by this daemon, and the list still stale at the replug: the release is newer. */
	fresh("");
	d = plug(1, "p0");
	hears(d, 0);
	start();
	run(1000);
	IS("state", "listener");
	d->heard = 0;
	set_conf("[port p0]\nlistener = no\n");
	run(2000);
	CHECK(!d->on[1] && !strcmp(d->alias, "reac-pw:released"), "free left '%s'", d->alias);
	set_conf("");
	run(1000);
	dev[1].name[0] = 0;
	run(400);
	d = plug(2, "p0");
	run(200);
	apply(d, MARK);
	run(8000);
	IS("state", "clear");
	CHECK(!d->on[1] && !strcmp(d->alias, "reac-pw:released"), "a stale list came back: '%s'", d->alias);

	/* Free outranks what is found; so does the end of a `listener` setting. */
	fresh("[port p0]\nlistener = no\n");
	d = plug(1, "p0");
	start();
	apply(d, MARK);
	run(5000);
	IS("state", "clear");
	CHECK(!d->on[1] && !strcmp(d->alias, "reac-pw:released"), "free kept '%s'", d->alias);
	fresh("");
	d = plug(1, "p0");
	start();
	apply(d, "reac-pw:listener:set");
	run(6000);
	IS("state", "clear");
	CHECK(!d->on[1], "a setting that is gone still drops");
}

/* ---- the machine's own network port ---- */
static void own_network(void)
{
	fresh("");
	struct dev *d = plug(1, "p0");
	d->in_use = 1;
	start();
	run(5000);
	d->up = 0, d->in_use = 0;                        /* the cable, or the lease */
	run(2000);
	CHECK(!d->on[1] && !d->on[2], "the machine's port is held while its address is gone");
	d->up = 1;
	hears(d, 0);
	run(2000);
	IS("state", "listener");
	IS("block", "host");
	IS("fault", "host-network");
	CHECK(!d->on[1] && !d->on[2], "the machine's port was cut off once its address went");
	CHECK(!d->alias[0], "the machine's port was marked '%s'", d->alias);
	CHECK(!reac_ptab_may_send(&ps, "p0"), "reac-pw itself may send there");
	set_conf("[port p0]\nlistener = yes\n");
	run(1000);
	CHECK(d->on[1], "the explicit setting does not install the drop");

	fresh("");                                       /* heard before the first lease */
	d = plug(1, "p0");
	d->managed = 1;
	hears(d, 0);
	start();
	CHECK(!d->on[2], "a port waiting for its address is held");
	run(2000);
	IS("state", "listener");
	IS("block", "host");
	CHECK(!d->on[1], "a port waiting for its address was cut off");
	CHECK(!reac_ptab_may_send(&ps, "p0"), "reac-pw itself may send on it");
	d->in_use = 1;
	run(1000);
	d->managed = 0, d->in_use = 0;
	run(2000);
	CHECK(!d->on[1], "it had an address once, and was cut off");

	fresh("");                                       /* our own mark: not NetworkManager's */
	d = plug(1, "p0");
	d->managed = 1;
	snprintf(d->alias, sizeof d->alias, "reac-pw:served");
	hears(d, 0);
	start();
	run(1000);
	CHECK(d->on[1], "a REAC wire of ours was taken for the machine's network port");

	fresh("");                                       /* one failed read decides nothing for good */
	d = plug(1, "p0");
	d->in_use = -EIO;
	start();
	CHECK(!d->on[2], "a port that could not be read was held");
	d->in_use = 0;
	hears(d, 0);
	run(2000);
	CHECK(d->on[1], "one failed read made it the machine's port for good");
}

/* ---- our own master on another VLAN ---- */
static void pinned_sibling(void)
{
	for (int netdev = 0; netdev < 2; netdev++) {
		fresh("[segment p0.11]\nrole = master\n");
		struct dev *d = plug(1, "p0");
		if (netdev)
			vlan(2, "p0.11", 1, 11);
		vlan(3, "p0.14", 1, 14);
		hears(d, 14);
		start();                                 /* no box is enrolled yet */
		run(5000);
		IS("state", "vlan-listener");
		CHECK(!d->on[1], "a pinned master on VLAN 11 was silenced with VLAN 14");
		CHECK(!reac_ptab_may_send(&ps, "p0.14"), "VLAN 14 may send");
		CHECK(!netdev || reac_ptab_may_send(&ps, "p0.11"), "VLAN 11 may not send");
	}
	fresh("[segment p1.11]\nrole = master\n[segment p0.x]\nrole = master\n");
	hears(plug(1, "p0"), 14);
	plug(2, "p1");
	start();
	run(1000);
	IS("state", "listener");                         /* another port's pin says nothing here */
}

/* ---- what is said about it ---- */
static void faults(void)
{
	fresh("");
	struct dev *d = plug(1, "p0");
	hears(d, 0);
	start();
	run(2000);
	IS("fault", "none");
	d->tx += 3;
	run(1000);
	IS("sent", "3");
	CHECK(strstr(field(0, "fault.text"), "since reac-pw started"),
	      "the count says no beginning: %s", field(0, "fault.text"));

	fresh("");                                       /* the operator's own alias */
	d = plug(1, "p0");
	snprintf(d->alias, sizeof d->alias, "stage left");
	hears(d, 0);
	start();
	run(2000);
	IS("block", "drop");
	IS("fault", "not-kept");
	CHECK(strstr(field(0, "fault.text"), "stage left") && !strcmp(d->alias, "stage left"),
	      "text: %s", field(0, "fault.text"));

	fresh("");                                       /* nobody keeps it over a reboot */
	hears(plug(1, "p0"), 0);
	keeper = 0;
	start();
	run(2000);
	IS("fault", "keeper-stopped");
	keeper = 1;
	run(1000);
	IS("fault", "none");

	fresh("");                                       /* more VLANs than can be listened to */
	d = plug(1, "p0");
	d->crowded = 1;
	start();
	run(20000);
	IS("state", "listening");
	IS("fault", "crowded");
	CHECK(!reac_ptab_may_send(&ps, "p0"), "a port heard in part may send");
	d->crowded = 0;
	run(1000);
	IS("state", "clear");
	IS("fault", "none");

	static const char *const pin[] = { "[segment p0]\nrole = master\n",
	                                   "[segment p0.14]\nrole = master\n" };
	for (int k = 0; k < 2; k++) {                    /* set to master, and silenced */
		fresh(pin[k]);
		d = plug(1, "p0");
		vlan(2, "p0.14", 1, 14);
		hears(d, k ? 14 : 0);
		start();
		run(2000);
		IS("reason", "heard");
		IS("fault", "pinned-master");
		CHECK(strstr(field(0, "fault.text"), "00:40:ab:c9:cc:03") &&
		      strstr(field(0, "fault.text"), "Free"), "text: %s", field(0, "fault.text"));
	}
	fresh(pin[1]);                                   /* only the VLAN went silent */
	d = plug(1, "p0");
	vlan(2, "p0.14", 1, 14);
	vlan(3, "p0.11", 1, 11);
	set_conf("[segment p0.14]\nrole = master\n[segment p0.11]\nrole = master\n");
	hears(d, 14);
	start();
	run(2000);
	IS("state", "vlan-listener");
	IS("fault", "pinned-master");

	/* Two masters on two VLANs, the second where we were driving: the row names that one. */
	d->master.vid = 11;
	d->master.mac[5] = 0x04;
	doing.driving = 1;
	run(1000);
	IS("fault", "second-master");
	IS("master", "00:40:ab:c9:cc:04");
	IS("vlan", "11");
}

/* Every port there is room for, published and committed. */
static void full_table(void)
{
	static struct reac_roster_kv kv[REAC_PTAB_KV_MAX];
	fresh("");
	for (int i = 1; i <= REAC_PTAB_MAX; i++) {
		char n[8];
		snprintf(n, sizeof n, "p%d", i);
		plug(i, n);
	}
	start();
	const int n = reac_ptab_delta(&ps, kv, REAC_PTAB_KV_MAX);
	CHECK(n == REAC_PTAB_KV_MAX, "%d keys", n);
	CHECK(sizeof ps.said / sizeof ps.said[0] >= REAC_PTAB_KV_MAX, "room for %zu of %d keys",
	      sizeof ps.said / sizeof ps.said[0], REAC_PTAB_KV_MAX);
	if (sizeof ps.said / sizeof ps.said[0] < REAC_PTAB_KV_MAX)
		return;
	reac_ptab_commit(&ps, kv, n);
	CHECK(reac_ptab_delta(&ps, kv, REAC_PTAB_KV_MAX) == 0, "committed, and still changed");
}

/* ---- a master whose launch queue refuses, on a port that a drop keeps silent ---- */
static void past_the_queue(void)
{
	fresh("");
	struct dev *d = plug(1, "p0"), *v = vlan(2, "p0.11", 1, 11);
	leaks = 0;
	start();
	run(5000);
	IS("state", "clear");
	CHECK(d->master_runs && v->master_runs && d->past && v->past, "it may send, not past the queue");

	d->up = 0;                                       /* the cable: it listens again */
	run(400);
	d->up = 1;
	run(400);
	CHECK(d->on[REAC_PORT_BLOCK_HOLD], "the port is not held");
	CHECK(!d->past && !v->past, "a master passes the drop while the port listens");
	run(5000);
	CHECK(!d->on[REAC_PORT_BLOCK_HOLD] && d->past && v->past, "it is not given back");

	reac_ptab_heard(&ps, "p0", DESK, REAC_RIVAL_DESK);   /* by the hunt, between two polls */
	CHECK(d->on[REAC_PORT_BLOCK_LATCH], "the port is not latched");
	CHECK(!d->past && !v->past, "a master passes the drop of a port that went silent");

	d->stuck = REAC_PORT_BLOCK_LATCH;                /* a drop that stays is still a drop */
	set_conf("[port p0]\nlistener = no\n");
	run(8000);
	CHECK(d->on[REAC_PORT_BLOCK_LATCH] && !d->past, "a drop is on, and a master passes it");
	d->stuck = 0;
	run(1000);
	CHECK(!d->on[REAC_PORT_BLOCK_LATCH] && d->past && v->past, "it is not given back");

	for (int which = REAC_PORT_BLOCK_LATCH; which <= REAC_PORT_BLOCK_HOLD; which++) {
		fresh(which == REAC_PORT_BLOCK_LATCH ? "[port p0]\nlistener = no\n" : "");
		d = plug(1, "p0");                       /* and so for a master that opens now */
		if (which == REAC_PORT_BLOCK_LATCH)
			apply(d, MARK);
		d->stuck = which;
		start();
		run(5000);
		CHECK(d->master_runs && d->on[which] && !d->past, "opened past drop %d", which);
	}

	/* One VLAN on its own: its own netdev carries the drop, and the other goes on. */
	fresh("[segment p0.11]\nrole = master\n");
	d = plug(1, "p0");
	v = vlan(2, "p0.11", 1, 11);
	struct dev *w = vlan(3, "p0.14", 1, 14);
	start();
	run(5000);
	CHECK(v->past && w->past, "both VLANs may send");
	hears(d, 14);
	run(2000);
	CHECK(w->on[REAC_PORT_BLOCK_LATCH] && !w->past, "a master passes the drop of VLAN 14");
	CHECK(v->past, "VLAN 11 lost its way with VLAN 14");
	d->heard = 0;                                    /* released, and that drop stays */
	w->stuck = REAC_PORT_BLOCK_LATCH;
	set_conf("[port p0]\nlistener = no\n[segment p0.11]\nrole = master\n");
	run(5000);
	CHECK(w->on[REAC_PORT_BLOCK_LATCH] && !w->past, "VLAN 14: a drop is on, and a master passes it");
	w->stuck = 0;
	run(1000);
	CHECK(!w->on[REAC_PORT_BLOCK_LATCH] && w->past, "VLAN 14: it is not given back");
	CHECK(leaks == 0, "%d times a drop was on while a master could pass it", leaks);
}

/* ---- the hold is the card's, not the name's ---- */
#define HOLD  REAC_PORT_BLOCK_HOLD
#define LATCH REAC_PORT_BLOCK_LATCH
static void rename_to(struct dev *d, const char *name)
{
	snprintf(d->name, sizeof d->name, "%s", name);
}

static void hold_of_a_card(void)
{
	/* A name the interface watch tells of one round late: never a moment without the hold. */
	fresh("");
	struct dev *d = plug(1, "eth0");
	start();
	run(1000);
	CHECK(d->on[HOLD], "a new card is not held");
	rename_to(d, "p0");
	d->late = 1;
	const int sets = d->sets;
	reac_ptab_links(&ps, now);
	see();
	CHECK(d->on[HOLD], "a rename not told of yet lost its hold");
	d->late = 0;
	run(400);
	CHECK(d->on[HOLD] && d->sets == sets, "the hold was taken off and put back");
	run(8000);
	CHECK(!d->on[HOLD] && reac_ptab_may_send(&ps, "p0"), "its window never ended");

	/* It would not come off at first, or could not be asked for. */
	for (int blind = 0; blind < 2; blind++) {
		fresh("[segment up0]\nignore = yes\n");
		d = plug(1, "eth0");
		start();
		rename_to(d, "up0");
		d->blind = blind;
		d->stuck = blind ? 0 : HOLD;
		run(2000);
		d->blind = d->stuck = 0;
		run(400);
		CHECK(!d->on[HOLD], "a hold that was %s once stays for good",
		      blind ? "unreadable" : "stuck");
	}

	/* The old name's ear is on this card still: what it hears is not that port's. */
	hears(d, 0);
	run(2000);
	CHECK(!d->on[LATCH] && strcmp(field(0, "state"), "listener"), "a card that left was heard");

	/* An ignored port under a VLAN that is served is held for that VLAN, and no longer. */
	fresh("[segment p0]\nignore = yes\n");
	d = plug(1, "p0");
	struct dev *v = vlan(2, "p0.11", 1, 11);
	start();
	run(1000);
	CHECK(d->on[HOLD], "the port of a served VLAN is not held");
	memset(v, 0, sizeof *v);
	run(400);
	CHECK(!d->on[HOLD], "held for a VLAN that is gone");

	/* The operator names the port itself: it is guarded, whatever its segment says. */
	fresh("[segment p0]\nignore = yes\n[port p0]\nlistener = no\n");
	d = plug(1, "p0");
	start();
	run(1000);
	CHECK(d->on[HOLD], "a port the conf names is not held");

	/* Ignored after its window: a Listener keeps its latch, and a port that was cleared is
	 * let go when its link changes, not held. */
	fresh("");
	d = plug(1, "p0");
	struct dev *w = plug(2, "p1");
	hears(d, 0);
	start();
	run(8000);
	set_conf("[segment p0]\nignore = yes\n[segment p1]\nignore = yes\n");
	run(1000);
	CHECK(d->on[LATCH], "an ignored Listener lost its latch");
	IS("block", "drop");
	w->up = 0;
	run(400);
	w->up = 1;
	run(400);
	CHECK(!w->on[HOLD] && !reac_ptab_may_send(&ps, "p1"), "an ignored port after a link flap");

	/* Let go, and named again on the same netdev, whose counter ran on without us. */
	w->tx = 5000;
	set_conf("[port p1]\nlistener = yes\n");
	run(2000);
	CHECK(w->on[LATCH] && !strcmp(field(1, "sent"), "0"), "sent before it went silent: %s",
	      field(1, "sent"));

	/* The clean exit takes every hold and leaves the latch. */
	fresh("");
	d = plug(1, "p0");
	d->on[LATCH] = 1;
	start();
	w = plug(2, "p1");
	run(400);
	CHECK(w->on[HOLD], "a second card is not held");
	rename_to(w, "p2");
	reac_ptab_close(&ps);
	CHECK(!w->on[HOLD] && d->on[LATCH], "after the exit: hold %d, latch %d", w->on[HOLD],
	      d->on[LATCH]);
}

int main(void)
{
	hold_of_a_card();
	past_the_queue();
	latches_found();
	own_network();
	pinned_sibling();
	faults();
	full_table();
	printf(fails ? "FAIL %d\n" : "OK\n", fails);
	return fails != 0;
}
