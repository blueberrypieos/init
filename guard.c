/*
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The Blueberry Pie OS Authors
 *
 * guard.c: which process pie-memguard ends, and when it looks again. See
 * guard.h.
 */
#include <string.h>

#include "guard.h"

static const char *const service_dirs[] = { "/sbin/", "/usr/sbin/", "/usr/libexec/" };

static const char *const system_account_services[] = {
	"/usr/sbin/mDNSResponder", "/usr/sbin/tpm2-abrmd", "/usr/libexec/pie-greeter"
};

static const char *const login_programs[] = {
	"/usr/libexec/sshd-session", "/usr/libexec/sshd-auth", "/usr/bin/login"
};

static bool
listed(const char *path, const char *const *list, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		if (strcmp(path, list[i]) == 0) {
			return true;
		}
	}
	return false;
}

#define LISTED(path, list) listed(path, list, sizeof(list) / sizeof((list)[0]))

static bool
root_only(const struct mg_proc *p)
{
	return p->uid == 0 && p->ruid == 0 && p->svuid == 0;
}

static bool
system_uid(uid_t uid)
{
	return uid < MG_LOGIN_UID || uid >= MG_SYSTEM_UID;
}

static bool
system_account(const struct mg_proc *p)
{
	return system_uid(p->uid) && system_uid(p->ruid) && system_uid(p->svuid);
}

static bool
in_service_dir(const char *path)
{
	for (size_t i = 0; i < sizeof(service_dirs) / sizeof(service_dirs[0]); i++) {
		if (strncmp(path, service_dirs[i], strlen(service_dirs[i])) == 0) {
			return true;
		}
	}
	return false;
}

static bool
root_runs(const struct mg_proc *p, const char *path)
{
	return root_only(p) && (p->path[0] != '\0' ? strcmp(p->path, path) == 0 :
	    p->name != NULL && strcmp(p->name, strrchr(path, '/') + 1) == 0);
}

static bool
compositor(const struct mg_proc *p, const struct mg_proc *parent)
{
	bool weston = strcmp(p->path, "/usr/bin/weston") == 0;
	if (p->ppid <= 1 || parent == NULL) {
		return p->ppid > 1 && weston;
	}
	return root_runs(parent, "/usr/libexec/pie-login") && (weston || p->path[0] == '\0');
}

static bool
login(const struct mg_proc *p, const struct mg_proc *parent)
{
	bool known = LISTED(p->path, login_programs), nameless = p->path[0] == '\0';
	if (p->ppid <= 1 || root_only(p)) {
		return known && root_only(p);
	}
	if (parent == NULL) {
		return known || nameless;
	}
	return ((known || nameless) && root_runs(parent, login_programs[0])) ||
	    (known && (root_runs(parent, login_programs[1]) || root_runs(parent, login_programs[2])));
}

uint64_t
mg_limit(uint64_t usable)
{
	uint64_t limit = usable / 100 * MG_PERCENT;
	return limit < MG_LIMIT_MAX ? limit : MG_LIMIT_MAX;
}

uint64_t
mg_need(uint64_t avail, uint64_t limit)
{
	uint64_t need = limit > avail ? limit - avail : 0;
	return need > limit / 2 ? need : limit / 2;
}

static bool
gone_soon(const struct mg_state *s, uint64_t now, uint64_t avail, uint64_t age)
{
	uint64_t when = 0, before = 0;
	for (size_t i = 0; i < MG_LOOKS; i++) {
		uint64_t t = s->look[i].when;
		if (t != 0 && now - t >= age && now - t <= MG_SEEN_MOST && t > when) {
			when = t;
			before = s->look[i].avail;
		}
	}
	return when != 0 && before > avail && avail * (now - when) / (before - avail) < MG_SOON;
}

static bool
low(const struct mg_state *s, uint64_t have, uint64_t limit)
{
	return have < (s->falls ? limit : limit / 2);
}

bool
mg_still(const struct mg_state *s, uint64_t avail, uint64_t coming, uint64_t limit, const struct mg_jam *j)
{
	return low(s, avail + coming, limit) || (j->jammed && coming < limit / 8);
}

bool
mg_short(struct mg_state *s, uint64_t now, uint64_t avail, uint64_t coming, uint64_t limit, const struct mg_jam *j)
{
	s->falls = gone_soon(s, now, avail, MG_SEEN) && gone_soon(s, now, avail, MG_SEEN_LAST);
	s->look[s->next].when = now;
	s->look[s->next].avail = avail;
	s->next = (s->next + 1) % MG_LOOKS;
	if (s->jams ? !j->waits : avail >= limit || (s->enough && avail >= s->before + s->hope)) {
		s->tries = 0;
		s->jams = false;
	}
	if (!mg_still(s, avail, coming, limit, j) || (s->tries >= MG_TRIES && now - s->acted < MG_REST)) {
		return false;
	}
	s->by_jam = !low(s, avail + coming, limit);
	s->jams = s->jams || s->by_jam;
	return true;
}

