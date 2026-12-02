/*
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The Blueberry Pie OS Authors
 *
 * plist.h: a small reader for XML property lists, the subset that launchd
 * job files use: dict, array, string, integer, true and false. data, date
 * and real values are read and kept as PL_OTHER. pl_parse() takes the whole
 * file; it handles comments, processing instructions, CDATA sections, the
 * five named entities and numeric character references. It rejects a
 * DOCTYPE with an internal subset, nesting deeper than PL_MAX_DEPTH, input
 * over PL_MAX_SIZE, more than 512 keys in a dict or 4096 items in an
 * array, duplicate keys in a dict and anything else it does not know. It
 * uses only standard C, so the host tests build it too.
 *
 *   struct pl_error err;
 *   struct pl_node *root = pl_parse(buf, len, &err);
 *   const struct pl_node *label = pl_get(root, "Label");
 *   pl_free(root);
 *
 * pl_set_disabled() rewrites a job file's text with its top-level Disabled
 * key set (true) or removed (false), and leaves the rest as it was.
 */
#ifndef PIE_INIT_PLIST_H
#define PIE_INIT_PLIST_H

#include <stdbool.h>
#include <stddef.h>

#define PL_MAX_SIZE  (256 * 1024)
#define PL_MAX_DEPTH 32

enum pl_type { PL_DICT, PL_ARRAY, PL_STRING, PL_INTEGER, PL_BOOL, PL_OTHER };

struct pl_node {
	enum pl_type type;
	char *key;
	char *str;
	long long integer;
	bool boolean;
	struct pl_node *first, *last, *next;
	size_t count;
	size_t key_start;
	size_t start, end;
	size_t close;
};

struct pl_error {
	unsigned line;
	char msg[96];
};

struct pl_node *pl_parse(const char *buf, size_t len, struct pl_error *err);
void pl_free(struct pl_node *node);
const struct pl_node *pl_get(const struct pl_node *dict, const char *key);
const char *pl_type_name(enum pl_type type);
int pl_set_disabled(const char *buf, size_t len, bool disabled, char **out, size_t *outlen,
    struct pl_error *err);

#endif
