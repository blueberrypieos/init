/*
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The Blueberry Pie OS Authors
 *
 * logins.c: the login table of logins.h, for init and the host tests.
 */
#include "logins.h"

#include <string.h>

static bool
member(char (*names)[LOGIN_NAME_SIZE], size_t n, const char *name)
{
	for (size_t i = 0; i < n; i++) {
		if (strcmp(names[i], name) == 0) {
			return true;
		}
	}
	return false;
}

bool
logins_note(char (*names)[LOGIN_NAME_SIZE], size_t *n, size_t max, const char *user, size_t len)
{
	char name[LOGIN_NAME_SIZE];
	if (len == 0) {
		return true;
	}
	if (len >= sizeof(name)) {
		len = sizeof(name) - 1;
	}
	memcpy(name, user, len);
	name[len] = '\0';
	if (member(names, *n, name)) {
		return true;
	}
	if (*n >= max) {
		return false;
	}
	memcpy(names[(*n)++], name, len + 1);
	return true;
}

size_t
logins_apply(struct login *t, size_t nt, char (*names)[LOGIN_NAME_SIZE], size_t n,
    struct login_event *ev, size_t nev)
{
	size_t k = 0;
	for (size_t i = 0; i < nt; i++) {
		if (!t[i].used) {
			continue;
		}
		bool in = member(names, n, t[i].name);
		if (t[i].active && !in) {
			t[i].active = false;
			t[i].again = false;
			if (k < nev) {
				ev[k++] = (struct login_event){ LOGIN_END, i };
			}
		} else if (!t[i].active) {
			t[i].again = in;
		}
	}
	for (size_t j = 0; j < n; j++) {
		size_t i, free_slot = nt;
		for (i = 0; i < nt; i++) {
			if (t[i].used && strcmp(t[i].name, names[j]) == 0) {
				break;
			}
			if (!t[i].used && free_slot == nt) {
				free_slot = i;
			}
		}
		if (i < nt || free_slot == nt || k >= nev) {
			continue;
		}
		struct login *l = &t[free_slot];
		uint32_t gen = l->gen;
		memset(l, 0, sizeof(*l));
		l->used = true;
		l->active = true;
		l->gen = gen + 1;
		strcpy(l->name, names[j]);
		ev[k++] = (struct login_event){ LOGIN_START, free_slot };
	}
	return k;
}

int
logins_utmpx(const uint8_t *buf, size_t len, char (*names)[LOGIN_NAME_SIZE], size_t *n, size_t max,
    bool (*alive)(int32_t pid))
{
	int16_t type;
	int32_t pid;
	*n = 0;
	if (len == 0) {
		return LOGINS_EMPTY;
	}
	if (len % UTX_RECORD != 0) {
		return LOGINS_BAD;
	}
	memcpy(&type, buf + UTX_TYPE, sizeof(type));
	if (type != UTX_SIGNATURE || memcmp(buf + UTX_USER, UTX_VERSION, sizeof(UTX_VERSION)) != 0) {
		return LOGINS_BAD;
	}
	for (size_t off = UTX_RECORD; off < len; off += UTX_RECORD) {
		const uint8_t *r = buf + off;
		memcpy(&type, r + UTX_TYPE, sizeof(type));
		memcpy(&pid, r + UTX_PID, sizeof(pid));
		size_t ulen = 0;
		while (ulen < UTX_USER_SIZE && r[UTX_USER + ulen] != '\0') {
			ulen++;
		}
		if (type != UTX_USER_PROCESS || ulen == 0 || (pid > 0 && !alive(pid))) {
			continue;
		}
		if (!logins_note(names, n, max, (const char *)r + UTX_USER, ulen)) {
			return LOGINS_FULL;
		}
	}
	return LOGINS_OK;
}

void
logins_again(struct login *l)
{
	l->again = false;
	l->active = true;
	l->gen++;
	l->known = false;
	l->uid = 0;
	l->pending = false;
	l->system_loaded = false;
	l->home_loaded = false;
	l->tries = 0;
}

int
logins_identity(struct login *l, uid_t uid)
{
	if (!l->known) {
		l->known = true;
		l->uid = uid;
		return 0;
	}
	return l->uid == uid ? 0 : -1;
}
