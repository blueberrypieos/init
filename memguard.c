/*
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The Blueberry Pie OS Authors
 *
 * memguard.c: pie-memguard ends the largest program before memory runs out.
 *
 *   pie-memguard        run as the launchd job com.blueberrypieos.system.memguard
 *   pie-memguard -n     print what it would do now, and exit
 *
 * See pie-memguard(8) for which processes it takes. Needs root.
 */
#include <dirent.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <libkern/OSCacheControl.h>
#include <libproc.h>
#include <limits.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/mach_vm.h>
#include <mach/semaphore.h>
#include <mach/thread_policy.h>
#include <os/lock.h>
#include <pthread.h>
#include <pwd.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/proc.h>
#include <sys/reboot.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <syslog.h>
#include <unistd.h>

#include "guard.h"

#define OFF_FILE        "/private/etc/pie/memguard.off"
#define PACKAGE_MARKS   "/usr/share/pie/memguard.d"
#define ADMIN_MARKS     "/private/etc/pie/memguard.d"
#define RESTART_FILE    "/private/etc/pie/memguard.restart"
#define NOTE_FOLDER     "/private/var/db"
#define NOTE_FILE       "pie-memguard.last"
#define NOTE_BYTES      512
#define SMALL_MACHINE   (3ULL << 30)
#define PIDS            2048
#define COUNTS          7
#define PACKED          5
#define AVAIL_COUNTS    3
#define MARKS           128
#define MARK_BYTES      8192
#define EVENTS          256
#define PENDING_KEPT    30000
#define PAUSE           5000
#define REREAD          60000
#define PRACTICE        (16 * MG_MB)
#define TOP             3
#define STEP_STACK      (128 * 1024)
#ifndef RESTART_AFTER
#define RESTART_AFTER   300000
#endif
#ifndef RESTART_HOUR
#define RESTART_HOUR    3600000
#endif
#ifndef NOTE_WAIT
#define NOTE_WAIT       2000
#endif
#ifndef INIT_WAIT
#define INIT_WAIT       120000
#endif
#ifndef SYNC_WAIT
#define SYNC_WAIT       20000
#endif
#ifndef CALL_WAIT
#define CALL_WAIT       20000
#endif
#define PATH_KEPT       256
#define PATHS           (1 + PIDS * PATH_KEPT)
#define IDENTITY        18

struct identity {
	struct proc_bsdinfo bsd;
	struct {
		uint8_t uuid[16];
		uint64_t unique, parent;
		int32_t version, parent_version;
		uint64_t reserved[2];
	} id;
};

struct mark {
	char path[PATH_KEPT];
	int from;
};

struct event {
	pid_t pid;
	uid_t uid;
	uint64_t size, avail;
	bool nothing;
	char name[64];
};

extern int reboot3(uint64_t, ...);
extern int reboot_np(int, const char *);

enum { STEP_CLOCK, STEP_NOTE, STEP_INIT, STEP_SYNC, STEP_CALL, STEPS };

struct holders {
	size_t n;
	struct { pid_t pid; uint64_t size; char name[48]; } top[TOP];
};

struct pending {
	pid_t pid;
	int version;
	uint64_t size, when, gone;
};

struct table {
	size_t n;
	uint64_t when;
	struct mg_proc procs[PIDS];
	char paths[PATHS];
};

static mach_timebase_info_data_t timebase;
static uint64_t usable, limit, unused, reserve;
static vm_size_t page;
static unsigned cpus = 2;
static struct { int mib[CTL_MAXNAME]; size_t len; } counts[COUNTS];

static struct mark marks[MARKS];
static size_t nmarks;
static os_unfair_lock marks_lock = OS_UNFAIR_LOCK_INIT;

static pid_t pids[PIDS + 1];
static char path[PROC_PIDPATHINFO_MAXSIZE];
static struct table tables[2];
static struct mg_proc *procs = tables[0].procs;
static size_t picks[MG_PICKS];
static struct pending pending[MG_PICKS * 2];

static struct event events[EVENTS];
static _Atomic unsigned event_in, event_out, events_lost;
static semaphore_t event_ready;
static int console = -1;

static bool restart_on;
static int note_fd = -1;
static struct holders holders;
static os_unfair_lock holders_lock = OS_UNFAIR_LOCK_INIT;
static _Atomic bool restart_refused, ending;
static semaphore_t step_ready[STEPS];
static _Atomic int step_done[STEPS];

static uint64_t
now(void)
{
	return mach_continuous_time() * timebase.numer / timebase.denom / 1000000;
}

static void
nap(unsigned ms)
{
	mach_wait_until(mach_absolute_time() + (uint64_t)ms * 1000000 * timebase.denom / timebase.numer);
}

