/*
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The Blueberry Pie OS Authors
 *
 * relay.c: the helper records of relay.h, for init, its file helper and the
 * host tests.
 */
#include "relay.h"

#include <stdbool.h>

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static int
write_all(int fd, const void *p, size_t n)
{
	const uint8_t *b = p;
	while (n > 0) {
		ssize_t w = write(fd, b, n);
		if (w < 0 && errno == EINTR) {
			continue;
		}
		if (w <= 0) {
			return -1;
		}
		b += w;
		n -= (size_t)w;
	}
	return 0;
}

static size_t
max_data(uint32_t kind)
{
	switch (kind) {
	case RELAY_FILE:
		return RELAY_DATA_MAX;
	case RELAY_ERROR:
	case RELAY_DONE:
		return RELAY_TEXT_MAX;
	case RELAY_USER:
		return RELAY_USER_MAX;
	default:
		return 0;
	}
}

int
relay_send(int fd, uint32_t kind, uint32_t err, const char *path, const void *data, size_t len)
{
	size_t plen = path != NULL ? strlen(path) : 0;
	if (kind < RELAY_FILE || kind > RELAY_USER || plen > RELAY_PATH_MAX) {
		return -1;
	}
	if (len > max_data(kind)) {
		len = max_data(kind);
	}
	uint32_t head[4] = { kind, err, (uint32_t)plen, (uint32_t)len };
	if (write_all(fd, head, sizeof(head)) != 0 || write_all(fd, path, plen) != 0 ||
	    (len != 0 && write_all(fd, data, len) != 0)) {
		return -1;
	}
	return 0;
}

int
relay_next(const uint8_t *buf, size_t len, size_t *off, struct relay_rec *r)
{
	uint32_t head[4];
	if (*off == len) {
		return 0;
	}
	if (*off > len || len - *off < RELAY_HEADER) {
		return -1;
	}
	memcpy(head, buf + *off, sizeof(head));
	if (head[0] < RELAY_FILE || head[0] > RELAY_USER || head[2] > RELAY_PATH_MAX || head[3] > max_data(head[0])) {
		return -1;
	}
	size_t need = RELAY_HEADER + (size_t)head[2] + (size_t)head[3];
	if (len - *off < need) {
		return -1;
	}
	const uint8_t *p = buf + *off + RELAY_HEADER;
	if (memchr(p, '\0', head[2]) != NULL) {
		return -1;
	}
	r->kind = head[0];
	r->err = head[1];
	memcpy(r->path, p, head[2]);
	r->path[head[2]] = '\0';
	r->data = p + head[2];
	r->len = head[3];
	*off += need;
	return 1;
}

int
relay_send_user(int fd, uint32_t uid, uint32_t gid, const char *name, const char *home, const char *shell)
{
	char text[RELAY_USER_MAX + 1];
	if (strlen(name) == 0 || strlen(name) > RELAY_NAME_MAX || strchr(name, '\n') != NULL ||
	    strlen(shell) > RELAY_PATH_MAX || strchr(shell, '\n') != NULL) {
		return -1;
	}
	int n = snprintf(text, sizeof(text), "%u\n%s\n%s", (unsigned)gid, name, shell);
	if (n < 0 || (size_t)n >= sizeof(text)) {
		return -1;
	}
	return relay_send(fd, RELAY_USER, uid, home, text, (size_t)n);
}

int
relay_check(const uint8_t *buf, size_t len, uint32_t *err)
{
	struct relay_rec r;
	size_t off = 0;
	int rc;
	bool done = false;
	while ((rc = relay_next(buf, len, &off, &r)) == 1) {
		if (done) {
			return -1;
		}
		if (r.kind == RELAY_DONE) {
			done = true;
			*err = r.err;
		}
	}
	return rc == 0 && done ? 0 : -1;
}

int
relay_user(const struct relay_rec *r, struct relay_user *u)
{
	char text[RELAY_USER_MAX + 1];
	if (r->kind != RELAY_USER || r->len > RELAY_USER_MAX || r->path[0] != '/') {
		return -1;
	}
	memcpy(text, r->data, r->len);
	text[r->len] = '\0';
	if (memchr(text, '\0', r->len) != NULL) {
		return -1;
	}
	char *name = strchr(text, '\n');
	char *shell = name != NULL ? strchr(name + 1, '\n') : NULL;
	if (shell == NULL || name == text) {
		return -1;
	}
	*name++ = '\0';
	*shell++ = '\0';
	unsigned long gid = 0;
	for (const char *p = text; *p != '\0'; p++) {
		if (*p < '0' || *p > '9' || gid > 0xffffffffUL / 10) {
			return -1;
		}
		gid = gid * 10 + (unsigned long)(*p - '0');
	}
	if (gid > 0xffffffffUL || strlen(name) == 0 || strlen(name) >= sizeof(u->name) ||
	    strlen(r->path) >= sizeof(u->home) || strlen(shell) >= sizeof(u->shell) ||
	    (shell[0] != '\0' && shell[0] != '/')) {
		return -1;
	}
	for (const char *p = name; *p != '\0'; p++) {
		if ((unsigned char)*p < 0x20 || *p == 0x7f) {
			return -1;
		}
	}
	for (const char *p = shell; *p != '\0'; p++) {
		if ((unsigned char)*p < 0x20 || *p == 0x7f) {
			return -1;
		}
	}
	u->uid = r->err;
	u->gid = (uint32_t)gid;
	strcpy(u->name, name);
	strcpy(u->home, r->path);
	strcpy(u->shell, shell);
	return 0;
}
