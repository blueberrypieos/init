/*
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The Blueberry Pie OS Authors
 *
 * launchctl: manages launchd jobs through init (/sbin/launchd), over the
 * Mach service com.blueberrypieos.launchd.control (control.h).
 *
 *   launchctl list
 *   launchctl load [-w] path ...
 *   launchctl unload [-w] path ...
 *   launchctl start label
 *   launchctl stop label
 *
 * list prints a line for each of the caller's jobs: its PID, or - if it is
 * not running; the status of its last exit, minus the signal number if a
 * signal ended it, or - if it has not exited; and its label. root manages
 * the daemons and its own agents, and loads job files as daemons. Other
 * users manage their own agents, and load job files as their agents while
 * they are logged in. load -w removes a job file's Disabled key before it
 * loads it; unload -w sets it. stop and unload send SIGTERM, then SIGKILL to
 * what is left of its process group after the job's ExitTimeOut, 20 seconds
 * by default and 60 at most. A stopped job stays stopped until it is
 * started, loaded again or sent a message. start waits
 * for the job's ThrottleInterval. The exit status is 0 if every request
 * succeeded.
 */
#include <errno.h>
#include <limits.h>
#include <mach/mach.h>
#include <servers/bootstrap.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>
#include <unistd.h>

#include "control.h"

#define TIMEOUT_MS 120000

static mach_port_t service;

static void __attribute__((noreturn))
usage(void)
{
	fprintf(stderr, "usage: launchctl list\n"
	                "       launchctl load [-w] path ...\n"
	                "       launchctl unload [-w] path ...\n"
	                "       launchctl start label\n"
	                "       launchctl stop label\n");
	exit(2);
}

static int
call(mach_msg_id_t id, uint32_t flags, uint32_t index, const char *arg, pie_lc_reply_t *out)
{
	union {
		pie_lc_request_t req;
		pie_lc_reply_buffer_t rep;
	} m;
	if (arg != NULL && strlen(arg) >= sizeof(m.req.arg)) {
		fprintf(stderr, "launchctl: %s: %s\n", arg, strerror(ENAMETOOLONG));
		return -1;
	}
	mach_port_t reply = mig_get_reply_port();
	memset(&m, 0, sizeof(m));
	m.req.head.msgh_bits = MACH_MSGH_BITS_SET(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE, 0, 0);
	m.req.head.msgh_size = sizeof(m.req);
	m.req.head.msgh_remote_port = service;
	m.req.head.msgh_local_port = reply;
	m.req.head.msgh_id = id;
	m.req.flags = flags;
	m.req.index = index;
	if (arg != NULL) {
		strlcpy(m.req.arg, arg, sizeof(m.req.arg));
	}
	kern_return_t kr = mach_msg(&m.req.head, MACH_SEND_MSG | MACH_SEND_TIMEOUT | MACH_RCV_MSG | MACH_RCV_TIMEOUT,
	    sizeof(m.req), sizeof(m.rep), reply, TIMEOUT_MS, MACH_PORT_NULL);
	if (kr != KERN_SUCCESS) {
		if (kr != MACH_SEND_INVALID_DEST && kr != MACH_SEND_TIMED_OUT) {
			mig_dealloc_reply_port(reply);
		}
		fprintf(stderr, "launchctl: no answer from init: %s\n", mach_error_string(kr));
		return -1;
	}
	pie_lc_reply_t *r = &m.rep.rep;
	if (r->head.msgh_id != id + PIE_LC_REPLY || r->head.msgh_size != sizeof(*r) ||
	    (r->head.msgh_bits & MACH_MSGH_BITS_COMPLEX) || r->count > PIE_LC_LIST_MAX) {
		mach_msg_destroy(&r->head);
		fprintf(stderr, "launchctl: a bad answer from init\n");
		return -1;
	}
	r->msg[sizeof(r->msg) - 1] = '\0';
	for (uint32_t i = 0; i < r->count; i++) {
		r->entry[i].label[sizeof(r->entry[i].label) - 1] = '\0';
	}
	*out = *r;
	return 0;
}

static int
list(void)
{
	static pie_lc_reply_t r;
	uint32_t index = 0;
	printf("PID\tStatus\tLabel\n");
	do {
		if (call(PIE_LC_LIST, 0, index, NULL, &r) != 0) {
			return 1;
		}
		for (uint32_t i = 0; i < r.count; i++) {
			const pie_lc_entry_t *e = &r.entry[i];
			char pid[16], status[16];
			snprintf(pid, sizeof(pid), e->pid > 0 ? "%d" : "-", e->pid);
			if (e->flags & PIE_LC_SIGNALED) {
				snprintf(status, sizeof(status), "-%d", e->status);
			} else if (e->flags & PIE_LC_EXITED) {
				snprintf(status, sizeof(status), "%d", e->status);
			} else {
				snprintf(status, sizeof(status), "-");
			}
			printf("%s\t%s\t%s\n", pid, status, e->label);
		}
		index += r.count;
	} while (r.count != 0 && index < r.total);
	return 0;
}

static int
request(mach_msg_id_t id, uint32_t flags, const char *arg, const char *shown)
{
	static pie_lc_reply_t r;
	if (call(id, flags, 0, arg, &r) != 0) {
		return 1;
	}
	if (r.ret != 0) {
		fprintf(stderr, "launchctl: %s: %s\n", shown, r.msg[0] != '\0' ? r.msg : strerror(r.ret));
		return 1;
	}
	if (r.msg[0] != '\0') {
		fprintf(stderr, "launchctl: %s: %s\n", shown, r.msg);
	}
	return 0;
}

static int
paths(mach_msg_id_t id, int argc, char *argv[])
{
	uint32_t flags = 0;
	int i = 0, status = 0;
	char cwd[MAXPATHLEN], path[MAXPATHLEN * 2];
	if (i < argc && strcmp(argv[i], "-w") == 0) {
		flags |= PIE_LC_WRITE;
		i++;
	}
	if (i >= argc) {
		usage();
	}
	for (; i < argc; i++) {
		const char *p = argv[i];
		if (p[0] == '-') {
			usage();
		}
		if (p[0] != '/') {
			if (getcwd(cwd, sizeof(cwd)) == NULL) {
				fprintf(stderr, "launchctl: getcwd: %s\n", strerror(errno));
				return 1;
			}
			snprintf(path, sizeof(path), "%s/%s", cwd, p);
			p = path;
		}
		status |= request(id, flags, p, argv[i]);
	}
	return status;
}

int
main(int argc, char *argv[])
{
	if (argc < 2) {
		usage();
	}
	const char *cmd = argv[1];
	kern_return_t kr = bootstrap_look_up(bootstrap_port, PIE_LC_SERVICE, &service);
	if (kr != KERN_SUCCESS) {
		fprintf(stderr, "launchctl: cannot reach init: %s\n", bootstrap_strerror(kr));
		return 1;
	}
	if (strcmp(cmd, "list") == 0 && argc == 2) {
		return list();
	}
	if (strcmp(cmd, "load") == 0) {
		return paths(PIE_LC_LOAD, argc - 2, argv + 2);
	}
	if (strcmp(cmd, "unload") == 0) {
		return paths(PIE_LC_UNLOAD, argc - 2, argv + 2);
	}
	if ((strcmp(cmd, "start") == 0 || strcmp(cmd, "stop") == 0) && argc == 3) {
		return request(cmd[2] == 'a' ? PIE_LC_START : PIE_LC_STOP, 0, argv[2], argv[2]);
	}
	usage();
}
