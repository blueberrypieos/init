/*
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The Blueberry Pie OS Authors
 *
 * jobs.c: launchd jobs in init.
 *
 *   - Daemons come from /System/Library/LaunchDaemons, then
 *     /Library/LaunchDaemons: loaded at boot, started once /etc/rc exits.
 *     They run as root, or as their UserName and GroupName.
 *   - Agents come from /Library/LaunchAgents, then ~/Library/LaunchAgents:
 *     loaded and started when a user's first login appears in utmpx, and
 *     stopped when the last one goes. They always run as their user.
 *   - Only *.plist files that are regular files are read. One in a system
 *     folder must be owned by root, one in a home folder by its user or
 *     root, and neither may be group- or world-writable. The first job
 *     loaded with a Label wins. init reads the root-owned system folders
 *     itself. A home folder, and every file named to launchctl load or
 *     unload, is read by a file helper: a child of init that looks its user
 *     up, takes the user's credentials and sends the user and the files
 *     back over a pipe (fetch.h, relay.h). init reads the pipe from its
 *     event loop, acts on a report only once it is whole and successful,
 *     and kills a helper that takes longer than HELPER_WAIT seconds; a
 *     killed helper counts against the limits until it has been reaped.
 *     A login helper reports the user first: init then loads the agents of
 *     /Library/LaunchAgents, and the home folder's once the report is
 *     whole. A failed login helper is tried again LOGIN_TRIES times, with
 *     growing waits, while the user is logged in. A login keeps the first
 *     uid reported in it; a report with another uid counts as failed, and
 *     a new login of the same name starts with none.
 *     load -w and unload -w rewrite the file in the helper too. A user's
 *     load request is tied to that login and dropped at logout.
 *   - init itself looks up no users or groups: the users live in the
 *     directory service, which init cannot ask while it serves the
 *     bootstrap port. A job's own child looks up its UserName and
 *     GroupName, or a user agent's user, before it runs the program, and
 *     reports a failure through its exec pipe. A daemon with neither, and
 *     root's agents, look up nothing and keep init's credentials.
 *   - A job runs in a new session, with its user's groups (initgroups)
 *     when it has a user or group to take, its working directory (/ by
 *     default), stdin from /dev/null and stdout and stderr appended to
 *     StandardOutPath and StandardErrorPath, opened as its user, or
 *     /dev/null. Its environment is PATH, HOME, USER, LOGNAME and SHELL of
 *     its user, then EnvironmentVariables.
 *   - KeepAlive restarts a job, and launchctl start starts it, no sooner
 *     than ThrottleInterval seconds after its last start; a timer waits,
 *     never init.
 *   - Stopping a job sends SIGTERM to its process group, then SIGKILL after
 *     its ExitTimeOut, JS_EXIT_DEFAULT seconds by default and JS_EXIT_MAX at
 *     most, counted from the first SIGTERM, while any process of the group
 *     is left, even after the job's own process has exited. When the job's
 *     own process exits and leaves processes in its group, they get the
 *     same; KeepAlive
 *     restarts the job only once the group is gone. init keeps the group
 *     until it is gone, sending SIGKILL every second, then every KILL_SLOW
 *     seconds after KILL_POLLS tries.
 *   - When a timer cannot be set, its work waits for the shared one-shot
 *     TIMER_TICK, which is set once and not moved while it is pending, and
 *     for jobs_poll(), which init calls after every batch of events and
 *     reaps, and when the time that jobs_timeout() gives is over.
 *   - Each MachServices name is in the bootstrap table from load: init
 *     holds its receive right and starts the job on the first message. The
 *     job's own process checks the name in and gets the receive right; init
 *     asks for a port-destroyed notification first, so the right comes back
 *     with its messages when the job exits. A job starts only while init
 *     holds all of its rights.
 *   - launchctl talks to init over PIE_LC_SERVICE (control.h).
 *   - init reads utmpx itself, from one descriptor to its end (logins.h).
 *     Logins change only after a complete, well-formed read; otherwise init
 *     keeps what it had and reads again UTMPX_RETRY seconds later.
 *   - On a reboot or halt, every job gets SIGTERM at once. init waits for
 *     each up to its ExitTimeOut, JS_EXIT_AGENT seconds at most for an agent,
 *     or JS_EXIT_SHUTDOWN seconds without one, before /etc/rc.shutdown. The
 *     time counts from the job's first SIGTERM, also if it was being stopped
 *     already. After JS_EXIT_SHUTDOWN seconds the console says who is waited
 *     for. At its limit a job is no longer waited for, and it runs on until
 *     init ends every process after /etc/rc.shutdown. Only a job that was
 *     being stopped before gets its SIGKILL in this time. The wait needs no
 *     timer: the event loop returns each second and at each limit, and reads
 *     the uptime clock.
 */
#include <bsm/libbsm.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <mach/mach.h>
#include <mach/notify.h>
#include <pwd.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/event.h>
#include <sys/param.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <utmpx.h>

#include "control.h"
#include "fetch.h"
#include "init.h"
#include "jobs.h"
#include "jobspec.h"
#include "logins.h"
#include "plist.h"
#include "relay.h"

#define SYSTEM_DAEMONS  "/System/Library/LaunchDaemons"
#define LOCAL_DAEMONS   "/Library/LaunchDaemons"
#define LOCAL_AGENTS    "/Library/LaunchAgents"
#define USER_AGENTS     "Library/LaunchAgents"
#define VAR_RUN         "/var/run"
#define JOB_PATH        "/usr/bin:/bin:/usr/sbin:/sbin"
#define MAX_JOBS        512
#define MAX_USER_JOBS   64
#define MAX_DIR_ENTRIES 1024
#define MAX_DIR_FILES   256
#define MAX_SEEN        512
#define MAX_UTMPX       16384
#define MAX_ENV         (JS_MAX_ENV + 8)
#define MAX_HELPERS     16
#define MAX_USER_HELPERS 2
#define MAX_CHILD_HELPERS 32
#define HELPER_DATA     (4 * 1024 * 1024)
#define HELPER_BUF      (HELPER_DATA + 512 * 1024)
#define HELPER_READ     (64 * 1024)
#define HELPER_WAIT     15
#define KILL_POLLS      30
#define JOB_NAME_SIZE   (JS_LABEL_MAX + 32 + 21)
#define UTMPX_RETRY     5
#define LOGIN_RETRY     5
#define LOGIN_TRIES     5
#define KILL_SLOW       30
#define TICK            1
#define UTX_MAX_BYTES   (4096 * UTX_RECORD)
#define DRAIN_MAX       16
#define OUTLIVED        "its processes outlived SIGKILL; it unloads once they are gone"

#define TIMER_UTMPX       0xfff1
#define TIMER_TICK        0xfff2
#define TIMER_JOB_BASE    0x10000
#define TIMER_HELPER_BASE ((uintptr_t)1 << 40)

enum { JOB_TIMER_START, JOB_TIMER_KILL };

enum {
	STEP_SESSION = 1, STEP_GROUPS, STEP_GID, STEP_UID, STEP_DIR, STEP_NULL, STEP_OUT, STEP_ERR, STEP_EXEC,
	STEP_USER, STEP_GROUPNAME, STEP_ROOT
};

enum { HELP_LOGIN, HELP_LOAD, HELP_UNLOAD };

static char tag_notify, tag_control, tag_port, tag_timer, tag_pipe, tag_utmpx, tag_helper;

struct user {
	uid_t uid;
	gid_t gid;
	char name[MAXLOGNAME];
	char home[MAXPATHLEN];
	char shell[MAXPATHLEN];
};

struct job;

struct jobport {
	struct job *job;
	struct service *svc;
	mach_port_t port;
	bool held;
	bool watched;
};

struct job {
	struct job *next;
	uint32_t id;
	struct jobspec spec;
	char path[MAXPATHLEN];
	bool agent;
	uid_t owner;
	pid_t pid;
	pid_t pgid;
	int status;
	bool exited;
	bool ran;
	int64_t started;
	bool stop;
	bool restart_after;
	bool kill_armed;
	bool kill_lost;
	int64_t kill_at;
	int kill_polls;
	bool termed;
	int64_t term_at;
	bool unload;
	bool start_pending;
	bool start_lost;
	int64_t start_at;
	bool want_start;
	mach_port_t unload_reply;
	mach_msg_id_t unload_reply_id;
	int pipe;
	struct jobport *ports;
	size_t nports;
};

struct helper {
	struct helper *next;
	uint64_t id;
	pid_t pid;
	int fd;
	int kind;
	uid_t uid;
	bool bound;
	size_t slot;
	uint32_t gen;
	char name[LOGIN_NAME_SIZE];
	bool write;
	bool done;
	bool user_seen;
	bool identity_bad;
	mach_port_t reply;
	mach_msg_id_t reply_id;
	uint8_t *buf;
	size_t len, cap;
};

static struct job *jobs;
static size_t njobs;
static uint32_t next_id = 1;
static struct helper *helpers;
static uint64_t next_helper = 1;
static mach_port_t job_notify = MACH_PORT_NULL;
static mach_port_t control_port = MACH_PORT_NULL;
static bool rc_ran;
static bool stop_wait;
static int64_t stop_began;
static int64_t stop_told;
static int utmpx_fd = -1;
static bool utmpx_dir;
static bool utmpx_failed;
static bool tick_armed;
static struct login logins[LOGINS_MAX];
static char *seen[MAX_SEEN];
static size_t nseen;

static void send_reply(mach_port_t port, mach_msg_id_t id, int ret, const char *msg);

static int64_t
now(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec;
}

static int64_t
uptime(void)
{
	return (int64_t)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000000);
}

