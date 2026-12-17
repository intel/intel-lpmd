// SPDX-License-Identifier: GPL-2.0-or-later
/* Copyright (C) 2026 Intel Corporation */

#define _GNU_SOURCE
#include <systemd/sd-bus.h>
#include "lpmd.h"

/* Support for LPM_CPU_CGROUPV2 */
#define PATH_CGROUP			"/sys/fs/cgroup"
#define PATH_CG2_SUBTREE_CONTROL	PATH_CGROUP "/cgroup.subtree_control"

#define SYSTEMD_CGROUP_UNIT_COUNT 3

static const char *const systemd_cgroup_units[SYSTEMD_CGROUP_UNIT_COUNT] = {
	"system.slice",
	"user.slice",
	"machine.slice",
};

/*
 * AllowedCPUs= as systemd exposed it before this daemon touched anything. The
 * value is kept as the exact byte array the property carries, so that it can be
 * put back byte for byte -- including the empty array, which is what an
 * administrator who never set the property has and which is not the same thing
 * as the online CPU mask.
 *
 * "saved" distinguishes "the property was read and was empty" from "the unit
 * could not be read at all". A unit that could not be read is never written
 * either, because what cannot be read cannot be restored.
 */
struct systemd_allowed_cpus_snapshot {
	uint8_t *values;
	size_t size;
	int saved;
};

static struct systemd_allowed_cpus_snapshot
	systemd_allowed_cpus[SYSTEMD_CGROUP_UNIT_COUNT];
static int systemd_allowed_cpus_saved;
/* Set only when this invocation enabled the cpuset subtree controller. */
static int cgroup_controller_added;
static int isolate_cgroup_created;

static void free_systemd_allowed_cpus_snapshot(void)
{
	for (int i = 0; i < SYSTEMD_CGROUP_UNIT_COUNT; i++) {
		free(systemd_allowed_cpus[i].values);
		systemd_allowed_cpus[i].values = NULL;
		systemd_allowed_cpus[i].size = 0;
		systemd_allowed_cpus[i].saved = 0;
	}
	systemd_allowed_cpus_saved = 0;
}

/* Read the exact byte-array value systemd currently exposes for one unit. */
static int read_allowed_cpus(const char *unit, uint8_t **values,
				     size_t *size)
{
	sd_bus_error error = SD_BUS_ERROR_NULL;
	sd_bus_message *unit_reply = NULL;
	sd_bus_message *property_reply = NULL;
	sd_bus *bus = NULL;
	const char *unit_path;
	const void *data;
	size_t n;
	int ret;

	if (!unit || !values || !size)
		return -1;
	*values = NULL;
	*size = 0;

	ret = sd_bus_open_system(&bus);
	if (ret < 0)
		goto finish;
	ret = sd_bus_call_method(bus, "org.freedesktop.systemd1",
				 "/org/freedesktop/systemd1",
				 "org.freedesktop.systemd1.Manager", "GetUnit",
				 &error, &unit_reply, "s", unit);
	if (ret < 0)
		goto finish;
	ret = sd_bus_message_read(unit_reply, "o", &unit_path);
	if (ret < 0)
		goto finish;

	ret = sd_bus_call_method(bus, "org.freedesktop.systemd1", unit_path,
				 "org.freedesktop.DBus.Properties", "Get", &error,
				 &property_reply, "ss",
				 "org.freedesktop.systemd1.Slice",
				 "AllowedCPUs");
	if (ret < 0)
		goto finish;
	ret = sd_bus_message_enter_container(property_reply,
						     SD_BUS_TYPE_VARIANT, "ay");
	if (ret < 0)
		goto finish;
	ret = sd_bus_message_read_array(property_reply, SD_BUS_TYPE_BYTE,
					      &data, &n);
	if (ret < 0)
		goto finish;
	if (n) {
		*values = malloc(n);
		if (!*values) {
			ret = -ENOMEM;
			goto finish;
		}
		memcpy(*values, data, n);
	}
	*size = n;
	ret = sd_bus_message_exit_container(property_reply);

finish:
	if (ret < 0)
		lpmd_log_info("Failed to read AllowedCPUs for %s: %s\n", unit,
			      error.message ? error.message : strerror(-ret));
	sd_bus_error_free(&error);
	sd_bus_message_unref(property_reply);
	sd_bus_message_unref(unit_reply);
	sd_bus_unref(bus);
	if (ret < 0) {
		free(*values);
		*values = NULL;
		*size = 0;
	}
	return ret < 0 ? -1 : 0;
}

