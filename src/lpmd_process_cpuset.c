// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * lpmd_process_cpuset.c: LPMD integration for process cpuset management
 *
 * Copyright (C) 2026 Intel Corporation. All rights reserved.
 *
 * Glue between LPMD and the process_cpuset library.
 *
 * Owns a single process_cpuset_t context that LPMD can lazily create when
 * the <UseProcessCPUSet> XML tag is set. The active P-core / E-core /
 * LP-E-core sets are sourced from lpmd_config_t::core_type_masks, which
 * use the same bit layout as cpu_set_t and can be passed through directly
 * to process_cpuset_set_groups_cpuset().
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE /* CPU_ALLOC/CPU_*_S, sched_getaffinity */
#endif

#include "lpmd.h"
#include "process_cpuset.h"

#include <dirent.h>
#include <errno.h>
#include <inttypes.h>
#include <linux/cn_proc.h>
#include <linux/connector.h>
#include <linux/netlink.h>
#include <signal.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <unistd.h>

#include <libxml/parser.h>
#include <libxml/tree.h>

#define PROCESS_CPUSET_CONFIG_FILE "process_cpuset.xml"
#define PROCESS_CPUSET_USER_CONFIG_FILE "process_cpuset_user.xml"

#define PATH_INTEL_PSTATE_MAX_PERF_PCT "/sys/devices/system/cpu/intel_pstate/max_perf_pct"
#define PATH_GT_IA_BIAS "/sys/kernel/debug/dri/0/gt0/gt_ia_bias"
#define PATH_SOC_BALANCE_SLIDER "/sys/module/processor_thermal_soc_slider/parameters/slider_balance"
#define PATH_SOC_OFFSET "/sys/module/processor_thermal_soc_slider/parameters/slider_offset"

struct class_tune_owner_t {
	char owner_class[64];
	const char *field_name;
	const char *reset_desc;
	int (*class_has_override)(const struct lpmd_config_t *config,
				      const char *cls);
	void (*apply_override)(const struct lpmd_config_t *config,
			       const char *cls);
	void (*capture_restore_state)(void);
	void (*reset_override)(void);
};

static process_cpuset_t *g_pc_ctx;
static int g_pc_connector_fd = -1;
/* Set while lpmd_process_cpuset_proc_connector_set_active(0) has us out of
 * the multicast group; PROC_CN_MCAST_IGNORE has then already been sent. */
static int g_pc_connector_paused;
static struct class_tune_owner_t g_min_perf_owner;
static struct class_tune_owner_t g_max_perf_owner;
static struct class_tune_owner_t g_gt_ia_bias_owner;
static struct class_tune_owner_t g_balance_slider_owner;
static struct class_tune_owner_t g_slider_offset_owner;

struct perf_tune_cache_t {
	int dirty;
	int on_battery;
	int has_effective;
	int effective_val;
	unsigned int effective_scope;
	char owner_class[64];
};

struct gt_ia_bias_cache_t {
	int dirty;
	int has_effective;
	uint32_t effective_val;
	char owner_class[64];
};

static struct perf_tune_cache_t g_min_perf_cache = {
	.dirty = 1,
	.on_battery = -1,
};
static struct perf_tune_cache_t g_max_perf_cache = {
	.dirty = 1,
	.on_battery = -1,
};
static struct gt_ia_bias_cache_t g_gt_ia_bias_cache = {
	.dirty = 1,
};
static struct perf_tune_cache_t g_balance_slider_cache = {
	.dirty = 1,
	.on_battery = -1,
};
static struct perf_tune_cache_t g_slider_offset_cache = {
	.dirty = 1,
	.on_battery = -1,
};

static int g_saved_max_perf_pct = SETTING_IGNORE;
static uint32_t g_saved_gt_ia_bias;
static int g_have_saved_gt_ia_bias;
static int g_saved_balance_slider = -1;
static int g_saved_slider_offset = -1;

static int class_get_gt_ia_bias_override_value(const struct lpmd_config_t *config,
					       const char *cls,
					       uint32_t *value_out);
static void apply_gt_ia_bias_value(uint32_t val);
static void sync_gt_ia_bias_owner(const struct lpmd_config_t *config,
				 const char *candidate_cls);

static void mark_perf_tuning_dirty(void)
{
	g_min_perf_cache.dirty = 1;
	g_max_perf_cache.dirty = 1;
	g_gt_ia_bias_cache.dirty = 1;
	g_balance_slider_cache.dirty = 1;
	g_slider_offset_cache.dirty = 1;
}

static void reset_perf_tuning_cache(void)
{
	memset(&g_min_perf_cache, 0, sizeof(g_min_perf_cache));
	memset(&g_max_perf_cache, 0, sizeof(g_max_perf_cache));
	memset(&g_gt_ia_bias_cache, 0, sizeof(g_gt_ia_bias_cache));
	memset(&g_balance_slider_cache, 0, sizeof(g_balance_slider_cache));
	memset(&g_slider_offset_cache, 0, sizeof(g_slider_offset_cache));
	g_min_perf_cache.dirty = 1;
	g_max_perf_cache.dirty = 1;
	g_gt_ia_bias_cache.dirty = 1;
	g_balance_slider_cache.dirty = 1;
	g_slider_offset_cache.dirty = 1;
	g_min_perf_cache.on_battery = -1;
	g_max_perf_cache.on_battery = -1;
	g_balance_slider_cache.on_battery = -1;
	g_slider_offset_cache.on_battery = -1;
}

static void append_tuning_field(char *buf, size_t cap, const char *name,
				int value, int present)
{
	size_t used;

	if (!buf || !cap || !name || !present)
		return;

	used = strlen(buf);
	if (used >= cap)
		return;

	snprintf(buf + used, cap - used, "%s%s=%d",
		 used ? " " : "", name, value);
}

static void append_tuning_field_u32(char *buf, size_t cap, const char *name,
				    uint32_t value, int present)
{
	size_t used;

	if (!buf || !cap || !name || !present)
		return;

	used = strlen(buf);
	if (used >= cap)
		return;

	snprintf(buf + used, cap - used, "%s%s=%" PRIu32,
		 used ? " " : "", name, value);
}

static void log_class_tuning_override(const char *class_name,
				      const struct lpmd_class_tuning_override_t *ovr)
{
	char details[256] = { 0 };

	if (!class_name || !ovr)
		return;

	append_tuning_field(details, sizeof(details), "min_perf_ac",
			   ovr->min_perf_pct_ac,
			   ovr->present_mask & LPMD_CLASS_TUNE_MIN_PERF_PCT_AC);
	append_tuning_field(details, sizeof(details), "min_perf_dc",
			   ovr->min_perf_pct_dc,
			   ovr->present_mask & LPMD_CLASS_TUNE_MIN_PERF_PCT_DC);
	append_tuning_field(details, sizeof(details), "max_perf_ac",
			   ovr->max_perf_pct_ac,
			   ovr->present_mask & LPMD_CLASS_TUNE_MAX_PERF_PCT_AC);
	append_tuning_field(details, sizeof(details), "max_perf_dc",
			   ovr->max_perf_pct_dc,
			   ovr->present_mask & LPMD_CLASS_TUNE_MAX_PERF_PCT_DC);
	append_tuning_field(details, sizeof(details), "balance_ac",
			   ovr->balance_slider_ac,
			   ovr->present_mask & LPMD_CLASS_TUNE_BALANCE_SLIDER_AC);
	append_tuning_field(details, sizeof(details), "balance_dc",
			   ovr->balance_slider_dc,
			   ovr->present_mask & LPMD_CLASS_TUNE_BALANCE_SLIDER_DC);
	append_tuning_field(details, sizeof(details), "offset_ac",
			   ovr->slider_offset_ac,
			   ovr->present_mask & LPMD_CLASS_TUNE_SLIDER_OFFSET_AC);
	append_tuning_field(details, sizeof(details), "offset_dc",
			   ovr->slider_offset_dc,
			   ovr->present_mask & LPMD_CLASS_TUNE_SLIDER_OFFSET_DC);
	append_tuning_field_u32(details, sizeof(details), "gt_ia_bias",
			   ovr->gt_ia_bias,
			   ovr->present_mask & LPMD_CLASS_TUNE_GT_IA_BIAS);

	lpmd_log_debug("process_cpuset: tuning: %-18s mask=0x%02x %s\n",
		       class_name, ovr->present_mask,
		       details[0] ? details : "<none>");
}

static void log_class_tuning_overrides(const struct lpmd_config_t *config)
{
	if (!config)
		return;

	log_class_tuning_override("realtime",
				  &config->pc_class_tuning_realtime);
	log_class_tuning_override("user_interactive",
				  &config->pc_class_tuning_user_interactive);
	log_class_tuning_override("user_initiated",
				  &config->pc_class_tuning_user_initiated);
	log_class_tuning_override("Unclassified",
				  &config->pc_class_tuning_unclassified);
	log_class_tuning_override("utility",
				  &config->pc_class_tuning_utility);
	log_class_tuning_override("background",
				  &config->pc_class_tuning_background);
	log_class_tuning_override("game_profile_cpu",
				  &config->pc_class_tuning_gp_cpu);
	log_class_tuning_override("game_profile_gpu",
				  &config->pc_class_tuning_gp_gpu);
	log_class_tuning_override("game_profile_mixed",
				  &config->pc_class_tuning_gp_hybrid);
	log_class_tuning_override("custom_profile_0",
				  &config->pc_class_tuning_custom_profile_0);
	log_class_tuning_override("custom_profile_1",
				  &config->pc_class_tuning_custom_profile_1);
	log_class_tuning_override("custom_profile_2",
				  &config->pc_class_tuning_custom_profile_2);
}

static const struct lpmd_class_tuning_override_t *class_tuning_for_name(
	const struct lpmd_config_t *config, const char *cls)
{
	if (!config || !cls)
		return NULL;
	if (!strcasecmp(cls, "realtime"))
		return &config->pc_class_tuning_realtime;
	if (!strcasecmp(cls, "user_interactive"))
		return &config->pc_class_tuning_user_interactive;
	if (!strcasecmp(cls, "user_initiated"))
		return &config->pc_class_tuning_user_initiated;
	if (!strcasecmp(cls, "Unclassified"))
		return &config->pc_class_tuning_unclassified;
	if (!strcasecmp(cls, "utility"))
		return &config->pc_class_tuning_utility;
	if (!strcasecmp(cls, "background"))
		return &config->pc_class_tuning_background;
	if (!strcasecmp(cls, "game_profile_cpu") ||
	    !strcasecmp(cls, "GameProfileCPU"))
		return &config->pc_class_tuning_gp_cpu;
	if (!strcasecmp(cls, "game_profile_gpu") ||
	    !strcasecmp(cls, "GameProfileGPU"))
		return &config->pc_class_tuning_gp_gpu;
	if (!strcasecmp(cls, "game_profile_mixed") ||
	    !strcasecmp(cls, "GameProfileMixed"))
		return &config->pc_class_tuning_gp_hybrid;
	if (!strcasecmp(cls, "custom_profile_0") ||
	    !strcasecmp(cls, "CustomProfile0"))
		return &config->pc_class_tuning_custom_profile_0;
	if (!strcasecmp(cls, "custom_profile_1") ||
	    !strcasecmp(cls, "CustomProfile1"))
		return &config->pc_class_tuning_custom_profile_1;
	if (!strcasecmp(cls, "custom_profile_2") ||
	    !strcasecmp(cls, "CustomProfile2"))
		return &config->pc_class_tuning_custom_profile_2;
	return NULL;
}

static void apply_class_min_perf_override(const struct lpmd_config_t *config,
					  const char *cls)
{
	const struct lpmd_class_tuning_override_t *ovr;
	struct lpmd_config_state_t tmp_state;
	int on_battery;

	ovr = class_tuning_for_name(config, cls);
	if (!ovr || !ovr->present_mask)
		return;

	on_battery = is_on_battery();
	if (on_battery) {
		if (!(ovr->present_mask & LPMD_CLASS_TUNE_MIN_PERF_PCT_DC))
			return;
	} else {
		if (!(ovr->present_mask & LPMD_CLASS_TUNE_MIN_PERF_PCT_AC))
			return;
	}

	lpmd_init_config_state(&tmp_state);
	if (ovr->present_mask & LPMD_CLASS_TUNE_MIN_PERF_PCT_AC)
		tmp_state.min_perf_pct_ac = ovr->min_perf_pct_ac;
	if (ovr->present_mask & LPMD_CLASS_TUNE_MIN_PERF_PCT_DC)
		tmp_state.min_perf_pct_dc = ovr->min_perf_pct_dc;
	if (ovr->present_mask & LPMD_CLASS_TUNE_MIN_PERF_PCT_AC)
		tmp_state.min_perf_pct_scope_ac = ovr->min_perf_pct_scope_ac;
	if (ovr->present_mask & LPMD_CLASS_TUNE_MIN_PERF_PCT_DC)
		tmp_state.min_perf_pct_scope_dc = ovr->min_perf_pct_scope_dc;

	if (process_min_perf_pct_override(&tmp_state))
		lpmd_log_warn("process_cpuset: class=%s min_perf_pct apply failed\n",
			      cls ? cls : "?");
}

static void apply_class_max_perf_override(const struct lpmd_config_t *config,
					  const char *cls)
{
	const struct lpmd_class_tuning_override_t *ovr;
	struct lpmd_config_state_t tmp_state;
	int on_battery;

	ovr = class_tuning_for_name(config, cls);
	if (!ovr || !ovr->present_mask)
		return;

	on_battery = is_on_battery();
	if (on_battery) {
		if (!(ovr->present_mask & LPMD_CLASS_TUNE_MAX_PERF_PCT_DC))
			return;
	} else {
		if (!(ovr->present_mask & LPMD_CLASS_TUNE_MAX_PERF_PCT_AC))
			return;
	}

	lpmd_init_config_state(&tmp_state);
	if (ovr->present_mask & LPMD_CLASS_TUNE_MAX_PERF_PCT_AC)
		tmp_state.max_perf_pct_ac = ovr->max_perf_pct_ac;
	if (ovr->present_mask & LPMD_CLASS_TUNE_MAX_PERF_PCT_DC)
		tmp_state.max_perf_pct_dc = ovr->max_perf_pct_dc;
	if (ovr->present_mask & LPMD_CLASS_TUNE_MAX_PERF_PCT_AC)
		tmp_state.max_perf_pct_scope_ac = ovr->max_perf_pct_scope_ac;
	if (ovr->present_mask & LPMD_CLASS_TUNE_MAX_PERF_PCT_DC)
		tmp_state.max_perf_pct_scope_dc = ovr->max_perf_pct_scope_dc;
	if (ovr->present_mask & LPMD_CLASS_TUNE_MAX_PERF_PCT_AC)
		tmp_state.max_perf_pct_is_scoped_ac = ovr->max_perf_pct_is_scoped_ac;
	if (ovr->present_mask & LPMD_CLASS_TUNE_MAX_PERF_PCT_DC)
		tmp_state.max_perf_pct_is_scoped_dc = ovr->max_perf_pct_is_scoped_dc;

	if (process_max_perf_pct(&tmp_state))
		lpmd_log_warn("process_cpuset: class=%s max_perf_pct apply failed\n",
			      cls ? cls : "?");
}

