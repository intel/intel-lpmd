// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * unit_match -- does <Unit> matching work, and does it outrank the other keys?
 *
 * Covers <Process> entries keyed on the systemd unit name that owns a task, resolved with sd_pid_get_unit() and
 * sd_pid_get_user_unit().
 *
 * The live half of the test runs against child processes this program forks
 * itself. A fork inherits its parent's cgroup, so a child is in the same unit
 * the harness is, which hands the test a real unit name to write into a config
 * and a real PID to match it against without going anywhere near another task
 * on the system. Nothing outside those children is matched against, signalled
 * or modified.
 *
 * READ-ONLY with respect to the system: every check calls a matcher directly
 * rather than an apply path, so there is no sched_setaffinity(2), no cgroup
 * write and no D-Bus call even in principle.
 *
 * It reaches static functions, so it #includes process_cpuset.c instead of
 * linking it. It is not wired into the build. Build with:
 *
 *   gcc -O1 -g -D_GNU_SOURCE= -DGLIB_SUPPORT -DHAVE_CONFIG_H \
 *       -DTDCONFDIR='"/etc/intel_lpmd"' -I. -Isrc -Isrc/include \
 *       $(pkg-config --cflags libxml-2.0 glib-2.0 libsystemd) \
 *       -include glib.h -include dirent.h -include signal.h \
 *       -o unit_match tests/unit/unit_match.c src/lpmd_class_resolver.c \
 *       src/lpmd_slice_cpuset.c \
 *       $(pkg-config --libs libxml-2.0 glib-2.0 libsystemd) -lpthread
 *
 * tests/unit/unit_match.sh does that and runs it. Exit status is 0 if every check
 * passed, 1 if any failed.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <sys/wait.h>

#include "src/process_cpuset.c"

/* The only symbol the slice module needs from the rest of the daemon. */
int get_max_cpus(void)
{
	return 64;
}

/* ---------- harness ---------- */

static int t_checks;
static int t_failures;
static int t_skipped;
static char t_dir[64];

static void t_ok(int cond, const char *fmt, ...)
{
	va_list ap;

	t_checks++;
	if (!cond)
		t_failures++;
	printf("%s ", cond ? "ok  " : "FAIL");
	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
	putchar('\n');
}

static void t_skip(const char *fmt, ...)
{
	va_list ap;

	t_skipped++;
	printf("skip ");
	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
	putchar('\n');
}

static void t_section(const char *name)
{
	printf("\n== %s ==\n", name);
}

/* Every config this run wrote lives in $t_dir and nothing else does, so the
 * directory can go wholesale. Named files only, one level, no recursion. */
static void t_cleanup(void)
{
	struct dirent *de;
	DIR *d = opendir(t_dir);

	if (!d)
		return;
	while ((de = readdir(d))) {
		char path[PATH_MAX];

		if (de->d_name[0] == '.')
			continue;
		snprintf(path, sizeof(path), "%s/%s", t_dir, de->d_name);
		unlink(path);
	}
	closedir(d);
	rmdir(t_dir);
}

/*
 * Write @body as the <Processes> document at $t_dir/<tag>.xml and return the
 * path. The <CpuGroups> block is boilerplate every config needs; the tests
 * only care about which entries match, not which CPUs they resolve to.
 */
static const char *write_cfg(const char *tag, const char *body)
{
	static char path[128];
	FILE *f;

	snprintf(path, sizeof(path), "%s/%s.xml", t_dir, tag);
	f = fopen(path, "w");
	if (!f) {
		fprintf(stderr, "### cannot write %s: %m\n", path);
		exit(2);
	}
	fprintf(f,
		"<?xml version=\"1.0\"?>\n"
		"<Processes>\n"
		"  <CpuGroups>\n"
		"    <ActivePcores>0-3</ActivePcores>\n"
		"    <ActiveLcores>4-7</ActiveLcores>\n"
		"  </CpuGroups>\n"
		"%s"
		"</Processes>\n",
		body);
	fclose(f);
	return path;
}