/*
 * Snapshot AllowedCPUs= for the units this daemon may write.
 *
 * A unit that cannot be read is skipped rather than treated as fatal. GetUnit
 * only resolves units systemd currently has in memory, and machine.slice in
 * particular is shipped separately from systemd itself and is absent on hosts
 * that never run containers or VMs. Failing here would leave such a host with
 * no cpuset mechanism at all. Returns -1 only when not a single unit could be
 * read, which means the daemon cannot do this job on this system.
 */
static int snapshot_systemd_allowed_cpus(void)
{
	int usable = 0;

	free_systemd_allowed_cpus_snapshot();
	for (int i = 0; i < SYSTEMD_CGROUP_UNIT_COUNT; i++) {
		if (read_allowed_cpus(systemd_cgroup_units[i],
				      &systemd_allowed_cpus[i].values,
				      &systemd_allowed_cpus[i].size) < 0) {
			lpmd_log_info("\t%s is not available, it will not be modified\n",
				      systemd_cgroup_units[i]);
			continue;
		}
		systemd_allowed_cpus[i].saved = 1;
		usable++;
	}

	if (!usable) {
		lpmd_log_error("No systemd slice could be read, cgroup mode unusable\n");
		free_systemd_allowed_cpus_snapshot();
		return -1;
	}

	systemd_allowed_cpus_saved = 1;
	return 0;
}

/* Return whether the root cgroup already enables the cpuset controller. */
static int cgroup_cpuset_enabled(void)
{
	char buf[MAX_STR_LENGTH];
	FILE *file;
	char *saveptr;
	char *token;

	file = fopen(PATH_CG2_SUBTREE_CONTROL, "r");
	if (!file) {
		lpmd_log_info("Failed to read %s: %s\n", PATH_CG2_SUBTREE_CONTROL,
			      strerror(errno));
		return -1;
	}

	while (fgets(buf, sizeof(buf), file)) {
		for (token = strtok_r(buf, " \t\n", &saveptr); token;
		     token = strtok_r(NULL, " \t\n", &saveptr)) {
			if (!strcmp(token, "cpuset")) {
				fclose(file);
				return 1;
			}
		}
	}

	if (ferror(file)) {
		lpmd_log_info("Failed to read %s: %s\n", PATH_CG2_SUBTREE_CONTROL,
			      strerror(errno));
		fclose(file);
		return -1;
	}
	fclose(file);
	return 0;
}

