/*
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The Blueberry Pie OS Authors
 *
 * test.c: host tests for the plist reader and the job rules.
 *
 *   make -f tests/Makefile check
 *
 * Each check prints what it compared. The exit status is 1 if any failed.
 */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif

#include "fetch.h"
#include "jobspec.h"
#include "logins.h"
#include "plist.h"
#include "relay.h"

static int checks, failures;
static const char *fixtures = "tests/fixtures";

static void
result(bool ok, const char *what, const char *got, const char *want)
{
	checks++;
	if (!ok) {
		failures++;
	}
	printf("%s %s: got %s, want %s\n", ok ? "ok  " : "FAIL", what, got, want);
}

static void
check_str(const char *what, const char *got, const char *want)
{
	char g[200], w[200];
	snprintf(g, sizeof(g), got != NULL ? "\"%s\"" : "%s", got != NULL ? got : "NULL");
	snprintf(w, sizeof(w), want != NULL ? "\"%s\"" : "%s", want != NULL ? want : "NULL");
	result(got != NULL && want != NULL ? strcmp(got, want) == 0 : got == want, what, g, w);
}

static void
check_int(const char *what, long long got, long long want)
{
	char g[32], w[32];
	snprintf(g, sizeof(g), "%lld", got);
	snprintf(w, sizeof(w), "%lld", want);
	result(got == want, what, g, w);
}

static void
check_bool(const char *what, bool got, bool want)
{
	result(got == want, what, got ? "true" : "false", want ? "true" : "false");
}

static struct pl_node *
parse(const char *text, struct pl_error *err)
{
	return pl_parse(text, strlen(text), err);
}

static void
rejects(const char *what, const char *text, const char *msg)
{
	struct pl_error err;
	struct pl_node *n = parse(text, &err);
	char got[160];
	if (n != NULL) {
		snprintf(got, sizeof(got), "accepted");
	} else {
		snprintf(got, sizeof(got), "rejected: %s", err.msg);
	}
	char want[160];
	snprintf(want, sizeof(want), "rejected: %s", msg);
	result(n == NULL && strcmp(err.msg, msg) == 0, what, got, want);
	pl_free(n);
}

static void
string_value(const char *what, const char *text, const char *want)
{
	struct pl_error err;
	struct pl_node *n = parse(text, &err);
	check_str(what, n != NULL && n->type == PL_STRING ? n->str : n == NULL ? err.msg : "(not a string)", want);
	pl_free(n);
}

static char *
read_file(const char *name, size_t *len)
{
	char path[512];
	snprintf(path, sizeof(path), "%s/%s", fixtures, name);
	FILE *f = fopen(path, "rb");
	if (f == NULL) {
		perror(path);
		exit(2);
	}
	char *buf = malloc(PL_MAX_SIZE + 1);
	*len = fread(buf, 1, PL_MAX_SIZE + 1, f);
	fclose(f);
	buf[*len < PL_MAX_SIZE ? *len : PL_MAX_SIZE] = '\0';
	return buf;
}

static int
job_text(const char *text, struct jobspec *js, char *err, size_t errlen)
{
	struct pl_error perr;
	struct pl_node *n = parse(text, &perr);
	if (n == NULL) {
		snprintf(err, errlen, "plist: %s", perr.msg);
		memset(js, 0, sizeof(*js));
		return -1;
	}
	int r = js_parse(n, js, err, errlen);
	pl_free(n);
	return r;
}

static int
job_file(const char *name, struct jobspec *js)
{
	size_t len;
	char *buf = read_file(name, &len);
	struct pl_error perr;
	struct pl_node *n = pl_parse(buf, len, &perr);
	char err[128] = "";
	int r = -1;
	if (n == NULL) {
		printf("     %s: line %u: %s\n", name, perr.line, perr.msg);
	} else if ((r = js_parse(n, js, err, sizeof(err))) != 0) {
		printf("     %s: %s\n", name, err);
	}
	pl_free(n);
	free(buf);
	return r;
}

static void
job_rejects(const char *what, const char *body, const char *msg)
{
	char text[2048], err[128] = "", got[160], want[160];
	struct jobspec js;
	snprintf(text, sizeof(text), "<plist version=\"1.0\"><dict>%s</dict></plist>", body);
	int r = job_text(text, &js, err, sizeof(err));
	snprintf(got, sizeof(got), r == 0 ? "accepted" : "rejected: %s", err);
	snprintf(want, sizeof(want), "rejected: %s", msg);
	result(r != 0 && strcmp(err, msg) == 0, what, got, want);
	if (r == 0) {
		js_free(&js);
	}
}

#define PROG "<key>Label</key><string>t</string><key>Program</key><string>/bin/true</string>"

static void
test_entities(void)
{
	string_value("named entities", "<string>&lt;&gt;&amp;&quot;&apos;</string>", "<>&\"'");
	string_value("decimal and hex references", "<string>&#65;&#x42;</string>", "AB");
	rejects("hex reference with a capital X", "<string>&#X43;</string>", "bad character reference");
	string_value("two-byte reference", "<string>caf&#233;</string>", "caf\xc3\xa9");
	string_value("four-byte reference", "<string>&#x1F370;</string>", "\xf0\x9f\x8d\xb0");
	string_value("CDATA keeps markup", "<string><![CDATA[a<b>&amp;]]></string>", "a<b>&amp;");
	rejects("unknown entity", "<string>&nbsp;</string>", "unknown entity");
	rejects("reference to NUL", "<string>&#0;</string>", "bad character reference");
	rejects("reference to a surrogate", "<string>&#xD800;</string>", "bad character reference");
	rejects("reference past U+10FFFF", "<string>&#x110000;</string>", "bad character reference");
	rejects("unterminated entity", "<string>a &amp b</string>", "bad entity");
	rejects("empty hex reference", "<string>&#x;</string>", "bad character reference");
}

static void
test_comments(void)
{
	string_value("comment before the root", "<?xml version=\"1.0\"?><!-- a --><string>x</string><!-- b -->", "x");
	string_value("comment inside a string", "<string>a<!-- x -->b</string>", "ab");
	struct pl_error err;
	struct pl_node *n = parse("<dict><!-- c --><key>A</key><!-- c --><integer>1</integer><!-- c --></dict>", &err);
	const struct pl_node *a = pl_get(n, "A");
	check_int("comment between a key and its value", a != NULL ? a->integer : -1, 1);
	pl_free(n);
	rejects("unterminated comment", "<string>x</string><!-- never closed", "unterminated comment");
	rejects("text between dict items", "<dict>text<key>A</key><true/></dict>", "text where an element belongs");
}

static void
test_nesting(void)
{
	char deep[1024] = "";
	for (int i = 0; i < 32; i++) {
		strcat(deep, "<array>");
	}
	for (int i = 0; i < 32; i++) {
		strcat(deep, "</array>");
	}
	struct pl_error err;
	struct pl_node *n = parse(deep, &err);
	check_bool("32 nested arrays are read", n != NULL, true);
	pl_free(n);
	strcpy(deep, "<plist>");
	for (int i = 0; i < 33; i++) {
		strcat(deep, i % 2 ? "<array>" : "<dict><key>k</key>");
	}
	strcat(deep, "<true/>");
	for (int i = 32; i >= 0; i--) {
		strcat(deep, i % 2 ? "</array>" : "</dict>");
	}
	strcat(deep, "</plist>");
	rejects("33 nested dicts and arrays", deep, "nesting deeper than 32");
	char wide[64 * 1024] = "<array>";
	for (int i = 0; i < 4097; i++) {
		strcat(wide, "<true/>");
	}
	strcat(wide, "</array>");
	rejects("4097 items in one array", wide, "too many items in <array>");
	static char keys[64 * 1024];
	strcpy(keys, "<dict>");
	for (int i = 0; i < 512; i++) {
		char item[48];
		snprintf(item, sizeof(item), "<key>k%d</key><true/>", i);
		strcat(keys, item);
	}
	struct pl_error kerr;
	char *end = keys + strlen(keys);
	strcpy(end, "</dict>");
	struct pl_node *kn = parse(keys, &kerr);
	check_int("512 keys in one dict, the limit", kn != NULL ? (long long)kn->count : -1, 512);
	pl_free(kn);
	strcpy(end, "<key>k512</key><true/></dict>");
	rejects("513 keys in one dict", keys, "too many items in <dict>");
}

