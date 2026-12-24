// SPDX-License-Identifier: GPL-2.0-or-later
/* Copyright (C) 2026 Intel Corporation */

#include "lpmd.h"
#include <upower.h>
#include <time.h>
#include "wlt_proxy.h"

static struct lpmd_config_t lpmd_config;

struct lpmd_config_t *get_lpmd_config(void)
{
	return &lpmd_config;
}

static UpClient *upower_client;

static pthread_mutex_t lpmd_mutex;

int lpmd_lock(void)
{
	return pthread_mutex_lock(&lpmd_mutex);
}

int lpmd_unlock(void)
{
	return pthread_mutex_unlock(&lpmd_mutex);
}

static int has_hfi_capability(void)
{
	unsigned int eax = 0, ebx = 0, ecx = 0, edx = 0;

	cpuid(6, eax, ebx, ecx, edx);
	if (eax & (1 << 19)) {
		lpmd_log_info("HFI capability detected\n");
		return 1;
	}
	return 0;
}

/* Main functions */

static int write_pipe_fd;

static void lpmd_send_message(enum message_name_t msg_id, int size, unsigned char *msg);

/*
 * The process_cpuset and slice_cpuset state belongs to the core thread:
 * the rescan, the proc connector events and the state machine all change
 * it there, without a lock, and the tracked-process array can be
 * reallocated under a reader. Work that other threads (the D-Bus
 * handlers, on the GLib main loop) need done on that state is run on the
 * core thread through lpmd_core_call(), which waits for the result.
 *
 * A call carries a copy of its data, so a caller that gives up waiting
 * never leaves the core thread pointing at its stack. Whichever side
 * finishes with the call last frees it.
 */
#define CORE_CALL_TIMEOUT_SECONDS	3

struct lpmd_core_call_t {
	int (*fn)(void *data);
	int result;
	int done;
	int refs;
	size_t size;
	unsigned char data[];
};

static pthread_mutex_t core_call_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t core_call_cond = PTHREAD_COND_INITIALIZER;
static pthread_t core_thread;
static int core_thread_state; /* 0 not started, 1 running, 2 exited */

static void core_call_put(struct lpmd_core_call_t *call)
{
	/* core_call_lock held */
	if (--call->refs == 0)
		free(call);
}

/* Core thread: run a call received over the pipe. */
static void core_call_run(struct lpmd_core_call_t *call)
{
	int result = call->fn(call->data);

	pthread_mutex_lock(&core_call_lock);
	call->result = result;
	call->done = 1;
	pthread_cond_broadcast(&core_call_cond);
	core_call_put(call);
	pthread_mutex_unlock(&core_call_lock);
}

/*
 * Run fn(data) on the core thread and wait for it. @data (@size bytes) is
 * copied in, and copied back out once fn has run, so fn may return
 * results through it. *result gets fn's return value.
 *
 * Returns 0 once fn has run, -ESRCH if there is no core thread (not
 * started yet, or exited), -ETIMEDOUT if it did not run fn in time, or
 * -ENOMEM.
 */
int lpmd_core_call(int (*fn)(void *data), void *data, size_t size, int *result)
{
	struct lpmd_core_call_t *call;
	struct timespec deadline;
	int ret = 0, state;

	pthread_mutex_lock(&core_call_lock);
	state = core_thread_state;
	pthread_mutex_unlock(&core_call_lock);

	if (state == 1 && pthread_equal(pthread_self(), core_thread)) {
		*result = fn(data);
		return 0;
	}
	/* Not started yet, or exited: nothing would read the pipe. */
	if (state != 1)
		return -ESRCH;

	call = calloc(1, sizeof(*call) + size);
	if (!call)
		return -ENOMEM;
	call->fn = fn;
	call->refs = 2;
	call->size = size;
	if (size)
		memcpy(call->data, data, size);

	lpmd_send_message(LPMD_CORE_CALL, sizeof(call), (unsigned char *)&call);

	clock_gettime(CLOCK_REALTIME, &deadline);
	deadline.tv_sec += CORE_CALL_TIMEOUT_SECONDS;

	pthread_mutex_lock(&core_call_lock);
	while (!call->done && core_thread_state != 2 && !ret)
		ret = pthread_cond_timedwait(&core_call_cond, &core_call_lock,
					     &deadline);
	if (call->done) {
		ret = 0;
		*result = call->result;
		if (size)
			memcpy(data, call->data, size);
	} else {
		lpmd_log_warn("core thread did not run a D-Bus request in time\n");
		ret = core_thread_state == 2 ? -ESRCH : -ETIMEDOUT;
	}
	core_call_put(call);
	pthread_mutex_unlock(&core_call_lock);

	return ret;
}

