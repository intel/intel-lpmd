// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * process_cpuset.h: Library API for per-process CPU affinity
 *
 * Copyright (C) 2026 Intel Corporation. All rights reserved.
 *
 * Library API for per-process CPU affinity via sched_setaffinity(2).
 *
 * Tasks are constrained where they already live: this library never moves
 * a task between cgroups, never creates a cgroup or a transient scope
 * unit, never writes a cgroup cpuset (AllowedCPUs=), never touches a task
 * that already carries an affinity mask of its own, and yields to
 * slice.xml policy (see lpmd_slice_cpuset.c) for any task whose cgroup is
 * already governed by an enforceable <Unit> entry.
 *
 * Affinity masks are inherited across fork(2) and preserved across
 * execve(2), so a child of a constrained task starts out constrained too.
 * Such a mask is not treated as the child's own: the child is bound under
 * its own <Process> entry if it has one, and process_cpuset_release_all()
 * restores descendants still wearing a mask this library wrote even when
 * they were never matched by an entry themselves.
 *
 * sched_setaffinity(2) is the only mechanism, for every PID and on every
 * path including focus promotion. There is no alternative branch to
 * select and no systemd dependency.
 *
 * Designed so it can be linked into intel_lpmd (or any other daemon) and
 * driven from existing event loops, instead of being shipped only as a
 * standalone CLI. The bundled CLI (process_cpuset_main.c) is a thin
 * wrapper around this API.
 *
 * Typical integration sketch:
 *
 *     process_cpuset_t *ctx = process_cpuset_new();
 *     process_cpuset_load_config(ctx, "/etc/intel_lpmd/process_cpuset.xml");
 *     // optional: override CPU groups from LPMD's current view
 *     process_cpuset_set_groups(ctx, "0-3", "4-11", "12-13");
 *     process_cpuset_apply_once(ctx, 0);
 *     ...
 *     process_cpuset_free(ctx);
 *
 * The library is single-threaded; serialize calls externally if needed.
 */

#ifndef PROCESS_CPUSET_H
#define PROCESS_CPUSET_H

#define _GNU_SOURCE
#include <sched.h>
#include <stddef.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct process_cpuset_ctx process_cpuset_t;

/* Create / destroy a context. Returns NULL on allocation failure. */
process_cpuset_t *process_cpuset_new(void);
void process_cpuset_free(process_cpuset_t *ctx);

/*
 * Load configuration from an XML file (same schema as process_cpuset.xml).
 * Replaces any previously loaded entries / groups / class defaults.
 * Returns the number of <Process> entries loaded, or -1 on failure.
 */
int process_cpuset_load_config(process_cpuset_t *ctx, const char *path);

/*
 * Additive load: parse @path and merge its <Process> entries on top of
 * already-loaded ones. Entries whose <Name> matches an existing entry
 * are replaced; new names are appended. <CpuGroups>, <ClassDefaults>,
 * and <DefaultProcess>, if present, also override.
 *
 * Intended for layering a small user-editable XML on top of the system
 * one. Returns the number of entries added or replaced, 0 if the file
 * is missing/empty (treated as success), or -1 on hard parse error.
 */
int process_cpuset_load_config_overlay(process_cpuset_t *ctx, const char *path);

/*
 * Add (or replace) a single <Process> entry at runtime. The CPU mask
 * is taken from the current <ClassDefaults> for @classification.
 *
 * Returns 1 if the entry was newly added, 0 if it replaced an existing
 * entry with the same @name, -1 on error (NULL args, unknown
 * classification, table full).
 */
int process_cpuset_add_entry_ex(process_cpuset_t *ctx, const char *name,
				const char *classification,
				int allow_session);
int process_cpuset_add_entry(process_cpuset_t *ctx, const char *name,
			     const char *classification);

/*
 * Override the CPU group lists at runtime. Any argument may be NULL to
 * leave that group unchanged. Strings are cpuset-style ("0-3,5,8-11").
 * Useful for LPMD which already knows the active P/E/LP-E core sets.
 * Returns 0 on success.
 */
int process_cpuset_set_groups(process_cpuset_t *ctx, const char *p_cores,
			      const char *e_cores, const char *l_cores);

