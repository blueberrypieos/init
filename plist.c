/*
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The Blueberry Pie OS Authors
 *
 * plist.c: the XML property list reader of plist.h, for init's job files
 * and the host tests.
 */
#include "plist.h"

#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PL_MAX_ITEMS 4096
#define PL_MAX_KEYS  512
#define PL_NAME_MAX  16

struct parser {
	const char *buf;
	size_t len, pos;
	int depth;
	bool failed;
	struct pl_error *err;
};

struct tag {
	char name[PL_NAME_MAX];
	bool closing, empty;
	size_t start;
};

static bool
fail(struct parser *ps, size_t at, const char *fmt, const char *arg)
{
	if (!ps->failed) {
		unsigned line = 1;
		for (size_t i = 0; i < at && i < ps->len; i++) {
			if (ps->buf[i] == '\n') {
				line++;
			}
		}
		ps->err->line = line;
		snprintf(ps->err->msg, sizeof(ps->err->msg), fmt, arg != NULL ? arg : "");
		ps->failed = true;
	}
	return false;
}

static bool
is_space(char c)
{
	return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

static bool
is_name_char(char c)
{
	return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
	       c == '_' || c == ':' || c == '.' || c == '-';
}

static bool
at(const struct parser *ps, const char *s)
{
	size_t n = strlen(s);
	return ps->len - ps->pos >= n && memcmp(ps->buf + ps->pos, s, n) == 0;
}

static size_t
find(const struct parser *ps, size_t from, const char *s)
{
	size_t n = strlen(s);
	for (size_t i = from; i + n <= ps->len; i++) {
		if (memcmp(ps->buf + i, s, n) == 0) {
			return i;
		}
	}
	return SIZE_MAX;
}

static bool
valid_text(struct parser *ps)
{
	const unsigned char *s = (const unsigned char *)ps->buf;
	size_t i = 0;
	while (i < ps->len) {
		unsigned char c = s[i];
		if (c < 0x20 && c != '\t' && c != '\n' && c != '\r') {
			return fail(ps, i, "control character in the file", NULL);
		}
		if (c < 0x80) {
			i++;
			continue;
		}
		size_t n;
		uint32_t cp;
		if (c >= 0xc2 && c <= 0xdf) {
			n = 1;
			cp = c & 0x1f;
		} else if (c >= 0xe0 && c <= 0xef) {
			n = 2;
			cp = c & 0x0f;
		} else if (c >= 0xf0 && c <= 0xf4) {
			n = 3;
			cp = c & 0x07;
		} else {
			return fail(ps, i, "bad UTF-8", NULL);
		}
		if (ps->len - i <= n) {
			return fail(ps, i, "bad UTF-8", NULL);
		}
		for (size_t k = 1; k <= n; k++) {
			if ((s[i + k] & 0xc0) != 0x80) {
				return fail(ps, i, "bad UTF-8", NULL);
			}
			cp = (cp << 6) | (s[i + k] & 0x3f);
		}
		if ((n == 2 && cp < 0x800) || (n == 3 && (cp < 0x10000 || cp > 0x10ffff)) ||
		    (cp >= 0xd800 && cp <= 0xdfff)) {
			return fail(ps, i, "bad UTF-8", NULL);
		}
		i += n + 1;
	}
	return true;
}

static bool
skip_comment_or_pi(struct parser *ps, bool *skipped)
{
	size_t end;
	*skipped = false;
	if (at(ps, "<!--")) {
		if ((end = find(ps, ps->pos + 4, "-->")) == SIZE_MAX) {
			return fail(ps, ps->pos, "unterminated comment", NULL);
		}
		ps->pos = end + 3;
		*skipped = true;
	} else if (at(ps, "<?")) {
		if ((end = find(ps, ps->pos + 2, "?>")) == SIZE_MAX) {
			return fail(ps, ps->pos, "unterminated processing instruction", NULL);
		}
		ps->pos = end + 2;
		*skipped = true;
	}
	return true;
}

static bool
skip_misc(struct parser *ps)
{
	for (;;) {
		bool skipped;
		while (ps->pos < ps->len && is_space(ps->buf[ps->pos])) {
			ps->pos++;
		}
		if (!skip_comment_or_pi(ps, &skipped)) {
			return false;
		}
		if (!skipped) {
			return true;
		}
	}
}

static bool
skip_doctype(struct parser *ps)
{
	size_t start = ps->pos;
	char quote = 0;
	for (ps->pos += 9; ps->pos < ps->len; ps->pos++) {
		char c = ps->buf[ps->pos];
		if (quote != 0) {
			if (c == quote) {
				quote = 0;
			}
		} else if (c == '"' || c == '\'') {
			quote = c;
		} else if (c == '[') {
			return fail(ps, ps->pos, "DOCTYPE with an internal subset", NULL);
		} else if (c == '>') {
			ps->pos++;
			return true;
		}
	}
	return fail(ps, start, "unterminated DOCTYPE", NULL);
}

static bool
read_tag(struct parser *ps, struct tag *t)
{
	size_t n = 0;
	memset(t, 0, sizeof(*t));
	t->start = ps->pos;
	if (ps->pos >= ps->len) {
		return fail(ps, ps->pos, "unexpected end of the file", NULL);
	}
	if (ps->buf[ps->pos] != '<') {
		return fail(ps, ps->pos, "text where an element belongs", NULL);
	}
	ps->pos++;
	if (ps->pos < ps->len && ps->buf[ps->pos] == '/') {
		t->closing = true;
		ps->pos++;
	}
	while (ps->pos < ps->len && is_name_char(ps->buf[ps->pos])) {
		if (n + 1 >= sizeof(t->name)) {
			return fail(ps, t->start, "unknown element", NULL);
		}
		t->name[n++] = ps->buf[ps->pos++];
	}
	if (n == 0) {
		return fail(ps, t->start, "bad element", NULL);
	}
	for (;;) {
		while (ps->pos < ps->len && is_space(ps->buf[ps->pos])) {
			ps->pos++;
		}
		if (ps->pos >= ps->len) {
			return fail(ps, t->start, "unterminated element <%s>", t->name);
		}
		char c = ps->buf[ps->pos];
		if (c == '>') {
			ps->pos++;
			return true;
		}
		if (t->closing) {
			return fail(ps, t->start, "bad closing element </%s>", t->name);
		}
		if (c == '/') {
			if (ps->pos + 1 < ps->len && ps->buf[ps->pos + 1] == '>') {
				t->empty = true;
				ps->pos += 2;
				return true;
			}
			return fail(ps, t->start, "bad element <%s>", t->name);
		}
		size_t an = 0;
		while (ps->pos < ps->len && is_name_char(ps->buf[ps->pos])) {
			ps->pos++;
			an++;
		}
		while (ps->pos < ps->len && is_space(ps->buf[ps->pos])) {
			ps->pos++;
		}
		if (an == 0 || ps->pos >= ps->len || ps->buf[ps->pos] != '=') {
			return fail(ps, t->start, "bad attribute in <%s>", t->name);
		}
		ps->pos++;
		while (ps->pos < ps->len && is_space(ps->buf[ps->pos])) {
			ps->pos++;
		}
		if (ps->pos >= ps->len || (ps->buf[ps->pos] != '"' && ps->buf[ps->pos] != '\'')) {
			return fail(ps, t->start, "bad attribute in <%s>", t->name);
		}
		char quote = ps->buf[ps->pos++];
		while (ps->pos < ps->len && ps->buf[ps->pos] != quote) {
			if (ps->buf[ps->pos] == '<') {
				return fail(ps, t->start, "bad attribute in <%s>", t->name);
			}
			ps->pos++;
		}
		if (ps->pos >= ps->len) {
			return fail(ps, t->start, "unterminated element <%s>", t->name);
		}
		ps->pos++;
	}
}

struct text {
	char *s;
	size_t n, cap;
};

static bool
text_add(struct parser *ps, struct text *t, const char *s, size_t n)
{
	if (t->n + n + 1 > t->cap) {
		size_t cap = t->cap != 0 ? t->cap : 64;
		while (cap < t->n + n + 1) {
			cap *= 2;
		}
		char *p = realloc(t->s, cap);
		if (p == NULL) {
			return fail(ps, ps->pos, "out of memory", NULL);
		}
		t->s = p;
		t->cap = cap;
	}
	memcpy(t->s + t->n, s, n);
	t->n += n;
	t->s[t->n] = '\0';
	return true;
}

static bool
entity(struct parser *ps, struct text *t)
{
	static const struct {
		const char *name;
		char c;
	} named[] = { { "lt", '<' }, { "gt", '>' }, { "amp", '&' }, { "quot", '"' }, { "apos", '\'' } };
	size_t start = ps->pos, semi = start + 1;
	while (semi < ps->len && semi - start <= 12 && ps->buf[semi] != ';') {
		semi++;
	}
	if (semi >= ps->len || ps->buf[semi] != ';') {
		return fail(ps, start, "bad entity", NULL);
	}
	const char *name = ps->buf + start + 1;
	size_t n = semi - start - 1;
	ps->pos = semi + 1;
	for (size_t i = 0; i < sizeof(named) / sizeof(named[0]); i++) {
		if (strlen(named[i].name) == n && memcmp(named[i].name, name, n) == 0) {
			return text_add(ps, t, &named[i].c, 1);
		}
	}
	if (n < 2 || name[0] != '#') {
		return fail(ps, start, "unknown entity", NULL);
	}
	uint32_t cp = 0;
	size_t i = 1;
	unsigned base = 10;
	if (name[1] == 'x') {
		base = 16;
		i = 2;
	}
	if (i >= n) {
		return fail(ps, start, "bad character reference", NULL);
	}
	for (; i < n; i++) {
		char c = name[i];
		unsigned d;
		if (c >= '0' && c <= '9') {
			d = (unsigned)(c - '0');
		} else if (base == 16 && c >= 'a' && c <= 'f') {
			d = (unsigned)(c - 'a' + 10);
		} else if (base == 16 && c >= 'A' && c <= 'F') {
			d = (unsigned)(c - 'A' + 10);
		} else {
			return fail(ps, start, "bad character reference", NULL);
		}
		cp = cp * base + d;
		if (cp > 0x10ffff) {
			return fail(ps, start, "bad character reference", NULL);
		}
	}
	if (!(cp == 0x9 || cp == 0xa || cp == 0xd || (cp >= 0x20 && cp <= 0xd7ff) ||
	    (cp >= 0xe000 && cp <= 0xfffd) || cp >= 0x10000)) {
		return fail(ps, start, "bad character reference", NULL);
	}
	char u[4];
	size_t un;
	if (cp < 0x80) {
		u[0] = (char)cp;
		un = 1;
	} else if (cp < 0x800) {
		u[0] = (char)(0xc0 | (cp >> 6));
		u[1] = (char)(0x80 | (cp & 0x3f));
		un = 2;
	} else if (cp < 0x10000) {
		u[0] = (char)(0xe0 | (cp >> 12));
		u[1] = (char)(0x80 | ((cp >> 6) & 0x3f));
		u[2] = (char)(0x80 | (cp & 0x3f));
		un = 3;
	} else {
		u[0] = (char)(0xf0 | (cp >> 18));
		u[1] = (char)(0x80 | ((cp >> 12) & 0x3f));
		u[2] = (char)(0x80 | ((cp >> 6) & 0x3f));
		u[3] = (char)(0x80 | (cp & 0x3f));
		un = 4;
	}
	return text_add(ps, t, u, un);
}

static char *
read_text(struct parser *ps, const char *name)
{
	struct text t = { NULL, 0, 0 };
	size_t start = ps->pos;
	if (!text_add(ps, &t, "", 0)) {
		return NULL;
	}
	for (;;) {
		if (ps->pos >= ps->len) {
			fail(ps, start, "unterminated <%s>", name);
			break;
		}
		char c = ps->buf[ps->pos];
		if (c == '&') {
			if (!entity(ps, &t)) {
				break;
			}
			continue;
		}
		if (c != '<') {
			if (!text_add(ps, &t, &c, 1)) {
				break;
			}
			ps->pos++;
			continue;
		}
		if (at(ps, "<![CDATA[")) {
			size_t end = find(ps, ps->pos + 9, "]]>");
			if (end == SIZE_MAX) {
				fail(ps, ps->pos, "unterminated CDATA", NULL);
				break;
			}
			if (!text_add(ps, &t, ps->buf + ps->pos + 9, end - ps->pos - 9)) {
				break;
			}
			ps->pos = end + 3;
			continue;
		}
		bool skipped;
		if (!skip_comment_or_pi(ps, &skipped)) {
			break;
		}
		if (skipped) {
			continue;
		}
		struct tag ct;
		if (!read_tag(ps, &ct)) {
			break;
		}
		if (!ct.closing || strcmp(ct.name, name) != 0) {
			fail(ps, ct.start, "expected </%s>", name);
			break;
		}
		return t.s;
	}
	free(t.s);
	return NULL;
}

static bool
parse_integer(struct parser *ps, size_t at_pos, const char *s, long long *out)
{
	while (is_space(*s)) {
		s++;
	}
	bool neg = false;
	if (*s == '+' || *s == '-') {
		neg = *s == '-';
		s++;
	}
	unsigned base = 10;
	if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
		base = 16;
		s += 2;
	}
	unsigned long long v = 0, limit = neg ? (unsigned long long)LLONG_MAX + 1 : (unsigned long long)LLONG_MAX;
	size_t digits = 0;
	for (; *s != '\0' && !is_space(*s); s++, digits++) {
		unsigned d;
		if (*s >= '0' && *s <= '9') {
			d = (unsigned)(*s - '0');
		} else if (base == 16 && *s >= 'a' && *s <= 'f') {
			d = (unsigned)(*s - 'a' + 10);
		} else if (base == 16 && *s >= 'A' && *s <= 'F') {
			d = (unsigned)(*s - 'A' + 10);
		} else {
			return fail(ps, at_pos, "bad integer", NULL);
		}
		if (v > (limit - d) / base) {
			return fail(ps, at_pos, "integer out of range", NULL);
		}
		v = v * base + d;
	}
	while (is_space(*s)) {
		s++;
	}
	if (digits == 0 || *s != '\0') {
		return fail(ps, at_pos, "bad integer", NULL);
	}
	*out = neg ? (v == (unsigned long long)LLONG_MAX + 1 ? LLONG_MIN : -(long long)v) : (long long)v;
	return true;
}

