/* SPDX-License-Identifier: GPL-2.0-or-later */

#ifndef LPMD_INTEL_LPMD_H
#define LPMD_INTEL_LPMD_H

#include <stdio.h>
#include <getopt.h>
#include <locale.h>
#include <errno.h>
#include <stdbool.h>
#include <stdlib.h>
#include <stdint.h>
#include <signal.h>
#include <pthread.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <string.h>
#include <signal.h>
#include <poll.h>
#include <cpuid.h>

#include "config.h"
#include "thermal.h"

#define LOG_DEBUG_INFO	1

#define LOCKF_SUPPORT

#ifdef GLIB_SUPPORT
#include <glib.h>
#include <glib/gi18n.h>
#include <gmodule.h>

extern gint watcher_id;
extern gchar *config_file_path;

extern int hfi_timeout;
extern bool going_back_to_perf;

enum hfi_timeout_states {
	/* After init or staying in LPM */
	HFI_TIMEOUT_LP,
	/* Went into CPUMASK_ONLINE, primed and waiting for LP event */
	HFI_TIMEOUT_PERF,
	/* LP event happened, looping in poll() until hfi timeout doesn't run out */
	HFI_TIMEOUT_TIMER,
	/* A 'going to performance' event was caught and the switch to LPM is canceled */
	HFI_TIMEOUT_FINAL,
	/*
	 * Timeout is over and no performance event was caught, applying the
	 * cached LP cpumask.
	 */
	HFI_TIMEOUT_CACHED,
};

// Log macros
enum log_level {
	LPMD_LOG_NONE,
	LPMD_LOG_INFO,
	LPMD_LOG_DEBUG,
	LPMD_LOG_MSG,
	LPMD_LOG_WARN,
	LPMD_LOG_ERROR,
	LPMD_LOG_FATAL,
};

#define lpmd_log_fatal		g_error		// Print error and terminate
#define lpmd_log_error		g_critical
#define lpmd_log_warn		g_warning
#define lpmd_log_msg		g_message
#define lpmd_log_debug		g_debug
#define lpmd_log_info(...)	g_log(NULL, G_LOG_LEVEL_INFO, __VA_ARGS__)
#else
static int dummy_printf(const char *__restrict __format, ...)
{
	return 0;
}

#define lpmd_log_fatal		printf
#define lpmd_log_error		printf
#define lpmd_log_warn		printf
#define lpmd_log_msg		printf
#define lpmd_log_debug		dummy_printf
#define lpmd_log_info		printf
#endif

// Common return value defines
#define LPMD_SUCCESS			0
#define LPMD_ERROR			-1
#define LPMD_FATAL_ERROR		-2
#define LPMD_CONFIGURATION_ERROR	-3

/* Slider parameter types for explicit type-safe validation */
enum slider_param_type {
	SLIDER_TYPE_BALANCE,
	SLIDER_TYPE_OFFSET,
	SLIDER_TYPE_MAX
};

// Slider validation defines
#define SLIDER_BALANCE_MIN	1
#define SLIDER_BALANCE_MAX	5
#define SLIDER_OFFSET_MIN	0
#define SLIDER_OFFSET_MAX	6

// Dbus related
/* Well-known name for this service. */
#define INTEL_LPMD_SERVICE_NAME		"org.freedesktop.intel_lpmd"
#define INTEL_LPMD_SERVICE_OBJECT_PATH	"/org/freedesktop/intel_lpmd"
#define INTEL_LPMD_SERVICE_INTERFACE	"org.freedesktop.intel_lpmd"

enum message_name_t {
	TERMINATE, LPM_FORCE_ON, LPM_FORCE_OFF, LPM_AUTO, LPM_PROCESS_PRECONFIG, HFI_EVENT,
	POWER_SOURCE_CHANGE, LPMD_CORE_CALL,
};

#define MAX_MSG_SIZE		512

struct message_capsul_t {
	enum message_name_t msg_id;
	int msg_size;
	unsigned long msg[MAX_MSG_SIZE];
};

#define MAX_STR_LENGTH		256
#define MAX_FILE_NAME_PATH	128
#define MAX_CONFIG_STATES	10
#define MAX_STATE_NAME		32
#define MAX_CONFIG_LEN		64

enum lpmd_states {
	LPMD_OFF,
	LPMD_ON,
	LPMD_AUTO,
	LPMD_PROCESS_PRECONFIG,
	LPMD_FREEZE,
	LPMD_RESTORE,
	LPMD_TERMINATE,
};

