/*
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The Blueberry Pie OS Authors
 *
 * fetch.c: the job file reading and rewriting of fetch.h, for init, its
 * file helper and the host tests.
 */
#include "fetch.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "plist.h"
#include "relay.h"

#if __has_include(<sys/acl.h>)
#include <sys/acl.h>
#endif

#if defined(O_SEARCH)
#define DIR_SEARCH O_SEARCH
#elif defined(O_PATH)
#define DIR_SEARCH (O_PATH | O_DIRECTORY)
#else
#define DIR_SEARCH (O_RDONLY | O_DIRECTORY)
#endif

static int
by_name(const void *a, const void *b)
{
	return strcmp(*(char *const *)a, *(char *const *)b);
}

int
fetch_acl(int fd)
{
#ifdef _FILESEC_REMOVE_ACL
	struct stat sb;
	acl_t acl = NULL;
	acl_entry_t entry;
	filesec_t fs = filesec_init();
	int r = 1;
	if (fs == NULL) {
		return 1;
	}
	if (fstatx_np(fd, &sb, fs) == 0) {
		if (filesec_get_property(fs, FILESEC_ACL, &acl) != 0) {
			r = errno == ENOENT ? 0 : 1;
		} else {
			r = acl != NULL && acl_get_entry(acl, ACL_FIRST_ENTRY, &entry) == 0 ? 1 : 0;
			acl_free(acl);
		}
	}
	filesec_free(fs);
	return r;
#else
	(void)fd;
	return 0;
#endif
}

bool
fetch_user_dir_ok(const struct stat *dir, uid_t uid, int acl)
{
	return (dir->st_uid == 0 || dir->st_uid == uid) && acl == 0;
}

static int
strip_acl(int fd)
{
#ifdef _FILESEC_REMOVE_ACL
	filesec_t fs = filesec_init();
	if (fs == NULL) {
		return -1;
	}
	int r = filesec_set_property(fs, FILESEC_ACL, _FILESEC_REMOVE_ACL) == 0 && fchmodx_np(fd, fs) == 0 ? 0 : -1;
	filesec_free(fs);
	if (r != 0 && errno != ENOTSUP) {
		return -1;
	}
#endif
	return fetch_acl(fd) == 0 ? 0 : -1;
}

size_t
fetch_names(DIR *d, size_t entries, char **names, size_t max, bool *more)
{
	struct dirent *de;
	size_t n = 0, seen = 0;
	*more = false;
	while ((de = readdir(d)) != NULL) {
		if (++seen > entries) {
			*more = true;
			break;
		}
		size_t len = strlen(de->d_name);
		if (de->d_name[0] == '.' || len <= 6 || strcmp(de->d_name + len - 6, ".plist") != 0) {
			continue;
		}
		if (n >= max) {
			*more = true;
			break;
		}
		if ((names[n] = strdup(de->d_name)) != NULL) {
			n++;
		}
	}
	qsort(names, n, sizeof(names[0]), by_name);
	return n;
}

void
fetch_free_names(char **names, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		free(names[i]);
	}
}