static bool
blank(const char *s)
{
	while (is_space(*s)) {
		s++;
	}
	return *s == '\0';
}

static struct pl_node *parse_value(struct parser *ps, const struct tag *t);

static bool
parse_children(struct parser *ps, const struct tag *t, struct pl_node *n)
{
	bool dict = n->type == PL_DICT;
	for (;;) {
		struct tag kt, vt;
		if (!skip_misc(ps) || !read_tag(ps, &kt)) {
			return false;
		}
		if (kt.closing) {
			if (strcmp(kt.name, t->name) != 0) {
				return fail(ps, kt.start, "expected </%s>", t->name);
			}
			n->close = kt.start;
			return true;
		}
		if (n->count >= (dict ? PL_MAX_KEYS : PL_MAX_ITEMS)) {
			return fail(ps, kt.start, "too many items in <%s>", t->name);
		}
		char *key = NULL;
		const struct tag *vp = &kt;
		if (dict) {
			if (strcmp(kt.name, "key") != 0) {
				return fail(ps, kt.start, "expected <key>, not <%s>", kt.name);
			}
			key = kt.empty ? strdup("") : read_text(ps, "key");
			if (key == NULL) {
				return fail(ps, kt.start, "out of memory", NULL);
			}
			for (const struct pl_node *c = n->first; c != NULL; c = c->next) {
				if (strcmp(c->key, key) == 0) {
					fail(ps, kt.start, "duplicate key %.60s", key);
					free(key);
					return false;
				}
			}
			if (!skip_misc(ps) || !read_tag(ps, &vt)) {
				free(key);
				return false;
			}
			if (vt.closing) {
				free(key);
				return fail(ps, vt.start, "key without a value", NULL);
			}
			vp = &vt;
		}
		struct pl_node *c = parse_value(ps, vp);
		if (c == NULL) {
			free(key);
			return false;
		}
		c->key = key;
		c->key_start = kt.start;
		if (n->last != NULL) {
			n->last->next = c;
		} else {
			n->first = c;
		}
		n->last = c;
		n->count++;
	}
}