static bool
find_counts(void)
{
	static const char *const names[] = {
		"vm.page_free_count", "vm.page_pageable_internal_count", "vm.page_pageable_external_count",
		"vm.page_wire_count", "vm.compressor_bytes_used",
		"vm.compressor_input_bytes", "vm.compressor_compressed_bytes"
	};
	for (size_t i = 0; i < COUNTS; i++) {
		counts[i].len = CTL_MAXNAME;
		if (sysctlnametomib(names[i], counts[i].mib, &counts[i].len) != 0) {
			warn("%s", names[i]);
			if (i < PACKED) {
				return false;
			}
			counts[i].len = 0;
		}
	}
	return true;
}

static bool
count(size_t i, uint64_t *v)
{
	size_t n = sizeof(*v);
	*v = 0;
	return counts[i].len != 0 && sysctl(counts[i].mib, (u_int)counts[i].len, v, &n, NULL, 0) == 0;
}

static bool
available(uint64_t *avail, uint64_t *nobodys)
{
	uint64_t v[AVAIL_COUNTS];
	*avail = 0;
	for (size_t i = 0; i < AVAIL_COUNTS; i++) {
		if (!count(i, &v[i])) {
			return false;
		}
		*avail += v[i] * page;
	}
	if (nobodys != NULL) {
		*nobodys = v[0] * page;
	}
	return true;
}

static bool
measure(struct mg_jam *jam, uint64_t *avail)
{
	uint64_t in, out, t = now();
	if (!available(avail, &unused)) {
		return false;
	}
	if (count(PACKED, &in) && count(PACKED + 1, &out) && now() - t <= MG_JAM_GAP) {
		mg_jammed(jam, t, mg_waits(unused, reserve), in, out);
	} else {
		*jam = (struct mg_jam){ .waits = true };
	}
	return true;
}

static bool
measure_again(struct mg_jam *jam, uint64_t *avail)
{
	uint64_t t = now();
	if (!available(avail, &unused)) {
		return false;
	}
	mg_goes_on(jam, t, mg_waits(unused, reserve));
	return true;
}

static bool
identify(pid_t pid, struct identity *who)
{
	return proc_pidinfo(pid, IDENTITY, 0, who, sizeof(*who)) == (int)sizeof(*who) && who->bsd.pbi_status != SZOMB;
}

static bool
same_process(pid_t pid, int version)
{
	struct identity who;
	return identify(pid, &who) && who.id.version == version;
}

static bool
end_process(const struct mg_proc *p)
{
	audit_token_t token = { 0 };
	token.val[5] = (unsigned)p->pid;
	token.val[7] = (unsigned)p->version;
	return proc_signal_with_audittoken(&token, SIGKILL) == 0;
}

static const struct mg_proc *
by_pid(const struct mg_proc *p, size_t n, pid_t pid)
{
	for (size_t i = 0; i < n; i++) {
		if (p[i].pid == pid) {
			return &p[i];
		}
	}
	return NULL;
}

static void add_pending(const struct mg_proc *p, uint64_t t, uint64_t gone);

static size_t
look(void)
{
	const struct table *before = procs == tables[0].procs ? &tables[0] : &tables[1];
	struct table *t = before == &tables[0] ? &tables[1] : &tables[0];
	int all = proc_listallpids(pids, sizeof(pids));
	size_t n = 0, used = 1;
	uint64_t at = now();
	pid_t self = getpid();
	procs = t->procs;
	all = all > PIDS ? 0 : all;
	os_unfair_lock_lock(&marks_lock);
	for (int i = 0; i < all; i++) {
		struct identity who;
		const struct proc_bsdinfo *b = &who.bsd;
		struct rusage_info_v2 r;
		struct mg_proc *p = &procs[n];
		if (pids[i] <= 0 || pids[i] == self) {
			continue;
		}
		const struct mg_proc *old = by_pid(before->procs, before->n, pids[i]);
		if (!identify(pids[i], &who)) {
			if (old != NULL && old->size > 0 && at - before->when < MG_COMING) {
				add_pending(old, at, at);
			}
			continue;
		}
		p->pid = pids[i];
		p->ppid = (pid_t)b->pbi_ppid;
		p->uid = b->pbi_uid;
		p->ruid = b->pbi_ruid;
		p->svuid = b->pbi_svuid;
		p->version = who.id.version;
		p->size = proc_pid_rusage(pids[i], RUSAGE_INFO_V2, (rusage_info_t *)&r) == 0 ? r.ri_phys_footprint : 0;
		p->path = p->name = t->paths;
		p->marks = 0;
		p->rank = MG_NEVER;
		p->gone_soon = false;
		const char *known = old != NULL && old->version == p->version ? old->path : "", *read = known;
		if (known[0] == '\0' || old->reads < 2) {
			read = proc_pidpath(pids[i], path, sizeof(path)) > 0 ? path : "";
		}
		p->reads = strcmp(read, known) == 0 ? 2 : 1;
		size_t len = strlen(read) + 1;
		if (len > 1 && len <= PATH_KEPT) {
			p->path = memcpy(t->paths + used, read, len);
			used += len;
		}
		if (p->path[0] == '\0') {
			p->name = memcpy(t->paths + used, b->pbi_name, sizeof(b->pbi_name));
			used += strnlen(b->pbi_name, sizeof(b->pbi_name) - 1) + 1;
		}
		for (size_t k = 0; k < nmarks && p->path[0] != '\0'; k++) {
			if (strcmp(marks[k].path, p->path) == 0) {
				p->marks |= marks[k].from;
			}
		}
		n++;
	}
	os_unfair_lock_unlock(&marks_lock);
	t->n = n;
	t->when = at;
	return n;
}