/* Load @body into a fresh ctx. Caller frees. */
static process_cpuset_t *load(const char *tag, const char *body, int *n_out)
{
	process_cpuset_t *ctx = process_cpuset_new();
	int n;

	if (!ctx) {
		fprintf(stderr, "### process_cpuset_new failed\n");
		exit(2);
	}
	n = process_cpuset_load_config(ctx, write_cfg(tag, body));
	if (n_out)
		*n_out = n;
	return ctx;
}

/* ---------- children to match against ---------- */

/*
 * Fork a child that does nothing until killed. It inherits our cgroup, so
 * sd_pid_get_unit() answers the same for it as for us.
 */
static pid_t spawn_idle_child(void)
{
	pid_t pid = fork();

	if (pid < 0) {
		fprintf(stderr, "### fork: %m\n");
		exit(2);
	}
	if (pid == 0) {
		/* Not a test process any more: no output, no inherited state
		 * worth touching. pause() returns only on a signal, and the
		 * only signal it will get is the SIGKILL below. */
		for (;;)
			pause();
		_exit(0);
	}
	return pid;
}

static void reap_child(pid_t pid)
{
	if (pid <= 0)
		return;
	kill(pid, SIGKILL);
	waitpid(pid, NULL, 0);
}

/* ---------- 1. parsing ---------- */

static void test_parse(void)
{
	process_cpuset_t *ctx;
	int n = 0;

	t_section("<Unit> parsing");

	/* Repeatable up to MAX_UNITS_PER_ENTRY; an empty tag must not consume
	 * a slot, and surrounding whitespace is trimmed. */
	ctx = load("parse",
		   "  <Process>\n"
		   "    <Unit>  a.service  </Unit>\n"
		   "    <Unit>b.service</Unit>\n"
		   "    <Unit>   </Unit>\n"
		   "    <Unit>c.service</Unit>\n"
		   "    <Unit>d.service</Unit>\n"
		   "    <Unit>e.service</Unit>\n"
		   "    <Classification>background</Classification>\n"
		   "  </Process>\n",
		   &n);

	t_ok(n == 1, "a <Unit>-only entry is a valid entry (n_entries=%d)", n);
	if (n == 1) {
		const struct proc_entry *e = &ctx->entries[0];

		t_ok(e->n_units == MAX_UNITS_PER_ENTRY,
		     "%d non-empty <Unit> tags capped at MAX_UNITS_PER_ENTRY=%d (n_units=%d)",
		     5, MAX_UNITS_PER_ENTRY, e->n_units);
		t_ok(!strcmp(e->units[0], "a.service"),
		     "leading/trailing whitespace trimmed (units[0]='%s')",
		     e->units[0]);
		t_ok(e->n_units > 1 && !strcmp(e->units[1], "b.service"),
		     "second pattern kept in file order (units[1]='%s')",
		     e->n_units > 1 ? e->units[1] : "");
		t_ok(e->n_units > 2 && !strcmp(e->units[2], "c.service"),
		     "empty tag did not consume a slot (units[2]='%s')",
		     e->n_units > 2 ? e->units[2] : "");
		t_ok(!e->name[0] && !e->n_cgroups,
		     "no <Name> or <Cgroup> invented for a unit-only entry");
	}
	t_ok(entries_use_units(ctx) == 1,
	     "entries_use_units() sees the <Unit> entry");
	process_cpuset_free(ctx);

	/* A <Unit> without a <Classification> is still incomplete. */
	ctx = load("parse_nocls",
		   "  <Process>\n"
		   "    <Unit>a.service</Unit>\n"
		   "  </Process>\n",
		   &n);
	t_ok(n == 0, "<Unit> without <Classification> is dropped (n_entries=%d)",
	     n);
	process_cpuset_free(ctx);

	/* The gate has to stay off for every config predating this feature. */
	ctx = load("parse_nounits",
		   "  <Process>\n"
		   "    <Name>firefox</Name>\n"
		   "    <Classification>user_interactive</Classification>\n"
		   "  </Process>\n",
		   &n);
	t_ok(n == 1 && entries_use_units(ctx) == 0,
	     "entries_use_units() is 0 for a <Name>-only config: no unit lookups");
	t_ok(n == 1 && !strcmp(entry_label(&ctx->entries[0]), "firefox"),
	     "entry_label() prefers <Name>");
	process_cpuset_free(ctx);

	/* Label order: name, then unit, then cgroup. */
	ctx = load("parse_label",
		   "  <Process>\n"
		   "    <Unit>u.service</Unit>\n"
		   "    <Cgroup>system.slice/c.service</Cgroup>\n"
		   "    <Classification>background</Classification>\n"
		   "  </Process>\n",
		   &n);
	t_ok(n == 1 && !strcmp(entry_label(&ctx->entries[0]), "u.service"),
	     "entry_label() prefers <Unit> over <Cgroup> (got '%s')",
	     n == 1 ? entry_label(&ctx->entries[0]) : "");
	process_cpuset_free(ctx);
}