static void apply_class_balance_slider_override(const struct lpmd_config_t *config,
						const char *cls)
{
	const struct lpmd_class_tuning_override_t *ovr;
	struct lpmd_config_state_t tmp_state;
	int on_battery;

	if (!config)
		return;

	ovr = class_tuning_for_name(config, cls);
	if (!ovr || !ovr->present_mask)
		return;

	on_battery = is_on_battery();
	if (on_battery) {
		if (!(ovr->present_mask & LPMD_CLASS_TUNE_BALANCE_SLIDER_DC))
			return;
	} else {
		if (!(ovr->present_mask & LPMD_CLASS_TUNE_BALANCE_SLIDER_AC))
			return;
	}

	lpmd_init_config_state(&tmp_state);
	if (ovr->present_mask & LPMD_CLASS_TUNE_BALANCE_SLIDER_AC)
		tmp_state.balance_slider_ac = ovr->balance_slider_ac;
	if (ovr->present_mask & LPMD_CLASS_TUNE_BALANCE_SLIDER_DC)
		tmp_state.balance_slider_dc = ovr->balance_slider_dc;

	if (process_balance_slider_only((struct lpmd_config_t *)config, &tmp_state))
		lpmd_log_warn("process_cpuset: class=%s balance_slider apply failed\n",
			      cls ? cls : "?");
}

static void apply_class_slider_offset_override(const struct lpmd_config_t *config,
					      const char *cls)
{
	const struct lpmd_class_tuning_override_t *ovr;
	struct lpmd_config_state_t tmp_state;
	int on_battery;

	if (!config)
		return;

	ovr = class_tuning_for_name(config, cls);
	if (!ovr || !ovr->present_mask)
		return;

	on_battery = is_on_battery();
	if (on_battery) {
		if (!(ovr->present_mask & LPMD_CLASS_TUNE_SLIDER_OFFSET_DC))
			return;
	} else {
		if (!(ovr->present_mask & LPMD_CLASS_TUNE_SLIDER_OFFSET_AC))
			return;
	}

	lpmd_init_config_state(&tmp_state);
	if (ovr->present_mask & LPMD_CLASS_TUNE_SLIDER_OFFSET_AC)
		tmp_state.slider_offset_ac = ovr->slider_offset_ac;
	if (ovr->present_mask & LPMD_CLASS_TUNE_SLIDER_OFFSET_DC)
		tmp_state.slider_offset_dc = ovr->slider_offset_dc;

	if (process_slider_offset_only((struct lpmd_config_t *)config, &tmp_state))
		lpmd_log_warn("process_cpuset: class=%s slider_offset apply failed\n",
			      cls ? cls : "?");
}

static void apply_class_gt_ia_bias_override(const struct lpmd_config_t *config,
					     const char *cls)
{
	uint32_t val;

	if (!class_get_gt_ia_bias_override_value(config, cls, &val))
		return;

	apply_gt_ia_bias_value(val);
}

static int pid_is_live(pid_t pid)
{
	if (pid <= 0)
		return 0;

	if (kill(pid, 0) == 0)
		return 1;

	if (errno == EPERM)
		return 1;

	return 0;
}

static int class_has_live_attached_pid(const char *cls)
{
	size_t n, i;

	if (!g_pc_ctx || !cls || !*cls)
		return 0;

	n = process_cpuset_attached_count(g_pc_ctx);
	for (i = 0; i < n; i++) {
		pid_t pid = 0;
		const char *item_cls = NULL;
		int use_p = 0, use_e = 0, use_l = 0;

		if (process_cpuset_attached_get_ex(g_pc_ctx, i, &pid, &item_cls,
					   &use_p, &use_e, &use_l) < 0)
			continue;

		if (!item_cls || strcasecmp(item_cls, cls))
			continue;

		if (pid_is_live(pid))
			return 1;
	}

	return 0;
}

/*
 * Public API for checking if a class has attached processes.
 */
int lpmd_process_cpuset_class_has_attached(const char *class_name)
{
	if (!class_name || !*class_name)
		return 0;

	return class_has_live_attached_pid(class_name);
}

static int class_get_min_perf_override_value(const struct lpmd_config_t *config,
					     const char *cls,
					     int *value_out,
					     unsigned int *scope_out)
{
	const struct lpmd_class_tuning_override_t *ovr;
	int on_battery;

	if (!config || !cls || !*cls || !value_out)
		return 0;

	ovr = class_tuning_for_name(config, cls);
	if (!ovr || !ovr->present_mask)
		return 0;

	on_battery = is_on_battery();
	if (on_battery) {
		if (!(ovr->present_mask & LPMD_CLASS_TUNE_MIN_PERF_PCT_DC))
			return 0;
		*value_out = ovr->min_perf_pct_dc;
		if (scope_out)
			*scope_out = ovr->min_perf_pct_scope_dc;
		return 1;
	}

	if (!(ovr->present_mask & LPMD_CLASS_TUNE_MIN_PERF_PCT_AC))
		return 0;
	*value_out = ovr->min_perf_pct_ac;
	if (scope_out)
		*scope_out = ovr->min_perf_pct_scope_ac;
	return 1;
}

static int class_get_max_perf_override_value(const struct lpmd_config_t *config,
					     const char *cls,
					     int *value_out,
					     unsigned int *scope_out)
{
	const struct lpmd_class_tuning_override_t *ovr;
	int on_battery;

	if (!config || !cls || !*cls || !value_out)
		return 0;

	ovr = class_tuning_for_name(config, cls);
	if (!ovr || !ovr->present_mask)
		return 0;

	on_battery = is_on_battery();
	if (on_battery) {
		if (!(ovr->present_mask & LPMD_CLASS_TUNE_MAX_PERF_PCT_DC))
			return 0;
		*value_out = ovr->max_perf_pct_dc;
		if (scope_out)
			*scope_out = ovr->max_perf_pct_scope_dc;
		return 1;
	}

	if (!(ovr->present_mask & LPMD_CLASS_TUNE_MAX_PERF_PCT_AC))
		return 0;
	*value_out = ovr->max_perf_pct_ac;
	if (scope_out)
		*scope_out = ovr->max_perf_pct_scope_ac;
	return 1;
}

static int class_get_balance_slider_override_value(const struct lpmd_config_t *config,
						   const char *cls,
						   int *value_out)
{
	const struct lpmd_class_tuning_override_t *ovr;
	int on_battery;

	if (!config || !cls || !*cls || !value_out)
		return 0;

	ovr = class_tuning_for_name(config, cls);
	if (!ovr || !ovr->present_mask)
		return 0;

	on_battery = is_on_battery();
	if (on_battery) {
		if (!(ovr->present_mask & LPMD_CLASS_TUNE_BALANCE_SLIDER_DC))
			return 0;
		*value_out = ovr->balance_slider_dc;
		return 1;
	}

	if (!(ovr->present_mask & LPMD_CLASS_TUNE_BALANCE_SLIDER_AC))
		return 0;
	*value_out = ovr->balance_slider_ac;
	return 1;
}

static int class_get_slider_offset_override_value(const struct lpmd_config_t *config,
						  const char *cls,
						  int *value_out)
{
	const struct lpmd_class_tuning_override_t *ovr;
	int on_battery;

	if (!config || !cls || !*cls || !value_out)
		return 0;

	ovr = class_tuning_for_name(config, cls);
	if (!ovr || !ovr->present_mask)
		return 0;

	on_battery = is_on_battery();
	if (on_battery) {
		if (!(ovr->present_mask & LPMD_CLASS_TUNE_SLIDER_OFFSET_DC))
			return 0;
		*value_out = ovr->slider_offset_dc;
		return 1;
	}

	if (!(ovr->present_mask & LPMD_CLASS_TUNE_SLIDER_OFFSET_AC))
		return 0;
	*value_out = ovr->slider_offset_ac;
	return 1;
}

static int class_get_gt_ia_bias_override_value(const struct lpmd_config_t *config,
					       const char *cls,
					       uint32_t *value_out)
{
	const struct lpmd_class_tuning_override_t *ovr;

	if (!config || !cls || !*cls || !value_out)
		return 0;

	ovr = class_tuning_for_name(config, cls);
	if (!ovr || !ovr->present_mask)
		return 0;

	if (!(ovr->present_mask & LPMD_CLASS_TUNE_GT_IA_BIAS))
		return 0;

	*value_out = ovr->gt_ia_bias;
	return 1;
}

/* Wrapper functions for class_has_override field (no value_out param) */
static int class_has_min_perf_override(const struct lpmd_config_t *config,
				       const char *cls)
{
	int dummy = 0;
	return class_get_min_perf_override_value(config, cls, &dummy, NULL);
}

static int class_has_max_perf_override(const struct lpmd_config_t *config,
				       const char *cls)
{
	int dummy = 0;
	return class_get_max_perf_override_value(config, cls, &dummy, NULL);
}

static int class_has_gt_ia_bias_override(const struct lpmd_config_t *config,
					 const char *cls)
{
	uint32_t dummy = 0;
	return class_get_gt_ia_bias_override_value(config, cls, &dummy);
}

static void apply_min_perf_value(int val, unsigned int scope_mask)
{
	struct lpmd_config_state_t tmp_state;

	lpmd_init_config_state(&tmp_state);
	tmp_state.min_perf_pct_ac = val;
	tmp_state.min_perf_pct_dc = val;
	tmp_state.min_perf_pct_scope_ac = scope_mask;
	tmp_state.min_perf_pct_scope_dc = scope_mask;
	if (process_min_perf_pct_override(&tmp_state))
		lpmd_log_warn("process_cpuset: failed to apply effective min_perf_pct=%d scope=0x%x\n",
			      val, scope_mask);
}

static void apply_max_perf_value(int val, unsigned int scope_mask)
{
	struct lpmd_config_state_t tmp_state;

	lpmd_init_config_state(&tmp_state);
	tmp_state.max_perf_pct_ac = val;
	tmp_state.max_perf_pct_dc = val;
	tmp_state.max_perf_pct_scope_ac = scope_mask;
	tmp_state.max_perf_pct_scope_dc = scope_mask;
	tmp_state.max_perf_pct_is_scoped_ac =
		scope_mask != LPMD_PERF_SCOPE_GLOBAL;
	tmp_state.max_perf_pct_is_scoped_dc =
		scope_mask != LPMD_PERF_SCOPE_GLOBAL;
	if (process_max_perf_pct(&tmp_state))
		lpmd_log_warn("process_cpuset: failed to apply effective max_perf_pct=%d scope=0x%x\n",
			      val, scope_mask);
}

static void apply_gt_ia_bias_value(uint32_t val)
{
	char val_buf[16];

	snprintf(val_buf, sizeof(val_buf), "0x%08" PRIx32, val);
	if (lpmd_write_str(PATH_GT_IA_BIAS, val_buf, LPMD_LOG_DEBUG))
		lpmd_log_warn("process_cpuset: failed to apply effective gt_ia_bias=%" PRIu32 "\n",
			      val);
}

static void apply_balance_slider_value(const struct lpmd_config_t *config, int val)
{
	struct lpmd_config_state_t tmp_state;

	if (!config)
		return;

	lpmd_init_config_state(&tmp_state);
	tmp_state.balance_slider_ac = val;
	tmp_state.balance_slider_dc = val;
	if (process_balance_slider_only((struct lpmd_config_t *)config, &tmp_state))
		lpmd_log_warn("process_cpuset: failed to apply effective balance_slider=%d\n",
			      val);
}

static void apply_slider_offset_value(const struct lpmd_config_t *config, int val)
{
	struct lpmd_config_state_t tmp_state;

	if (!config)
		return;

	lpmd_init_config_state(&tmp_state);
	tmp_state.slider_offset_ac = val;
	tmp_state.slider_offset_dc = val;
	if (process_slider_offset_only((struct lpmd_config_t *)config, &tmp_state))
		lpmd_log_warn("process_cpuset: failed to apply effective slider_offset=%d\n",
			      val);
}

static int class_has_balance_slider_override(const struct lpmd_config_t *config,
					      const char *cls)
{
	const struct lpmd_class_tuning_override_t *ovr;
	int on_battery;

	if (!config || !cls || !*cls)
		return 0;

	ovr = class_tuning_for_name(config, cls);
	if (!ovr || !ovr->present_mask)
		return 0;

	on_battery = is_on_battery();
	if (on_battery)
		return !!(ovr->present_mask & LPMD_CLASS_TUNE_BALANCE_SLIDER_DC);

	return !!(ovr->present_mask & LPMD_CLASS_TUNE_BALANCE_SLIDER_AC);
}

static int class_has_slider_offset_override(const struct lpmd_config_t *config,
					     const char *cls)
{
	const struct lpmd_class_tuning_override_t *ovr;
	int on_battery;

	if (!config || !cls || !*cls)
		return 0;

	ovr = class_tuning_for_name(config, cls);
	if (!ovr || !ovr->present_mask)
		return 0;

	on_battery = is_on_battery();
	if (on_battery)
		return !!(ovr->present_mask & LPMD_CLASS_TUNE_SLIDER_OFFSET_DC);

	return !!(ovr->present_mask & LPMD_CLASS_TUNE_SLIDER_OFFSET_AC);
}

/*
 * Non-zero if @cls sets any knob the class tuning owners manage, on AC or
 * on battery. Deliberately ignores which power source is active: it only
 * decides whether binding or losing a PID of @cls can change an owner.
 */
static int class_has_any_tuning_override(const struct lpmd_config_t *config,
					 const char *cls)
{
	const struct lpmd_class_tuning_override_t *ovr;

	if (!config || !cls || !*cls)
		return 0;
	ovr = class_tuning_for_name(config, cls);
	return ovr && ovr->present_mask;
}

/*
 * Put min_perf_pct back to what it was when lpmd started. This runs while
 * the owner is still recorded -- clear_class_tune_owner() empties the name
 * afterwards -- and the owner's processes may still be alive, e.g. at
 * daemon exit with the game running. process_min_perf_pct() would see its
 * own class lock and skip the write, leaving the class floor in place for
 * the next lpmd to record as the original value. Bypass the lock: the
 * owner is the one letting go.
 */