static bool
add_event(uintptr_t ident, int16_t filter, uint16_t flags, uint32_t fflags, intptr_t data, void *udata)
{
	struct kevent ev;
	EV_SET(&ev, ident, filter, flags, fflags, data, udata);
	if (kevent(kq, &ev, 1, NULL, 0, NULL) != 0) {
		if (!(flags & EV_DELETE)) {
			say("kevent %d: %s", (int)filter, strerror(errno));
		}
		return false;
	}
	return true;
}

static bool
set_timer(uintptr_t ident, int64_t secs)
{
	struct kevent ev;
	EV_SET(&ev, ident, EVFILT_TIMER, EV_ADD | EV_ONESHOT, NOTE_SECONDS, (intptr_t)secs, &tag_timer);
	if (kevent(kq, &ev, 1, NULL, 0, NULL) != 0) {
		say("cannot set a timer: %s", strerror(errno));
		return false;
	}
	return true;
}

static void
cancel_timer(uintptr_t ident)
{
	add_event(ident, EVFILT_TIMER, EV_DELETE, 0, 0, &tag_timer);
}

static void
need_tick(void)
{
	if (tick_armed) {
		return;
	}
	tick_armed = set_timer(TIMER_TICK, TICK);
}

static uintptr_t
job_timer(const struct job *j, int kind)
{
	return TIMER_JOB_BASE + (uintptr_t)j->id * 2 + (uintptr_t)kind;
}

static void
fill_user(const struct passwd *pw, struct user *u)
{
	memset(u, 0, sizeof(*u));
	u->uid = pw->pw_uid;
	u->gid = pw->pw_gid;
	strlcpy(u->name, pw->pw_name != NULL ? pw->pw_name : "", sizeof(u->name));
	strlcpy(u->home, pw->pw_dir != NULL && pw->pw_dir[0] == '/' ? pw->pw_dir : "/", sizeof(u->home));
	strlcpy(u->shell, pw->pw_shell != NULL && pw->pw_shell[0] == '/' ? pw->pw_shell : "/bin/sh",
	    sizeof(u->shell));
}

static void
root_user(struct user *u)
{
	memset(u, 0, sizeof(*u));
	strlcpy(u->name, "root", sizeof(u->name));
	strlcpy(u->home, "/var/root", sizeof(u->home));
	strlcpy(u->shell, "/bin/sh", sizeof(u->shell));
}

static bool
user_by_uid(uid_t uid, struct user *u)
{
	struct passwd *pw = getpwuid(uid);
	if (pw == NULL) {
		if (uid != 0) {
			return false;
		}
		root_user(u);
		return true;
	}
	fill_user(pw, u);
	return u->name[0] != '\0';
}

static struct job *
find_job(const char *label, bool agent, uid_t owner)
{
	for (struct job *j = jobs; j != NULL; j = j->next) {
		if (j->agent == agent && (!agent || j->owner == owner) && strcmp(j->spec.label, label) == 0) {
			return j;
		}
	}
	return NULL;
}

static struct job *
find_job_id(uint32_t id)
{
	for (struct job *j = jobs; j != NULL; j = j->next) {
		if (j->id == id) {
			return j;
		}
	}
	return NULL;
}

static struct jobport *
find_port(mach_port_t port)
{
	for (struct job *j = jobs; j != NULL; j = j->next) {
		for (size_t i = 0; i < j->nports; i++) {
			if (j->ports[i].port == port) {
				return &j->ports[i];
			}
		}
	}
	return NULL;
}

static bool
ports_home(const struct job *j)
{
	for (size_t i = 0; i < j->nports; i++) {
		if (!j->ports[i].held) {
			return false;
		}
	}
	return true;
}

static void
arm_ports(struct job *j)
{
	bool idle = j->pid == 0 && !j->kill_armed && !j->start_pending && !j->want_start && !j->unload &&
	    shutdown_how < 0;
	for (size_t i = 0; i < j->nports; i++) {
		struct jobport *jp = &j->ports[i];
		bool want = idle && jp->held;
		if (want != jp->watched) {
			add_event(jp->port, EVFILT_MACHPORT, want ? EV_ADD : EV_DELETE, 0, 0, &tag_port);
			jp->watched = want;
		}
	}
}

static void
release_ports(struct job *j)
{
	for (size_t i = 0; i < j->nports; i++) {
		struct jobport *jp = &j->ports[i];
		if (jp->watched) {
			add_event(jp->port, EVFILT_MACHPORT, EV_DELETE, 0, 0, &tag_port);
			jp->watched = false;
		}
		if (host_port_id(jp->svc->name) != 0) {
			jp->svc->job = NULL;
		} else {
			remove_service(jp->svc);
		}
	}
	free(j->ports);
	j->ports = NULL;
	j->nports = 0;
}

static void
remove_job(struct job *j)
{
	for (struct job **p = &jobs; *p != NULL; p = &(*p)->next) {
		if (*p == j) {
			*p = j->next;
			break;
		}
	}
	njobs--;
	release_ports(j);
	cancel_timer(job_timer(j, JOB_TIMER_START));
	cancel_timer(job_timer(j, JOB_TIMER_KILL));
	if (j->pipe >= 0) {
		close(j->pipe);
	}
	if (MACH_PORT_VALID(j->unload_reply)) {
		send_reply(j->unload_reply, j->unload_reply_id, 0, NULL);
	}
	js_free(&j->spec);
	free(j);
}

static struct job *
add_job(struct jobspec *spec, const char *path, bool agent, uid_t owner, char *msg, size_t msglen)
{
	mach_port_t self = mach_task_self();
	const struct job *other = find_job(spec->label, agent, owner);
	if (other != NULL) {
		snprintf(msg, msglen, "%s is loaded already from %s", spec->label, other->path);
		return NULL;
	}
	size_t mine = 0;
	for (const struct job *o = jobs; o != NULL; o = o->next) {
		mine += agent && o->agent && o->owner == owner;
	}
	if (njobs >= MAX_JOBS || mine >= MAX_USER_JOBS) {
		snprintf(msg, msglen, "too many jobs");
		return NULL;
	}
	bool root = agent ? owner == 0 : spec->username == NULL || strcmp(spec->username, "root") == 0;
	for (size_t i = 0; i < spec->nmach; i++) {
		const struct service *s = find_service(spec->mach[i]);
		if (privileged_name(spec->mach[i]) && !root) {
			snprintf(msg, msglen, "%s needs a job that runs as root", spec->mach[i]);
			return NULL;
		}
		if (s != NULL && (s->job != NULL || s->fixed || !MACH_PORT_VALID(s->recv))) {
			snprintf(msg, msglen, "%s is in use", spec->mach[i]);
			return NULL;
		}
	}
	struct job *j = calloc(1, sizeof(*j));
	if (j == NULL || (spec->nmach != 0 && (j->ports = calloc(spec->nmach, sizeof(*j->ports))) == NULL)) {
		free(j);
		snprintf(msg, msglen, "out of memory");
		return NULL;
	}
	j->id = next_id++;
	j->agent = agent;
	j->owner = owner;
	j->pipe = -1;
	strlcpy(j->path, path, sizeof(j->path));
	for (size_t i = 0; i < spec->nmach; i++) {
		struct jobport *jp = &j->ports[i];
		struct service *s = find_service(spec->mach[i]);
		if (s == NULL) {
			mach_port_t port = MACH_PORT_NULL;
			if (mach_port_allocate(self, MACH_PORT_RIGHT_RECEIVE, &port) != KERN_SUCCESS) {
				break;
			}
			if (mach_port_insert_right(self, port, port, MACH_MSG_TYPE_MAKE_SEND) != KERN_SUCCESS) {
				mach_port_mod_refs(self, port, MACH_PORT_RIGHT_RECEIVE, -1);
				break;
			}
			if ((s = new_service(spec->mach[i])) == NULL) {
				mach_port_mod_refs(self, port, MACH_PORT_RIGHT_RECEIVE, -1);
				mach_port_deallocate(self, port);
				break;
			}
			s->send = s->recv = port;
		}
		jp->job = j;
		jp->svc = s;
		jp->port = s->recv;
		jp->held = true;
		s->job = jp;
		j->nports++;
	}
	if (j->nports != spec->nmach) {
		release_ports(j);
		free(j);
		snprintf(msg, msglen, "cannot make the ports of its MachServices");
		return NULL;
	}
	j->spec = *spec;
	memset(spec, 0, sizeof(*spec));
	struct job **tail = &jobs;
	while (*tail != NULL) {
		tail = &(*tail)->next;
	}
	*tail = j;
	njobs++;
	arm_ports(j);
	return j;
}

struct spawn {
	const char *path;
	char **argv;
	char *const *env;
	size_t nenv;
	const char *dir;
	const char *out;
	const char *err;
	bool same;
	bool agent;
	uid_t owner;
	const char *username;
	const char *groupname;
	bool need_root;
};

static const char *
step_name(int step)
{
	switch (step) {
	case STEP_SESSION:
		return "start a session";
	case STEP_GROUPS:
		return "set its groups";
	case STEP_GID:
		return "set its group";
	case STEP_UID:
		return "set its user";
	case STEP_DIR:
		return "change to its working directory";
	case STEP_NULL:
		return "open /dev/null";
	case STEP_OUT:
		return "open StandardOutPath";
	case STEP_ERR:
		return "open StandardErrorPath";
	case STEP_USER:
		return "find its user";
	case STEP_GROUPNAME:
		return "find its group";
	case STEP_ROOT:
		return "run as root, as its MachServices need";
	default:
		return "run its program";
	}
}