static void
test_doctype(void)
{
	string_value("DOCTYPE without an internal subset",
	    "<!DOCTYPE plist PUBLIC \"-//PIE//DTD PLIST 1.0//EN\" \"x[1].dtd\"><plist><string>ok</string></plist>", "ok");
	rejects("DOCTYPE with an internal subset",
	    "<!DOCTYPE plist [<!ENTITY a \"aaaa\"><!ENTITY b \"&a;&a;\">]><plist><string>&b;</string></plist>",
	    "DOCTYPE with an internal subset");
	rejects("two DOCTYPEs", "<!DOCTYPE plist><!DOCTYPE plist><string/>", "second DOCTYPE");
	rejects("DOCTYPE after the root", "<string/><!DOCTYPE plist>", "content after the plist");
	rejects("ENTITY declaration outside a DOCTYPE", "<!ENTITY a \"b\"><string/>", "bad element");
}

static void
test_size(void)
{
	size_t len = PL_MAX_SIZE;
	char *buf = malloc(len + 2);
	memcpy(buf, "<string>", 8);
	memset(buf + 8, 'a', len - 8 - 9);
	memcpy(buf + len - 9, "</string>", 9);
	struct pl_error err;
	struct pl_node *n = pl_parse(buf, len, &err);
	check_int("a file of exactly 256 KiB: string length", n != NULL ? (long long)strlen(n->str) : -1,
	          (long long)(len - 17));
	pl_free(n);
	memcpy(buf + len - 9, "a</string>", 10);
	n = pl_parse(buf, len + 1, &err);
	check_str("a file of 256 KiB and one byte", n == NULL ? err.msg : "accepted", "larger than 256 KiB");
	pl_free(n);
	free(buf);
}

static void
test_syntax(void)
{
	struct pl_error err;
	struct pl_node *n = parse("<array><integer> 42 </integer><integer>-5</integer><integer>0x10</integer>"
	                          "<integer>-9223372036854775808</integer><string/><dict/><array/></array>", &err);
	const struct pl_node *c = n != NULL ? n->first : NULL;
	check_int("integer with spaces", c != NULL ? c->integer : 0, 42);
	check_int("negative integer", c != NULL && c->next ? c->next->integer : 0, -5);
	check_int("hex integer", c != NULL && c->next && c->next->next ? c->next->next->integer : 0, 16);
	check_bool("smallest integer", c != NULL && c->next->next->next->integer == -9223372036854775807LL - 1, true);
	check_int("empty-element forms", n != NULL ? (long long)n->count : 0, 7);
	pl_free(n);
	rejects("integer overflow", "<integer>9223372036854775808</integer>", "integer out of range");
	rejects("integer with letters", "<integer>12ab</integer>", "bad integer");
	rejects("unknown element", "<dict><key>A</key><foo/></dict>", "unknown element <foo>");
	rejects("mismatched closing element", "<array><true/></dict>", "expected </array>");
	rejects("content after the plist", "<plist><true/></plist><true/>", "content after the plist");
	rejects("key without a value", "<dict><key>A</key></dict>", "key without a value");
	rejects("value without a key", "<dict><true/></dict>", "expected <key>, not <true>");
	rejects("control character", "<string>a\x01</string>", "control character in the file");
	rejects("bad UTF-8", "<string>\xc3\x28</string>", "bad UTF-8");
	rejects("overlong UTF-8", "<string>\xe0\x80\xaf</string>", "bad UTF-8");
	rejects("text in <true>", "<true>yes</true>", "text in <true>");
	rejects("empty plist", "<plist></plist>", "empty <plist>");
	rejects("unterminated string", "<string>abc", "unterminated <string>");
	rejects("element inside a string", "<string>a<b/></string>", "expected </string>");
	rejects("bad attribute", "<plist version=1.0><true/></plist>", "bad attribute in <plist>");
	n = parse("<data>AAEC</data>", &err);
	check_str("data is kept as another type", n != NULL ? pl_type_name(n->type) : err.msg, "data, a date or a real");
	pl_free(n);
	n = parse("\xef\xbb\xbf<string>bom</string>", &err);
	check_str("byte order mark", n != NULL ? n->str : err.msg, "bom");
	pl_free(n);
	n = parse("<dict>\n<key>A</key>\n<true/>\n<key>B</key>\n<foo/>\n</dict>", &err);
	check_int("error line number", n == NULL ? err.line : 0, 5);
	pl_free(n);
}

static void
test_duplicates(void)
{
	rejects("duplicate key", "<dict><key>Label</key><string>a</string><key>Label</key><string>b</string></dict>",
	        "duplicate key Label");
	rejects("duplicate key in a nested dict",
	        "<dict><key>E</key><dict><key>A</key><string>1</string><key>A</key><string>2</string></dict></dict>",
	        "duplicate key A");
	struct pl_error err;
	struct pl_node *n = parse("<dict><key>A</key><dict><key>A</key><true/></dict></dict>", &err);
	check_bool("the same key in different dicts", n != NULL, true);
	pl_free(n);
}

static void
test_types(void)
{
	job_rejects("Label as an integer", "<key>Label</key><integer>1</integer>", "Label is an integer, not a string");
	job_rejects("ProgramArguments as a string", "<key>Label</key><string>t</string>"
	            "<key>ProgramArguments</key><string>/bin/true</string>", "ProgramArguments is a string, not an array");
	job_rejects("ProgramArguments holding an integer", "<key>Label</key><string>t</string>"
	            "<key>ProgramArguments</key><array><string>/bin/x</string><integer>1</integer></array>",
	            "ProgramArguments holds an integer, not a string");
	job_rejects("RunAtLoad as a string", PROG "<key>RunAtLoad</key><string>true</string>",
	            "RunAtLoad is a string, not a boolean");
	job_rejects("Disabled as an integer", PROG "<key>Disabled</key><integer>1</integer>",
	            "Disabled is an integer, not a boolean");
	job_rejects("KeepAlive as an integer", PROG "<key>KeepAlive</key><integer>1</integer>",
	            "KeepAlive is an integer, not a boolean or dict");
	job_rejects("SuccessfulExit as a string", PROG "<key>KeepAlive</key><dict><key>SuccessfulExit</key>"
	            "<string>no</string></dict>", "KeepAlive.SuccessfulExit is a string, not a boolean");
	job_rejects("ThrottleInterval as a string", PROG "<key>ThrottleInterval</key><string>5</string>",
	            "ThrottleInterval is a string, not an integer");
	job_rejects("UserName as a boolean", PROG "<key>UserName</key><true/>", "UserName is a boolean, not a string");
	job_rejects("MachServices as an array", PROG "<key>MachServices</key><array><string>a</string></array>",
	            "MachServices is an array, not a dict");
	job_rejects("MachServices value as a string", PROG "<key>MachServices</key><dict><key>a.b</key>"
	            "<string>yes</string></dict>", "MachServices.a.b is a string, not a boolean or dict");
	job_rejects("environment value as an integer", PROG "<key>EnvironmentVariables</key><dict>"
	            "<key>N</key><integer>1</integer></dict>", "EnvironmentVariables.N is an integer, not a string");
	job_rejects("environment name with =", PROG "<key>EnvironmentVariables</key><dict>"
	            "<key>A=B</key><string>1</string></dict>", "EnvironmentVariables has a bad name");
	job_rejects("StandardOutPath as data", PROG "<key>StandardOutPath</key><data>AA==</data>",
	            "StandardOutPath is data, a date or a real, not a string");
	job_rejects("relative Program", "<key>Label</key><string>t</string><key>Program</key><string>bin/x</string>",
	            "Program is not an absolute path");
	job_rejects("relative first argument", "<key>Label</key><string>t</string><key>ProgramArguments</key>"
	            "<array><string>sleep</string></array>", "the program is not an absolute path");
	job_rejects("relative WorkingDirectory", PROG "<key>WorkingDirectory</key><string>tmp</string>",
	            "WorkingDirectory is not an absolute path");
	job_rejects("no Label", "<key>Program</key><string>/bin/true</string>", "no Label");
	job_rejects("Label with a space", "<key>Label</key><string>a b</string>", "Label is not a valid label");
	job_rejects("Label with a slash", "<key>Label</key><string>a/b</string>", "Label is not a valid label");
	job_rejects("no program", "<key>Label</key><string>t</string>", "no Program or ProgramArguments");
	job_rejects("empty ProgramArguments", "<key>Label</key><string>t</string><key>ProgramArguments</key><array/>",
	            "ProgramArguments is empty");
	char body[2048] = PROG "<key>MachServices</key><dict>";
	for (int i = 0; i < 33; i++) {
		char item[48];
		snprintf(item, sizeof(item), "<key>s%d</key><true/>", i);
		strcat(body, item);
	}
	strcat(body, "</dict>");
	job_rejects("33 MachServices", body, "MachServices has more than 32 items");
	struct jobspec js;
	char err[128];
	int r = job_text("<array><string>x</string></array>", &js, err, sizeof(err));
	check_str("a root that is not a dict", r != 0 ? err : "accepted", "the plist is not a dict");
	char many[4096] = "<dict>" PROG;
	for (int i = 0; i < 40; i++) {
		char item[64];
		snprintf(item, sizeof(item), "<key>UnknownKeyNumber%02d</key><true/>", i);
		strcat(many, item);
	}
	strcat(many, "</dict>");
	r = job_text(many, &js, err, sizeof(err));
	size_t n = r == 0 ? strlen(js.ignored) : 0;
	check_bool("40 unknown keys: the list ends with ...", n > 3 && strcmp(js.ignored + n - 3, "...") == 0, true);
	check_bool("40 unknown keys: the list fits", n > 0 && n < sizeof(js.ignored), true);
	if (r == 0) {
		js_free(&js);
	}
}