static struct pl_node *
parse_value(struct parser *ps, const struct tag *t)
{
	struct pl_node *n = calloc(1, sizeof(*n));
	char *text = NULL;
	bool ok = true;
	if (n == NULL) {
		fail(ps, t->start, "out of memory", NULL);
		return NULL;
	}
	n->start = t->start;
	if (t->closing) {
		ok = fail(ps, t->start, "unexpected </%s>", t->name);
	} else if (strcmp(t->name, "dict") == 0 || strcmp(t->name, "array") == 0) {
		n->type = t->name[0] == 'd' ? PL_DICT : PL_ARRAY;
		if (++ps->depth > PL_MAX_DEPTH) {
			ok = fail(ps, t->start, "nesting deeper than 32", NULL);
		} else if (!t->empty) {
			ok = parse_children(ps, t, n);
		}
		ps->depth--;
	} else if (strcmp(t->name, "string") == 0) {
		n->type = PL_STRING;
		n->str = t->empty ? strdup("") : read_text(ps, "string");
		ok = n->str != NULL || fail(ps, t->start, "out of memory", NULL);
	} else if (strcmp(t->name, "integer") == 0) {
		n->type = PL_INTEGER;
		if (t->empty) {
			ok = fail(ps, t->start, "empty <integer>", NULL);
		} else if ((text = read_text(ps, "integer")) == NULL) {
			ok = false;
		} else {
			ok = parse_integer(ps, t->start, text, &n->integer);
		}
	} else if (strcmp(t->name, "true") == 0 || strcmp(t->name, "false") == 0) {
		n->type = PL_BOOL;
		n->boolean = t->name[0] == 't';
		if (!t->empty) {
			text = read_text(ps, t->name);
			ok = text != NULL && (blank(text) || fail(ps, t->start, "text in <%s>", t->name));
		}
	} else if (strcmp(t->name, "real") == 0 || strcmp(t->name, "date") == 0 || strcmp(t->name, "data") == 0) {
		n->type = PL_OTHER;
		if (!t->empty) {
			ok = (text = read_text(ps, t->name)) != NULL;
		}
	} else {
		ok = fail(ps, t->start, "unknown element <%s>", t->name);
	}
	free(text);
	if (!ok) {
		pl_free(n);
		return NULL;
	}
	n->end = ps->pos;
	return n;
}