static void reset_owned_min_perf_pct(void)
{
	struct lpmd_config_state_t tmp_state;

	lpmd_init_config_state(&tmp_state);
	tmp_state.min_perf_pct_ac = SETTING_RESTORE;
	tmp_state.min_perf_pct_dc = SETTING_RESTORE;
	if (process_min_perf_pct_override(&tmp_state))
		lpmd_log_warn("process_cpuset: failed to restore owned min_perf_pct\n");
}

static void capture_owned_max_perf_pct_state(void)
{
	if (lpmd_read_int(PATH_INTEL_PSTATE_MAX_PERF_PCT, &g_saved_max_perf_pct, -1)) {
		g_saved_max_perf_pct = SETTING_IGNORE;
		lpmd_log_warn("process_cpuset: failed to read current max_perf_pct for restore\n");
	}
}

static void reset_owned_max_perf_pct_to_zero(void)
{
	struct lpmd_config_state_t tmp_state;

	lpmd_init_config_state(&tmp_state);
	if (g_max_perf_cache.effective_scope == LPMD_PERF_SCOPE_GLOBAL) {
		if (g_saved_max_perf_pct == SETTING_IGNORE)
			return;

		/* For global values (no core type prefix), restore to the value
		 * captured when the class owner became active. */
		tmp_state.max_perf_pct_ac = g_saved_max_perf_pct;
		tmp_state.max_perf_pct_dc = g_saved_max_perf_pct;
		tmp_state.max_perf_pct_scope_ac = LPMD_PERF_SCOPE_GLOBAL;
		tmp_state.max_perf_pct_scope_dc = LPMD_PERF_SCOPE_GLOBAL;
		tmp_state.max_perf_pct_is_scoped_ac = 0;
		tmp_state.max_perf_pct_is_scoped_dc = 0;
	} else {
		/* For typed-core scoped values, restore per-cpu cpufreq values.
		 * process_max_perf_pct() maps SETTING_RESTORE + scope to the
		 * scoped cpufreq restore path. */
		tmp_state.max_perf_pct_ac = SETTING_RESTORE;
		tmp_state.max_perf_pct_dc = SETTING_RESTORE;
		tmp_state.max_perf_pct_scope_ac = g_max_perf_cache.effective_scope;
		tmp_state.max_perf_pct_scope_dc = g_max_perf_cache.effective_scope;
		tmp_state.max_perf_pct_is_scoped_ac = 1;
		tmp_state.max_perf_pct_is_scoped_dc = 1;
	}
	if (process_max_perf_pct(&tmp_state))
		lpmd_log_warn("process_cpuset: failed to restore owned max_perf_pct\n");
}

static void capture_owned_gt_ia_bias_state(void)
{
	char buf[128];
	char token[32] = { 0 };
	size_t i = 0;
	char *endptr = NULL;
	unsigned long long v;

	if (lpmd_read_str((char *)PATH_GT_IA_BIAS, buf, sizeof(buf))) {
		g_have_saved_gt_ia_bias = 0;
		lpmd_log_warn("process_cpuset: failed to read current gt_ia_bias for restore\n");
		return;
	}

	/*
	 * Kernel/debugfs output may include annotations after the numeric value,
	 * e.g. "0x80008000 (GT: ..., IA: ... )". Parse only the leading token.
	 */
	while (buf[i] && buf[i] != ' ' && buf[i] != '\t' &&
	       buf[i] != '\n' && buf[i] != '\r' && i < sizeof(token) - 1) {
		token[i] = buf[i];
		i++;
	}
	token[i] = '\0';

	if (!token[0]) {
		g_have_saved_gt_ia_bias = 0;
		lpmd_log_warn("process_cpuset: empty gt_ia_bias content '%s' for restore\n", buf);
		return;
	}

	errno = 0;
	v = strtoull(token, &endptr, 0);
	if (errno || endptr == token || *endptr ||
	    v > UINT32_MAX) {
		g_have_saved_gt_ia_bias = 0;
		lpmd_log_warn("process_cpuset: invalid gt_ia_bias content '%s' for restore\n", buf);
		return;
	}

	g_saved_gt_ia_bias = (uint32_t)v;
	g_have_saved_gt_ia_bias = 1;
}

static void reset_owned_gt_ia_bias_to_default(void)
{
	char val_buf[16];

	if (!g_have_saved_gt_ia_bias)
		return;

	snprintf(val_buf, sizeof(val_buf), "0x%08" PRIx32, g_saved_gt_ia_bias);
	if (lpmd_write_str(PATH_GT_IA_BIAS, val_buf, LPMD_LOG_DEBUG))
		lpmd_log_warn("process_cpuset: failed to restore gt_ia_bias=%" PRIu32 "\n",
			      g_saved_gt_ia_bias);
}

static void capture_owned_balance_slider_state(void)
{
	if (lpmd_read_int(PATH_SOC_BALANCE_SLIDER, &g_saved_balance_slider, -1)) {
		g_saved_balance_slider = -1;
		lpmd_log_warn("process_cpuset: failed to read current balance_slider for restore\n");
	}
}

static void reset_owned_balance_slider_to_default(void)
{
	struct lpmd_config_t *config = get_lpmd_config();
	struct lpmd_config_state_t tmp_state;

	if (!config)
		return;

	if (g_saved_balance_slider >= 0) {
		lpmd_init_config_state(&tmp_state);
		tmp_state.balance_slider_ac = g_saved_balance_slider;
		tmp_state.balance_slider_dc = g_saved_balance_slider;
		if (!process_balance_slider_only(config, &tmp_state))
			return;
	}

	process_balance_slider_default_update(config);
}

static void capture_owned_slider_offset_state(void)
{
	if (lpmd_read_int(PATH_SOC_OFFSET, &g_saved_slider_offset, -1)) {
		g_saved_slider_offset = -1;
		lpmd_log_warn("process_cpuset: failed to read current slider_offset for restore\n");
	}
}

static void reset_owned_slider_offset_to_default(void)
{
	struct lpmd_config_t *config = get_lpmd_config();
	struct lpmd_config_state_t tmp_state;

	if (!config)
		return;

	if (g_saved_slider_offset >= 0) {
		lpmd_init_config_state(&tmp_state);
		tmp_state.slider_offset_ac = g_saved_slider_offset;
		tmp_state.slider_offset_dc = g_saved_slider_offset;
		if (!process_slider_offset_only(config, &tmp_state))
			return;
	}

	process_slider_offset_default_update(config);
}

static void clear_class_tune_owner(struct class_tune_owner_t *owner,
				    int reset_field)
{
	if (!owner || !owner->owner_class[0])
		return;

	if (reset_field && owner->reset_override)
		owner->reset_override();

	owner->owner_class[0] = '\0';
}

static void sync_min_perf_owner(const struct lpmd_config_t *config,
			      const char *candidate_cls)
{
	size_t n, i;
	int best_val = -1;
	unsigned int best_scope = LPMD_PERF_SCOPE_GLOBAL;
	char best_cls[sizeof(g_min_perf_owner.owner_class)] = { 0 };
	int found = 0;
	int on_battery;

	(void)candidate_cls;

	if (!g_pc_ctx || !config)
		return;

	on_battery = is_on_battery();
	if (!g_min_perf_cache.dirty && g_min_perf_cache.on_battery == on_battery)
		return;

	n = process_cpuset_attached_count(g_pc_ctx);
	for (i = 0; i < n; i++) {
		pid_t pid = 0;
		const char *cls = NULL;
		int use_p = 0, use_e = 0, use_l = 0;
		int val;
		unsigned int scope;

		if (process_cpuset_attached_get_ex(g_pc_ctx, i, &pid, &cls,
					   &use_p, &use_e, &use_l) < 0)
			continue;
		if (!pid_is_live(pid))
			continue;
		if (!class_get_min_perf_override_value(config, cls, &val, &scope))
			continue;

		if (!found || val > best_val) {
			best_val = val;
			best_scope = scope;
			snprintf(best_cls, sizeof(best_cls), "%s", cls ? cls : "");
			found = 1;
		}
	}

	if (!found) {
		if (g_min_perf_owner.owner_class[0]) {
			if (g_min_perf_owner.reset_override)
				g_min_perf_owner.reset_override();
			lpmd_log_info(
				"process_cpuset: no active class min_perf_pct override, restored default\n");
			g_min_perf_owner.owner_class[0] = '\0';
		}
		g_min_perf_cache.dirty = 0;
		g_min_perf_cache.on_battery = on_battery;
		g_min_perf_cache.has_effective = 0;
		g_min_perf_cache.effective_val = 0;
		g_min_perf_cache.effective_scope = LPMD_PERF_SCOPE_GLOBAL;
		g_min_perf_cache.owner_class[0] = '\0';
		return;
	}

	if (g_min_perf_cache.has_effective &&
	    g_min_perf_cache.effective_val == best_val &&
	    g_min_perf_cache.effective_scope == best_scope &&
	    !strcasecmp(g_min_perf_cache.owner_class, best_cls)) {
		g_min_perf_cache.dirty = 0;
		g_min_perf_cache.on_battery = on_battery;
		return;
	}

	if (strcasecmp(g_min_perf_owner.owner_class, best_cls)) {
		snprintf(g_min_perf_owner.owner_class,
			 sizeof(g_min_perf_owner.owner_class), "%s", best_cls);
		lpmd_log_info(
			"process_cpuset: class %s is now min_perf_pct owner (effective=%d)\n",
			g_min_perf_owner.owner_class, best_val);
	}

	apply_min_perf_value(best_val, best_scope);
	g_min_perf_cache.dirty = 0;
	g_min_perf_cache.on_battery = on_battery;
	g_min_perf_cache.has_effective = 1;
	g_min_perf_cache.effective_val = best_val;
	g_min_perf_cache.effective_scope = best_scope;
	snprintf(g_min_perf_cache.owner_class, sizeof(g_min_perf_cache.owner_class),
		 "%s", best_cls);
}

static void sync_max_perf_owner(const struct lpmd_config_t *config,
			      const char *candidate_cls)
{
	size_t n, i;
	int best_val = 101;
	unsigned int best_scope = LPMD_PERF_SCOPE_GLOBAL;
	char best_cls[sizeof(g_max_perf_owner.owner_class)] = { 0 };
	int found = 0;
	int on_battery;

	(void)candidate_cls;

	if (!g_pc_ctx || !config)
		return;

	on_battery = is_on_battery();
	if (!g_max_perf_cache.dirty && g_max_perf_cache.on_battery == on_battery)
		return;

	n = process_cpuset_attached_count(g_pc_ctx);
	for (i = 0; i < n; i++) {
		pid_t pid = 0;
		const char *cls = NULL;
		int use_p = 0, use_e = 0, use_l = 0;
		int val;
		unsigned int scope;

		if (process_cpuset_attached_get_ex(g_pc_ctx, i, &pid, &cls,
					   &use_p, &use_e, &use_l) < 0)
			continue;
		if (!pid_is_live(pid))
			continue;
		if (!class_get_max_perf_override_value(config, cls, &val, &scope))
			continue;

		if (!found || val < best_val) {
			best_val = val;
			best_scope = scope;
			snprintf(best_cls, sizeof(best_cls), "%s", cls ? cls : "");
			found = 1;
		}
	}

	if (!found) {
		if (g_max_perf_owner.owner_class[0]) {
			if (g_max_perf_owner.reset_override)
				g_max_perf_owner.reset_override();
			lpmd_log_info(
				"process_cpuset: no active class max_perf_pct override, restored default\n");
			g_max_perf_owner.owner_class[0] = '\0';
		}
		g_max_perf_cache.dirty = 0;
		g_max_perf_cache.on_battery = on_battery;
		g_max_perf_cache.has_effective = 0;
		g_max_perf_cache.effective_val = 0;
		g_max_perf_cache.effective_scope = LPMD_PERF_SCOPE_GLOBAL;
		g_max_perf_cache.owner_class[0] = '\0';
		return;
	}

	if (g_max_perf_cache.has_effective &&
	    g_max_perf_cache.effective_val == best_val &&
	    g_max_perf_cache.effective_scope == best_scope &&
	    !strcasecmp(g_max_perf_cache.owner_class, best_cls)) {
		g_max_perf_cache.dirty = 0;
		g_max_perf_cache.on_battery = on_battery;
		return;
	}

	if (!g_max_perf_owner.owner_class[0] &&
	    g_max_perf_owner.capture_restore_state)
		g_max_perf_owner.capture_restore_state();

	if (strcasecmp(g_max_perf_owner.owner_class, best_cls)) {
		snprintf(g_max_perf_owner.owner_class,
			 sizeof(g_max_perf_owner.owner_class), "%s", best_cls);
		lpmd_log_info(
			"process_cpuset: class %s is now max_perf_pct owner (effective=%d)\n",
			g_max_perf_owner.owner_class, best_val);
	}

	apply_max_perf_value(best_val, best_scope);
	g_max_perf_cache.dirty = 0;
	g_max_perf_cache.on_battery = on_battery;
	g_max_perf_cache.has_effective = 1;
	g_max_perf_cache.effective_val = best_val;
	g_max_perf_cache.effective_scope = best_scope;
	snprintf(g_max_perf_cache.owner_class, sizeof(g_max_perf_cache.owner_class),
		 "%s", best_cls);
}

