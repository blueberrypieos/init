/*
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The Blueberry Pie OS Authors
 *
 * guard.h: which process pie-memguard ends, and when it looks again.
 *
 *   uint64_t limit = mg_limit(usable);
 *   mg_jammed(&jam, now, mg_waits(unused, reserve), in, out);
 *   if (mg_short(&state, now, avail, coming, limit, &jam)) {
 *           for (i = 0; i < n; i++) p[i].rank = mg_rank(&p[i], parent, grandparent);
 *           mg_children(p, n);
 *           need = mg_need(avail + coming, limit);
 *           n = mg_choose(p, n, need, picks, MG_PICKS, &held);
 *           before each one: stop unless mg_still(&state, avail, coming, limit, &jam)
 *           mg_acted(&state, now, avail, need, held, size of the ended ones);
 *   }
 *   sleep mg_wait(&state, avail, limit, cpus) milliseconds
 *   if (mg_stuck(&stuck, now, avail, limit, after)) restart
 *
 * jam.jammed: programs wait for memory at every look, and compressing frees
 * nothing. It is a second reason to act, beside too little avail. unused is the
 * free memory. The kernel lets a program wait when no more than reserve of it is
 * left. in and out are the bytes that went into the compressor and what became
 * of them. When they cannot be read, the caller sets jam to nothing but waits.
 * While the caller itself was held up, mg_goes_on() takes the place of looks.
 *
 * coming is the size of the ended programs for which mg_coming() holds. A path
 * that cannot be read is empty, and then name is what the kernel calls the
 * process. A parent that is not found is NULL. held is the size of all the
 * programs that the ones to end were chosen from.
 *
 * Nothing here allocates memory or asks the system.
 */
#ifndef GUARD_H
#define GUARD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#define MG_MB           (1024ULL * 1024)
#define MG_PERCENT      12
#define MG_LIMIT_MAX    (1024 * MG_MB)
#define MG_SMALLEST     (4 * MG_MB)
#define MG_PICKS        64
#define MG_LOGIN_UID    501
#define MG_SYSTEM_UID   0xfffffff0U
#define MG_FAST         50
#define MG_STEADY       200
#define MG_SLOW         1000
#define MG_CREDIT       15000
#define MG_LOOKS        32
#define MG_SEEN         400
#define MG_SEEN_LAST    100
#define MG_SEEN_MOST    1000
#define MG_SOON         1000
#define MG_TRIES        5
#define MG_REST         600000
#define MG_PLENTY       3
#define MG_JAM          2000
#define MG_JAM_GAP      1000
#define MG_JAM_BYTES    (16 * MG_MB)
#define MG_COMING       3000
#define MG_RELEASE      200

enum mg_rank { MG_NEVER, MG_PROGRAM, MG_SERVICE, MG_SERVICE_MAIN, MG_LAST };

enum { MG_MARK_PACKAGE = 1, MG_MARK_ADMIN = 2 };

struct mg_proc {
	pid_t pid, ppid;
	uid_t uid, ruid, svuid;
	int version;
	uint64_t size;
	const char *path, *name;
	unsigned reads;
	int marks;
	enum mg_rank rank;
	bool gone_soon;
};

struct mg_state {
	struct { uint64_t when, avail; } look[MG_LOOKS];
	size_t next;
	bool falls, enough, by_jam, jams;
	unsigned tries;
	uint64_t acted, before, hope;
};

struct mg_jam {
	uint64_t since, last, in, out;
	bool jammed, waits;
};

struct mg_stuck {
	bool counting;
	uint64_t last, gone;
};

uint64_t mg_limit(uint64_t usable);
uint64_t mg_need(uint64_t avail, uint64_t limit);
bool mg_short(struct mg_state *s, uint64_t now, uint64_t avail, uint64_t coming, uint64_t limit, const struct mg_jam *j);
bool mg_still(const struct mg_state *s, uint64_t avail, uint64_t coming, uint64_t limit, const struct mg_jam *j);
bool mg_waits(uint64_t unused, uint64_t reserve);
bool mg_jammed(struct mg_jam *j, uint64_t now, bool waits, uint64_t in, uint64_t out);
void mg_goes_on(struct mg_jam *j, uint64_t now, bool waits);
bool mg_coming(uint64_t now, uint64_t ended, uint64_t gone, uint64_t size);
void mg_acted(struct mg_state *s, uint64_t now, uint64_t avail, uint64_t need, uint64_t held, uint64_t ended);
unsigned mg_wait(const struct mg_state *s, uint64_t avail, uint64_t limit, unsigned cpus);
enum mg_rank mg_rank(const struct mg_proc *p, const struct mg_proc *parent, const struct mg_proc *grandparent);
void mg_children(struct mg_proc *p, size_t n);
size_t mg_choose(const struct mg_proc *p, size_t n, uint64_t need, size_t *picks, size_t max, uint64_t *held);
size_t mg_marks(char *text, char **lines, size_t max);
bool mg_stuck(struct mg_stuck *s, uint64_t now, uint64_t avail, uint64_t limit, uint64_t after);
bool mg_server(const char *target, const char *model);
void mg_clean(const char *in, char *out, size_t len);

#endif