bool
mg_waits(uint64_t unused, uint64_t reserve)
{
	return unused <= reserve + reserve / 8;
}

void
mg_goes_on(struct mg_jam *j, uint64_t now, bool waits)
{
	j->last = now;
	if (!waits) {
		*j = (struct mg_jam){ 0 };
	}
}

bool
mg_jammed(struct mg_jam *j, uint64_t now, bool waits, uint64_t in, uint64_t out)
{
	if (!waits || !j->waits || j->since == 0 || now - j->last > MG_JAM_GAP) {
		*j = (struct mg_jam){ .since = now, .last = now, .in = in, .out = out, .waits = waits };
		return false;
	}
	j->last = now;
	if (now - j->since >= MG_JAM) {
		if (in - j->in >= MG_JAM_BYTES) {
			j->jammed = (out - j->out) / 3 >= (in - j->in) / 4;
		}
		j->since = now;
		j->in = in;
		j->out = out;
	}
	return j->jammed;
}

bool
mg_coming(uint64_t now, uint64_t ended, uint64_t gone, uint64_t size)
{
	uint64_t release = MG_RELEASE + size / MG_MB;
	return gone == 0 ? now - ended < MG_COMING : now - gone < (release < MG_COMING ? release : MG_COMING);
}

void
mg_acted(struct mg_state *s, uint64_t now, uint64_t avail, uint64_t need, uint64_t held, uint64_t ended)
{
	*s = (struct mg_state){ .tries = held / MG_PLENTY >= need ? 0 : s->tries + 1, .acted = now, .before = avail,
		.hope = (ended < need ? ended : need) / 4, .enough = held >= need, .by_jam = s->by_jam,
		.jams = s->jams };
}

unsigned
mg_wait(const struct mg_state *s, uint64_t avail, uint64_t limit, unsigned cpus)
{
	if (avail < limit + limit / 2) {
		return MG_FAST;
	}
	uint64_t ms = (avail - limit) / MG_MB / (cpus < 2 ? 2 : cpus);
	size_t last = (s->next + MG_LOOKS - 1) % MG_LOOKS, before = (s->next + MG_LOOKS - 2) % MG_LOOKS;
	ms = ms < MG_STEADY ? MG_STEADY : ms > MG_SLOW ? MG_SLOW : ms;
	if (s->look[before].when != 0 && s->look[before].avail > s->look[last].avail) {
		uint64_t gone = (avail - limit) / MG_MB * (s->look[last].when - s->look[before].when) /
		    ((s->look[before].avail - s->look[last].avail) / MG_MB + 1);
		ms = gone / 2 < ms ? gone / 2 : ms;
	}
	return ms < MG_FAST ? MG_FAST : (unsigned)ms;
}

enum mg_rank
mg_rank(const struct mg_proc *p, const struct mg_proc *parent, const struct mg_proc *grandparent)
{
	if (p->pid <= 1 || (p->path[0] == '\0' && root_only(p)) || compositor(p, parent)) {
		return MG_NEVER;
	}
	if (parent != NULL && compositor(parent, grandparent)) {
		if (strncmp(p->path, "/usr/libexec/weston-", 20) == 0) {
			return MG_NEVER;
		}
		if (p->path[0] == '\0') {
			return MG_LAST;
		}
	}
	if (login(p, parent) || (p->path[0] == '\0' && system_uid(p->uid))) {
		return MG_LAST;
	}
	if (root_only(p) && in_service_dir(p->path)) {
		return MG_NEVER;
	}
	if (system_account(p) && LISTED(p->path, system_account_services)) {
		return MG_NEVER;
	}
	if ((p->marks & MG_MARK_ADMIN) != 0 || ((p->marks & MG_MARK_PACKAGE) != 0 && system_account(p))) {
		return MG_SERVICE;
	}
	return system_account(p) && p->uid != 0 ? MG_SERVICE : MG_PROGRAM;
}

void
mg_children(struct mg_proc *p, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		if (p[i].rank != MG_SERVICE && p[i].rank != MG_SERVICE_MAIN) {
			continue;
		}
		for (size_t j = 0; j < n; j++) {
			if (p[j].pid == p[i].ppid && p[j].rank == MG_SERVICE && strcmp(p[j].path, p[i].path) == 0) {
				p[j].rank = MG_SERVICE_MAIN;
			}
		}
	}
}