/*
 * Same as process_cpuset_set_groups(), but takes already-built cpu_set_t
 * masks (as produced by sched.h / CPU_SET()). This is the natural fit for
 * intel_lpmd, whose lpmd_cpumask layer already maintains the active P/E/
 * LP-E core sets as cpu_set_t.
 *
 * Any argument may be NULL to leave that group unchanged. setsize is the
 * size in bytes returned by CPU_ALLOC_SIZE(n) for the largest set passed
 * in; pass 0 to use sizeof(cpu_set_t).
 *
 * Returns 0 on success, -1 on error.
 */
int process_cpuset_set_groups_cpuset(process_cpuset_t *ctx,
				     const cpu_set_t *p_cores,
				     const cpu_set_t *e_cores,
				     const cpu_set_t *l_cores, size_t setsize);

/*
 * Override one or more <ClassDefaults> values at runtime, after
 * process_cpuset_load_config() has parsed the file. Each string is a
 * comma- or whitespace-separated list of "ActivePcores" /
 * "ActiveEcores" / "ActiveLcores" tokens (same syntax as the XML).
 * Pass NULL or "" to leave that classification's default unchanged.
 *
 * Loaded <Process> entries that did NOT specify <ActiveCores> have
 * their resolved CPU group mask recomputed against the new defaults.
 * Entries with an explicit per-process <ActiveCores> are left alone.
 *
 * Intended for callers (e.g. intel_lpmd) that want to override the
 * shared process_cpuset.xml defaults from a CPU-model-specific config.
 *
 * Returns 0 on success, -1 on error.
 */
int process_cpuset_override_class_defaults(
	process_cpuset_t *ctx, const char *realtime,
	const char *user_interactive, const char *user_initiated,
	const char *unclassified,
	const char *utility, const char *background,
	const char *game_profile_cpu, const char *game_profile_gpu,
	const char *game_profile_hybrid,
	const char *custom_profile_0, const char *custom_profile_1,
	const char *custom_profile_2);

/*
 * Override one or more per-class uclamp defaults at runtime.
 * Each value accepts:
 *   -2: keep current value unchanged
 *   -1: disable clamp for that bound
 * 0..1024: explicit sched_util_{min,max} value
 *
 * Returns 0 on success, -1 on error.
 */
int process_cpuset_override_class_uclamp_defaults(
	process_cpuset_t *ctx,
	int realtime_min, int realtime_max,
	int user_interactive_min, int user_interactive_max,
	int user_initiated_min, int user_initiated_max,
	int unclassified_min, int unclassified_max,
	int utility_min, int utility_max,
	int background_min, int background_max,
	int game_profile_cpu_min, int game_profile_cpu_max,
	int game_profile_gpu_min, int game_profile_gpu_max,
	int game_profile_hybrid_min, int game_profile_hybrid_max,
	int custom_profile_0_min, int custom_profile_0_max,
	int custom_profile_1_min, int custom_profile_1_max,
	int custom_profile_2_min, int custom_profile_2_max);

/*
 * Scan /proc once and bind any newly-seen matching PIDs with
 * sched_setaffinity(2), in place. PIDs already handled in a previous
 * call are skipped. If dry_run is non-zero, logs what would happen and
 * changes nothing. Returns the number of new PIDs bound this cycle,
 * or -1.
 */
int process_cpuset_apply_once(process_cpuset_t *ctx, int dry_run);

/*
 * Apply configuration to a single PID: find the matching <Process> entry
 * (by cgroup path or comm) and bind the task in place. Intended for
 * event-driven callers (e.g. the kernel proc connector) that already
 * know which PID just appeared.
 *
 * Returns 1 if the PID was newly bound, 0 if no <Process> entry
 * matches / it's already bound / the PID is gone, -1 on error.
 */
int process_cpuset_apply_pid(process_cpuset_t *ctx, pid_t pid, int dry_run);