static void
keepalive_case(const char *what, const char *value, enum keepalive want, const char *ignored)
{
	char text[512], err[128] = "", label[160];
	struct jobspec js;
	snprintf(text, sizeof(text), "<dict>" PROG "<key>KeepAlive</key>%s</dict>", value);
	int r = job_text(text, &js, err, sizeof(err));
	snprintf(label, sizeof(label), "KeepAlive %s", what);
	check_int(label, r == 0 ? (long long)js.keepalive : -1, want);
	snprintf(label, sizeof(label), "KeepAlive %s: keys ignored", what);
	check_str(label, r == 0 ? js.ignored : err, ignored);
	snprintf(label, sizeof(label), "KeepAlive %s: runs at load", what);
	check_bool(label, r == 0 && js_runs_at_load(&js), want != KA_NEVER);
	if (r == 0) {
		js_free(&js);
	}
}

static void
test_keepalive(void)
{
	keepalive_case("true", "<true/>", KA_ALWAYS, "");
	keepalive_case("false", "<false/>", KA_NEVER, "");
	keepalive_case("{SuccessfulExit: true}", "<dict><key>SuccessfulExit</key><true/></dict>", KA_SUCCESS, "");
	keepalive_case("{SuccessfulExit: false}", "<dict><key>SuccessfulExit</key><false/></dict>", KA_FAILURE, "");
	keepalive_case("{}", "<dict/>", KA_NEVER, "");
	keepalive_case("{Crashed: true}", "<dict><key>Crashed</key><true/></dict>", KA_NEVER, "KeepAlive.Crashed");
	const int exit0 = 0, exit1 = 1 << 8, killed = 9, termed = 15;
	static const struct {
		enum keepalive ka;
		const char *name;
		bool on0, on1, on9, on15;
	} rules[] = {
		{ KA_NEVER, "never", false, false, false, false },
		{ KA_ALWAYS, "true", true, true, true, true },
		{ KA_SUCCESS, "{SuccessfulExit: true}", true, false, false, false },
		{ KA_FAILURE, "{SuccessfulExit: false}", false, true, true, true },
	};
	for (size_t i = 0; i < sizeof(rules) / sizeof(rules[0]); i++) {
		char what[128];
		snprintf(what, sizeof(what), "restart, KeepAlive %s, after exit 0", rules[i].name);
		check_bool(what, js_restart(rules[i].ka, exit0), rules[i].on0);
		snprintf(what, sizeof(what), "restart, KeepAlive %s, after exit 1", rules[i].name);
		check_bool(what, js_restart(rules[i].ka, exit1), rules[i].on1);
		snprintf(what, sizeof(what), "restart, KeepAlive %s, after SIGKILL", rules[i].name);
		check_bool(what, js_restart(rules[i].ka, killed), rules[i].on9);
		snprintf(what, sizeof(what), "restart, KeepAlive %s, after SIGTERM", rules[i].name);
		check_bool(what, js_restart(rules[i].ka, termed), rules[i].on15);
	}
}

static void
throttle_case(const char *value, long long want)
{
	char text[512], err[128] = "", what[128];
	struct jobspec js;
	snprintf(text, sizeof(text), "<dict>" PROG "%s</dict>", value);
	int r = job_text(text, &js, err, sizeof(err));
	snprintf(what, sizeof(what), "ThrottleInterval from \"%s\"", value);
	check_int(what, r == 0 ? js.throttle : -1, want);
	if (r == 0) {
		js_free(&js);
	}
}

static void
test_throttle(void)
{
	throttle_case("", 10);
	throttle_case("<key>ThrottleInterval</key><integer>0</integer>", 1);
	throttle_case("<key>ThrottleInterval</key><integer>-5</integer>", 1);
	throttle_case("<key>ThrottleInterval</key><integer>3</integer>", 3);
	throttle_case("<key>ThrottleInterval</key><integer>100000</integer>", 86400);
	check_int("delay, started at 100, now 100, interval 10", js_delay(100, 100, 10), 10);
	check_int("delay, started at 100, now 103, interval 10", js_delay(103, 100, 10), 7);
	check_int("delay, started at 100, now 109, interval 10", js_delay(109, 100, 10), 1);
	check_int("delay, started at 100, now 110, interval 10", js_delay(110, 100, 10), 0);
	check_int("delay, started at 100, now 500, interval 10", js_delay(500, 100, 10), 0);
	check_int("delay, clock before the start, interval 10", js_delay(99, 100, 10), 10);
	check_int("delay, interval 0 counts as 1", js_delay(100, 100, 0), 1);
	check_int("delay, interval 1, one second later", js_delay(101, 100, 1), 0);
}

static void
test_fixtures(void)
{
	struct jobspec js;
	if (job_file("com.blueberrypieos.pieinput.joycal.plist", &js) == 0) {
		check_str("joycal: Label", js.label, "com.blueberrypieos.pieinput.joycal");
		check_str("joycal: program", js.program, "/usr/bin/joycal");
		check_int("joycal: argument count", (long long)js.argc, 2);
		check_str("joycal: argument 0", js.argv[0], "/usr/bin/joycal");
		check_str("joycal: argument 1", js.argv[1], "-a");
		check_str("joycal: argument list ends", js.argv[2], NULL);
		check_bool("joycal: RunAtLoad", js.run_at_load, true);
		check_bool("joycal: runs at load", js_runs_at_load(&js), true);
		check_int("joycal: KeepAlive", js.keepalive, KA_NEVER);
		check_int("joycal: MachServices", (long long)js.nmach, 0);
		check_str("joycal: keys ignored", js.ignored, "");
		js_free(&js);
	} else {
		result(false, "joycal fixture", "rejected", "accepted");
	}
	if (job_file("org.example.webd.plist", &js) == 0) {
		check_str("webd: program", js.program, "/usr/local/sbin/webd");
		check_str("webd: argument 0", js.argv[0], "webd");
		check_str("webd: argument with entities", js.argv[2], "--banner=Tom & Jerry's <site>");
		check_str("webd: UserName", js.username, "_www");
		check_str("webd: GroupName", js.groupname, "_www");
		check_str("webd: WorkingDirectory", js.workdir, "/var/empty");
		check_int("webd: environment count", (long long)js.nenv, 2);
		check_str("webd: environment 0", js.env[0], "LANG=C.UTF-8");
		check_str("webd: environment from CDATA", js.env[1], "WEBD_GREETING=<b>hello</b>");
		check_str("webd: StandardOutPath", js.stdout_path, "/var/log/webd.log");
		check_str("webd: StandardErrorPath", js.stderr_path, "/var/log/webd.log");
		check_int("webd: KeepAlive", js.keepalive, KA_FAILURE);
		check_int("webd: ThrottleInterval", js.throttle, 30);
		check_bool("webd: runs at load", js_runs_at_load(&js), true);
		check_str("webd: keys ignored", js.ignored, "KeepAlive.NetworkState, ProcessType, LowPriorityIO");
		js_free(&js);
	} else {
		result(false, "webd fixture", "rejected", "accepted");
	}
	if (job_file("com.blueberrypieos.example.echod.plist", &js) == 0) {
		check_int("echod: MachServices count", (long long)js.nmach, 2);
		check_str("echod: MachServices 0", js.mach[0], "com.blueberrypieos.example.echo");
		check_str("echod: MachServices 1, a dict", js.mach[1], "com.blueberrypieos.system.echo");
		check_int("echod: KeepAlive", js.keepalive, KA_NEVER);
		check_bool("echod: runs at load", js_runs_at_load(&js), false);
		check_str("echod: keys ignored", js.ignored, "");
		js_free(&js);
	} else {
		result(false, "echod fixture", "rejected", "accepted");
	}
	if (job_file("local.user.sync.plist", &js) == 0) {
		check_str("sync: argument with references", js.argv[2], "caf\xc3\xa9 \xf0\x9f\x8d\xb0");
		check_int("sync: KeepAlive", js.keepalive, KA_ALWAYS);
		check_int("sync: ThrottleInterval 0", js.throttle, 1);
		check_bool("sync: Disabled", js.disabled, false);
		check_str("sync: keys ignored", js.ignored, "StartInterval, LastRun, Weight, Blob");
		js_free(&js);
	} else {
		result(false, "sync fixture", "rejected", "accepted");
	}
}

