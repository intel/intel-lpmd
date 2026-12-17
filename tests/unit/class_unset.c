// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * class_unset -- a class <ClassDefaults> does not set is left alone.
 *
 * There is no built-in class -> core-group table. A class the matching
 * intel_lpmd_config_*.xml does not set is "not set", and lpmd must then not
 * touch a task of that class at all. This checks the three runtime paths
 * that act on it, on a real task:
 *
 *   1. binding: a PID whose class is unset is not bound and not tracked;
 *   2. a class that becomes unset while PIDs are bound to it (the focus
 *      helper handshake flips user_initiated from "mirror user_interactive"
 *      to its own entry) releases those PIDs to their pre-lpmd mask;
 *   3. focus promotion with user_interactive unset gives the focused task
 *      its pre-lpmd mask, and demotion puts the class mask back.
 *
 * It also checks a focus report that arrives before its PID is bound,
 * as after a daemon restart under a running focus helper: the PID is
 * promoted once bound, also after release_all() and a rebind. And a PID
 * the focus helper handshake re-placed is still restored on release.
 *
 * The only task it touches is a child it forks itself, which it names
 * "lpmdunsettest", binds with sched_setaffinity(2), and kills at the end.
 * No cgroup is written, no D-Bus call is made, no other PID is looked at
 * beyond reading the child's /proc files. Safe unprivileged and safe while
 * the daemon is running, which will not match the child's name.
 *
 * Needs at least 8 online CPUs, with none of them taken away by the
 * calling shell's cgroup or affinity; it says SKIP otherwise.
 *
 * It reaches static functions, so it #includes lpmd_slice_cpuset.c instead
 * of linking it. tests/unit/class_unset.sh builds and runs
 * it. Exit status is 0 if every check passed (or it skipped), 1 if any
 * failed.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "src/lpmd_slice_cpuset.c"

#include <stdarg.h>
#include <sys/prctl.h>
#include <sys/wait.h>

#define CHILD_COMM "lpmdunsettest"

int get_max_cpus(void)
{
	return 64;
}

/* ---------- harness ---------- */

static int t_checks;
static int t_failures;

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

/* ---------- an 8-CPU hybrid part: P=[0-1] E=[2-5] LP-E=[6-7] ---------- */

static void set_bits(unsigned char *m, int first, int last)
{
	int b;

	for (b = first; b <= last; b++)
		m[b / 8] |= (unsigned char)(1u << (b % 8));
}

static void set_uclamp_inherit(struct lpmd_config_t *c)
{
	int *u[] = {
		&c->pc_class_uclamp_min_realtime,
		&c->pc_class_uclamp_max_realtime,
		&c->pc_class_uclamp_min_user_interactive,
		&c->pc_class_uclamp_max_user_interactive,
		&c->pc_class_uclamp_min_user_initiated,
		&c->pc_class_uclamp_max_user_initiated,
		&c->pc_class_uclamp_min_unclassified,
		&c->pc_class_uclamp_max_unclassified,
		&c->pc_class_uclamp_min_utility,
		&c->pc_class_uclamp_max_utility,
		&c->pc_class_uclamp_min_background,
		&c->pc_class_uclamp_max_background,
		&c->pc_class_uclamp_min_gp_cpu,
		&c->pc_class_uclamp_max_gp_cpu,
		&c->pc_class_uclamp_min_gp_gpu,
		&c->pc_class_uclamp_max_gp_gpu,
		&c->pc_class_uclamp_min_gp_hybrid,
		&c->pc_class_uclamp_max_gp_hybrid,
		&c->pc_class_uclamp_min_custom_profile_0,
		&c->pc_class_uclamp_max_custom_profile_0,
		&c->pc_class_uclamp_min_custom_profile_1,
		&c->pc_class_uclamp_max_custom_profile_1,
		&c->pc_class_uclamp_min_custom_profile_2,
		&c->pc_class_uclamp_max_custom_profile_2,
	};
	size_t i;

	for (i = 0; i < sizeof(u) / sizeof(u[0]); i++)
		*u[i] = LPMD_UCLAMP_INHERIT;
}

