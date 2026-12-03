// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>

/* THE NODE PAIR IS NAMED AFTER THE BOX (trunk-VLAN spec §11, built 2026-12-03).
 *
 * The golden below is the CONTRACT both sides of the console implement: reac-pw renders
 * the suffix, and a console that remembers an edge onto `reac-capture.<suffix>` must
 * recognise the same string as a BOX's name and never parse it as a segment. The table
 * is copied verbatim into the console's own test (openmixer
 * packages/core/src/reac-box-node-suffix.test.ts); a row changed here and not there is
 * two renderings of one name.
 *
 * What it pins:
 *   1. the key is `reac:` + the MAC, lower-case, colon-separated — the registry's key;
 *   2. one rendering for a registry name and for the key: letters lower-cased, digits
 *      kept, every other run one `-`, no leading or trailing `-`;
 *   3. the registry name wins when a version-3 registry holds a non-empty one for the
 *      key; any other version, a missing entry, an empty name or a name that renders
 *      empty falls back to the key — never to the interface, the VLAN or an order. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "reac_box_inst.h"

static int fails;
#define CHK(c) do { \
	if (!(c)) { fails++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } \
} while (0)
#define CHKSTR(got, want) do { \
	if (strcmp((got), (want)) != 0) { fails++; \
		fprintf(stderr, "FAIL %s:%d: got '%s', want '%s'\n", __FILE__, __LINE__, (got), (want)); } \
} while (0)

/* ---- the golden: source string -> rendered suffix ------------------------------- */
static const struct { const char *src; const char *want; } RENDER[] = {
	{ "Drums",                     "drums" },
	{ "Stage L (S-1608)",          "stage-l-s-1608" },
	{ "reac:00:40:ab:c4:80:41",    "reac-00-40-ab-c4-80-41" },
	{ "REAC:00:40:AB:C4:08:BC",    "reac-00-40-ab-c4-08-bc" },
	{ "  --FOH  rack--  ",         "foh-rack" },
	{ "Monitors.wedge_3",          "monitors-wedge-3" },
	{ "Escenari Ç/Àrea 2",         "escenari-rea-2" },
	{ "x",                         "x" },
	{ "123",                       "123" },
};
static const char *const RENDER_EMPTY[] = { "", "   ", "---", "(·)", "ÇÀ" };

static void golden_render(void)
{
	char out[REAC_BOX_INST_MAX];
	for (size_t i = 0; i < sizeof RENDER / sizeof RENDER[0]; i++) {
		int n = reac_box_inst_render(out, sizeof out, RENDER[i].src);
		CHK(n == (int)strlen(RENDER[i].want));
		CHKSTR(out, RENDER[i].want);
	}
	for (size_t i = 0; i < sizeof RENDER_EMPTY / sizeof RENDER_EMPTY[0]; i++) {
		CHK(reac_box_inst_render(out, sizeof out, RENDER_EMPTY[i]) == -1);
		CHKSTR(out, "");
	}
	CHK(reac_box_inst_render(out, sizeof out, NULL) == -1);
	/* Too long is refused whole, never truncated into a different name. */
	char tiny[6];
	CHK(reac_box_inst_render(tiny, sizeof tiny, "abcdef") == -1);
	CHKSTR(tiny, "");
	CHK(reac_box_inst_render(tiny, sizeof tiny, "abcde") == 5);
	CHKSTR(tiny, "abcde");
}

static void golden_key(void)
{
	char key[32];
	CHK(reac_box_key(key, sizeof key, 0x0040abc48041ULL) == 0);
	CHKSTR(key, "reac:00:40:ab:c4:80:41");
	CHK(reac_box_key(key, sizeof key, 0x0040abc408bcULL) == 0);
	CHKSTR(key, "reac:00:40:ab:c4:08:bc");
	/* Bits above 48 are not part of a MAC. */
	CHK(reac_box_key(key, sizeof key, 0xff000040abc408bcULL) == 0);
	CHKSTR(key, "reac:00:40:ab:c4:08:bc");
	CHK(reac_box_key(key, sizeof key, 0) == -1);   /* no box, no key */
	CHKSTR(key, "");
	CHK(reac_box_key(key, 10, 0x0040abc408bcULL) == -1);
}

/* ---- the registry reader ---------------------------------------------------------- */
static const char REG_V3[] =
	"{\n"
	"  \"version\": 3,\n"
	"  \"boxes\": {\n"
	"    \"box-0001\": { \"name\": \"Virtual\", \"declaredModel\": \"S-1608\" },\n"
	"    \"box-7f3a\": { \"name\": \"Stage \\\"L\\\" (S-1608)\",\n"
	"                    \"key\": \"reac:00:40:ab:c4:80:41\",\n"
	"                    \"address\": { \"mac\": \"00:40:ab:c4:80:41\" },\n"
	"                    \"reacSegments\": [\"enp131s0\", \"enp131s0.11\"],\n"
	"                    \"width\": { \"in\": 16, \"out\": 8 } },\n"
	"    \"box-dup\":  { \"name\": \"Second holder\", \"key\": \"reac:00:40:ab:c4:80:41\" },\n"
	"    \"box-empty\": { \"name\": \"\", \"key\": \"reac:00:40:ab:c4:dc:9c\" },\n"
	"    \"box-sym\":  { \"name\": \"(·)\", \"key\": \"reac:00:40:ab:c4:25:80\" },\n"
	"    \"box-anon\": { \"key\": \"reac:00:40:ab:c4:08:bc\" }\n"
	"  }\n"
	"}\n";