static void lpmd_send_message(enum message_name_t msg_id, int size, unsigned char *msg)
{
	struct message_capsul_t msg_cap;
	int result;

	memset(&msg_cap, 0, sizeof(struct message_capsul_t));

	msg_cap.msg_id = msg_id;
	msg_cap.msg_size = (size > MAX_MSG_SIZE) ? MAX_MSG_SIZE : size;
	if (msg)
		memcpy(msg_cap.msg, msg, msg_cap.msg_size);

	result = write(write_pipe_fd, &msg_cap, sizeof(struct message_capsul_t));
	if (result < 0)
		lpmd_log_warn("Write to pipe failed\n");
}

static int core_process_cpuset_uninit(void *data)
{
	(void)data;
	lpmd_process_cpuset_uninit();
	return 0;
}

void lpmd_terminate(void)
{
	restore_intel_pstate_mode();

	/*
	 * Restore affinity on every managed PID synchronously here, so that
	 * every termination path (SIGINT/SIGTERM handler, D-Bus Terminate
	 * from `systemctl stop intel_lpmd` or `intel_lpmd_control`) unbinds
	 * before the process exits rather than racing the 1s grace period
	 * below. The worker's later call is a safe no-op (g_pc_ctx is NULL
	 * after this). It runs on the core thread, which may be in the
	 * middle of a rescan. Only when there is no core thread is it done
	 * here; if that thread does not get to it in time, its own uninit on
	 * the way out still runs.
	 */
	if (lpmd_core_call(core_process_cpuset_uninit, NULL, 0, &(int){0}) ==
	    -ESRCH)
		lpmd_process_cpuset_uninit ();

	lpmd_send_message (TERMINATE, 0, NULL);
	sleep (1);
	if (upower_client)
		g_clear_object(&upower_client);
}

void lpmd_force_on(void)
{
	lpmd_send_message(LPM_FORCE_ON, 0, NULL);
}

void lpmd_force_off(void)
{
	lpmd_send_message(LPM_FORCE_OFF, 0, NULL);
}

void lpmd_set_auto(void)
{
	lpmd_send_message(LPM_AUTO, 0, NULL);
}

void lpmd_set_process_preconfig(void)
{
	lpmd_send_message (LPM_PROCESS_PRECONFIG, 0, NULL);
}

#define LPMD_NUM_OF_POLL_FDS	6

static pthread_t lpmd_core_main;
static pthread_attr_t lpmd_attr;

static struct pollfd poll_fds[LPMD_NUM_OF_POLL_FDS];
static int poll_fd_cnt;

static int idx_pipe_fd = -1;
static int idx_uevent_fd = -1;
static int idx_hfi_fd = -1;
static int idx_wlt_fd = -1;
static int idx_pc_conn_fd = -1;

#include <gio/gio.h>

static GDBusProxy *power_profiles_daemon;

static enum power_profile_daemon_mode ppd_mode = PPD_INVALID;

int get_ppd_mode(void)
{
	return __atomic_load_n(&ppd_mode, __ATOMIC_ACQUIRE);
}

static void power_profiles_changed_cb(void)
{
	g_autoptr(GVariant)
	active_profile_v = NULL;

	active_profile_v = g_dbus_proxy_get_cached_property(power_profiles_daemon,
							    "ActiveProfile");

	if (active_profile_v && g_variant_is_of_type(active_profile_v, G_VARIANT_TYPE_STRING)) {
		const char *active_profile = g_variant_get_string(active_profile_v, NULL);

		lpmd_log_debug("%s: %s\n", __func__, active_profile);

		if (strcmp(active_profile, "power-saver") == 0) {
			__atomic_store_n(&ppd_mode, PPD_POWERSAVER, __ATOMIC_RELEASE);
			lpmd_send_message(lpmd_config.powersaver_def, 0, NULL);
		} else if (strcmp(active_profile, "performance") == 0) {
			__atomic_store_n(&ppd_mode, PPD_PERFORMANCE, __ATOMIC_RELEASE);
			lpmd_send_message(lpmd_config.performance_def, 0, NULL);
		} else if (strcmp(active_profile, "balanced") == 0) {
			__atomic_store_n(&ppd_mode, PPD_BALANCED, __ATOMIC_RELEASE);
			lpmd_send_message(lpmd_config.balanced_def, 0, NULL);
		} else {
			lpmd_log_warn("Ignore unsupported power profile: %s\n", active_profile);
		}

		if (lpmd_config.wlt_proxy_enable)
			lpmd_config.data.polling_interval = DEF_POLLING_INTERVAL;
	}
}

