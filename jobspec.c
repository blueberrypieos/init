/*
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The Blueberry Pie OS Authors
 *
 * jobspec.c: the job keys and run rules of jobspec.h, for init and the host
 * tests.
 */
#include "jobspec.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>

static int
bad(char *err, size_t errlen, const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(err, errlen, fmt, ap);
	va_end(ap);
	return -1;
}

static bool
want(const struct pl_node *n, enum pl_type type, const char *key, char *err, size_t errlen)
{
	if (n->type == type) {
		return true;
	}
	bad(err, errlen, "%s is %s, not %s", key, pl_type_name(n->type), pl_type_name(type));
	return false;
}

static void
note_ignored(struct jobspec *js, const char *prefix, const char *key)
{
	char item[sizeof(js->ignored)];
	size_t used = strlen(js->ignored);
	if (used >= 3 && strcmp(js->ignored + used - 3, "...") == 0) {
		return;
	}
	snprintf(item, sizeof(item), "%s%s%s", used != 0 ? ", " : "", prefix, key);
	if (used + strlen(item) + 5 < sizeof(js->ignored)) {
		strcat(js->ignored, item);
	} else {
		strcat(js->ignored, used != 0 ? ", ..." : "...");
	}
}

static bool
printable(const char *s, bool slash)
{
	for (; *s != '\0'; s++) {
		unsigned char c = (unsigned char)*s;
		if (c <= 0x20 || c == 0x7f || (!slash && c == '/')) {
			return false;
		}
	}
	return true;
}

bool
js_valid_label(const char *label)
{
	size_t n = strlen(label);
	return n > 0 && n <= JS_LABEL_MAX && printable(label, false);
}

static int
path(const struct pl_node *n, const char *key, char **out, char *err, size_t errlen)
{
	if (!want(n, PL_STRING, key, err, errlen)) {
		return -1;
	}
	if (n->str[0] != '/') {
		return bad(err, errlen, "%s is not an absolute path", key);
	}
	if (strlen(n->str) > JS_PATH_MAX) {
		return bad(err, errlen, "%s is too long", key);
	}
	if ((*out = strdup(n->str)) == NULL) {
		return bad(err, errlen, "out of memory");
	}
	return 0;
}

static int
string(const struct pl_node *n, const char *key, char **out, char *err, size_t errlen)
{
	if (!want(n, PL_STRING, key, err, errlen)) {
		return -1;
	}
	if (n->str[0] == '\0' || strlen(n->str) > JS_NAME_MAX || !printable(n->str, true)) {
		return bad(err, errlen, "%s is not a valid name", key);
	}
	if ((*out = strdup(n->str)) == NULL) {
		return bad(err, errlen, "out of memory");
	}
	return 0;
}

static int
keepalive(const struct pl_node *n, struct jobspec *js, char *err, size_t errlen)
{
	if (n->type == PL_BOOL) {
		js->keepalive = n->boolean ? KA_ALWAYS : KA_NEVER;
		return 0;
	}
	if (n->type != PL_DICT) {
		return bad(err, errlen, "KeepAlive is %s, not a boolean or dict", pl_type_name(n->type));
	}
	js->keepalive = KA_NEVER;
	for (const struct pl_node *c = n->first; c != NULL; c = c->next) {
		if (strcmp(c->key, "SuccessfulExit") == 0) {
			if (!want(c, PL_BOOL, "KeepAlive.SuccessfulExit", err, errlen)) {
				return -1;
			}
			js->keepalive = c->boolean ? KA_SUCCESS : KA_FAILURE;
		} else {
			note_ignored(js, "KeepAlive.", c->key);
		}
	}
	return 0;
}

static int
array_of_strings(const struct pl_node *n, const char *key, size_t max, char ***out, size_t *count,
    char *err, size_t errlen)
{
	if (!want(n, PL_ARRAY, key, err, errlen)) {
		return -1;
	}
	if (n->count == 0) {
		return bad(err, errlen, "%s is empty", key);
	}
	if (n->count > max) {
		return bad(err, errlen, "%s has more than %zu items", key, max);
	}
	if ((*out = calloc(n->count + 1, sizeof(char *))) == NULL) {
		return bad(err, errlen, "out of memory");
	}
	for (const struct pl_node *c = n->first; c != NULL; c = c->next) {
		if (c->type != PL_STRING) {
			return bad(err, errlen, "%s holds %s, not a string", key, pl_type_name(c->type));
		}
		if (((*out)[*count] = strdup(c->str)) == NULL) {
			return bad(err, errlen, "out of memory");
		}
		(*count)++;
	}
	return 0;
}

