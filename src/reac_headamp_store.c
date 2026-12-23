// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>

#include "reac_headamp_store.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

struct reac_headamp_store {
	struct reac_headamp_store *next;
	const struct reac_headamp_stores *all;
	char ifname[NAME_MAX];
	char path[PATH_MAX], tmp[PATH_MAX];   /* fixed at the start: the writer reads them */

	struct reac_headamp_bank now;         /* what is kept */
	char last[REAC_HEADAMP_SAVED_MAX];    /* the file's text, "" while there is none */
	int dirty;                            /* `now` may differ from `last` */
	int failing;                          /* the last write failed, and it was said */
	uint64_t due_ns;                      /* no write starts before this */

	/* THE WRITE IN FLIGHT. The writer owns `text` and `err` from the thread's start to its
	 * store to `done`, the main loop before and after: nothing is shared at any one time. */
	int writing;
	pthread_t writer;
	char text[REAC_HEADAMP_SAVED_MAX];
	size_t len;
	int err;
	atomic_int done;
};

struct reac_headamp_stores {
	struct reac_headamp_store *first;
	char dir[PATH_MAX];
	int looked;                           /* the directory was made and asked about */
	int unwritable;                       /* ... and it cannot be written, which was said */
};

/* Make `dir` and every directory above it that is missing.
 *
 * Before: dir is an absolute path shorter than PATH_MAX.
 * After:  0 and dir exists, or -1 and errno says why. */
static int make_dir(const char *dir)
{
	char p[PATH_MAX];

	snprintf(p, sizeof p, "%s", dir);
	for (char *s = p + 1; *s; s++) {
		if (*s != '/')
			continue;
		*s = '\0';
		if (mkdir(p, 0700) != 0 && errno != EEXIST)
			return -1;
		*s = '/';
	}
	return mkdir(p, 0700) != 0 && errno != EEXIST ? -1 : 0;
}

/* One file, written whole: a new one, flushed, then renamed over the old one, then the
 * directory flushed, so neither a crash nor a power cut leaves half of it or none of it.
 *
 * Before: s->text holds s->len bytes; s->path and s->tmp are in s->all->dir.
 * After:  0 and the file holds the text, or an errno and the old file is as it was. */