static void
rank_all(size_t n)
{
	for (size_t i = 0; i < n; i++) {
		const struct mg_proc *parent = by_pid(procs, n, procs[i].ppid);
		const struct mg_proc *grandparent = parent != NULL ? by_pid(procs, n, parent->ppid) : NULL;
		procs[i].rank = mg_rank(&procs[i], parent, grandparent);
	}
	mg_children(procs, n);
}

static uint64_t
check_pending(uint64_t t)
{
	uint64_t coming = 0;
	for (size_t i = 0; i < sizeof(pending) / sizeof(pending[0]); i++) {
		struct pending *q = &pending[i];
		if (q->pid == 0) {
			continue;
		}
		if (q->gone == 0 && !same_process(q->pid, q->version)) {
			q->gone = t;
		}
		if (mg_coming(t, q->when, q->gone, q->size)) {
			coming += q->size;
		} else if (q->gone != 0 || t - q->when > PENDING_KEPT) {
			q->pid = 0;
		}
	}
	return coming;
}

static void
skip_pending(size_t n)
{
	for (size_t i = 0; i < n; i++) {
		for (size_t k = 0; k < sizeof(pending) / sizeof(pending[0]); k++) {
			if (pending[k].pid == procs[i].pid && pending[k].version == procs[i].version) {
				procs[i].gone_soon = true;
			}
		}
	}
}

static void
add_pending(const struct mg_proc *p, uint64_t t, uint64_t gone)
{
	struct pending *least = NULL;
	uint64_t worth = 0;
	for (size_t i = 0; gone != 0 && i < sizeof(pending) / sizeof(pending[0]); i++) {
		if (pending[i].pid == p->pid && pending[i].version == p->version) {
			return;
		}
	}
	for (size_t i = 0; i < sizeof(pending) / sizeof(pending[0]); i++) {
		struct pending *q = &pending[i];
		if (q->pid == 0) {
			least = q;
			worth = 0;
			break;
		}
		if (least == NULL || q->size < worth) {
			least = q;
			worth = q->size;
		}
	}
	if (worth < p->size) {
		*least = (struct pending){ p->pid, p->version, p->size, t, gone };
	}
}

static const char *
short_name(const struct mg_proc *p)
{
	const char *slash = strrchr(p->path, '/');
	return slash != NULL ? slash + 1 : p->name[0] != '\0' ? p->name : "?";
}

static void
tell(const struct mg_proc *p, uint64_t avail)
{
	unsigned in = atomic_load(&event_in);
	if (in - atomic_load(&event_out) >= EVENTS) {
		atomic_fetch_add(&events_lost, 1);
		return;
	}
	struct event *e = &events[in % EVENTS];
	memset(e, 0, sizeof(*e));
	e->avail = avail;
	e->nothing = p == NULL;
	if (p != NULL) {
		e->pid = p->pid;
		e->uid = p->uid;
		e->size = p->size;
		mg_clean(short_name(p), e->name, sizeof(e->name));
	}
	atomic_store(&event_in, in + 1);
	semaphore_signal(event_ready);
}

static void
set_priority(void)
{
	double ms = (double)timebase.denom / timebase.numer * 1e6;
	thread_time_constraint_policy_data_t p = { 0, (uint32_t)(10 * ms), (uint32_t)(20 * ms), TRUE };
	setpriority(PRIO_PROCESS, 0, -20);
	if (thread_policy_set(pthread_mach_thread_np(pthread_self()), THREAD_TIME_CONSTRAINT_POLICY,
	    (thread_policy_t)&p, THREAD_TIME_CONSTRAINT_POLICY_COUNT) != KERN_SUCCESS) {
		syslog(LOG_WARNING, "cannot raise the priority");
	}
}

static void
do_step(int step, unsigned ms)
{
	uint64_t end = now() + ms;
	atomic_store(&step_done[step], 0);
	semaphore_signal(step_ready[step]);
	while (atomic_load(&step_done[step]) == 0 && now() < end) {
		nap(MG_FAST);
	}
}

static void
wait_step(int step)
{
	while (semaphore_wait(step_ready[step]) != KERN_SUCCESS) {
	}
}

static void keep_note(void);
static void watch_clock(void);

static bool
lock_thread(void)
{
	return mlock((const void *)pthread_self(), sizeof(struct _opaque_pthread_t)) == 0;
}

