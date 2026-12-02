/*
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The Blueberry Pie OS Authors
 *
 * relay.h: the records a file helper sends init over a pipe. Each record is
 * a header of four 32-bit words (kind, error, path length, data length),
 * the path and the data.
 *
 *   RELAY_FILE   a job file: its resolved path and its bytes
 *   RELAY_PATH   a resolved path, without data
 *   RELAY_ERROR  a file that was skipped: its path and why, as text
 *   RELAY_DONE   the last record: an errno value, 0 on success, and text
 *   RELAY_USER   the user the helper runs as: the uid as the error word,
 *                the home folder as the path, and "gid\nname\nshell"
 *
 * relay_send() writes one record and blocks; the helper uses it, and
 * relay_send_user() for a RELAY_USER record. relay_next() reads the record
 * at *off from a buffer, checks it against the limits below and moves *off
 * past it. It returns 1 for a record, 0 at the exact end of the buffer and
 * -1 for a bad or cut-off record. relay_check() accepts a whole report only
 * if every record is good and the last one, and only that one, is
 * RELAY_DONE; it returns 0 and that record's error word, or -1.
 * relay_user() reads a RELAY_USER record; it checks each field against
 * its place in struct relay_user, and that the shell is empty or an
 * absolute path, and the name and shell hold no control characters. They
 * use only standard C, so the host tests build them too.
 */
#ifndef PIE_INIT_RELAY_H
#define PIE_INIT_RELAY_H

#include <stddef.h>
#include <stdint.h>

#define RELAY_FILE     1
#define RELAY_PATH     2
#define RELAY_ERROR    3
#define RELAY_DONE     4
#define RELAY_USER     5

#define RELAY_HEADER   16
#define RELAY_PATH_MAX 1023
#define RELAY_TEXT_MAX 160
#define RELAY_DATA_MAX (256 * 1024)
#define RELAY_NAME_MAX 255
#define RELAY_USER_MAX (16 + RELAY_NAME_MAX + RELAY_PATH_MAX)

struct relay_rec {
	uint32_t kind;
	uint32_t err;
	char path[RELAY_PATH_MAX + 1];
	const uint8_t *data;
	size_t len;
};

int relay_send(int fd, uint32_t kind, uint32_t err, const char *path, const void *data, size_t len);
struct relay_user {
	uint32_t uid;
	uint32_t gid;
	char name[RELAY_NAME_MAX + 1];
	char home[RELAY_PATH_MAX + 1];
	char shell[RELAY_PATH_MAX + 1];
};

int relay_send_user(int fd, uint32_t uid, uint32_t gid, const char *name, const char *home, const char *shell);
int relay_next(const uint8_t *buf, size_t len, size_t *off, struct relay_rec *r);
int relay_check(const uint8_t *buf, size_t len, uint32_t *err);
int relay_user(const struct relay_rec *r, struct relay_user *u);

#endif