enum lpmd_update_reason {
	UPDATE_USER,
	UPDATE_UTIL,
	UPDATE_HFI,
	UPDATE_CPUHOTPLUG,
	UPDATE_WLT,
	UPDATE_STATE,
	UPDATE_POWER_SOURCE,
	UPDATE_MODE,
};

struct lpmd_data_t {
	int util_cpu;	/* From Util monitor */
	int util_sys;	/* From Util monitor */
	int util_gfx;	/* From Util monitor */
	int wlt_hint;	/* From WLT monitor */
	int polling_interval;
	int need_update;
};

enum default_config_state {
	DEFAULT_OFF,	/* lpmd force off: state with all default power settings */
	DEFAULT_ON,	/* lpmd force on: state with global CPU/IRQ/ITMT/EPP configurations */
	DEFAULT_HFI,	/* LPM state with CPU isolation based on HFI hints only */
	CONFIG_STATE_BASE,
	MAX_STATES = CONFIG_STATE_BASE + MAX_CONFIG_STATES,
	STATE_NONE = MAX_STATES,
};

#define CORE_TYPES_COUNT 3
enum core_type {
	P_CORE,
	E_CORE,
	L_CORE
};

#define NUM_USER_CPUMASKS	10
enum cpumask_idx {
	CPUMASK_LPM_DEFAULT,
	CPUMASK_ONLINE,
	CPUMASK_HFI,
	CPUMASK_HFI_BANNED,
	CPUMASK_HFI_LAST,
	CPUMASK_HFI_CACHED,
	/*
	 * Largest LP set currently being "held" to avoid ping-ponging between
	 * LP cpumasks of different sizes. Only written by LPM events (never by
	 * BANNED events, whose mask is ONLINE minus banned and not an LP set).
	 */
	CPUMASK_HFI_LP_HELD,
	/*
	 * Candidate smaller LP set seen while an LP set is held. Used to
	 * count consecutive identical smaller hints before shrinking the held
	 * set to it (see DEF_HFI_LP_SHRINK_COUNT).
	 */
	CPUMASK_HFI_LP_SHRINK,
	CPUMASK_UTIL,
	CPUMASK_BLACKLIST,
	CPUMASK_USER,
	CPUMASK_MAX = CPUMASK_USER + NUM_USER_CPUMASKS,
	CPUMASK_NONE = CPUMASK_MAX,
};

#define LPMD_PERF_SCOPE_GLOBAL	0U
#define LPMD_PERF_SCOPE_P	(1U << P_CORE)
#define LPMD_PERF_SCOPE_E	(1U << E_CORE)
#define LPMD_PERF_SCOPE_L	(1U << L_CORE)
#define LPMD_PERF_SCOPE_ALL	(LPMD_PERF_SCOPE_P | LPMD_PERF_SCOPE_E | LPMD_PERF_SCOPE_L)

struct lpmd_config_state_t {
	int id;
	int valid;
	char name[MAX_STATE_NAME];
	int wlt_type;
	int wlt_type_mask;
	int wlt_long_term_class;
	int entry_system_load_thres;
	int exit_system_load_thres;
	int exit_system_load_hyst;
	int enter_cpu_load_thres;
	int exit_cpu_load_thres;
	int exit_cpu_load_hyst;
	int enter_gfx_load_thres;
	int exit_gfx_load_thres;
	int exit_gfx_load_hyst;
	/*
	 * Exit*LoadHysteresis normally widens the band only up to the load
	 * the state was entered at plus the hysteresis. When set, the band is
	 * the threshold plus the hysteresis regardless of the entry load.
	 */
	int load_hyst_from_thres;
	int min_poll_interval;
	int max_poll_interval;
	int poll_interval_increment;
	int epp;
	int epb;
	int min_perf_pct_ac;
	int min_perf_pct_dc;
	int max_perf_pct_ac;
	int max_perf_pct_dc;
	unsigned int min_perf_pct_scope_ac;
	unsigned int min_perf_pct_scope_dc;
	unsigned int max_perf_pct_scope_ac;
	unsigned int max_perf_pct_scope_dc;
	int max_perf_pct_is_scoped_ac;
	int max_perf_pct_is_scoped_dc;
	char active_cpus[MAX_STR_LENGTH];
	// If active CPUs are specified then
	// the below counts don't matter
	char active_p_cores[MAX_STR_LENGTH];
	char active_e_cores[MAX_STR_LENGTH];
	char active_l_cores[MAX_STR_LENGTH];

	int itmt_state;
	int irq_migrate;