/*
 * Release every tracked PID, restoring exactly the affinity mask it had
 * before this library touched it. Nothing is migrated and nothing is
 * killed. A PID whose mask changed after we set it (the task or an admin
 * called sched_setaffinity in the meantime) keeps its own mask, and a PID
 * that was recycled is left alone.
 *
 * Also restores untracked descendants of tracked PIDs that still carry,
 * byte for byte, the mask this library wrote to their ancestor -- they
 * inherited it across fork(2) without ever matching a <Process> entry, so
 * nothing else would ever put it back. A descendant that has since set its
 * own affinity no longer matches and is left alone.
 *
 * Returns the number of PIDs restored, or -1.
 */
int process_cpuset_release_all(process_cpuset_t *ctx);

/* Number of PIDs currently tracked as attached. */
size_t process_cpuset_attached_count(const process_cpuset_t *ctx);

/*
 * Returns non-zero if @pid is currently tracked as bound by this
 * context, 0 otherwise.
 */
int process_cpuset_is_attached(const process_cpuset_t *ctx, pid_t pid);

/*
 * Read out the attached PID at index @i (0 <= i < attached_count).
 * On success returns 0 and fills *@pid_out. Returns -1 on out-of-range
 * or NULL ctx.
 */
int process_cpuset_attached_get(const process_cpuset_t *ctx, size_t i,
				pid_t *pid_out);

/*
 * Extended attached-PID lookup. In addition to the data returned by
 * process_cpuset_attached_get(), also yields the classification name
 * ("background"/"foreground"/"realtime"/"invalid") and three flags
 * indicating which CPU groups (P/E/LP-E cores) form the AllowedCPUs
 * set for this PID. The string returned via *@class_out points into
 * static storage owned by the library; do not free it.
 */
int process_cpuset_attached_get_ex(const process_cpuset_t *ctx, size_t i,
				   pid_t *pid_out, const char **class_out,
				   int *use_pcores, int *use_ecores,
				   int *use_lcores);

/*
 * Non-zero if @pid's classification came from the slice it lives in rather
 * than from a <Process> entry (see <UseSliceClassification>). 0 for a PID
 * that is not tracked. Reporting only: the two policies are applied
 * identically once chosen.
 */
int process_cpuset_attached_from_intent(const process_cpuset_t *ctx, pid_t pid);

/*
 * Classification name of attached @pid, as process_cpuset_attached_get_ex()
 * reports it, or NULL if @pid is not tracked. Points into static storage.
 */
const char *process_cpuset_attached_class(const process_cpuset_t *ctx,
					  pid_t pid);

/*
 * Drop @pid's tracking record, for a process that has exited. Returns 1
 * and sets *@class_out (if non-NULL) to its classification name if @pid
 * was tracked, 0 otherwise. The periodic rescan prunes dead PIDs too;
 * this just does it at exit, so the attached set holds only live
 * processes between rescans instead of every one bound since the last.
 */
int process_cpuset_forget_pid(process_cpuset_t *ctx, pid_t pid,
			      const char **class_out);

/*
 * Retrieve the active CPU group lists (cpuset-style strings as given
 * via process_cpuset_set_groups()) for this context. Any of the output
 * pointers may be NULL. Returns 0 on success.
 */
int process_cpuset_groups_get(const process_cpuset_t *ctx, char *p_out,
			      size_t p_cap, char *e_out, size_t e_cap,
			      char *l_out, size_t l_cap);

/* Number of <Process> entries currently loaded. */
int process_cpuset_entry_count(const process_cpuset_t *ctx);

/*
 * Promote @pid to the "user_interactive" CPU set (typically the
 * window/tab currently holding compositor focus). Internally the
 * context remembers the PID's previous mask; calling this again with
 * a different @pid reverts the previous one before promoting the new
 * one. Passing @pid == 0 just demotes the current focus, if any.
 *
 * Only PIDs already tracked in the attached set are promoted. A PID
 * not attached yet is remembered, and process_cpuset_apply_pending_focus()
 * promotes it once the proc connector or a rescan binds it.
 *
 * A nonzero caller UID restricts promotion to that user's processes,
 * including descendants. Returns -EACCES for an unauthorized PID, -1
 * on other errors and 0 on success (including "not attached").
 */
int process_cpuset_set_focus_pid(process_cpuset_t *ctx, pid_t pid, uid_t uid);