char *
fetch_read(int dfd, const char *name, uid_t owner, bool system, struct stat *st, size_t *len, bool *acl,
    char *msg, size_t msglen)
{
	int fd = openat(dfd, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
	char *buf = NULL;
	int e = 0;
	if (fd < 0) {
		e = errno;
		snprintf(msg, msglen, "%s", e == ELOOP ? "a symbolic link" : strerror(e));
		errno = e;
		return NULL;
	}
	if (fstat(fd, st) != 0) {
		e = errno;
		snprintf(msg, msglen, "%s", strerror(e));
	} else if (!S_ISREG(st->st_mode)) {
		e = EINVAL;
		snprintf(msg, msglen, "not a regular file");
	} else if (system ? st->st_uid != 0 : st->st_uid != 0 && st->st_uid != owner) {
		e = EPERM;
		snprintf(msg, msglen, "owned by uid %u", (unsigned)st->st_uid);
	} else if (st->st_mode & (S_IWGRP | S_IWOTH)) {
		e = EPERM;
		snprintf(msg, msglen, "group- or world-writable");
	} else if (st->st_size > PL_MAX_SIZE) {
		e = EFBIG;
		snprintf(msg, msglen, "larger than 256 KiB");
	} else if ((buf = malloc((size_t)st->st_size + 1)) == NULL) {
		e = ENOMEM;
		snprintf(msg, msglen, "out of memory");
	} else {
		if (acl != NULL) {
			*acl = fetch_acl(fd) != 0;
		}
		size_t want = (size_t)st->st_size;
		*len = 0;
		while (*len < want) {
			ssize_t n = read(fd, buf + *len, want - *len);
			if (n < 0 && errno == EINTR) {
				continue;
			}
			if (n <= 0) {
				break;
			}
			*len += (size_t)n;
		}
		if (*len != want) {
			e = EIO;
			snprintf(msg, msglen, "short read");
			free(buf);
			buf = NULL;
		} else {
			buf[*len] = '\0';
		}
	}
	close(fd);
	errno = e;
	return buf;
}

int
fetch_open_dir(const char *real, uid_t owner, bool *trusted, bool list)
{
	char comp[NAME_MAX + 1];
	struct stat st;
	const char *p = real;
	int e, fd;
	*trusted = true;
	if (real[0] != '/') {
		errno = EINVAL;
		return -1;
	}
	while (*p == '/') {
		p++;
	}
	fd = open("/", (*p == '\0' && list ? O_RDONLY | O_DIRECTORY : DIR_SEARCH) | O_CLOEXEC);
	if (fd < 0) {
		return -1;
	}
	for (;;) {
		if (fstat(fd, &st) != 0) {
			e = errno;
			goto fail;
		}
		if ((st.st_uid != 0 && st.st_uid != owner) || (st.st_mode & (S_IWGRP | S_IWOTH)) || fetch_acl(fd) != 0) {
			*trusted = false;
		}
		if (*p == '\0') {
			return fd;
		}
		size_t n = strcspn(p, "/");
		if (n > NAME_MAX) {
			e = ENAMETOOLONG;
			goto fail;
		}
		memcpy(comp, p, n);
		comp[n] = '\0';
		p += n;
		while (*p == '/') {
			p++;
		}
		int mode = *p == '\0' && list ? O_RDONLY | O_DIRECTORY : DIR_SEARCH;
		int next = openat(fd, comp, mode | O_NOFOLLOW | O_CLOEXEC);
		e = errno;
		close(fd);
		if ((fd = next) < 0) {
			errno = e;
			return -1;
		}
	}
fail:
	close(fd);
	errno = e;
	return -1;
}

static bool
same_file(int dfd, const char *name, const struct stat *st)
{
	struct stat now;
	return fstatat(dfd, name, &now, AT_SYMLINK_NOFOLLOW) == 0 && now.st_dev == st->st_dev &&
	       now.st_ino == st->st_ino;
}

int
fetch_rewrite(int dfd, const char *name, const struct stat *st, const char *buf, size_t len, char *msg,
    size_t msglen)
{
	char tmp[NAME_MAX + 1];
	struct stat tst;
	int fd = -1, e = EEXIST;
	for (int i = 0; i < 16 && fd < 0 && e == EEXIST; i++) {
		if (snprintf(tmp, sizeof(tmp), ".%s.%08lx", name, (unsigned long)arc4random()) >= (int)sizeof(tmp)) {
			e = ENAMETOOLONG;
			break;
		}
		fd = openat(dfd, tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
		e = fd < 0 ? errno : 0;
	}
	if (fd < 0) {
		snprintf(msg, msglen, "cannot make a new file: %s", strerror(e));
		errno = e;
		return -1;
	}
	int r = fstat(fd, &tst) == 0 ? 0 : -1;
	if (r == 0 && strip_acl(fd) != 0) {
		r = -1;
		errno = EPERM;
	}
	size_t done = 0;
	while (r == 0 && done < len) {
		ssize_t n = write(fd, buf + done, len - done);
		if (n < 0 && errno == EINTR) {
			continue;
		}
		if (n <= 0) {
			r = -1;
			break;
		}
		done += (size_t)n;
	}
	mode_t mode = st->st_mode & (S_IRWXU | S_IRWXG | S_IRWXO);
	if (r == 0 && geteuid() == 0 && fchown(fd, st->st_uid, st->st_gid) != 0) {
		r = -1;
	} else if (r == 0 && geteuid() != 0 && tst.st_gid != st->st_gid && fchown(fd, (uid_t)-1, st->st_gid) != 0) {
		mode &= ~(mode_t)S_IRWXG;
	}
	if (r == 0 && (fchmod(fd, mode) != 0 || fsync(fd) != 0)) {
		r = -1;
	}
	e = r == 0 ? 0 : errno;
	close(fd);
	if (r == 0 && (!same_file(dfd, tmp, &tst) || !same_file(dfd, name, st))) {
		r = -1;
		e = EAGAIN;
	}
	if (r == 0 && renameat(dfd, tmp, dfd, name) != 0) {
		r = -1;
		e = errno;
	}
	if (r != 0) {
		if (same_file(dfd, tmp, &tst)) {
			unlinkat(dfd, tmp, 0);
		}
		snprintf(msg, msglen, "cannot rewrite it: %s", strerror(e));
		errno = e;
	}
	return r;
}

static void
done(int out, int err, const char *text)
{
	relay_send(out, RELAY_DONE, (uint32_t)err, NULL, text, text != NULL ? strlen(text) : 0);
}

void
fetch_dir(int out, const char *dir, uid_t owner, size_t entries, size_t files, size_t cap)
{
	char real[PATH_MAX], path[PATH_MAX * 2], msg[RELAY_TEXT_MAX];
	char **names;
	size_t n, total = 0;
	bool more;
	if (realpath(dir, real) == NULL) {
		int e = errno;
		done(out, e == ENOENT ? 0 : e, e == ENOENT ? NULL : strerror(e));
		return;
	}
	bool trusted;
	int dfd = fetch_open_dir(real, owner, &trusted, true);
	DIR *d = dfd >= 0 ? fdopendir(dfd) : NULL;
	if (d == NULL || (names = calloc(files != 0 ? files : 1, sizeof(char *))) == NULL) {
		int e = errno;
		if (d != NULL) {
			closedir(d);
		} else if (dfd >= 0) {
			close(dfd);
		}
		done(out, e, strerror(e));
		return;
	}
	n = fetch_names(d, entries, names, files, &more);
	if (more) {
		snprintf(msg, sizeof(msg), "over %zu entries or %zu job files; the rest are skipped", entries, files);
		relay_send(out, RELAY_ERROR, 0, real, msg, strlen(msg));
	}
	for (size_t i = 0; i < n; i++) {
		struct stat st;
		size_t len = 0;
		snprintf(path, sizeof(path), "%s/%s", strcmp(real, "/") == 0 ? "" : real, names[i]);
		char *buf = fetch_read(dirfd(d), names[i], owner, false, &st, &len, NULL, msg, sizeof(msg));
		if (buf == NULL) {
			relay_send(out, RELAY_ERROR, (uint32_t)errno, path, msg, strlen(msg));
		} else if (total + len > cap) {
			snprintf(msg, sizeof(msg), "skipped: the job files add up to over %zu bytes", cap);
			relay_send(out, RELAY_ERROR, EFBIG, path, msg, strlen(msg));
		} else {
			total += len;
			relay_send(out, RELAY_FILE, 0, path, buf, len);
		}
		free(buf);
	}
	fetch_free_names(names, n);
	free(names);
	closedir(d);
	done(out, 0, NULL);
}

static bool
is_disabled(const char *buf, size_t len)
{
	struct pl_error pe;
	struct pl_node *root = pl_parse(buf, len, &pe);
	const struct pl_node *d = pl_get(root, "Disabled");
	bool r = d != NULL && d->type == PL_BOOL && d->boolean;
	pl_free(root);
	return r;
}

void
fetch_file(int out, const char *path, uid_t owner, bool system, int action)
{
	char real[PATH_MAX + 1], dir[PATH_MAX + 1], msg[RELAY_TEXT_MAX];
	struct stat st;
	size_t len = 0;
	char *text = NULL;
	size_t tlen = 0;
	struct pl_error pe;
	if (path[0] != '/') {
		done(out, EINVAL, "not an absolute path");
		return;
	}
	if (realpath(path, real) == NULL) {
		int e = errno;
		if (action == FETCH_PATH && e == ENOENT && strlen(path) <= RELAY_PATH_MAX) {
			relay_send(out, RELAY_PATH, 0, path, NULL, 0);
			done(out, 0, NULL);
		} else {
			done(out, e, strerror(e));
		}
		return;
	}
	if (strlen(real) > RELAY_PATH_MAX) {
		done(out, ENAMETOOLONG, strerror(ENAMETOOLONG));
		return;
	}
	if (action == FETCH_PATH) {
		relay_send(out, RELAY_PATH, 0, real, NULL, 0);
		done(out, 0, NULL);
		return;
	}
	char *slash = strrchr(real, '/');
	const char *base = slash + 1;
	if (*base == '\0') {
		done(out, EISDIR, strerror(EISDIR));
		return;
	}
	size_t dlen = slash == real ? 1 : (size_t)(slash - real);
	memcpy(dir, real, dlen);
	dir[dlen] = '\0';
	bool trusted, acl = false;
	int dfd = fetch_open_dir(dir, owner, &trusted, false);
	if (dfd < 0) {
		int e = errno;
		done(out, e, e == ELOOP ? "a directory in its path changed" : strerror(e));
		return;
	}
	char *buf = fetch_read(dfd, base, owner, system, &st, &len, &acl, msg, sizeof(msg));
	int e = buf == NULL ? errno : 0;
	struct stat dst;
	bool rewrite_ok = geteuid() != 0 ? fstat(dfd, &dst) == 0 && fetch_user_dir_ok(&dst, geteuid(), fetch_acl(dfd))
	                                 : trusted && !acl;
	const char *refused = geteuid() != 0 ? "its directory is someone else's or has an extended ACL"
	                                     : "it or a directory in its path is writable by others";
	if (buf != NULL && action == FETCH_ENABLE && is_disabled(buf, len)) {
		if (!rewrite_ok) {
			snprintf(msg, sizeof(msg), "%s", refused);
			e = EPERM;
		} else if (pl_set_disabled(buf, len, false, &text, &tlen, &pe) != 0) {
			snprintf(msg, sizeof(msg), "%s", pe.msg);
			e = EINVAL;
		} else if (fetch_rewrite(dfd, base, &st, text, tlen, msg, sizeof(msg)) != 0) {
			e = errno;
		} else {
			free(buf);
			buf = text;
			len = tlen;
			text = NULL;
		}
	} else if (buf != NULL && action == FETCH_DISABLE) {
		if (pl_set_disabled(buf, len, true, &text, &tlen, &pe) != 0) {
			snprintf(msg, sizeof(msg), "%s", pe.msg);
			e = EINVAL;
		} else if (tlen == len && memcmp(text, buf, len) == 0) {
			e = 0;
		} else if (!rewrite_ok) {
			snprintf(msg, sizeof(msg), "%s", refused);
			e = EPERM;
		} else if (fetch_rewrite(dfd, base, &st, text, tlen, msg, sizeof(msg)) != 0) {
			e = errno;
		}
	}
	close(dfd);
	if (e != 0) {
		done(out, e, msg);
	} else if (action == FETCH_DISABLE) {
		relay_send(out, RELAY_PATH, 0, real, NULL, 0);
		done(out, 0, NULL);
	} else {
		relay_send(out, RELAY_FILE, 0, real, buf, len);
		done(out, 0, NULL);
	}
	free(buf);
	free(text);
}