	/* balance: 1-5, offset: 0-6, or -1 to disable */
	int balance_slider_ac;
	int slider_offset_ac;
	int balance_slider_dc;
	int slider_offset_dc;

	// Private state variables, not configurable
	int entry_load_sys;
	int entry_load_cpu;
	int entry_load_gfx;
	int cpumask_idx;
};

enum lpmd_class_tuning_present_bits {
	LPMD_CLASS_TUNE_MIN_PERF_PCT_AC = 1U << 0,
	LPMD_CLASS_TUNE_MIN_PERF_PCT_DC = 1U << 1,
	LPMD_CLASS_TUNE_MAX_PERF_PCT_AC = 1U << 2,
	LPMD_CLASS_TUNE_MAX_PERF_PCT_DC = 1U << 3,
	LPMD_CLASS_TUNE_BALANCE_SLIDER_AC = 1U << 4,
	LPMD_CLASS_TUNE_BALANCE_SLIDER_DC = 1U << 5,
	LPMD_CLASS_TUNE_SLIDER_OFFSET_AC = 1U << 6,
	LPMD_CLASS_TUNE_SLIDER_OFFSET_DC = 1U << 7,
	LPMD_CLASS_TUNE_GT_IA_BIAS = 1U << 8,
};

struct lpmd_class_tuning_override_t {
	uint32_t present_mask;
	int min_perf_pct_ac;
	int min_perf_pct_dc;
	int max_perf_pct_ac;
	int max_perf_pct_dc;
	unsigned int min_perf_pct_scope_ac;
	unsigned int min_perf_pct_scope_dc;
	unsigned int max_perf_pct_scope_ac;
	unsigned int max_perf_pct_scope_dc;
	int max_perf_pct_is_scoped_ac;
	int max_perf_pct_is_scoped_dc;
	int balance_slider_ac;
	int balance_slider_dc;
	int slider_offset_ac;
	int slider_offset_dc;
	uint32_t gt_ia_bias;
};

// lpmd config data
struct lpmd_config_t {
	int mode;
	int performance_def;
	int balanced_def;
	int powersaver_def;
	int hfi_lpm_enable;
	int wlt_hint_enable;
	int util_monitor;
	int wlt_notification_delay;
	int wlt_hint_poll_enable;
	int wlt_proxy_enable;
	int wlt_hint_mask;
	int use_process_cpuset;
	/*
	 * Accept LPM_SET_FOCUS_PID / LPM_FOCUS_HELPER_READY from a non-root
	 * user with an active local graphical session (a desktop focus
	 * helper). 0, the default, keeps both methods root only.
	 */
	int allow_user_focus_helper;
	/*
	 * Seconds between periodic /proc rescans, which exist to catch PIDs
	 * the proc-connector event stream missed (events dropped on ENOBUFS,
	 * or a PID that was already running when the daemon started).
	 * PROCESS_CPUSET_RESCAN_DEFAULT if unset; 0 disables the rescan and
	 * leaves the daemon purely event-driven.
	 *
	 * Lowering it also shortens the main loop's poll(2) timeout, since
	 * the loop has to wake up to notice the rescan is due. Raising it
	 * does not lengthen that timeout: the same wake-up drives the
	 * utilisation sampling deadline, which must not be stretched.
	 */
	int process_cpuset_rescan_interval;
	/* Slice/unit keyed cpuset policy from slice.xml. Independent of
	 * use_process_cpuset: either, both or neither may be enabled. */
	int use_slice_cpuset;
	/*
	 * Derive a task's classification from the slice it lives in, for
	 * slices whose cgroup cannot enforce a cpuset itself (everything
	 * inside user@<uid>.service). Requires use_slice_cpuset.
	 *
	 * Where a desktop places work already says what that work is, so
	 * this outranks the process_cpuset.xml name list -- except for
	 * entries the name list can express and a slice cannot: an explicit
	 * <ActiveCores>, or one of the realtime / game_profile_* /
	 * custom_profile_* classes. Off by default; it changes which policy
	 * wins for existing configs.
	 */
	int use_slice_classification;

