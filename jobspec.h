/*
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The Blueberry Pie OS Authors
 *
 * jobspec.h: a launchd job, as its property list describes it, and the
 * rules for when it runs. js_parse() reads the keys init supports: Label,
 * Program, ProgramArguments, Disabled, RunAtLoad, KeepAlive (a boolean, or
 * a dict with SuccessfulExit), UserName, GroupName, WorkingDirectory,
 * EnvironmentVariables, StandardOutPath, StandardErrorPath,
 * ThrottleInterval, ExitTimeOut and MachServices. A known key with the
 * wrong type, a missing Label or program, or a relative path rejects the
 * job. Other keys are listed in `ignored`, for one log line. It uses only
 * standard C, so the host tests build it too.
 *
 *   struct jobspec js;
 *   char err[128];
 *   if (js_parse(root, &js, err, sizeof(err)) != 0) ... ;
 *   if (js_runs_at_load(&js)) ... ;
 *   if (js_restart(js.keepalive, status)) delay = js_delay(now, started, js.throttle);
 *   js_free(&js);
 *
 * js_env_compose() makes a job's environment in `out` (room for `max`
 * pointers, the last one NULL): the `defaults` ("NAME=value") that the
 * job's EnvironmentVariables do not set, then those. It copies no strings
 * and allocates nothing, so a child can use it between fork and exec.
 *
 * Stopping a job: js_group_alive() tells from kill(-pgid, 0)'s result and
 * errno whether its process group is left, and js_stop_step() what to do
 * next: JS_STOP_DONE when the job's process and its group are gone,
 * JS_STOP_KILL once the SIGKILL deadline has passed, JS_STOP_WAIT before.
 *
 * ExitTimeOut is the time in seconds a job gets to end after SIGTERM. In
 * `exit_timeout` it is 1 to JS_EXIT_MAX, or 0 for a job without the key; the
 * key's 0, which means no limit elsewhere, is JS_EXIT_MAX. js_exit_wait()
 * gives the job's seconds. Without the key they are JS_EXIT_DEFAULT, or
 * JS_EXIT_SHUTDOWN at a reboot or halt, where a user's agent gets
 * JS_EXIT_AGENT at most. js_exit_waiting() tells whether a reboot or halt
 * still waits for a job with `limit` seconds, `elapsed` ms after its first
 * SIGTERM: for its process, and with the key for the rest of its group too.
 */
#ifndef PIE_INIT_JOBSPEC_H
#define PIE_INIT_JOBSPEC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "plist.h"

#define JS_LABEL_MAX        127
#define JS_NAME_MAX         127
#define JS_PATH_MAX         1023
#define JS_MAX_ARGS         256
#define JS_MAX_ENV          128
#define JS_MAX_MACH         32
#define JS_THROTTLE_DEFAULT 10
#define JS_THROTTLE_MAX     86400
#define JS_EXIT_DEFAULT     20
#define JS_EXIT_SHUTDOWN    5
#define JS_EXIT_AGENT       20
#define JS_EXIT_MAX         60

enum keepalive { KA_NEVER, KA_ALWAYS, KA_FAILURE, KA_SUCCESS };

enum { JS_STOP_DONE, JS_STOP_WAIT, JS_STOP_KILL };

struct jobspec {
	char *label;
	char *program;
	char **argv;
	size_t argc;
	bool disabled;
	bool run_at_load;
	enum keepalive keepalive;
	char *username;
	char *groupname;
	char *workdir;
	char *stdout_path;
	char *stderr_path;
	char **env;
	size_t nenv;
	int throttle;
	int exit_timeout;
	char **mach;
	size_t nmach;
	char ignored[160];
};

int js_parse(const struct pl_node *root, struct jobspec *js, char *err, size_t errlen);
void js_free(struct jobspec *js);
bool js_runs_at_load(const struct jobspec *js);
bool js_restart(enum keepalive keepalive, int status);
int64_t js_delay(int64_t now, int64_t started, int throttle);
bool js_valid_label(const char *label);
size_t js_env_compose(char *const *defaults, size_t nd, char *const *spec, size_t ns, char **out, size_t max);
bool js_group_alive(int rc, int err);
int js_stop_step(bool leader, bool group, bool deadline);
int js_exit_wait(int exit_timeout, bool agent, bool shutdown);
bool js_exit_waiting(bool leader, bool group, bool key, int limit, int64_t elapsed);

#endif