struct pl_node *
pl_parse(const char *buf, size_t len, struct pl_error *err)
{
	struct parser ps = { buf, len, 0, 0, false, err };
	struct pl_node *root = NULL;
	struct tag t, ct;
	bool doctype = false;
	memset(err, 0, sizeof(*err));
	if (len > PL_MAX_SIZE) {
		fail(&ps, 0, "larger than 256 KiB", NULL);
		return NULL;
	}
	if (!valid_text(&ps)) {
		return NULL;
	}
	if (len >= 3 && memcmp(buf, "\xef\xbb\xbf", 3) == 0) {
		ps.pos = 3;
	}
	for (;;) {
		if (!skip_misc(&ps)) {
			return NULL;
		}
		if (!at(&ps, "<!DOCTYPE")) {
			break;
		}
		if (doctype) {
			fail(&ps, ps.pos, "second DOCTYPE", NULL);
			return NULL;
		}
		if (!skip_doctype(&ps)) {
			return NULL;
		}
		doctype = true;
	}
	if (!read_tag(&ps, &t)) {
		return NULL;
	}
	if (strcmp(t.name, "plist") == 0 && !t.closing) {
		if (t.empty) {
			fail(&ps, t.start, "empty <plist>", NULL);
			return NULL;
		}
		struct tag vt;
		if (!skip_misc(&ps) || !read_tag(&ps, &vt)) {
			return NULL;
		}
		if (vt.closing) {
			fail(&ps, vt.start, "empty <plist>", NULL);
			return NULL;
		}
		if ((root = parse_value(&ps, &vt)) == NULL) {
			return NULL;
		}
		if (!skip_misc(&ps) || !read_tag(&ps, &ct)) {
			pl_free(root);
			return NULL;
		}
		if (!ct.closing || strcmp(ct.name, "plist") != 0) {
			fail(&ps, ct.start, "expected </plist>", NULL);
			pl_free(root);
			return NULL;
		}
	} else if ((root = parse_value(&ps, &t)) == NULL) {
		return NULL;
	}
	if (!skip_misc(&ps)) {
		pl_free(root);
		return NULL;
	}
	if (ps.pos != ps.len) {
		fail(&ps, ps.pos, "content after the plist", NULL);
		pl_free(root);
		return NULL;
	}
	return root;
}