	/* The per-CPU-model class -> CPU mapping. Populated when the
	 * matching <States> stanza in intel_lpmd_config_*.xml contains a
	 * <ClassDefaults> child. An empty string means the class is not
	 * set, and lpmd leaves tasks of that class alone. There is no
	 * fallback. Token syntax matches <ActiveCores>:
	 * comma- or whitespace-separated "ActivePcores" / "ActiveEcores" /
	 * "ActiveLcores". */
	char pc_class_default_realtime[MAX_CONFIG_LEN];
	char pc_class_default_user_interactive[MAX_CONFIG_LEN];
	char pc_class_default_user_initiated[MAX_CONFIG_LEN];
	char pc_class_default_unclassified[MAX_CONFIG_LEN];
	char pc_class_default_utility[MAX_CONFIG_LEN];
	char pc_class_default_background[MAX_CONFIG_LEN];
	char pc_class_default_gp_cpu[MAX_CONFIG_LEN];
	char pc_class_default_gp_gpu[MAX_CONFIG_LEN];
	char pc_class_default_gp_hybrid[MAX_CONFIG_LEN];
	char pc_class_default_custom_profile_0[MAX_CONFIG_LEN];
	char pc_class_default_custom_profile_1[MAX_CONFIG_LEN];
	char pc_class_default_custom_profile_2[MAX_CONFIG_LEN];

	/* Optional per-class switch from <ClassDefaults> that requests the
	 * selected class core map to become the global process-cpuset CPU
	 * groups (P/E/LP-E), overriding the default groups from per-state
	 * Active*Cores settings. */
	int pc_class_override_global_cpu_realtime;
	int pc_class_override_global_cpu_user_interactive;
	int pc_class_override_global_cpu_user_initiated;
	int pc_class_override_global_cpu_unclassified;
	int pc_class_override_global_cpu_utility;
	int pc_class_override_global_cpu_background;
	int pc_class_override_global_cpu_gp_cpu;
	int pc_class_override_global_cpu_gp_gpu;
	int pc_class_override_global_cpu_gp_hybrid;
	int pc_class_override_global_cpu_custom_profile_0;
	int pc_class_override_global_cpu_custom_profile_1;
	int pc_class_override_global_cpu_custom_profile_2;

	/* Per-class override tracking: store which classes have
	 * OverrideGlobalCPUSettings enabled, and their resolved cpumasks.
	 * At runtime, the class with attached processes + most CPUs wins. */
	struct {
		const char *class_name;  /* e.g. "game_profile_gpu" */
		enum cpumask_idx cpumask_idx;
		int cpu_count;
	} override_classes[13];  /* One per ClassDefaults type */
	int override_classes_count;

	/* Runtime tracking of currently active override.
	 * Used to detect when override should change due to attached processes
	 * detaching. */
	enum cpumask_idx current_override_idx;
	const char *current_override_class;
	int current_override_cpu_count;
	enum cpumask_idx saved_state_cpumask_idx;  /* Original cpumask before override applied */

	/* Optional per-class uclamp overrides from <ClassDefaults> in
	 * intel_lpmd_config_*.xml. LPMD_UCLAMP_INHERIT means "leave value
	 * from process_cpuset.xml untouched"; LPMD_UCLAMP_DISABLE (-1) or
	 * 0..1024 are explicit overrides. */
	int pc_class_uclamp_min_realtime;
	int pc_class_uclamp_max_realtime;
	int pc_class_uclamp_min_user_interactive;
	int pc_class_uclamp_max_user_interactive;
	int pc_class_uclamp_min_user_initiated;
	int pc_class_uclamp_max_user_initiated;
	int pc_class_uclamp_min_unclassified;
	int pc_class_uclamp_max_unclassified;
	int pc_class_uclamp_min_utility;
	int pc_class_uclamp_max_utility;
	int pc_class_uclamp_min_background;
	int pc_class_uclamp_max_background;
	int pc_class_uclamp_min_gp_cpu;
	int pc_class_uclamp_max_gp_cpu;
	int pc_class_uclamp_min_gp_gpu;
	int pc_class_uclamp_max_gp_gpu;
	int pc_class_uclamp_min_gp_hybrid;
	int pc_class_uclamp_max_gp_hybrid;
	int pc_class_uclamp_min_custom_profile_0;
	int pc_class_uclamp_max_custom_profile_0;
	int pc_class_uclamp_min_custom_profile_1;
	int pc_class_uclamp_max_custom_profile_1;
	int pc_class_uclamp_min_custom_profile_2;
	int pc_class_uclamp_max_custom_profile_2;