static void
test_disabled(void)
{
	size_t len, outlen, backlen;
	char *orig = read_file("com.blueberrypieos.pieinput.joycal.plist", &len);
	char *out = NULL, *back = NULL;
	struct pl_error err;
	int r = pl_set_disabled(orig, len, true, &out, &outlen, &err);
	check_bool("add Disabled to joycal", r == 0 && strstr(out, "\t<true/>\n\t<key>Disabled</key>\n\t<true/>\n</dict>")
	           != NULL, true);
	r = r == 0 ? pl_set_disabled(out, outlen, false, &back, &backlen, &err) : -1;
	check_bool("remove Disabled again gives the original", r == 0 && backlen == len && memcmp(back, orig, len) == 0,
	           true);
	free(out);
	free(back);
	free(orig);
	orig = read_file("local.user.sync.plist", &len);
	r = pl_set_disabled(orig, len, true, &out, &outlen, &err);
	check_bool("set Disabled false to true", r == 0 && strstr(out, "<key>Disabled</key>\n\t<true/>\n</dict>") != NULL,
	           true);
	check_int("set Disabled: length", r == 0 ? (long long)outlen : -1, (long long)len - 1);
	free(out);
	r = pl_set_disabled(orig, len, false, &out, &outlen, &err);
	check_bool("remove Disabled false", r == 0 && strstr(out, "Disabled") == NULL &&
	           strstr(out, "</data>\n</dict>") != NULL, true);
	free(out);
	free(orig);
	r = pl_set_disabled("<dict/>", 7, true, &out, &outlen, &err);
	check_str("set Disabled in <dict/>", r != 0 ? err.msg : "accepted", "not a job: no top-level dict");
	const char *one = "<dict><key>Label</key><string>x</string></dict>";
	r = pl_set_disabled(one, strlen(one), true, &out, &outlen, &err);
	check_str("set Disabled on one line", r == 0 ? out : err.msg,
	          "<dict><key>Label</key><string>x</string><key>Disabled</key><true/></dict>");
	free(out);
}


struct records {
	uint8_t buf[1 << 20];
	size_t len;
	struct relay_rec rec[64];
	int n;
	int bad;
};

static FILE *
capture_start(void)
{
	FILE *f = tmpfile();
	if (f == NULL) {
		perror("tmpfile");
		exit(2);
	}
	return f;
}

static void
capture_end(FILE *f, struct records *rs)
{
	int fd = fileno(f);
	lseek(fd, 0, SEEK_SET);
	ssize_t n = read(fd, rs->buf, sizeof(rs->buf));
	fclose(f);
	rs->len = n > 0 ? (size_t)n : 0;
	rs->n = 0;
	rs->bad = 0;
	size_t off = 0;
	int rc = 0;
	while (rs->n < 64 && (rc = relay_next(rs->buf, rs->len, &off, &rs->rec[rs->n])) == 1) {
		rs->n++;
	}
	rs->bad = rs->n < 64 && rc < 0;
}

static int
count_kind(const struct records *rs, uint32_t kind)
{
	int k = 0;
	for (int i = 0; i < rs->n; i++) {
		k += rs->rec[i].kind == kind;
	}
	return k;
}

static const struct relay_rec *
last(const struct records *rs)
{
	return rs->n > 0 ? &rs->rec[rs->n - 1] : NULL;
}

static bool
ends_with(const char *s, const char *tail)
{
	size_t a = strlen(s), b = strlen(tail);
	return a >= b && strcmp(s + a - b, tail) == 0;
}

static void
test_relay(void)
{
	static struct records rs;
	FILE *f = capture_start();
	char longtext[400];
	memset(longtext, 'x', sizeof(longtext));
	relay_send(fileno(f), RELAY_FILE, 0, "/a/b.plist", "<dict/>", 7);
	relay_send(fileno(f), RELAY_ERROR, 13, "/a/c.plist", longtext, sizeof(longtext));
	relay_send(fileno(f), RELAY_PATH, 0, "/a/d.plist", NULL, 0);
	relay_send(fileno(f), RELAY_DONE, 0, NULL, NULL, 0);
	capture_end(f, &rs);
	check_int("relay: records read back", rs.n, 4);
	check_bool("relay: no bad record", rs.bad, false);
	check_str("relay: file path", rs.n > 0 ? rs.rec[0].path : NULL, "/a/b.plist");
	check_int("relay: file length", rs.n > 0 ? (long long)rs.rec[0].len : -1, 7);
	check_int("relay: error text cut to the limit", rs.n > 1 ? (long long)rs.rec[1].len : -1, RELAY_TEXT_MAX);
	check_int("relay: error number", rs.n > 1 ? rs.rec[1].err : 0, 13);
	check_int("relay: last kind", last(&rs) != NULL ? last(&rs)->kind : 0, RELAY_DONE);

	struct relay_rec r;
	size_t off = 0;
	int rc = 1;
	for (int i = 0; i < 3 && rc == 1; i++) {
		rc = relay_next(rs.buf, rs.len - 1, &off, &r);
	}
	check_int("relay: a cut-off last record", relay_next(rs.buf, rs.len - 1, &off, &r), -1);
	uint8_t b[64];
	uint32_t h[4] = { 9, 0, 0, 0 };
	memcpy(b, h, sizeof(h));
	off = 0;
	check_int("relay: an unknown kind", relay_next(b, 16, &off, &r), -1);
	uint32_t h2[4] = { RELAY_PATH, 0, 3, 0 };
	memcpy(b, h2, sizeof(h2));
	memcpy(b + 16, "a\0b", 3);
	off = 0;
	check_int("relay: a NUL in a path", relay_next(b, 19, &off, &r), -1);
	uint32_t h3[4] = { RELAY_PATH, 0, RELAY_PATH_MAX + 1, 0 };
	memcpy(b, h3, sizeof(h3));
	off = 0;
	check_int("relay: a path over the limit", relay_next(b, 64, &off, &r), -1);
	uint32_t h4[4] = { RELAY_ERROR, 0, 0, RELAY_TEXT_MAX + 1 };
	memcpy(b, h4, sizeof(h4));
	off = 0;
	check_int("relay: error text over the limit", relay_next(b, 64, &off, &r), -1);
	uint32_t h5[4] = { RELAY_PATH, 0, 0, 5 };
	memcpy(b, h5, sizeof(h5));
	off = 0;
	check_int("relay: data on a path record", relay_next(b, 64, &off, &r), -1);
	off = 0;
	check_int("relay: an empty buffer", relay_next(b, 0, &off, &r), 0);
}

