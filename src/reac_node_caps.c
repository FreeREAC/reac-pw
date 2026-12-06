// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>

#include "reac_node_caps.h"

#include "reac_facts_pw.h"        /* REAC_HEADAMP_SENS_MAX, _SENS_STEP_CDB, _PAD_CDB: the protocol's numbers */
#include <reac/reac_ctrl.h>        /* REAC_HEADAMP_SENS */
#include <reac/reac_headamp_tx.h>  /* reac_headamp_default */
#include <reac/reac_macaddr.h>     /* reac_mac48_unpack */

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

/* The reference document's words (node-capabilities.md), the only spelling of each here. */
#define W_CONNECTOR  "xlr"         /* the box's preamp inputs, as the console declares Roland inputs */
#define W_UNIT       "dB"
#define W_PROVENANCE "measured"    /* the come-up gain was confirmed on an S-0808 (libreac reac_headamp_tx.c) */
#define W_GAIN_ALIAS "Sens."       /* the box's own name for its gain */

struct sink {
	char *out;
	size_t cap, len;
	int overflow;
};

static void put(struct sink *s, const char *fmt, ...)
{
	if (s->overflow)
		return;
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(s->out + s->len, s->cap - s->len, fmt, ap);
	va_end(ap);
	if (n < 0 || (size_t)n >= s->cap - s->len) {
		s->overflow = 1;
		return;
	}
	s->len += (size_t)n;
}

/* A JSON string: quote, backslash and control characters escaped, the rest as is. */
static void put_str(struct sink *s, const char *v)
{
	put(s, "\"");
	for (const unsigned char *p = (const unsigned char *)v; *p && !s->overflow; p++) {
		if (*p == '"' || *p == '\\')
			put(s, "\\%c", *p);
		else if (*p < 0x20)
			put(s, "\\u%04x", *p);
		else
			put(s, "%c", *p);
	}
	put(s, "\"");
}

/* Hundredths of a dB as a JSON number: 2000 -> 20, 150 -> 1.5, 5 -> 0.05. */
static void put_cdb(struct sink *s, long cdb)
{
	const char *sign = cdb < 0 ? "-" : "";
	long a = cdb < 0 ? -cdb : cdb;
	if (a % 100 == 0)
		put(s, "%s%ld", sign, a / 100);
	else if (a % 10 == 0)
		put(s, "%s%ld.%ld", sign, a / 100, (a % 100) / 10);
	else
		put(s, "%s%ld.%02ld", sign, a / 100, a % 100);
}

size_t reac_capture_node_name(const char *inst, char *out, size_t cap)
{
	int n = (inst && *inst) ? snprintf(out, cap, "reac-capture.%s", inst)
	                        : snprintf(out, cap, "reac-capture");
	return n < 0 ? 0 : (size_t)n;
}

size_t reac_node_caps_compose(const struct reac_node_caps_box *box, char *out, size_t cap)
{
	if (!out || cap == 0)
		return 0;
	out[0] = '\0';
	if (!box || box->inputs <= 0 || !box->capture_node || !*box->capture_node)
		return 0;

	struct sink s = { out, cap, 0, 0 };
	put(&s, "{\"v\":%d", REAC_NODE_CAPS_VERSION);
	if (box->mac48 != 0) {
		uint8_t m[6];
		char mac[18];
		reac_mac48_unpack(box->mac48, m);
		snprintf(mac, sizeof mac, "%02x:%02x:%02x:%02x:%02x:%02x",
		         m[0], m[1], m[2], m[3], m[4], m[5]);
		put(&s, ",\"key\":\"reac:%s\",\"address\":{\"mac\":\"%s\"}", mac, mac);
	}
	if (box->model && *box->model) {
		put(&s, ",\"model\":");
		put_str(&s, box->model);
	}
	put(&s, ",\"inputs\":{\"node\":");
	put_str(&s, box->capture_node);
	put(&s, ",\"groups\":[{\"count\":%d,\"connector\":\"" W_CONNECTOR "\",\"controls\":{", box->inputs);
	put(&s, "\"phantom\":{},\"pad\":{\"offsetDb\":");
	put_cdb(&s, REAC_HEADAMP_PAD_CDB);
	put(&s, "},\"gain\":{\"min\":0,\"max\":");
	put_cdb(&s, (long)REAC_HEADAMP_SENS_MAX * REAC_HEADAMP_SENS_STEP_CDB);
	put(&s, ",\"step\":");
	put_cdb(&s, REAC_HEADAMP_SENS_STEP_CDB);
	put(&s, ",\"unit\":\"" W_UNIT "\",\"alias\":\"" W_GAIN_ALIAS "\",\"default\":{\"db\":");
	put_cdb(&s, (long)reac_headamp_default(REAC_HEADAMP_SENS) * REAC_HEADAMP_SENS_STEP_CDB);
	put(&s, ",\"provenance\":\"" W_PROVENANCE "\"}}}}]}}");

	if (s.overflow) {
		out[0] = '\0';
		return 0;
	}
	return s.len;
}