	/* Optional per-class tuning overrides from <ClassDefaults>. These
	 * are independent from <State> definitions. Each field is applied
	 * only when the corresponding present bit is set, so omitted tags
	 * leave existing settings untouched. */
	struct lpmd_class_tuning_override_t pc_class_tuning_realtime;
	struct lpmd_class_tuning_override_t pc_class_tuning_user_interactive;
	struct lpmd_class_tuning_override_t pc_class_tuning_user_initiated;
	struct lpmd_class_tuning_override_t pc_class_tuning_unclassified;
	struct lpmd_class_tuning_override_t pc_class_tuning_utility;
	struct lpmd_class_tuning_override_t pc_class_tuning_background;
	struct lpmd_class_tuning_override_t pc_class_tuning_gp_cpu;
	struct lpmd_class_tuning_override_t pc_class_tuning_gp_gpu;
	struct lpmd_class_tuning_override_t pc_class_tuning_gp_hybrid;
	struct lpmd_class_tuning_override_t pc_class_tuning_custom_profile_0;
	struct lpmd_class_tuning_override_t pc_class_tuning_custom_profile_1;
	struct lpmd_class_tuning_override_t pc_class_tuning_custom_profile_2;

	union {
		struct {
			uint32_t util_sys_enable:1;
			uint32_t util_cpu_enable:1;
			uint32_t util_gfx_enable:1;
			uint32_t util_reserved:29;
		};
		uint32_t util_enable;
	};
	int util_entry_threshold;
	int util_exit_threshold;
	int util_exit_hysteresis;
	int util_entry_delay;
	int util_exit_delay;
	int util_entry_hyst;
	int util_exit_hyst;
	int ignore_itmt;
	/* 0: active, 1: passive */
	int intel_pstate_mode;
	int lp_mode_epp;
	char lp_mode_cpus[MAX_STR_LENGTH];
	int cpu_family;
	int cpu_model;
	char cpu_config[MAX_CONFIG_LEN];
	int config_state_count;
	int tdp;
	char file_name[MAX_FILE_NAME_PATH];

	/* balance: 1-5, offset: 0-6, or -1 to disable */
	int balance_slider_def_ac;
	int slider_offset_def_ac;
	int balance_slider_def_dc;
	int slider_offset_def_dc;

	bool config_states_present; 	/* Controls how and if hint sources interact */
	bool config_states_hfi;		/* At least one state has HFI managed CPUs */
	struct lpmd_config_state_t config_states[MAX_STATES];
	struct lpmd_data_t data;
	unsigned char *core_type_masks[CORE_TYPES_COUNT];
};

enum lpm_cpu_process_mode {
	/*
	 * No CPU restriction mechanism at all. State transitions still run and
	 * every other knob (EPP/EPB, perf pct limits, slider, IRQ affinity) is
	 * still applied, but nothing writes a cpuset: no cgroup controller is
	 * enabled, no AllowedCPUs= is set on any systemd unit, and no LP-mode
	 * CPU mask is applied -- including the masks computed from HFI.
	 * This is the default.
	 */
	LPM_CPU_NONE = -1,
	LPM_CPU_CGROUPV2,
	LPM_CPU_ISOLATE,
	LPM_CPU_POWERCLAMP,
	LPM_CPU_OFFLINE,
	LPM_CPU_MODE_MIN = LPM_CPU_NONE,
	LPM_CPU_MODE_MAX = LPM_CPU_POWERCLAMP,
};

#define UTIL_DELAY_MAX		5000
#define UTIL_HYST_MAX		10000

#define cpuid(leaf, eax, ebx, ecx, edx)									\
	do {												\
		__cpuid(leaf, eax, ebx, ecx, edx);							\
		lpmd_log_debug("CPUID 0x%08x: eax = 0x%08x ebx = 0x%08x ecx = 0x%08x edx = 0x%08x\n",	\
				leaf, eax, ebx, ecx, edx);						\
	} while (0)

#define cpuid_count(leaf, subleaf, eax, ebx, ecx, edx)							\
	do {												\
		__cpuid_count(leaf, subleaf, eax, ebx, ecx, edx);					\
		lpmd_log_debug("CPUID 0x%08x subleaf 0x%08x: eax = 0x%08x ebx = 0x%08x ecx = 0x%08x"	\
				"edx = 0x%08x\n", leaf, subleaf, eax, ebx, ecx, edx);			\
	} while (0)

#define SETTING_RESTORE	-2
#define SETTING_IGNORE	-1

#define LPMD_UCLAMP_INHERIT	-2
#define LPMD_UCLAMP_DISABLE	-1
#define LPMD_UCLAMP_MIN	0
#define LPMD_UCLAMP_MAX	1024