/* ---------- 2. the pattern matcher on its own ---------- */

static void test_pattern(void)
{
	static const struct {
		const char *pattern;
		const char *unit;
		int want;
		const char *what;
	} cases[] = {
		{ "a.service", "a.service", 1, "exact match" },
		{ "a.service", "b.service", 0, "exact mismatch" },
		{ "app-*.scope", "app-code-18399.scope", 1, "glob match" },
		{ "app-*.scope", "session-3.scope", 0, "glob mismatch" },
		{ "*", "anything.service", 1, "bare star matches anything" },
		{ "", "a.service", 0, "empty pattern never matches" },
		{ "a.service", "", 0, "empty unit never matches" },
		{ "a?service", "a.service", 0,
		  "'?' is not a wildcard: only '*' turns on globbing" },
		{ "user@1000.service", "user@1000.service", 1,
		  "'@' in a template instance name is literal" },
	};
	size_t i;

	t_section("unit_matches_pattern()");

	for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		int got = unit_matches_pattern(cases[i].pattern, cases[i].unit);

		t_ok(got == cases[i].want, "%s ('%s' vs '%s' -> %d)",
		     cases[i].what, cases[i].pattern, cases[i].unit, got);
	}

	t_ok(unit_matches_pattern(NULL, "a.service") == 0,
	     "NULL pattern never matches");
	t_ok(unit_matches_pattern("a.service", NULL) == 0,
	     "NULL unit never matches");
}

/* ---------- 3. matching a real PID ---------- */