static int update_allowed_cpus(const char *unit, uint8_t *vals, int size)
{
	sd_bus_error error = SD_BUS_ERROR_NULL;
	sd_bus_message *m = NULL;
	char buf[MAX_STR_LENGTH];
	sd_bus *bus = NULL;
	int offset;
	int ret;
	int i;

	/*
	 * A NULL value array is the empty AllowedCPUs=, which is what a unit an
	 * administrator never touched reports, and it always arrives with size
	 * 0. Any other pairing is a caller bug, and not a harmless one: both the
	 * append below and the log loop would read size bytes from a value that
	 * is not there.
	 */
	if (!vals && size) {
		lpmd_log_error("%s: %d bytes of AllowedCPUs= with no value\n",
			       unit, size);
		return -1;
	}

	ret = sd_bus_open_system(&bus);
	if (ret < 0) {
		lpmd_log_info("Failed to connect to system bus: %s\n", strerror(-ret));
		goto finish;
	}

	ret = sd_bus_message_new_method_call(bus, &m, "org.freedesktop.systemd1", "/org/freedesktop/systemd1",
					     "org.freedesktop.systemd1.Manager", "SetUnitProperties");
	if (ret < 0) {
		lpmd_log_info("Failed to issue method call: %s\n", error.message);
		goto finish;
	}

	ret = sd_bus_message_append(m, "sb", unit, 1);
	if (ret < 0) {
		lpmd_log_info("Failed to append unit: %s\n", error.message);
		goto finish;
	}

	ret = sd_bus_message_open_container(m, SD_BUS_TYPE_ARRAY, "(sv)");
	if (ret < 0) {
		lpmd_log_info("Failed to append array: %s\n", error.message);
		goto finish;
	}

	ret = sd_bus_message_open_container(m, SD_BUS_TYPE_STRUCT, "sv");
	if (ret < 0) {
		lpmd_log_info("Failed to open container struct: %s\n", error.message);
		goto finish;
	}

	ret = sd_bus_message_append_basic(m, SD_BUS_TYPE_STRING, "AllowedCPUs");
	if (ret < 0) {
		lpmd_log_info("Failed to append string: %s\n", error.message);
		goto finish_1;
	}

	ret = sd_bus_message_open_container(m, 'v', "ay");
	if (ret < 0) {
		lpmd_log_info("Failed to open container: %s\n", error.message);
		goto finish_2;
	}

	/* sd-bus accepts a non-NULL pointer even for the empty exact value. */
	{
		static const uint8_t empty;

		ret = sd_bus_message_append_array(m, 'y', vals ? vals : &empty,
						  size);
	}
	if (ret < 0) {
		lpmd_log_info("Failed to append allowed_cpus: %s\n", error.message);
		goto finish_2;
	}

	offset = snprintf(buf, MAX_STR_LENGTH, "\tSending Dbus message to systemd: %s: ", unit);
	for (i = 0; i < size; i++) {
		if (offset < MAX_STR_LENGTH)
			offset += snprintf(buf + offset, MAX_STR_LENGTH - offset, "0x%02x ", vals[i]);
	}
	buf[MAX_STR_LENGTH - 1] = '\0';
	lpmd_log_info("%s\n", buf);

	sd_bus_message_close_container(m);

finish_2:
	sd_bus_message_close_container(m);

finish_1:
	  sd_bus_message_close_container(m);

finish:
	if (ret >= 0) {
		ret = sd_bus_call(bus, m, 0, &error, NULL);
		if (ret < 0)
			lpmd_log_info("Failed to call: %s\n", error.message);
	}

	sd_bus_error_free(&error);
	sd_bus_message_unref(m);
	sd_bus_unref(bus);

	return ret < 0 ? -1 : 0;
}

/*
 * Put AllowedCPUs= back exactly as it was found, for the units that were read
 * successfully. Units that were never snapshotted were never written, so there
 * is nothing to undo for them.
 */
static int restore_systemd_cgroup_snapshot(void)
{
	int ret = 0;

	if (!systemd_allowed_cpus_saved)
		return -1;
	for (int i = 0; i < SYSTEMD_CGROUP_UNIT_COUNT; i++) {
		if (!systemd_allowed_cpus[i].saved)
			continue;
		if (update_allowed_cpus(systemd_cgroup_units[i],
					 systemd_allowed_cpus[i].values,
					 (int)systemd_allowed_cpus[i].size))
			ret = -1;
	}

	return ret;
}

/* Parse a kernel cpulist ("0-3,8") into @bits, laid out like the
 * AllowedCPUs= values (bit n of byte n / 8). */
static int cpulist_to_bits(const char *s, uint8_t *bits, int size)
{
	memset(bits, 0, size);
	while (*s && *s != '\n') {
		char *end;
		long a = strtol(s, &end, 10), b;

		if (end == s)
			return -1;
		b = a;
		if (*end == '-') {
			s = end + 1;
			b = strtol(s, &end, 10);
			if (end == s)
				return -1;
		}
		if (a < 0 || b < a)
			return -1;
		/* Bound the loop by the bitmap, not by what the file says. */
		if (b >= (long)size * 8)
			b = (long)size * 8 - 1;
		for (long c = a; c <= b; c++)
			bits[c / 8] |= 1 << (c % 8);
		s = end;
		if (*s == ',')
			s++;
	}
	return 0;
}

