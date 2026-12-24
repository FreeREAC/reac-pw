// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>

/* The preamp values on the disk: when they are written, what a disk that fails or stops
 * does to the daemon, and what a file that is not ours does (src/reac_headamp_store.h).
 *
 * The clock is this file's own, so "once a second" is counted and not waited for. A disk
 * that stops is a pipe under the name the writer opens: the open waits for a reader, which
 * is what an open on a stuck disk does. */
#include "reac_headamp_store.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "reac_facts_pw.h"

#define CHK(c) do { if (!(c)) { fprintf(stderr, "FAIL: %s (line %d)\n", #c, __LINE__); return 1; } } while (0)
#define MS 1000000ull

static char base[] = "/tmp/reac-headamp-store-XXXXXX";
static char dir[128], path[192], tmp[192];

static uint64_t real_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* The box every value here is set on, packed, and its line in the file. */
#define BOX 0x0040ab010101ull
#define BOX_LINE "box 00:40:ab:01:01:01 "

/* The cells of the box's line in the file, or "" when there is no file. */
static const char *set_line(void)
{
	static char buf[REAC_HEADAMP_SAVED_MAX];
	int fd = open(path, O_RDONLY | O_NONBLOCK);   /* one arm puts a pipe there */
	FILE *f = fd < 0 ? NULL : fdopen(fd, "r");
	if (!f)
		return "";
	char *ok = fgets(buf, sizeof buf, f) ? fgets(buf, sizeof buf, f) : NULL;
	fclose(f);
	if (!ok || strncmp(buf, BOX_LINE, sizeof BOX_LINE - 1) != 0)
		return "(not our file)";
	buf[strcspn(buf, "\n")] = '\0';
	return buf + sizeof BOX_LINE - 1;
}

/* What a master of the segment starts with, as the box is sent it. */
static struct reac_headamp_bank bank;
static const char *start(struct reac_headamp_store *s, const struct reac_headamp_setting *conf,
                         int n)
{
	static char buf[REAC_HEADAMP_ASSERTED_MAX];
	struct reac_headamp_cells c;
	reac_headamp_store_start(s, conf, n, &bank);
	reac_headamp_bank_cells(&bank, BOX, &c);
	reac_headamp_asserted_render(&c, buf, sizeof buf);
	return buf;
}

/* Tick at one moment of the clock until the file says `want`: five real seconds at most.
 * Returns 1 when it does. */
static int until(struct reac_headamp_stores *st, uint64_t now, const char *want)
{
	for (uint64_t end = real_ns() + 5000 * MS; real_ns() < end; usleep(1000)) {
		reac_headamp_stores_tick(st, now);
		if (!strcmp(set_line(), want))
			return 1;
	}
	return 0;
}

/* Tick at one moment for `ms` real milliseconds, then return the file's `set` line. */
static const char *after(struct reac_headamp_stores *st, uint64_t now, int ms)
{
	for (uint64_t end = real_ns() + (uint64_t)ms * MS; real_ns() < end; usleep(1000))
		reac_headamp_stores_tick(st, now);
	return set_line();
}

/* stderr into a file while `on`, and how often it said `what`. */
static int saved_stderr = -1;
static char said_path[192];
static void listen_to_stderr(int on)
{
	fflush(stderr);
	if (on) {
		int fd = open(said_path, O_RDWR | O_CREAT | O_TRUNC, 0600);
		saved_stderr = dup(2);
		dup2(fd, 2);
		close(fd);
	} else {
		dup2(saved_stderr, 2);
		close(saved_stderr);
	}
}
static int said(const char *what)
{
	char line[8192];
	int n = 0;
	FILE *f = fopen(said_path, "r");
	while (f && fgets(line, sizeof line, f))
		n += strstr(line, what) != NULL;
	if (f)
		fclose(f);
	return n;
}