static void test_live_match(pid_t child, const struct pid_units *mine)
{
	process_cpuset_t *ctx;
	struct pid_units child_units;
	struct pid_units empty;
	char comm[MAX_NAME] = "";
	char body[512];
	enum entry_match how;
	int n = 0;

	t_section("matching a forked child by unit name");

	pid_read_units(child, &child_units);
	t_ok(!strcmp(child_units.sys, mine->sys) &&
		     !strcmp(child_units.usr, mine->usr),
	     "child inherits our unit (sys='%s' usr='%s')", child_units.sys,
	     child_units.usr);
	read_comm(child, comm, sizeof(comm));

	/* Exact match on whichever name systemd gave us. */
	snprintf(body, sizeof(body),
		 "  <Process>\n"
		 "    <Unit>%s</Unit>\n"
		 "    <Classification>background</Classification>\n"
		 "  </Process>\n",
		 mine->sys[0] ? mine->sys : mine->usr);
	ctx = load("live_exact", body, &n);
	how = pid_matches_entry(child, &ctx->entries[0], comm, NULL,
				&child_units);
	t_ok(n == 1 && how == ENTRY_MATCH_UNIT,
	     "exact <Unit> matches the child as ENTRY_MATCH_UNIT (how=%d)", how);

	/* The unit name is not consulted when the caller did not resolve it:
	 * that is the entries_use_units() == 0 path, and also every kernel
	 * thread, for which sd_pid_get_unit() has no answer. */
	memset(&empty, 0, sizeof(empty));
	t_ok(pid_matches_entry(child, &ctx->entries[0], comm, NULL, &empty) ==
		     ENTRY_MATCH_NONE,
	     "empty pid_units does not match (the kernel-thread case)");
	t_ok(pid_matches_entry(child, &ctx->entries[0], comm, NULL, NULL) ==
		     ENTRY_MATCH_NONE,
	     "NULL pid_units does not match");
	process_cpuset_free(ctx);

	/* Glob on a prefix of the real name. */
	if (strlen(mine->sys[0] ? mine->sys : mine->usr) > 4) {
		const char *real = mine->sys[0] ? mine->sys : mine->usr;
		char prefix[MAX_UNIT_NAME];

		snprintf(prefix, sizeof(prefix), "%.4s*", real);
		snprintf(body, sizeof(body),
			 "  <Process>\n"
			 "    <Unit>%s</Unit>\n"
			 "    <Classification>background</Classification>\n"
			 "  </Process>\n",
			 prefix);
		ctx = load("live_glob", body, &n);
		how = pid_matches_entry(child, &ctx->entries[0], comm, NULL,
					&child_units);
		t_ok(n == 1 && how == ENTRY_MATCH_UNIT,
		     "glob <Unit> '%s' matches '%s'", prefix, real);
		process_cpuset_free(ctx);
	} else {
		t_skip("glob check: our unit name is too short to truncate");
	}

	/* A unit we are definitely not in. */
	ctx = load("live_miss",
		   "  <Process>\n"
		   "    <Unit>lpmd-no-such-unit-12345.service</Unit>\n"
		   "    <Classification>background</Classification>\n"
		   "  </Process>\n",
		   &n);
	t_ok(n == 1 && pid_matches_entry(child, &ctx->entries[0], comm, NULL,
					 &child_units) == ENTRY_MATCH_NONE,
	     "a <Unit> we are not in does not match");
	process_cpuset_free(ctx);

	/*
	 * Both names are consulted. Under a user manager sd_pid_get_unit()
	 * returns the system unit ("user@1000.service") and
	 * sd_pid_get_user_unit() the unit inside it, so an entry naming either
	 * one has to match.
	 */
	if (mine->usr[0]) {
		snprintf(body, sizeof(body),
			 "  <Process>\n"
			 "    <Unit>%s</Unit>\n"
			 "    <Classification>background</Classification>\n"
			 "  </Process>\n",
			 mine->usr);
		ctx = load("live_user", body, &n);
		how = pid_matches_entry(child, &ctx->entries[0], comm, NULL,
					&child_units);
		t_ok(n == 1 && how == ENTRY_MATCH_UNIT,
		     "the user unit '%s' matches too, not just the system one",
		     mine->usr);
		process_cpuset_free(ctx);
	} else {
		t_skip("user-unit check: not running under a user manager");
	}
}

/* ---------- 4. precedence between keys ---------- */

/*
 * A <Unit> entry has to win over a <Name> or <Cgroup> entry whichever order
 * they appear in the file, because find_entry_for_pid() ranks by specificity
 * and not by position. Each pairing is therefore run both ways round.
 */