static struct lpmd_config_t *fake_config(void)
{
	struct lpmd_config_t *c = calloc(1, sizeof(*c));
	size_t bytes = (size_t)(get_max_cpus() / 8);
	size_t i;

	if (!c)
		return NULL;
	for (i = 0; i < CORE_TYPES_COUNT; i++) {
		c->core_type_masks[i] = calloc(1, bytes);
		if (!c->core_type_masks[i])
			return NULL;
	}
	set_bits(c->core_type_masks[P_CORE], 0, 1);
	set_bits(c->core_type_masks[E_CORE], 2, 5);
	set_bits(c->core_type_masks[L_CORE], 6, 7);
	set_uclamp_inherit(c);
	return c;
}

static void free_config(struct lpmd_config_t *c)
{
	size_t i;

	for (i = 0; i < CORE_TYPES_COUNT; i++)
		free(c->core_type_masks[i]);
	free(c);
}

/* ---------- the child ---------- */

static pid_t spawn_child(void)
{
	char path[64], comm[32];
	pid_t pid = fork();
	int tries;

	if (pid < 0)
		return -1;
	if (pid == 0) {
		prctl(PR_SET_NAME, CHILD_COMM);
		for (;;)
			pause();
	}
	/* Wait for the rename, or apply_pid will look up the wrong comm. */
	snprintf(path, sizeof(path), "/proc/%d/comm", (int)pid);
	for (tries = 0; tries < 200; tries++) {
		FILE *f = fopen(path, "r");

		comm[0] = '\0';
		if (f) {
			if (fgets(comm, sizeof(comm), f))
				comm[strcspn(comm, "\n")] = '\0';
			fclose(f);
		}
		if (!strcmp(comm, CHILD_COMM))
			return pid;
		usleep(5000);
	}
	kill(pid, SIGKILL);
	waitpid(pid, NULL, 0);
	return -1;
}

static void reap_child(pid_t pid)
{
	if (pid > 0) {
		kill(pid, SIGKILL);
		waitpid(pid, NULL, 0);
	}
}

#define LIST_MAX 256

/* @pid's affinity as a cpuset list ("0-7", "2-5,7"). */
static const char *affinity_of(pid_t pid, char *out, size_t cap)
{
	cpu_set_t m;
	size_t off = 0;
	int c, start = -1;

	out[0] = '\0';
	CPU_ZERO(&m);
	if (sched_getaffinity(pid, sizeof(m), &m) < 0) {
		snprintf(out, cap, "<error>");
		return out;
	}
	for (c = 0; c <= CPU_SETSIZE; c++) {
		int on = c < CPU_SETSIZE && CPU_ISSET(c, &m);

		if (on && start < 0)
			start = c;
		if (on || start < 0)
			continue;
		off += (size_t)snprintf(out + off, cap - off,
					start == c - 1 ? "%s%d" : "%s%d-%d",
					off ? "," : "", start, c - 1);
		if (off >= cap)
			break;
		start = -1;
	}
	return out;
}

static void check_affinity(pid_t pid, const char *want, const char *why)
{
	char got[LIST_MAX];

	affinity_of(pid, got, sizeof(got));
	if (!strcmp(got, want))
		t_ok(1, "child affinity [%s]  %s", got, why);
	else
		t_ok(0, "child affinity [%s], wanted [%s]  %s", got, want, why);
}

/* ---------- setup ---------- */

static char g_xml[256];

static int write_xml(const char *dir)
{
	FILE *f;

	snprintf(g_xml, sizeof(g_xml), "%s/process_cpuset.xml", dir);
	f = fopen(g_xml, "w");
	if (!f)
		return -1;
	fprintf(f,
		"<?xml version=\"1.0\"?>\n"
		"<ProcessCpusetConfig>\n"
		"  <Process>\n"
		"    <Name>" CHILD_COMM "</Name>\n"
		"    <Classification>user_initiated</Classification>\n"
		"    <AllowSession>1</AllowSession>\n"
		"  </Process>\n"
		"</ProcessCpusetConfig>\n");
	return fclose(f);
}

/* Every CPU 0-7 online and allowed to us, or the masks below mean nothing. */
static int have_eight_cpus(void)
{
	char got[LIST_MAX];

	affinity_of(getpid(), got, sizeof(got));
	return !strncmp(got, "0-", 2) && atoi(got + 2) >= 7 &&
	       !strchr(got, ',');
}

