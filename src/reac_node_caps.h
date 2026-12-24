// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>

/* reac_node_caps — the enrolled box's capabilities, as the `omx.caps` document on the
 * segment's door (FreeREAC/reac-pw#27; the format is the console's node-capabilities
 * reference, spec 2026-10-17-uniform-node-capabilities §4b, §4c, §8a step 3).
 *
 * The node information is the device's contract: a reader learns the box's preamps from
 * this one property and holds no REAC table of its own. Every number in the document is
 * libreac's declaration, never retyped here: the gain travel is 0..REAC_HEADAMP_SENS_MAX
 * steps of REAC_HEADAMP_SENS_STEP_CDB, the come-up gain is reac_headamp_default(SENS),
 * the pad's offset is REAC_HEADAMP_PAD_CDB. No build dependency on omx-contract (the
 * operator's ruling of 2026-10-17, Q7): the words below are the reference document's.
 *
 * What this slice publishes: `omx.caps`, the box's inputs as one group naming the
 * reac-capture node they arrive on. NOT yet: `omx.ctl.*` and the `omx.ctl.<in|out>.<n>.<word>`
 * write door, and the retirement of reac.headamp.caps / .channels / .sens.max and the
 * reac.headamp.<ch>.<param> door, which land with the console's actuator in one deploy
 * (spec §8a steps 3-4). */
#ifndef REACPW_NODE_CAPS_H
#define REACPW_NODE_CAPS_H

#include <stddef.h>
#include <stdint.h>

/* The property the document rides on, and the format version it is written against. */
#define REAC_PROP_NODE_CAPS    "omx.caps"
#define REAC_NODE_CAPS_VERSION 1

/* Room for the whole document: a fixed shape around one model name, one MAC and one
 * node name, each bounded by its own declaration. */
#define REAC_NODE_CAPS_MAX 1024

/* What the door knows about the enrolled box. */
struct reac_node_caps_box {
	const char *model;          /* the box's display name; NULL or "" = unnamed */
	uint64_t mac48;             /* the box's own address; 0 = not latched */
	int inputs;                 /* the box's preamp inputs (its declared input width) */
	const char *capture_node;   /* node.name of the reac-capture its inputs arrive on */
};

/* The reac-capture node's name for a segment instance: "reac-capture.<inst>", or
 * "reac-capture" for the lone unnamed segment. The ONE spelling: reac_source_node_new names
 * the node with it and the door names the same node in the document's `inputs.node`.
 * Post: `out` holds the name (truncated to `cap`); returns its length. */
size_t reac_capture_node_name(const char *inst, char *out, size_t cap);

/* Compose the `omx.caps` document for `box` into `out` (`cap` bytes, NUL-terminated).
 *
 * Pre: `out` != NULL, `cap` >= 1.
 * Post: returns the document's length (> 0) and `out` holds one JSON object; or returns 0
 * and `out` is "" when there is nothing to describe (NULL `box`, no inputs, no capture
 * node) or it would not fit. "" is what the door stamps then: update_properties merges,
 * so a departed box's document has to be overwritten, and a reader takes a value that is
 * not a JSON object as no document. The key (`reac:<mac>`) and `address.mac` are present
 * only when the MAC is latched. */
size_t reac_node_caps_compose(const struct reac_node_caps_box *box, char *out, size_t cap);

#endif