static int test_when_it_writes(void)
{
	const struct reac_headamp_setting conf = { 41, REAC_HEADAMP_PAD, 1 };
	uint64_t now = 100000 * MS;
	struct stat sb;

	struct reac_headamp_stores *st = reac_headamp_stores_new(dir);
	CHK(st && stat(dir, &sb) != 0);          /* nothing touched before a segment asks */
	struct reac_headamp_store *s = reac_headamp_stores_get(st, "seg0");
	CHK(s && reac_headamp_stores_get(st, "seg0") == s);
	CHK(stat(dir, &sb) == 0 && (sb.st_mode & 0777) == 0700);
	CHK(!strcmp(start(s, &conf, 1), "41:1=1"));
	/* NOBODY SET ANYTHING: no file. */
	CHK(!strcmp(after(st, now, 30), "") && stat(path, &sb) != 0);

	/* A cell is on the disk at the next tick ... */
	reac_headamp_store_note(s, BOX, 35, REAC_HEADAMP_PHANTOM, 1);
	CHK(until(st, now, "35:0=1"));
	CHK(stat(path, &sb) == 0 && (sb.st_mode & 0777) == 0600);
	CHK(stat(tmp, &sb) != 0);                /* and the new file is no longer beside it */
	/* ... and the ones after it wait for their turn, which is under a second away. */
	reac_headamp_store_note(s, BOX, 35, REAC_HEADAMP_SENS, 1);
	CHK(!strcmp(after(st, now + REAC_HEADAMP_STORE_EVERY_NS - 1, 60), "35:0=1"));
	reac_headamp_store_note(s, BOX, 35, REAC_HEADAMP_SENS, 2);
	now += REAC_HEADAMP_STORE_EVERY_NS;
	CHK(until(st, now, "35:0=1,35:2=2"));
	CHK(REAC_HEADAMP_STORE_EVERY_NS + 200 * MS <= 1000 * MS);

	/* THE SAME VALUE AGAIN writes nothing: the file that is there stays the same file. */
	CHK(stat(path, &sb) == 0);
	const ino_t ino = sb.st_ino;
	reac_headamp_store_note(s, BOX, 35, REAC_HEADAMP_SENS, 2);
	now += 10 * REAC_HEADAMP_STORE_EVERY_NS;
	after(st, now, 60);
	CHK(stat(path, &sb) == 0 && sb.st_ino == ino);
	/* Nor does a cell no table holds, or one that is for no box. */
	reac_headamp_store_note(s, 0, 35, REAC_HEADAMP_PHANTOM, 0);
	reac_headamp_store_note(s, BOX, REAC_HEADAMP_MAX_CH, 0, 1);
	reac_headamp_store_note(NULL, BOX, 0, 0, 1);
	CHK(!strcmp(after(st, now, 60), "35:0=1,35:2=2"));
	CHK(stat(path, &sb) == 0 && sb.st_ino == ino);

	/* THE CLOSE WRITES WHAT NO TICK DID, turn or no turn. */
	reac_headamp_store_note(s, BOX, 40, REAC_HEADAMP_PAD, 1);
	CHK(reac_headamp_stores_close(st, REAC_HEADAMP_STORE_EXIT_MS) == 0);
	CHK(!strcmp(set_line(), "35:0=1,35:2=2,40:1=1"));

	/* AND THE NEXT DAEMON STARTS THERE. */
	st = reac_headamp_stores_new(dir);
	s = reac_headamp_stores_get(st, "seg0");
	CHK(!strcmp(start(s, &conf, 1), "35:0=1,35:2=2,40:1=1,41:1=1"));
	CHK(bank.n == 1);       /* ... for the box they were set on, and for no other */
	CHK(!strcmp(after(st, now, 30), "35:0=1,35:2=2,40:1=1"));
	CHK(stat(path, &sb) == 0);
	const ino_t before = sb.st_ino;
	CHK(reac_headamp_stores_close(st, REAC_HEADAMP_STORE_EXIT_MS) == 0);
	CHK(stat(path, &sb) == 0 && sb.st_ino == before);

	/* A CHANGED CONFIGURATION IS IN THE FILE AFTER ONE START, with nobody setting a value.
	 * The pad a client took off is configured off, then on again: that is a change since
	 * the last start, so it wins. */
	const struct reac_headamp_setting off = { 41, REAC_HEADAMP_PAD, 0 };
	st = reac_headamp_stores_new(dir);
	s = reac_headamp_stores_get(st, "seg0");
	start(s, &conf, 1);
	reac_headamp_store_note(s, BOX, 41, REAC_HEADAMP_PAD, 0);
	CHK(reac_headamp_stores_close(st, REAC_HEADAMP_STORE_EXIT_MS) == 0);
	const struct reac_headamp_setting *const then[] = { &off, &conf };
	for (int i = 0; i < 2; i++) {
		st = reac_headamp_stores_new(dir);
		s = reac_headamp_stores_get(st, "seg0");
		CHK(!strcmp(start(s, then[i], 1), i ? "35:0=1,35:2=2,40:1=1,41:1=1"
		                                    : "35:0=1,35:2=2,40:1=1,41:1=0"));
		CHK(reac_headamp_stores_close(st, REAC_HEADAMP_STORE_EXIT_MS) == 0);
	}
	return 0;
}