void
pl_free(struct pl_node *node)
{
	if (node == NULL) {
		return;
	}
	struct pl_node *c = node->first;
	while (c != NULL) {
		struct pl_node *next = c->next;
		pl_free(c);
		c = next;
	}
	free(node->key);
	free(node->str);
	free(node);
}

const struct pl_node *
pl_get(const struct pl_node *dict, const char *key)
{
	if (dict == NULL || dict->type != PL_DICT) {
		return NULL;
	}
	for (const struct pl_node *c = dict->first; c != NULL; c = c->next) {
		if (strcmp(c->key, key) == 0) {
			return c;
		}
	}
	return NULL;
}

const char *
pl_type_name(enum pl_type type)
{
	switch (type) {
	case PL_DICT:
		return "a dict";
	case PL_ARRAY:
		return "an array";
	case PL_STRING:
		return "a string";
	case PL_INTEGER:
		return "an integer";
	case PL_BOOL:
		return "a boolean";
	default:
		return "data, a date or a real";
	}
}

static int
splice(const char *buf, size_t len, size_t from, size_t to, const char *ins, char **out, size_t *outlen)
{
	size_t n = strlen(ins);
	char *s = malloc(len - (to - from) + n + 1);
	if (s == NULL) {
		return -1;
	}
	memcpy(s, buf, from);
	memcpy(s + from, ins, n);
	memcpy(s + from + n, buf + to, len - to);
	*outlen = len - (to - from) + n;
	s[*outlen] = '\0';
	*out = s;
	return 0;
}

