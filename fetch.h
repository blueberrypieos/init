/*
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The Blueberry Pie OS Authors
 *
 * fetch.h: reading and rewriting job files. init uses fetch_names() and
 * fetch_read() itself for the root-owned system folders. Everything a user
 * controls goes through its file helper, a child of init that runs with the
 * user's credentials and reports with relay records (relay.h):
 *
 *   fetch_dir(out, dir, owner, entries, files, cap)
 *       sends the *.plist files of `dir`, examining at most `entries`
 *       directory entries, reading at most `files` files and `cap` bytes
 *   fetch_file(out, path, owner, system, action)
 *       resolves `path` and, by `action`: sends its path (FETCH_PATH), its
 *       bytes (FETCH_READ), or its bytes after removing the Disabled key
 *       (FETCH_ENABLE); or sets the Disabled key and sends its path
 *       (FETCH_DISABLE)
 *
 * Both end with a RELAY_DONE record. A job file must be a regular file,
 * not a symbolic link, owned by root (`system`) or by `owner` or root, and
 * not group- or world-writable; these are checked on the open descriptor.
 *
 * fetch_open_dir() opens a directory one component at a time, without
 * following symbolic links, keeping each descriptor while it opens the
 * next. It opens the directories for search only, so it needs no more
 * than search permission on them; the last one is opened for reading too
 * when `list` is set. It sets *trusted when every directory on the way is
 * owned by root or `owner`, is neither group- nor world-writable and has
 * no extended ACL (fetch_acl(); 1 also when that cannot be told). A
 * helper running as root rewrites a file only in such a directory, and
 * only a file without an extended ACL: fetch_rewrite() checks that the old
 * and the new name still refer to the files it checked, but another writer
 * of the directory could change them between that check and the rename,
 * so the rule keeps every other writer out. A helper with a user's
 * credentials rewrites wherever the kernel lets that user, but only in a
 * directory owned by that user or root, without an extended ACL and whose
 * ACL can be read (fetch_user_dir_ok(), given fetch_acl()'s answer): an
 * inherited ACL, which a directory's owner can add at any time, could let
 * another user open the new file before fetch_rewrite() removes it.
 * fetch_read()
 * tells, when `acl` is set, whether the file it read has an extended ACL.
 *
 * fetch_rewrite() writes a new file with a unique name, made with O_EXCL in
 * the same directory. It removes any ACL entries the new file inherited
 * before it writes to it, and stops if it cannot. The file stays mode 0600
 * until it has the old file's owner
 * and group; a user's helper that cannot give it the old group leaves the
 * group no access. Then it gets the old mode and replaces the old file. On
 * failure only that new file is removed. It uses only POSIX calls, so the
 * host tests build it too.
 */
#ifndef PIE_INIT_FETCH_H
#define PIE_INIT_FETCH_H

#include <dirent.h>
#include <stdbool.h>
#include <stddef.h>
#include <sys/stat.h>
#include <sys/types.h>

enum { FETCH_PATH, FETCH_READ, FETCH_ENABLE, FETCH_DISABLE };

int fetch_acl(int fd);
bool fetch_user_dir_ok(const struct stat *dir, uid_t uid, int acl);
int fetch_open_dir(const char *real, uid_t owner, bool *trusted, bool list);
size_t fetch_names(DIR *d, size_t entries, char **names, size_t max, bool *more);
void fetch_free_names(char **names, size_t n);
char *fetch_read(int dfd, const char *name, uid_t owner, bool system, struct stat *st, size_t *len, bool *acl,
    char *msg, size_t msglen);
int fetch_rewrite(int dfd, const char *name, const struct stat *st, const char *buf, size_t len,
    char *msg, size_t msglen);
void fetch_dir(int out, const char *dir, uid_t owner, size_t entries, size_t files, size_t cap);
void fetch_file(int out, const char *path, uid_t owner, bool system, int action);

#endif
