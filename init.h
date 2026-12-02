/*
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The Blueberry Pie OS Authors
 *
 * init.h: what init.c shares with jobs.c: the log, the kqueue, the
 * shutdown state and the bootstrap server's table of names. A service that
 * a job's MachServices names points at the job's port (`job`); init's own
 * service, launchctl's, is `fixed`. Neither can be registered over, and
 * only the job itself checks its names in.
 */
#ifndef PIE_INIT_INIT_H
#define PIE_INIT_INIT_H

#include <mach/mach.h>
#include <servers/bootstrap.h>
#include <stdbool.h>

struct jobport;

struct service {
	struct service *next;
	name_t name;
	mach_port_t send;
	mach_port_t recv;
	struct jobport *job;
	bool fixed;
};

extern int kq;
extern int shutdown_how;

void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
struct service *find_service(const char *name);
struct service *find_service_port(mach_port_t send);
struct service *new_service(const char *name);
void remove_service(struct service *s);
bool privileged_name(const char *name);
int host_port_id(const char *name);

#endif
