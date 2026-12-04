// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>

#include "reac_graph_driver.h"

#include <stdio.h>
#include <string.h>

#include <pipewire/pipewire.h>
#include <pipewire/stream.h>
#include <spa/utils/defs.h>
#include <spa/utils/result.h>
#include <spa/utils/string.h>

int reac_graph_driver_label(const struct spa_dict *props, char *out, size_t cap,
                            const char **why)
{
	const char *dummy;
	if (!why)
		why = &dummy;
	if (!out || cap < 16) {
		*why = "no room for a name";
		return 0;
	}
	out[0] = '\0';
	if (!props) {
		*why = "the driver node has no properties";
		return 0;
	}
	const char *factory = spa_dict_lookup(props, "factory.name");
	const char *path = spa_dict_lookup(props, "api.alsa.path");
	const char *name = spa_dict_lookup(props, PW_KEY_NODE_NAME);
	int alsa_pcm = (factory && spa_strstartswith(factory, "api.alsa.pcm.")) ||
	               (path && path[0]);
	if (!alsa_pcm) {
		*why = "not an ALSA PCM, so nothing says it is a hardware clock";
		return 0;
	}
	/* "api.alsa." keeps it out of clock.system.*; the node name goes in so an HDMI or
	 * DisplayPort sink still reads as one to the grading. */
	snprintf(out, cap, "api.alsa.%s:%s", path && path[0] ? path : "pcm",
	         name && name[0] ? name : "unnamed-node");
	return 1;
}

void reac_graph_driver_init(struct reac_graph_driver *gd, const char *who)
{
	if (!gd)
		return;
	memset(gd, 0, sizeof *gd);
	atomic_init(&gd->want_id, SPA_ID_INVALID);
	atomic_init(&gd->named_id, SPA_ID_INVALID);
	atomic_init(&gd->label_seq, 0);
	gd->asked_id = SPA_ID_INVALID;
	gd->who = who ? who : "reac-pw";
}

const char *reac_graph_driver_name(struct reac_graph_driver *gd,
                                   const struct spa_io_clock *c, char *buf, size_t cap)
{
	if (c->name[0] || !gd)
		return c->name;
	if (atomic_load_explicit(&gd->want_id, memory_order_relaxed) != c->id)
		atomic_store_explicit(&gd->want_id, c->id, memory_order_relaxed);
	if (atomic_load_explicit(&gd->named_id, memory_order_acquire) != c->id)
		return "";
	uint32_t s0 = atomic_load_explicit(&gd->label_seq, memory_order_acquire);
	if (s0 & 1u)
		return "";
	size_t n = cap < sizeof gd->label ? cap : sizeof gd->label;
	memcpy(buf, gd->label, n);
	buf[n - 1] = '\0';
	atomic_thread_fence(memory_order_acquire);
	if (atomic_load_explicit(&gd->label_seq, memory_order_relaxed) != s0 ||
	    atomic_load_explicit(&gd->named_id, memory_order_relaxed) != c->id)
		return "";
	return buf;
}

static void set_label(struct reac_graph_driver *gd, uint32_t id, const char *label)
{
	atomic_store_explicit(&gd->named_id, SPA_ID_INVALID, memory_order_release);
	uint32_t s = atomic_load_explicit(&gd->label_seq, memory_order_relaxed);
	atomic_store_explicit(&gd->label_seq, s + 1, memory_order_release);
	atomic_thread_fence(memory_order_release);
	snprintf(gd->label, sizeof gd->label, "%s", label);
	atomic_store_explicit(&gd->label_seq, s + 2, memory_order_release);
	atomic_store_explicit(&gd->named_id, id, memory_order_release);
}

static void drop_node(struct reac_graph_driver *gd)
{
	gd->drop_pending = 0;
	if (!gd->node)
		return;
	spa_hook_remove(&gd->node_listener);
	spa_hook_remove(&gd->proxy_listener);
	pw_proxy_destroy(gd->node);
	gd->node = NULL;
}