static void test_precedence(pid_t child, const struct pid_units *mine)
{
	const char *real = mine->sys[0] ? mine->sys : mine->usr;
	const struct proc_entry *e;
	process_cpuset_t *ctx;
	struct pid_units units;
	char comm[MAX_NAME] = "";
	char cgpath[MAX_CGROUP_PATH] = "";
	char unit_block[320];
	char name_block[320];
	char cg_block[512];
	char body[1024];
	enum entry_match how;
	int n = 0;
	int pass;

	t_section("<Unit> outranks <Name> and <Cgroup>");

	pid_read_units(child, &units);
	read_comm(child, comm, sizeof(comm));
	if (pid_cgroup_path(child, cgpath, sizeof(cgpath)) < 0)
		cgpath[0] = '\0';

	snprintf(unit_block, sizeof(unit_block),
		 "  <Process>\n"
		 "    <Unit>%s</Unit>\n"
		 "    <Classification>background</Classification>\n"
		 "  </Process>\n",
		 real);
	snprintf(name_block, sizeof(name_block),
		 "  <Process>\n"
		 "    <Name>%s</Name>\n"
		 "    <Classification>utility</Classification>\n"
		 "  </Process>\n",
		 comm);
	snprintf(cg_block, sizeof(cg_block),
		 "  <Process>\n"
		 "    <Cgroup>%s</Cgroup>\n"
		 "    <Classification>utility</Classification>\n"
		 "  </Process>\n",
		 cgpath);

	/* Sanity: each of the losing entries does match on its own, otherwise
	 * "the unit won" would prove nothing. */
	ctx = load("prec_name_only", name_block, &n);
	t_ok(n == 1 && pid_matches_entry(child, &ctx->entries[0], comm, cgpath,
					 &units) == ENTRY_MATCH_COMM,
	     "the <Name> entry does match the child on its own (comm '%s')",
	     comm);
	process_cpuset_free(ctx);

	if (cgpath[0]) {
		ctx = load("prec_cg_only", cg_block, &n);
		t_ok(n == 1 && pid_matches_entry(child, &ctx->entries[0], comm,
						 cgpath, &units) ==
				       ENTRY_MATCH_CGROUP,
		     "the <Cgroup> entry does match the child on its own");
		process_cpuset_free(ctx);
	} else {
		t_skip("<Cgroup> checks: cannot read our own cgroup path");
	}

	for (pass = 0; pass < 2; pass++) {
		const char *order = pass ? "name first" : "unit first";

		snprintf(body, sizeof(body), "%s%s", pass ? name_block : unit_block,
			 pass ? unit_block : name_block);
		ctx = load(pass ? "prec_nu" : "prec_un", body, &n);
		e = find_entry_for_pid(ctx, child, comm, cgpath, &units, &how);
		t_ok(n == 2 && how == ENTRY_MATCH_UNIT && e &&
			     e->cls == CLASS_BACKGROUND,
		     "<Unit> beats <Name> with %s (how=%d cls=%d)", order, how,
		     e ? (int)e->cls : -1);
		process_cpuset_free(ctx);

		if (!cgpath[0])
			continue;
		snprintf(body, sizeof(body), "%s%s", pass ? cg_block : unit_block,
			 pass ? unit_block : cg_block);
		ctx = load(pass ? "prec_cu" : "prec_uc", body, &n);
		e = find_entry_for_pid(ctx, child, comm, cgpath, &units, &how);
		t_ok(n == 2 && how == ENTRY_MATCH_UNIT && e &&
			     e->cls == CLASS_BACKGROUND,
		     "<Unit> beats <Cgroup> with %s (how=%d cls=%d)",
		     pass ? "cgroup first" : "unit first", how,
		     e ? (int)e->cls : -1);
		process_cpuset_free(ctx);
	}

	t_ok(!strcmp(match_str(ENTRY_MATCH_UNIT, 0), "unit"),
	     "match_str() reports a unit match as \"unit\"");
	t_ok(!strcmp(match_str(ENTRY_MATCH_UNIT, 1), "slice-intent"),
	     "match_str() still reports an intent as \"slice-intent\"");
}

/* ---------- 5. <Unit> above slice intent ---------- */