/* WLT hints parsing */
enum wlt_type_t {
	WLT_IDLE = 0,
	WLT_BATTERY_LIFE = 1,
	WLT_SUSTAINED = 2,
	WLT_BURSTY = 3,
	WLT_INVALID = 4,
};

enum wlt_long_term_class_t {
	WLT_LONG_TERM_ANY = 0,
	WLT_LONG_TERM_PERFORMANCE = 1,
	WLT_LONG_TERM_POWER = 2,
	WLT_LONG_TERM_INVALID = 3,
};

enum power_profile_daemon_mode {
	PPD_PERFORMANCE,
	PPD_BALANCED,
	PPD_POWERSAVER,
	PPD_INVALID
};

#define DEF_POLLING_INTERVAL	100
#define DEF_HFI_TIMEOUT		1000

/*
 * Periodic /proc rescan for the per-process cpuset path, in seconds.
 *
 * The rescan is a safety net, not the mechanism: PIDs are normally picked up
 * from proc-connector EXEC/FORK/COMM events as they happen. It exists for the
 * cases events cannot cover -- processes already running at daemon start, and
 * anything missed while the kernel was dropping events on ENOBUFS -- and it
 * is also the only thing that reaps dead PIDs from the attached set, since
 * PROC_EVENT_EXIT does not.
 *
 * Measured cost on a 490-process desktop with the 289-entry shipped config:
 * 8.6 ms warm, 22 ms cold. At the 60 s default that is 0.014% of one core,
 * about 2.6 s of CPU per 5 hours -- so raising this is a small saving, and
 * the knob is really there for the opposite case (lowering it on a machine
 * that cannot afford to wait a minute for a missed PID).
 *
 * 0 disables the rescan entirely. Doing so makes the daemon purely
 * event-driven, which also means nothing ever prunes dead PIDs.
 */
#define PROCESS_CPUSET_RESCAN_DEFAULT	60
#define PROCESS_CPUSET_RESCAN_MAX	86400
/*
 * Number of consecutive LP hints that must agree on a smaller LP set before
 * the held LP set is allowed to shrink to it. Guards against ping-ponging on
 * a single transient smaller hint while still tracking a sustained change.
 */
#define DEF_HFI_LP_SHRINK_COUNT	5

/* lpmd_main.c */
int in_debug_mode(void);
int do_platform_check(void);

/* lpmd_proc.c: interfaces */
struct lpmd_config_t *get_lpmd_config(void);

int lpmd_lock(void);
int lpmd_core_call(int (*fn)(void *data), void *data, size_t size, int *result);
int lpmd_unlock(void);

void lpmd_terminate(void);
void lpmd_force_on(void);
void lpmd_force_off(void);
void lpmd_set_auto(void);
void lpmd_set_process_preconfig(void);

int is_on_battery(void);
int get_ppd_mode(void);
void set_polling(int ms);
void reset_polling(void);

char *user_cpumask_idx_to_state_name(enum cpumask_idx idx);

/* lpmd_proc.c: init func */
int lpmd_main(void);
void update_reason(int reason);

/* lpmd_dbus_server.c */
int intel_dbus_server_init(gboolean (*exit_handler)(void));

/* lpmd_config.c */
int match_config_file(int family, int model, int tdp, char *save_file_name);
int lpmd_get_config(struct lpmd_config_t *lpmd_config);
int is_wildcard(char *str);
int exclude_incompatible_configs(struct lpmd_config_t *config);

/* lpmd_state_machine.c */
int update_lpmd_state(int state);
int get_lpmd_state(void);
int lpmd_init_config_state(struct lpmd_config_state_t *state);
int lpmd_build_config_states(struct lpmd_config_t *config);
int lpmd_enter_next_state(void);

/* lpmd_util.c */
int util_update(struct lpmd_config_t *lpmd_config);

/* lpmd_hfi.c */
int hfi_init(void);
int hfi_kill(void);
int hfi_update(void);
unsigned long hfi_time_delta(void);
int hfi_timeout_over(int timeout_ms);
void hfi_timeout_state_action(int state);

/* lpmd_wlt.c */
int wlt_init(void);
int wlt_exit(void);
int wlt_update(int fd);
int wlt_set_notification_delay(int delay);

/* lpmd_misc.c */
void itmt_init(void);
int get_itmt(void);
int process_itmt(struct lpmd_config_state_t *state);
int process_intel_pstate_mode(struct lpmd_config_t *config);
int restore_intel_pstate_mode(void);