static process_cpuset_t *build(struct lpmd_config_t *config)
{
	return lpmd_class_resolver_new(config, g_xml, NULL, NULL);
}

int main(int argc, char **argv)
{
	struct lpmd_config_t *config = fake_config();
	process_cpuset_t *ctx;
	char all[LIST_MAX];
	pid_t child;

	if (argc != 2) {
		fprintf(stderr, "usage: %s <scratch-dir>\n", argv[0]);
		return 2;
	}
	if (!config || write_xml(argv[1]) < 0) {
		fprintf(stderr, "setup failed\n");
		return 2;
	}
	if (!have_eight_cpus()) {
		printf("SKIP: needs CPUs 0-7 all allowed, have [%s]\n",
		       affinity_of(getpid(), all, sizeof(all)));
		return 0;
	}
	affinity_of(getpid(), all, sizeof(all));

	/* 1. Nothing set: the child is left exactly as found. */
	printf("== config silent ==\n");
	ctx = build(config);
	t_ok(ctx != NULL, "resolver builds");
	if (!ctx)
		return 1;
	child = spawn_child();
	t_ok(child > 0, "child %s spawned", CHILD_COMM);
	if (child <= 0)
		return 1;
	t_ok(process_cpuset_apply_pid(ctx, child, 0) == 0,
	     "apply_pid binds nothing");
	t_ok(process_cpuset_attached_count(ctx) == 0, "and tracks nothing");
	check_affinity(child, all, "untouched");
	process_cpuset_free(ctx);

	/*
	 * 2. user_interactive set, user_initiated not. With no focus helper
	 * user_initiated mirrors user_interactive, so the child is bound;
	 * the helper registering makes user_initiated its own, unset, class,
	 * and the child must be released rather than left on a mask no
	 * class asks for any more.
	 */
	printf("\n== user_initiated becomes unset while bound ==\n");
	snprintf(config->pc_class_default_user_interactive,
		 sizeof(config->pc_class_default_user_interactive), "%s",
		 "ActiveEcores, ActiveLcores");
	ctx = build(config);
	t_ok(ctx != NULL, "resolver builds");
	if (!ctx)
		return 1;
	t_ok(process_cpuset_apply_pid(ctx, child, 0) == 1,
	     "bound as user_initiated, aliased to user_interactive");
	check_affinity(child, "2-7", "E+LP-E");
	process_cpuset_set_focus_helper_present(ctx, 1);
	t_ok(process_cpuset_attached_count(ctx) == 0,
	     "focus helper registers: user_initiated unset, child released");
	check_affinity(child, all, "back to its pre-lpmd mask");
	t_ok(process_cpuset_apply_pid(ctx, child, 0) == 0,
	     "and a fresh apply_pid leaves it alone");
	process_cpuset_free(ctx);

	/*
	 * 3. user_initiated set, user_interactive not. Focus promotion has no
	 * user_interactive mask to give, so it lifts the class's placement:
	 * the focused child gets its pre-lpmd mask, and gets the class mask
	 * back when focus moves away.
	 */
	printf("\n== focus with user_interactive unset ==\n");
	config->pc_class_default_user_interactive[0] = '\0';
	snprintf(config->pc_class_default_user_initiated,
		 sizeof(config->pc_class_default_user_initiated), "%s",
		 "ActiveLcores");
	ctx = build(config);
	t_ok(ctx != NULL, "resolver builds");
	if (!ctx)
		return 1;
	process_cpuset_set_focus_helper_present(ctx, 1);
	t_ok(process_cpuset_apply_pid(ctx, child, 0) == 1,
	     "bound as user_initiated");
	check_affinity(child, "6-7", "LP-E");
	t_ok(process_cpuset_set_focus_pid(ctx, child, 0) == 0, "focus the child");
	check_affinity(child, all, "promoted to its pre-lpmd mask");
	t_ok(process_cpuset_set_focus_pid(ctx, 0, 0) == 0, "clear focus");
	check_affinity(child, "6-7", "demoted back to LP-E");
	process_cpuset_release_all(ctx);
	check_affinity(child, all, "release_all restores it");
	process_cpuset_free(ctx);

	/*
	 * 4. Focus reported before the PID is bound. The helper sends a
	 * report once, so the PID must be promoted when it is bound, and
	 * again when it is bound anew after release_all().
	 */
	printf("\n== focus before bind ==\n");
	snprintf(config->pc_class_default_user_interactive,
		 sizeof(config->pc_class_default_user_interactive), "%s",
		 "ActivePcores");
	ctx = build(config);
	t_ok(ctx != NULL, "resolver builds");
	if (!ctx)
		return 1;
	process_cpuset_set_focus_helper_present(ctx, 1);
	t_ok(process_cpuset_set_focus_pid(ctx, child, 0) == 0,
	     "focus the child before it is bound");
	check_affinity(child, all, "untouched while unbound");
	t_ok(process_cpuset_apply_pending_focus(ctx) == 0,
	     "nothing to promote while unbound");
	t_ok(process_cpuset_apply_pid(ctx, child, 0) == 1,
	     "bound as user_initiated");
	check_affinity(child, "6-7", "LP-E");
	t_ok(process_cpuset_apply_pending_focus(ctx) == 1,
	     "pending focus promoted once bound");
	check_affinity(child, "0-1", "user_interactive P-cores");
	process_cpuset_release_all(ctx);
	check_affinity(child, all, "release_all restores it");
	t_ok(process_cpuset_apply_pid(ctx, child, 0) == 1, "bound again");
	t_ok(process_cpuset_apply_pending_focus(ctx) == 1,
	     "still focused: promoted again");
	check_affinity(child, "0-1", "user_interactive P-cores");
	t_ok(process_cpuset_set_focus_pid(ctx, 0, 0) == 0, "clear focus");
	check_affinity(child, "6-7", "demoted back to LP-E");
	process_cpuset_release_all(ctx);
	t_ok(process_cpuset_set_focus_pid(ctx, child, 0) == 0,
	     "focus the unbound child again");
	t_ok(process_cpuset_set_focus_pid(ctx, 0, 0) == 0, "and clear it");
	t_ok(process_cpuset_apply_pid(ctx, child, 0) == 1, "bound");
	t_ok(process_cpuset_apply_pending_focus(ctx) == 0,
	     "a cleared report is not applied");
	check_affinity(child, "6-7", "stays LP-E");
	process_cpuset_release_all(ctx);
	t_ok(process_cpuset_set_focus_pid(ctx, child, 0) == 0,
	     "focus the unbound child once more");
	reap_child(child);
	t_ok(process_cpuset_apply_pending_focus(ctx) == 0,
	     "a report for an exited PID is dropped");
	process_cpuset_free(ctx);

	/*
	 * 5. The helper handshake re-places bound user_initiated PIDs. The
	 * new mask is lpmd's, so release_all() must still restore them.
	 */
	printf("\n== release after the helper handshake re-placed it ==\n");
	child = spawn_child();
	t_ok(child > 0, "child %s spawned", CHILD_COMM);
	if (child <= 0)
		return 1;
	ctx = build(config);
	t_ok(ctx != NULL, "resolver builds");
	if (!ctx)
		return 1;
	t_ok(process_cpuset_apply_pid(ctx, child, 0) == 1,
	     "bound as user_initiated, aliased to user_interactive");
	check_affinity(child, "0-1", "P-cores while no helper");
	process_cpuset_set_focus_helper_present(ctx, 1);
	check_affinity(child, "6-7", "helper registers: re-placed on LP-E");
	process_cpuset_release_all(ctx);
	check_affinity(child, all, "release_all restores it");
	t_ok(process_cpuset_apply_pid(ctx, child, 0) == 1, "bound again");
	process_cpuset_set_focus_helper_present(ctx, 0);
	check_affinity(child, "0-1", "helper withdraws: back on P-cores");
	process_cpuset_release_all(ctx);
	check_affinity(child, all, "release_all restores it");
	process_cpuset_free(ctx);
	reap_child(child);

	free_config(config);
	printf("\n%d checks, %d failed\n", t_checks, t_failures);
	return t_failures ? 1 : 0;
}