static void
place_fd(int from, int to)
{
	if (from == to) {
		fcntl(to, F_SETFD, 0);
	} else {
		dup2(from, to);
	}
}

static void
default_signals(void)
{
	struct sigaction sa;
	sigset_t none;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = SIG_DFL;
	sigemptyset(&sa.sa_mask);
	for (int sig = 1; sig < NSIG; sig++) {
		sigaction(sig, &sa, NULL);
	}
	sigemptyset(&none);
	sigprocmask(SIG_SETMASK, &none, NULL);
}

static void __attribute__((noreturn))
child(const struct spawn *sp, int report)
{
	struct user u;
	char path[8 + sizeof(JOB_PATH)], home[8 + MAXPATHLEN], user[8 + MAXLOGNAME], logname[12 + MAXLOGNAME];
	char shell[8 + MAXPATHLEN];
	char *defaults[] = { path, home, user, logname, shell };
	char *envp[MAX_ENV + 1];
	int step = 0, in, out, err;
	bool found = true;
	bool creds = sp->agent ? sp->owner != 0 : sp->username != NULL || sp->groupname != NULL;
	default_signals();
	root_user(&u);
	if (sp->agent && sp->owner != 0) {
		found = user_by_uid(sp->owner, &u);
	} else if (!sp->agent && sp->username != NULL) {
		struct passwd *pw = getpwnam(sp->username);
		found = pw != NULL;
		if (found) {
			fill_user(pw, &u);
		}
	}
	if (!found) {
		step = STEP_USER;
	} else if (!sp->agent && sp->groupname != NULL) {
		struct group *gr = getgrnam(sp->groupname);
		if (gr == NULL) {
			step = STEP_GROUPNAME;
		} else {
			u.gid = gr->gr_gid;
		}
	}
	if (step == 0 && sp->need_root && u.uid != 0) {
		step = STEP_ROOT;
	}
	if (step == 0) {
		snprintf(path, sizeof(path), "PATH=%s", JOB_PATH);
		snprintf(home, sizeof(home), "HOME=%s", u.home);
		snprintf(user, sizeof(user), "USER=%s", u.name);
		snprintf(logname, sizeof(logname), "LOGNAME=%s", u.name);
		snprintf(shell, sizeof(shell), "SHELL=%s", u.shell);
		js_env_compose(defaults, sizeof(defaults) / sizeof(defaults[0]), sp->env, sp->nenv, envp, MAX_ENV + 1);
	}
	if (step != 0) {
	} else if (setsid() < 0) {
		step = STEP_SESSION;
	} else if (creds && initgroups(u.name, (int)u.gid) != 0) {
		step = STEP_GROUPS;
	} else if (creds && setgid(u.gid) != 0) {
		step = STEP_GID;
	} else if (creds && setuid(u.uid) != 0) {
		step = STEP_UID;
	} else if (chdir(sp->dir) != 0) {
		step = STEP_DIR;
	} else if ((in = open("/dev/null", O_RDONLY | O_CLOEXEC)) < 0) {
		step = STEP_NULL;
	} else if ((out = open(sp->out != NULL ? sp->out : "/dev/null",
	    O_WRONLY | O_APPEND | O_CLOEXEC | (sp->out != NULL ? O_CREAT : 0), 0644)) < 0) {
		step = sp->out != NULL ? STEP_OUT : STEP_NULL;
	} else if ((err = sp->same ? out : open(sp->err != NULL ? sp->err : "/dev/null",
	    O_WRONLY | O_APPEND | O_CLOEXEC | (sp->err != NULL ? O_CREAT : 0), 0644)) < 0) {
		step = sp->err != NULL ? STEP_ERR : STEP_NULL;
	} else {
		place_fd(in, STDIN_FILENO);
		place_fd(out, STDOUT_FILENO);
		place_fd(err, STDERR_FILENO);
		execve(sp->path, sp->argv, envp);
		step = STEP_EXEC;
	}
	int r[2] = { step, step >= STEP_USER ? 0 : errno };
	write(report, r, sizeof(r));
	_exit(127);
}

static pid_t
spawn_job(struct job *j)
{
	const struct jobspec *js = &j->spec;
	struct spawn sp;
	int fds[2];
	pid_t pid;

	memset(&sp, 0, sizeof(sp));
	sp.path = js->program;
	sp.argv = js->argv;
	sp.env = js->env;
	sp.nenv = js->nenv;
	sp.dir = js->workdir != NULL ? js->workdir : "/";
	sp.out = js->stdout_path;
	sp.err = js->stderr_path;
	sp.same = sp.out != NULL && sp.err != NULL && strcmp(sp.out, sp.err) == 0;
	sp.agent = j->agent;
	sp.owner = j->owner;
	sp.username = js->username;
	sp.groupname = js->groupname;
	for (size_t i = 0; i < js->nmach; i++) {
		sp.need_root |= privileged_name(js->mach[i]);
	}
	if (pipe(fds) != 0) {
		say("%s: pipe: %s", js->label, strerror(errno));
		return -1;
	}
	if (fcntl(fds[0], F_SETFD, FD_CLOEXEC) != 0 || fcntl(fds[1], F_SETFD, FD_CLOEXEC) != 0 ||
	    fcntl(fds[0], F_SETFL, O_NONBLOCK) != 0) {
		say("%s: fcntl: %s", js->label, strerror(errno));
		close(fds[0]);
		close(fds[1]);
		return -1;
	}
	pid = fork();
	if (pid == 0) {
		child(&sp, fds[1]);
	}
	close(fds[1]);
	if (pid < 0) {
		say("%s: fork: %s", js->label, strerror(errno));
		close(fds[0]);
		return -1;
	}
	j->pipe = fds[0];
	add_event((uintptr_t)fds[0], EVFILT_READ, EV_ADD, 0, 0, &tag_pipe);
	return pid;
}

static void job_exited(struct job *j, int status);

static void
start_job(struct job *j)
{
	if (j->pid != 0 || j->kill_armed || j->unload || shutdown_how >= 0) {
		return;
	}
	if (!ports_home(j)) {
		j->want_start = true;
		return;
	}
	j->want_start = false;
	j->start_pending = false;
	j->start_lost = false;
	cancel_timer(job_timer(j, JOB_TIMER_START));
	if (j->pipe >= 0) {
		close(j->pipe);
		j->pipe = -1;
	}
	j->started = now();
	j->ran = true;
	j->stop = false;
	j->termed = false;
	pid_t pid = spawn_job(j);
	if (pid <= 0) {
		job_exited(j, 127 << 8);
		return;
	}
	j->pid = pid;
	j->pgid = pid;
	arm_ports(j);
}

static void
request_start(struct job *j)
{
	if (j->pid != 0 || j->kill_armed || j->start_pending || j->unload || shutdown_how >= 0) {
		return;
	}
	int64_t delay = j->ran ? js_delay(now(), j->started, j->spec.throttle) : 0;
	if (delay <= 0) {
		start_job(j);
		return;
	}
	j->start_at = now() + delay;
	j->start_lost = !set_timer(job_timer(j, JOB_TIMER_START), delay);
	if (j->start_lost) {
		need_tick();
	}
	say("%s restarts in %lld s", j->spec.label, (long long)delay);
	j->start_pending = true;
	arm_ports(j);
}

static bool
group_alive(pid_t pgid)
{
	if (pgid <= 0) {
		return false;
	}
	int rc = kill(-pgid, 0);
	return js_group_alive(rc, rc == 0 ? 0 : errno);
}

static void
signal_job(const struct job *j, int sig)
{
	if (j->pgid > 0 && kill(-j->pgid, sig) == 0) {
		return;
	}
	if (j->pid > 0) {
		kill(j->pid, sig);
	}
}

static void
term_job(struct job *j)
{
	if (!j->termed) {
		j->termed = true;
		j->term_at = uptime();
	}
	signal_job(j, SIGTERM);
}

static void
arm_kill(struct job *j, int64_t secs)
{
	j->kill_armed = true;
	j->kill_at = uptime() + secs * 1000;
	j->kill_lost = !set_timer(job_timer(j, JOB_TIMER_KILL), secs);
	if (j->kill_lost) {
		need_tick();
	}
}

static void
stop_job(struct job *j)
{
	j->stop = true;
	if (j->start_pending) {
		j->start_pending = false;
		j->start_lost = false;
		cancel_timer(job_timer(j, JOB_TIMER_START));
	}
	j->want_start = false;
	if (j->pid > 0 || group_alive(j->pgid)) {
		term_job(j);
		if (shutdown_how < 0 && !j->kill_armed) {
			arm_kill(j, js_exit_wait(j->spec.exit_timeout, j->agent, false));
			j->kill_polls = 0;
		}
	}
	arm_ports(j);
}

static void
job_done(struct job *j)
{
	bool again = j->restart_after && !j->stop && shutdown_how < 0;
	j->pgid = 0;
	j->kill_armed = false;
	j->kill_lost = false;
	j->kill_polls = 0;
	j->restart_after = false;
	j->termed = false;
	cancel_timer(job_timer(j, JOB_TIMER_KILL));
	j->stop = false;
	if (j->unload) {
		remove_job(j);
		return;
	}
	if (again) {
		request_start(j);
	}
	arm_ports(j);
}

static void
unload_job(struct job *j)
{
	j->unload = true;
	if (j->pid > 0 || j->kill_armed) {
		stop_job(j);
	} else if (!group_alive(j->pgid)) {
		remove_job(j);
	}
}