int epp_epb_init(void);
int get_epp_epb(int cpu, int *epp, char *epp_str, int size, int *epb);
int process_epp_epb(struct lpmd_config_state_t *state);
int min_perf_pct_init(void);
int process_min_perf_pct(struct lpmd_config_state_t *state);
int process_min_perf_pct_override(struct lpmd_config_state_t *state);
int process_min_perf_pct_scoped(struct lpmd_config_state_t *state,
				 unsigned int core_scope_mask);
int max_perf_pct_init(void);
int process_max_perf_pct(struct lpmd_config_state_t *state);
int process_max_perf_pct_scoped(struct lpmd_config_state_t *state,
				 unsigned int core_scope_mask);

void process_balance_slider_default_update(struct lpmd_config_t *config);
void process_slider_offset_default_update(struct lpmd_config_t *config);
int process_balance_slider_only(struct lpmd_config_t *config,
				       struct lpmd_config_state_t *state);
int process_slider_offset_only(struct lpmd_config_t *config,
				      struct lpmd_config_state_t *state);
void process_slider(struct lpmd_config_t *config, struct lpmd_config_state_t *state);

/* lpmd_irq.c */
int irq_init(void);
void irq_cleanup(void);
int process_irq(struct lpmd_config_state_t *state);

/* lpmd_cgroup.c*/
int cgroup_init(struct lpmd_config_t *config);
int cgroup_cleanup(struct lpmd_config_t *config);
int process_cgroup(struct lpmd_config_t *config, struct lpmd_config_state_t *state);
/* slice.xml policy for states that never drive a low-power transition. */
int cgroup_apply_slices_no_transition(struct lpmd_config_t *config);
int cgroup_restore_slices_no_transition(struct lpmd_config_t *config);

/* lpmd_uevent.c */
int uevent_init(void);
int check_cpu_hotplug(void);

/* lpmd_cpu.c */
int detect_supported_platform(struct lpmd_config_t *lpmd_config);
int detect_cpu_topo(struct lpmd_config_t *lpmd_config);
int detect_lpm_cpus(char *cmd_cpus);
int get_tdp(void);

int is_cpu_ecore(int cpu);
int is_cpu_pcore(int cpu);

/* lpmd_cpumask.c */
int is_cpu_online(int cpu);
int cpumask_first_online_cpu(enum cpumask_idx idx);
int get_max_cpus(void);
void set_max_cpus(int num);
int get_max_online_cpu(void);
void set_max_online_cpu(int num);
int cpu_migrate(int cpu);
int cpu_clear_affinity(void);

int cpumask_alloc(void);
int cpumask_free(enum cpumask_idx idx);
int cpumask_reset(enum cpumask_idx idx);

void free_cpu_type_masks(struct lpmd_config_t *lpmd_config);
int allocate_cpu_type_masks(struct lpmd_config_t *lpmd_config);

/* lpmd_slice_cpuset.c */
int  lpmd_slice_cpuset_init(struct lpmd_config_t *config);
void lpmd_slice_cpuset_uninit(void);
int  lpmd_slice_cpuset_apply(int dry_run);
int  lpmd_slice_cpuset_restore(void);
void lpmd_slice_cpuset_print(void);
void lpmd_slice_cpuset_print_bound(void);
/* 1 = @pid is covered by a slice.xml entry (cgroup policy already applies,
 * so the per-task path must leave it alone), 0 = not covered,
 * -1 = slice policy inactive. */
int  lpmd_slice_cpuset_pid_coverage(pid_t pid, char *unit_out, size_t unit_cap,
				    char *cls_out, size_t cls_cap,
				    int *enforceable_out,
				    int *fallback_affinity_out);
/*
 * The classification implied by @pid's slice, for the case the cgroup cannot
 * enforce a cpuset itself and the entry asked (<Fallback>affinity</Fallback>)
 * for the per-task path to do it instead.
 *
 * 1 = an intent was found; @cls_out is the classification name and @cores_out
 * the entry's <Cores> override, either of which may be empty. 0 = no intent
 * for this PID. -1 = slice policy or intent classification is off.
 *
 * Unlike pid_coverage(), which folds a <Cores> override into @cls_out, these
 * are reported separately: a caller applying a classification needs to know
 * which it got.
 */
int  lpmd_slice_cpuset_pid_intent(pid_t pid, char *unit_out, size_t unit_cap,
				  char *cls_out, size_t cls_cap,
				  char *cores_out, size_t cores_cap);

/* lpmd_process_cpuset.c */
int  lpmd_process_cpuset_init(struct lpmd_config_t *config);