/*
 * Widen the slices to every online CPU, and wait until the kernel has done
 * it, before restore_systemd_cgroup_snapshot() puts their AllowedCPUs= back.
 *
 * Clearing the last AllowedCPUs= that needs the cpuset controller makes
 * systemd remove the controller, and the kernel does not widen tasks when
 * a cpuset goes away: they keep the low-power mask. On a system that does
 * not enable cpuset at boot (Ubuntu does not), leaving a low-power state
 * left the whole desktop on the LP E-cores, and no later cgroup change put
 * it back. A cpuset that grows while it still exists does widen its tasks,
 * so grow it first. Waits up to about a second for systemd, which applies
 * properties after returning from the D-Bus call.
 */
static void widen_systemd_slices(void)
{
	int size = get_max_cpus() / 8;
	uint8_t *online = get_cgroup_systemd_vals(CPUMASK_ONLINE);
	uint8_t *cur;
	char path[MAX_STR_LENGTH], list[MAX_STR_LENGTH];
	int tries;

	if (!systemd_allowed_cpus_saved || !online || size <= 0)
		return;

	for (int i = 0; i < SYSTEMD_CGROUP_UNIT_COUNT; i++)
		if (systemd_allowed_cpus[i].saved)
			(void)update_allowed_cpus(systemd_cgroup_units[i], online, size);

	cur = calloc(1, size);
	if (!cur)
		return;
	for (tries = 0; tries < 100; tries++) {
		int pending = 0;

		for (int i = 0; i < SYSTEMD_CGROUP_UNIT_COUNT; i++) {
			if (!systemd_allowed_cpus[i].saved)
				continue;
			snprintf(path, sizeof(path), "%s/%s/cpuset.cpus.effective",
				 PATH_CGROUP, systemd_cgroup_units[i]);
			/* No cpuset for the unit: nothing for the kernel to widen. */
			if (lpmd_read_str(path, list, sizeof(list)))
				continue;
			list[sizeof(list) - 1] = '\0';
			if (cpulist_to_bits(list, cur, size) || memcmp(cur, online, size))
				pending = 1;
		}
		if (!pending)
			break;
		usleep(10000);
	}
	free(cur);
	if (tries == 100)
		lpmd_log_warn("cgroup: slices not widened 1 s after restoring all CPUs\n");
}

static int update_systemd_cgroup(struct lpmd_config_state_t *state)
{
	int size = get_max_cpus() / 8;
	uint8_t *vals;
	int ret = 0;

	if (!systemd_allowed_cpus_saved)
		return -1;

	vals = get_cgroup_systemd_vals(state->cpumask_idx);
	if (!vals)
		return -1;

	for (int i = 0; i < SYSTEMD_CGROUP_UNIT_COUNT; i++) {
		if (!systemd_allowed_cpus[i].saved)
			continue;
		ret = update_allowed_cpus(systemd_cgroup_units[i], vals, size);
		if (ret) {
			(void)restore_systemd_cgroup_snapshot();
			return ret;
		}
	}

	return ret;
}