static int test_a_disk_that_fails(void)
{
	uint64_t now = 100000 * MS;

	struct reac_headamp_stores *st = reac_headamp_stores_new(dir);
	struct reac_headamp_store *s = reac_headamp_stores_get(st, "seg0");
	CHK(s);
	/* A directory under the name the writer opens: no write can succeed. */
	CHK(mkdir(tmp, 0700) == 0);
	listen_to_stderr(1);
	reac_headamp_store_note(s, BOX, 1, REAC_HEADAMP_PHANTOM, 1);
	after(st, now, 60);
	now += REAC_HEADAMP_STORE_RETRY_NS;
	after(st, now, 60);
	listen_to_stderr(0);
	CHK(said("cannot be stored") == 1);      /* twice tried, once said */
	CHK(!strcmp(set_line(), "35:0=1,35:2=2,40:1=1"));     /* the old file is whole */
	CHK(!strcmp(start(s, NULL, 0), "1:0=1,35:0=1,35:2=2,40:1=1")); /* and this run has it */
	/* THE DISK COMES BACK, and the value goes there without another change. */
	CHK(rmdir(tmp) == 0);
	listen_to_stderr(1);
	CHK(!strcmp(after(st, now + REAC_HEADAMP_STORE_RETRY_NS - 1, 60), "35:0=1,35:2=2,40:1=1"));
	int back = until(st, now + REAC_HEADAMP_STORE_RETRY_NS, "1:0=1,35:0=1,35:2=2,40:1=1");
	/* the word follows the file, by the flush of the directory: as long as the disk takes */
	for (uint64_t end = real_ns() + 5000 * MS; !said("again") && real_ns() < end; usleep(1000))
		reac_headamp_stores_tick(st, now + REAC_HEADAMP_STORE_RETRY_NS);
	listen_to_stderr(0);
	CHK(back && said("again") == 1);

	/* THE WHOLE DIRECTORY GOES AWAY under a running daemon: it is made again. */
	CHK(unlink(path) == 0 && rmdir(dir) == 0);
	reac_headamp_store_note(s, BOX, 1, REAC_HEADAMP_PHANTOM, 0);
	CHK(until(st, now + 3 * REAC_HEADAMP_STORE_RETRY_NS, "1:0=0,35:0=1,35:2=2,40:1=1"));

	/* A CLOSE THAT CANNOT WRITE says so and does not wait. */
	CHK(mkdir(tmp, 0700) == 0);
	reac_headamp_store_note(s, BOX, 1, REAC_HEADAMP_PHANTOM, 1);
	listen_to_stderr(1);
	uint64_t t0 = real_ns();
	int rc = reac_headamp_stores_close(st, 5000);
	listen_to_stderr(0);
	CHK(rc == -1 && real_ns() - t0 < 2000 * MS && said("cannot be stored") == 1);
	CHK(rmdir(tmp) == 0);
	return 0;
}

/* THE MAIN LOOP DOES NOT WAIT FOR A DISK THAT STOPPED, and an exit waits no longer than it
 * is told to. */
static int test_a_disk_that_stops(void)
{
	uint64_t now = 100000 * MS;
	struct reac_headamp_stores *st = reac_headamp_stores_new(dir);
	struct reac_headamp_store *s = reac_headamp_stores_get(st, "seg0");
	CHK(s && mkfifo(tmp, 0600) == 0);
	reac_headamp_store_note(s, BOX, 2, REAC_HEADAMP_PAD, 1);
	uint64_t worst = 0;
	for (int i = 0; i < 50; i++, now += 200 * MS) {
		uint64_t t0 = real_ns();
		reac_headamp_store_note(s, BOX, 2, REAC_HEADAMP_SENS, (uint8_t)i);
		reac_headamp_stores_tick(st, now);
		if (real_ns() - t0 > worst)
			worst = real_ns() - t0;
		usleep(1000);
	}
	printf("the longest of 50 ticks with a stopped disk: %.3f ms\n", (double)worst / 1e6);
	CHK(worst < 100 * MS);
	listen_to_stderr(1);
	uint64_t t0 = real_ns();
	int rc = reac_headamp_stores_close(st, 300);
	uint64_t took = real_ns() - t0;
	listen_to_stderr(0);
	CHK(rc == -1 && took >= 299 * MS && took < 3000 * MS);
	CHK(said("did not answer") == 1);
	CHK(!strcmp(set_line(), "1:0=0,35:0=1,35:2=2,40:1=1"));   /* the old file is whole */
	/* Let the writer go, so nothing of this file runs after main. */
	int fd = open(tmp, O_RDONLY | O_NONBLOCK);
	CHK(fd >= 0);
	struct stat sb;
	for (int i = 0; i < 5000 && stat(tmp, &sb) == 0; i++)
		usleep(1000);
	close(fd);
	CHK(stat(tmp, &sb) != 0);
	usleep(20000);
	return 0;
}