static void *
stepper(void *arg)
{
	int step = (int)(intptr_t)arg;
	bool ok = true;
	lock_thread();
	wait_step(step);
	if (step == STEP_CLOCK) {
		watch_clock();
	} else if (step == STEP_NOTE) {
		keep_note();
	} else if (step == STEP_INIT) {
		ok = reboot3(RB_AUTOBOOT) == 0;
	} else if (step == STEP_SYNC) {
		sync();
	} else {
		ok = reboot(RB_QUICK | RB_NOSYNC) == 0;
	}
	atomic_store(&step_done[step], ok ? 1 : 2);
	return NULL;
}

static void
find_holders(size_t n)
{
	struct holders h = { 0 };
	const struct mg_proc *top[TOP] = { NULL };
	for (size_t i = 0; i < n; i++) {
		const struct mg_proc *p = &procs[i];
		for (size_t k = 0; k < TOP; k++) {
			if (top[k] == NULL || p->size > top[k]->size) {
				const struct mg_proc *next = top[k];
				top[k] = p;
				p = next;
				if (p == NULL) {
					break;
				}
			}
		}
	}
	for (h.n = 0; h.n < TOP && top[h.n] != NULL; h.n++) {
		h.top[h.n].pid = top[h.n]->pid;
		h.top[h.n].size = top[h.n]->size;
		mg_clean(short_name(top[h.n]), h.top[h.n].name, sizeof(h.top[0].name));
	}
	os_unfair_lock_lock(&holders_lock);
	holders = h;
	os_unfair_lock_unlock(&holders_lock);
}

static void
restart(void)
{
	uint64_t avail, end;
	do_step(STEP_NOTE, NOTE_WAIT);
	if (!available(&avail, NULL) || avail >= limit / 2) {
		semaphore_signal(step_ready[STEP_NOTE]);
		return;
	}
	atomic_store(&ending, true);
	signal(SIGTERM, SIG_IGN);
	end = now() + INIT_WAIT;
	semaphore_signal(step_ready[STEP_INIT]);
	while (atomic_load(&step_done[STEP_INIT]) != 2 && now() < end) {
		nap(MG_FAST);
	}
	do_step(STEP_SYNC, SYNC_WAIT);
	do_step(STEP_CALL, CALL_WAIT);
	reboot_np(RB_PANIC | RB_QUICK, "pie-memguard: memory is gone and the restart hangs");
}

static void
watch_clock(void)
{
	struct mg_stuck stuck = { 0 };
	uint64_t avail;
	set_priority();
	for (;;) {
		if (!available(&avail, NULL)) {
			nap(MG_SLOW);
			continue;
		}
		if (mg_stuck(&stuck, now(), avail, limit, RESTART_AFTER)) {
			if (now() >= RESTART_HOUR) {
				restart();
				stuck.counting = false;
			} else if (!atomic_exchange(&restart_refused, true)) {
				semaphore_signal(event_ready);
			}
		} else if (!stuck.counting) {
			atomic_store(&restart_refused, false);
		}
		nap(avail < limit / 2 ? MG_FAST : MG_SLOW);
	}
}

static void
guard(void)
{
	struct mg_state state = { 0 };
	struct mg_jam jam = { 0 };
	uint64_t paused = 0, practised = 0, high = 0;
	bool told = false;
	for (;;) {
		uint64_t avail, left;
		if (!measure(&jam, &avail)) {
			nap(MG_SLOW);
			continue;
		}
		uint64_t t = now();
		uint64_t coming = check_pending(t);
		bool act = mg_short(&state, t, avail, coming, limit, &jam);
		told = told && (avail < limit || jam.waits);
		if (state.tries >= MG_TRIES && !told && mg_still(&state, avail, coming, limit, &jam)) {
			tell(NULL, state.by_jam ? unused : avail);
			told = true;
		}
		if (!act || t < paused || atomic_load(&ending)) {
			unsigned ms = t < paused || state.tries >= MG_TRIES ? MG_STEADY : jam.waits ? MG_FAST :
			    mg_wait(&state, avail, limit, cpus);
			high = unused > high ? unused : high;
			if (unused < limit && (jam.waits || high - unused >= PRACTICE) && t - practised >= MG_STEADY) {
				look();
				practised = t;
				high = unused;
				measure_again(&jam, &left);
			}
			nap(unused < limit && ms > MG_STEADY ? MG_STEADY : ms);
			continue;
		}
		uint64_t held, ended = 0;
		size_t n = look();
		rank_all(n);
		if (restart_on) {
			find_holders(n);
		}
		skip_pending(n);
		coming = check_pending(now());
		if (!measure_again(&jam, &avail) || !mg_still(&state, avail, coming, limit, &jam)) {
			nap(MG_FAST);
			continue;
		}
		uint64_t need = mg_need(avail + coming, limit);
		size_t k = mg_choose(procs, n, need, picks, MG_PICKS, &held);
		for (size_t i = 0; i < k; i++) {
			const struct mg_proc *p = &procs[picks[i]];
			if (atomic_load(&ending) || !measure_again(&jam, &left) || !mg_still(&state, left, coming, limit, &jam)) {
				break;
			}
			if (end_process(p)) {
				add_pending(p, now(), 0);
				tell(p, state.by_jam ? unused : left);
				ended += p->size;
			}
		}
		if (ended > 0) {
			mg_acted(&state, now(), avail, need, held, ended);
			paused = held < need ? now() + PAUSE : 0;
		} else if (k == 0 && !told) {
			tell(NULL, state.by_jam ? unused : avail);
			told = true;
		}
		nap(k > 0 ? MG_FAST : MG_STEADY);
	}
}

