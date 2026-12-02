/*
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The Blueberry Pie OS Authors
 *
 * logins.h: init's table of logged-in users, and how a complete utmpx scan
 * changes it. logins_note() adds a user name from a scan to a list without
 * duplicates; it returns false when the list is full, so the scan is not
 * complete. logins_apply() takes a complete scan:
 *
 *   - a user who is active and not in the scan is no longer active
 *     (LOGIN_END: stop their agents);
 *   - a user who is not active, whose agents are still stopping, is marked
 *     `again` if they are in the scan, to log them in once those are gone;
 *   - a user in the scan without an entry gets one (LOGIN_START).
 *
 * It writes at most `nev` events and returns how many.
 *
 * logins_again() starts a new generation of an entry whose user logged in
 * again while their agents were stopping: it forgets the user's identity
 * and what was loaded. logins_identity() takes the uid a login helper
 * reports: the first one in a generation is kept, and a later one must be
 * the same, or it returns -1 and the report counts as failed.
 *
 * logins_utmpx() reads the users out of the whole of /var/run/utmpx, as
 * read from one descriptor. The file is libc's: 628-byte records (struct
 * utmpx32 on a 64-bit system, not the public struct utmpx), the first a
 * SIGNATURE record. It notes the user of every USER_PROCESS record whose
 * process `alive` says is still there. It returns LOGINS_OK, LOGINS_EMPTY
 * for an empty file, LOGINS_BAD for a file that is not whole records or
 * lacks the signature, and LOGINS_FULL when `max` users do not fit. Only
 * LOGINS_OK is a complete list. It uses only standard C, so the host tests
 * build it too.
 */
#ifndef PIE_INIT_LOGINS_H
#define PIE_INIT_LOGINS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#define LOGINS_MAX      64
#define LOGIN_NAME_SIZE 257

#define UTX_RECORD      628
#define UTX_USER        0
#define UTX_USER_SIZE   256
#define UTX_PID         292
#define UTX_TYPE        296
#define UTX_USER_PROCESS 7
#define UTX_SIGNATURE   10
#define UTX_VERSION     "utmpx-1.00"

enum { LOGINS_OK, LOGINS_EMPTY, LOGINS_BAD, LOGINS_FULL };

enum { LOGIN_START = 1, LOGIN_END };

struct login {
	bool used;
	bool active;
	bool again;
	bool known;
	bool pending;
	bool system_loaded;
	bool home_loaded;
	uint8_t tries;
	int64_t retry_at;
	uint32_t gen;
	uid_t uid;
	char name[LOGIN_NAME_SIZE];
};

struct login_event {
	int kind;
	size_t slot;
};

bool logins_note(char (*names)[LOGIN_NAME_SIZE], size_t *n, size_t max, const char *user, size_t len);
int logins_utmpx(const uint8_t *buf, size_t len, char (*names)[LOGIN_NAME_SIZE], size_t *n, size_t max,
    bool (*alive)(int32_t pid));
void logins_again(struct login *l);
int logins_identity(struct login *l, uid_t uid);
size_t logins_apply(struct login *t, size_t nt, char (*names)[LOGIN_NAME_SIZE], size_t n,
    struct login_event *ev, size_t nev);

#endif