static void sync_gt_ia_bias_owner(const struct lpmd_config_t *config,
				 const char *candidate_cls)
{
	size_t n, i;
	uint32_t best_val = 0;
	char best_cls[sizeof(g_gt_ia_bias_owner.owner_class)] = { 0 };
	int found = 0;

	(void)candidate_cls;

	if (!g_pc_ctx || !config)
		return;

	if (!g_gt_ia_bias_cache.dirty)
		return;

	n = process_cpuset_attached_count(g_pc_ctx);
	for (i = 0; i < n; i++) {
		pid_t pid = 0;
		const char *cls = NULL;
		int use_p = 0, use_e = 0, use_l = 0;
		uint32_t val;

		if (process_cpuset_attached_get_ex(g_pc_ctx, i, &pid, &cls,
					   &use_p, &use_e, &use_l) < 0)
			continue;
		if (!pid_is_live(pid))
			continue;
		if (!class_get_gt_ia_bias_override_value(config, cls, &val))
			continue;

		if (!found || val > best_val) {
			best_val = val;
			snprintf(best_cls, sizeof(best_cls), "%s", cls ? cls : "");
			found = 1;
		}
	}

	if (!found) {
		if (g_gt_ia_bias_owner.owner_class[0]) {
			if (g_gt_ia_bias_owner.reset_override)
				g_gt_ia_bias_owner.reset_override();
			lpmd_log_info(
				"process_cpuset: no active class gt_ia_bias override, restored default\n");
			g_gt_ia_bias_owner.owner_class[0] = '\0';
		}
		g_gt_ia_bias_cache.dirty = 0;
		g_gt_ia_bias_cache.has_effective = 0;
		g_gt_ia_bias_cache.effective_val = 0;
		g_gt_ia_bias_cache.owner_class[0] = '\0';
		return;
	}

	if (g_gt_ia_bias_cache.has_effective &&
	    g_gt_ia_bias_cache.effective_val == best_val &&
	    !strcasecmp(g_gt_ia_bias_cache.owner_class, best_cls)) {
		g_gt_ia_bias_cache.dirty = 0;
		return;
	}

	if (!g_gt_ia_bias_owner.owner_class[0] &&
	    g_gt_ia_bias_owner.capture_restore_state)
		g_gt_ia_bias_owner.capture_restore_state();

	if (strcasecmp(g_gt_ia_bias_owner.owner_class, best_cls)) {
		snprintf(g_gt_ia_bias_owner.owner_class,
			 sizeof(g_gt_ia_bias_owner.owner_class), "%s", best_cls);
		lpmd_log_info(
			"process_cpuset: class %s is now gt_ia_bias owner (effective=%" PRIu32 ")\n",
			g_gt_ia_bias_owner.owner_class, best_val);
	}

	apply_gt_ia_bias_value(best_val);
	g_gt_ia_bias_cache.dirty = 0;
	g_gt_ia_bias_cache.has_effective = 1;
	g_gt_ia_bias_cache.effective_val = best_val;
	snprintf(g_gt_ia_bias_cache.owner_class,
		 sizeof(g_gt_ia_bias_cache.owner_class), "%s", best_cls);
}

static void sync_balance_slider_owner(const struct lpmd_config_t *config,
				  const char *candidate_cls)
{
	size_t n, i;
	int best_val = 7;
	char best_cls[sizeof(g_balance_slider_owner.owner_class)] = { 0 };
	int found = 0;
	int on_battery;

	(void)candidate_cls;

	if (!g_pc_ctx || !config)
		return;

	on_battery = is_on_battery();
	if (!g_balance_slider_cache.dirty &&
	    g_balance_slider_cache.on_battery == on_battery)
		return;

	n = process_cpuset_attached_count(g_pc_ctx);
	for (i = 0; i < n; i++) {
		pid_t pid = 0;
		const char *cls = NULL;
		int use_p = 0, use_e = 0, use_l = 0;
		int val;

		if (process_cpuset_attached_get_ex(g_pc_ctx, i, &pid, &cls,
					   &use_p, &use_e, &use_l) < 0)
			continue;
		if (!pid_is_live(pid))
			continue;
		if (!class_get_balance_slider_override_value(config, cls, &val))
			continue;

		if (!found || val < best_val) {
			best_val = val;
			snprintf(best_cls, sizeof(best_cls), "%s", cls ? cls : "");
			found = 1;
		}
	}

	if (!found) {
		if (g_balance_slider_owner.owner_class[0]) {
			if (g_balance_slider_owner.reset_override)
				g_balance_slider_owner.reset_override();
			lpmd_log_info(
				"process_cpuset: no active class balance_slider override, restored default\n");
			g_balance_slider_owner.owner_class[0] = '\0';
		}
		g_balance_slider_cache.dirty = 0;
		g_balance_slider_cache.on_battery = on_battery;
		g_balance_slider_cache.has_effective = 0;
		g_balance_slider_cache.effective_val = 0;
		g_balance_slider_cache.owner_class[0] = '\0';
		return;
	}

	if (g_balance_slider_cache.has_effective &&
	    g_balance_slider_cache.effective_val == best_val &&
	    !strcasecmp(g_balance_slider_cache.owner_class, best_cls)) {
		g_balance_slider_cache.dirty = 0;
		g_balance_slider_cache.on_battery = on_battery;
		return;
	}

	if (!g_balance_slider_owner.owner_class[0] &&
	    g_balance_slider_owner.capture_restore_state)
		g_balance_slider_owner.capture_restore_state();

	if (strcasecmp(g_balance_slider_owner.owner_class, best_cls)) {
		snprintf(g_balance_slider_owner.owner_class,
			 sizeof(g_balance_slider_owner.owner_class), "%s", best_cls);
		lpmd_log_info(
			"process_cpuset: class %s is now balance_slider owner (effective=%d)\n",
			g_balance_slider_owner.owner_class, best_val);
	}

	apply_balance_slider_value(config, best_val);
	g_balance_slider_cache.dirty = 0;
	g_balance_slider_cache.on_battery = on_battery;
	g_balance_slider_cache.has_effective = 1;
	g_balance_slider_cache.effective_val = best_val;
	snprintf(g_balance_slider_cache.owner_class,
		 sizeof(g_balance_slider_cache.owner_class), "%s", best_cls);
}

static void sync_slider_offset_owner(const struct lpmd_config_t *config,
				 const char *candidate_cls)
{
	size_t n, i;
	int best_val = 7;
	char best_cls[sizeof(g_slider_offset_owner.owner_class)] = { 0 };
	int found = 0;
	int on_battery;

	(void)candidate_cls;

	if (!g_pc_ctx || !config)
		return;

	on_battery = is_on_battery();
	if (!g_slider_offset_cache.dirty &&
	    g_slider_offset_cache.on_battery == on_battery)
		return;

	n = process_cpuset_attached_count(g_pc_ctx);
	for (i = 0; i < n; i++) {
		pid_t pid = 0;
		const char *cls = NULL;
		int use_p = 0, use_e = 0, use_l = 0;
		int val;

		if (process_cpuset_attached_get_ex(g_pc_ctx, i, &pid, &cls,
					   &use_p, &use_e, &use_l) < 0)
			continue;
		if (!pid_is_live(pid))
			continue;
		if (!class_get_slider_offset_override_value(config, cls, &val))
			continue;

		if (!found || val < best_val) {
			best_val = val;
			snprintf(best_cls, sizeof(best_cls), "%s", cls ? cls : "");
			found = 1;
		}
	}

	if (!found) {
		if (g_slider_offset_owner.owner_class[0]) {
			if (g_slider_offset_owner.reset_override)
				g_slider_offset_owner.reset_override();
			lpmd_log_info(
				"process_cpuset: no active class slider_offset override, restored default\n");
			g_slider_offset_owner.owner_class[0] = '\0';
		}
		g_slider_offset_cache.dirty = 0;
		g_slider_offset_cache.on_battery = on_battery;
		g_slider_offset_cache.has_effective = 0;
		g_slider_offset_cache.effective_val = 0;
		g_slider_offset_cache.owner_class[0] = '\0';
		return;
	}

	if (g_slider_offset_cache.has_effective &&
	    g_slider_offset_cache.effective_val == best_val &&
	    !strcasecmp(g_slider_offset_cache.owner_class, best_cls)) {
		g_slider_offset_cache.dirty = 0;
		g_slider_offset_cache.on_battery = on_battery;
		return;
	}

	if (!g_slider_offset_owner.owner_class[0] &&
	    g_slider_offset_owner.capture_restore_state)
		g_slider_offset_owner.capture_restore_state();

	if (strcasecmp(g_slider_offset_owner.owner_class, best_cls)) {
		snprintf(g_slider_offset_owner.owner_class,
			 sizeof(g_slider_offset_owner.owner_class), "%s", best_cls);
		lpmd_log_info(
			"process_cpuset: class %s is now slider_offset owner (effective=%d)\n",
			g_slider_offset_owner.owner_class, best_val);
	}

	apply_slider_offset_value(config, best_val);
	g_slider_offset_cache.dirty = 0;
	g_slider_offset_cache.on_battery = on_battery;
	g_slider_offset_cache.has_effective = 1;
	g_slider_offset_cache.effective_val = best_val;
	snprintf(g_slider_offset_cache.owner_class,
		 sizeof(g_slider_offset_cache.owner_class), "%s", best_cls);
}

static void apply_class_min_perf_override_for_pid(
	const struct lpmd_config_t *config, pid_t pid)
{
	(void)pid;
	sync_min_perf_owner(config, NULL);
}

static void apply_class_max_perf_override_for_pid(
	const struct lpmd_config_t *config, pid_t pid)
{
	(void)pid;
	sync_max_perf_owner(config, NULL);
}

static void apply_class_balance_slider_override_for_pid(
	const struct lpmd_config_t *config, pid_t pid)
{
	(void)pid;
	sync_balance_slider_owner(config, NULL);
}

static void apply_class_slider_offset_override_for_pid(
	const struct lpmd_config_t *config, pid_t pid)
{
	(void)pid;
	sync_slider_offset_owner(config, NULL);
}

static void apply_class_gt_ia_bias_override_for_pid(
	const struct lpmd_config_t *config, pid_t pid)
{
	(void)pid;
	sync_gt_ia_bias_owner(config, NULL);
}

static struct class_tune_owner_t g_min_perf_owner = {
	.field_name = "min_perf_pct",
	.reset_desc = "restored",
	.class_has_override = class_has_min_perf_override,
	.apply_override = apply_class_min_perf_override,
	.capture_restore_state = NULL,
	.reset_override = reset_owned_min_perf_pct,
};

static struct class_tune_owner_t g_max_perf_owner = {
	.field_name = "max_perf_pct",
	.reset_desc = "restored",
	.class_has_override = class_has_max_perf_override,
	.apply_override = apply_class_max_perf_override,
	.capture_restore_state = capture_owned_max_perf_pct_state,
	.reset_override = reset_owned_max_perf_pct_to_zero,
};

static struct class_tune_owner_t g_gt_ia_bias_owner = {
	.field_name = "gt_ia_bias",
	.reset_desc = "restored",
	.class_has_override = class_has_gt_ia_bias_override,
	.apply_override = apply_class_gt_ia_bias_override,
	.capture_restore_state = capture_owned_gt_ia_bias_state,
	.reset_override = reset_owned_gt_ia_bias_to_default,
};

static struct class_tune_owner_t g_balance_slider_owner = {
	.field_name = "balance_slider",
	.reset_desc = "restored",
	.class_has_override = class_has_balance_slider_override,
	.apply_override = apply_class_balance_slider_override,
	.capture_restore_state = capture_owned_balance_slider_state,
	.reset_override = reset_owned_balance_slider_to_default,
};

static struct class_tune_owner_t g_slider_offset_owner = {
	.field_name = "slider_offset",
	.reset_desc = "restored",
	.class_has_override = class_has_slider_offset_override,
	.apply_override = apply_class_slider_offset_override,
	.capture_restore_state = capture_owned_slider_offset_state,
	.reset_override = reset_owned_slider_offset_to_default,
};

static int class_tune_owner_is_locked(const struct class_tune_owner_t *owner,
				      const struct lpmd_config_t *config)
{
	if (!owner || !config || !owner->owner_class[0])
		return 0;

	if (!class_has_live_attached_pid(owner->owner_class))
		return 0;

	if (!owner->class_has_override)
		return 0;

	return owner->class_has_override(config, owner->owner_class);
}

int lpmd_process_cpuset_min_perf_pct_locked(void)
{
	struct lpmd_config_t *config = get_lpmd_config();

	if (!g_pc_ctx)
		return 0;

	return class_tune_owner_is_locked(&g_min_perf_owner, config);
}

int lpmd_process_cpuset_balance_slider_locked(void)
{
	struct lpmd_config_t *config = get_lpmd_config();

	if (!g_pc_ctx)
		return 0;

	return class_tune_owner_is_locked(&g_balance_slider_owner, config);
}

int lpmd_process_cpuset_slider_offset_locked(void)
{
	struct lpmd_config_t *config = get_lpmd_config();

	if (!g_pc_ctx)
		return 0;

	return class_tune_owner_is_locked(&g_slider_offset_owner, config);
}

/*
 * Re-resolve every class-owned tuning knob after a power source change.
 *
 * A class can set different AC and DC values for a knob, or set it for one
 * source only. The owners are otherwise only recomputed from process events
 * and the periodic rescan, so a class's DC value would not replace its AC
 * value, nor a class that only sets AC values let go, until one of those
 * happened to run. Marking the caches dirty makes every sync recompute its
 * owner for the new source now.
 */
void lpmd_process_cpuset_power_source_changed(void)
{
	struct lpmd_config_t *config = get_lpmd_config();

	if (!g_pc_ctx || !config)
		return;

	mark_perf_tuning_dirty();
	sync_min_perf_owner(config, NULL);
	sync_max_perf_owner(config, NULL);
	sync_gt_ia_bias_owner(config, NULL);
	sync_balance_slider_owner(config, NULL);
	sync_slider_offset_owner(config, NULL);
}

const char *lpmd_process_cpuset_min_perf_pct_owner(void)
{
	if (!g_pc_ctx)
		return NULL;

	return g_min_perf_owner.owner_class[0] ? g_min_perf_owner.owner_class : NULL;
}

const char *lpmd_process_cpuset_balance_slider_owner(void)
{
	if (!g_pc_ctx)
		return NULL;

	return g_balance_slider_owner.owner_class[0] ? g_balance_slider_owner.owner_class : NULL;
}

const char *lpmd_process_cpuset_slider_offset_owner(void)
{
	if (!g_pc_ctx)
		return NULL;

	return g_slider_offset_owner.owner_class[0] ? g_slider_offset_owner.owner_class : NULL;
}

static void user_xml_path(char *out, size_t cap)
{
	snprintf(out, cap, "%s/%s", TDCONFDIR, PROCESS_CPUSET_USER_CONFIG_FILE);
}

/*
 * Append a <Process> entry to the user-editable XML file. If the file
 * doesn't exist yet, create a minimal one with a single
 * <ProcessCpusetConfig> root. If an entry with the same <Name> already
 * exists, replace it. Returns 0 on success, -1 on error.
 */
