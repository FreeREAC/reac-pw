// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>

/* The rtnetlink side of reac_port_block.h. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "reac_port_block.h"

#include <arpa/inet.h>
#include <errno.h>
#include <linux/gen_stats.h>
#include <linux/if_ether.h>
#include <linux/if_link.h>
#include <linux/pkt_cls.h>
#include <linux/pkt_sched.h>
#include <linux/rtnetlink.h>
#include <linux/tc_act/tc_gact.h>
#include <net/if.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

struct tc_req {
	struct nlmsghdr nh;
	struct tcmsg    tc;
	char            attrs[256];
};

static struct rtattr *put(struct tc_req *r, unsigned short type, const void *data, size_t n)
{
	struct rtattr *a = (struct rtattr *)((char *)r + NLMSG_ALIGN(r->nh.nlmsg_len));
	a->rta_type = type;
	a->rta_len  = (unsigned short)RTA_LENGTH(n);
	if (n)
		memcpy(RTA_DATA(a), data, n);
	r->nh.nlmsg_len = NLMSG_ALIGN(r->nh.nlmsg_len) + RTA_ALIGN(a->rta_len);
	return a;
}

/* A nested attribute is as long as everything put since it was opened. */
static void nest_end(struct tc_req *r, struct rtattr *a)
{
	a->rta_len = (unsigned short)((char *)r + NLMSG_ALIGN(r->nh.nlmsg_len) - (char *)a);
}

static void req_init(struct tc_req *r, unsigned short type, unsigned short flags, int ifindex)
{
	memset(r, 0, sizeof *r);
	r->nh.nlmsg_len   = NLMSG_LENGTH(sizeof r->tc);
	r->nh.nlmsg_type  = type;
	r->nh.nlmsg_flags = (unsigned short)(NLM_F_REQUEST | flags);
	r->nh.nlmsg_seq   = 1;
	r->tc.tcm_family  = AF_UNSPEC;
	r->tc.tcm_ifindex = ifindex;
}

static void filter_init(struct tc_req *r, unsigned short type, unsigned short flags, int ifindex,
                        enum reac_port_block which)
{
	req_init(r, type, flags, ifindex);
	r->tc.tcm_parent = TC_H_MAKE(TC_H_CLSACT, TC_H_MIN_EGRESS);
	r->tc.tcm_handle = REAC_PORT_BLOCK_HANDLE;
	r->tc.tcm_info   = TC_H_MAKE((uint32_t)which << 16, htons(ETH_P_ALL));
	put(r, TCA_KIND, "matchall", sizeof "matchall");
}

/* One request; the answer is an ACK (an error code, 0 = done) or one message of type `want`,
 * left in `buf` with `*out` on it. 0, or -errno. */
static int talk(const void *req, size_t len, unsigned short want, char *buf, size_t cap,
                const struct nlmsghdr **out)
{
	int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
	if (fd < 0)
		return -errno;
	int rc = -EIO;
	if (send(fd, req, len, 0) < 0) {
		rc = -errno;
		goto out;
	}
	for (;;) {
		ssize_t n = recv(fd, buf, cap, 0);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0) {
			rc = n < 0 ? -errno : -EIO;
			goto out;
		}
		const struct nlmsghdr *nh = (const struct nlmsghdr *)buf;
		for (; NLMSG_OK(nh, n); nh = NLMSG_NEXT(nh, n)) {
			if (nh->nlmsg_type == NLMSG_ERROR) {
				const struct nlmsgerr *e = NLMSG_DATA(nh);
				rc = nh->nlmsg_len < NLMSG_LENGTH(sizeof *e) ? -EIO : e->error;
				goto out;
			}
			if (out && nh->nlmsg_type == want) {
				*out = nh;
				rc = 0;
				goto out;
			}
		}
	}
out:
	close(fd);
	return rc;
}

static const struct rtattr *find(const void *attrs, int len, unsigned short type)
{
	for (const struct rtattr *a = attrs; RTA_OK(a, len); a = RTA_NEXT(a, len))
		if ((a->rta_type & NLA_TYPE_MASK) == type)
			return a;
	return NULL;
}