static int
open_safely(int dir, const char *name, int flags)
{
	struct stat st;
	int fd = openat(dir, name, flags | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0600);
	if (fd < 0) {
		return -1;
	}
	if (fstat(fd, &st) != 0 || st.st_uid != 0 || (st.st_mode & (S_IWGRP | S_IWOTH)) != 0 ||
	    !((flags & O_DIRECTORY) != 0 ? S_ISDIR(st.st_mode) : S_ISREG(st.st_mode))) {
		close(fd);
		errno = EPERM;
		return -1;
	}
	return fd;
}

static int
walk_safely(const char *whole, int flags)
{
	char copy[MAXPATHLEN], *rest = copy, *name;
	if (whole[0] != '/' || strlcpy(copy, whole, sizeof(copy)) >= sizeof(copy)) {
		errno = EINVAL;
		return -1;
	}
	int fd = open_safely(AT_FDCWD, "/", O_DIRECTORY);
	while (fd >= 0 && (name = strsep(&rest, "/")) != NULL) {
		if (name[0] == '\0') {
			continue;
		}
		int next = open_safely(fd, name, rest != NULL ? O_DIRECTORY : flags);
		int e = errno;
		close(fd);
		errno = e;
		fd = next;
	}
	return fd;
}

static bool
left_out(int e)
{
	return e == ENOENT || e == EPERM || e == ELOOP || e == ENOTDIR || e == EISDIR || e == ENAMETOOLONG ||
	    e == EINVAL;
}

static bool
add_mark(const char *file, const char *line, int from, struct mark *out, size_t *n, bool loud)
{
	char real[MAXPATHLEN], show[MAXPATHLEN];
	int fd = -1;
	if (realpath(line, real) != NULL && (fd = walk_safely(real, 0)) >= 0) {
		close(fd);
		if (strlen(real) < PATH_KEPT) {
			if (*n < MARKS) {
				strlcpy(out[*n].path, real, sizeof(out[*n].path));
				out[*n].from = from;
			}
			(*n)++;
			return true;
		}
		errno = ENAMETOOLONG;
	}
	int e = errno;
	if (loud && e != ENOENT) {
		mg_clean(line, show, sizeof(show));
		syslog(LOG_WARNING, "%s: %s is left out: %s", file, show,
		    e == EPERM ? "somebody else than root can change it" : strerror(e));
	}
	return left_out(e);
}

static bool
read_marks(const char *folder, int from, struct mark *out, size_t *n, bool loud)
{
	static char text[MARK_BYTES + 1];
	char *lines[MARKS + 1];
	struct dirent *e;
	bool ok = true;
	int dir = walk_safely(folder, O_DIRECTORY);
	DIR *d;
	if (dir < 0) {
		bool absent = left_out(errno);
		if (loud && errno != ENOENT) {
			syslog(LOG_WARNING, "%s is not read: %s", folder, strerror(errno));
		}
		return absent;
	}
	if ((d = fdopendir(dir)) == NULL) {
		close(dir);
		return false;
	}
	while (errno = 0, (e = readdir(d)) != NULL) {
		if (e->d_name[0] == '.') {
			continue;
		}
		int fd = open_safely(dirfd(d), e->d_name, 0);
		ssize_t len = fd < 0 ? -1 : read(fd, text, sizeof(text));
		if (len < 0 || len > MARK_BYTES) {
			ok = ok && (len > MARK_BYTES || left_out(errno));
			if (loud) {
				syslog(LOG_WARNING, "a file in %s is not read: %s", folder,
				    len > MARK_BYTES ? "too large" : strerror(errno));
			}
		} else {
			text[len] = '\0';
			size_t k = mg_marks(text, lines, MARKS + 1);
			for (size_t i = 0; i < k; i++) {
				ok = add_mark(folder, lines[i], from, out, n, loud) && ok;
			}
		}
		if (fd >= 0) {
			close(fd);
		}
	}
	ok = ok && errno == 0;
	closedir(d);
	return ok;
}