static int user_xml_upsert_process(const char *path, const char *name,
				   const char *classification,
				   int allow_session)
{
	xmlDoc *doc = NULL;
	xmlNode *root = NULL;
	xmlNode *cur, *new_proc;
	struct stat st;
	int rc = -1;

	if (!path || !name || !*name || !classification || !*classification)
		return -1;

	if (stat(path, &st) == 0) {
		doc = xmlReadFile(path, NULL, XML_PARSE_NOBLANKS);
		if (doc)
			root = xmlDocGetRootElement(doc);
		if (!root ||
		    strcmp((const char *)root->name, "ProcessCpusetConfig")) {
			lpmd_log_warn(
				"process_cpuset: %s missing/invalid root, recreating\n",
				path);
			if (doc)
				xmlFreeDoc(doc);
			doc = NULL;
			root = NULL;
		}
	}

	if (!doc) {
		doc = xmlNewDoc(BAD_CAST "1.0");
		if (!doc)
			return -1;
		root = xmlNewNode(NULL, BAD_CAST "ProcessCpusetConfig");
		if (!root) {
			xmlFreeDoc(doc);
			return -1;
		}
		xmlDocSetRootElement(doc, root);
	}

	/* Replace any existing <Process> with the same <Name>. */
	for (cur = root->children; cur;) {
		xmlNode *next = cur->next;
		if (cur->type == XML_ELEMENT_NODE &&
		    !strcmp((const char *)cur->name, "Process")) {
			xmlNode *kid;
			for (kid = cur->children; kid; kid = kid->next) {
				if (kid->type != XML_ELEMENT_NODE)
					continue;
				if (strcmp((const char *)kid->name, "Name"))
					continue;
				xmlChar *val = xmlNodeListGetString(
					doc, kid->xmlChildrenNode, 1);
				if (val && !strcmp((const char *)val, name)) {
					xmlUnlinkNode(cur);
					xmlFreeNode(cur);
				}
				if (val)
					xmlFree(val);
				break;
			}
		}
		cur = next;
	}

	new_proc = xmlNewChild(root, NULL, BAD_CAST "Process", NULL);
	if (!new_proc)
		goto out;
	if (!xmlNewChild(new_proc, NULL, BAD_CAST "Name", BAD_CAST name))
		goto out;
	if (!xmlNewChild(new_proc, NULL, BAD_CAST "Classification",
			 BAD_CAST classification))
		goto out;
	if (allow_session) {
		if (!xmlNewChild(new_proc, NULL, BAD_CAST "AllowSession",
				 BAD_CAST "true"))
			goto out;
	}

	if (xmlSaveFormatFileEnc(path, doc, "UTF-8", 1) < 0) {
		lpmd_log_warn("process_cpuset: failed to write %s\n", path);
		goto out;
	}
	rc = 0;
out:
	xmlFreeDoc(doc);
	return rc;
}

/*
 * Initialize the per-process cpuset manager from LPMD state.
 *
 * Call ordering constraints are lpmd_class_resolver_new()'s. No-op if
 * <UseProcessCPUSet> is not set.
 */
int lpmd_process_cpuset_init(struct lpmd_config_t *config)
{
	char sys_path[MAX_FILE_NAME_PATH];
	char user_path[MAX_FILE_NAME_PATH];

	if (!config || !config->use_process_cpuset)
		return 0;

	if (g_pc_ctx) {
		lpmd_log_warn("process_cpuset already initialized\n");
		return 0;
	}

	snprintf(sys_path, sizeof(sys_path), "%s/%s", TDCONFDIR,
		 PROCESS_CPUSET_CONFIG_FILE);
	user_xml_path(user_path, sizeof(user_path));

	g_pc_ctx = lpmd_class_resolver_new(config, sys_path, user_path, NULL);
	if (!g_pc_ctx)
		return -1;

	/* Debug: log per-classification cpusets so the operator can
     * see what each tier maps to under the active P/E/LP-E sets. */
	process_cpuset_log_class_defaults(g_pc_ctx);
	log_class_tuning_overrides(config);

	/*
	 * Say the rescan cadence out loud. It is the only thing that reaps
	 * dead PIDs from the attached set, so an operator who turns it off is
	 * choosing that too and should be able to see the choice took effect.
	 */
	if (config->process_cpuset_rescan_interval > 0)
		lpmd_log_info("process_cpuset: periodic rescan every %d s\n",
			      config->process_cpuset_rescan_interval);
	else
		lpmd_log_info(
			"process_cpuset: periodic rescan disabled; event-driven only, dead PIDs are not reaped\n");

	/*
     * Do NOT perform the initial bind here: the daemon's state at
     * startup is LPMD_OFF, and OFF must be fully inert (no transient
     * cpuset scopes). The first transition to AUTO/PROCESS-PRECONFIG/ON triggers
     * a rescan that attaches matching PIDs.
     */
	return 0;
}

/*
 * Stop every transient cpuset scope started by this context, then drop
 * the context. Safe to call even if init was never run.
 *
 * Uses the non-killing release path so processes survive intel_lpmd
 * shutdown / restart with their default (system-inherited) affinity.
 */
void lpmd_process_cpuset_uninit(void)
{
	clear_class_tune_owner(&g_min_perf_owner, 1);
	clear_class_tune_owner(&g_max_perf_owner, 1);
	clear_class_tune_owner(&g_gt_ia_bias_owner, 1);
	clear_class_tune_owner(&g_balance_slider_owner, 1);
	clear_class_tune_owner(&g_slider_offset_owner, 1);
	reset_perf_tuning_cache();

	if (!g_pc_ctx)
		return;

	lpmd_process_cpuset_proc_connector_uninit();
	process_cpuset_release_all(g_pc_ctx);
	process_cpuset_free(g_pc_ctx);
	g_pc_ctx = NULL;
}

/*
 * Unbind every PID this context bound, but keep the context alive
 * (config, groups, class defaults are preserved). After this call no
 * PIDs are bound; a subsequent lpmd_process_cpuset_rescan() (or the
 * periodic rescan) will re-bind matching PIDs from <Process> entries
 * again.
 */
void lpmd_process_cpuset_unbind_all(void)
{
	int n;

	clear_class_tune_owner(&g_min_perf_owner, 1);
	clear_class_tune_owner(&g_max_perf_owner, 1);
	clear_class_tune_owner(&g_gt_ia_bias_owner, 1);
	clear_class_tune_owner(&g_balance_slider_owner, 1);
	clear_class_tune_owner(&g_slider_offset_owner, 1);
	reset_perf_tuning_cache();

	if (!g_pc_ctx) {
		lpmd_log_msg("process_cpuset: not active; nothing to unbind\n");
		return;
	}

	/*
     * Restores each PID's original affinity mask in place. Nothing is
     * moved between cgroups and nothing is signalled -- a PID that set
     * its own affinity after we bound it keeps it.
     */
	n = process_cpuset_release_all(g_pc_ctx);
	if (n < 0)
		lpmd_log_warn("process_cpuset: unbind-all failed\n");
	else
		lpmd_log_msg("process_cpuset: restored affinity on %d PID(s)\n",
			     n);
}

/*
 * Whether some knob is still recorded as owned by a class that has no live
 * attached PID left. The syncs only recompute when their cache is dirty, and
 * the dirty mark for a lost PID comes from its exit event -- which kernels
 * that filter proc connector events (exec and comm only) never deliver. The
 * rescan then prunes the PID silently, the syncs return early, and the
 * owner's value (a 50% min_perf_pct floor, say) outlives the game.
 */
static int tune_owner_orphaned(void)
{
	const struct class_tune_owner_t *owners[] = {
		&g_min_perf_owner, &g_max_perf_owner, &g_gt_ia_bias_owner,
		&g_balance_slider_owner, &g_slider_offset_owner,
	};
	size_t i;

	for (i = 0; i < sizeof(owners) / sizeof(owners[0]); i++)
		if (owners[i]->owner_class[0] &&
		    !class_has_live_attached_pid(owners[i]->owner_class))
			return 1;
	return 0;
}

/*
 * Periodic rescan of /proc to attach any newly-spawned matching PIDs
 * that didn't exist when lpmd_process_cpuset_init() ran. No-op if
 * <UseProcessCPUSet> is disabled.
 */
void lpmd_process_cpuset_rescan(void)
{
	int n;
	size_t i, attached_n;
	struct lpmd_config_t *config;

	if (!g_pc_ctx)
		return;

	/* OFF means truly nothing: do not bind any PID. */
	if (get_lpmd_state() == LPMD_OFF)
		return;

	n = process_cpuset_apply_once(g_pc_ctx, 0);
	process_cpuset_apply_pending_focus(g_pc_ctx);
	if (n > 0)
		lpmd_log_info("process_cpuset: rescan attached %d new PIDs\n",
			      n);
	else if (n < 0)
		lpmd_log_warn("process_cpuset: rescan failed\n");

	if (n <= 0) {
		if (tune_owner_orphaned())
			mark_perf_tuning_dirty();
		sync_min_perf_owner(get_lpmd_config(), NULL);
		sync_max_perf_owner(get_lpmd_config(), NULL);
		sync_gt_ia_bias_owner(get_lpmd_config(), NULL);
		sync_balance_slider_owner(get_lpmd_config(), NULL);
		sync_slider_offset_owner(get_lpmd_config(), NULL);
		return;
	}

	mark_perf_tuning_dirty();

	config = get_lpmd_config();
	if (!config)
		return;

	attached_n = process_cpuset_attached_count(g_pc_ctx);
	for (i = 0; i < attached_n; i++) {
		pid_t pid = 0;
		const char *cls = NULL;
		int use_p = 0, use_e = 0, use_l = 0;

		if (process_cpuset_attached_get_ex(g_pc_ctx, i, &pid, &cls, &use_p,
						   &use_e, &use_l) < 0)
			continue;
		sync_min_perf_owner(config, cls);
		sync_max_perf_owner(config, cls);
		sync_gt_ia_bias_owner(config, cls);
		sync_balance_slider_owner(config, cls);
		sync_slider_offset_owner(config, cls);
	}

	sync_min_perf_owner(config, NULL);
	sync_max_perf_owner(config, NULL);
	sync_gt_ia_bias_owner(config, NULL);
	sync_balance_slider_owner(config, NULL);
	sync_slider_offset_owner(config, NULL);
}

/*
 * Runtime add of a <Process> entry. Updates the in-memory ctx so the
 * next rescan binds matching PIDs, and persists to the user-editable
 * XML overlay so the entry survives daemon restart.
 *
 * Returns 0 on success (entry added or replaced), -1 on validation /
 * I/O failure. Safe to call when process_cpuset is disabled (returns
 * -1 with a warning).
 */
int lpmd_process_cpuset_add_process_ex(const char *name,
				       const char *classification,
				       int allow_session)
{
	char user_path[MAX_FILE_NAME_PATH];
	int rc;

	if (!g_pc_ctx) {
		lpmd_log_warn("process_cpuset: not active; cannot add '%s'\n",
			      name ? name : "(null)");
		return -1;
	}
	if (!name || !*name || !classification || !*classification) {
		lpmd_log_warn(
			"process_cpuset: add: missing name or classification\n");
		return -1;
	}

	rc = process_cpuset_add_entry_ex(g_pc_ctx, name, classification,
					 allow_session);
	if (rc < 0) {
		lpmd_log_warn(
			"process_cpuset: add: rejected name='%s' class='%s' "
			"(invalid classification or table full)\n",
			name, classification);
		return -1;
	}

	user_xml_path(user_path, sizeof(user_path));
	if (user_xml_upsert_process(user_path, name, classification,
				   allow_session) < 0) {
		lpmd_log_warn(
			"process_cpuset: add: in-memory updated but persist to %s failed\n",
			user_path);
		return -1;
	}

	lpmd_log_msg("process_cpuset: %s '%s' as %s (persisted to %s)\n",
		     rc == 1 ? "added" : "updated", name, classification,
		     user_path);

	/* Bind any matching PIDs that already exist. Honors the OFF gate
     * inside lpmd_process_cpuset_rescan(). */
	lpmd_process_cpuset_rescan();
	return 0;
}

int lpmd_process_cpuset_add_process(const char *name,
				    const char *classification)
{
	return lpmd_process_cpuset_add_process_ex(name, classification, 0);
}

/*
 * Promote @pid to user_interactive (typically the focused window/tab),
 * or demote the previously-promoted PID when @pid == 0. Thin wrapper
 * around process_cpuset_set_focus_pid() with logging and the OFF gate.
 *
 * Returns 0 on success (including no-op when focus pid is not
 * attached yet), or a negative error code.
 */
int lpmd_process_cpuset_set_focus_pid(pid_t pid, uid_t uid)
{
	int ret;

	if (!g_pc_ctx) {
		lpmd_log_warn(
			"process_cpuset: not active; ignoring focus pid %d\n",
			(int)pid);
		return -1;
	}
	ret = process_cpuset_set_focus_pid(g_pc_ctx, pid, uid);
	if (ret == -EACCES)
		return ret;
	if (ret < 0) {
		lpmd_log_warn("process_cpuset: set_focus_pid(%d) failed\n",
			      (int)pid);
		return -1;
	}
	lpmd_log_debug("process_cpuset: focus pid = %d\n", (int)pid);
	return 0;
}

/*
 * Announce / withdraw a user-session focus relay (e.g.
 * intel_lpmd_focus_helper). Until the helper calls this with
 * @present=1, user_initiated mirrors user_interactive so user-session
 * apps aren't penalised in the absence of any focus signal.
 */
int lpmd_process_cpuset_set_focus_helper_present(int present)
{
	if (!g_pc_ctx) {
		lpmd_log_warn(
			"process_cpuset: not active; ignoring focus helper "
			"%s\n",
			present ? "present" : "absent");
		return -1;
	}
	if (process_cpuset_set_focus_helper_present(g_pc_ctx, present) < 0) {
		lpmd_log_warn("process_cpuset: set_focus_helper_present(%d) "
			      "failed\n",
			      present);
		return -1;
	}
	lpmd_log_info("process_cpuset: focus helper %s\n",
		      present ? "PRESENT" : "ABSENT");
	return 0;
}

/*
 * ---------- Kernel proc connector (event-driven classification) ----------
 *
 * Subscribe to the kernel's process events multicast group so we can
 * attach matching PIDs the moment they exec(), instead of waiting for
 * the periodic /proc rescan. Requires CAP_NET_ADMIN; if the socket
 * cannot be opened we silently fall back to the rescan-only path.
 */

/* Wire payload for the PROC_CN_MCAST_LISTEN/IGNORE control messages and
 * for incoming events. Keeps the cn_msg's flexible array trailing the
 * proc_event payload so the kernel sees a single contiguous buffer. */
struct pc_cn_subscribe_msg {
	struct nlmsghdr nl;
	struct cn_msg cn;
	enum proc_cn_mcast_op op;
} __attribute__((packed));

struct pc_cn_event_msg {
	struct nlmsghdr nl;
	struct cn_msg cn;
	struct proc_event ev;
} __attribute__((packed));

static int proc_connector_send_op(int fd, enum proc_cn_mcast_op op)
{
	struct pc_cn_subscribe_msg msg;

	memset(&msg, 0, sizeof(msg));
	msg.nl.nlmsg_len = sizeof(msg);
	msg.nl.nlmsg_type = NLMSG_DONE;
	msg.nl.nlmsg_pid = getpid();
	msg.cn.id.idx = CN_IDX_PROC;
	msg.cn.id.val = CN_VAL_PROC;
	msg.cn.len = sizeof(op);
	msg.op = op;

	if (send(fd, &msg, sizeof(msg), 0) != (ssize_t)sizeof(msg)) {
		lpmd_log_warn(
			"process_cpuset: connector send(op=%d) failed: %s\n",
			(int)op, strerror(errno));
		return -1;
	}
	return 0;
}

