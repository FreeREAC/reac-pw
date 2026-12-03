/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com> */

/* reac_box_inst — see the header: the node-pair suffix comes from the BOX. */
#include "reac_box_inst.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <spa/utils/json.h>

/* The registry version this reads. Any other version is ignored WHOLE, the same rule
 * the console's own loader applies (a salvaged entry of an unknown version would be a
 * name read under a schema nobody declared). */
#define REGISTRY_VERSION 3

/* A registry file larger than this is not a stagebox registry of any real rig. */
#define REGISTRY_MAX_BYTES (1u << 20)

int reac_box_key(char *out, size_t cap, uint64_t mac48)
{
	if (!out || cap == 0)
		return -1;
	out[0] = '\0';
	mac48 &= 0xffffffffffffULL;
	if (mac48 == 0)
		return -1;
	int n = snprintf(out, cap, "reac:%02x:%02x:%02x:%02x:%02x:%02x",
	                 (unsigned)(mac48 >> 40) & 0xffu, (unsigned)(mac48 >> 32) & 0xffu,
	                 (unsigned)(mac48 >> 24) & 0xffu, (unsigned)(mac48 >> 16) & 0xffu,
	                 (unsigned)(mac48 >> 8) & 0xffu, (unsigned)mac48 & 0xffu);
	if (n < 0 || (size_t)n >= cap) {
		out[0] = '\0';
		return -1;
	}
	return 0;
}

int reac_box_inst_render(char *out, size_t cap, const char *src)
{
	if (!out || cap == 0)
		return -1;
	out[0] = '\0';
	if (!src)
		return -1;
	size_t n = 0;
	int dash = 0;                 /* a separator is owed before the next kept byte */
	for (const unsigned char *p = (const unsigned char *)src; *p; p++) {
		unsigned char ch = *p;
		int keep = (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9');
		if (ch >= 'A' && ch <= 'Z') {
			ch = (unsigned char)(ch - 'A' + 'a');
			keep = 1;
		}
		if (!keep) {
			dash = (n > 0);       /* never a leading '-' */
			continue;
		}
		if (dash) {
			if (n + 1 >= cap)
				goto too_long;
			out[n++] = '-';
			dash = 0;
		}
		if (n + 1 >= cap)
			goto too_long;
		out[n++] = (char)ch;
	}
	out[n] = '\0';                /* a trailing run is simply never written */
	return n > 0 ? (int)n : -1;
too_long:
	out[0] = '\0';
	return -1;
}

/* Read one string value at `it`, or skip whatever value is there. Returns 1 with
 * `out` filled for a string that fits, 0 for any other value (skipped), -1 at the end
 * or on malformed text. */
static int value_string(struct spa_json *it, char *out, size_t cap)
{
	const char *v;
	int len = spa_json_next(it, &v);
	if (len <= 0)
		return -1;
	if (!spa_json_is_string(v, len)) {
		/* A container's body is skipped by the next spa_json_next at this depth. */
		return 0;
	}
	if ((size_t)len >= cap + 2)   /* quotes included; unescaping only shrinks */
		return 0;
	return spa_json_parse_stringn(v, len, out, (int)cap) > 0 ? 1 : 0;
}

/* Inside one entry object: is its key `key`, and what is its name? */
static void entry_fields(struct spa_json *entry, const char *key, int *key_matches,
                         char *name, size_t name_cap)
{
	char field[64];
	char val[256];
	*key_matches = 0;
	name[0] = '\0';
	while (spa_json_get_string(entry, field, sizeof field) > 0) {
		int r = value_string(entry, val, sizeof val);
		if (r < 0)
			return;
		if (r == 0)
			continue;
		if (strcmp(field, "key") == 0)
			*key_matches = (strcmp(val, key) == 0);
		else if (strcmp(field, "name") == 0 && strlen(val) < name_cap)
			snprintf(name, name_cap, "%s", val);
	}
}

int reac_box_inst_registry_name(const char *json, size_t len, const char *key,
                                char *out, size_t cap)
{
	if (!out || cap == 0)
		return 0;
	out[0] = '\0';
	if (!json || !key || !*key || len == 0)
		return 0;

	struct spa_json top, obj, boxes, entry;
	spa_json_init(&top, json, len);
	if (spa_json_enter_object(&top, &obj) <= 0)
		return 0;

	int version = -1;
	int found = 0;
	char name[256];
	char k[32];
	while (spa_json_get_string(&obj, k, sizeof k) > 0) {
		if (strcmp(k, "version") == 0) {
			if (spa_json_get_int(&obj, &version) <= 0)
				return 0;
		} else if (strcmp(k, "boxes") == 0) {
			if (spa_json_enter_object(&obj, &boxes) <= 0)
				return 0;
			char box_id[128];
			while (spa_json_get_string(&boxes, box_id, sizeof box_id) > 0) {
				if (spa_json_enter_object(&boxes, &entry) <= 0)
					return 0;     /* an entry that is not an object: not v3 */
				int matches = 0;
				char this_name[256];
				entry_fields(&entry, key, &matches, this_name, sizeof this_name);
				/* A key names ONE box; the first entry holding it wins, as in the
				 * console's own index (stagebox-registry.ts rebuildIndex). */
				if (matches && !found) {
					found = 1;
					snprintf(name, sizeof name, "%s", this_name);
				}
			}
		} else {
			const char *v;
			if (spa_json_next(&obj, &v) <= 0)
				return 0;
		}
	}
	if (version != REGISTRY_VERSION || !found || !name[0] || strlen(name) >= cap)
		return 0;
	snprintf(out, cap, "%s", name);
	return 1;
}

int reac_box_inst_registry_path(char *out, size_t cap)
{
	if (!out || cap == 0)
		return -1;
	out[0] = '\0';
	const char *state = getenv("XDG_STATE_HOME");
	int n;
	if (state && *state) {
		n = snprintf(out, cap, "%s/openmixer/stageboxes.json", state);
	} else {
		const char *home = getenv("HOME");
		if (!home || !*home)
			return -1;
		n = snprintf(out, cap, "%s/.local/state/openmixer/stageboxes.json", home);
	}
	if (n < 0 || (size_t)n >= cap) {
		out[0] = '\0';
		return -1;
	}
	return 0;
}

/* The registry's name for `key`, read from `path`. 1 named, 0 not. */
static int registry_lookup(const char *path, const char *key, char *out, size_t cap)
{
	out[0] = '\0';
	if (!path || !*path)
		return 0;
	FILE *f = fopen(path, "rb");
	if (!f)
		return 0;
	char *buf = malloc(REGISTRY_MAX_BYTES);
	int named = 0;
	if (buf) {
		size_t len = fread(buf, 1, REGISTRY_MAX_BYTES, f);
		/* A file that fills the buffer is truncated, and a truncated registry is
		 * not a registry: read nothing from it. */
		if (len > 0 && len < REGISTRY_MAX_BYTES)
			named = reac_box_inst_registry_name(buf, len, key, out, cap);
		free(buf);
	}
	fclose(f);
	return named;
}

int reac_box_inst(char *out, size_t cap, uint64_t mac48, const char *registry_path)
{
	if (!out || cap == 0)
		return -1;
	out[0] = '\0';
	char key[32];
	if (reac_box_key(key, sizeof key, mac48) != 0)
		return -1;
	char name[256];
	if (registry_lookup(registry_path, key, name, sizeof name) &&
	    reac_box_inst_render(out, cap, name) > 0)
		return 1;
	return reac_box_inst_render(out, cap, key) > 0 ? 0 : -1;
}