/*
 * Promote a focus report that came in before its PID was bound, if the
 * PID is bound now. process_cpuset_release_all() also turns the current
 * focus into such a report. Returns 1 if it promoted the PID, else 0.
 */
int process_cpuset_apply_pending_focus(process_cpuset_t *ctx);

/*
 * Tell the library whether a user-session focus relay (e.g.
 * intel_lpmd_focus_helper) is currently present and will be sending
 * focus-PID events via process_cpuset_set_focus_pid().
 *
 * While no helper is present (the default at startup), the resolved
 * cpuset for the USER_INITIATED class transparently mirrors the
 * USER_INTERACTIVE class -- there is no point starving user-session
 * apps when we have no signal about which one is focused. When the
 * helper announces itself with @present=1, USER_INITIATED starts
 * honoring its own <ClassDefaults>, freeing the USER_INTERACTIVE
 * cpuset for the actually focused PID.
 *
 * On every state change attached USER_INITIATED PIDs are re-pinned
 * to the new mask. Returns 0 on success, -1 on parameter error.
 */
int process_cpuset_set_focus_helper_present(process_cpuset_t *ctx, int present);

/*
 * Log (stderr) the resolved AllowedCPUs cpuset for every
 * classification, plus the active P/E/LP-E core lists. Useful right
 * after process_cpuset_set_groups_cpuset() /
 * process_cpuset_override_class_defaults() to verify what each tier
 * maps to.
 */
void process_cpuset_log_class_defaults(const process_cpuset_t *ctx);

/*
 * Look up a process name in the loaded config and return its
 * classification and resolved CPU affinity string.
 *
 * @name       : process comm (silently truncated to 15 chars to mirror
 *               the /proc/<pid>/comm kernel limit). Case-insensitive.
 * @class_out  : if non-NULL, set to a static classification name string
 *               (e.g. "background"). Do not free.
 * @cpus_out   : if non-NULL, filled with a cpuset-style list of the
 *               resolved AllowedCPUs (e.g. "0-3,8-11"). Falls back to a
 *               symbolic group expression (e.g. "Pcores+Ecores") when the
 *               active CPU groups have not been configured yet.
 * @cpus_cap   : capacity of @cpus_out including the NUL terminator.
 *
 * Returns:
 *   1  named <Process> entry matched
 *   0  no named entry matched; <DefaultProcess> was used
 *  -1  not found (no match and no <DefaultProcess>)
 */
int process_cpuset_classify_name(const process_cpuset_t *ctx,
				 const char *name,
				 const char **class_out,
				 char *cpus_out, size_t cpus_cap);

/*
 * Describe a running process for GET-PID-CLASSIFICATION: whether lpmd
 * bound it and how, what the loaded config says about it now, its nearest
 * bound ancestor if lpmd did not bind it, and its threads' affinity.
 * Multi-line text in @out. Read-only.
 *
 * Returns 0, -ESRCH if there is no such process, -1 on parameter error.
 */
int process_cpuset_describe_pid(const process_cpuset_t *ctx, pid_t pid,
				char *out, size_t cap);

/*
 * Is @classification given CPUs by <ClassDefaults>? An unset class means
 * lpmd leaves tasks of that class alone, which is different from a class
 * that is set but maps to core groups this machine does not have.
 *
 * Returns 1 if set, 0 if not, -1 on invalid input / unknown class.
 */
int process_cpuset_class_is_set(const process_cpuset_t *ctx,
				const char *classification);

/*
 * Resolve a classification's effective default AllowedCPUs list under
 * the current CPU groups and class-default table.
 *
 * @classification accepts the same aliases as XML (for example
 * "GameProfileGPU" / "game_profile_gpu").
 *
 * An unset class resolves to an empty list.
 *
 * Returns 0 on success, -1 on invalid input / unknown class / mask
 * build error.
 */
int process_cpuset_get_class_cpulist(const process_cpuset_t *ctx,
				     const char *classification,
				     char *cpus_out, size_t cpus_cap);

#ifdef __cplusplus
}
#endif

#endif /* PROCESS_CPUSET_H */