/*
 * The event types classification needs: an exec gives a process its comm,
 * and a rename can change it. Forks and exits are left out where the kernel
 * can filter them, and they are most of the traffic: a build raises a fork,
 * an exec and an exit per command it runs, and every one of them wakes the
 * daemon. What is given up:
 *  - a child of a bound process that never execs keeps the inherited
 *    (correct) mask, but is only tracked, and so put back on OFF, from the
 *    next periodic rescan;
 *  - a bound process that exits stays in the attached set, and keeps any
 *    class tuning override it owns, until that rescan prunes it.
 */
#define PC_CN_EVENTS (PROC_EVENT_EXEC | PROC_EVENT_COMM)

/* Linux 6.6 added per-listener event filtering (struct proc_input). An older
 * kernel silently drops a subscribe message of that size, so asking for a
 * filter there would mean no events at all. */
static int kernel_filters_proc_events(void)
{
	static int cached = -1;
	struct utsname u;
	int major = 0, minor = 0;

	if (cached >= 0)
		return cached;
	cached = 0;
	if (uname(&u) == 0 && sscanf(u.release, "%d.%d", &major, &minor) == 2)
		cached = major > 6 || (major == 6 && minor >= 6);
	return cached;
}

#ifdef PROC_EVENT_ALL
struct pc_cn_filter_msg {
	struct nlmsghdr nl;
	struct cn_msg cn;
	struct proc_input in;
} __attribute__((packed));
#endif

/*
 * PROC_CN_MCAST_LISTEN, filtered to PC_CN_EVENTS where the kernel supports it.
 * Every LISTEN goes through here: a later IGNORE resets the filter, so the
 * resume after OFF must send it again.
 */
static int proc_connector_listen(int fd)
{
#ifdef PROC_EVENT_ALL
	if (kernel_filters_proc_events()) {
		struct pc_cn_filter_msg msg;

		memset(&msg, 0, sizeof(msg));
		msg.nl.nlmsg_len = sizeof(msg);
		msg.nl.nlmsg_type = NLMSG_DONE;
		msg.nl.nlmsg_pid = getpid();
		msg.cn.id.idx = CN_IDX_PROC;
		msg.cn.id.val = CN_VAL_PROC;
		msg.cn.len = sizeof(msg.in);
		msg.in.mcast_op = PROC_CN_MCAST_LISTEN;
		msg.in.event_type = PC_CN_EVENTS;

		if (send(fd, &msg, sizeof(msg), 0) != (ssize_t)sizeof(msg)) {
			lpmd_log_warn(
				"process_cpuset: connector filtered listen failed: %s\n",
				strerror(errno));
			return -1;
		}
		return 0;
	}
#endif
	return proc_connector_send_op(fd, PROC_CN_MCAST_LISTEN);
}

/*
 * Open and subscribe a NETLINK_CONNECTOR socket for PROC_EVENT_*.
 * Returns the fd on success (>= 0), or -1 on failure (lack of
 * CAP_NET_ADMIN, kernel without CONFIG_PROC_EVENTS, etc.). Idempotent;
 * subsequent calls return the cached fd.
 */
int lpmd_process_cpuset_proc_connector_init(void)
{
	struct sockaddr_nl sa;
	int fd;

	if (!g_pc_ctx)
		return -1;
	if (g_pc_connector_fd >= 0)
		return g_pc_connector_fd;

	fd = socket(PF_NETLINK, SOCK_DGRAM | SOCK_CLOEXEC, NETLINK_CONNECTOR);
	if (fd < 0) {
		lpmd_log_warn(
			"process_cpuset: open NETLINK_CONNECTOR failed: %s\n",
			strerror(errno));
		return -1;
	}

	memset(&sa, 0, sizeof(sa));
	sa.nl_family = AF_NETLINK;
	sa.nl_pid = getpid();
	sa.nl_groups = CN_IDX_PROC;
	if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
		lpmd_log_warn("process_cpuset: connector bind failed: %s\n",
			      strerror(errno));
		close(fd);
		return -1;
	}

	/* The proc connector emits one event per fork/exec/exit system-wide,
     * which on a busy host (boot, login, build) can easily burst past
     * the default ~208 KiB SO_RCVBUF and cause ENOBUFS drops. Bump the
     * buffer; fall back to the privileged SO_RCVBUFFORCE if the
     * unprivileged setsockopt is capped by net.core.rmem_max. */
	{
		int rcvbuf = 8 * 1024 * 1024; /* 8 MiB */
		if (setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf,
			       sizeof(rcvbuf)) < 0) {
			if (setsockopt(fd, SOL_SOCKET, SO_RCVBUFFORCE, &rcvbuf,
				       sizeof(rcvbuf)) < 0) {
				lpmd_log_info(
					"process_cpuset: SO_RCVBUF bump failed: %s\n",
					strerror(errno));
			}
		}
	}

	if (proc_connector_listen(fd) < 0) {
		close(fd);
		return -1;
	}

	g_pc_connector_fd = fd;
	lpmd_log_info(
		"process_cpuset: proc-connector listener active (fd=%d, %s)\n", fd,
		kernel_filters_proc_events() ? "exec and comm events only" :
					       "all events");
	return fd;
}

/* Drain one kernel notification batch from the connector socket and
 * dispatch interesting events (exec, fork) to process_cpuset_apply_pid().
 * Safe to call from the main poll loop on POLLIN. */
void lpmd_process_cpuset_proc_connector_handle(void)
{
	/* The connector multiplexes many subsystems; loop until EAGAIN. */
	for (;;) {
		struct pc_cn_event_msg msg;
		ssize_t r;
		pid_t pid;

		if (g_pc_connector_fd < 0)
			return;

		r = recv(g_pc_connector_fd, &msg, sizeof(msg), MSG_DONTWAIT);
		if (r < 0) {
			if (errno == EAGAIN || errno == EWOULDBLOCK)
				return;
			if (errno == EINTR)
				continue;
			if (errno == ENOBUFS) {
				/* Kernel dropped events because our receive buffer
                 * filled up. We've lost notifications, so the only
                 * safe recovery is a full /proc rescan to catch any
                 * matching PIDs spawned during the burst. */
				lpmd_log_info(
					"process_cpuset: connector overflow; "
					"triggering full rescan\n");
				lpmd_process_cpuset_rescan();
				continue;
			}
			lpmd_log_warn("process_cpuset: connector recv: %s\n",
				      strerror(errno));
			return;
		}
		if (r == 0)
			return;
		if ((size_t)r < sizeof(msg))
			continue;
		if (msg.cn.id.idx != CN_IDX_PROC ||
		    msg.cn.id.val != CN_VAL_PROC)
			continue;

		/* Skip when OFF so the daemon can't bind anything in idle mode. */
		if (get_lpmd_state() == LPMD_OFF)
			continue;

		/* Always take process_tgid, never process_pid. The connector
		 * reports the *thread* that caused the event, so process_pid
		 * is a TID for anything raised by a non-leader thread. Acting
		 * on that TID treats one thread as if it were a process: the
		 * thread's own comm is matched against config entries that
		 * name programs, and every sibling thread raising the same
		 * event triggers another full re-evaluation of the same
		 * process. A thread pool that names its workers via
		 * prctl(PR_SET_NAME) produced one event per worker this way.
		 * process_tgid is the process in every case, and equals
		 * process_pid when the leader is the one that acted, so the
		 * pidset_contains() check in process_cpuset_apply_pid() can
		 * then collapse the duplicates. */
		switch (msg.ev.what) {
		/* FORK and EXIT only arrive where the kernel cannot filter
		 * them out; see PC_CN_EVENTS. */
		case PROC_EVENT_FORK:
			/* A fork(2) child inherits its parent's affinity mask,
			 * so a child of a task we narrowed is already running
			 * on our mask before it has done anything. If it goes
			 * on to exec, PROC_EVENT_EXEC would cover it -- but a
			 * child that never execs (a forking daemon's worker, a
			 * shell subshell) raises no other event, and would keep
			 * the inherited mask until the next periodic rescan.
			 * Evaluating it here gets it onto its own policy, and
			 * tracked so release_all() can put it back.
			 *
			 * child_tgid equals parent_tgid when the "fork" was
			 * really a new thread; the process is already handled,
			 * so skip those rather than re-evaluating the parent
			 * once per thread it spawns. */
			if (msg.ev.event_data.fork.child_tgid ==
			    msg.ev.event_data.fork.parent_tgid)
				continue;
			/*
			 * Until it execs, a child has its parent's comm, cgroup
			 * and units, so it resolves to the parent's policy. If
			 * the parent is not bound, neither would the child be:
			 * evaluating it only costs /proc reads, once per fork
			 * on the whole system. Only a bound parent's child
			 * needs tracking, so release_all() can put it back.
			 */
			if (!process_cpuset_is_attached(
				    g_pc_ctx, msg.ev.event_data.fork.parent_tgid))
				continue;
			pid = msg.ev.event_data.fork.child_tgid;
			break;
		case PROC_EVENT_EXEC:
			pid = msg.ev.event_data.exec.process_tgid;
			break;
		case PROC_EVENT_EXIT: {
			struct lpmd_config_t *config = get_lpmd_config();

			const char *cls = NULL;

			/*
			 * This event fires for every task exit on the system.
			 * Only a process we bound can matter, so skip thread
			 * exits and everything else. A bound process is
			 * dropped from the attached set here rather than at
			 * the next rescan: until then it would stay in the set
			 * the per-event code below walks, and a burst of short
			 * bound processes (a shell loop under a classified
			 * shell) grew that walk with every fork. It also stops
			 * counting as live: kill(pid, 0) succeeds on a zombie.
			 * A leader that exits before its other threads drops
			 * out early; the next rescan re-attaches it.
			 */
			if (msg.ev.event_data.exit.process_pid !=
			    msg.ev.event_data.exit.process_tgid)
				continue;
			if (process_cpuset_forget_pid(
				    g_pc_ctx, msg.ev.event_data.exit.process_tgid,
				    &cls) != 1)
				continue;
			/*
			 * A class with no tuning override never owns a knob, so
			 * losing one of its PIDs needs no recompute. The syncs
			 * still run: without the dirty mark they return at once
			 * unless the power source changed.
			 */
			if (class_has_any_tuning_override(config, cls))
				mark_perf_tuning_dirty();

			sync_min_perf_owner(config, NULL);
			sync_max_perf_owner(config, NULL);
			sync_gt_ia_bias_owner(config, NULL);
			sync_balance_slider_owner(config, NULL);
			sync_slider_offset_owner(config, NULL);
			continue;
		}
		case PROC_EVENT_COMM:
			/* A task renamed itself (e.g. via prctl(PR_SET_NAME)),
             * so a config entry that didn't match at exec time may
             * match now: re-evaluate the process. Note this fires for
             * thread renames too, which is why the tgid matters -- we
             * re-check the process, not the thread that was renamed. */
			pid = msg.ev.event_data.comm.process_tgid;
			break;
		default:
			continue;
		}

		if (process_cpuset_apply_pid(g_pc_ctx, pid, 0) == 1) {
			struct lpmd_config_t *config = get_lpmd_config();

			process_cpuset_apply_pending_focus(g_pc_ctx);

			/*
			 * Marking the caches dirty makes each sync below walk
			 * the whole attached set, and this runs for every PID
			 * bound from an event. A PID whose class has no tuning
			 * override cannot change which class owns a knob, so
			 * only mark for one that does. Unmarked, the syncs
			 * return at once unless the power source changed.
			 */
			if (class_has_any_tuning_override(
				    config,
				    process_cpuset_attached_class(g_pc_ctx, pid)))
				mark_perf_tuning_dirty();
			if (config) {
				apply_class_min_perf_override_for_pid(config, pid);
				apply_class_max_perf_override_for_pid(config, pid);
				apply_class_gt_ia_bias_override_for_pid(config, pid);
				apply_class_balance_slider_override_for_pid(config, pid);
				apply_class_slider_offset_override_for_pid(config, pid);
			}
		}
	}
}

int lpmd_process_cpuset_proc_connector_fd(void)
{
	return g_pc_connector_fd;
}

/*
 * Stop or resume receiving process events, keeping the socket (and its
 * slot in the main poll loop) open. While OFF every event is discarded
 * unread, yet each one still costs a wakeup and a recv(): at build or
 * boot rates that is a measurable share of a CPU for no effect. Leaving
 * the multicast group stops delivery, and PROC_CN_MCAST_IGNORE lets the
 * kernel stop generating events if no one else listens.
 *
 * Nothing is lost by pausing: events are ignored while OFF anyway, and
 * leaving OFF for PROCESS-PRECONFIG already rescans /proc.
 * Idempotent; a no-op if the connector was never opened.
 */
void lpmd_process_cpuset_proc_connector_set_active(int active)
{
	int grp = CN_IDX_PROC;

	if (g_pc_connector_fd < 0 || g_pc_connector_paused == !active)
		return;

	if (!active) {
		(void)proc_connector_send_op(g_pc_connector_fd,
					     PROC_CN_MCAST_IGNORE);
		if (setsockopt(g_pc_connector_fd, SOL_NETLINK,
			       NETLINK_DROP_MEMBERSHIP, &grp, sizeof(grp)) < 0)
			lpmd_log_warn("process_cpuset: connector pause: %s\n",
				      strerror(errno));
		g_pc_connector_paused = 1;
		lpmd_log_info("process_cpuset: proc-connector paused\n");
		return;
	}

	if (setsockopt(g_pc_connector_fd, SOL_NETLINK, NETLINK_ADD_MEMBERSHIP,
		       &grp, sizeof(grp)) < 0)
		lpmd_log_warn("process_cpuset: connector resume: %s\n",
			      strerror(errno));
	(void)proc_connector_listen(g_pc_connector_fd);
	g_pc_connector_paused = 0;
	lpmd_log_info("process_cpuset: proc-connector resumed\n");
}

void lpmd_process_cpuset_proc_connector_uninit(void)
{
	if (g_pc_connector_fd < 0)
		return;
	/* IGNORE drops a system-wide listener count; never send it twice. */
	if (!g_pc_connector_paused)
		(void)proc_connector_send_op(g_pc_connector_fd, PROC_CN_MCAST_IGNORE);
	close(g_pc_connector_fd);
	g_pc_connector_fd = -1;
	g_pc_connector_paused = 0;
}