static int process_cpu_cgroupv2(struct lpmd_config_state_t *state)
{
	int cpuset_enabled;
	int ret;

	if (cpumask_equal(state->cpumask_idx, CPUMASK_ONLINE)) {
		/*
		 * Leaving low-power mode: drop the per-unit refinements before
		 * putting the top-level slices back, so no unit is left holding
		 * a narrower runtime property than its parent. This also has to
		 * precede the "-cpuset" below, since the controller has to be
		 * enabled for the per-unit writes to take.
		 */
		lpmd_slice_cpuset_restore();
		widen_systemd_slices();
		if (restore_systemd_cgroup_snapshot())
			return 1;
		if (cgroup_controller_added) {
			if (lpmd_write_str(PATH_CG2_SUBTREE_CONTROL, "-cpuset",
					    LPMD_LOG_DEBUG))
				return 1;
			cgroup_controller_added = 0;
		}
		return 0;
	}

	cpuset_enabled = cgroup_cpuset_enabled();
	if (cpuset_enabled < 0)
		return 1;
	if (!cpuset_enabled) {
		if (lpmd_write_str(PATH_CG2_SUBTREE_CONTROL, "+cpuset",
				    LPMD_LOG_DEBUG))
			return 1;
		cgroup_controller_added = 1;
	}

	ret = update_systemd_cgroup(state);
	if (ret)
		return ret;

	/*
	 * Then refine individual units from slice.xml. Ordering matters: the
	 * per-unit masks are intersected against the parent slice, which the
	 * call above has just moved. No-op unless <UseSliceCpuset> is set.
	 */
	lpmd_slice_cpuset_apply(0);
	return 0;
}

static enum cpumask_idx last_applied_cpumask = CPUMASK_NONE;

enum cgroup_backend {
	CGROUP_BACKEND_NONE,
	CGROUP_BACKEND_SYSTEMD,
	CGROUP_BACKEND_ISOLATE,
};

/* Only clean up a backend that this invocation explicitly initialized. */
static enum cgroup_backend active_backend = CGROUP_BACKEND_NONE;

/*
 * PROCESS-PRECONFIG applies the configured policy without ever driving a
 * low-power transition, so it cannot reach slice.xml through
 * process_cpu_cgroupv2(): that function only refines units on the branch it
 * takes when *entering* a low-power state, and process_cgroup() short-circuits
 * on "cpumask unchanged" long before it anyway.
 *
 * Apply the per-unit masks directly instead. Two differences from the
 * low-power path, both deliberate:
 *
 *   - the top-level slices are left wide. Narrowing them is the global
 *     transition this state exists to avoid, and per-unit masks are
 *     intersected against the parent, so leaving the parent at every CPU is
 *     what makes the per-unit value the effective one.
 *   - cpuset stays enabled on the root subtree for as long as the state
 *     lasts. cgroup_init() turns it on at startup for the cgroup modes, but
 *     a previous exit from low-power mode will have turned it back off, and
 *     without it a per-unit AllowedCPUs= is accepted and silently ignored.
 *
 * Enabling it goes through the same cgroup_controller_added bookkeeping as
 * process_cpu_cgroupv2(), so that a controller an administrator had already
 * enabled is never disabled on the way out.
 */
int cgroup_apply_slices_no_transition(struct lpmd_config_t *config)
{
	int cpuset_enabled;

	if (config->mode != LPM_CPU_CGROUPV2 || !config->use_slice_cpuset)
		return 0;

	if (active_backend == CGROUP_BACKEND_NONE) {
		lpmd_log_debug("Skip slice cpuset: no backend was initialized\n");
		return 0;
	}

	cpuset_enabled = cgroup_cpuset_enabled();
	if (cpuset_enabled < 0)
		return 1;
	if (!cpuset_enabled) {
		if (lpmd_write_str(PATH_CG2_SUBTREE_CONTROL, "+cpuset",
				    LPMD_LOG_DEBUG))
			return 1;
		cgroup_controller_added = 1;
	}

	lpmd_slice_cpuset_apply(0);
	return 0;
}

/*
 * Undo the above. Needed because the ordinary teardown lives on the
 * process_cgroup() path, which "cpumask unchanged" can skip: leaving
 * PROCESS-PRECONFIG for OFF changes no cpumask, so nothing else would drop
 * the per-unit properties this state wrote.
 */
int cgroup_restore_slices_no_transition(struct lpmd_config_t *config)
{
	if (config->mode != LPM_CPU_CGROUPV2 || !config->use_slice_cpuset)
		return 0;

	lpmd_slice_cpuset_restore();

	if (cgroup_controller_added) {
		if (lpmd_write_str(PATH_CG2_SUBTREE_CONTROL, "-cpuset",
				    LPMD_LOG_DEBUG))
			return 1;
		cgroup_controller_added = 0;
	}

	return 0;
}