static void on_node_info(void *data, const struct pw_node_info *info)
{
	struct reac_graph_driver *gd = data;
	if (!info || info->id != gd->asked_id || !(info->change_mask & PW_NODE_CHANGE_MASK_PROPS))
		return;
	char label[sizeof gd->label];
	const char *why = NULL;
	const char *name = info->props ? spa_dict_lookup(info->props, PW_KEY_NODE_NAME) : NULL;
	const char *factory = info->props ? spa_dict_lookup(info->props, "factory.name") : NULL;
	if (reac_graph_driver_label(info->props, label, sizeof label, &why)) {
		set_label(gd, info->id, label);
		fprintf(stderr, "reac-clock: %s: graph clock unnamed: driver node %u (%s) is an ALSA "
		        "PCM opened without a card number; graded and followed as \"%s\"\n",
		        gd->who, info->id, name ? name : "?", label);
	} else {
		fprintf(stderr, "reac-clock: %s: graph clock unnamed: driver node %u (%s, factory %s) "
		        "REFUSED as a reference: %s. Give the driver a clock.name, or open an ALSA "
		        "card by number (hw:N)\n", gd->who, info->id, name ? name : "?",
		        factory ? factory : "?", why);
	}
	/* One answer per driver: the id stays asked, so this is never re-bound or re-logged
	 * until the graph's driver changes. The proxy goes on the next poll, not from inside
	 * its own event. */
	gd->drop_pending = 1;
}

static const struct pw_node_events node_events = {
	PW_VERSION_NODE_EVENTS,
	.info = on_node_info,
};

static void on_proxy_error(void *data, int seq, int res, const char *message)
{
	(void)seq;
	struct reac_graph_driver *gd = data;
	fprintf(stderr, "reac-clock: %s: graph clock unnamed: driver node %u could not be read "
	        "(%s: %s); REFUSED as a reference\n", gd->who, gd->asked_id,
	        spa_strerror(res), message ? message : "");
	gd->drop_pending = 1;
}

static void on_proxy_removed(void *data)
{
	drop_node(data);
}

static const struct pw_proxy_events proxy_events = {
	PW_VERSION_PROXY_EVENTS,
	.error = on_proxy_error,
	.removed = on_proxy_removed,
};

void reac_graph_driver_poll(struct reac_graph_driver *gd, struct pw_stream *stream)
{
	if (!gd || !stream)
		return;
	if (gd->drop_pending) {
		drop_node(gd);
		gd->drop_pending = 0;
	}
	uint32_t want = atomic_load_explicit(&gd->want_id, memory_order_relaxed);
	if (want == SPA_ID_INVALID || want == gd->asked_id)
		return;
	drop_node(gd);
	gd->asked_id = want;
	struct pw_core *core = pw_stream_get_core(stream);
	if (!core)
		return;
	if (!gd->registry) {
		gd->registry = pw_core_get_registry(core, PW_VERSION_REGISTRY, 0);
		if (!gd->registry)
			return;
	}
	gd->node = pw_registry_bind(gd->registry, want, PW_TYPE_INTERFACE_Node,
	                            PW_VERSION_NODE, 0);
	if (!gd->node) {
		fprintf(stderr, "reac-clock: %s: graph clock unnamed: driver node %u could not be "
		        "bound; REFUSED as a reference\n", gd->who, want);
		return;
	}
	pw_proxy_add_listener(gd->node, &gd->proxy_listener, &proxy_events, gd);
	pw_node_add_listener((struct pw_node *)gd->node, &gd->node_listener, &node_events, gd);
}

void reac_graph_driver_reset(struct reac_graph_driver *gd)
{
	if (!gd)
		return;
	drop_node(gd);
	if (gd->registry) {
		pw_proxy_destroy((struct pw_proxy *)gd->registry);
		gd->registry = NULL;
	}
	atomic_store_explicit(&gd->want_id, SPA_ID_INVALID, memory_order_relaxed);
	atomic_store_explicit(&gd->named_id, SPA_ID_INVALID, memory_order_release);
	gd->asked_id = SPA_ID_INVALID;
}