static int connect_to_power_profile_daemon(void)
{
	g_autoptr(GDBusConnection)
	bus = NULL;

	bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, NULL);
	if (bus) {
		power_profiles_daemon =
			g_dbus_proxy_new_sync(bus, G_DBUS_PROXY_FLAGS_DO_NOT_AUTO_START,
					      NULL, "net.hadess.PowerProfiles",
					      "/net/hadess/PowerProfiles",
					      "net.hadess.PowerProfiles", NULL, NULL);

		if (power_profiles_daemon) {
			g_signal_connect_swapped(power_profiles_daemon,
						 "g-properties-changed",
						 (GCallback)power_profiles_changed_cb,
						 NULL);
			power_profiles_changed_cb();

			/*
			 * The proxy is created even when nothing owns the name, so
			 * "connected" doesn't mean ppd is there. Report failure to
			 * make the caller run AUTO; a ppd that shows up later still
			 * takes over through the signal above.
			 */
			return g_dbus_proxy_get_name_owner(power_profiles_daemon) ? 0 : 1;
		}
		lpmd_log_info("Could not setup DBus watch for power-profiles-daemon");
	}
	return 1;
}

static int battery_mode = -1;

int is_on_battery(void)
{
	if (battery_mode < 0)
		battery_mode = up_client_get_on_battery(upower_client);

	return battery_mode;
}

static void upower_daemon_cb(UpClient *client, GParamSpec *pspec, gpointer user_data)
{
	int on_battery = up_client_get_on_battery(upower_client);

	/*
	 * upower notifies on every property change of the client and its
	 * devices, such as battery level updates. battery_mode already holds
	 * the power source that lpmd_init() applied the defaults for, so only
	 * act when the power source really changed.
	 */
	if (on_battery == battery_mode)
		return;

	battery_mode = on_battery;
	lpmd_send_message(POWER_SOURCE_CHANGE, 0, NULL);
}

static void connect_to_upower_daemon(void)
{
	GError *error = NULL;
	GPtrArray *devices;
	UpDevice *device;
	int i;

	upower_client = up_client_new_full(NULL, &error);
	if (!upower_client) {
		g_warning("Cannot connect to upowerd: %s", error->message);
		g_error_free(error);
		return;
	}

	lpmd_log_info("connected to upower daemon\n");
	g_signal_connect(upower_client, "notify", G_CALLBACK(upower_daemon_cb), NULL);

	devices = up_client_get_devices2(upower_client);
	if (!devices) {
		g_warning("upowerd returned no devices, skipping device signal hookup");
		return;
	}
	for (i = 0; i < devices->len; i++) {
		device = g_ptr_array_index(devices, i);
		g_signal_connect(device, "notify", G_CALLBACK(upower_daemon_cb), NULL);
	}
}

/* Poll time out default */
#define POLL_TIMEOUT_DEFAULT_SECONDS	1