/*
 * Returns 1 if /proc/<pid> looks like a kernel thread (empty cmdline),
 * 0 if it looks like a user process, -1 if it could not be determined.
 *
 * Kernel threads always have an empty /proc/<pid>/cmdline. User
 * processes have a non-empty cmdline (argv joined by NULs). Reading
 * cmdline never blocks and works without CAP_SYS_PTRACE, unlike
 * dereferencing /proc/<pid>/exe.
 */
static int pid_is_kernel_thread(long pid)
{
	char path[64];
	FILE *f;
	int c;

	snprintf(path, sizeof(path), "/proc/%ld/cmdline", pid);
	f = fopen(path, "r");
	if (!f)
		return -1;
	c = fgetc(f);
	fclose(f);
	if (c == EOF)
		return 1; /* empty -> kernel thread */
	return 0;
}

/*
 * Return 1 if /proc/<pid>/cgroup mentions a transient cpuset scope
 * named "proc_cpuset_*.scope" (i.e. a scope previously created by any
 * instance of this daemon, including an earlier run whose in-memory
 * attached set is gone). Returns 0 otherwise, or -1 on error.
 */
static int pid_in_proc_cpuset_scope(long pid)
{
	char path[64];
	char line[512];
	FILE *f;
	int found = 0;

	snprintf(path, sizeof(path), "/proc/%ld/cgroup", pid);
	f = fopen(path, "r");
	if (!f)
		return -1;
	while (fgets(line, sizeof(line), f)) {
		if (strstr(line, "proc_cpuset_") && strstr(line, ".scope")) {
			found = 1;
			break;
		}
	}
	fclose(f);
	return found;
}

/*
 * Walk /proc and log every PID that does NOT currently have a transient
 * cpuset scope started by this context (i.e. processes not matched by any
 * <Process> entry in process_cpuset.xml). If process_cpuset is disabled
 * or not yet initialized, every running PID is reported as unbound.
 *
 * @user_only: if non-zero, skip kernel threads (empty /proc/<pid>/cmdline)
 *             and report only userspace PIDs.
 */
void lpmd_process_cpuset_print_unbound(int user_only)
{
	DIR *d;
	struct dirent *de;
	int total = 0, unbound = 0, kthreads_skipped = 0;

	d = opendir("/proc");
	if (!d) {
		lpmd_log_warn("process_cpuset: opendir(/proc) failed: %s\n",
			      strerror(errno));
		return;
	}

	if (!g_pc_ctx)
		lpmd_log_msg(
			"process_cpuset: not active; listing all %sPIDs as unbound\n",
			user_only ? "user " : "");
	else
		lpmd_log_msg(
			"process_cpuset: %sPIDs with no transient cpuset scope\n",
			user_only ? "user " : "");

	while ((de = readdir(d)) != NULL) {
		char *end;
		long pid;
		char path[64];
		char comm[64];
		const char *cls = NULL;
		char cpus[128] = { 0 };
		FILE *f;
		size_t n;
		int is_k;
		int is_unclassified = 0;

		pid = strtol(de->d_name, &end, 10);
		if (*end != '\0' || pid <= 0)
			continue;

		total++;
		is_k = pid_is_kernel_thread(pid);
		if (user_only && is_k != 0) {
			if (is_k == 1)
				kthreads_skipped++;
			continue;
		}

		snprintf(path, sizeof(path), "/proc/%ld/comm", pid);
		f = fopen(path, "r");
		if (!f)
			continue;
		if (!fgets(comm, sizeof(comm), f)) {
			fclose(f);
			continue;
		}
		fclose(f);
		n = strlen(comm);
		if (n && comm[n - 1] == '\n')
			comm[n - 1] = '\0';

		if (g_pc_ctx &&
		    process_cpuset_classify_name(g_pc_ctx, comm, &cls, cpus,
						 sizeof(cpus)) >= 0 &&
		    cls && !strcasecmp(cls, "Unclassified"))
			is_unclassified = 1;

		if (!is_unclassified) {
			if (g_pc_ctx &&
			    process_cpuset_is_attached(g_pc_ctx, (pid_t)pid))
				continue;
			/* Also skip PIDs already inside a proc_cpuset_*.scope created by
         * a prior daemon run; those are bound even though this process's
         * attached set doesn't track them. */
			if (pid_in_proc_cpuset_scope(pid) == 1)
				continue;
		}

		lpmd_log_msg("  pid=%ld %s comm=%s%s\n", pid,
			     is_k == 1 ? "[k]" : "[u]", comm,
			     is_unclassified ? " class=Unclassified" : "");

		/* List all threads in this process */
		if (is_k != 1) {  /* Only list threads for user processes */
			char task_path[64];
			DIR *task_dir;
			struct dirent *entry;

			snprintf(task_path, sizeof(task_path), "/proc/%ld/task", pid);
			task_dir = opendir(task_path);
			if (task_dir) {
				while ((entry = readdir(task_dir)) != NULL) {
					pid_t tid;
					char tid_comm[64] = { 0 };
					char tid_path[64];
					FILE *tid_f;
					size_t tid_len;

					if (entry->d_type != DT_DIR)
						continue;
					if (!strcmp(entry->d_name, ".") ||
					    !strcmp(entry->d_name, ".."))
						continue;
					tid = (pid_t)atoi(entry->d_name);
					if (tid <= 0 || tid == (pid_t)pid)
						continue;

					/* Read thread name from /proc/<pid>/task/<tid>/comm */
					snprintf(tid_path, sizeof(tid_path),
						 "/proc/%ld/task/%d/comm", pid, (int)tid);
					tid_f = fopen(tid_path, "r");
					if (tid_f) {
						if (fgets(tid_comm, sizeof(tid_comm), tid_f)) {
							tid_len = strlen(tid_comm);
							if (tid_len && tid_comm[tid_len - 1] == '\n')
								tid_comm[tid_len - 1] = '\0';
						}
						fclose(tid_f);
					} else {
						snprintf(tid_comm, sizeof(tid_comm), "<dead>");
					}

					lpmd_log_msg("\t\tTID=%d comm=%s%s\n", (int)tid,
						     tid_comm,
						     is_unclassified ? " class=Unclassified" : "");
				}
				closedir(task_dir);
			}
		}

		unbound++;
	}
	closedir(d);

	if (user_only)
		lpmd_log_msg(
			"process_cpuset: %d/%d user PIDs unbound (%d kernel threads skipped)\n",
			unbound, total, kthreads_skipped);
	else
		lpmd_log_msg("process_cpuset: %d/%d PIDs unbound\n", unbound,
			     total);
}

/*
 * Bound-list verification (introspection only; never applies anything).
 *
 * The configured CPU list is what our XML asked for; it is not what the
 * task necessarily runs on. The kernel gives a task
 *
 *	effective = requested & cpuset-of-its-cgroup
 *
 * and the cgroup wins outright when the intersection is empty (cgroup v2
 * refuses to leave a cgroup with an empty effective set and falls back to
 * the parent's). So confirming that our settings took effect means
 * comparing three masks, not one: what we asked for, the ceiling imposed
 * by whichever ancestor cgroup actually carries a cpuset, and what
 * sched_getaffinity() reports.
 */
#define DBG_MAX_CPUS 1024

/* Render @set as a compact cpuset-style list ("0-3,5,8"). */
static void dbg_mask_to_list(const cpu_set_t *set, size_t setsize, char *buf,
			     size_t cap)
{
	size_t off = 0;
	int i = 0;

	buf[0] = '\0';
	while (i < DBG_MAX_CPUS && off + 1 < cap) {
		int first, last, w;

		if (!CPU_ISSET_S(i, setsize, set)) {
			i++;
			continue;
		}
		first = last = i;
		while (last + 1 < DBG_MAX_CPUS &&
		       CPU_ISSET_S(last + 1, setsize, set))
			last++;
		if (first == last)
			w = snprintf(buf + off, cap - off, "%s%d",
				     off ? "," : "", first);
		else
			w = snprintf(buf + off, cap - off, "%s%d-%d",
				     off ? "," : "", first, last);
		if (w < 0 || (size_t)w >= cap - off)
			break;
		off += w;
		i = last + 1;
	}
	if (!off)
		snprintf(buf, cap, "-");
}

/* Parse a cpuset-style list ("4-7", "0,2-3") into @set. Returns 0 on
 * success, -1 if @list is empty or malformed. */
static int dbg_list_to_mask(const char *list, cpu_set_t *set, size_t setsize)
{
	const char *p = list;

	CPU_ZERO_S(setsize, set);
	if (!list || !*list || !strcmp(list, "-"))
		return -1;

	while (*p) {
		char *end;
		long a, b;

		while (*p == ',' || *p == ' ')
			p++;
		if (!*p)
			break;
		a = strtol(p, &end, 10);
		if (end == p)
			return -1;
		p = end;
		b = a;
		if (*p == '-') {
			p++;
			b = strtol(p, &end, 10);
			if (end == p)
				return -1;
			p = end;
		}
		if (a < 0 || b < a || b >= DBG_MAX_CPUS)
			return -1;
		for (; a <= b; a++)
			CPU_SET_S((int)a, setsize, set);
	}
	return 0;
}

/* Rewrite @buf in place as one merged list, so "0-1,2-9,10-13" reads
 * "0-13". Left as is if it does not parse. */
static void dbg_list_normalize(char *buf, size_t cap)
{
	size_t setsize = CPU_ALLOC_SIZE(DBG_MAX_CPUS);
	cpu_set_t *set = CPU_ALLOC(DBG_MAX_CPUS);

	if (!set)
		return;
	if (dbg_list_to_mask(buf, set, setsize) == 0)
		dbg_mask_to_list(set, setsize, buf, cap);
	CPU_FREE(set);
}

/* Copy the cgroup v2 path of @pid (third field of the "0::" line). */
static int dbg_pid_cgroup(pid_t pid, char *buf, size_t cap)
{
	char path[64];
	char line[512];
	FILE *f;

	snprintf(path, sizeof(path), "/proc/%d/cgroup", (int)pid);
	f = fopen(path, "r");
	if (!f)
		return -1;

	buf[0] = '\0';
	while (fgets(line, sizeof(line), f)) {
		size_t len;

		if (strncmp(line, "0::", 3))
			continue;
		len = strlen(line);
		if (len && line[len - 1] == '\n')
			line[len - 1] = '\0';
		snprintf(buf, cap, "%s", line + 3);
		break;
	}
	fclose(f);
	return buf[0] ? 0 : -1;
}

/*
 * Find the cpuset ceiling that actually applies to @pid: walk from its
 * own cgroup towards the root and return the first ancestor that has a
 * readable, non-empty cpuset.cpus.effective. The walk is required, not
 * cosmetic -- cpuset is not delegated into user@<uid>.service, so a
 * desktop app's own cgroup and several ancestors have no cpuset files at
 * all. @from receives the cgroup the ceiling came from.
 */
static int dbg_cgroup_ceiling(pid_t pid, cpu_set_t *set, size_t setsize,
			      char *from, size_t from_cap)
{
	char cg[512];
	char path[640];
	char val[256];

	if (dbg_pid_cgroup(pid, cg, sizeof(cg)) < 0)
		return -1;

	for (;;) {
		char *slash;
		FILE *f;

		snprintf(path, sizeof(path),
			 "/sys/fs/cgroup%s/cpuset.cpus.effective",
			 strcmp(cg, "/") ? cg : "");
		f = fopen(path, "r");
		if (f) {
			val[0] = '\0';
			if (fgets(val, sizeof(val), f)) {
				size_t len = strlen(val);

				if (len && val[len - 1] == '\n')
					val[len - 1] = '\0';
			}
			fclose(f);
			if (dbg_list_to_mask(val, set, setsize) == 0) {
				snprintf(from, from_cap, "%s", cg);
				return 0;
			}
		}
		if (!strcmp(cg, "/"))
			return -1;
		slash = strrchr(cg, '/');
		if (!slash)
			return -1;
		if (slash == cg)
			cg[1] = '\0'; /* "/foo" -> "/" */
		else
			*slash = '\0';
	}
}

/* Classify @actual against @expect. */
static const char *dbg_verdict(const cpu_set_t *actual, const cpu_set_t *expect,
			       size_t setsize)
{
	int only_actual = 0, only_expect = 0;
	int i;

	for (i = 0; i < DBG_MAX_CPUS; i++) {
		int a = CPU_ISSET_S(i, setsize, actual);
		int e = CPU_ISSET_S(i, setsize, expect);

		if (a && !e)
			only_actual = 1;
		else if (e && !a)
			only_expect = 1;
	}
	if (!only_actual && !only_expect)
		return "MATCH";
	if (!only_actual)
		return "NARROWER"; /* someone else restricted it further */
	if (!only_expect)
		return "WIDER"; /* our mask is not in effect */
	return "DIVERGED";
}

/*
 * Build the verification line for @pid against the configured CPU list
 * @want_list. Reports:
 *
 *	want	 the list our configuration resolved to
 *	ceiling	 the cpuset of the nearest ancestor cgroup that has one,
 *		 annotated with which cgroup that was
 *	expect	 want & ceiling, or the ceiling alone when they are
 *		 disjoint (the kernel's own fallback)
 *	actual	 what sched_getaffinity() reports right now
 *	verdict	 MATCH / NARROWER / WIDER / DIVERGED
 *
 * "clamped" is appended when want is not a subset of the ceiling, i.e.
 * the cgroup, not our configuration, is deciding the outcome.
 */