static int
environment(const struct pl_node *n, struct jobspec *js, char *err, size_t errlen)
{
	if (!want(n, PL_DICT, "EnvironmentVariables", err, errlen)) {
		return -1;
	}
	if (n->count > JS_MAX_ENV) {
		return bad(err, errlen, "EnvironmentVariables has more than %d items", JS_MAX_ENV);
	}
	if ((js->env = calloc(n->count + 1, sizeof(char *))) == NULL) {
		return bad(err, errlen, "out of memory");
	}
	for (const struct pl_node *c = n->first; c != NULL; c = c->next) {
		if (c->type != PL_STRING) {
			return bad(err, errlen, "EnvironmentVariables.%.40s is %s, not a string", c->key,
			           pl_type_name(c->type));
		}
		if (c->key[0] == '\0' || strchr(c->key, '=') != NULL || !printable(c->key, true)) {
			return bad(err, errlen, "EnvironmentVariables has a bad name");
		}
		size_t len = strlen(c->key) + strlen(c->str) + 2;
		if ((js->env[js->nenv] = malloc(len)) == NULL) {
			return bad(err, errlen, "out of memory");
		}
		snprintf(js->env[js->nenv], len, "%s=%s", c->key, c->str);
		js->nenv++;
	}
	return 0;
}

static int
mach_services(const struct pl_node *n, struct jobspec *js, char *err, size_t errlen)
{
	if (!want(n, PL_DICT, "MachServices", err, errlen)) {
		return -1;
	}
	if (n->count > JS_MAX_MACH) {
		return bad(err, errlen, "MachServices has more than %d items", JS_MAX_MACH);
	}
	if ((js->mach = calloc(n->count + 1, sizeof(char *))) == NULL) {
		return bad(err, errlen, "out of memory");
	}
	for (const struct pl_node *c = n->first; c != NULL; c = c->next) {
		if (c->type != PL_BOOL && c->type != PL_DICT) {
			return bad(err, errlen, "MachServices.%.40s is %s, not a boolean or dict", c->key,
			           pl_type_name(c->type));
		}
		if (c->key[0] == '\0' || strlen(c->key) > JS_NAME_MAX || !printable(c->key, true)) {
			return bad(err, errlen, "MachServices has a bad name");
		}
		if (c->type == PL_BOOL && !c->boolean) {
			continue;
		}
		if ((js->mach[js->nmach] = strdup(c->key)) == NULL) {
			return bad(err, errlen, "out of memory");
		}
		js->nmach++;
	}
	return 0;
}

static int
parse_keys(const struct pl_node *root, struct jobspec *js, char *err, size_t errlen)
{
	const struct pl_node *program = NULL;
	for (const struct pl_node *c = root->first; c != NULL; c = c->next) {
		const char *k = c->key;
		int r = 0;
		if (strcmp(k, "Label") == 0) {
			if (!want(c, PL_STRING, k, err, errlen)) {
				return -1;
			}
			if (!js_valid_label(c->str)) {
				return bad(err, errlen, "Label is not a valid label");
			}
			if ((js->label = strdup(c->str)) == NULL) {
				return bad(err, errlen, "out of memory");
			}
		} else if (strcmp(k, "Program") == 0) {
			program = c;
			r = path(c, k, &js->program, err, errlen);
		} else if (strcmp(k, "ProgramArguments") == 0) {
			r = array_of_strings(c, k, JS_MAX_ARGS, &js->argv, &js->argc, err, errlen);
		} else if (strcmp(k, "Disabled") == 0) {
			r = want(c, PL_BOOL, k, err, errlen) ? (js->disabled = c->boolean, 0) : -1;
		} else if (strcmp(k, "RunAtLoad") == 0) {
			r = want(c, PL_BOOL, k, err, errlen) ? (js->run_at_load = c->boolean, 0) : -1;
		} else if (strcmp(k, "KeepAlive") == 0) {
			r = keepalive(c, js, err, errlen);
		} else if (strcmp(k, "UserName") == 0) {
			r = string(c, k, &js->username, err, errlen);
		} else if (strcmp(k, "GroupName") == 0) {
			r = string(c, k, &js->groupname, err, errlen);
		} else if (strcmp(k, "WorkingDirectory") == 0) {
			r = path(c, k, &js->workdir, err, errlen);
		} else if (strcmp(k, "StandardOutPath") == 0) {
			r = path(c, k, &js->stdout_path, err, errlen);
		} else if (strcmp(k, "StandardErrorPath") == 0) {
			r = path(c, k, &js->stderr_path, err, errlen);
		} else if (strcmp(k, "EnvironmentVariables") == 0) {
			r = environment(c, js, err, errlen);
		} else if (strcmp(k, "ThrottleInterval") == 0) {
			if (!want(c, PL_INTEGER, k, err, errlen)) {
				return -1;
			}
			js->throttle = (int)(c->integer < 1 ? 1 : c->integer > JS_THROTTLE_MAX ? JS_THROTTLE_MAX : c->integer);
		} else if (strcmp(k, "ExitTimeOut") == 0) {
			if (!want(c, PL_INTEGER, k, err, errlen)) {
				return -1;
			}
			if (c->integer < 0) {
				return bad(err, errlen, "ExitTimeOut is negative");
			}
			js->exit_timeout = (int)(c->integer == 0 || c->integer > JS_EXIT_MAX ? JS_EXIT_MAX : c->integer);
		} else if (strcmp(k, "MachServices") == 0) {
			r = mach_services(c, js, err, errlen);
		} else {
			note_ignored(js, "", k);
		}
		if (r != 0) {
			return -1;
		}
	}
	if (js->label == NULL) {
		return bad(err, errlen, "no Label");
	}
	if (js->argv == NULL) {
		if (program == NULL) {
			return bad(err, errlen, "no Program or ProgramArguments");
		}
		if ((js->argv = calloc(2, sizeof(char *))) == NULL || (js->argv[0] = strdup(js->program)) == NULL) {
			return bad(err, errlen, "out of memory");
		}
		js->argc = 1;
	}
	if (js->program == NULL) {
		if (js->argv[0][0] != '/') {
			return bad(err, errlen, "the program is not an absolute path");
		}
		if (strlen(js->argv[0]) > JS_PATH_MAX || (js->program = strdup(js->argv[0])) == NULL) {
			return bad(err, errlen, "the program path is too long");
		}
	}
	return 0;
}