static void
load_marks(bool loud)
{
	static struct mark fresh[MARKS];
	static bool full;
	size_t n = 0;
	bool ok = read_marks(ADMIN_MARKS, MG_MARK_ADMIN, fresh, &n, loud);
	ok = read_marks(PACKAGE_MARKS, MG_MARK_PACKAGE, fresh, &n, loud) && ok;
	if (!ok && !loud) {
		return;
	}
	if (n > MARKS && !full) {
		syslog(LOG_WARNING, "there are too many marks, %d are used, those in %s first", MARKS, ADMIN_MARKS);
	}
	full = n > MARKS;
	n = full ? MARKS : n;
	os_unfair_lock_lock(&marks_lock);
	memcpy(marks, fresh, n * sizeof(marks[0]));
	nmarks = n;
	os_unfair_lock_unlock(&marks_lock);
}

static void
say(const struct event *e)
{
	char line[320], user[64];
	uint64_t left = e->avail / MG_MB, of = usable / MG_MB;
	if (e->nothing) {
		snprintf(line, sizeof(line), "memory is short, %llu of %llu MB left, and ending programs does not help",
		    left, of);
	} else {
		struct passwd *pw = getpwuid(e->uid);
		if (pw != NULL && pw->pw_name != NULL) {
			mg_clean(pw->pw_name, user, sizeof(user));
		} else {
			snprintf(user, sizeof(user), "%u", e->uid);
		}
		snprintf(line, sizeof(line), "memory is short, %llu of %llu MB left: ended %s, process %d of user %s, with %llu MB",
		    left, of, e->name, e->pid, user, e->size / MG_MB);
	}
	syslog(LOG_ERR, "%s", line);
	if (console >= 0) {
		dprintf(console, "pie-memguard: %s\r\n", line);
	}
}

static uint64_t
number(const char *name)
{
	uint64_t v = 0;
	size_t n = sizeof(v);
	if (sysctlbyname(name, &v, &n, NULL, 0) != 0) {
		return 0;
	}
	return n == 4 ? *(uint32_t *)(void *)&v : v;
}

static void
read_note(void)
{
	char text[NOTE_BYTES] = "";
	int dir = walk_safely(NOTE_FOLDER, O_DIRECTORY);
	if (dir >= 0) {
		note_fd = open_safely(dir, NOTE_FILE, O_RDWR | (restart_on ? O_CREAT : 0));
	}
	if (restart_on && note_fd < 0) {
		syslog(LOG_WARNING, "cannot write to %s/%s: %s", NOTE_FOLDER, NOTE_FILE, strerror(errno));
	}
	if (dir >= 0) {
		close(dir);
	}
	if (note_fd < 0 || pread(note_fd, text, sizeof(text) - 1, 0) <= 0) {
		return;
	}
	syslog(LOG_NOTICE, "pie-memguard asked for the last restart: %s", text);
	if (console >= 0) {
		dprintf(console, "pie-memguard asked for the last restart: %s\r\n", text);
	}
	ftruncate(note_fd, 0);
}

static void
write_note(void)
{
	char line[NOTE_BYTES];
	uint64_t avail = 0, wired = 0, compressed = 0;
	struct holders h;
	os_unfair_lock_lock(&holders_lock);
	h = holders;
	os_unfair_lock_unlock(&holders_lock);
	available(&avail, NULL);
	count(AVAIL_COUNTS, &wired);
	count(AVAIL_COUNTS + 1, &compressed);
	int n = snprintf(line, sizeof(line), "memory has been gone for %u s, %llu of %llu MB left; wired %llu MB, compressor %llu MB, ZFS cache %llu MB",
	    RESTART_AFTER / 1000, avail / MG_MB, usable / MG_MB, wired * page / MG_MB, compressed / MG_MB,
	    number("kstat.zfs.misc.arcstats.size") / MG_MB);
	for (size_t i = 0; i < h.n && n > 0 && (size_t)n < sizeof(line); i++) {
		n += snprintf(line + n, sizeof(line) - (size_t)n, ", %s %d %llu MB", h.top[i].name, h.top[i].pid,
		    h.top[i].size / MG_MB);
	}
	if (console >= 0) {
		dprintf(console, "pie-memguard: restarting: %s\r\n", line);
	}
	if (note_fd >= 0 && pwrite(note_fd, line, strlen(line), 0) > 0) {
		fsync(note_fd);
	}
	syslog(LOG_CRIT, "restarting: %s", line);
}

static void
keep_note(void)
{
	for (;;) {
		write_note();
		atomic_store(&step_done[STEP_NOTE], 1);
		wait_step(STEP_NOTE);
		if (note_fd >= 0) {
			ftruncate(note_fd, 0);
		}
		syslog(LOG_NOTICE, "memory came back; no restart");
		wait_step(STEP_NOTE);
	}
}