static void
job_exited(struct job *j, int status)
{
	j->pid = 0;
	j->status = status;
	j->exited = true;
	if (WIFSIGNALED(status) && !j->stop) {
		say("%s killed by signal %d", j->spec.label, WTERMSIG(status));
	} else if (WIFEXITED(status) && WEXITSTATUS(status) != 0) {
		say("%s exited with status %d", j->spec.label, WEXITSTATUS(status));
	}
	j->restart_after = !j->stop && js_restart(j->spec.keepalive, status);
	if (js_stop_step(false, group_alive(j->pgid), false) == JS_STOP_WAIT) {
		if (!j->kill_armed && shutdown_how < 0) {
			term_job(j);
			arm_kill(j, js_exit_wait(j->spec.exit_timeout, j->agent, false));
			j->kill_polls = 0;
		}
		arm_ports(j);
		return;
	}
	job_done(j);
}

static const char *
job_name(const struct job *j, char *buf, size_t size)
{
	const char *user = NULL;
	if (!j->agent) {
		return j->spec.label;
	}
	for (size_t i = 0; i < LOGINS_MAX && user == NULL; i++) {
		if (logins[i].used && logins[i].known && logins[i].uid == j->owner) {
			user = logins[i].name;
		}
	}
	if (user != NULL) {
		snprintf(buf, size, "%s (user %.32s, %u)", j->spec.label, user, (unsigned)j->owner);
	} else {
		snprintf(buf, size, "%s (user %u)", j->spec.label, (unsigned)j->owner);
	}
	return buf;
}

static void
kill_due(struct job *j)
{
	char name[JOB_NAME_SIZE];
	if (js_stop_step(j->pid > 0, group_alive(j->pgid), true) == JS_STOP_DONE) {
		job_done(j);
		return;
	}
	if (j->kill_polls == 0) {
		say("%s still running after %d s; killing it", job_name(j, name, sizeof(name)),
		    js_exit_wait(j->spec.exit_timeout, j->agent, false));
	}
	signal_job(j, SIGKILL);
	if (++j->kill_polls == KILL_POLLS) {
		say("%s: processes outlived SIGKILL; still waiting for them", j->spec.label);
	}
	if (j->kill_polls >= KILL_POLLS && MACH_PORT_VALID(j->unload_reply)) {
		send_reply(j->unload_reply, j->unload_reply_id, ETIMEDOUT, OUTLIVED);
		j->unload_reply = MACH_PORT_NULL;
	}
	arm_kill(j, j->kill_polls < KILL_POLLS ? 1 : KILL_SLOW);
}

static void
check_groups(void)
{
	struct job *j = jobs;
	while (j != NULL) {
		struct job *next = j->next;
		if (j->pid == 0 && j->kill_armed && !group_alive(j->pgid)) {
			job_done(j);
		}
		j = next;
	}
}

static bool
seen_path(const char *path)
{
	for (size_t i = 0; i < nseen; i++) {
		if (strcmp(seen[i], path) == 0) {
			return true;
		}
	}
	if (nseen < MAX_SEEN && (seen[nseen] = strdup(path)) != NULL) {
		nseen++;
	}
	return false;
}

enum { LOAD_OK, LOAD_DISABLED, LOAD_FAILED };

static int
load_text(const char *path, const char *buf, size_t len, bool agent, uid_t owner, struct job **out, char *msg,
    size_t msglen)
{
	struct pl_error pe;
	struct jobspec spec;
	*out = NULL;
	struct pl_node *root = pl_parse(buf, len, &pe);
	if (root == NULL) {
		snprintf(msg, msglen, "line %u: %s", pe.line, pe.msg);
		return LOAD_FAILED;
	}
	int rc = js_parse(root, &spec, msg, msglen);
	pl_free(root);
	if (rc != 0) {
		return LOAD_FAILED;
	}
	if (spec.disabled) {
		js_free(&spec);
		snprintf(msg, msglen, "disabled");
		return LOAD_DISABLED;
	}
	if (spec.ignored[0] != '\0') {
		say("%s: ignoring %s", spec.label, spec.ignored);
	}
	*out = add_job(&spec, path, agent, owner, msg, msglen);
	js_free(&spec);
	return *out != NULL ? LOAD_OK : LOAD_FAILED;
}