// called from LPMD main thread to process user and system messages
static int proc_message(struct message_capsul_t *msg)
{
	int prev_state = get_lpmd_state();

	lpmd_log_debug("Received message %d\n", msg->msg_id);
	switch (msg->msg_id) {
	case TERMINATE:
		lpmd_log_msg("Terminating ...\n");
		update_lpmd_state(LPMD_TERMINATE);
		break;
	case LPM_FORCE_ON:
		lpmd_process_cpuset_proc_connector_set_active(1);
		(void)process_intel_pstate_mode(&lpmd_config);
		// Always stay in LPM mode
		update_lpmd_state(LPMD_ON);
		break;
	case LPM_FORCE_OFF:
		restore_intel_pstate_mode();
		if (lpmd_config.use_process_cpuset) {
			lpmd_process_cpuset_unbind_all();
			/* OFF discards every process event; stop taking them. */
			lpmd_process_cpuset_proc_connector_set_active(0);
		}
		if (prev_state == LPMD_PROCESS_PRECONFIG)
			cgroup_restore_slices_no_transition(&lpmd_config);
		// Never enter LPM mode
		update_lpmd_state(LPMD_OFF);
		break;
	case LPM_AUTO:
		lpmd_process_cpuset_proc_connector_set_active(1);
		(void)process_intel_pstate_mode(&lpmd_config);
		/*
		 * Leaving PROCESS-PRECONFIG for AUTO need not change any
		 * cpumask, so process_cgroup() may skip its teardown. Drop the
		 * per-unit masks here and let the state machine reapply them
		 * on the next low-power transition.
		 */
		if (prev_state == LPMD_PROCESS_PRECONFIG)
			cgroup_restore_slices_no_transition(&lpmd_config);
		// Enable oppotunistic LPM
		update_lpmd_state(LPMD_AUTO);
		break;
	case LPM_PROCESS_PRECONFIG:
		lpmd_process_cpuset_proc_connector_set_active(1);
		(void)process_intel_pstate_mode(&lpmd_config);
		// PROCESS-PRECONFIG: no LPM transitions are driven by
		// util/HFI/WLT, but the policy the config asks for still
		// applies -- per-process cpuset AND the per-unit masks in
		// slice.xml. Neither is a transition: both are a fixed
		// placement that holds for as long as the state does.
		update_lpmd_state(LPMD_PROCESS_PRECONFIG);
		if (lpmd_config.use_process_cpuset && prev_state == LPMD_OFF)
			lpmd_process_cpuset_rescan();
		cgroup_apply_slices_no_transition(&lpmd_config);
		break;
	case POWER_SOURCE_CHANGE:
		lpmd_log_debug("Power source changed, on battery: %d\n", is_on_battery());
		/*
		 * Re-resolve the knobs a process_cpuset class owns first: the class
		 * may set other values, or none, for the new source. Then write the
		 * global defaults only where no class owns the knob; the state's own
		 * setters below skip a class-owned knob, so a default written over
		 * one would otherwise stay until the owners are next recomputed.
		 */
		lpmd_process_cpuset_power_source_changed();
		if (!lpmd_process_cpuset_balance_slider_locked())
			process_balance_slider_default_update(&lpmd_config);
		if (!lpmd_process_cpuset_slider_offset_locked())
			process_slider_offset_default_update(&lpmd_config);
		/* The state machine applies the current state's settings for the new source */
		update_reason(UPDATE_POWER_SOURCE);
		break;
	case LPMD_CORE_CALL: {
		struct lpmd_core_call_t *call;

		memcpy(&call, msg->msg, sizeof(call));
		core_call_run(call);
		break;
	}
	default:
		break;
	}

	/*
	 * A mode request can leave the state machine in the state it is in,
	 * as when the profile daemon switches between two profiles that map
	 * to the same mode. Have it re-apply that state's settings.
	 */
	if (msg->msg_id == LPM_FORCE_ON || msg->msg_id == LPM_FORCE_OFF ||
	    msg->msg_id == LPM_AUTO || msg->msg_id == LPM_PROCESS_PRECONFIG)
		update_reason(UPDATE_MODE);

	return 0;
}

static void dump_poll_results(int ret)
{
	int i = 0;

//	if (!in_debug_mode())
	if (1)
		return;

	if (idx_pipe_fd != -1) {
		lpmd_log_debug("poll_fds[%s]: event %d, revent %d\n", "  Pipe",
			       poll_fds[i].events, poll_fds[i].revents);
		i++;
	}

	if (idx_uevent_fd != -1) {
		lpmd_log_debug("poll_fds[%s]: event %d, revent %d\n", "Uevent",
			       poll_fds[i].events, poll_fds[i].revents);
		i++;
	}

	if (idx_hfi_fd != -1) {
		lpmd_log_debug("poll_fds[%s]: event %d, revent %d\n", "   HFI",
			       poll_fds[i].events, poll_fds[i].revents);
		i++;
	}

	if (idx_wlt_fd != -1) {
		lpmd_log_debug("poll_fds[%s]: event %d, revent %d\n", "   WLT",
			       poll_fds[i].events, poll_fds[i].revents);
		i++;
	}
}