static void dbg_bound_check_str(pid_t pid, const char *want_list, char *out,
				size_t cap)
{
	size_t setsize = CPU_ALLOC_SIZE(DBG_MAX_CPUS);
	cpu_set_t *want = CPU_ALLOC(DBG_MAX_CPUS);
	cpu_set_t *ceiling = CPU_ALLOC(DBG_MAX_CPUS);
	cpu_set_t *expect = CPU_ALLOC(DBG_MAX_CPUS);
	cpu_set_t *actual = CPU_ALLOC(DBG_MAX_CPUS);
	char ceiling_buf[256] = { 0 };
	char ceiling_from[512] = { 0 };
	char expect_buf[256] = { 0 };
	char actual_buf[256] = { 0 };
	int have_want, have_ceiling, clamped = 0;
	int i;

	out[0] = '\0';
	if (!want || !ceiling || !expect || !actual)
		goto done;

	have_want = dbg_list_to_mask(want_list, want, setsize) == 0;
	have_ceiling = dbg_cgroup_ceiling(pid, ceiling, setsize, ceiling_from,
					  sizeof(ceiling_from)) == 0;

	if (sched_getaffinity(pid, setsize, actual) != 0) {
		snprintf(out, cap, "want=[%s] actual=[?] verdict=GONE",
			 want_list);
		goto done;
	}
	dbg_mask_to_list(actual, setsize, actual_buf, sizeof(actual_buf));

	if (!have_ceiling) {
		snprintf(ceiling_buf, sizeof(ceiling_buf), "?");
		snprintf(ceiling_from, sizeof(ceiling_from), "?");
	} else {
		dbg_mask_to_list(ceiling, setsize, ceiling_buf,
				 sizeof(ceiling_buf));
	}

	if (!have_want) {
		snprintf(out, cap,
			 "want=[-] ceiling=[%s]@%s actual=[%s] verdict=NO-CONFIG",
			 ceiling_buf, ceiling_from, actual_buf);
		goto done;
	}

	/* expect = want & ceiling; the ceiling alone if disjoint. */
	CPU_ZERO_S(setsize, expect);
	if (have_ceiling) {
		for (i = 0; i < DBG_MAX_CPUS; i++) {
			if (CPU_ISSET_S(i, setsize, want) &&
			    CPU_ISSET_S(i, setsize, ceiling))
				CPU_SET_S(i, setsize, expect);
			else if (CPU_ISSET_S(i, setsize, want))
				clamped = 1;
		}
		if (!CPU_COUNT_S(setsize, expect))
			memcpy(expect, ceiling, setsize);
	} else {
		memcpy(expect, want, setsize);
	}
	dbg_mask_to_list(expect, setsize, expect_buf, sizeof(expect_buf));

	snprintf(out, cap,
		 "want=[%s] ceiling=[%s]@%s expect=[%s] actual=[%s] verdict=%s%s",
		 want_list, ceiling_buf, ceiling_from, expect_buf, actual_buf,
		 dbg_verdict(actual, expect, setsize), clamped ? " clamped" : "");

done:
	if (want)
		CPU_FREE(want);
	if (ceiling)
		CPU_FREE(ceiling);
	if (expect)
		CPU_FREE(expect);
	if (actual)
		CPU_FREE(actual);
}

/*
 * Log every PID this context has bound with sched_setaffinity(), i.e.
 * matched by a <Process> entry in process_cpuset.xml or classified by
 * its slice. Unclassified PIDs are counted but not listed. No-op (with
 * a notice) if process_cpuset is not active.
 */
void lpmd_process_cpuset_print_bound(void)
{
	size_t n, i;
	size_t listed = 0, unclassified = 0;
	char p_cpus[256] = { 0 };
	char e_cpus[256] = { 0 };
	char l_cpus[256] = { 0 };

	if (!g_pc_ctx) {
		lpmd_log_msg("process_cpuset: not active; no bound PIDs\n");
		return;
	}

	process_cpuset_groups_get(g_pc_ctx, p_cpus, sizeof(p_cpus), e_cpus,
				  sizeof(e_cpus), l_cpus, sizeof(l_cpus));

	n = process_cpuset_attached_count(g_pc_ctx);
	lpmd_log_msg(
		"process_cpuset: %zu PIDs bound by sched_setaffinity, in place (no cgroup change; including Unclassified)\n",
		n);
	lpmd_log_msg("  groups: Pcores=[%s] Ecores=[%s] LPEcores=[%s]\n",
		     p_cpus[0] ? p_cpus : "-", e_cpus[0] ? e_cpus : "-",
		     l_cpus[0] ? l_cpus : "-");

	for (i = 0; i < n; i++) {
		pid_t pid = 0;
		char path[64];
		char comm[64] = { 0 };
		const char *cls = "?";
		int use_p = 0, use_e = 0, use_l = 0;
		char groups_buf[64];
		char cpus_buf[256];
		char check_buf[1024];
		size_t off;
		FILE *f;
		size_t len;
		DIR *task_dir;
		struct dirent *entry;

		if (process_cpuset_attached_get_ex(g_pc_ctx, i, &pid, &cls, &use_p,
						   &use_e, &use_l) < 0)
			continue;
		if (cls && !strcasecmp(cls, "Unclassified")) {
			unclassified++;
			continue;
		}

		snprintf(path, sizeof(path), "/proc/%d/comm", (int)pid);
		f = fopen(path, "r");
		if (f) {
			if (fgets(comm, sizeof(comm), f)) {
				len = strlen(comm);
				if (len && comm[len - 1] == '\n')
					comm[len - 1] = '\0';
			}
			fclose(f);
		} else {
			snprintf(comm, sizeof(comm), "<dead>");
		}

		groups_buf[0] = '\0';
		off = 0;
		if (use_p)
			off += snprintf(groups_buf + off,
					sizeof(groups_buf) - off, "Pcores");
		if (use_e)
			off += snprintf(groups_buf + off,
					sizeof(groups_buf) - off, "%sEcores",
					off ? "+" : "");
		if (use_l)
			off += snprintf(groups_buf + off,
					sizeof(groups_buf) - off, "%sLPEcores",
					off ? "+" : "");
		if (!off)
			snprintf(groups_buf, sizeof(groups_buf), "none");

		cpus_buf[0] = '\0';
		off = 0;
		if (use_p && p_cpus[0])
			off += snprintf(cpus_buf + off, sizeof(cpus_buf) - off,
					"%s", p_cpus);
		if (use_e && e_cpus[0])
			off += snprintf(cpus_buf + off, sizeof(cpus_buf) - off,
					"%s%s", off ? "," : "", e_cpus);
		if (use_l && l_cpus[0])
			off += snprintf(cpus_buf + off, sizeof(cpus_buf) - off,
					"%s%s", off ? "," : "", l_cpus);
		if (!off)
			snprintf(cpus_buf, sizeof(cpus_buf), "-");
		else
			dbg_list_normalize(cpus_buf, sizeof(cpus_buf));

		/* Print process line. "via" is not a variable: every PID is
		 * bound the same way, so there is nothing else it could say.
		 * "by" is: the class came either from a <Process> entry or from
		 * the task's slice, and which one it was is not otherwise
		 * visible. */
		lpmd_log_msg(
			"  PID=%d comm=%s class=%s groups=%s cpus=[%s] via=sched_setaffinity by=%s\n",
			(int)pid, comm, cls, groups_buf, cpus_buf,
			process_cpuset_attached_from_intent(g_pc_ctx, pid) ?
				"slice-intent" : "process-entry");

		/* Then what the kernel actually has, and whether that
		 * agrees with what we configured. */
		dbg_bound_check_str(pid, cpus_buf, check_buf,
				    sizeof(check_buf));
		lpmd_log_msg("      %s\n", check_buf);

		/* And whether slice.xml already covers this PID. When it
		 * does with enforceable=yes, the cgroup is doing the work
		 * and the per-task path here should not be touching it at
		 * all -- seeing both is the signal that policy is applied
		 * twice. Where it cannot enforce, the fallback says whether
		 * the entry's class is used at all: with fallback=none it is
		 * only a declaration, and the class came from elsewhere. */
		{
			char slice_unit[128] = { 0 };
			char slice_cls[64] = { 0 };
			int enforceable = 0;
			int fallback_affinity = 0;
			int cov;

			cov = lpmd_slice_cpuset_pid_coverage(
				pid, slice_unit, sizeof(slice_unit), slice_cls,
				sizeof(slice_cls), &enforceable,
				&fallback_affinity);
			if (cov == 1 && enforceable)
				lpmd_log_msg(
					"      slice=%s class=%s enforceable=yes (per-task handling should be skipped)\n",
					slice_unit, slice_cls);
			else if (cov == 1)
				lpmd_log_msg(
					"      slice=%s class=%s enforceable=no fallback=%s\n",
					slice_unit, slice_cls,
					fallback_affinity ?
						"affinity" :
						"none (class not applied)");
			else if (cov == 0)
				lpmd_log_msg("      slice=none\n");
		}

		/* List all threads in this process */
		snprintf(path, sizeof(path), "/proc/%d/task", (int)pid);
		task_dir = opendir(path);
		if (task_dir) {
			while ((entry = readdir(task_dir)) != NULL) {
				pid_t tid;
				char tid_comm[64] = { 0 };
				char tid_path[64];
				char tid_groups_buf[64];
				char tid_check[1024];
				FILE *tid_f;
				size_t tid_len, tid_off;

				if (entry->d_type != DT_DIR)
					continue;
				if (!strcmp(entry->d_name, ".") ||
				    !strcmp(entry->d_name, ".."))
					continue;
				tid = (pid_t)atoi(entry->d_name);
				if (tid <= 0 || tid == pid)
					continue;

				/* Read thread name from /proc/<pid>/task/<tid>/comm */
				snprintf(tid_path, sizeof(tid_path),
					 "/proc/%d/task/%d/comm", (int)pid, (int)tid);
				tid_f = fopen(tid_path, "r");
				if (tid_f) {
					if (fgets(tid_comm, sizeof(tid_comm), tid_f)) {
						tid_len = strlen(tid_comm);
						if (tid_len && tid_comm[tid_len - 1] == '\n')
							tid_comm[tid_len - 1] = '\0';
					}
					fclose(tid_f);
				} else {
					snprintf(tid_comm, sizeof(tid_comm), "<dead>");
				}

				/* Threads share the same core groups as their parent process */
				tid_groups_buf[0] = '\0';
				tid_off = 0;
				if (use_p)
					tid_off += snprintf(tid_groups_buf + tid_off,
							    sizeof(tid_groups_buf) - tid_off, "Pcores");
				if (use_e)
					tid_off += snprintf(tid_groups_buf + tid_off,
							    sizeof(tid_groups_buf) - tid_off, "%sEcores",
							    tid_off ? "+" : "");
				if (use_l)
					tid_off += snprintf(tid_groups_buf + tid_off,
							    sizeof(tid_groups_buf) - tid_off, "%sLPEcores",
							    tid_off ? "+" : "");
				if (!tid_off)
					snprintf(tid_groups_buf, sizeof(tid_groups_buf), "none");

				/* Per-thread, deliberately: /proc/<pid>/status
				 * and a leader-only sched_getaffinity() report
				 * the main thread alone, so a mask set on one
				 * worker thread is invisible there. */
				dbg_bound_check_str(tid, cpus_buf, tid_check,
						    sizeof(tid_check));
				lpmd_log_msg(
					"\t\tTID=%d comm=%s class=%s groups=%s %s\n",
					(int)tid, tid_comm, cls, tid_groups_buf,
					tid_check);
			}
			closedir(task_dir);
		}

		listed++;
	}

	lpmd_log_msg("process_cpuset: listed %zu bound PIDs (%zu Unclassified not listed)\n",
		     listed, unclassified);
}

/*
 * Look up @name in the merged process_cpuset config (system + user XML)
 * and fill @result with a human-readable classification summary:
 *
 *   "process:<NAME>, classification:<CLS>, cpuaffinity:<CPUS>"
 *
 * The name is silently truncated to 15 chars to mirror the
 * /proc/<pid>/comm kernel limit; the search is case-insensitive.
 *
 * @result     : output buffer.
 * @result_cap : capacity of @result including the NUL terminator.
 *
 * Returns 0 on success, -1 if process_cpuset is not active or @name
 * was not found in the config (in that case @result is set to an
 * informative "not found" string).
 */
int lpmd_process_cpuset_classify(const char *name, char *result,
				 size_t result_cap)
{
	char trunc[16]; /* /proc/comm limit: 15 chars + NUL */
	const char *cls = NULL;
	struct lpmd_config_t *config = get_lpmd_config();
	char cpus[512] = { 0 };
	char conf_sys[MAX_FILE_NAME_PATH];
	char conf_user[MAX_FILE_NAME_PATH];
	process_cpuset_t *lookup_ctx;
	int rc;

	if (!result || !result_cap)
		return -1;
	result[0] = '\0';

	if (!name || !*name) {
		lpmd_log_warn("process_cpuset: classify: missing name\n");
		snprintf(result, result_cap,
			 "process:?, classification:not found, cpuaffinity:-");
		return -1;
	}

	/* Truncate to /proc/<pid>/comm's 15-char kernel limit. */
	snprintf(trunc, sizeof(trunc), "%s", name);

	/*
	 * Always classify from XML config, not from currently attached/running
	 * processes: use the configured policy files under TDCONFDIR, built
	 * through the same resolver constructor the runtime path uses so this
	 * reports the mask the daemon would actually apply.
	 */
	snprintf(conf_sys, sizeof(conf_sys), "%s/%s", TDCONFDIR,
		 PROCESS_CPUSET_CONFIG_FILE);
	snprintf(conf_user, sizeof(conf_user), "%s/%s", TDCONFDIR,
		 PROCESS_CPUSET_USER_CONFIG_FILE);

	lookup_ctx = lpmd_class_resolver_new(config, conf_sys, conf_user, NULL);
	if (!lookup_ctx) {
		snprintf(result, result_cap,
			 "process:%s, classification:not found, cpuaffinity:-",
			 trunc);
		return -1;
	}

	rc = process_cpuset_classify_name(lookup_ctx, trunc, &cls, cpus,
					  sizeof(cpus));
	process_cpuset_free(lookup_ctx);

	if (rc < 0) {
		lpmd_log_info("process_cpuset: classify: '%s' not found\n", trunc);
		snprintf(result, result_cap,
			 "process:%s, classification:not found, cpuaffinity:-",
			 trunc);
		return -1;
	}

	snprintf(result, result_cap,
		 "process:%s, classification:%s, cpuaffinity:%s", trunc,
		 cls ? cls : "unknown", cpus[0] ? cpus : "-");
	return 0;
}

/*
 * GET-PID-CLASSIFICATION: describe a running process, as
 * process_cpuset_describe_pid() does, from the daemon's live state rather
 * than from the config files alone. Returns 0, or -1 with an explanation
 * in @result.
 */
int lpmd_process_cpuset_describe_pid(pid_t pid, char *result, size_t result_cap)
{
	size_t len;
	int rc;

	if (!result || !result_cap)
		return -1;
	if (!g_pc_ctx) {
		snprintf(result, result_cap,
			 "pid:%d: per-process placement is not active (<UseProcessCPUSet> is 0)",
			 (int)pid);
		return -1;
	}
	rc = process_cpuset_describe_pid(g_pc_ctx, pid, result, result_cap);
	if (rc == -ESRCH) {
		snprintf(result, result_cap, "pid:%d: no such process", (int)pid);
		return -1;
	}
	if (rc < 0) {
		snprintf(result, result_cap, "pid:%d: invalid", (int)pid);
		return -1;
	}
	len = strlen(result);
	if (get_lpmd_state() == LPMD_OFF && len < result_cap)
		snprintf(result + len, result_cap - len,
			 "  lpmd is OFF: it binds nothing in this mode\n");
	return 0;
}