static void
load_system_dir(const char *dir, bool agent, uid_t owner, bool boot)
{
	char real[MAXPATHLEN], msg[160], path[MAXPATHLEN * 2];
	char *names[MAX_DIR_FILES];
	bool more;
	if (realpath(dir, real) == NULL) {
		if (errno != ENOENT) {
			say("%s: %s", dir, strerror(errno));
		}
		return;
	}
	int dfd = open(real, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	DIR *d = dfd >= 0 ? fdopendir(dfd) : NULL;
	if (d == NULL) {
		say("%s: %s", dir, strerror(errno));
		if (dfd >= 0) {
			close(dfd);
		}
		return;
	}
	size_t n = fetch_names(d, MAX_DIR_ENTRIES, names, MAX_DIR_FILES, &more);
	if (more) {
		say("%s: over %d entries or %d job files; the rest are skipped", dir, MAX_DIR_ENTRIES, MAX_DIR_FILES);
	}
	for (size_t i = 0; i < n; i++) {
		struct stat st;
		struct job *j;
		size_t len = 0;
		snprintf(path, sizeof(path), "%s/%s", strcmp(real, "/") == 0 ? "" : real, names[i]);
		if (boot && seen_path(path)) {
			continue;
		}
		char *buf = fetch_read(dirfd(d), names[i], owner, true, &st, &len, NULL, msg, sizeof(msg));
		if (buf == NULL || load_text(path, buf, len, agent, owner, &j, msg, sizeof(msg)) == LOAD_FAILED) {
			say("%s: %s", path, msg);
		}
		free(buf);
	}
	fetch_free_names(names, n);
	closedir(d);
}

static void
load_daemons(void)
{
	load_system_dir(SYSTEM_DAEMONS, false, 0, true);
	load_system_dir(LOCAL_DAEMONS, false, 0, true);
}

static void
start_agents(uid_t uid)
{
	for (struct job *j = jobs; j != NULL; j = j->next) {
		if (j->agent && j->owner == uid && !j->ran && js_runs_at_load(&j->spec)) {
			request_start(j);
		}
	}
}

static uintptr_t
helper_timer(const struct helper *h)
{
	return TIMER_HELPER_BASE + (uintptr_t)h->id;
}

static void
helper_done(int out, int err, const char *text)
{
	relay_send(out, RELAY_DONE, (uint32_t)err, NULL, text, strlen(text));
}

static void __attribute__((noreturn))
helper_child(int kind, uid_t uid, const char *name, const char *arg, bool write, int out)
{
	struct user u;
	char dir[MAXPATHLEN];
	bool found;
	default_signals();
	int max = getdtablesize();
	for (int fd = STDERR_FILENO + 1; fd < (max < 4096 ? max : 4096); fd++) {
		if (fd != out) {
			close(fd);
		}
	}
	if (kind == HELP_LOGIN) {
		struct passwd *pw = getpwnam(name);
		found = pw != NULL;
		if (found) {
			fill_user(pw, &u);
		}
	} else {
		found = user_by_uid(uid, &u);
	}
	if (!found) {
		helper_done(out, ENOENT, "no such user");
		_exit(1);
	}
	if (relay_send_user(out, u.uid, u.gid, u.name, u.home, u.shell) != 0) {
		helper_done(out, EINVAL, "cannot report the user");
		_exit(1);
	}
	if (initgroups(u.name, (int)u.gid) != 0 || setgid(u.gid) != 0 || setuid(u.uid) != 0 ||
	    (u.uid != 0 && setuid(0) == 0)) {
		helper_done(out, errno != 0 ? errno : EPERM, "cannot take the user's credentials");
		_exit(1);
	}
	switch (kind) {
	case HELP_LOGIN:
		snprintf(dir, sizeof(dir), "%s/%s", strcmp(u.home, "/") == 0 ? "" : u.home, USER_AGENTS);
		fetch_dir(out, dir, u.uid, MAX_DIR_ENTRIES, MAX_USER_JOBS, HELPER_DATA);
		break;
	case HELP_LOAD:
		fetch_file(out, arg, u.uid, u.uid == 0, write ? FETCH_ENABLE : FETCH_READ);
		break;
	default:
		fetch_file(out, arg, u.uid, u.uid == 0, write ? FETCH_DISABLE : FETCH_PATH);
		break;
	}
	_exit(0);
}

static void
send_reply(mach_port_t port, mach_msg_id_t id, int ret, const char *msg)
{
	pie_lc_reply_t rep;
	memset(&rep, 0, sizeof(rep));
	rep.head.msgh_bits = MACH_MSGH_BITS_SET(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0, 0, 0);
	rep.head.msgh_remote_port = port;
	rep.head.msgh_size = sizeof(rep);
	rep.head.msgh_id = id + PIE_LC_REPLY;
	rep.ret = ret;
	if (msg != NULL && msg[0] != '\0') {
		strlcpy(rep.msg, msg, sizeof(rep.msg));
	} else if (ret != 0) {
		strlcpy(rep.msg, strerror(ret), sizeof(rep.msg));
	}
	if (mach_msg(&rep.head, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof(rep), 0, MACH_PORT_NULL, 0,
	    MACH_PORT_NULL) != KERN_SUCCESS) {
		mach_msg_destroy(&rep.head);
	}
}

static void
retire_helper(struct helper *h, int ret, const char *msg)
{
	if (!h->done) {
		h->done = true;
		if (h->pid > 0) {
			kill(h->pid, SIGKILL);
		}
		if (h->fd >= 0) {
			close(h->fd);
			h->fd = -1;
		}
		cancel_timer(helper_timer(h));
		if (MACH_PORT_VALID(h->reply)) {
			send_reply(h->reply, h->reply_id, ret, msg);
			h->reply = MACH_PORT_NULL;
		}
		free(h->buf);
		h->buf = NULL;
		h->len = h->cap = 0;
	}
	if (h->pid > 0) {
		return;
	}
	for (struct helper **p = &helpers; *p != NULL; p = &(*p)->next) {
		if (*p == h) {
			*p = h->next;
			break;
		}
	}
	free(h);
}

static size_t
count_helpers(bool control, bool one_user, uid_t uid)
{
	size_t n = 0;
	for (const struct helper *h = helpers; h != NULL; h = h->next) {
		if ((!control || h->kind != HELP_LOGIN) && (!one_user || h->uid == uid)) {
			n++;
		}
	}
	return n;
}

static struct helper *
start_helper(int kind, uid_t uid, const char *name, const char *arg, bool write)
{
	int fds[2];
	if (count_helpers(false, false, 0) >= MAX_CHILD_HELPERS) {
		return NULL;
	}
	struct helper *h = calloc(1, sizeof(*h));
	if (h == NULL || (h->buf = malloc(HELPER_READ)) == NULL) {
		free(h);
		return NULL;
	}
	h->cap = HELPER_READ;
	if (pipe(fds) != 0) {
		free(h->buf);
		free(h);
		return NULL;
	}
	if (fcntl(fds[0], F_SETFD, FD_CLOEXEC) != 0 || fcntl(fds[1], F_SETFD, FD_CLOEXEC) != 0 ||
	    fcntl(fds[0], F_SETFL, O_NONBLOCK) != 0) {
		close(fds[0]);
		close(fds[1]);
		free(h->buf);
		free(h);
		return NULL;
	}
	pid_t pid = fork();
	if (pid == 0) {
		helper_child(kind, uid, name, arg, write, fds[1]);
	}
	close(fds[1]);
	if (pid < 0) {
		say("fork: %s", strerror(errno));
		close(fds[0]);
		free(h->buf);
		free(h);
		return NULL;
	}
	h->id = next_helper++;
	h->pid = pid;
	h->fd = fds[0];
	h->kind = kind;
	h->uid = uid;
	h->write = write;
	h->reply = MACH_PORT_NULL;
	if (name != NULL) {
		strlcpy(h->name, name, sizeof(h->name));
	}
	h->next = helpers;
	helpers = h;
	if (!add_event((uintptr_t)h->fd, EVFILT_READ, EV_ADD, 0, 0, &tag_helper) ||
	    !set_timer(helper_timer(h), HELPER_WAIT)) {
		retire_helper(h, 0, NULL);
		return NULL;
	}
	return h;
}

static void
login_retry(const struct helper *h, bool counted)
{
	struct login *l = h->kind == HELP_LOGIN && h->slot < LOGINS_MAX ? &logins[h->slot] : NULL;
	if (l == NULL || !l->used || !l->active || l->gen != h->gen || strcmp(l->name, h->name) != 0) {
		return;
	}
	if (counted && l->tries >= LOGIN_TRIES) {
		say("agents of %s: giving up after %d tries", l->name, LOGIN_TRIES);
		return;
	}
	if (counted) {
		l->tries++;
	}
	l->pending = true;
	l->retry_at = now() + ((int64_t)LOGIN_RETRY << (l->tries > 0 ? l->tries - 1 : 0));
	need_tick();
}

static struct login *
helper_login(const struct helper *h)
{
	struct login *l = h->slot < LOGINS_MAX ? &logins[h->slot] : NULL;
	return l != NULL && l->used && l->active && l->gen == h->gen && strcmp(l->name, h->name) == 0 ? l : NULL;
}

static bool
helper_session(const struct helper *h)
{
	const struct login *l = h->slot < LOGINS_MAX ? &logins[h->slot] : NULL;
	return l != NULL && l->used && l->active && l->known && l->gen == h->gen && l->uid == h->uid;
}

static bool
manages(const struct job *j, uid_t euid)
{
	return euid == 0 ? !j->agent || j->owner == 0 : j->agent && j->owner == euid;
}

static void
text_of(const struct relay_rec *r, char *text, size_t size)
{
	size_t n = r->len < size - 1 ? r->len : size - 1;
	memcpy(text, r->data, n);
	text[n] = '\0';
	for (size_t i = 0; i < n; i++) {
		if (text[i] == '\0') {
			text[i] = ' ';
		}
	}
}

static bool
login_identity(struct helper *h, const struct relay_user *u)
{
	struct login *l = helper_login(h);
	if (l == NULL) {
		return false;
	}
	if (logins_identity(l, u->uid) != 0) {
		say("login of %s: uid %u, not %u as before", l->name, (unsigned)u->uid, (unsigned)l->uid);
		return false;
	}
	if (!l->system_loaded) {
		l->system_loaded = true;
		load_system_dir(LOCAL_AGENTS, true, l->uid, false);
		start_agents(l->uid);
	}
	return true;
}

static void
login_early(struct helper *h)
{
	static struct relay_rec r;
	struct relay_user u;
	size_t off = 0;
	if (relay_next(h->buf, h->len, &off, &r) != 1) {
		return;
	}
	h->user_seen = true;
	if (r.kind == RELAY_USER && relay_user(&r, &u) == 0 && !login_identity(h, &u)) {
		h->identity_bad = true;
	}
}

static void
login_report(struct helper *h, uint32_t err, const char *done_text)
{
	static struct relay_rec r;
	struct relay_user u;
	char text[RELAY_TEXT_MAX + 1], msg[PIE_LC_MSG_MAX];
	struct login *l = helper_login(h);
	size_t off = 0;
	bool user = false;
	struct job *j;
	if (l == NULL) {
		return;
	}
	while (!user && relay_next(h->buf, h->len, &off, &r) == 1) {
		user = r.kind == RELAY_USER && relay_user(&r, &u) == 0;
	}
	if (!user) {
		say("login of %s: %s", l->name, err != 0 ? done_text : "no user in the report");
		login_retry(h, true);
		return;
	}
	if (h->identity_bad || !login_identity(h, &u)) {
		login_retry(h, true);
		return;
	}
	if (err != 0) {
		say("agents of %s: %s", l->name, done_text);
		login_retry(h, true);
		return;
	}
	if (!l->home_loaded) {
		off = 0;
		while (relay_next(h->buf, h->len, &off, &r) == 1) {
			if (r.kind == RELAY_ERROR) {
				text_of(&r, text, sizeof(text));
				say("%s: %s", r.path, text);
			} else if (r.kind == RELAY_FILE &&
			    load_text(r.path, (const char *)r.data, r.len, true, l->uid, &j, msg, sizeof(msg)) == LOAD_FAILED) {
				say("%s: %s", r.path, msg);
			}
		}
		l->home_loaded = true;
	}
	l->tries = 0;
	start_agents(l->uid);
}

static void
helper_finish(struct helper *h)
{
	static struct relay_rec r;
	struct relay_user u;
	char msg[PIE_LC_MSG_MAX] = "", done_text[RELAY_TEXT_MAX + 1] = "";
	uint32_t err = 0;
	size_t off = 0;
	int found = 0, ret = 0;
	bool user = false;
	struct job *j;
	if (relay_check(h->buf, h->len, &err) != 0) {
		if (h->kind == HELP_LOGIN) {
			say("agents of %s: the file helper failed", h->name);
			login_retry(h, true);
		}
		retire_helper(h, EIO, "the file helper failed");
		return;
	}
	while (relay_next(h->buf, h->len, &off, &r) == 1) {
		if (r.kind == RELAY_DONE) {
			text_of(&r, done_text, sizeof(done_text));
		} else if (r.kind == RELAY_USER && !user) {
			user = relay_user(&r, &u) == 0;
		}
	}
	if (h->kind == HELP_LOGIN) {
		login_report(h, err, done_text);
		retire_helper(h, 0, NULL);
		return;
	}
	if (err != 0) {
		retire_helper(h, (int)err, done_text);
		return;
	}
	if (!user || u.uid != h->uid) {
		retire_helper(h, EIO, "a bad report from the file helper");
		return;
	}
	if (h->kind == HELP_UNLOAD && shutdown_how >= 0) {
		retire_helper(h, ESHUTDOWN, "the system is shutting down");
		return;
	}
	if (h->bound && !helper_session(h)) {
		retire_helper(h, ESRCH, "the user has logged out");
		return;
	}
	off = 0;
	while (found == 0 && relay_next(h->buf, h->len, &off, &r) == 1) {
		if (h->kind == HELP_LOAD && r.kind == RELAY_FILE) {
			found = load_text(r.path, (const char *)r.data, r.len, h->uid != 0, h->uid, &j, msg, sizeof(msg)) + 1;
			if (found == LOAD_OK + 1 && js_runs_at_load(&j->spec) && (rc_ran || j->agent)) {
				request_start(j);
			}
		} else if (h->kind == HELP_UNLOAD && r.kind == RELAY_PATH) {
			found = 1;
			for (j = jobs; j != NULL; j = j->next) {
				if (manages(j, h->uid) && !j->unload && strcmp(j->path, r.path) == 0) {
					if ((j->pid > 0 || j->kill_armed) && j->kill_polls >= KILL_POLLS) {
						ret = ETIMEDOUT;
						strlcpy(msg, OUTLIVED, sizeof(msg));
					} else if (j->pid > 0 || j->kill_armed) {
						j->unload_reply = h->reply;
						j->unload_reply_id = h->reply_id;
						h->reply = MACH_PORT_NULL;
					}
					unload_job(j);
					found = 2;
					break;
				}
			}
		}
	}
	if (h->kind == HELP_LOAD) {
		if (found == LOAD_DISABLED + 1) {
			ret = ECANCELED;
			strlcpy(msg, "disabled; load -w enables it", sizeof(msg));
		} else if (found == LOAD_FAILED + 1) {
			ret = strstr(msg, "is loaded already") != NULL ? EEXIST : EINVAL;
		} else if (found == 0) {
			ret = EIO;
			strlcpy(msg, "the file helper sent no file", sizeof(msg));
		}
	} else if (found < 2 && !h->write) {
		ret = found == 0 ? EIO : ESRCH;
		strlcpy(msg, found == 0 ? "the file helper sent no path" : "not loaded", sizeof(msg));
	}
	retire_helper(h, ret, msg);
}

static void
helper_ready(int fd)
{
	struct helper *h = helpers;
	while (h != NULL && (h->done || h->fd != fd)) {
		h = h->next;
	}
	if (h == NULL) {
		return;
	}
	if (h->len == h->cap) {
		size_t cap = h->cap * 2 < HELPER_BUF ? h->cap * 2 : HELPER_BUF;
		uint8_t *b = cap > h->cap ? realloc(h->buf, cap) : NULL;
		if (b == NULL) {
			if (h->kind == HELP_LOGIN) {
				say("agents of %s: too much data from the file helper", h->name);
				login_retry(h, true);
			}
			retire_helper(h, EFBIG, "too much data from the file helper");
			return;
		}
		h->buf = b;
		h->cap = cap;
	}
	size_t want = h->cap - h->len < HELPER_READ ? h->cap - h->len : HELPER_READ;
	ssize_t n = read(fd, h->buf + h->len, want);
	if (n < 0 && (errno == EAGAIN || errno == EINTR)) {
		return;
	}
	if (n > 0) {
		h->len += (size_t)n;
		if (h->kind == HELP_LOGIN && !h->user_seen) {
			login_early(h);
		}
		return;
	}
	close(h->fd);
	h->fd = -1;
	if (n < 0) {
		if (h->kind == HELP_LOGIN) {
			login_retry(h, true);
		}
		retire_helper(h, EIO, "cannot read the file helper");
		return;
	}
	helper_finish(h);
}

static void
helper_timed_out(uint64_t id)
{
	struct helper *h = helpers;
	while (h != NULL && (h->done || h->id != id)) {
		h = h->next;
	}
	if (h == NULL) {
		return;
	}
	if (h->kind == HELP_LOGIN) {
		say("agents of %s: the file helper took over %d s", h->name, HELPER_WAIT);
		login_retry(h, true);
	}
	retire_helper(h, ETIMEDOUT, "the file helper took too long");
}

static void
login(size_t slot)
{
	struct login *l = &logins[slot];
	l->pending = false;
	struct helper *h = start_helper(HELP_LOGIN, 0, l->name, NULL, false);
	if (h == NULL) {
		say("cannot read the agents of %s yet", l->name);
		l->pending = true;
		l->retry_at = now() + LOGIN_RETRY;
		need_tick();
		return;
	}
	h->slot = slot;
	h->gen = l->gen;
}

static void
logout(size_t slot)
{
	struct login *l = &logins[slot];
	struct helper *h = helpers;
	l->pending = false;
	while (h != NULL) {
		struct helper *next = h->next;
		if (!h->done && h->slot == slot && (h->kind == HELP_LOGIN || h->bound)) {
			retire_helper(h, ESRCH, "the user has logged out");
		}
		h = next;
	}
	if (!l->known) {
		return;
	}
	struct job *j = jobs;
	while (j != NULL) {
		struct job *next = j->next;
		if (j->agent && j->owner == l->uid && !j->unload) {
			unload_job(j);
		}
		j = next;
	}
}

static bool
has_agents(uid_t uid)
{
	for (const struct job *j = jobs; j != NULL; j = j->next) {
		if (j->agent && j->owner == uid) {
			return true;
		}
	}
	return false;
}

static void
settle_sessions(void)
{
	for (size_t i = 0; i < LOGINS_MAX; i++) {
		struct login *l = &logins[i];
		if (!l->used || l->active || (l->known && has_agents(l->uid))) {
			continue;
		}
		if (l->again) {
			logins_again(l);
			login(i);
		} else {
			l->used = false;
		}
	}
}

static bool
any_active(void)
{
	for (size_t i = 0; i < LOGINS_MAX; i++) {
		if (logins[i].used && logins[i].active) {
			return true;
		}
	}
	return false;
}

static bool
pid_alive(int32_t pid)
{
	return kill(pid, 0) == 0 || errno != ESRCH;
}

static void
utmpx_scan(void)
{
	static char names[LOGINS_MAX][LOGIN_NAME_SIZE];
	struct login_event ev[LOGINS_MAX * 2];
	struct stat st;
	size_t n = 0, len = 0;
	int rc = LOGINS_BAD;
	uint8_t *buf = NULL;
	int fd = open(_PATH_UTMPX, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	if (fd < 0) {
		rc = errno == ENOENT ? LOGINS_EMPTY : LOGINS_BAD;
	} else if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size <= UTX_MAX_BYTES &&
	    (buf = malloc(UTX_MAX_BYTES + 1)) != NULL) {
		bool eof = false, failed = false;
		while (!eof && !failed && len <= UTX_MAX_BYTES) {
			ssize_t r = read(fd, buf + len, UTX_MAX_BYTES + 1 - len);
			if (r < 0 && errno == EINTR) {
				continue;
			}
			if (r < 0) {
				failed = true;
			} else if (r == 0) {
				eof = true;
			} else {
				len += (size_t)r;
			}
		}
		if (eof) {
			rc = logins_utmpx(buf, len, names, &n, LOGINS_MAX, pid_alive);
		}
	}
	free(buf);
	if (fd >= 0) {
		close(fd);
	}
	if (rc == LOGINS_EMPTY) {
		n = 0;
	}
	if (rc != LOGINS_OK && !(rc == LOGINS_EMPTY && !any_active())) {
		if (!utmpx_failed) {
			say("cannot read all of %s; the logins stay as they were", _PATH_UTMPX);
		}
		utmpx_failed = true;
		set_timer(TIMER_UTMPX, UTMPX_RETRY);
		return;
	}
	utmpx_failed = false;
	size_t k = logins_apply(logins, LOGINS_MAX, names, n, ev, sizeof(ev) / sizeof(ev[0]));
	for (size_t i = 0; i < k; i++) {
		if (ev[i].kind == LOGIN_START) {
			login(ev[i].slot);
		} else {
			logout(ev[i].slot);
		}
	}
}

static void
utmpx_watch(void)
{
	if (utmpx_fd >= 0) {
		close(utmpx_fd);
		utmpx_fd = -1;
	}
	int fd = open(_PATH_UTMPX, O_EVTONLY | O_CLOEXEC);
	utmpx_dir = fd < 0;
	if (fd < 0) {
		fd = open(VAR_RUN, O_EVTONLY | O_DIRECTORY | O_CLOEXEC);
	}
	if (fd >= 0) {
		struct kevent ev;
		EV_SET(&ev, (uintptr_t)fd, EVFILT_VNODE, EV_ADD | EV_CLEAR,
		    NOTE_WRITE | NOTE_EXTEND | NOTE_DELETE | NOTE_RENAME | NOTE_REVOKE, 0, &tag_utmpx);
		if (kevent(kq, &ev, 1, NULL, 0, NULL) != 0) {
			close(fd);
			fd = -1;
		}
	}
	if (fd < 0) {
		say("cannot watch %s: %s; trying again in %d s", _PATH_UTMPX, strerror(errno), UTMPX_RETRY);
		set_timer(TIMER_UTMPX, UTMPX_RETRY);
	}
	utmpx_fd = fd;
	utmpx_scan();
}

kern_return_t
jobs_check_in(struct service *s, pid_t pid)
{
	struct jobport *jp = s->job;
	struct job *j = jp->job;
	mach_port_t self = mach_task_self(), previous = MACH_PORT_NULL;
	if (j->pid <= 0 || pid != j->pid || !jp->held) {
		return BOOTSTRAP_NOT_PRIVILEGED;
	}
	if (jp->watched) {
		add_event(jp->port, EVFILT_MACHPORT, EV_DELETE, 0, 0, &tag_port);
		jp->watched = false;
	}
	kern_return_t kr = mach_port_request_notification(self, jp->port, MACH_NOTIFY_PORT_DESTROYED, 0, job_notify,
	    MACH_MSG_TYPE_MAKE_SEND_ONCE, &previous);
	if (kr != KERN_SUCCESS) {
		say("%s: cannot hand over %s: %s", j->spec.label, s->name, mach_error_string(kr));
		return BOOTSTRAP_NO_MEMORY;
	}
	if (MACH_PORT_VALID(previous)) {
		mach_port_deallocate(self, previous);
	}
	jp->held = false;
	return KERN_SUCCESS;
}

static void
port_returned(mach_port_t port)
{
	struct jobport *jp = find_port(port);
	if (jp != NULL) {
		jp->held = true;
		jp->svc->recv = port;
		struct job *j = jp->job;
		if (j->want_start && ports_home(j)) {
			j->want_start = false;
			request_start(j);
		}
		arm_ports(j);
		return;
	}
	struct service *s = find_service_port(port);
	if (s != NULL && s->job == NULL && !MACH_PORT_VALID(s->recv) && host_port_id(s->name) != 0) {
		s->recv = port;
		return;
	}
	mach_port_mod_refs(mach_task_self(), port, MACH_PORT_RIGHT_RECEIVE, -1);
}

static void
drop_large(mach_port_t port, mach_msg_size_t size)
{
	size += MAX_TRAILER_SIZE;
	mach_msg_header_t *big = malloc(size);
	if (big == NULL) {
		return;
	}
	if (mach_msg(big, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, size, port, 0, MACH_PORT_NULL) == KERN_SUCCESS) {
		mach_msg_destroy(big);
	}
	free(big);
}

static void
notify_drain(void)
{
	for (int i = 0; i < DRAIN_MAX * 4; i++) {
		union {
			mach_msg_header_t head;
			mach_port_destroyed_notification_t pd;
			uint8_t buf[sizeof(mach_port_destroyed_notification_t) + MAX_TRAILER_SIZE];
		} in;
		kern_return_t kr = mach_msg(&in.head, MACH_RCV_MSG | MACH_RCV_TIMEOUT | MACH_RCV_LARGE, 0, sizeof(in),
		    job_notify, 0, MACH_PORT_NULL);
		if (kr == MACH_RCV_TOO_LARGE) {
			drop_large(job_notify, in.head.msgh_size);
			continue;
		}
		if (kr != KERN_SUCCESS) {
			return;
		}
		if (in.head.msgh_id != MACH_NOTIFY_PORT_DESTROYED || !(in.head.msgh_bits & MACH_MSGH_BITS_COMPLEX) ||
		    in.head.msgh_size < offsetof(mach_port_destroyed_notification_t, trailer) ||
		    in.pd.not_body.msgh_descriptor_count != 1 || in.pd.not_port.type != MACH_MSG_PORT_DESCRIPTOR ||
		    in.pd.not_port.disposition != MACH_MSG_TYPE_PORT_RECEIVE || !MACH_PORT_VALID(in.pd.not_port.name)) {
			mach_msg_destroy(&in.head);
			continue;
		}
		port_returned(in.pd.not_port.name);
	}
}

static void
port_message(mach_port_t port)
{
	struct jobport *jp = find_port(port);
	if (jp == NULL || !jp->watched) {
		if (jp == NULL) {
			add_event(port, EVFILT_MACHPORT, EV_DELETE, 0, 0, &tag_port);
		}
		return;
	}
	request_start(jp->job);
	arm_ports(jp->job);
}

static struct job *
caller_job(const char *label, uid_t euid)
{
	if (euid != 0) {
		return find_job(label, true, euid);
	}
	struct job *j = find_job(label, false, 0);
	return j != NULL ? j : find_job(label, true, 0);
}

static int
lc_files(mach_msg_id_t id, const char *arg, uid_t euid, bool write, mach_port_t reply, char *msg, size_t msglen)
{
	size_t slot = LOGINS_MAX;
	if (shutdown_how >= 0) {
		return ESHUTDOWN;
	}
	if (id == PIE_LC_LOAD && euid != 0) {
		for (size_t i = 0; i < LOGINS_MAX && slot == LOGINS_MAX; i++) {
			if (logins[i].used && logins[i].active && logins[i].known && logins[i].uid == euid) {
				slot = i;
			}
		}
		if (slot == LOGINS_MAX) {
			snprintf(msg, msglen, "agents load only for a logged-in user");
			return ESRCH;
		}
	}
	if (count_helpers(true, false, 0) >= MAX_HELPERS || count_helpers(true, true, euid) >= MAX_USER_HELPERS ||
	    count_helpers(false, false, 0) >= MAX_CHILD_HELPERS) {
		snprintf(msg, msglen, "too many requests at once");
		return EBUSY;
	}
	struct helper *h = start_helper(id == PIE_LC_LOAD ? HELP_LOAD : HELP_UNLOAD, euid, NULL, arg, write);
	if (h == NULL) {
		return EAGAIN;
	}
	if (slot < LOGINS_MAX) {
		h->bound = true;
		h->slot = slot;
		h->gen = logins[slot].gen;
	} else {
		h->slot = LOGINS_MAX;
	}
	h->reply = reply;
	h->reply_id = id;
	return 0;
}

static void
lc_list(uint32_t index, uid_t euid, pie_lc_reply_t *rep)
{
	uint32_t k = 0;
	for (const struct job *j = jobs; j != NULL; j = j->next) {
		if (!manages(j, euid)) {
			continue;
		}
		if (k >= index && rep->count < PIE_LC_LIST_MAX) {
			pie_lc_entry_t *e = &rep->entry[rep->count++];
			e->pid = j->pid;
			e->flags = 0;
			if (j->exited && WIFSIGNALED(j->status)) {
				e->status = WTERMSIG(j->status);
				e->flags |= PIE_LC_SIGNALED;
			} else if (j->exited) {
				e->status = WEXITSTATUS(j->status);
				e->flags |= PIE_LC_EXITED;
			}
			if (j->start_pending || j->want_start) {
				e->flags |= PIE_LC_WAITING;
			}
			strlcpy(e->label, j->spec.label, sizeof(e->label));
		}
		k++;
	}
	rep->total = k;
}

static void
control_handle(pie_lc_request_buffer_t *in)
{
	pie_lc_request_t *req = &in->req;
	pie_lc_reply_t rep;
	mach_msg_id_t id = req->head.msgh_id;
	if (req->head.msgh_size != sizeof(*req) || (req->head.msgh_bits & MACH_MSGH_BITS_COMPLEX) ||
	    MACH_MSGH_BITS_REMOTE(req->head.msgh_bits) != MACH_MSG_TYPE_PORT_SEND_ONCE ||
	    id < PIE_LC_LIST || id > PIE_LC_STOP) {
		mach_msg_destroy(&req->head);
		return;
	}
	mach_msg_audit_trailer_t *trailer =
	    (mach_msg_audit_trailer_t *)((uint8_t *)req + round_msg(req->head.msgh_size));
	uid_t euid;
	pid_t pid;
	audit_token_to_au32(trailer->msgh_audit, NULL, &euid, NULL, NULL, NULL, &pid, NULL, NULL);
	req->arg[sizeof(req->arg) - 1] = '\0';
	bool write = (req->flags & PIE_LC_WRITE) != 0;

	memset(&rep, 0, sizeof(rep));
	rep.head.msgh_bits = MACH_MSGH_BITS_SET(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0, 0, 0);
	rep.head.msgh_remote_port = req->head.msgh_remote_port;
	rep.head.msgh_size = sizeof(rep);
	rep.head.msgh_id = id + PIE_LC_REPLY;

	struct job *j;
	switch (id) {
	case PIE_LC_LIST:
		lc_list(req->index, euid, &rep);
		break;
	case PIE_LC_LOAD:
	case PIE_LC_UNLOAD:
		rep.ret = lc_files(id, req->arg, euid, write, req->head.msgh_remote_port, rep.msg, sizeof(rep.msg));
		if (rep.ret == 0) {
			return;
		}
		break;
	default:
		if ((j = caller_job(req->arg, euid)) == NULL || j->unload) {
			rep.ret = ESRCH;
			snprintf(rep.msg, sizeof(rep.msg), "no job %.100s", req->arg);
		} else if (id == PIE_LC_STOP) {
			stop_job(j);
		} else if (shutdown_how >= 0) {
			rep.ret = ESHUTDOWN;
		} else if (j->pid == 0) {
			request_start(j);
			if (j->kill_armed) {
				snprintf(rep.msg, sizeof(rep.msg), "still stopping");
			} else if (j->start_pending) {
				snprintf(rep.msg, sizeof(rep.msg), "starts after its ThrottleInterval");
			} else if (j->want_start) {
				snprintf(rep.msg, sizeof(rep.msg), "waiting for its ports to come back");
			}
		}
		break;
	}
	if (rep.ret != 0 && rep.msg[0] == '\0') {
		snprintf(rep.msg, sizeof(rep.msg), "%s", strerror(rep.ret));
	}
	if (mach_msg(&rep.head, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof(rep), 0, MACH_PORT_NULL, 0,
	    MACH_PORT_NULL) != KERN_SUCCESS) {
		mach_msg_destroy(&rep.head);
	}
}

static void
control_drain(void)
{
	for (int i = 0; i < DRAIN_MAX; i++) {
		static pie_lc_request_buffer_t in;
		kern_return_t kr = mach_msg(&in.req.head,
		    MACH_RCV_MSG | MACH_RCV_TIMEOUT | MACH_RCV_LARGE |
		    MACH_RCV_TRAILER_TYPE(MACH_MSG_TRAILER_FORMAT_0) |
		    MACH_RCV_TRAILER_ELEMENTS(MACH_RCV_TRAILER_AUDIT),
		    0, sizeof(in), control_port, 0, MACH_PORT_NULL);
		if (kr == MACH_RCV_TOO_LARGE) {
			drop_large(control_port, in.req.head.msgh_size);
			continue;
		}
		if (kr != KERN_SUCCESS) {
			return;
		}
		control_handle(&in);
	}
}

static void
pipe_ready(int fd)
{
	struct job *j = jobs;
	while (j != NULL && j->pipe != fd) {
		j = j->next;
	}
	if (j == NULL) {
		return;
	}
	int r[2];
	ssize_t n = read(fd, r, sizeof(r));
	if (n < 0 && errno == EAGAIN) {
		return;
	}
	if (n == (ssize_t)sizeof(r) && r[1] != 0) {
		say("%s: cannot %s: %s", j->spec.label, step_name(r[0]), strerror(r[1]));
	} else if (n == (ssize_t)sizeof(r)) {
		say("%s: cannot %s", j->spec.label, step_name(r[0]));
	}
	close(fd);
	j->pipe = -1;
}

static void
tick(void)
{
	int64_t t = now();
	bool more = false;
	struct job *j = jobs;
	while (j != NULL) {
		struct job *next = j->next;
		if (j->start_pending && j->start_lost) {
			if (t >= j->start_at) {
				j->start_pending = false;
				j->start_lost = false;
				start_job(j);
				arm_ports(j);
			} else {
				more = true;
			}
		} else if (j->kill_armed && j->kill_lost) {
			if (uptime() >= j->kill_at) {
				j->kill_lost = false;
				kill_due(j);
			} else {
				more = true;
			}
		}
		j = next;
	}
	for (size_t i = 0; i < LOGINS_MAX; i++) {
		struct login *l = &logins[i];
		if (l->used && l->active && l->pending) {
			if (t >= l->retry_at) {
				login(i);
			} else {
				more = true;
			}
		}
	}
	if (more) {
		need_tick();
	}
}

static int
stop_limit(const struct job *j)
{
	return js_exit_wait(j->spec.exit_timeout, j->agent, true);
}

static bool
stop_waiting(const struct job *j, int64_t at)
{
	bool key = j->spec.exit_timeout > 0;
	return js_exit_waiting(j->pid > 0, key && group_alive(j->pgid), key, stop_limit(j),
	    j->termed ? at - j->term_at : 0);
}

struct names {
	char text[JOB_NAME_SIZE + 20];
	int more;
};

static void
add_name(struct names *n, const struct job *j, int64_t at)
{
	char buf[JOB_NAME_SIZE], after[16] = "";
	const char *name = job_name(j, buf, sizeof(buf));
	size_t used = strlen(n->text);
	if (at > 0) {
		snprintf(after, sizeof(after), " after %d s", (int)((at - j->term_at) / 1000 % 100000));
	}
	if (used + strlen(name) + strlen(after) + 3 <= sizeof(n->text)) {
		snprintf(n->text + used, sizeof(n->text) - used, "%s%s%s", used != 0 ? ", " : "", name, after);
	} else {
		n->more++;
	}
}

static void
say_names(const struct names *n, int64_t wait)
{
	char more[32] = "";
	if (n->text[0] == '\0') {
		return;
	}
	if (n->more > 0) {
		snprintf(more, sizeof(more), " and %d more", n->more);
	}
	if (wait > 0) {
		say("waiting %lld s at most for %s%s", (long long)wait, n->text, more);
	} else {
		say("still running: %s%s", n->text, more);
	}
}

static void
stop_report(bool last)
{
	struct names over = { "", 0 }, left = { "", 0 };
	int64_t at = uptime(), before = stop_told, most = 0;
	if (!stop_wait || (!last && at - before < 1000)) {
		return;
	}
	stop_told = at;
	for (const struct job *j = jobs; j != NULL; j = j->next) {
		if (!stop_waiting(j, before)) {
			continue;
		}
		if (!stop_waiting(j, at)) {
			add_name(&over, j, at);
			continue;
		}
		int64_t rest = stop_limit(j) * 1000 - (at - j->term_at);
		most = rest > most ? rest : most;
		add_name(&left, j, 0);
	}
	say_names(&over, 0);
	if (before - stop_began < JS_EXIT_SHUTDOWN * 1000 && at - stop_began >= JS_EXIT_SHUTDOWN * 1000) {
		say_names(&left, (most + 999) / 1000);
	}
}

static void
timer_fired(uintptr_t ident)
{
	if (ident == TIMER_UTMPX) {
		if (utmpx_fd < 0) {
			utmpx_watch();
		} else {
			utmpx_scan();
		}
		return;
	}
	if (ident == TIMER_TICK) {
		tick_armed = false;
		tick();
		return;
	}
	if (ident >= TIMER_HELPER_BASE) {
		helper_timed_out((uint64_t)(ident - TIMER_HELPER_BASE));
		return;
	}
	if (ident < TIMER_JOB_BASE) {
		return;
	}
	struct job *j = find_job_id((uint32_t)((ident - TIMER_JOB_BASE) / 2));
	if (j == NULL) {
		return;
	}
	if ((ident - TIMER_JOB_BASE) % 2 == JOB_TIMER_START) {
		if (j->start_pending) {
			j->start_pending = false;
			start_job(j);
			arm_ports(j);
		}
	} else if (j->kill_armed) {
		kill_due(j);
	}
}

void
jobs_event(const struct kevent *ev)
{
	if (ev->udata == &tag_notify) {
		notify_drain();
	} else if (ev->udata == &tag_control) {
		control_drain();
	} else if (ev->udata == &tag_port) {
		port_message((mach_port_t)ev->ident);
	} else if (ev->udata == &tag_timer) {
		timer_fired(ev->ident);
	} else if (ev->udata == &tag_pipe) {
		pipe_ready((int)ev->ident);
	} else if (ev->udata == &tag_helper) {
		helper_ready((int)ev->ident);
	} else if (ev->udata == &tag_utmpx && (int)ev->ident == utmpx_fd) {
		if (utmpx_dir || (ev->fflags & (NOTE_DELETE | NOTE_RENAME | NOTE_REVOKE))) {
			utmpx_watch();
		} else {
			utmpx_scan();
		}
	}
	settle_sessions();
}

void
jobs_logins_changed(void)
{
	if (rc_ran) {
		utmpx_scan();
		settle_sessions();
	}
}

bool
jobs_reaped(pid_t pid, int status)
{
	for (struct helper *h = helpers; h != NULL; h = h->next) {
		if (h->pid == pid) {
			h->pid = 0;
			if (h->done) {
				retire_helper(h, 0, NULL);
			}
			return true;
		}
	}
	for (struct job *j = jobs; j != NULL; j = j->next) {
		if (j->pid == pid) {
			job_exited(j, status);
			settle_sessions();
			return true;
		}
	}
	check_groups();
	settle_sessions();
	return false;
}

int
jobs_timeout(void)
{
	int64_t at = uptime(), next = stop_wait ? stop_told + 1000 : INT64_MAX;
	bool lost = false;
	for (const struct job *j = jobs; j != NULL; j = j->next) {
		int64_t end = stop_wait && stop_waiting(j, at) ? j->term_at + stop_limit(j) * 1000 : INT64_MAX;
		if (j->kill_armed && j->kill_lost && j->kill_at < end) {
			end = j->kill_at;
		}
		next = end < next ? end : next;
		lost = lost || (j->start_pending && j->start_lost);
	}
	for (size_t i = 0; i < LOGINS_MAX && !lost; i++) {
		lost = logins[i].used && logins[i].active && logins[i].pending;
	}
	if (lost && !tick_armed && at + 1000 < next) {
		next = at + 1000;
	}
	return next == INT64_MAX ? -1 : next <= at ? 1 : next - at < 3600000 ? (int)(next - at) : 3600000;
}

void
jobs_poll(void)
{
	tick();
	settle_sessions();
	stop_report(false);
}

void
jobs_init(void)
{
	mach_port_t self = mach_task_self();
	if (mach_port_allocate(self, MACH_PORT_RIGHT_RECEIVE, &job_notify) == KERN_SUCCESS) {
		add_event(job_notify, EVFILT_MACHPORT, EV_ADD, 0, 0, &tag_notify);
	} else {
		say("cannot make the job notification port");
		job_notify = MACH_PORT_NULL;
	}
	struct service *s = NULL;
	if (mach_port_allocate(self, MACH_PORT_RIGHT_RECEIVE, &control_port) != KERN_SUCCESS ||
	    mach_port_insert_right(self, control_port, control_port, MACH_MSG_TYPE_MAKE_SEND) != KERN_SUCCESS ||
	    find_service(PIE_LC_SERVICE) != NULL || (s = new_service(PIE_LC_SERVICE)) == NULL) {
		say("cannot check in %s", PIE_LC_SERVICE);
	} else {
		s->send = control_port;
		s->recv = MACH_PORT_NULL;
		s->fixed = true;
		add_event(control_port, EVFILT_MACHPORT, EV_ADD, 0, 0, &tag_control);
	}
	load_daemons();
}

void
jobs_rc_done(void)
{
	if (rc_ran) {
		return;
	}
	rc_ran = true;
	load_daemons();
	for (struct job *j = jobs; j != NULL; j = j->next) {
		if (!j->agent && !j->ran && js_runs_at_load(&j->spec)) {
			request_start(j);
		}
	}
	utmpx_watch();
	settle_sessions();
}

int
jobs_stop_all(void)
{
	struct names over = { "", 0 };
	int64_t at = uptime();
	int n = 0;
	for (struct helper *h = helpers, *next; h != NULL; h = next) {
		next = h->next;
		if (h->kind != HELP_LOGIN && !h->done) {
			retire_helper(h, ESHUTDOWN, "the system is shutting down");
		}
	}
	for (struct job *j = jobs; j != NULL; j = j->next) {
		if (MACH_PORT_VALID(j->unload_reply)) {
			send_reply(j->unload_reply, j->unload_reply_id, ESHUTDOWN, "the system is shutting down");
			j->unload_reply = MACH_PORT_NULL;
		}
		stop_job(j);
		if (stop_waiting(j, at)) {
			n++;
		} else if ((j->pid > 0 || group_alive(j->pgid)) && at - j->term_at >= stop_limit(j) * 1000) {
			add_name(&over, j, at);
		}
	}
	say_names(&over, 0);
	stop_began = stop_told = at;
	stop_wait = n > 0;
	return n;
}

bool
jobs_stopping(void)
{
	if (!stop_wait) {
		return false;
	}
	for (const struct job *j = jobs; j != NULL; j = j->next) {
		if (stop_waiting(j, uptime())) {
			return true;
		}
	}
	stop_report(true);
	stop_wait = false;
	return false;
}