int
pl_set_disabled(const char *buf, size_t len, bool disabled, char **out, size_t *outlen, struct pl_error *err)
{
	struct pl_node *root = pl_parse(buf, len, err);
	int r = -1;
	*out = NULL;
	*outlen = 0;
	if (root == NULL) {
		return -1;
	}
	const struct pl_node *d = pl_get(root, "Disabled");
	if (root->type != PL_DICT || root->close == 0) {
		snprintf(err->msg, sizeof(err->msg), "not a job: no top-level dict");
	} else if (disabled ? d != NULL && d->type == PL_BOOL && d->boolean : d == NULL) {
		r = splice(buf, len, 0, 0, "", out, outlen);
	} else if (disabled && d != NULL) {
		r = splice(buf, len, d->start, d->end, "<true/>", out, outlen);
	} else if (disabled) {
		size_t to = root->close, b = to;
		while (b > 0 && (buf[b - 1] == ' ' || buf[b - 1] == '\t')) {
			b--;
		}
		if (b > 0 && buf[b - 1] == '\n') {
			r = splice(buf, len, b, b, "\t<key>Disabled</key>\n\t<true/>\n", out, outlen);
		} else {
			r = splice(buf, len, to, to, "<key>Disabled</key><true/>", out, outlen);
		}
	} else {
		size_t from = d->key_start, b = from;
		while (b > 0 && (buf[b - 1] == ' ' || buf[b - 1] == '\t')) {
			b--;
		}
		if (b > 0 && buf[b - 1] == '\n') {
			from = b - 1;
		}
		r = splice(buf, len, from, d->end, "", out, outlen);
	}
	pl_free(root);
	if (r != 0) {
		if (err->msg[0] == '\0') {
			snprintf(err->msg, sizeof(err->msg), "out of memory");
		}
		return -1;
	}
	struct pl_error check;
	struct pl_node *again = pl_parse(*out, *outlen, &check);
	const struct pl_node *nd = pl_get(again, "Disabled");
	bool now = nd != NULL && nd->type == PL_BOOL && nd->boolean;
	if (again == NULL || now != disabled || (!disabled && nd != NULL)) {
		snprintf(err->msg, sizeof(err->msg), "cannot rewrite the Disabled key");
		pl_free(again);
		free(*out);
		*out = NULL;
		*outlen = 0;
		return -1;
	}
	pl_free(again);
	return 0;
}