static int test_a_file_that_is_not_ours(void)
{
	const struct reac_headamp_setting conf = { 41, REAC_HEADAMP_PAD, 1 };
	static const char *const why[] = { "damaged", "it is not a file", "it is not a file" };

	for (int i = 0; i < 3; i++) {
		unlink(path);
		rmdir(path);
		if (i == 0) {
			/* longer than any we write, and good up to there */
			FILE *f = fopen(path, "w");
			CHK(f);
			for (int k = 0; k < 3 * REAC_HEADAMP_SAVED_MAX; k++)
				fputc('0' + k % 10, f);
			fclose(f);
		} else {
			CHK((i == 1 ? mkfifo(path, 0600) : mkdir(path, 0700)) == 0);
		}
		struct stat was, is;
		CHK(stat(path, &was) == 0);
		struct reac_headamp_stores *st = reac_headamp_stores_new(dir);
		listen_to_stderr(1);
		struct reac_headamp_store *s = reac_headamp_stores_get(st, "seg0");
		int as_configured = !strcmp(start(s, &conf, 1), "41:1=1");
		after(st, 100000 * MS, 20);
		int rc = reac_headamp_stores_close(st, REAC_HEADAMP_STORE_EXIT_MS);
		listen_to_stderr(0);
		CHK(as_configured && rc == 0);
		CHK(said(path) == 1 && said(why[i]) == 1);
		/* It stays for whoever looks at it: there was no value to keep in its place. */
		CHK(stat(path, &is) == 0 && is.st_ino == was.st_ino);
	}
	rmdir(path);
	return 0;
}

static int test_nowhere_to_keep_it(void)
{
	const struct reac_headamp_setting conf[] = { { 7, REAC_HEADAMP_PAD, 1 },
	                                             { 7, REAC_HEADAMP_PAD, 0 } };
	char under[256];
	snprintf(under, sizeof under, "%s/a-file/reac-pw", base);
	FILE *f = fopen(under, "w");   /* no such directory yet, so this makes nothing */
	CHK(!f);
	under[strlen(under) - strlen("/reac-pw")] = '\0';
	CHK((f = fopen(under, "w")) != NULL);
	fclose(f);
	strcat(under, "/reac-pw");

	const char *const where[] = { under, "", NULL };
	for (int i = 0; i < 3; i++) {
		struct reac_headamp_stores *st = reac_headamp_stores_new(where[i]);
		listen_to_stderr(1);
		struct reac_headamp_store *s = reac_headamp_stores_get(st, "seg0");
		struct reac_headamp_store *o = reac_headamp_stores_get(st, "seg1");
		CHK(s && o && s != o);
		reac_headamp_store_note(s, BOX, 35, REAC_HEADAMP_PHANTOM, 1);
		reac_headamp_store_note(o, BOX, 36, REAC_HEADAMP_PHANTOM, 1);
		after(st, 100000 * MS, 40);
		after(st, 100000 * MS + REAC_HEADAMP_STORE_RETRY_NS, 40);
		/* A RE-OPEN OF THE NODE still has them: they are kept in memory. */
		int still = !strcmp(start(s, conf, 1), "7:1=1,35:0=1");
		uint64_t t0 = real_ns();
		reac_headamp_stores_close(st, 5000);
		uint64_t took = real_ns() - t0;
		listen_to_stderr(0);
		CHK(still && took < 2000 * MS);
		CHK(said("state directory") == 1 && said("") == 1);   /* once, for both, and no more */
	}
	/* NO STORE AT ALL (REACPW_NO_HEADAMP): the configured table, the last value of a cell. */
	CHK(reac_headamp_stores_get(NULL, "seg0") == NULL);
	CHK(!strcmp(start(NULL, conf, 2), "7:1=0") && bank.n == 0);
	reac_headamp_stores_tick(NULL, 0);
	CHK(reac_headamp_stores_close(NULL, 0) == 0);
	/* A name that is no file name keeps nothing, and touches nothing. */
	struct reac_headamp_stores *st = reac_headamp_stores_new(dir);
	CHK(!reac_headamp_stores_get(st, "../seg0") && !reac_headamp_stores_get(st, "") &&
	    !reac_headamp_stores_get(st, NULL));
	CHK(reac_headamp_stores_close(st, 0) == 0);
	CHK(unlink((under[strlen(under) - strlen("/reac-pw")] = '\0', under)) == 0);
	return 0;
}

int main(void)
{
	if (!mkdtemp(base))
		return 2;
	snprintf(dir, sizeof dir, "%s/state/reac-pw", base);
	snprintf(path, sizeof path, "%s/headamp-seg0", dir);
	snprintf(tmp, sizeof tmp, "%s/.headamp-seg0.new", dir);
	snprintf(said_path, sizeof said_path, "%s/said", base);

	int rc = test_when_it_writes() || test_a_disk_that_fails() || test_a_disk_that_stops() ||
	         test_a_file_that_is_not_ours() || test_nowhere_to_keep_it();
	unlink(said_path);
	unlink(path);
	rmdir(dir);
	dir[strlen(dir) - strlen("/reac-pw")] = '\0';
	rmdir(dir);
	rmdir(base);
	if (!rc)
		printf("reac_headamp_store: OK\n");
	return rc;
}