static size_t
scan(struct login *t, const char *list, struct login_event *ev)
{
	static char names[LOGINS_MAX][LOGIN_NAME_SIZE];
	size_t n = 0;
	char copy[256];
	strcpy(copy, list);
	for (char *p = strtok(copy, " "); p != NULL; p = strtok(NULL, " ")) {
		logins_note(names, &n, LOGINS_MAX, p, strlen(p));
	}
	return logins_apply(t, 4, names, n, ev, 16);
}

static int
slot_of(const struct login *t, const char *name)
{
	for (int i = 0; i < 4; i++) {
		if (t[i].used && strcmp(t[i].name, name) == 0) {
			return i;
		}
	}
	return -1;
}

static void
test_logins(void)
{
	static struct login t[4];
	struct login_event ev[16];
	char names[3][LOGIN_NAME_SIZE];
	size_t n = 0;
	logins_note(names, &n, 3, "root", 4);
	logins_note(names, &n, 3, "root", 4);
	logins_note(names, &n, 3, "alice", 5);
	check_int("logins: duplicate names noted once", (long long)n, 2);
	logins_note(names, &n, 3, "bob", 3);
	check_bool("logins: a full list says so", logins_note(names, &n, 3, "carol", 5), false);

	size_t k = scan(t, "alice", ev);
	check_bool("logins: first login starts", k == 1 && ev[0].kind == LOGIN_START && t[ev[0].slot].active, true);
	uint32_t gen = t[slot_of(t, "alice")].gen;
	check_int("logins: the same scan again changes nothing", (long long)scan(t, "alice", ev), 0);
	k = scan(t, "alice bob", ev);
	check_bool("logins: a second user starts", k == 1 && ev[0].kind == LOGIN_START &&
	           strcmp(t[ev[0].slot].name, "bob") == 0, true);
	k = scan(t, "bob", ev);
	int a = slot_of(t, "alice");
	check_bool("logins: a logout ends", k == 1 && ev[0].kind == LOGIN_END && (int)ev[0].slot == a &&
	           !t[a].active, true);
	k = scan(t, "alice bob", ev);
	check_bool("logins: back while the agents stop: no event, again", k == 0 && t[a].again && !t[a].active, true);
	k = scan(t, "bob", ev);
	check_bool("logins: gone again before they stopped: not again", k == 0 && !t[a].again, true);
	t[a].used = false;
	k = scan(t, "alice bob", ev);
	a = slot_of(t, "alice");
	check_bool("logins: a reused slot gets a new generation", k == 1 && a >= 0 && t[a].gen == gen + 1, true);
	k = scan(t, "alice bob carol dave erin", ev);
	check_int("logins: a full table starts only what fits", (long long)k, 2);
	check_int("logins: erin has no slot", slot_of(t, "erin"), -1);
}

static void
write_file(const char *dir, const char *name, const char *text, mode_t mode)
{
	char path[512];
	snprintf(path, sizeof(path), "%s/%s", dir, name);
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if (fd < 0 || write(fd, text, strlen(text)) != (ssize_t)strlen(text)) {
		perror(path);
		exit(2);
	}
	close(fd);
	chmod(path, mode);
}

static const char *joycal_text = "<plist version=\"1.0\">\n<dict>\n\t<key>Label</key>\n\t<string>t.joycal</string>\n"
                                 "\t<key>Program</key>\n\t<string>/usr/bin/joycal</string>\n</dict>\n</plist>\n";

static void
test_fetch(void)
{
	static struct records rs;
	char dir[] = "/tmp/pie-init-test.XXXXXX", path[512], target[512];
	struct stat st0, st1;
	uid_t me = getuid();
	if (mkdtemp(dir) == NULL) {
		perror("mkdtemp");
		exit(2);
	}
	write_file(dir, "a.plist", joycal_text, 0644);
	write_file(dir, "b.plist", joycal_text, 0664);
	write_file(dir, ".hidden.plist", joycal_text, 0644);
	write_file(dir, "notes.txt", "x", 0644);
	snprintf(path, sizeof(path), "%s/c.plist", dir);
	if (symlink("a.plist", path) != 0) {
		perror(path);
		exit(2);
	}
	snprintf(path, sizeof(path), "%s/d.plist", dir);
	mkfifo(path, 0644);
	for (int i = 0; i < 40; i++) {
		char name[32];
		snprintf(name, sizeof(name), "junk%02d", i);
		write_file(dir, name, "", 0644);
	}

	FILE *f = capture_start();
	fetch_dir(fileno(f), dir, me, 1000, 64, 1 << 20);
	capture_end(f, &rs);
	check_int("fetch_dir: files sent", count_kind(&rs, RELAY_FILE), 1);
	check_bool("fetch_dir: the file is a.plist", rs.n > 0 && ends_with(rs.rec[0].path, "/a.plist") &&
	           rs.rec[0].len == strlen(joycal_text), true);
	check_int("fetch_dir: files skipped", count_kind(&rs, RELAY_ERROR), 3);
	bool gw = false, link = false, fifo = false;
	for (int i = 0; i < rs.n; i++) {
		const struct relay_rec *r = &rs.rec[i];
		gw |= ends_with(r->path, "/b.plist") && r->len >= 9 && memcmp(r->data, "group- or", 9) == 0;
		link |= ends_with(r->path, "/c.plist") && r->len >= 15 && memcmp(r->data, "a symbolic link", 15) == 0;
		fifo |= ends_with(r->path, "/d.plist") && r->len >= 18 && memcmp(r->data, "not a regular file", 18) == 0;
	}
	check_bool("fetch_dir: group-writable file skipped", gw, true);
	check_bool("fetch_dir: symbolic link skipped", link, true);
	check_bool("fetch_dir: FIFO skipped without blocking", fifo, true);
	check_int("fetch_dir: ends with DONE 0", last(&rs) != NULL && last(&rs)->kind == RELAY_DONE ?
	          (long long)last(&rs)->err : -1, 0);

	f = capture_start();
	fetch_dir(fileno(f), dir, me, 10, 64, 1 << 20);
	capture_end(f, &rs);
	check_bool("fetch_dir: 10 entries examined at most, said in an error",
	           count_kind(&rs, RELAY_ERROR) >= 1 && rs.rec[0].kind == RELAY_ERROR &&
	           memcmp(rs.rec[0].data, "over 10 entries", 15) == 0, true);
	f = capture_start();
	fetch_dir(fileno(f), dir, me, 1000, 64, 10);
	capture_end(f, &rs);
	check_int("fetch_dir: over the byte cap, no file sent", count_kind(&rs, RELAY_FILE), 0);
	snprintf(path, sizeof(path), "%s/missing", dir);
	f = capture_start();
	fetch_dir(fileno(f), path, me, 1000, 64, 1 << 20);
	capture_end(f, &rs);
	check_bool("fetch_dir: a missing folder is empty", rs.n == 1 && rs.rec[0].kind == RELAY_DONE &&
	           rs.rec[0].err == 0, true);

	snprintf(path, sizeof(path), "%s/a.plist", dir);
	write_file(dir, ".a.plist.new", "victim", 0600);
	stat(path, &st0);
	f = capture_start();
	fetch_file(fileno(f), path, me, false, FETCH_DISABLE);
	capture_end(f, &rs);
	check_bool("fetch_file disable: a path record, then DONE 0", rs.n == 2 && rs.rec[0].kind == RELAY_PATH &&
	           ends_with(rs.rec[0].path, "/a.plist") && rs.rec[1].err == 0, true);
	size_t len;
	struct stat st;
	char msg[160];
	int dfd = open(dir, O_RDONLY | O_DIRECTORY);
	char *text = fetch_read(dfd, "a.plist", me, false, &st, &len, NULL, msg, sizeof(msg));
	check_bool("fetch_file disable: the file has Disabled true",
	           text != NULL && strstr(text, "<key>Disabled</key>\n\t<true/>") != NULL, true);
	free(text);
	stat(path, &st1);
	check_bool("fetch_file disable: a new file replaced it", st1.st_ino != st0.st_ino, true);
	check_int("fetch_file disable: its mode kept", st1.st_mode & 07777, 0644);
	text = fetch_read(dfd, ".a.plist.new", me, false, &st, &len, NULL, msg, sizeof(msg));
	check_str("fetch_file disable: another file with the old temporary name kept", text, "victim");
	free(text);
	int dots = 0;
	DIR *d = opendir(dir);
	for (struct dirent *de; (de = readdir(d)) != NULL;) {
		dots += strncmp(de->d_name, ".a.plist.", 9) == 0;
	}
	closedir(d);
	check_int("fetch_file disable: no temporary file left", dots, 1);

	f = capture_start();
	fetch_file(fileno(f), path, me, false, FETCH_ENABLE);
	capture_end(f, &rs);
	check_bool("fetch_file enable: sends the file without Disabled", rs.n == 2 && rs.rec[0].kind == RELAY_FILE &&
	           rs.rec[0].len == strlen(joycal_text) && memcmp(rs.rec[0].data, joycal_text, rs.rec[0].len) == 0, true);
	text = fetch_read(dfd, "a.plist", me, false, &st, &len, NULL, msg, sizeof(msg));
	check_str("fetch_file enable: the file is as it was", text, joycal_text);
	free(text);

	f = capture_start();
	fetch_file(fileno(f), path, me, true, FETCH_READ);
	capture_end(f, &rs);
	check_bool("fetch_file: a system file not owned by root", rs.n == 1 && rs.rec[0].kind == RELAY_DONE &&
	           rs.rec[0].err == EPERM, me != 0);
	snprintf(target, sizeof(target), "%s/b.plist", dir);
	f = capture_start();
	fetch_file(fileno(f), target, me, false, FETCH_READ);
	capture_end(f, &rs);
	check_bool("fetch_file: a group-writable file", rs.n == 1 && rs.rec[0].err == EPERM, true);
	snprintf(target, sizeof(target), "%s/gone.plist", dir);
	f = capture_start();
	fetch_file(fileno(f), target, me, false, FETCH_PATH);
	capture_end(f, &rs);
	check_bool("fetch_file: a deleted file keeps its given path", rs.n == 2 && rs.rec[0].kind == RELAY_PATH &&
	           strcmp(rs.rec[0].path, target) == 0, true);
	f = capture_start();
	fetch_file(fileno(f), "a.plist", me, false, FETCH_READ);
	capture_end(f, &rs);
	check_bool("fetch_file: a relative path", rs.n == 1 && rs.rec[0].err == EINVAL, true);
	close(dfd);

	char cmd[600];
	snprintf(cmd, sizeof(cmd), "rm -rf '%s'", dir);
	if (system(cmd) != 0) {
		fprintf(stderr, "cannot remove %s\n", dir);
	}
}