/* Support for cgroup based cpu isolation */
static int process_cpu_isolate(struct lpmd_config_state_t *state)
{
	if (lpmd_write_str("/sys/fs/cgroup/lpm/cpuset.cpus.partition", "member", LPMD_LOG_DEBUG))
		return 1;

	if (!cpumask_equal(state->cpumask_idx, CPUMASK_ONLINE)) {
		if (lpmd_write_str("/sys/fs/cgroup/lpm/cpuset.cpus.exclusive", get_cpu_isolation_str(state->cpumask_idx), LPMD_LOG_DEBUG))
			return 1;
		if (lpmd_write_str("/sys/fs/cgroup/lpm/cpuset.cpus.partition", "isolated", LPMD_LOG_DEBUG))
			return 1;
		if (lpmd_write_str("/sys/fs/cgroup/lpm/cpuset.cpus", get_cpu_isolation_str(state->cpumask_idx), LPMD_LOG_DEBUG))
			return 1;
	} else {
		if (lpmd_write_str("/sys/fs/cgroup/lpm/cpuset.cpus", get_cpu_isolation_str(CPUMASK_ONLINE), LPMD_LOG_DEBUG))
			return 1;
	}

	return 0;
}

static void cgroup_forget_state(void)
{
	last_applied_cpumask = CPUMASK_NONE;
	active_backend = CGROUP_BACKEND_NONE;
	cgroup_controller_added = 0;
	isolate_cgroup_created = 0;
	free_systemd_allowed_cpus_snapshot();
}

/*
 * Undo what this invocation did, and only that.
 *
 * Nothing here is driven by what the system currently looks like, because this
 * daemon cannot tell a cpuset an administrator set from one it set itself.
 * Every change is tracked as it is made and reverted from that record, so a
 * mode that wrote nothing cleans up nothing.
 */
int cgroup_cleanup(struct lpmd_config_t *config)
{
	DIR *dir;
	int ret = 0;

	if (active_backend == CGROUP_BACKEND_NONE) {
		lpmd_log_debug("cgroup cleanup: nothing to undo (Mode %d)\n",
			       config ? config->mode : LPM_CPU_NONE);
		cgroup_forget_state();
		return 0;
	}

	if (active_backend == CGROUP_BACKEND_ISOLATE) {
		if (isolate_cgroup_created) {
			dir = opendir("/sys/fs/cgroup/lpm");
			if (dir) {
				closedir(dir);
				if (rmdir("/sys/fs/cgroup/lpm"))
					ret = -1;
			}
		}
	} else if (active_backend == CGROUP_BACKEND_SYSTEMD) {
		widen_systemd_slices();
		if (restore_systemd_cgroup_snapshot())
			ret = -1;
	}

	if (cgroup_controller_added &&
	    lpmd_write_str(PATH_CG2_SUBTREE_CONTROL, "-cpuset",
			    LPMD_LOG_DEBUG))
		ret = -1;

	if (ret)
		return ret;

	cgroup_forget_state();
	return 0;
}