static void *
helper(void *arg)
{
	bool refused = false;
	uint64_t loaded = now();
	(void)arg;
	pthread_setname_np("log");
	for (;;) {
		mach_timespec_t wait = { REREAD / 1000, 0 };
		semaphore_timedwait(event_ready, wait);
		while (atomic_load(&event_out) != atomic_load(&event_in)) {
			struct event e = events[atomic_load(&event_out) % EVENTS];
			atomic_fetch_add(&event_out, 1);
			say(&e);
		}
		unsigned lost = atomic_exchange(&events_lost, 0);
		if (lost > 0) {
			syslog(LOG_ERR, "%u more programs were ended", lost);
		}
		if (atomic_load(&restart_refused) && !refused) {
			syslog(LOG_CRIT, "memory has been gone for %u s; no restart, as the system has been up for less than %u minutes",
			    RESTART_AFTER / 1000, RESTART_HOUR / 60000);
		}
		refused = atomic_load(&restart_refused);
		if (now() - loaded >= REREAD) {
			load_marks(false);
			loaded = now();
		}
	}
	return NULL;
}

static bool
lock_code(mach_vm_address_t code, mach_vm_size_t len)
{
	const vm_prot_t run = VM_PROT_READ | VM_PROT_EXECUTE;
	mach_vm_address_t copy = 0;
	vm_prot_t cur = 0, max = 0;
	if (mach_vm_allocate(mach_task_self(), &copy, len, VM_FLAGS_ANYWHERE) != KERN_SUCCESS) {
		return false;
	}
	memcpy((void *)copy, (const void *)code, len);
	if (mlock((void *)copy, len) == 0 && mach_vm_protect(mach_task_self(), copy, len, TRUE, run) == KERN_SUCCESS &&
	    mach_vm_protect(mach_task_self(), copy, len, FALSE, run) == KERN_SUCCESS) {
		sys_icache_invalidate((void *)copy, len);
		if (mach_vm_remap(mach_task_self(), &code, len, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, mach_task_self(),
		    copy, FALSE, &cur, &max, VM_INHERIT_NONE) == KERN_SUCCESS) {
			return cur == run && max == run;
		}
	}
	mach_vm_deallocate(mach_task_self(), copy, len);
	return false;
}

static int
lock_image(const struct mach_header_64 *mh, intptr_t slide)
{
	int failed = 0;
	const struct load_command *lc = (const void *)(mh + 1);
	for (uint32_t i = 0; i < mh->ncmds; i++, lc = (const void *)((const char *)lc + lc->cmdsize)) {
		const struct segment_command_64 *sg = (const void *)lc;
		if (lc->cmd != LC_SEGMENT_64 || sg->vmsize == 0) {
			continue;
		}
		uint64_t at = sg->vmaddr + (uint64_t)slide;
		bool ok = true;
		if ((sg->initprot & VM_PROT_EXECUTE) != 0) {
			ok = lock_code(at, sg->vmsize);
		} else if ((sg->initprot & VM_PROT_WRITE) != 0) {
			ok = mlock((const void *)at, sg->vmsize) == 0;
		}
		failed += !ok;
	}
	return failed;
}

static void
lock_memory(void)
{
	static const char *const needed[] = {
		"/libsystem_c.dylib", "/libxpc.dylib",
		"/libsystem_kernel.dylib", "/libsystem_platform.dylib", "/libsystem_pthread.dylib"
	};
	char here;
	int failed = 0;
	uintptr_t top = ((uintptr_t)&here + page) & ~((uintptr_t)page - 1);
	for (uint32_t i = 0; i < _dyld_image_count(); i++) {
		const char *name = _dyld_get_image_name(i);
		bool lock = i == 0;
		for (size_t k = 0; k < sizeof(needed) / sizeof(needed[0]); k++) {
			size_t l = strlen(needed[k]), nl = strlen(name);
			lock |= nl >= l && strcmp(name + nl - l, needed[k]) == 0;
		}
		if (lock) {
			failed += lock_image((const struct mach_header_64 *)(const void *)_dyld_get_image_header(i),
			    _dyld_get_image_vmaddr_slide(i));
		}
	}
	failed += mlock((const void *)(top - 4 * page), 4 * page) != 0;
	failed += !lock_thread();
	if (failed > 0) {
		syslog(LOG_WARNING, "%d parts of the program are not locked in memory; it is slower when memory runs out", failed);
	}
}

static void
set_pressure(void)
{
	static const struct { const char *name; int value; } want[] = {
		{ "vm.compressor_minorcompact_threshold_divisor", 20 },
		{ "vm.compressor_majorcompact_threshold_divisor", 25 },
		{ "vm.compressor_unthrottle_threshold_divisor", 35 },
		{ "vm.compressor_catchup_threshold_divisor", 50 },
	};
	if (usable > SMALL_MACHINE) {
		return;
	}
	for (size_t i = 0; i < sizeof(want) / sizeof(want[0]); i++) {
		int v = want[i].value;
		if (sysctlbyname(want[i].name, NULL, NULL, &v, sizeof(v)) != 0) {
			syslog(LOG_WARNING, "cannot set %s: %s", want[i].name, strerror(errno));
		}
	}
}

