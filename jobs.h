/*
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The Blueberry Pie OS Authors
 *
 * jobs.h: what init.c calls in jobs.c.
 *
 *   jobs_init()       after the bootstrap port is set up: loads the daemons
 *                     and checks in launchctl's service; starts nothing
 *   jobs_rc_done()    once /etc/rc has exited: starts the daemons and
 *                     watches logins for the agents
 *   jobs_reaped()     for an exited child; false if it was not a job
 *   jobs_logins_changed()  rereads utmpx, as when the console's login ends
 *   jobs_event()      for a kevent whose udata is set: all of jobs.c's are
 *   jobs_timeout()    how many ms the event loop may wait: -1 for no limit
 *   jobs_poll()       after every batch of events and reaps, and when that
 *                     time is over: does the work whose time has come and
 *                     whose timer could not be set, completes the logins that
 *                     were waiting on it, and says who a shutdown waits for
 *   jobs_check_in()   a check-in of a job's MachServices name
 *   jobs_stop_all()   on a reboot or halt: SIGTERM to every job; returns
 *                     the number to wait for
 *   jobs_stopping()   true until each has exited or had its time
 *                     (js_exit_wait()) since its first SIGTERM
 */
#ifndef PIE_INIT_JOBS_H
#define PIE_INIT_JOBS_H

#include <mach/mach.h>
#include <stdbool.h>
#include <sys/event.h>
#include <sys/types.h>

#include "init.h"

void jobs_init(void);
void jobs_rc_done(void);
bool jobs_reaped(pid_t pid, int status);
void jobs_logins_changed(void);
void jobs_event(const struct kevent *ev);
int jobs_timeout(void);
void jobs_poll(void);
kern_return_t jobs_check_in(struct service *s, pid_t pid);
int jobs_stop_all(void);
bool jobs_stopping(void);

#endif
