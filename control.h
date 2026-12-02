/*
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The Blueberry Pie OS Authors
 *
 * control.h: the messages launchctl and init exchange over the Mach service
 * PIE_LC_SERVICE, which init serves from boot. A request is a simple
 * message whose reply port is a send-once right; init answers each with one
 * pie_lc_reply_t. init identifies the caller by the request's audit token.
 * root manages the daemons and its own agents; any other user manages only
 * their own agents.
 *
 *   PIE_LC_LIST    the caller's jobs, PIE_LC_LIST_MAX per reply, from `index`
 *   PIE_LC_LOAD    load the job file `arg` (an absolute path); with
 *                  PIE_LC_WRITE, remove its Disabled key first
 *   PIE_LC_UNLOAD  stop and unload the job loaded from `arg`; with
 *                  PIE_LC_WRITE, set its Disabled key
 *   PIE_LC_START   start the job labelled `arg`
 *   PIE_LC_STOP    stop the job labelled `arg`
 *
 * `ret` is 0 or an errno value, and `msg` says what failed.
 */
#ifndef PIE_INIT_CONTROL_H
#define PIE_INIT_CONTROL_H

#include <mach/mach.h>
#include <stdint.h>

#define PIE_LC_SERVICE   "com.blueberrypieos.launchd.control"

#define PIE_LC_ID_BASE   0x6c637400
#define PIE_LC_LIST      (PIE_LC_ID_BASE + 1)
#define PIE_LC_LOAD      (PIE_LC_ID_BASE + 2)
#define PIE_LC_UNLOAD    (PIE_LC_ID_BASE + 3)
#define PIE_LC_START     (PIE_LC_ID_BASE + 4)
#define PIE_LC_STOP      (PIE_LC_ID_BASE + 5)
#define PIE_LC_REPLY     100

#define PIE_LC_WRITE     0x1

#define PIE_LC_ARG_MAX   1024
#define PIE_LC_LABEL_MAX 128
#define PIE_LC_MSG_MAX   160
#define PIE_LC_LIST_MAX  16

#define PIE_LC_EXITED    0x1
#define PIE_LC_SIGNALED  0x2
#define PIE_LC_WAITING   0x4

typedef struct {
	mach_msg_header_t head;
	uint32_t flags;
	uint32_t index;
	char arg[PIE_LC_ARG_MAX];
} pie_lc_request_t;

typedef struct {
	int32_t pid;
	int32_t status;
	uint32_t flags;
	char label[PIE_LC_LABEL_MAX];
} pie_lc_entry_t;

typedef struct {
	mach_msg_header_t head;
	int32_t ret;
	uint32_t count;
	uint32_t total;
	char msg[PIE_LC_MSG_MAX];
	pie_lc_entry_t entry[PIE_LC_LIST_MAX];
} pie_lc_reply_t;

typedef struct {
	pie_lc_request_t req;
	mach_msg_max_trailer_t trailer;
} pie_lc_request_buffer_t;

typedef struct {
	pie_lc_reply_t rep;
	mach_msg_max_trailer_t trailer;
} pie_lc_reply_buffer_t;

#endif