int
js_parse(const struct pl_node *root, struct jobspec *js, char *err, size_t errlen)
{
	memset(js, 0, sizeof(*js));
	js->throttle = JS_THROTTLE_DEFAULT;
	if (root == NULL || root->type != PL_DICT) {
		return bad(err, errlen, "the plist is not a dict");
	}
	if (parse_keys(root, js, err, errlen) != 0) {
		js_free(js);
		return -1;
	}
	return 0;
}

static void
free_list(char **list)
{
	if (list != NULL) {
		for (size_t i = 0; list[i] != NULL; i++) {
			free(list[i]);
		}
		free(list);
	}
}

void
js_free(struct jobspec *js)
{
	free(js->label);
	free(js->program);
	free_list(js->argv);
	free(js->username);
	free(js->groupname);
	free(js->workdir);
	free(js->stdout_path);
	free(js->stderr_path);
	free_list(js->env);
	free_list(js->mach);
	memset(js, 0, sizeof(*js));
}

bool
js_runs_at_load(const struct jobspec *js)
{
	return js->run_at_load || js->keepalive != KA_NEVER;
}

bool
js_restart(enum keepalive keepalive, int status)
{
	bool success = WIFEXITED(status) && WEXITSTATUS(status) == 0;
	switch (keepalive) {
	case KA_ALWAYS:
		return true;
	case KA_SUCCESS:
		return success;
	case KA_FAILURE:
		return !success;
	default:
		return false;
	}
}

int64_t
js_delay(int64_t now, int64_t started, int throttle)
{
	if (throttle < 1) {
		throttle = 1;
	}
	if (now < started) {
		return throttle;
	}
	if (now - started >= throttle) {
		return 0;
	}
	return throttle - (now - started);
}

bool
js_group_alive(int rc, int err)
{
	return rc == 0 || err == EPERM;
}

int
js_stop_step(bool leader, bool group, bool deadline)
{
	if (!leader && !group) {
		return JS_STOP_DONE;
	}
	return deadline ? JS_STOP_KILL : JS_STOP_WAIT;
}

int
js_exit_wait(int exit_timeout, bool agent, bool shutdown)
{
	int max = agent && shutdown ? JS_EXIT_AGENT : JS_EXIT_MAX;
	if (exit_timeout > 0) {
		return exit_timeout < max ? exit_timeout : max;
	}
	return shutdown ? JS_EXIT_SHUTDOWN : JS_EXIT_DEFAULT;
}

bool
js_exit_waiting(bool leader, bool group, bool key, int limit, int64_t elapsed)
{
	return (leader || (group && key)) && elapsed < (int64_t)limit * 1000;
}

static bool
env_has(char *const *list, size_t n, const char *entry)
{
	size_t nl = strcspn(entry, "=");
	for (size_t i = 0; i < n; i++) {
		if (strncmp(list[i], entry, nl) == 0 && list[i][nl] == '=') {
			return true;
		}
	}
	return false;
}

size_t
js_env_compose(char *const *defaults, size_t nd, char *const *spec, size_t ns, char **out, size_t max)
{
	size_t n = 0;
	if (max == 0) {
		return 0;
	}
	for (size_t i = 0; i < nd && n + 1 < max; i++) {
		if (!env_has(spec, ns, defaults[i])) {
			out[n++] = defaults[i];
		}
	}
	for (size_t i = 0; i < ns && n + 1 < max; i++) {
		out[n++] = spec[i];
	}
	out[n] = NULL;
	return n;
}