/*
 * Step 2 of resolve_policy_for_pid()'s precedence list: a <Unit> match is
 * returned even when it is not curated, which is what puts it above the slice
 * intent. Run with slice classification on, so the intent is genuinely
 * competing -- verified first, because on a machine where our slice implies
 * nothing there is no competition and the check would pass for free.
 */
static void test_unit_beats_intent(pid_t child, const struct pid_units *mine)
{
	const char *real = mine->sys[0] ? mine->sys : mine->usr;
	const struct proc_entry *e;
	struct lpmd_config_t cfg;
	struct proc_entry intent_buf;
	process_cpuset_t *ctx;
	struct pid_units units;
	char comm[MAX_NAME] = "";
	char cgpath[MAX_CGROUP_PATH] = "";
	char body[512];
	enum entry_match how;
	int from_intent = 0;
	int have_intent;
	int n = 0;

	t_section("<Unit> outranks the slice intent");

	memset(&cfg, 0, sizeof(cfg));
	cfg.use_slice_cpuset = 1;
	cfg.use_process_cpuset = 1;
	cfg.use_slice_classification = 1;
	if (lpmd_slice_cpuset_init(&cfg) < 0) {
		t_skip("slice_cpuset init failed: cannot test against an intent");
		return;
	}

	pid_read_units(child, &units);
	read_comm(child, comm, sizeof(comm));
	if (pid_cgroup_path(child, cgpath, sizeof(cgpath)) < 0)
		cgpath[0] = '\0';

	/* Does our own slice imply anything at all? Ask with a config that
	 * cannot match, so only the intent can answer. */
	ctx = load("intent_probe",
		   "  <Process>\n"
		   "    <Name>lpmd-no-such-comm</Name>\n"
		   "    <Classification>background</Classification>\n"
		   "  </Process>\n",
		   &n);
	e = resolve_policy_for_pid(ctx, child, comm, cgpath, &units,
				   &intent_buf, &how, &from_intent);
	have_intent = (from_intent == 1 && e != NULL);
	process_cpuset_free(ctx);

	if (!have_intent) {
		t_skip("our slice implies no classification, so there is no intent to outrank");
		lpmd_slice_cpuset_uninit();
		return;
	}
	t_ok(1, "our slice does imply a classification (intent '%s' cls=%d)",
	     intent_buf.name, (int)intent_buf.cls);

	/* Now the same PID with an uncurated <Unit> entry: background with no
	 * <ActiveCores>, so entry_is_curated() is false and only the unit
	 * match can be what keeps the intent out. */
	snprintf(body, sizeof(body),
		 "  <Process>\n"
		 "    <Unit>%s</Unit>\n"
		 "    <Classification>background</Classification>\n"
		 "  </Process>\n",
		 real);
	ctx = load("intent_unit", body, &n);
	t_ok(n == 1 && !entry_is_curated(&ctx->entries[0]),
	     "the <Unit> entry is uncurated, so it wins on the unit match alone");
	from_intent = 0;
	e = resolve_policy_for_pid(ctx, child, comm, cgpath, &units,
				   &intent_buf, &how, &from_intent);
	t_ok(from_intent == 0 && e && e->n_units &&
		     !strcmp(e->units[0], real),
	     "<Unit> beats the slice intent (from_intent=%d entry='%s')",
	     from_intent, e ? entry_label(e) : "none");
	t_ok(how == ENTRY_MATCH_UNIT,
	     "the decision is logged as a unit match (how=%d)", how);
	process_cpuset_free(ctx);

	/* The mirror image: a <Name> entry, uncurated, must still lose to the
	 * intent. That ordering predates this change and has to be intact. */
	snprintf(body, sizeof(body),
		 "  <Process>\n"
		 "    <Name>%s</Name>\n"
		 "    <Classification>background</Classification>\n"
		 "  </Process>\n",
		 comm);
	ctx = load("intent_name", body, &n);
	from_intent = 0;
	e = resolve_policy_for_pid(ctx, child, comm, cgpath, &units,
				   &intent_buf, &how, &from_intent);
	t_ok(from_intent == 1,
	     "an uncurated <Name> entry still loses to the intent (from_intent=%d)",
	     from_intent);
	process_cpuset_free(ctx);

	lpmd_slice_cpuset_uninit();
}