void update_reason(int reason)
{
	lpmd_config.data.need_update |= 1 << reason;
}

/*
 * This function should only work for user defined states - the ones located in
 * config files inside the <State> tag. Others like the default ones can share
 * their cpumasks with other states and therefore can't be uniquely identified
 * by their cpumask idx.
 */
char *user_cpumask_idx_to_state_name(enum cpumask_idx idx)
{
	for (int i = 0 ; i < MAX_STATES ; i++) {
		if (lpmd_config.config_states[i].cpumask_idx == idx)
			return lpmd_config.config_states[i].name;
	}
	return NULL;
}

static int hfi_timeout_cached_polling;
void set_polling(int ms)
{
	if (!hfi_timeout_cached_polling)
		hfi_timeout_cached_polling = lpmd_config.data.polling_interval;
	lpmd_config.data.polling_interval = ms;
}

void reset_polling(void)
{
	lpmd_config.data.polling_interval = hfi_timeout_cached_polling;
	hfi_timeout_cached_polling = 0;
}

/* Monotonic time in msec, used to schedule the utilization sampling */
static unsigned long long get_time_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);

	return (unsigned long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

// LPMD processing thread. This is callback to pthread lpmd_core_main
static void *lpmd_core_main_loop(void *arg)
{
	struct message_capsul_t msg;
	int wlt_hint, result, n;
	/* Deadline of the next utilization sampling */
	unsigned long long next_util_ms = 0;
	unsigned long long now;
	int interval, timeout;

	/*
	 * Rescan /proc periodically to bind any matching PIDs spawned after
	 * lpmd_process_cpuset_init() ran at startup, and to reap dead ones.
	 * <ProcessCpusetRescanInterval> in seconds; 0 disables it.
	 */
	const time_t process_cpuset_rescan_interval =
		lpmd_config.process_cpuset_rescan_interval;
	time_t process_cpuset_last_rescan = time(NULL);

	lpmd_config.data.polling_interval = DEF_POLLING_INTERVAL;

	pthread_mutex_lock(&core_call_lock);
	core_thread = pthread_self();
	if (!core_thread_state)
		core_thread_state = 1;
	pthread_mutex_unlock(&core_call_lock);

	for (;;) {
		if (get_lpmd_state() == LPMD_TERMINATE)
			break;

		/*
		 * Nothing needs polling, so this interval only has to be short
		 * enough that the periodic rescan below is not delayed past
		 * its due time. It is ALSO the utilisation sampling deadline,
		 * though, so it must not be stretched by a long rescan
		 * interval: waking every 24 hours because someone configured
		 * <ProcessCpusetRescanInterval>86400</> would stop
		 * util_update() running on anything but an fd event.
		 *
		 * Hence the cap at the default. A shorter wake-up than the
		 * rescan period is always safe -- the rescan keeps its own
		 * deadline and simply is not due yet -- so this tracks a
		 * lowered interval and ignores a raised one.
		 */
		interval = lpmd_config.data.polling_interval;
		if (interval <= 0) {
			time_t wake = process_cpuset_rescan_interval > 0 &&
					      process_cpuset_rescan_interval <
						      PROCESS_CPUSET_RESCAN_DEFAULT ?
					      process_cpuset_rescan_interval :
					      PROCESS_CPUSET_RESCAN_DEFAULT;

			interval = (int)wake * 1000;
		}

		now = get_time_ms();

		/*
		 * Arm the sampling deadline, pulling it in when the polling
		 * interval got shortened by the state machine.
		 */
		if (!next_util_ms || next_util_ms > now + (unsigned long long)interval)
			next_util_ms = now + interval;

		timeout = next_util_ms > now ? (int)(next_util_ms - now) : 0;

		n = poll (poll_fds, poll_fd_cnt, timeout);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			lpmd_log_warn("poll failed: %s\n", strerror(errno));
			continue;
		}
		dump_poll_results(n);

		if (hfi_timeout == HFI_TIMEOUT_TIMER) {
			int delta = hfi_time_delta();
			lpmd_log_debug("hfi_timeout: Timer : %dms / %dms\n", delta / 1000000, DEF_HFI_TIMEOUT);

			/* If perf flag was set don't finish the timeout */
			if (going_back_to_perf) {
				lpmd_log_debug("hfi_timeout: staying in performance cpumask\n");
				hfi_timeout = HFI_TIMEOUT_FINAL;
				hfi_timeout_state_action(hfi_timeout);
			/* Else check if timeout finished before going to LPM */
			} else if (hfi_timeout_over(DEF_HFI_TIMEOUT) > 0) {
				lpmd_log_debug("hfi_timeout: timeout over - moving to LP cpumask\n");
				hfi_timeout = HFI_TIMEOUT_CACHED;
				hfi_timeout_state_action(hfi_timeout);
			}
		}

		/* Periodic process_cpuset rescan (skipped while OFF, and
		 * entirely when <ProcessCpusetRescanInterval> is 0) */
		if (lpmd_config.use_process_cpuset &&
		    process_cpuset_rescan_interval > 0 &&
		    get_lpmd_state() != LPMD_OFF) {
			time_t now = time(NULL);
			if (now - process_cpuset_last_rescan >= process_cpuset_rescan_interval) {
				lpmd_process_cpuset_rescan();
				process_cpuset_last_rescan = now;
			}
		}

		/*
		 * Sampling deadline expired, update polling data. This is done on
		 * the deadline and not only when poll() times out, because a
		 * steady stream of WLT, uevent or proc connector events would
		 * otherwise starve the update and leave the state machine matching
		 * states against a stale CPU and GFX load.
		 */
		if (get_time_ms() >= next_util_ms) {
			/* Re-arm at the top of the loop, with the new interval */
			next_util_ms = 0;

			update_reason(UPDATE_UTIL);
			util_update(&lpmd_config);

			if (lpmd_config.wlt_proxy_enable)
				lpmd_config.data.wlt_hint =
					read_wlt_proxy(&lpmd_config.data.polling_interval);
		}

		/* Check CPU hotplug. Maybe need to freeze lpmd */
		if (idx_uevent_fd >= 0 && (poll_fds[idx_uevent_fd].revents & POLLIN))
			check_cpu_hotplug();

		/* Update CPUMASK_HFI */
		if (idx_hfi_fd >= 0 && (poll_fds[idx_hfi_fd].revents & POLLIN)) {
			/* Timeout cached updates hfi manually */
			if (hfi_timeout < HFI_TIMEOUT_FINAL)
				hfi_update();
			else if (hfi_timeout == HFI_TIMEOUT_FINAL)
				hfi_timeout = HFI_TIMEOUT_PERF;
			else
				hfi_timeout = HFI_TIMEOUT_LP;
		}

		/* Update WLT hint */
		if (idx_wlt_fd >= 0 && (poll_fds[idx_wlt_fd].revents & POLLPRI)) {
			wlt_hint = wlt_update(poll_fds[idx_wlt_fd].fd);
			if (wlt_hint != lpmd_config.data.wlt_hint) {
				lpmd_config.data.wlt_hint = wlt_hint;
				update_reason(UPDATE_WLT);
			}
		}

		/* Drain proc-connector events: classify newly-exec()ed PIDs. */
		if (idx_pc_conn_fd >= 0 && (poll_fds[idx_pc_conn_fd].revents & POLLIN)) {
			lpmd_process_cpuset_proc_connector_handle();
		}

		/* Respond Dbus commands */
		if (idx_pipe_fd >= 0 && (poll_fds[idx_pipe_fd].revents & POLLIN)) {
//			 process message written on pipe here

			result = read(poll_fds[idx_pipe_fd].fd, &msg,
				      sizeof(struct message_capsul_t));
			if (result < 0) {
				lpmd_log_warn("read on wakeup fd failed\n");
				poll_fds[idx_pipe_fd].revents = 0;
				continue;
			}
			if (proc_message(&msg) < 0)
				lpmd_log_debug("Terminating thread..\n");
			update_reason(UPDATE_USER);
		}

		if (lpmd_config.data.need_update) {
			/* Enter next state after collecting all system statistics */
			lpmd_enter_next_state();
			/*
			 * A frozen state machine does not apply state settings.
			 * Keep a power source change pending until it is restored.
			 */
			if (get_lpmd_state() == LPMD_FREEZE)
				lpmd_config.data.need_update &= 1 << UPDATE_POWER_SOURCE;
			else
				lpmd_config.data.need_update = 0;
		}
	}

	/*
	 * No more calls will be read from the pipe. Release anyone still
	 * waiting for one; calls left in the pipe are leaked, which only
	 * happens on the way out.
	 */
	pthread_mutex_lock(&core_call_lock);
	core_thread_state = 2;
	pthread_cond_broadcast(&core_call_cond);
	pthread_mutex_unlock(&core_call_lock);

	if (lpmd_config.wlt_proxy_enable)
		wlt_proxy_uninit();

	hfi_kill ();
	/* Restore per-process affinity before tearing down cgroups. */
	lpmd_process_cpuset_uninit();
	/* Undo in the reverse of the order enter_state() applies things.
	 *
	 * The slice restore goes first: it drops the runtime AllowedCPUs= we
	 * set on individual units so they go back to inheriting from their
	 * parent slice, which has to happen while the parent slices are still
	 * as we left them. */
	lpmd_slice_cpuset_restore();
	lpmd_slice_cpuset_uninit();
	cgroup_cleanup(&lpmd_config);
	irq_cleanup();

	return NULL;
}