static const struct rtattr *sub(const struct rtattr *in, unsigned short type)
{
	return in ? find(RTA_DATA(in), (int)RTA_PAYLOAD(in), type) : NULL;
}

int reac_port_block_set(int ifindex, enum reac_port_block which, int on)
{
	char buf[8192];
	struct tc_req r;
	if (ifindex <= 0)
		return -ENODEV;
	if (!on) {
		filter_init(&r, RTM_DELTFILTER, NLM_F_ACK, ifindex, which);
		int rc = talk(&r, r.nh.nlmsg_len, 0, buf, sizeof buf, NULL);
		/* No filter, no hook or no netdev: there is nothing to take off. The answer
		 * is checked by reading, because EINVAL is also what a refusal looks like. */
		if (rc != 0 && reac_port_block_read(ifindex, which, NULL) <= 0)
			return 0;
		return rc;
	}
	req_init(&r, RTM_NEWQDISC, NLM_F_ACK | NLM_F_CREATE | NLM_F_EXCL, ifindex);
	r.tc.tcm_parent = TC_H_CLSACT;
	r.tc.tcm_handle = TC_H_MAKE(TC_H_CLSACT, 0);
	put(&r, TCA_KIND, "clsact", sizeof "clsact");
	int rc = talk(&r, r.nh.nlmsg_len, 0, buf, sizeof buf, NULL);
	if (rc != 0 && rc != -EEXIST)
		return rc;
	if (reac_port_block_read(ifindex, which, NULL) == 1)
		return 0;   /* already there: replacing it would lose its count */

	filter_init(&r, RTM_NEWTFILTER, NLM_F_ACK | NLM_F_CREATE | NLM_F_REPLACE, ifindex, which);
	const struct tc_gact drop = { .action = TC_ACT_SHOT };
	struct rtattr *opt  = put(&r, TCA_OPTIONS, NULL, 0);
	struct rtattr *acts = put(&r, TCA_MATCHALL_ACT, NULL, 0);
	struct rtattr *one  = put(&r, 1, NULL, 0);
	put(&r, TCA_ACT_KIND, "gact", sizeof "gact");
	struct rtattr *aopt = put(&r, TCA_ACT_OPTIONS, NULL, 0);
	put(&r, TCA_GACT_PARMS, &drop, sizeof drop);
	nest_end(&r, aopt);
	nest_end(&r, one);
	nest_end(&r, acts);
	nest_end(&r, opt);
	return talk(&r, r.nh.nlmsg_len, 0, buf, sizeof buf, NULL);
}

int reac_port_block_read(int ifindex, enum reac_port_block which, uint64_t *packets)
{
	char buf[16384];
	struct tc_req r;
	const struct nlmsghdr *nh = NULL;
	if (packets)
		*packets = 0;
	if (ifindex <= 0)
		return -ENODEV;
	filter_init(&r, RTM_GETTFILTER, 0, ifindex, which);
	int rc = talk(&r, r.nh.nlmsg_len, RTM_NEWTFILTER, buf, sizeof buf, &nh);
	/* No such filter, and no clsact to hold one (EINVAL), are both "it is not there". */
	if (rc == -ENOENT || rc == -EINVAL)
		return 0;
	if (rc != 0)
		return rc;
	const struct tcmsg *tc = NLMSG_DATA(nh);
	const struct rtattr *opt = find((const char *)tc + NLMSG_ALIGN(sizeof *tc),
	                                (int)(nh->nlmsg_len - NLMSG_LENGTH(sizeof *tc)), TCA_OPTIONS);
	const struct rtattr *act = sub(sub(opt, TCA_MATCHALL_ACT), 1);
	const struct rtattr *parms = sub(sub(act, TCA_ACT_OPTIONS), TCA_GACT_PARMS);
	struct tc_gact g;
	if (!parms || RTA_PAYLOAD(parms) < sizeof g)
		return 0;
	memcpy(&g, RTA_DATA(parms), sizeof g);
	if (g.action != TC_ACT_SHOT)
		return 0;   /* something else wears our handle: it is not a drop */
	const struct rtattr *st = sub(act, TCA_ACT_STATS);
	const struct rtattr *p64 = sub(st, TCA_STATS_PKT64);
	const struct rtattr *basic = sub(st, TCA_STATS_BASIC);
	if (packets && p64 && RTA_PAYLOAD(p64) >= sizeof *packets) {
		memcpy(packets, RTA_DATA(p64), sizeof *packets);
	} else if (packets && basic && RTA_PAYLOAD(basic) >= 12) {
		uint32_t n;   /* struct gnet_stats_basic: u64 bytes, u32 packets */
		memcpy(&n, (const char *)RTA_DATA(basic) + 8, sizeof n);
		*packets = n;
	}
	return 1;
}

