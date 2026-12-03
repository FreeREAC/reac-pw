/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com> */

/* reac_box_inst — the node-pair suffix a BOX gives its nodes (trunk-VLAN spec §11).
 *
 * A box does not belong to a segment: it is moved from one port to another, from one
 * VLAN to another, and the order in which a host hears its boxes changes with every
 * boot. Its node pair is what an operator links by hand and what a console's external
 * edges name, so the pair is named after the one thing in the deployment that is
 * stable — the box itself — and never after the interface, the VLAN id or the
 * discovery order:
 *
 *   reac-capture.<inst> / reac-playback.<inst>
 *
 * where <inst> is, in order:
 *   1. the name the console's stagebox registry holds for the box's key, when
 *      <state>/openmixer/stageboxes.json is a version-3 registry with an entry whose
 *      `key` is that key and whose `name` renders non-empty;
 *   2. otherwise the key itself, `reac:` + the MAC, lower-case and colon-separated —
 *      the key that registry stores (stagebox identity spec §2).
 * Both go through ONE rendering: ASCII letters lower-cased, digits kept, every other
 * run of bytes one `-`, no leading or trailing `-`. So an unnamed box is
 * `reac-00-40-ab-c4-80-41` and a box the console named "Drums" is `drums`.
 *
 * The SEGMENT is not touched here: `reac.segment` still names the segment, and a
 * consumer that wants the segment reads that prop and never parses this suffix.
 *
 * PURE except reac_box_inst_registry_load, which reads one file. No allocation; every
 * output is a caller buffer with its length. */
#ifndef REAC_BOX_INST_H
#define REAC_BOX_INST_H

#include <stddef.h>
#include <stdint.h>

/* Long enough for any rendered registry name the node name can carry: PipeWire node
 * names here are built into 64-byte buffers as "reac-playback." + inst. */
#define REAC_BOX_INST_MAX 48

/* The box's registry key for a 48-bit MAC (the low 48 bits of `mac48`, most
 * significant octet first, as reac_pacer_box_mac48 returns it):
 * "reac:00:40:ab:c4:80:41". Pre: out != NULL, cap >= 23. Post: returns 0 with `out`
 * NUL-terminated, or -1 (cap too small, or mac48 == 0 — no box, no key). */
int reac_box_key(char *out, size_t cap, uint64_t mac48);

/* Render `src` by the one rule above into `out`. Pre: out != NULL, cap >= 1.
 * Post: returns the rendered length (> 0), or -1 when `src` is NULL, renders empty,
 * or does not fit in cap - 1 bytes (`out` is then ""). */
int reac_box_inst_render(char *out, size_t cap, const char *src);

/* The `name` a version-3 registry text holds for `key`, or none.
 * Pre: json points at `len` bytes (need not be NUL-terminated), key != NULL,
 * out != NULL, cap >= 1. Post: returns 1 with `out` the entry's name (unescaped),
 * or 0 with `out` "" when the text is not a version-3 registry, holds no entry
 * whose key equals `key`, or that entry has no non-empty name. Never partial: a
 * name longer than cap - 1 is 0. */
int reac_box_inst_registry_name(const char *json, size_t len, const char *key,
                                char *out, size_t cap);

/* Where the console keeps the registry: $XDG_STATE_HOME/openmixer/stageboxes.json,
 * else $HOME/.local/state/openmixer/stageboxes.json. Post: 0 with `out` set, or -1
 * when neither variable is set or the path does not fit. */
int reac_box_inst_registry_path(char *out, size_t cap);

/* The suffix for the box at `mac48`, reading the registry at `registry_path` (NULL:
 * none is read). Post: returns 1 when the registry named it, 0 when the key did, -1
 * when there is no box (mac48 == 0) or nothing fits — `out` is then "". */
int reac_box_inst(char *out, size_t cap, uint64_t mac48, const char *registry_path);

#endif /* REAC_BOX_INST_H */