int lpmd_main(void)
{
	int wake_fds[2];
	int ret;

	lpmd_log_debug("%s begin\n", __func__);

	ret = detect_supported_platform(&lpmd_config);
	if (ret)
		return ret;

	ret = detect_cpu_topo(&lpmd_config);
	if (ret)
		goto cleanup;

//	 Call all lpmd related functions here
	ret = lpmd_get_config(&lpmd_config);
	if (ret)
		goto cleanup;

	(void)process_intel_pstate_mode(&lpmd_config);

	pthread_mutex_init(&lpmd_mutex, NULL);

	ret = detect_lpm_cpus(lpmd_config.lp_mode_cpus);
	if (ret)
		goto cleanup;

	ret = cgroup_init(&lpmd_config);
	if (ret)
		goto cleanup;

	itmt_init();

	ret = epp_epb_init();
	if (ret)
		goto cleanup;

	/*
	 * Save intel_pstate's min/max_perf_pct before any state writes them,
	 * as epp_epb_init() does for EPP/EPB. Without the saved values every
	 * SETTING_RESTORE of these silently did nothing.
	 */
	min_perf_pct_init();
	max_perf_pct_init();

	if (lpmd_config.hfi_lpm_enable && !has_hfi_capability()) {
		lpmd_log_error("System doesn't support HFI but it was used in the config file!\n");
		ret = LPMD_CONFIGURATION_ERROR;
		goto cleanup;
	}

	/* Must done after init_cpu() */
	lpmd_build_config_states(&lpmd_config);

	ret = exclude_incompatible_configs(&lpmd_config);
	if (ret)
		goto cleanup;

	/* If <UseProcessCPUSet> is set, seed the process_cpuset library with
	 * the active P/E/LP-E core sets (still alive in core_type_masks[])
	 * and bind matching processes with sched_setaffinity(2). */
	lpmd_process_cpuset_init(&lpmd_config);
	/* Slice/unit keyed policy. No-op unless <UseSliceCpuset> is set;
	 * like process_cpuset it does not apply anything at startup, since
	 * the daemon begins in LPMD_OFF and OFF must stay inert. */
	lpmd_slice_cpuset_init(&lpmd_config);
	ret = irq_init();
	if (ret)
		return ret;

	connect_to_upower_daemon();
//	 Pipe is used for communication between two processes
	ret = pipe(wake_fds);
	if (ret) {
		lpmd_log_error("pipe creation failed %d:\n", ret);
		return LPMD_FATAL_ERROR;
	}
	if (fcntl(wake_fds[0], F_SETFL, O_NONBLOCK) < 0) {
		lpmd_log_error("Cannot set non-blocking on pipe: %s\n", strerror(errno));
		(void)close(wake_fds[0]);
		(void)close(wake_fds[1]);
		return LPMD_FATAL_ERROR;
	}
	if (fcntl(wake_fds[1], F_SETFL, O_NONBLOCK) < 0) {
		lpmd_log_error("Cannot set non-blocking on pipe: %s\n", strerror(errno));
		(void)close(wake_fds[0]);
		(void)close(wake_fds[1]);
		return LPMD_FATAL_ERROR;
	}
	write_pipe_fd = wake_fds[1];

	memset(poll_fds, 0, sizeof(poll_fds));

	idx_pipe_fd = poll_fd_cnt;
	poll_fds[idx_pipe_fd].fd = wake_fds[0];
	poll_fds[idx_pipe_fd].events = POLLIN;
	poll_fds[idx_pipe_fd].revents = 0;
	poll_fd_cnt++;

	poll_fds[poll_fd_cnt].fd = uevent_init();
	if (poll_fds[poll_fd_cnt].fd > 0) {
		idx_uevent_fd = poll_fd_cnt;
		poll_fds[idx_uevent_fd].events = POLLIN;
		poll_fds[idx_uevent_fd].revents = 0;
		poll_fd_cnt++;
	}

	if (lpmd_config.hfi_lpm_enable) {
		poll_fds[poll_fd_cnt].fd = hfi_init();
		if (poll_fds[poll_fd_cnt].fd > 0) {
			idx_hfi_fd = poll_fd_cnt;
			poll_fds[idx_hfi_fd].events = POLLIN;
			poll_fds[idx_hfi_fd].revents = 0;
			poll_fd_cnt++;
		}
	}

	if (lpmd_config.wlt_hint_enable &&
	    lpmd_config.wlt_proxy_enable &&
	    wlt_proxy_init() != LPMD_SUCCESS) {
		lpmd_config.wlt_proxy_enable = 0;
		lpmd_log_error("Error setting up WLT Proxy. wlt_proxy_enable disabled\n");
		return LPMD_ERROR;
	}

	if (lpmd_config.wlt_hint_enable) {
		if (!lpmd_config.wlt_proxy_enable) {
			poll_fds[poll_fd_cnt].fd = wlt_init();
			if (poll_fds[poll_fd_cnt].fd > 0) {
				idx_wlt_fd = poll_fd_cnt;
				poll_fds[idx_wlt_fd].events = POLLPRI;
				poll_fds[idx_wlt_fd].revents = 0;
				poll_fd_cnt++;
			} else {
				lpmd_log_error("Failed to enable WLT hints\n");
			}
		}
		if (lpmd_config.wlt_notification_delay != -1) {
			if (wlt_set_notification_delay(lpmd_config.wlt_notification_delay) != LPMD_SUCCESS)
				lpmd_log_error("Error setting WLT notification delay. wlt_notification_delay set to default value\n");
		}
	}

	/*
	 * Subscribe to the kernel proc-connector multicast group so newly
	 * exec()ed PIDs can be classified immediately, instead of waiting
	 * for the periodic /proc rescan. Optional: the helper falls back
	 * gracefully (returns -1) when CAP_NET_ADMIN or the kernel
	 * feature is missing.
	 */
	if (lpmd_config.use_process_cpuset) {
		int conn_fd = lpmd_process_cpuset_proc_connector_init();
		if (conn_fd >= 0 && poll_fd_cnt < LPMD_NUM_OF_POLL_FDS) {
			poll_fds[poll_fd_cnt].fd = conn_fd;
			poll_fds[poll_fd_cnt].events = POLLIN;
			poll_fds[poll_fd_cnt].revents = 0;
			idx_pc_conn_fd = poll_fd_cnt;
			poll_fd_cnt++;
		}
	}

	pthread_attr_init (&lpmd_attr);
	pthread_attr_setdetachstate (&lpmd_attr, PTHREAD_CREATE_DETACHED);

	/* Enable lpmd auto run when power profile daemon is not connected */
	if (connect_to_power_profile_daemon())
		lpmd_set_auto();

	process_balance_slider_default_update(&lpmd_config);
	process_slider_offset_default_update(&lpmd_config);

	/*
	 * lpmd_core_main_loop: is the thread where all LPMD actions take place.
	 * All other thread send message via pipe to trigger processing
	 */
	ret = pthread_create(&lpmd_core_main, &lpmd_attr, lpmd_core_main_loop, NULL);
	if (ret)
		return LPMD_FATAL_ERROR;

	/* Calls sent before the thread first polls wait in the pipe. */
	pthread_mutex_lock(&core_call_lock);
	if (!core_thread_state) {
		core_thread = lpmd_core_main;
		core_thread_state = 1;
	}
	pthread_mutex_unlock(&core_call_lock);

	lpmd_log_debug("lpmd_init succeeds\n");

	return LPMD_SUCCESS;
cleanup:
	restore_intel_pstate_mode();
	free_cpu_type_masks(&lpmd_config);
	return ret;
}