static bool
want_restart(void)
{
	char target[64] = "", model[256] = "", text[8] = "";
	size_t t = sizeof(target) - 1, m = sizeof(model) - 1;
	if (sysctlbyname("hw.target", target, &t, NULL, 0) != 0 || sysctlbyname("hw.model", model, &m, NULL, 0) != 0 ||
	    !mg_server(target, model)) {
		return false;
	}
	int fd = walk_safely(RESTART_FILE, 0);
	if (fd < 0 && errno == ENOENT) {
		return true;
	}
	if (fd < 0 || read(fd, text, sizeof(text) - 1) < 0) {
		syslog(LOG_WARNING, "%s is not read, so there is no restart: %s", RESTART_FILE, strerror(errno));
		strlcpy(text, "off", sizeof(text));
	}
	if (fd >= 0) {
		close(fd);
	}
	text[strcspn(text, " \t\r\n")] = '\0';
	if (strcmp(text, "off") == 0) {
		return false;
	}
	syslog(LOG_WARNING, "%s does not say off", RESTART_FILE);
	return true;
}

static bool
prepare_restart(void)
{
	pthread_attr_t attr;
	pthread_t t;
	char *stacks = mmap(NULL, STEPS * STEP_STACK, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
	if (stacks == MAP_FAILED || mlock(stacks, STEPS * STEP_STACK) != 0) {
		return false;
	}
	for (int i = 0; i < STEPS; i++) {
		if (semaphore_create(mach_task_self(), &step_ready[i], SYNC_POLICY_FIFO, 0) != KERN_SUCCESS ||
		    pthread_attr_init(&attr) != 0 ||
		    pthread_attr_setstack(&attr, stacks + i * STEP_STACK, STEP_STACK) != 0 ||
		    pthread_create(&t, &attr, stepper, (void *)(intptr_t)i) != 0) {
			return false;
		}
	}
	return true;
}

static void
show(void)
{
	static const char *const names[] = { "never", "program", "service", "service, main process", "last" };
	uint64_t avail = 0;
	size_t n = look(), k;
	uint64_t held;
	available(&avail, NULL);
	rank_all(n);
	printf("%llu MB left of %llu MB; the limit is %llu MB\n", avail / MG_MB, usable / MG_MB, limit / MG_MB);
	printf("restart when memory stays gone: %s\n", want_restart() ? "yes" : "no");
	for (size_t i = 0; i < n; i++) {
		if (procs[i].size >= MG_SMALLEST) {
			printf("%6d %6llu MB  %-22s %s\n", procs[i].pid, procs[i].size / MG_MB, names[procs[i].rank], procs[i].path[0] != '\0' ? procs[i].path : short_name(&procs[i]));
		}
	}
	k = mg_choose(procs, n, mg_need(avail, limit), picks, MG_PICKS, &held);
	if (k == 0) {
		printf("would end nothing\n");
	}
	for (size_t i = 0; i < k; i++) {
		printf("would end: %d %s\n", procs[picks[i]].pid, short_name(&procs[picks[i]]));
	}
}

int
main(int argc, char **argv)
{
	bool dry = argc == 2 && strcmp(argv[1], "-n") == 0;
	pthread_t t;
	if (argc > 1 && !dry) {
		fprintf(stderr, "usage: pie-memguard [-n]\n");
		return 2;
	}
	if (geteuid() != 0) {
		errx(1, "needs root");
	}
	openlog("pie-memguard", LOG_NDELAY | LOG_PID, LOG_DAEMON);
	mach_timebase_info(&timebase);
	page = vm_kernel_page_size;
	usable = number("hw.memsize_usable");
	usable = usable != 0 ? usable : number("hw.memsize");
	if (usable == 0) {
		errx(1, "cannot read the size of the memory");
	}
	if (!find_counts()) {
		return 1;
	}
	limit = mg_limit(usable);
	reserve = number("kern.vm_page_free_reserved") * page;
	cpus = (unsigned)number("hw.logicalcpu");
	if (dry) {
		load_marks(false);
		show();
		return 0;
	}
	int off = walk_safely(OFF_FILE, 0);
	if (off >= 0) {
		syslog(LOG_NOTICE, "switched off by /etc/pie/memguard.off");
		return 0;
	}
	set_pressure();
	console = open("/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
	load_marks(true);
	restart_on = want_restart();
	if (restart_on && !prepare_restart()) {
		syslog(LOG_WARNING, "cannot prepare a restart: %s", strerror(errno));
		restart_on = false;
	}
	read_note();
	if (semaphore_create(mach_task_self(), &event_ready, SYNC_POLICY_FIFO, 0) != KERN_SUCCESS ||
	    pthread_create(&t, NULL, helper, NULL) != 0) {
		errx(1, "cannot start");
	}
	lock_memory();
	rank_all(look());
	set_priority();
	if (restart_on) {
		semaphore_signal(step_ready[STEP_CLOCK]);
	}
	guard();
}