int reac_port_link_read(const char *ifname, struct reac_port_link *l)
{
	memset(l, 0, sizeof *l);
	unsigned idx = ifname && ifname[0] ? if_nametoindex(ifname) : 0;
	if (!idx)
		return -ENODEV;
	struct {
		struct nlmsghdr  nh;
		struct ifinfomsg ifi;
	} req;
	memset(&req, 0, sizeof req);
	req.nh.nlmsg_len   = NLMSG_LENGTH(sizeof req.ifi);
	req.nh.nlmsg_type  = RTM_GETLINK;
	req.nh.nlmsg_flags = NLM_F_REQUEST;
	req.nh.nlmsg_seq   = 1;
	req.ifi.ifi_index  = (int)idx;
	char buf[16384];
	const struct nlmsghdr *nh = NULL;
	int rc = talk(&req, req.nh.nlmsg_len, RTM_NEWLINK, buf, sizeof buf, &nh);
	if (rc != 0)
		return rc;
	const struct ifinfomsg *ifi = NLMSG_DATA(nh);
	const void *at = IFLA_RTA(ifi);
	const int len = (int)(nh->nlmsg_len - NLMSG_LENGTH(sizeof *ifi));
	l->ifindex = (int)idx;
	const struct rtattr *a = find(at, len, IFLA_CARRIER);
	l->carrier = (ifi->ifi_flags & IFF_UP) && a && RTA_PAYLOAD(a) >= 1 &&
	             *(const uint8_t *)RTA_DATA(a);
	a = find(at, len, IFLA_STATS64);
	if (a && RTA_PAYLOAD(a) >= offsetof(struct rtnl_link_stats64, tx_packets) + 8)
		memcpy(&l->tx_packets, (const char *)RTA_DATA(a) +
		       offsetof(struct rtnl_link_stats64, tx_packets), 8);
	a = find(at, len, IFLA_IFALIAS);
	if (a) {
		size_t n = strnlen(RTA_DATA(a), RTA_PAYLOAD(a));
		if (n >= sizeof l->alias)
			n = sizeof l->alias - 1;
		memcpy(l->alias, RTA_DATA(a), n);
	}
	/* A VLAN NAMES ITS PORT IN IFLA_LINK; so does a veth name its peer, so the kind is
	 * asked first. A port moved to another namespace is not one we can speak for. */
	const struct rtattr *info = find(at, len, IFLA_LINKINFO);
	const struct rtattr *kind = sub(info, IFLA_INFO_KIND);
	if (!kind || strncmp(RTA_DATA(kind), "vlan", RTA_PAYLOAD(kind)) != 0 ||
	    find(at, len, IFLA_LINK_NETNSID))
		return 0;
	a = find(at, len, IFLA_LINK);
	const struct rtattr *vid = sub(sub(info, IFLA_INFO_DATA), IFLA_VLAN_ID);
	if (a && RTA_PAYLOAD(a) >= sizeof l->lower && vid && RTA_PAYLOAD(vid) >= sizeof l->vid) {
		memcpy(&l->lower, RTA_DATA(a), sizeof l->lower);
		memcpy(&l->vid, RTA_DATA(vid), sizeof l->vid);
	}
	return 0;
}