static void
test_stop(void)
{
	check_bool("group alive: kill 0 succeeded", js_group_alive(0, 0), true);
	check_bool("group alive: ESRCH", js_group_alive(-1, ESRCH), false);
	check_bool("group alive: EPERM", js_group_alive(-1, EPERM), true);
	check_int("stop: process running, before the deadline", js_stop_step(true, true, false), JS_STOP_WAIT);
	check_int("stop: process gone, group left, before the deadline", js_stop_step(false, true, false),
	          JS_STOP_WAIT);
	check_int("stop: process gone, group left, deadline", js_stop_step(false, true, true), JS_STOP_KILL);
	check_int("stop: process running, deadline", js_stop_step(true, false, true), JS_STOP_KILL);
	check_int("stop: process and group gone", js_stop_step(false, false, true), JS_STOP_DONE);
#ifdef __linux__
	int hs[2], st = 0;
	prctl(PR_SET_CHILD_SUBREAPER, 1);
	if (pipe(hs) != 0) {
		return;
	}
	pid_t leader = fork();
	if (leader == 0) {
		setsid();
		if (fork() == 0) {
			signal(SIGTERM, SIG_IGN);
			if (write(hs[1], "r", 1) != 1) {
				_exit(1);
			}
			for (;;) {
				pause();
			}
		}
		for (;;) {
			pause();
		}
	}
	char c;
	close(hs[1]);
	if (read(hs[0], &c, 1) != 1) {
		return;
	}
	close(hs[0]);
	kill(-leader, SIGTERM);
	waitpid(leader, &st, 0);
	check_bool("stop scenario: the job's process ends on SIGTERM", WIFSIGNALED(st) && WTERMSIG(st) == SIGTERM, true);
	int rc = kill(-leader, 0);
	int step = js_stop_step(false, js_group_alive(rc, rc == 0 ? 0 : errno), false);
	check_int("stop scenario: a child ignoring SIGTERM keeps the stop waiting", step, JS_STOP_WAIT);
	rc = kill(-leader, 0);
	step = js_stop_step(false, js_group_alive(rc, rc == 0 ? 0 : errno), true);
	check_int("stop scenario: at the deadline, SIGKILL", step, JS_STOP_KILL);
	kill(-leader, SIGKILL);
	for (int i = 0; i < 200; i++) {
		while (waitpid(-1, NULL, WNOHANG) > 0) {
		}
		rc = kill(-leader, 0);
		if (rc != 0 && errno == ESRCH) {
			break;
		}
		usleep(10000);
	}
	step = js_stop_step(false, js_group_alive(rc, rc == 0 ? 0 : errno), true);
	check_int("stop scenario: the group gone after SIGKILL", step, JS_STOP_DONE);
	prctl(PR_SET_CHILD_SUBREAPER, 0);
#endif
}


static size_t
put_record(uint8_t *buf, size_t off, int16_t type, const char *user, int32_t pid)
{
	memset(buf + off, 0, UTX_RECORD);
	memcpy(buf + off + UTX_USER, user, strlen(user));
	memcpy(buf + off + UTX_PID, &pid, sizeof(pid));
	memcpy(buf + off + UTX_TYPE, &type, sizeof(type));
	return off + UTX_RECORD;
}

static bool
alive_below_1000(int32_t pid)
{
	return pid < 1000;
}

static void
test_utmpx(void)
{
	static uint8_t buf[UTX_RECORD * 80];
	static char names[LOGINS_MAX][LOGIN_NAME_SIZE];
	size_t n, len = put_record(buf, 0, UTX_SIGNATURE, UTX_VERSION, 0);
	check_int("utmpx: an empty file", logins_utmpx(buf, 0, names, &n, LOGINS_MAX, alive_below_1000), LOGINS_EMPTY);
	check_int("utmpx: only the signature", logins_utmpx(buf, len, names, &n, LOGINS_MAX, alive_below_1000), LOGINS_OK);
	check_int("utmpx: only the signature, no users", (long long)n, 0);
	len = put_record(buf, len, UTX_USER_PROCESS, "root", 100);
	len = put_record(buf, len, 8, "gone", 101);
	len = put_record(buf, len, UTX_USER_PROCESS, "stale", 5000);
	len = put_record(buf, len, UTX_USER_PROCESS, "pie", 200);
	len = put_record(buf, len, UTX_USER_PROCESS, "root", 300);
	int rc = logins_utmpx(buf, len, names, &n, LOGINS_MAX, alive_below_1000);
	check_int("utmpx: a complete file", rc, LOGINS_OK);
	check_bool("utmpx: live USER_PROCESS users, once each", n == 2 && strcmp(names[0], "root") == 0 &&
	           strcmp(names[1], "pie") == 0, true);
	check_int("utmpx: a missing part of the last record", logins_utmpx(buf, len - 1, names, &n, LOGINS_MAX,
	          alive_below_1000), LOGINS_BAD);
	check_int("utmpx: one byte of a record past the end", logins_utmpx(buf, len - UTX_RECORD + 1, names, &n,
	          LOGINS_MAX, alive_below_1000), LOGINS_BAD);
	check_int("utmpx: the public struct size", logins_utmpx(buf, 640, names, &n, LOGINS_MAX, alive_below_1000),
	          LOGINS_BAD);
	uint8_t bad[UTX_RECORD];
	put_record(bad, 0, UTX_USER_PROCESS, "root", 1);
	check_int("utmpx: no signature", logins_utmpx(bad, UTX_RECORD, names, &n, LOGINS_MAX, alive_below_1000),
	          LOGINS_BAD);
	len = put_record(buf, 0, UTX_SIGNATURE, UTX_VERSION, 0);
	for (int i = 0; i < 70; i++) {
		char user[16];
		snprintf(user, sizeof(user), "u%d", i);
		len = put_record(buf, len, UTX_USER_PROCESS, user, 1);
	}
	check_int("utmpx: more users than fit", logins_utmpx(buf, len, names, &n, LOGINS_MAX, alive_below_1000),
	          LOGINS_FULL);
	len = put_record(buf, 0, UTX_SIGNATURE, UTX_VERSION, 0);
	char longname[UTX_USER_SIZE + 1];
	memset(longname, 'a', UTX_USER_SIZE);
	longname[UTX_USER_SIZE] = '\0';
	memcpy(buf + len + UTX_USER, longname, UTX_USER_SIZE);
	int16_t t = UTX_USER_PROCESS;
	memcpy(buf + len + UTX_TYPE, &t, sizeof(t));
	len += UTX_RECORD;
	rc = logins_utmpx(buf, len, names, &n, LOGINS_MAX, alive_below_1000);
	check_bool("utmpx: a 256-byte name without NUL", rc == LOGINS_OK && n == 1 && strlen(names[0]) == 256, true);
}