int cgroup_init(struct lpmd_config_t *config)
{
	int cpuset_enabled;
	int mkdir_ret;

	cgroup_forget_state();

	if (!config)
		return 1;

	/*
	 * Only the modes that actually apply a cpuset may touch the cgroup
	 * hierarchy. Enabling the cpuset controller is a system-wide change, so
	 * it must not happen for a mode that will never use it.
	 */
	if (config->mode != LPM_CPU_CGROUPV2 && config->mode != LPM_CPU_ISOLATE) {
		lpmd_log_info("Mode %d: no cpuset mechanism, skip cgroup init\n",
			      config->mode);
		return 0;
	}

	/*
	 * Record AllowedCPUs= before the first write, so that exit can put back
	 * what was there rather than guessing that it was the online mask.
	 */
	if (config->mode == LPM_CPU_CGROUPV2 &&
	    snapshot_systemd_allowed_cpus() < 0)
		return 1;

	cpuset_enabled = cgroup_cpuset_enabled();
	if (cpuset_enabled < 0) {
		free_systemd_allowed_cpus_snapshot();
		return 1;
	}
	if (!cpuset_enabled) {
		if (lpmd_write_str(PATH_CG2_SUBTREE_CONTROL, "+cpuset",
				    LPMD_LOG_DEBUG)) {
			free_systemd_allowed_cpus_snapshot();
			return 1;
		}
		cgroup_controller_added = 1;
	}

	if (config->mode == LPM_CPU_ISOLATE) {
		mkdir_ret = mkdir("/sys/fs/cgroup/lpm", 0744);
		if (mkdir_ret && errno != EEXIST)
			goto err;
		if (mkdir_ret == 0) {
			isolate_cgroup_created = 1;
		} else {
			DIR *dir = opendir("/sys/fs/cgroup/lpm");

			if (!dir)
				goto err;
			closedir(dir);
		}
		active_backend = CGROUP_BACKEND_ISOLATE;
	} else {
		active_backend = CGROUP_BACKEND_SYSTEMD;
	}

	return 0;

err:
	if (cgroup_controller_added)
		(void)lpmd_write_str(PATH_CG2_SUBTREE_CONTROL, "-cpuset",
				     LPMD_LOG_DEBUG);
	cgroup_forget_state();
	return 1;
}

int process_cgroup(struct lpmd_config_t *config, struct lpmd_config_state_t *state)
{
	enum lpm_cpu_process_mode mode = config->mode;
	int ret;

	if (state->cpumask_idx == CPUMASK_NONE) {
		lpmd_log_debug("Ignore cgroup processing - CPUMASK empty\n");
		return 0;
	}

	/*
	 * A state asked for a CPU mask, but no cpuset mechanism is configured.
	 * Say so, and say what would have been applied: otherwise a transition
	 * that deliberately changed no CPU affinity is indistinguishable from
	 * one that was never requested. This covers HFI as well, because the
	 * HFI mask arrives here like any other and is dropped at this point.
	 *
	 * Returning before last_applied_cpumask is set also means a later
	 * switch to a cpuset mode does not believe a mask is already applied.
	 */
	if (mode == LPM_CPU_NONE) {
		/* NULL when the mask is unallocated or has no CPUs set. */
		char *cpus = get_cpus_str(state->cpumask_idx, false);

		lpmd_log_debug(
			"Skip cgroup: state %s requested CPU mask [%s], <Mode>-1</Mode> disables all cpuset changes\n",
			state->name, cpus ? cpus : "");
		return 0;
	}

	if (active_backend == CGROUP_BACKEND_NONE) {
		lpmd_log_debug("Skip cgroup: no backend was initialized\n");
		return 0;
	}

	/*
	 * HFI cpumask can't currently be used with last_applied_cpumask because
	 * CPUMASK_HFI takes on different values at the same index.
	 *
	 * TODO: Rewrite HFI with separate cpumasks instead of using the same
	 * one.
	 */
	if (last_applied_cpumask != CPUMASK_NONE &&
	    cpumask_equal(state->cpumask_idx, last_applied_cpumask)) {
		if (state->cpumask_idx == CPUMASK_HFI) {
			/* Don't update cgroups if HFI is enabled and it wasn't a reason for the update */
			if (!(config->data.need_update & (1 << UPDATE_HFI))) {
				lpmd_log_debug("Ignore cgroup processing - HFI enabled\n");
				return 0;
			}
		} else {
			lpmd_log_debug("Skip cgroup: cpumask unchanged\n");
			return 0;
		}
	}

	lpmd_log_info ("Process Cgroup ...\n");
	if (mode == LPM_CPU_CGROUPV2)
		ret = process_cpu_cgroupv2(state);
	else if (mode == LPM_CPU_ISOLATE)
		ret = process_cpu_isolate(state);
	else
		ret = 0;

	if (!ret)
		last_applied_cpumask = state->cpumask_idx;
	return ret;
}