static int write_file(const struct reac_headamp_store *s)
{
	int err = 0, fd = -1;

	for (int again = 0; again < 2 && fd < 0; again++) {
		if (again && (errno != ENOENT || make_dir(s->all->dir) != 0))
			break;
		fd = open(s->tmp, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
	}
	if (fd < 0)
		return errno;
	for (size_t at = 0; at < s->len && !err;) {
		ssize_t n = write(fd, s->text + at, s->len - at);
		if (n > 0)
			at += (size_t)n;
		else if (n == 0 || errno != EINTR)
			err = n == 0 ? EIO : errno;
	}
	if (!err && fsync(fd) != 0)
		err = errno;
	if (close(fd) != 0 && !err)
		err = errno;
	if (!err && rename(s->tmp, s->path) != 0)
		err = errno;
	if (err) {
		unlink(s->tmp);
		return err;
	}
	fd = open(s->all->dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (fd >= 0) {
		fsync(fd);
		close(fd);
	}
	return 0;
}

static void *writer_main(void *data)
{
	struct reac_headamp_store *s = data;
	s->err = write_file(s);
	atomic_store_explicit(&s->done, 1, memory_order_release);
	return NULL;
}

/* Hand the present table to a writer thread, if the file does not already hold it.
 *
 * Before: s->writing is 0.
 * After:  s->writing is 1 and the thread runs, and s->err is the thread's; or it is 0 and
 *         s->err is 0 because the file holds the table, or says why no thread was made. */
static void write_start(struct reac_headamp_store *s, uint64_t now_ns)
{
	pthread_attr_t a;
	const struct sched_param plain = { .sched_priority = 0 };
	int err;

	s->dirty = 0;
	s->err = 0;
	s->len = reac_headamp_saved_render(&s->now, s->text, sizeof s->text);
	if (!strcmp(s->text, s->last))
		return;
	s->due_ns = now_ns + REAC_HEADAMP_STORE_EVERY_NS;
	atomic_store_explicit(&s->done, 0, memory_order_relaxed);
	/* NEVER A REAL-TIME THREAD, whatever the daemon was started as. */
	pthread_attr_init(&a);
	pthread_attr_setinheritsched(&a, PTHREAD_EXPLICIT_SCHED);
	pthread_attr_setschedpolicy(&a, SCHED_OTHER);
	pthread_attr_setschedparam(&a, &plain);
	err = pthread_create(&s->writer, &a, writer_main, s);
	pthread_attr_destroy(&a);
	s->writing = err == 0;
	if (err)
		s->err = err;
}

/* What became of a write. Said when it fails and when it works again, not every time.
 *
 * Before: s->writing is 0, and s->err is the answer to the last write_start.
 * After:  s->last is the file's text, or s->dirty is 1 and the next try is later; a failure
 *         already said is not said again. */
static void write_ended(struct reac_headamp_store *s, uint64_t now_ns)
{
	if (s->err) {
		s->dirty = 1;
		s->due_ns = now_ns + REAC_HEADAMP_STORE_RETRY_NS;
		if (!s->failing)
			fprintf(stderr, "reac-pw: [%s] the head-amp values cannot be stored in %s: "
			        "%s. This run keeps them; a restart loses those set since. Tried again "
			        "every %d s\n", s->ifname, s->path, strerror(s->err),
			        (int)(REAC_HEADAMP_STORE_RETRY_NS / 1000000000ull));
	} else {
		memcpy(s->last, s->text, s->len + 1);
		if (s->failing)
			fprintf(stderr, "reac-pw: [%s] the head-amp values are stored in %s again\n",
			        s->ifname, s->path);
	}
	s->failing = s->err != 0;
}

/* Read the segment's file.
 *
 * Before: s->now is empty and s->path is set.
 * After:  s->now is what the file holds and s->last its text, or both are empty; a file
 *         that is there and was not used is named in the log. */
static void read_file(struct reac_headamp_store *s)
{
	char text[REAC_HEADAMP_SAVED_MAX];
	size_t len = 0;
	ssize_t n = 0;
	struct stat sb;
	/* O_NONBLOCK: a pipe under this name must not stop the daemon. */
	int fd = open(s->path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);

	const char *why = NULL;

	if (fd < 0 && (errno == ENOENT || errno == ENOTDIR))
		return;
	if (fd < 0 || fstat(fd, &sb) != 0)
		why = strerror(errno);
	else if (!S_ISREG(sb.st_mode))
		why = "it is not a file";
	while (!why && len < sizeof text && (n = read(fd, text + len, sizeof text - len)) != 0) {
		if (n < 0)
			why = strerror(errno);
		else
			len += (size_t)n;
	}
	if (fd >= 0)
		close(fd);
	if (why) {
		fprintf(stderr, "reac-pw: [%s] the stored head-amp values in %s cannot be read: %s. "
		        "The segment starts as if none were stored\n", s->ifname, s->path, why);
		return;
	}
	/* A FILE LONGER THAN ANY THIS DAEMON WRITES fills `text`, and no text of ours does. */
	enum reac_headamp_saved_fault f = reac_headamp_saved_parse(text, len, &s->now);
	if (f != REAC_HEADAMP_SAVED_OK) {
		fprintf(stderr, "reac-pw: [%s] the stored head-amp values in %s are refused: the "
		        "file is %s. None of it is used, and the segment starts as if none were "
		        "stored\n", s->ifname, s->path, reac_headamp_saved_fault_text(f));
		return;
	}
	memcpy(s->last, text, len);
	s->last[len] = '\0';
}

struct reac_headamp_stores *reac_headamp_stores_new(const char *dir)
{
	struct reac_headamp_stores *st = calloc(1, sizeof *st);
	if (st && dir)
		snprintf(st->dir, sizeof st->dir, "%s", dir);
	return st;
}

struct reac_headamp_store *reac_headamp_stores_get(struct reac_headamp_stores *st,
                                                   const char *ifname)
{
	struct reac_headamp_store *s;

	if (!st || !ifname || !ifname[0] || strchr(ifname, '/'))
		return NULL;
	for (s = st->first; s; s = s->next)
		if (!strcmp(s->ifname, ifname))
			return s;
	if (!st->looked) {
		st->looked = 1;
		if (!st->dir[0])
			fprintf(stderr, "reac-pw: head-amp values are not stored: no state directory "
			        "(none of STATE_DIRECTORY, XDG_STATE_HOME and HOME names one). A "
			        "restart starts from the configured table\n");
		else if (make_dir(st->dir) != 0 || access(st->dir, W_OK | X_OK) != 0) {
			st->unwritable = 1;
			fprintf(stderr, "reac-pw: head-amp values are not stored: the state directory "
			        "%s cannot be written: %s. A restart starts from the configured table\n",
			        st->dir, strerror(errno));
		}
	}
	s = calloc(1, sizeof *s);
	if (!s)
		return NULL;
	int n = snprintf(s->ifname, sizeof s->ifname, "%s", ifname);
	int p = snprintf(s->path, sizeof s->path, "%s/headamp-%s", st->dir, ifname);
	int t = snprintf(s->tmp, sizeof s->tmp, "%s/.headamp-%s.new", st->dir, ifname);
	if (n >= (int)sizeof s->ifname || p >= (int)sizeof s->path || t >= (int)sizeof s->tmp) {
		free(s);
		return NULL;
	}
	s->all = st;
	s->failing = st->unwritable;   /* said above, once for every segment */
	s->next = st->first;
	st->first = s;
	if (st->dir[0])
		read_file(s);
	return s;
}

void reac_headamp_store_start(struct reac_headamp_store *s,
                              const struct reac_headamp_setting *conf, int n_conf,
                              struct reac_headamp_bank *out)
{
	memset(out, 0, sizeof *out);
	if (!s) {
		reac_headamp_saved_configure(out, conf, n_conf);
		return;
	}
	reac_headamp_saved_configure(&s->now, conf, n_conf);
	*out = s->now;
	/* THE CONFIGURED TABLE GOES INTO A FILE THAT IS THERE, so the next start sees what was
	 * changed since. No file is made for it: a segment nobody set a value on has none, and
	 * a refused file stays for whoever looks at it until there is a value to keep. */
	if (s->last[0])
		s->dirty = 1;
}

void reac_headamp_store_note(struct reac_headamp_store *s, uint64_t mac48, uint8_t ch,
                             uint8_t param, uint8_t value)
{
	if (s && mac48 && reac_headamp_bank_set(&s->now, mac48, ch, param, value) == 0)
		s->dirty = 1;
}

void reac_headamp_stores_tick(struct reac_headamp_stores *st, uint64_t now_ns)
{
	if (!st || !st->dir[0])
		return;
	for (struct reac_headamp_store *s = st->first; s; s = s->next) {
		if (s->writing && atomic_load_explicit(&s->done, memory_order_acquire)) {
			pthread_join(s->writer, NULL);   /* it has nothing left to do */
			s->writing = 0;
			write_ended(s, now_ns);
		}
		if (s->dirty && !s->writing && now_ns >= s->due_ns) {
			write_start(s, now_ns);
			if (!s->writing && s->err)
				write_ended(s, now_ns);
		}
	}
}

int reac_headamp_stores_close(struct reac_headamp_stores *st, int wait_ms)
{
	struct timespec end;
	int rc = 0, hung = 0;

	if (!st)
		return 0;
	clock_gettime(CLOCK_MONOTONIC, &end);
	end.tv_sec += wait_ms / 1000;
	end.tv_nsec += (long)(wait_ms % 1000) * 1000000L;
	if (end.tv_nsec >= 1000000000L) {
		end.tv_sec++;
		end.tv_nsec -= 1000000000L;
	}
	for (struct reac_headamp_store *s = st->first, *next; s; s = next) {
		next = s->next;
		/* At most two rounds: the write in flight, and what changed after it started. */
		while (st->dir[0] && (s->writing || s->dirty)) {
			if (!s->writing)
				write_start(s, 0);
			if (s->writing && pthread_clockjoin_np(s->writer, NULL, CLOCK_MONOTONIC, &end) != 0)
				break;
			int wrote = s->writing;
			s->writing = 0;
			if (wrote || s->err)
				write_ended(s, 0);
			if (s->err) {
				rc = -1;
				break;
			}
		}
		if (s->writing) {
			/* THE WRITER STILL OWNS ITS STORE, so neither is freed: the process ends. */
			fprintf(stderr, "reac-pw: [%s] the disk did not answer in %d ms: %s may miss "
			        "the head-amp values set last\n", s->ifname, wait_ms, s->path);
			hung = 1;
			continue;
		}
		free(s);
	}
	if (hung)
		return -1;
	free(st);
	return rc;
}