static void
test_relay_reports(void)
{
	static struct records rs;
	uint32_t err = 99;
	FILE *f = capture_start();
	relay_send_user(fileno(f), 501, 20, "pie", "/Users/pie", "/bin/sh");
	relay_send(fileno(f), RELAY_FILE, 0, "/Users/pie/Library/LaunchAgents/a.plist", "<dict/>", 7);
	capture_end(f, &rs);
	check_int("report: EOF right after a file record is refused", relay_check(rs.buf, rs.len, &err), -1);
	struct relay_user u;
	check_bool("report: user record read", rs.n >= 1 && relay_user(&rs.rec[0], &u) == 0 && u.uid == 501 &&
	           u.gid == 20 && strcmp(u.name, "pie") == 0 && strcmp(u.home, "/Users/pie") == 0 &&
	           strcmp(u.shell, "/bin/sh") == 0, true);
	f = capture_start();
	relay_send_user(fileno(f), 501, 20, "pie", "/Users/pie", "/bin/sh");
	relay_send(fileno(f), RELAY_DONE, 13, NULL, "denied", 6);
	capture_end(f, &rs);
	check_bool("report: a whole report with a failure", relay_check(rs.buf, rs.len, &err) == 0 && err == 13, true);
	f = capture_start();
	relay_send(fileno(f), RELAY_DONE, 0, NULL, NULL, 0);
	relay_send(fileno(f), RELAY_FILE, 0, "/x.plist", "<dict/>", 7);
	capture_end(f, &rs);
	check_int("report: a record after DONE is refused", relay_check(rs.buf, rs.len, &err), -1);
	f = capture_start();
	relay_send(fileno(f), RELAY_DONE, 0, NULL, NULL, 0);
	relay_send(fileno(f), RELAY_DONE, 0, NULL, NULL, 0);
	capture_end(f, &rs);
	check_int("report: two DONE records are refused", relay_check(rs.buf, rs.len, &err), -1);
	f = capture_start();
	check_int("report: a user name with a newline is not sent",
	          relay_send_user(fileno(f), 1, 1, "a\nb", "/h", "/bin/sh"), -1);
	fclose(f);
	struct relay_rec r;
	memset(&r, 0, sizeof(r));
	r.kind = RELAY_USER;
	strcpy(r.path, "/home");
	r.data = (const uint8_t *)"x1\nname\n/bin/sh";
	r.len = strlen((const char *)r.data);
	check_int("report: a bad gid in a user record", relay_user(&r, &u), -1);
	r.data = (const uint8_t *)"5\nname";
	r.len = strlen((const char *)r.data);
	check_int("report: a user record without a shell field", relay_user(&r, &u), -1);
	r.data = (const uint8_t *)"5\nname\n/bin/sh";
	r.len = strlen((const char *)r.data);
	strcpy(r.path, "home");
	check_int("report: a relative home", relay_user(&r, &u), -1);
}

static void
test_env(void)
{
	char *defaults[] = { "PATH=/usr/bin:/bin", "HOME=/Users/pie", "USER=pie", "LOGNAME=pie", "SHELL=/bin/sh" };
	char *spec[] = { "PATH=/opt/bin", "LANG=C.UTF-8" };
	char *out[8];
	size_t n = js_env_compose(defaults, 5, spec, 2, out, 8);
	check_int("environment: count", (long long)n, 6);
	check_str("environment: defaults first", out[0], "HOME=/Users/pie");
	check_str("environment: EnvironmentVariables override PATH", out[4], "PATH=/opt/bin");
	check_str("environment: then the rest", out[5], "LANG=C.UTF-8");
	check_str("environment: ends with NULL", out[6], NULL);
	n = js_env_compose(defaults, 5, spec, 2, out, 3);
	check_bool("environment: bounded by the room", n == 2 && out[2] == NULL, true);
	n = js_env_compose(defaults, 5, NULL, 0, out, 8);
	check_int("environment: no EnvironmentVariables", (long long)n, 5);
}

static void
test_dirs(void)
{
	char dir[] = "/tmp/pie-init-dirs.XXXXXX", path[512];
	bool trusted = true;
	if (mkdtemp(dir) == NULL) {
		perror("mkdtemp");
		exit(2);
	}
	int fd = fetch_open_dir(dir, getuid(), &trusted, false);
	check_bool("open_dir: a folder under the world-writable /tmp opens", fd >= 0, true);
	check_bool("open_dir: but is not trusted", trusted, false);
	if (fd >= 0) {
		close(fd);
	}
	fd = fetch_open_dir("/usr/share", getuid(), &trusted, false);
	check_bool("open_dir: /usr/share is trusted", fd >= 0 && trusted, true);
	if (fd >= 0) {
		close(fd);
	}
	snprintf(path, sizeof(path), "%s/real", dir);
	mkdir(path, 0755);
	snprintf(path, sizeof(path), "%s/link", dir);
	if (symlink("real", path) != 0) {
		perror(path);
		exit(2);
	}
	fd = fetch_open_dir(path, getuid(), &trusted, false);
	check_bool("open_dir: a symbolic link in the path is refused", fd < 0 && (errno == ELOOP || errno == ENOTDIR),
	           true);
	if (fd >= 0) {
		close(fd);
	}
	check_bool("open_dir: a relative path is refused", fetch_open_dir("tmp", getuid(), &trusted, false) < 0, true);

	write_file(dir, "p.plist", joycal_text, 0640);
	struct stat st0, st1;
	snprintf(path, sizeof(path), "%s/p.plist", dir);
	stat(path, &st0);
	fd = open(dir, O_RDONLY | O_DIRECTORY);
	char msg[160];
	int rc = fetch_rewrite(fd, "p.plist", &st0, "<dict/>", 7, msg, sizeof(msg));
	stat(path, &st1);
	check_bool("rewrite: mode 0640 and the group kept", rc == 0 && (st1.st_mode & 07777) == 0640 &&
	           st1.st_gid == st0.st_gid, true);
	close(fd);
	char cmd[600];
	snprintf(cmd, sizeof(cmd), "rm -rf '%s'", dir);
	if (system(cmd) != 0) {
		fprintf(stderr, "cannot remove %s\n", dir);
	}
}


static int
user_report(const char *text, size_t len, struct relay_user *u)
{
	static struct records rs;
	uint32_t err = 1;
	FILE *f = capture_start();
	relay_send(fileno(f), RELAY_USER, 501, "/Users/pie", text, len);
	relay_send(fileno(f), RELAY_DONE, 0, NULL, NULL, 0);
	capture_end(f, &rs);
	if (relay_check(rs.buf, rs.len, &err) != 0 || err != 0 || rs.n != 2) {
		return -2;
	}
	return relay_user(&rs.rec[0], u);
}