/*
 * The one way to build a context that resolves a <Classification> to CPUs.
 * Declared with the incomplete struct rather than process_cpuset.h's
 * process_cpuset_t so this header does not have to include it; the typedef
 * names the same type, so callers can assign the result straight to a
 * process_cpuset_t *. Pass NULL for both paths to get the class mapping
 * alone, with no <Process> entries.
 */
struct process_cpuset_ctx;
struct process_cpuset_ctx *lpmd_class_resolver_new(struct lpmd_config_t *config,
						   const char *sys_xml,
						   const char *user_xml,
						   int *n_entries);

void lpmd_process_cpuset_uninit(void);
void lpmd_process_cpuset_unbind_all(void);
void lpmd_process_cpuset_rescan(void);
void lpmd_process_cpuset_print_unbound(int user_only);
void lpmd_process_cpuset_print_bound(void);
int  lpmd_process_cpuset_add_process_ex(const char *name,
					const char *classification,
					int allow_session);
int  lpmd_process_cpuset_add_process(const char *name, const char *classification);
int  lpmd_process_cpuset_set_focus_pid(pid_t pid, uid_t uid);
int  lpmd_process_cpuset_set_focus_helper_present(int present);
int  lpmd_process_cpuset_classify(const char *name, char *result, size_t result_cap);
int  lpmd_process_cpuset_describe_pid(pid_t pid, char *result, size_t result_cap);
int  lpmd_process_cpuset_class_has_attached(const char *class_name);
int  lpmd_process_cpuset_min_perf_pct_locked(void);
int  lpmd_process_cpuset_balance_slider_locked(void);
int  lpmd_process_cpuset_slider_offset_locked(void);
void lpmd_process_cpuset_power_source_changed(void);
const char *lpmd_process_cpuset_min_perf_pct_owner(void);
const char *lpmd_process_cpuset_balance_slider_owner(void);
const char *lpmd_process_cpuset_slider_offset_owner(void);

/* Kernel proc-connector (event-driven classification). Returns the
 * NETLINK_CONNECTOR fd to add to the main poll loop on success, or -1
 * if the kernel feature is unavailable / lacks CAP_NET_ADMIN. */
int  lpmd_process_cpuset_proc_connector_init(void);
int  lpmd_process_cpuset_proc_connector_fd(void);
void lpmd_process_cpuset_proc_connector_handle(void);
void lpmd_process_cpuset_proc_connector_uninit(void);
void lpmd_process_cpuset_proc_connector_set_active(int active);

int cpumask_add_cpu(int cpu, enum cpumask_idx idx);
int cpumask_blacklist(enum cpumask_idx idx);
int cpumask_init_cpus(char *buf, enum cpumask_idx idx);
int cpumask_init_cpus_type(char *buf, enum cpumask_idx idx, unsigned char **cmasks, enum core_type type);
int cpumask_nr_cpus(enum cpumask_idx idx);
int cpumask_has_cpu(enum cpumask_idx idx);

int cpumask_equal(enum cpumask_idx idx1, enum cpumask_idx idx2);
void cpumask_copy(enum cpumask_idx source, enum cpumask_idx dest);
void cpumask_or_copy(enum cpumask_idx source, enum cpumask_idx dest);
void cpumask_exclude_copy(enum cpumask_idx source, enum cpumask_idx dest, enum cpumask_idx exclude);

char *get_cpus_str(enum cpumask_idx idx, bool refresh);
char *get_cpus_hexstr(enum cpumask_idx idx, bool refresh);
char *get_proc_irq_str(enum cpumask_idx idx);
char *get_irqbalance_str(enum cpumask_idx idx);
char *get_cpu_isolation_str(enum cpumask_idx idx);
uint8_t *get_cgroup_systemd_vals(enum cpumask_idx idx);

/* socket.c */
int socket_init_connection(char *name);
int socket_send_cmd(char *name, char *data);

/* helper */
int copy_user_string(char *src, char *dst, int size);
int lpmd_read_str(char *path, char *str, int size);
int lpmd_write_str(const char *name, char *str, int print_level);
int lpmd_write_str_verbose(const char *name, char *str, int print_level);
int lpmd_write_str_append(const char *name, char *str, int print_level);
int lpmd_write_int(const char *name, int val, int print_level);
int lpmd_open(const char *name, int print_level);
int lpmd_read_int(const char *name, int *val, int print_level);
int lpmd_read_yn(const char *name, int *val, int print_level);
int lpmd_write_yn(const char *name, int val, int print_level);
uint64_t read_msr(int cpu, uint32_t msr);
#endif