/* ---------- 6. overlay merge ---------- */

/*
 * The user-editable overlay replaces an entry it already knows rather than
 * appending a second copy. Unit-only entries are keyed on units[0], so an
 * overlay naming the same unit has to land on the same slot.
 */
static void test_overlay(void)
{
	process_cpuset_t *ctx;
	int n = 0;
	int touched;

	t_section("overlay merge keys unit-only entries on <Unit>");

	ctx = load("ov_base",
		   "  <Process>\n"
		   "    <Unit>a.service</Unit>\n"
		   "    <Classification>background</Classification>\n"
		   "  </Process>\n"
		   "  <Process>\n"
		   "    <Cgroup>system.slice/a.service</Cgroup>\n"
		   "    <Classification>background</Classification>\n"
		   "  </Process>\n",
		   &n);
	t_ok(n == 2, "base config has both a unit and a cgroup entry (n=%d)", n);

	touched = process_cpuset_load_config_overlay(
		ctx, write_cfg("ov_same",
			       "  <Process>\n"
			       "    <Unit>a.service</Unit>\n"
			       "    <Classification>utility</Classification>\n"
			       "  </Process>\n"));
	t_ok(touched == 1 && ctx->n_entries == 2,
	     "same <Unit> replaces in place, no second entry (touched=%d n=%d)",
	     touched, ctx->n_entries);
	t_ok(ctx->entries[0].cls == CLASS_UTILITY,
	     "the overlay's classification won (cls=%d)",
	     (int)ctx->entries[0].cls);
	t_ok(ctx->entries[1].cls == CLASS_BACKGROUND,
	     "the <Cgroup> entry with the same-looking path was left alone");

	touched = process_cpuset_load_config_overlay(
		ctx, write_cfg("ov_other",
			       "  <Process>\n"
			       "    <Unit>b.service</Unit>\n"
			       "    <Classification>utility</Classification>\n"
			       "  </Process>\n"));
	t_ok(touched == 1 && ctx->n_entries == 3,
	     "a different <Unit> is appended (touched=%d n=%d)", touched,
	     ctx->n_entries);
	process_cpuset_free(ctx);
}

/* ---------- main ---------- */

int main(void)
{
	struct pid_units mine;
	pid_t child;

	snprintf(t_dir, sizeof(t_dir), "/tmp/lpmd-unit-match-%d", (int)getpid());
	if (mkdir(t_dir, 0700) < 0) {
		fprintf(stderr, "### mkdir %s: %m\n", t_dir);
		return 2;
	}

	pid_read_units(getpid(), &mine);
	printf("harness pid %d: sd_pid_get_unit()='%s' sd_pid_get_user_unit()='%s'\n",
	       (int)getpid(), mine.sys, mine.usr);

	test_parse();
	test_pattern();
	test_overlay();

	if (!mine.sys[0] && !mine.usr[0]) {
		/* No cgroup-based identity for this process at all: a
		 * container without systemd, or a machine not booted with it.
		 * The pure-function checks above still mean something; the
		 * live ones have nothing to match. */
		t_skip("no unit name for this process: skipping the live checks");
	} else {
		child = spawn_idle_child();
		test_live_match(child, &mine);
		test_precedence(child, &mine);
		test_unit_beats_intent(child, &mine);
		reap_child(child);
	}

	t_cleanup();

	printf("\n%d checks, %d failed, %d skipped\n", t_checks, t_failures,
	       t_skipped);
	return t_failures ? 1 : 0;
}