struct group {
	enum mg_rank most;
	bool small;
	uid_t user;
};

static bool
in_group(const struct mg_proc *p, const struct group *g)
{
	if (p->rank == MG_NEVER || p->gone_soon || p->size == 0) {
		return false;
	}
	if (g->small) {
		return p->size < MG_SMALLEST && p->rank == MG_PROGRAM && p->ruid == g->user;
	}
	return p->size >= MG_SMALLEST && p->rank <= g->most;
}

static uint64_t
total(const struct mg_proc *p, size_t n, const struct group *g)
{
	uint64_t all = 0;
	for (size_t i = 0; i < n; i++) {
		all += in_group(&p[i], g) ? p[i].size : 0;
	}
	return all;
}

static uint64_t
small_programs(const struct mg_proc *p, size_t n, struct group *g)
{
	uint64_t most = 0;
	for (size_t i = 0; i < n; i++) {
		struct group user = { .small = true, .user = p[i].ruid };
		bool seen = system_uid(user.user) || !in_group(&p[i], &user);
		for (size_t j = 0; j < i && !seen; j++) {
			seen = in_group(&p[j], &user);
		}
		uint64_t all = seen ? 0 : total(p, n, &user);
		if (all > most) {
			most = all;
			*g = user;
		}
	}
	return most;
}

static size_t
take(const struct mg_proc *p, size_t n, const struct group *g, uint64_t need, size_t *picks, size_t max)
{
	uint64_t got = 0;
	size_t k = 0;
	while (k < max && got < need) {
		size_t best = n;
		for (size_t i = 0; i < n; i++) {
			bool taken = !in_group(&p[i], g);
			for (size_t j = 0; j < k && !taken; j++) {
				taken = picks[j] == i;
			}
			if (!taken && (best == n || p[i].size > p[best].size)) {
				best = i;
			}
		}
		if (best == n) {
			break;
		}
		got += p[best].size;
		picks[k++] = best;
	}
	return k;
}

size_t
mg_choose(const struct mg_proc *p, size_t n, uint64_t need, size_t *picks, size_t max, uint64_t *held)
{
	struct group next = { .most = MG_PROGRAM }, small = { 0 };
	uint64_t all = total(p, n, &next), of_small = small_programs(p, n, &small);
	while (all < need && next.most < MG_LAST) {
		next.most++;
		all = total(p, n, &next);
	}
	*held = of_small > all ? of_small : all;
	if (of_small > all && of_small >= need / 4) {
		return take(p, n, &small, need, picks, max);
	}
	if (all >= need) {
		return take(p, n, &next, need, picks, max);
	}
	next.most = MG_SERVICE_MAIN;
	size_t k = take(p, n, &next, 1, picks, max);
	return k > 0 && p[picks[0]].size >= need / 4 ? k : 0;
}

size_t
mg_marks(char *text, char **lines, size_t max)
{
	size_t n = 0;
	for (char *s = text; *s != '\0' && n < max;) {
		char *e = s + strcspn(s, "\n");
		bool last = *e == '\0';
		*e = '\0';
		s += strspn(s, " \t");
		size_t len = strlen(s);
		while (len > 0 && strchr(" \t\r", s[len - 1]) != NULL) {
			s[--len] = '\0';
		}
		if (s[0] == '/') {
			lines[n++] = s;
		}
		if (last) {
			break;
		}
		s = e + 1;
	}
	return n;
}

bool
mg_stuck(struct mg_stuck *s, uint64_t now, uint64_t avail, uint64_t limit, uint64_t after)
{
	if (avail >= limit / 2) {
		s->counting = false;
		return false;
	}
	if (!s->counting) {
		s->counting = true;
		s->gone = 0;
	} else {
		uint64_t gap = now - s->last;
		s->gone += gap < MG_CREDIT ? gap : MG_CREDIT;
	}
	s->last = now;
	return s->gone >= after;
}

bool
mg_server(const char *target, const char *model)
{
	static const char *const makers[] = { "Amazon EC2 ", "AMAZON ", "Arm server (amazon ", "QEMU " };
	for (size_t i = 0; i < sizeof(makers) / sizeof(makers[0]); i++) {
		if (strncmp(model, makers[i], strlen(makers[i])) == 0) {
			return strcmp(target, "pie,sbsa") == 0;
		}
	}
	return false;
}

void
mg_clean(const char *in, char *out, size_t len)
{
	size_t i = 0;
	for (; in[i] != '\0' && i + 1 < len; i++) {
		out[i] = in[i] > ' ' && in[i] < 0x7f ? in[i] : '?';
	}
	if (len > 0) {
		out[i] = '\0';
	}
}