static void golden_registry(void)
{
	char name[128];
	CHK(reac_box_inst_registry_name(REG_V3, strlen(REG_V3), "reac:00:40:ab:c4:80:41",
	                                name, sizeof name) == 1);
	CHKSTR(name, "Stage \"L\" (S-1608)");       /* unescaped, the FIRST holder's */
	CHK(reac_box_inst_registry_name(REG_V3, strlen(REG_V3), "reac:00:40:ab:c4:dc:9c",
	                                name, sizeof name) == 0);   /* empty name */
	CHK(reac_box_inst_registry_name(REG_V3, strlen(REG_V3), "reac:00:40:ab:c4:08:bc",
	                                name, sizeof name) == 0);   /* no name at all */
	CHK(reac_box_inst_registry_name(REG_V3, strlen(REG_V3), "reac:00:40:ab:c4:ff:ff",
	                                name, sizeof name) == 0);   /* not held */
	/* A virtual box has no key and can never be matched. */
	CHK(reac_box_inst_registry_name(REG_V3, strlen(REG_V3), "",
	                                name, sizeof name) == 0);

	/* Any other version is ignored WHOLE, as the console's loader does. */
	static const char V2[] = "{\"version\":2,\"boxes\":{\"b\":{\"name\":\"Drums\","
	                         "\"key\":\"reac:00:40:ab:c4:80:41\"}}}";
	CHK(reac_box_inst_registry_name(V2, strlen(V2), "reac:00:40:ab:c4:80:41",
	                                name, sizeof name) == 0);
	/* Version after the boxes still decides. */
	static const char LATE[] = "{\"boxes\":{\"b\":{\"key\":\"reac:00:40:ab:c4:80:41\","
	                           "\"name\":\"Drums\"}},\"version\":3}";
	CHK(reac_box_inst_registry_name(LATE, strlen(LATE), "reac:00:40:ab:c4:80:41",
	                                name, sizeof name) == 1);
	CHKSTR(name, "Drums");
	static const char *const BAD[] = { "", "[]", "{", "not json", "{\"version\":3}",
	                                   "{\"version\":3,\"boxes\":[1,2]}" };
	for (size_t i = 0; i < sizeof BAD / sizeof BAD[0]; i++)
		CHK(reac_box_inst_registry_name(BAD[i], strlen(BAD[i]), "reac:00:40:ab:c4:80:41",
		                                name, sizeof name) == 0);
}

/* ---- the whole answer, through a real file --------------------------------------- */
static void golden_inst(void)
{
	char dir[] = "/tmp/reac-box-inst-XXXXXX";
	if (!mkdtemp(dir)) {
		fails++;
		return;
	}
	char path[256];
	snprintf(path, sizeof path, "%s/stageboxes.json", dir);
	FILE *f = fopen(path, "w");
	CHK(f != NULL);
	if (f) {
		fputs(REG_V3, f);
		fclose(f);
	}
	char out[REAC_BOX_INST_MAX];
	CHK(reac_box_inst(out, sizeof out, 0x0040abc48041ULL, path) == 1);
	CHKSTR(out, "stage-l-s-1608");
	CHK(reac_box_inst(out, sizeof out, 0x0040abc4dc9cULL, path) == 0);   /* empty name */
	CHKSTR(out, "reac-00-40-ab-c4-dc-9c");
	CHK(reac_box_inst(out, sizeof out, 0x0040abc42580ULL, path) == 0);   /* renders empty */
	CHKSTR(out, "reac-00-40-ab-c4-25-80");
	CHK(reac_box_inst(out, sizeof out, 0x0040abc408bcULL, path) == 0);   /* unnamed */
	CHKSTR(out, "reac-00-40-ab-c4-08-bc");
	CHK(reac_box_inst(out, sizeof out, 0x0040abc48041ULL, NULL) == 0);   /* no registry */
	CHKSTR(out, "reac-00-40-ab-c4-80-41");
	char missing[300];
	snprintf(missing, sizeof missing, "%s/nope.json", dir);
	CHK(reac_box_inst(out, sizeof out, 0x0040abc48041ULL, missing) == 0);
	CHKSTR(out, "reac-00-40-ab-c4-80-41");
	CHK(reac_box_inst(out, sizeof out, 0, path) == -1);                  /* no box */
	CHKSTR(out, "");
	unlink(path);
	rmdir(dir);

	/* Where the registry lives. */
	char p[256];
	setenv("XDG_STATE_HOME", "/s", 1);
	CHK(reac_box_inst_registry_path(p, sizeof p) == 0);
	CHKSTR(p, "/s/openmixer/stageboxes.json");
	unsetenv("XDG_STATE_HOME");
	setenv("HOME", "/h", 1);
	CHK(reac_box_inst_registry_path(p, sizeof p) == 0);
	CHKSTR(p, "/h/.local/state/openmixer/stageboxes.json");
	unsetenv("HOME");
	CHK(reac_box_inst_registry_path(p, sizeof p) == -1);
}

int main(void)
{
	golden_render();
	golden_key();
	golden_registry();
	golden_inst();
	if (fails) {
		fprintf(stderr, "test_reac_box_inst: %d failure(s)\n", fails);
		return 1;
	}
	printf("test_reac_box_inst: ok\n");
	return 0;
}