static void
test_user_limits(void)
{
	static char text[RELAY_USER_MAX + 1];
	struct relay_user u;
	size_t n = (size_t)snprintf(text, sizeof(text), "0\nx\n/");
	memset(text + n, 's', RELAY_PATH_MAX - 1);
	n += RELAY_PATH_MAX - 1;
	check_int("user record: a shell of 1023 bytes, the limit", user_report(text, n, &u), 0);
	check_int("user record: that shell read whole", (long long)strlen(u.shell), RELAY_PATH_MAX);
	text[n++] = 's';
	check_int("user record: a shell of 1024 bytes, framed and whole", user_report(text, n, &u), -1);
	n = (size_t)snprintf(text, sizeof(text), "0\nx\n/");
	memset(text + n, 's', 1279);
	n += 1279;
	check_int("user record: a shell of 1280 bytes", user_report(text, n, &u), -1);
	n = (size_t)snprintf(text, sizeof(text), "0\n");
	memset(text + n, 'n', RELAY_NAME_MAX);
	n += RELAY_NAME_MAX;
	n += (size_t)snprintf(text + n, sizeof(text) - n, "\n/bin/sh");
	check_int("user record: a name of 255 bytes, the limit", user_report(text, n, &u), 0);
	n = (size_t)snprintf(text, sizeof(text), "0\n");
	memset(text + n, 'n', RELAY_NAME_MAX + 1);
	n += RELAY_NAME_MAX + 1;
	n += (size_t)snprintf(text + n, sizeof(text) - n, "\n/bin/sh");
	check_int("user record: a name of 256 bytes", user_report(text, n, &u), -1);
	n = (size_t)snprintf(text, sizeof(text), "0\nx\nbin/sh");
	check_int("user record: a relative shell", user_report(text, n, &u), -1);
	n = (size_t)snprintf(text, sizeof(text), "0\nx\x01y\n/bin/sh");
	check_int("user record: a control character in the name", user_report(text, n, &u), -1);
	n = (size_t)snprintf(text, sizeof(text), "0\nx\n");
	check_bool("user record: an empty shell", user_report(text, n, &u) == 0 && u.shell[0] == '\0', true);
}

struct utx_disk {
	char user[256];
	char id[4];
	char line[32];
	int32_t pid;
	int16_t type;
	struct {
		int32_t sec;
		int32_t usec;
	} tv;
	char host[256];
	uint32_t pad[16];
};
_Static_assert(sizeof(struct utx_disk) == 628, "the disk record of libc's utmpx file");

static void
test_utmpx_layout(void)
{
	static struct utx_disk recs[4];
	static char names[LOGINS_MAX][LOGIN_NAME_SIZE];
	size_t n = 0;
	memset(recs, 0, sizeof(recs));
	strcpy(recs[0].user, "utmpx-1.00");
	recs[0].type = 10;
	strcpy(recs[1].user, "pie");
	strcpy(recs[1].line, "ttys000");
	strcpy(recs[1].host, "10.0.2.2");
	recs[1].pid = 300;
	recs[1].type = 7;
	recs[1].tv.sec = 1796170000;
	strcpy(recs[2].user, "root");
	recs[2].pid = 301;
	recs[2].type = 8;
	strcpy(recs[3].user, "root");
	recs[3].pid = 302;
	recs[3].type = 7;
	int rc = logins_utmpx((const uint8_t *)recs, sizeof(recs), names, &n, LOGINS_MAX, alive_below_1000);
	check_bool("utmpx, a fixture laid out by struct: users read", rc == LOGINS_OK && n == 2 &&
	           strcmp(names[0], "pie") == 0 && strcmp(names[1], "root") == 0, true);
}

static void
test_search_only(void)
{
	static struct records rs;
	char dir[] = "/tmp/pie-init-search.XXXXXX", path[512];
	bool trusted;
	if (getuid() == 0) {
		return;
	}
	if (mkdtemp(dir) == NULL) {
		perror("mkdtemp");
		exit(2);
	}
	snprintf(path, sizeof(path), "%s/x", dir);
	mkdir(path, 0755);
	snprintf(path, sizeof(path), "%s/x/agents", dir);
	mkdir(path, 0755);
	write_file(path, "a.plist", joycal_text, 0644);
	snprintf(path, sizeof(path), "%s/x", dir);
	chmod(path, 0111);
	snprintf(path, sizeof(path), "%s/x/agents", dir);
	int fd = fetch_open_dir(path, getuid(), &trusted, true);
	check_bool("search only: a folder under an execute-only folder opens for listing", fd >= 0, true);
	DIR *d = fd >= 0 ? fdopendir(fd) : NULL;
	check_bool("search only: and can be listed", d != NULL && readdir(d) != NULL, true);
	if (d != NULL) {
		closedir(d);
	} else if (fd >= 0) {
		close(fd);
	}
	snprintf(path, sizeof(path), "%s/x", dir);
	fd = fetch_open_dir(path, getuid(), &trusted, true);
	check_bool("search only: the execute-only folder itself cannot be listed", fd < 0 && errno == EACCES, true);
	if (fd >= 0) {
		close(fd);
	}
	snprintf(path, sizeof(path), "%s/x/agents", dir);
	FILE *f = capture_start();
	fetch_dir(fileno(f), path, getuid(), 1000, 64, 1 << 20);
	capture_end(f, &rs);
	check_int("search only: fetch_dir sends the file", count_kind(&rs, RELAY_FILE), 1);
	snprintf(path, sizeof(path), "%s/x/agents/a.plist", dir);
	f = capture_start();
	fetch_file(fileno(f), path, getuid(), false, FETCH_DISABLE);
	capture_end(f, &rs);
	check_bool("search only: fetch_file rewrites the file", rs.n == 2 && rs.rec[0].kind == RELAY_PATH &&
	           rs.rec[1].err == 0, true);
	snprintf(path, sizeof(path), "%s/x", dir);
	chmod(path, 0755);
	char cmd[600];
	snprintf(cmd, sizeof(cmd), "rm -rf '%s'", dir);
	if (system(cmd) != 0) {
		fprintf(stderr, "cannot remove %s\n", dir);
	}
}


static void
test_identity(void)
{
	static struct login t[4];
	struct login_event ev[16];
	memset(t, 0, sizeof(t));
	scan(t, "pie", ev);
	int a = slot_of(t, "pie");
	uint32_t gen = a >= 0 ? t[a].gen : 0;
	check_int("identity: the first report sets the uid", a >= 0 ? logins_identity(&t[a], 501) : -2, 0);
	check_bool("identity: known as 501", t[a].known && t[a].uid == 501, true);
	check_int("identity: a retry with the same uid", logins_identity(&t[a], 501), 0);
	check_int("identity: a retry with another uid fails", logins_identity(&t[a], 502), -1);
	check_bool("identity: the uid stays 501", t[a].uid == 501, true);
	t[a].system_loaded = true;
	t[a].home_loaded = true;
	t[a].tries = 3;
	scan(t, "", ev);
	scan(t, "pie", ev);
	check_bool("identity: back while the agents stop", t[a].again && !t[a].active, true);
	logins_again(&t[a]);
	check_bool("identity: a new generation forgets the uid", !t[a].known && t[a].gen == gen + 1 && t[a].active &&
	           !t[a].again, true);
	check_bool("identity: and what was loaded", !t[a].system_loaded && !t[a].home_loaded && t[a].tries == 0,
	           true);
	check_int("identity: the new generation takes a new uid", logins_identity(&t[a], 777), 0);
	check_bool("identity: known as 777", t[a].known && t[a].uid == 777, true);
	check_int("identity: then holds it", logins_identity(&t[a], 501), -1);
}


static void
test_user_dir(void)
{
	struct stat d;
	memset(&d, 0, sizeof(d));
	d.st_uid = 501;
	check_bool("user rewrite: the user's own directory", fetch_user_dir_ok(&d, 501, 0), true);
	d.st_uid = 0;
	check_bool("user rewrite: a root directory", fetch_user_dir_ok(&d, 501, 0), true);
	d.st_uid = 502;
	check_bool("user rewrite: another user's directory", fetch_user_dir_ok(&d, 501, 0), false);
	d.st_uid = 501;
	check_bool("user rewrite: an extended ACL", fetch_user_dir_ok(&d, 501, 1), false);
}

int
main(int argc, char *argv[])
{
	if (argc > 1) {
		fixtures = argv[1];
	}
	test_entities();
	test_comments();
	test_nesting();
	test_doctype();
	test_size();
	test_syntax();
	test_duplicates();
	test_types();
	test_keepalive();
	test_throttle();
	test_fixtures();
	test_disabled();
	test_relay();
	test_logins();
	test_fetch();
	test_stop();
	test_utmpx();
	test_relay_reports();
	test_env();
	test_dirs();
	test_user_limits();
	test_utmpx_layout();
	test_search_only();
	test_identity();
	test_user_dir();
	printf("%d checks, %d failed\n", checks, failures);
	return failures != 0;
}
