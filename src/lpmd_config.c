// SPDX-License-Identifier: GPL-2.0-or-later
/* Copyright (C) 2026 Intel Corporation */

#include "lpmd.h"
#include <ctype.h>
#include <libxml/parser.h>
#include <libxml/tree.h>

#define CONFIG_FILE_NAME "intel_lpmd_config.xml"

static int validate_slider_value(int value, const char *param_name, int state_id,
				 int min_val, int max_val)
{
	/* -1 is a special value meaning "ignore/disable" */
	if (value == -1)
		return LPMD_SUCCESS;  /* Valid */

	if (value < min_val || value > max_val) {
		if (state_id >= 0) {
			/* State-level parameter */
			lpmd_log_error("Invalid %s value: %d in state ID %d. "
					"Valid range: %d-%d or %d to disable\n",
					param_name, value, state_id,
					min_val, max_val, -1);
		} else {
			/* Global/default parameter */
			lpmd_log_error("Invalid %s (global default) value: %d. "
					"Valid range: %d-%d or %d to disable\n",
					param_name, value,
					min_val, max_val, -1);
		}
		return LPMD_ERROR;  /* Invalid */
	}

	return LPMD_SUCCESS;  /* Valid */
}

/*
 * Helper function to parse and validate slider parameters.
 * Handles both parsing (with error checking) and range validation in one call.
 * Returns 0 on success, LPMD_ERROR on failure (fail-fast approach).
 */
static int read_slider_and_validate(int *dest_ptr, const char *src_value,
				    const char *param_name, int state_id,
				    enum slider_param_type type)
{
	char *endptr;
	int value;

	errno = 0;
	value = strtol(src_value, &endptr, 10);

	/* Check for parsing errors */
	if (errno == ERANGE || endptr == src_value) {
		if (state_id >= 0)
			lpmd_log_error("Failed to parse %s value: '%s' is not a valid integer in state ID %d\n",
				param_name, src_value, state_id);
		else
			lpmd_log_error("Failed to parse %s value: '%s' is not a valid integer\n",
				param_name, src_value);
		return LPMD_ERROR;
	}

	/* Validate the parsed value based on type */
	switch (type) {
	case SLIDER_TYPE_OFFSET:
		if (validate_slider_value(value, param_name, state_id,
					  SLIDER_OFFSET_MIN, SLIDER_OFFSET_MAX) != LPMD_SUCCESS)
			return LPMD_ERROR;
		break;
	case SLIDER_TYPE_BALANCE:
		if (validate_slider_value(value, param_name, state_id,
					  SLIDER_BALANCE_MIN, SLIDER_BALANCE_MAX) != LPMD_SUCCESS)
			return LPMD_ERROR;
		break;
	default:
		lpmd_log_error("Unexpected slider type value: %d\n", type);
		return LPMD_ERROR;
	}

	/* Success - update the destination pointer */
	*dest_ptr = value;
	return LPMD_SUCCESS;
}

static int parse_perf_scope_mask(const char *scope_str, unsigned int *scope_mask,
				 int state_id, const char *param_name)
{
	char token[64];
	const char *p;
	unsigned int mask = 0;

	if (!scope_str || !scope_mask)
		return LPMD_ERROR;

	p = scope_str;
	while (*p) {
		size_t len = 0;

		while (*p && (isspace((unsigned char)*p) || *p == ',' || *p == '|'))
			p++;
		if (!*p)
			break;

		while (p[len] && p[len] != ',' && p[len] != '|' &&
		       !isspace((unsigned char)p[len])) {
			if (len + 1 < sizeof(token))
				token[len] = p[len];
			len++;
		}

		if (len >= sizeof(token))
			len = sizeof(token) - 1;
		token[len] = '\0';

		if (!strcasecmp(token, "P-cores") || !strcasecmp(token, "P-core") ||
		    !strcasecmp(token, "Pcores") || !strcasecmp(token, "Pcore") ||
		    !strcasecmp(token, "P") || !strcasecmp(token, "ActivePcores"))
			mask |= LPMD_PERF_SCOPE_P;
		else if (!strcasecmp(token, "E-cores") || !strcasecmp(token, "E-core") ||
			 !strcasecmp(token, "Ecores") || !strcasecmp(token, "Ecore") ||
			 !strcasecmp(token, "E") || !strcasecmp(token, "ActiveEcores"))
			mask |= LPMD_PERF_SCOPE_E;
		else if (!strcasecmp(token, "L-cores") || !strcasecmp(token, "L-core") ||
			 !strcasecmp(token, "LP-E-cores") || !strcasecmp(token, "LP-E-core") ||
			 !strcasecmp(token, "Lcores") || !strcasecmp(token, "Lcore") ||
			 !strcasecmp(token, "L") || !strcasecmp(token, "ActiveLcores"))
			mask |= LPMD_PERF_SCOPE_L;
		else {
			lpmd_log_error("Invalid %s core scope token '%s' in state ID %d\n",
				       param_name ? param_name : "PerfPct", token, state_id);
			return LPMD_ERROR;
		}

		p += len;
	}

	if (!(mask & LPMD_PERF_SCOPE_ALL)) {
		lpmd_log_error("Invalid %s core scope '%s' in state ID %d\n",
		       param_name ? param_name : "PerfPct", scope_str, state_id);
		return LPMD_ERROR;
	}

	*scope_mask = mask;
	return LPMD_SUCCESS;
}

static int read_perf_pct_and_validate(int *dest_ptr, unsigned int *scope_ptr,
				      const char *src_value, int state_id,
				      const char *param_name,
				      int *is_scoped_out)
{
	char value_part[64];
	char scope_part[64];
	char *endptr;
	const char *colon;
	int value;

	if (!dest_ptr || !scope_ptr || !src_value)
		return LPMD_ERROR;

	*scope_ptr = LPMD_PERF_SCOPE_GLOBAL;
	if (is_scoped_out)
		*is_scoped_out = 0;
	colon = strchr(src_value, ':');
	if (colon) {
		size_t scope_len = (size_t)(colon - src_value);
		const char *vstart = colon + 1;

		while (*vstart && isspace((unsigned char)*vstart))
			vstart++;

		if (!scope_len || !*vstart) {
			lpmd_log_error("Failed to parse %s value: '%s' in state ID %d\n",
			       param_name, src_value, state_id);
			return LPMD_ERROR;
		}

		if (scope_len >= sizeof(scope_part))
			scope_len = sizeof(scope_part) - 1;
		memcpy(scope_part, src_value, scope_len);
		scope_part[scope_len] = '\0';

		snprintf(value_part, sizeof(value_part), "%s", vstart);
		if (parse_perf_scope_mask(scope_part, scope_ptr, state_id,
					  param_name) != LPMD_SUCCESS)
			return LPMD_ERROR;
		if (is_scoped_out)
			*is_scoped_out = 1;
	} else {
		snprintf(value_part, sizeof(value_part), "%s", src_value);
	}

	errno = 0;
	value = strtol(value_part, &endptr, 10);

	if (errno == ERANGE || endptr == value_part) {
		lpmd_log_error("Failed to parse %s value: '%s' is not a valid integer in state ID %d\n",
		       param_name, src_value, state_id);
		return LPMD_ERROR;
	}
	while (*endptr && isspace((unsigned char)*endptr))
		endptr++;
	if (*endptr != '\0') {
		lpmd_log_error("Failed to parse %s value: '%s' has trailing characters in state ID %d\n",
		       param_name, src_value, state_id);
		return LPMD_ERROR;
	}

	/* -1 ignore, -2 restore, or explicit percentage in [0, 100] */
	if (value == SETTING_IGNORE || value == SETTING_RESTORE || (value >= 0 && value <= 100)) {
		*dest_ptr = value;
		return LPMD_SUCCESS;
	}

	lpmd_log_error("Invalid %s value: %d in state ID %d. Valid values: 0-100, -1(ignore), -2(restore)\n",
	       param_name, value, state_id);
	return LPMD_ERROR;
}

static int read_min_perf_pct_and_validate(int *dest_ptr, unsigned int *scope_ptr,
				  const char *src_value, int state_id)
{
	return read_perf_pct_and_validate(dest_ptr, scope_ptr, src_value, state_id,
				      "MinPerfPct", NULL);
}

static int read_max_perf_pct_and_validate(int *dest_ptr, unsigned int *scope_ptr,
				  const char *src_value, int state_id,
				  int *is_scoped_out)
{
	return read_perf_pct_and_validate(dest_ptr, scope_ptr, src_value, state_id,
				      "MaxPerfPct", is_scoped_out);
}

static int read_uclamp_and_validate(int *dest_ptr, const char *src_value,
				    const char *param_name,
				    int state_id)
{
	char *endptr;
	int value;

	errno = 0;
	value = strtol(src_value, &endptr, 10);

	if (errno == ERANGE || endptr == src_value) {
		if (state_id >= 0)
			lpmd_log_error("Failed to parse %s value: '%s' is not a valid integer in state ID %d\n",
				       param_name, src_value, state_id);
		else
			lpmd_log_error("Failed to parse %s value: '%s' is not a valid integer\n",
				       param_name, src_value);
		return LPMD_ERROR;
	}

	/* -1 disable, or explicit clamp in [0, 1024] */
	if (value == LPMD_UCLAMP_DISABLE ||
	    (value >= LPMD_UCLAMP_MIN && value <= LPMD_UCLAMP_MAX)) {
		*dest_ptr = value;
		return LPMD_SUCCESS;
	}

	if (state_id >= 0)
		lpmd_log_error("Invalid %s value: %d in state ID %d. Valid values: 0-1024, -1(disable)\n",
			       param_name, value, state_id);
	else
		lpmd_log_error("Invalid %s value: %d. Valid values: 0-1024, -1(disable)\n",
			       param_name, value);

	return LPMD_ERROR;
}

static void save_string_or_zero(char *tmp_value, char *dst_string, int dest_size)
{
	if (!strncmp(tmp_value, "-1", strlen("-1")))
		dst_string[0] = '\0';
	else
		copy_user_string(tmp_value, dst_string, dest_size);
}

static int is_xml_true_value(const char *value)
{
	if (!value)
		return 0;

	return !strcasecmp(value, "1") || !strcasecmp(value, "true") ||
	       !strcasecmp(value, "yes") || !strcasecmp(value, "on");
}

static enum wlt_long_term_class_t parse_wlt_long_term_class(const char *value)
{
	char class_name[32];
	const char *start;
	size_t len;

	if (!value)
		return WLT_LONG_TERM_INVALID;

	start = value;
	while (*start && isspace((unsigned char)*start))
		start++;

	len = strlen(start);
	while (len && isspace((unsigned char)start[len - 1]))
		len--;

	if (!len || len >= sizeof(class_name))
		return WLT_LONG_TERM_INVALID;

	memcpy(class_name, start, len);
	class_name[len] = '\0';

	if (!strcasecmp(class_name, "any"))
		return WLT_LONG_TERM_ANY;
	if (!strcasecmp(class_name, "performance"))
		return WLT_LONG_TERM_PERFORMANCE;
	if (!strcasecmp(class_name, "power"))
		return WLT_LONG_TERM_POWER;

	return WLT_LONG_TERM_INVALID;
}

static void lpmd_parse_state(xmlDoc *doc, xmlNode *a_node, struct lpmd_config_t *config, int idx)
{
	struct lpmd_config_state_t *state = &config->config_states[idx];
	xmlNode *cur_node = NULL;
	char *tmp_value;
	int ret = 0;
	char *pos;

	if (!doc || !a_node || !state)
		return;

	lpmd_log_debug("%s: %d\n", __func__, idx);
	lpmd_init_config_state(state);

	for (cur_node = a_node; cur_node; cur_node = cur_node->next) {
		if (cur_node->type != XML_ELEMENT_NODE)
			continue;

		tmp_value = (char *)xmlNodeListGetString(doc, cur_node->xmlChildrenNode, 1);

		if (!tmp_value)
			continue;

		if (!strcmp((const char *)cur_node->name, "ID"))
			state->id = strtol(tmp_value, &pos, 10);
		if (!strcmp((const char *)cur_node->name, "Name")) {
			snprintf(state->name, MAX_STATE_NAME, "%s", tmp_value);
		}
		if (!strcmp((const char *)cur_node->name, "WLTTypeMask"))
			state->wlt_type_mask = strtol(tmp_value, &pos, 10);
		else if (!strcmp((const char *)cur_node->name, "WLTType"))
			state->wlt_type = strtol(tmp_value, &pos, 10);
		else if (!strcmp((const char *)cur_node->name, "WLTLongTermClass")) {
			state->wlt_long_term_class = parse_wlt_long_term_class(tmp_value);
			if (state->wlt_long_term_class == WLT_LONG_TERM_INVALID)
				lpmd_log_error("Invalid WLTLongTermClass value: '%s' in state ID %d\n",
				       tmp_value, state->id);
		}
		if (!strcmp((const char *)cur_node->name, "EntrySystemLoadThres"))
			state->entry_system_load_thres = strtol(tmp_value, &pos, 10);
		if (!strcmp((const char *)cur_node->name, "ExitSystemLoadThres"))
			state->exit_system_load_thres = strtol(tmp_value, &pos, 10);
		/* The lowercase "hysteresis" spelling is what the man page has
		 * always documented, accept the CPU/GFX spelling as well */
		if (!strncmp((const char *)cur_node->name, "ExitSystemLoadhysteresis", strlen("ExitSystemLoadhysteresis")) ||
		    !strncmp((const char *)cur_node->name, "ExitSystemLoadHysteresis", strlen("ExitSystemLoadHysteresis")))
			state->exit_system_load_hyst = strtol(tmp_value, &pos, 10);
		if (!strcmp((const char *)cur_node->name, "EnterCPULoadThres"))
			state->enter_cpu_load_thres = strtol(tmp_value, &pos, 10);
		if (!strcmp((const char *)cur_node->name, "ExitCPULoadThres"))
			state->exit_cpu_load_thres = strtol(tmp_value, &pos, 10);
		if (!strncmp((const char *)cur_node->name, "ExitCPULoadHysteresis", strlen("ExitCPULoadHysteresis")))
			state->exit_cpu_load_hyst = strtol(tmp_value, &pos, 10);
		if (!strncmp((const char *)cur_node->name, "EnterGFXLoadThres", strlen("EnterGFXLoadThres")))
			state->enter_gfx_load_thres = strtol(tmp_value, &pos, 10);
		if (!strcmp((const char *)cur_node->name, "ExitGFXLoadThres"))
			state->exit_gfx_load_thres = strtol(tmp_value, &pos, 10);
		if (!strncmp((const char *)cur_node->name, "ExitGFXLoadHysteresis", strlen("ExitGFXLoadHysteresis")))
			state->exit_gfx_load_hyst = strtol(tmp_value, &pos, 10);
		if (!strncmp((const char *)cur_node->name, "MinPollInterval", strlen("MinPollInterval")))
			state->min_poll_interval = strtol(tmp_value, &pos, 10);
		if (!strcmp((const char *)cur_node->name, "MaxPollInterval"))
			state->max_poll_interval = strtol(tmp_value, &pos, 10);
		if (!strcmp((const char *)cur_node->name, "PollIntervalIncrement"))
			state->poll_interval_increment = strtol(tmp_value, &pos, 10);
		if (!strcmp((const char *)cur_node->name, "EPP"))
			state->epp = strtol(tmp_value, &pos, 10);
		if (!strcmp((const char *)cur_node->name, "EPB"))
			state->epb = strtol(tmp_value, &pos, 10);
		if (!strncmp((const char *)cur_node->name, "MinPerfPctAC", strlen("MinPerfPctAC")) ||
		    !strncmp((const char *)cur_node->name, "min_perf_pct_ac", strlen("min_perf_pct_ac")))
			ret = read_min_perf_pct_and_validate(&state->min_perf_pct_ac,
						     &state->min_perf_pct_scope_ac,
						     tmp_value, state->id);
		if (!strncmp((const char *)cur_node->name, "MinPerfPctDC", strlen("MinPerfPctDC")) ||
		    !strncmp((const char *)cur_node->name, "min_perf_pct_dc", strlen("min_perf_pct_dc")))
			ret = read_min_perf_pct_and_validate(&state->min_perf_pct_dc,
						     &state->min_perf_pct_scope_dc,
						     tmp_value, state->id);
		if (!strncmp((const char *)cur_node->name, "MaxPerfPctAC", strlen("MaxPerfPctAC")) ||
		    !strncmp((const char *)cur_node->name, "max_perf_pct_ac", strlen("max_perf_pct_ac")))
			ret = read_max_perf_pct_and_validate(&state->max_perf_pct_ac,
						     &state->max_perf_pct_scope_ac,
						     tmp_value, state->id,
						     &state->max_perf_pct_is_scoped_ac);
		if (!strncmp((const char *)cur_node->name, "MaxPerfPctDC", strlen("MaxPerfPctDC")) ||
		    !strncmp((const char *)cur_node->name, "max_perf_pct_dc", strlen("max_perf_pct_dc")))
			ret = read_max_perf_pct_and_validate(&state->max_perf_pct_dc,
						     &state->max_perf_pct_scope_dc,
						     tmp_value, state->id,
						     &state->max_perf_pct_is_scoped_dc);
		if (!strncmp((const char *)cur_node->name, "ITMTState", strlen("ITMTState")))
			state->itmt_state = strtol(tmp_value, &pos, 10);
		if (!strcmp((const char *)cur_node->name, "IRQMigrate"))
			state->irq_migrate = strtol(tmp_value, &pos, 10);
		if (!strcmp((const char *)cur_node->name, "ActivePcores"))
			save_string_or_zero(tmp_value, state->active_p_cores, sizeof(state->active_p_cores));
		if (!strcmp((const char *)cur_node->name, "ActiveEcores"))
			save_string_or_zero(tmp_value, state->active_e_cores, sizeof(state->active_e_cores));
		if (!strcmp((const char *)cur_node->name, "ActiveLcores"))
			save_string_or_zero(tmp_value, state->active_l_cores, sizeof(state->active_l_cores));
		if (!strcmp((const char *)cur_node->name, "ActiveCPUs"))
			save_string_or_zero(tmp_value, state->active_cpus, sizeof(state->active_cpus));
		if (!strcmp((const char *)cur_node->name, "BalanceSliderAC"))
			ret = read_slider_and_validate(&state->balance_slider_ac, tmp_value, "BalanceSliderAC", state->id, SLIDER_TYPE_BALANCE);
		if (!strcmp((const char *)cur_node->name, "SliderOffsetAC"))
			ret = read_slider_and_validate(&state->slider_offset_ac, tmp_value, "SliderOffsetAC", state->id, SLIDER_TYPE_OFFSET);
		if (!strcmp((const char *)cur_node->name, "BalanceSliderDC"))
			ret = read_slider_and_validate(&state->balance_slider_dc, tmp_value, "BalanceSliderDC", state->id, SLIDER_TYPE_BALANCE);
		if (!strcmp((const char *)cur_node->name, "SliderOffsetDC"))
			ret = read_slider_and_validate(&state->slider_offset_dc, tmp_value, "SliderOffsetDC", state->id, SLIDER_TYPE_OFFSET);

		xmlFree(tmp_value);
		if (ret)
			return;
	}
}

int is_wildcard(char *str)
{
	if (!str)
		return 1;
	if (!strncmp(str, "*", strlen("*")))
		return 1;
	if (!strncmp(str, " * ", strlen(" * ")))
		return 1;

	return 0;
}

static void set_class_tuning_bit(struct lpmd_class_tuning_override_t *ovr,
					 uint32_t bit)
{
	if (ovr)
		ovr->present_mask |= bit;
}

static void parse_class_tuning_node(xmlDoc *doc, xmlNode *node,
				    struct lpmd_class_tuning_override_t *ovr)
{
	char *val;
	int ret;

	if (!doc || !node || !ovr || node->type != XML_ELEMENT_NODE || !node->name)
		return;

	val = (char *)xmlNodeListGetString(doc, node->xmlChildrenNode, 1);
	if (!val)
		return;

	if (!strcmp((const char *)node->name, "MinPerfPctAC") ||
	    !strcmp((const char *)node->name, "min_perf_pct_ac")) {
		ret = read_min_perf_pct_and_validate(&ovr->min_perf_pct_ac,
						     &ovr->min_perf_pct_scope_ac,
						     val, -1);
		if (!ret)
			set_class_tuning_bit(ovr, LPMD_CLASS_TUNE_MIN_PERF_PCT_AC);
	} else if (!strcmp((const char *)node->name, "MinPerfPctDC") ||
		   !strcmp((const char *)node->name, "min_perf_pct_dc")) {
		ret = read_min_perf_pct_and_validate(&ovr->min_perf_pct_dc,
						     &ovr->min_perf_pct_scope_dc,
						     val, -1);
		if (!ret)
			set_class_tuning_bit(ovr, LPMD_CLASS_TUNE_MIN_PERF_PCT_DC);
	} else if (!strcmp((const char *)node->name, "MaxPerfPctAC") ||
		   !strcmp((const char *)node->name, "max_perf_pct_ac") ||
		   !strcmp((const char *)node->name, "MaxPerfAC")) {
		ret = read_max_perf_pct_and_validate(&ovr->max_perf_pct_ac,
						     &ovr->max_perf_pct_scope_ac,
						     val, -1,
						     &ovr->max_perf_pct_is_scoped_ac);
		if (!ret)
			set_class_tuning_bit(ovr, LPMD_CLASS_TUNE_MAX_PERF_PCT_AC);
	} else if (!strcmp((const char *)node->name, "MaxPerfPctDC") ||
		   !strcmp((const char *)node->name, "max_perf_pct_dc") ||
		   !strcmp((const char *)node->name, "MaxPerfDC")) {
		ret = read_max_perf_pct_and_validate(&ovr->max_perf_pct_dc,
						     &ovr->max_perf_pct_scope_dc,
						     val, -1,
						     &ovr->max_perf_pct_is_scoped_dc);
		if (!ret)
			set_class_tuning_bit(ovr, LPMD_CLASS_TUNE_MAX_PERF_PCT_DC);
	} else if (!strcmp((const char *)node->name, "BalanceSliderAC") ||
		   !strcmp((const char *)node->name, "SliderBalanceAC") ||
		   !strcmp((const char *)node->name, "SliderBalnceAC")) {
		ret = read_slider_and_validate(&ovr->balance_slider_ac, val,
					       "BalanceSliderAC", -1,
					       SLIDER_TYPE_BALANCE);
		if (!ret)
			set_class_tuning_bit(ovr, LPMD_CLASS_TUNE_BALANCE_SLIDER_AC);
	} else if (!strcmp((const char *)node->name, "BalanceSliderDC") ||
		   !strcmp((const char *)node->name, "SliderBalanceDC") ||
		   !strcmp((const char *)node->name, "SliderBalnceDC")) {
		ret = read_slider_and_validate(&ovr->balance_slider_dc, val,
					       "BalanceSliderDC", -1,
					       SLIDER_TYPE_BALANCE);
		if (!ret)
			set_class_tuning_bit(ovr, LPMD_CLASS_TUNE_BALANCE_SLIDER_DC);
	} else if (!strcmp((const char *)node->name, "SliderOffsetAC")) {
		ret = read_slider_and_validate(&ovr->slider_offset_ac, val,
					       "SliderOffsetAC", -1,
					       SLIDER_TYPE_OFFSET);
		if (!ret)
			set_class_tuning_bit(ovr, LPMD_CLASS_TUNE_SLIDER_OFFSET_AC);
	} else if (!strcmp((const char *)node->name, "SliderOffsetDC")) {
		ret = read_slider_and_validate(&ovr->slider_offset_dc, val,
					       "SliderOffsetDC", -1,
					       SLIDER_TYPE_OFFSET);
		if (!ret)
			set_class_tuning_bit(ovr, LPMD_CLASS_TUNE_SLIDER_OFFSET_DC);
	} else if (!strcmp((const char *)node->name, "GTIABias") ||
		   !strcmp((const char *)node->name, "gt_ia_bias")) {
		char *endptr = NULL;
		unsigned long long v;

		errno = 0;
		v = strtoull(val, &endptr, 10);
		if (!errno && endptr != val && *endptr == '\0' &&
		    v <= UINT32_MAX) {
			ovr->gt_ia_bias = (uint32_t)v;
			set_class_tuning_bit(ovr, LPMD_CLASS_TUNE_GT_IA_BIAS);
		} else {
			lpmd_log_warn("Invalid GTIABias value: '%s'\n", val);
		}
	}

	xmlFree(val);
}

static void lpmd_parse_class_defaults(xmlDoc *doc, xmlNode *a_node, struct lpmd_config_t *lpmd_config)
{
	xmlNode *cur_node, *child_node;
	int have_element_child;
	char *val;
	struct {
		const char *tag;
		char       *dst;
		size_t      cap;
		int        *override_global_cpu;
		int        *uclamp_min;
		int        *uclamp_max;
		struct lpmd_class_tuning_override_t *tuning;
	} map[] = {
		{ "Realtime",          lpmd_config->pc_class_default_realtime,
		  sizeof(lpmd_config->pc_class_default_realtime),
		  &lpmd_config->pc_class_override_global_cpu_realtime,
		  &lpmd_config->pc_class_uclamp_min_realtime,
		  &lpmd_config->pc_class_uclamp_max_realtime,
		  &lpmd_config->pc_class_tuning_realtime },
		{ "UserInteractive",   lpmd_config->pc_class_default_user_interactive,
		  sizeof(lpmd_config->pc_class_default_user_interactive),
		  &lpmd_config->pc_class_override_global_cpu_user_interactive,
		  &lpmd_config->pc_class_uclamp_min_user_interactive,
		  &lpmd_config->pc_class_uclamp_max_user_interactive,
		  &lpmd_config->pc_class_tuning_user_interactive },
		{ "UserInitiated",     lpmd_config->pc_class_default_user_initiated,
		  sizeof(lpmd_config->pc_class_default_user_initiated),
		  &lpmd_config->pc_class_override_global_cpu_user_initiated,
		  &lpmd_config->pc_class_uclamp_min_user_initiated,
		  &lpmd_config->pc_class_uclamp_max_user_initiated,
		  &lpmd_config->pc_class_tuning_user_initiated },
		{ "Unclassified",     lpmd_config->pc_class_default_unclassified,
		  sizeof(lpmd_config->pc_class_default_unclassified),
		  &lpmd_config->pc_class_override_global_cpu_unclassified,
		  &lpmd_config->pc_class_uclamp_min_unclassified,
		  &lpmd_config->pc_class_uclamp_max_unclassified,
		  &lpmd_config->pc_class_tuning_unclassified },
		{ "Utility",           lpmd_config->pc_class_default_utility,
		  sizeof(lpmd_config->pc_class_default_utility),
		  &lpmd_config->pc_class_override_global_cpu_utility,
		  &lpmd_config->pc_class_uclamp_min_utility,
		  &lpmd_config->pc_class_uclamp_max_utility,
		  &lpmd_config->pc_class_tuning_utility },
		{ "Background",        lpmd_config->pc_class_default_background,
		  sizeof(lpmd_config->pc_class_default_background),
		  &lpmd_config->pc_class_override_global_cpu_background,
		  &lpmd_config->pc_class_uclamp_min_background,
		  &lpmd_config->pc_class_uclamp_max_background,
		  &lpmd_config->pc_class_tuning_background },
		{ "GameProfileCPU",    lpmd_config->pc_class_default_gp_cpu,
		  sizeof(lpmd_config->pc_class_default_gp_cpu),
		  &lpmd_config->pc_class_override_global_cpu_gp_cpu,
		  &lpmd_config->pc_class_uclamp_min_gp_cpu,
		  &lpmd_config->pc_class_uclamp_max_gp_cpu,
		  &lpmd_config->pc_class_tuning_gp_cpu },
		{ "GameProfileGPU",    lpmd_config->pc_class_default_gp_gpu,
		  sizeof(lpmd_config->pc_class_default_gp_gpu),
		  &lpmd_config->pc_class_override_global_cpu_gp_gpu,
		  &lpmd_config->pc_class_uclamp_min_gp_gpu,
		  &lpmd_config->pc_class_uclamp_max_gp_gpu,
		  &lpmd_config->pc_class_tuning_gp_gpu },
		{ "GameProfileMixed", lpmd_config->pc_class_default_gp_hybrid,
		  sizeof(lpmd_config->pc_class_default_gp_hybrid),
		  &lpmd_config->pc_class_override_global_cpu_gp_hybrid,
		  &lpmd_config->pc_class_uclamp_min_gp_hybrid,
		  &lpmd_config->pc_class_uclamp_max_gp_hybrid,
		  &lpmd_config->pc_class_tuning_gp_hybrid },
		{ "CustomProfile0",   lpmd_config->pc_class_default_custom_profile_0,
		  sizeof(lpmd_config->pc_class_default_custom_profile_0),
		  &lpmd_config->pc_class_override_global_cpu_custom_profile_0,
		  &lpmd_config->pc_class_uclamp_min_custom_profile_0,
		  &lpmd_config->pc_class_uclamp_max_custom_profile_0,
		  &lpmd_config->pc_class_tuning_custom_profile_0 },
		{ "CustomProfile1",   lpmd_config->pc_class_default_custom_profile_1,
		  sizeof(lpmd_config->pc_class_default_custom_profile_1),
		  &lpmd_config->pc_class_override_global_cpu_custom_profile_1,
		  &lpmd_config->pc_class_uclamp_min_custom_profile_1,
		  &lpmd_config->pc_class_uclamp_max_custom_profile_1,
		  &lpmd_config->pc_class_tuning_custom_profile_1 },
		{ "CustomProfile2",   lpmd_config->pc_class_default_custom_profile_2,
		  sizeof(lpmd_config->pc_class_default_custom_profile_2),
		  &lpmd_config->pc_class_override_global_cpu_custom_profile_2,
		  &lpmd_config->pc_class_uclamp_min_custom_profile_2,
		  &lpmd_config->pc_class_uclamp_max_custom_profile_2,
		  &lpmd_config->pc_class_tuning_custom_profile_2 },
	};

	if (!doc || !a_node || !lpmd_config)
		return;

	for (cur_node = a_node; cur_node; cur_node = cur_node->next) {
		size_t class_idx;

		if (cur_node->type != XML_ELEMENT_NODE || !cur_node->name)
			continue;

		for (class_idx = 0; class_idx < sizeof(map) / sizeof(map[0]); class_idx++) {
			if (!strcmp((const char *)cur_node->name, map[class_idx].tag))
				break;
		}
		if (class_idx == sizeof(map) / sizeof(map[0])) {
			/*
			 * Say so. This is now the only place the class ->
			 * core-group mapping can be set, so a name that
			 * matches nothing here has no second chance -- and the
			 * comparison is case-sensitive, which is exactly what
			 * a block hand-migrated from process_cpuset.xml (where
			 * it was not, and where <Foreground> was an accepted
			 * alias) gets wrong.
			 */
			lpmd_log_warn(
				"ClassDefaults: unknown class '%s' ignored; expected one of Realtime, UserInteractive, UserInitiated, Unclassified, Utility, Background, GameProfileCPU, GameProfileGPU, GameProfileMixed, CustomProfile0..2\n",
				(const char *)cur_node->name);
			continue;
		}

		/* Look for <Cores> child element */
		val = NULL;
		have_element_child = 0;
		for (child_node = cur_node->children; child_node; child_node = child_node->next) {
			int ret;

			if (child_node->type != XML_ELEMENT_NODE || !child_node->name)
				continue;

			have_element_child = 1;

			if (!strcmp((const char *)child_node->name, "Cores")) {
				val = (char *)xmlNodeListGetString(doc,
							   child_node->xmlChildrenNode,
							   1);
				if (!val)
					continue;
				snprintf(map[class_idx].dst, map[class_idx].cap, "%s", val);
				map[class_idx].dst[map[class_idx].cap - 1] = '\0';
				xmlFree(val);
				continue;
			}

			if (!strcmp((const char *)child_node->name, "UClampMin") ||
			    !strcmp((const char *)child_node->name, "uclamp_min")) {
				val = (char *)xmlNodeListGetString(doc,
						   child_node->xmlChildrenNode,
						   1);
				if (!val)
					continue;
				ret = read_uclamp_and_validate(
					map[class_idx].uclamp_min, val,
					"UClampMin", -1);
				if (ret)
					lpmd_log_warn("Invalid %s for class %s\n",
						      "UClampMin",
						      map[class_idx].tag);
				xmlFree(val);
				continue;
			}

			if (!strcmp((const char *)child_node->name, "UClampMax") ||
			    !strcmp((const char *)child_node->name, "uclamp_max")) {
				val = (char *)xmlNodeListGetString(doc,
						   child_node->xmlChildrenNode,
						   1);
				if (!val)
					continue;
				ret = read_uclamp_and_validate(
					map[class_idx].uclamp_max, val,
					"UClampMax", -1);
				if (ret)
					lpmd_log_warn("Invalid %s for class %s\n",
						      "UClampMax",
						      map[class_idx].tag);
				xmlFree(val);
				continue;
			}

			if (!strcmp((const char *)child_node->name,
				    "OverrideGlobalCPUSettings")) {
				val = (char *)xmlNodeListGetString(doc,
						   child_node->xmlChildrenNode,
						   1);
				if (!val)
					continue;

				*map[class_idx].override_global_cpu =
					is_xml_true_value(val) ? 1 : 0;
				lpmd_log_info(
					"ClassDefaults: %s OverrideGlobalCPUSettings=%d (raw='%s')\n",
					map[class_idx].tag,
					*map[class_idx].override_global_cpu,
					val);
				xmlFree(val);
				continue;
			}

			parse_class_tuning_node(doc, child_node,
						map[class_idx].tuning);
		}

		/*
		 * The class name matched but there is nothing here to read:
		 * the value was written as the class element's own text
		 * (<Realtime>ActivePcores</Realtime>). No version of this
		 * parser ever accepted that, but it is the obvious shape to
		 * write by hand, and the name check above cannot catch it
		 * because the name is right.
		 */
		if (!have_element_child) {
			val = (char *)xmlNodeListGetString(doc, cur_node->xmlChildrenNode, 1);
			if (val) {
				char *p = val;

				while (*p && isspace((unsigned char)*p))
					p++;
				if (*p)
					lpmd_log_warn(
						"ClassDefaults: %s has its value as element text ('%s'); it is ignored. Wrap it in a <Cores> child: <%s><Cores>%s</Cores></%s>\n",
						map[class_idx].tag, p,
						map[class_idx].tag, p,
						map[class_idx].tag);
				xmlFree(val);
			}
		}
	}
}

static void lpmd_parse_states(xmlDoc *doc, xmlNode *a_node, struct lpmd_config_t *lpmd_config)
{
	int cpu_family = -1, cpu_model = -1, config_state_count = 0;
	char cpu_config[MAX_CONFIG_LEN];
	xmlNode *cur_node = NULL;
	char *tmp_value;
	char *pos;

	if (!doc || !a_node || !lpmd_config)
		return;

	/* A valid states table has been parsed */
	if (lpmd_config->config_state_count)
		return;

	cpu_config[0] = '\0';

	for (cur_node = a_node; cur_node; cur_node = cur_node->next) {
		if (cur_node->type != XML_ELEMENT_NODE)
			continue;

		if (!cur_node->name)
			continue;

		tmp_value = (char *)xmlNodeListGetString(doc, cur_node->xmlChildrenNode, 1);
		if (!strncmp((const char *)cur_node->name, "CPUFamily", strlen("CPUFamily"))) {
			if (is_wildcard(tmp_value))
				cpu_family = lpmd_config->cpu_family;
			else
				cpu_family = strtol(tmp_value, &pos, 10);
		}

		if (!strncmp((const char *)cur_node->name, "CPUModel", strlen("CPUModel"))) {
			if (is_wildcard(tmp_value))
				cpu_model = lpmd_config->cpu_model;
			else
				cpu_model = strtol(tmp_value, &pos, 10);
		}

		if (!strncmp((const char *)cur_node->name, "CPUConfig", strlen("CPUConfig"))) {
			if (is_wildcard(tmp_value))
				snprintf(cpu_config, MAX_CONFIG_LEN, "%s", lpmd_config->cpu_config);
			else
				snprintf(cpu_config, MAX_CONFIG_LEN, "%s", tmp_value);
		}

		if (tmp_value)
			xmlFree(tmp_value);

		/* <ClassDefaults> may appear inside <States> as a sibling
		 * of <State>; gate it on the same CPU family/model/config
		 * match as the State entries themselves.
		 */
		if (!strncmp ((const char*) cur_node->name, "ClassDefaults", strlen ("ClassDefaults"))) {
			if (cpu_family != lpmd_config->cpu_family || cpu_model  != lpmd_config->cpu_model  ||
			    strncmp(cpu_config, lpmd_config->cpu_config, MAX_CONFIG_LEN))
			    continue;
			lpmd_parse_class_defaults(doc, cur_node->children, lpmd_config);
			continue;
		}

		if (strncmp((const char *)cur_node->name, "State", strlen("State")))
			continue;

		/* Must check cpu family/model/config first to make sure the states applies */
		if (cpu_family != lpmd_config->cpu_family ||
		    cpu_model != lpmd_config->cpu_model ||
		    strcmp(cpu_config, lpmd_config->cpu_config)) {
			lpmd_log_info("Ignore unsupported states for CPU family:%d,model%d,config:%s\n",
				      cpu_family, cpu_model, cpu_config);
			return;
		}

		if (lpmd_config->config_state_count >= MAX_CONFIG_STATES)
			break;
		lpmd_parse_state(doc, cur_node->children, lpmd_config,
				 CONFIG_STATE_BASE + config_state_count);
		config_state_count++;
	}
	lpmd_log_debug("Found %d config states\n", config_state_count);
	lpmd_config->config_state_count = config_state_count;
}

static void lpmd_init_config(struct lpmd_config_t *config)
{
	config->performance_def = LPM_FORCE_OFF;
	config->balanced_def = LPM_FORCE_OFF;
	config->powersaver_def = LPM_FORCE_OFF;

	/*
	 * Default to not restricting CPUs at all. A config file has to ask for
	 * a cpuset mechanism explicitly with <Mode>, so a file that omits the
	 * tag never causes cgroup or cpuset changes.
	 */
	config->mode = LPM_CPU_NONE;

	/*
	 * These options should be either 0 or 1, because they indicate whether
	 * a given mode is enabled or not.
	 */
	config->wlt_hint_enable = 0;
	config->wlt_proxy_enable = 0;
	config->hfi_lpm_enable = 0;
	config->util_monitor = 0;

	config->lp_mode_epp = -1;
	config->data.util_sys = -1;
	config->data.util_cpu = -1;
	config->data.util_gfx = -1;
	config->data.wlt_hint = -1;
	memset(&config->pc_class_tuning_realtime, 0,
	       sizeof(config->pc_class_tuning_realtime));
	memset(&config->pc_class_tuning_user_interactive, 0,
	       sizeof(config->pc_class_tuning_user_interactive));
	memset(&config->pc_class_tuning_user_initiated, 0,
	       sizeof(config->pc_class_tuning_user_initiated));
	memset(&config->pc_class_tuning_unclassified, 0,
	       sizeof(config->pc_class_tuning_unclassified));
	memset(&config->pc_class_tuning_utility, 0,
	       sizeof(config->pc_class_tuning_utility));
	memset(&config->pc_class_tuning_background, 0,
	       sizeof(config->pc_class_tuning_background));
	memset(&config->pc_class_tuning_gp_cpu, 0,
	       sizeof(config->pc_class_tuning_gp_cpu));
	memset(&config->pc_class_tuning_gp_gpu, 0,
	       sizeof(config->pc_class_tuning_gp_gpu));
	memset(&config->pc_class_tuning_gp_hybrid, 0,
	       sizeof(config->pc_class_tuning_gp_hybrid));
	memset(&config->pc_class_tuning_custom_profile_0, 0,
	       sizeof(config->pc_class_tuning_custom_profile_0));
	memset(&config->pc_class_tuning_custom_profile_1, 0,
	       sizeof(config->pc_class_tuning_custom_profile_1));
	memset(&config->pc_class_tuning_custom_profile_2, 0,
	       sizeof(config->pc_class_tuning_custom_profile_2));
	config->pc_class_uclamp_min_realtime = LPMD_UCLAMP_INHERIT;
	config->pc_class_uclamp_max_realtime = LPMD_UCLAMP_INHERIT;
	config->pc_class_uclamp_min_user_interactive = LPMD_UCLAMP_INHERIT;
	config->pc_class_uclamp_max_user_interactive = LPMD_UCLAMP_INHERIT;
	config->pc_class_uclamp_min_user_initiated = LPMD_UCLAMP_INHERIT;
	config->pc_class_uclamp_max_user_initiated = LPMD_UCLAMP_INHERIT;
	config->pc_class_uclamp_min_unclassified = LPMD_UCLAMP_INHERIT;
	config->pc_class_uclamp_max_unclassified = LPMD_UCLAMP_INHERIT;
	config->pc_class_uclamp_min_utility = LPMD_UCLAMP_INHERIT;
	config->pc_class_uclamp_max_utility = LPMD_UCLAMP_INHERIT;
	config->pc_class_uclamp_min_background = LPMD_UCLAMP_INHERIT;
	config->pc_class_uclamp_max_background = LPMD_UCLAMP_INHERIT;
	config->pc_class_uclamp_min_gp_cpu = LPMD_UCLAMP_INHERIT;
	config->pc_class_uclamp_max_gp_cpu = LPMD_UCLAMP_INHERIT;
	config->pc_class_uclamp_min_gp_gpu = LPMD_UCLAMP_INHERIT;
	config->pc_class_uclamp_max_gp_gpu = LPMD_UCLAMP_INHERIT;
	config->pc_class_uclamp_min_gp_hybrid = LPMD_UCLAMP_INHERIT;
	config->pc_class_uclamp_max_gp_hybrid = LPMD_UCLAMP_INHERIT;
	config->pc_class_uclamp_min_custom_profile_0 = LPMD_UCLAMP_INHERIT;
	config->pc_class_uclamp_max_custom_profile_0 = LPMD_UCLAMP_INHERIT;
	config->pc_class_uclamp_min_custom_profile_1 = LPMD_UCLAMP_INHERIT;
	config->pc_class_uclamp_max_custom_profile_1 = LPMD_UCLAMP_INHERIT;
	config->pc_class_uclamp_min_custom_profile_2 = LPMD_UCLAMP_INHERIT;
	config->pc_class_uclamp_max_custom_profile_2 = LPMD_UCLAMP_INHERIT;
	config->pc_class_override_global_cpu_realtime = 0;
	config->pc_class_override_global_cpu_user_interactive = 0;
	config->pc_class_override_global_cpu_user_initiated = 0;
	config->pc_class_override_global_cpu_unclassified = 0;
	config->pc_class_override_global_cpu_utility = 0;
	config->pc_class_override_global_cpu_background = 0;
	config->pc_class_override_global_cpu_gp_cpu = 0;
	config->pc_class_override_global_cpu_gp_gpu = 0;
	config->pc_class_override_global_cpu_gp_hybrid = 0;
	config->pc_class_override_global_cpu_custom_profile_0 = 0;
	config->pc_class_override_global_cpu_custom_profile_1 = 0;
	config->pc_class_override_global_cpu_custom_profile_2 = 0;
	config->override_classes_count = 0;
	config->current_override_idx = CPUMASK_NONE;
	config->current_override_class = NULL;
	config->current_override_cpu_count = 0;
	config->saved_state_cpumask_idx = CPUMASK_NONE;
	config->balance_slider_def_ac = -1;
	config->balance_slider_def_dc = -1;
	config->slider_offset_def_ac = -1;
	config->slider_offset_def_dc = -1;
	config->intel_pstate_mode = 0;
	config->wlt_hint_mask = -1;
	config->wlt_notification_delay = -1;
	config->process_cpuset_rescan_interval = PROCESS_CPUSET_RESCAN_DEFAULT;
	config->config_states_present = FALSE;
	config->config_states_hfi = FALSE;
}

static int lpmd_fill_config(xmlDoc *doc, xmlNode *a_node, struct lpmd_config_t *lpmd_config)
{
	xmlNode *cur_node = NULL;
	char *tmp_value;
	char *pos;
	int config_error = 0;  /* Track if we encountered a parsing error */

	if (!doc || !a_node || !lpmd_config)
		return LPMD_ERROR;

	lpmd_init_config(lpmd_config);

	for (cur_node = a_node; cur_node; cur_node = cur_node->next) {
		if (cur_node->type != XML_ELEMENT_NODE)
			continue;

		tmp_value = (char *)xmlNodeListGetString(doc, cur_node->xmlChildrenNode, 1);
		if (!tmp_value)
			continue;

		if (!strcmp((const char *)cur_node->name, "Mode")) {
			errno = 0;
			lpmd_config->mode = strtol(tmp_value, &pos, 10);
			if (errno || *pos != '\0' ||
			    lpmd_config->mode > LPM_CPU_MODE_MAX ||
			    lpmd_config->mode < LPM_CPU_MODE_MIN)
				goto err;
		} else if (!strcmp((const char *)cur_node->name, "HfiLpmEnable")) {
			errno = 0;
			lpmd_config->hfi_lpm_enable = strtol(tmp_value, &pos, 10);
			if (errno || *pos != '\0' ||
			    (lpmd_config->hfi_lpm_enable != 1 &&
			     lpmd_config->hfi_lpm_enable != 0))
				goto err;
		} else if (!strcmp((const char *)cur_node->name, "WLTHintEnable")) {
			errno = 0;
			lpmd_config->wlt_hint_enable = strtol(tmp_value, &pos, 10);
			if (errno || *pos != '\0' ||
			    (lpmd_config->wlt_hint_enable != 1 &&
			     lpmd_config->wlt_hint_enable != 0))
				goto err;
		} else if (!strcmp((const char *)cur_node->name, "WLTHintMask")) {
			errno = 0;
			lpmd_config->wlt_hint_mask = strtol(tmp_value, &pos, 10);
		} else if (!strcmp((const char *)cur_node->name, "WLTHintNotificationDelay")) {
			errno = 0;
			lpmd_config->wlt_notification_delay = strtol(tmp_value, &pos, 10);
		} else if (!strcmp((const char *)cur_node->name, "WLTHintPollEnable")) {
			errno = 0;
			lpmd_config->wlt_hint_poll_enable = strtol(tmp_value, &pos, 10);
			if (errno || *pos != '\0' ||
			    (lpmd_config->wlt_hint_poll_enable != 1 &&
			     lpmd_config->wlt_hint_poll_enable != 0))
				goto err;
		} else if (!strcmp((const char *)cur_node->name, "WLTProxyEnable")) {
			errno = 0;
			lpmd_config->wlt_proxy_enable = strtol(tmp_value, &pos, 10);
			if (errno || *pos != '\0' ||
			    (lpmd_config->wlt_proxy_enable != 1 &&
			     lpmd_config->wlt_proxy_enable != 0))
				goto err;
		} else if (!strncmp((const char*)cur_node->name, "UseProcessCPUSet", strlen("UseProcessCPUSet"))) {
			errno = 0;
			lpmd_config->use_process_cpuset = strtol (tmp_value, &pos, 10);
			if (errno || *pos != '\0' || (lpmd_config->use_process_cpuset != 1 && lpmd_config->use_process_cpuset != 0))
				goto err;
		} else if (!strcmp((const char *)cur_node->name, "AllowUserFocusHelper")) {
			errno = 0;
			lpmd_config->allow_user_focus_helper = strtol(tmp_value, &pos, 10);
			if (errno || *pos != '\0' ||
			    (lpmd_config->allow_user_focus_helper != 1 &&
			     lpmd_config->allow_user_focus_helper != 0))
				goto err;
		} else if (!strcmp((const char *)cur_node->name,
				   "ProcessCpusetRescanInterval")) {
			errno = 0;
			lpmd_config->process_cpuset_rescan_interval =
				strtol(tmp_value, &pos, 10);
			if (errno || *pos != '\0' ||
			    lpmd_config->process_cpuset_rescan_interval < 0 ||
			    lpmd_config->process_cpuset_rescan_interval >
				    PROCESS_CPUSET_RESCAN_MAX)
				goto err;
		} else if (!strncmp((const char*)cur_node->name, "UseSliceCpuset", strlen("UseSliceCpuset"))) {
			errno = 0;
			lpmd_config->use_slice_cpuset = strtol (tmp_value, &pos, 10);
			if (errno || *pos != '\0' || (lpmd_config->use_slice_cpuset != 1 && lpmd_config->use_slice_cpuset != 0))
				goto err;
		} else if (!strcmp((const char *)cur_node->name, "UseSliceClassification")) {
			errno = 0;
			lpmd_config->use_slice_classification = strtol (tmp_value, &pos, 10);
			if (errno || *pos != '\0' ||
			    (lpmd_config->use_slice_classification != 1 &&
			     lpmd_config->use_slice_classification != 0))
				goto err;
		} else if (!strncmp((const char *)cur_node->name,
				    "EntryDelayMS", strlen("EntryDelayMS"))) {
			errno = 0;
			lpmd_config->util_entry_delay = strtol(tmp_value, &pos, 10);
			if (errno || *pos != '\0' ||
			    lpmd_config->util_entry_delay < 0 ||
			    lpmd_config->util_entry_delay > UTIL_DELAY_MAX)
				goto err;
		} else if (!strcmp((const char *)cur_node->name, "ExitDelayMS")) {
			errno = 0;
			lpmd_config->util_exit_delay = strtol(tmp_value, &pos, 10);
			if (errno || *pos != '\0' ||
			    lpmd_config->util_exit_delay < 0 ||
			    lpmd_config->util_exit_delay > UTIL_DELAY_MAX)
				goto err;
		} else if (!strcmp((const char *)cur_node->name, "util_entry_threshold")) {
			errno = 0;
			lpmd_config->util_entry_threshold = strtol(tmp_value, &pos, 10);
			if (errno || *pos != '\0' ||
			    lpmd_config->util_entry_threshold < 0 ||
			    lpmd_config->util_entry_threshold > 100)
				goto err;
		} else if (!strcmp((const char *)cur_node->name, "util_exit_threshold")) {
			errno = 0;
			lpmd_config->util_exit_threshold = strtol(tmp_value, &pos, 10);
			if (errno || *pos != '\0' ||
			    lpmd_config->util_exit_threshold < 0 ||
			    lpmd_config->util_exit_threshold > 100)
				goto err;
		} else if (!strcmp((const char *)cur_node->name, "util_exit_hysteresis")) {
			errno = 0;
			lpmd_config->util_exit_hysteresis = strtol(tmp_value, &pos, 10);
			if (errno || *pos != '\0' ||
			    lpmd_config->util_exit_hysteresis < 0 ||
			    lpmd_config->util_exit_hysteresis > 100)
				goto err;
		} else if (!strcmp((const char *)cur_node->name, "EntryHystMS")) {
			errno = 0;
			lpmd_config->util_entry_hyst = strtol(tmp_value, &pos, 10);
			if (errno || *pos != '\0' ||
			    lpmd_config->util_entry_hyst < 0 ||
			    lpmd_config->util_entry_hyst > UTIL_HYST_MAX)
				goto err;
		} else if (!strcmp((const char *)cur_node->name, "ExitHystMS")) {
			errno = 0;
			lpmd_config->util_exit_hyst = strtol(tmp_value, &pos, 10);
			if (errno || *pos != '\0' ||
			    lpmd_config->util_exit_hyst < 0 ||
			    lpmd_config->util_exit_hyst > UTIL_HYST_MAX)
				goto err;
		} else if (!strcmp((const char *)cur_node->name, "lp_mode_epp")) {
			errno = 0;
			lpmd_config->lp_mode_epp = strtol(tmp_value, &pos, 10);
			if (errno || *pos != '\0' ||
			    lpmd_config->lp_mode_epp > 255 ||
			    lpmd_config->lp_mode_epp < -1)
				goto err;
			if (lpmd_config->lp_mode_epp < 0)
				lpmd_config->lp_mode_epp = -1;
		} else if (!strcmp((const char *)cur_node->name, "IgnoreITMT")) {
			errno = 0;
			lpmd_config->ignore_itmt = strtol(tmp_value, &pos, 10);
			if (errno || *pos != '\0' ||
			    lpmd_config->ignore_itmt < 0 ||
			    lpmd_config->ignore_itmt > 1)
				goto err;
		} else if (!strncmp((const char *)cur_node->name,
				    "IntelPstateMode",
				    strlen("IntelPstateMode"))) {
			errno = 0;
			lpmd_config->intel_pstate_mode = strtol(tmp_value, &pos, 10);
			if (errno || *pos != '\0' ||
			    lpmd_config->intel_pstate_mode < 0 ||
			    lpmd_config->intel_pstate_mode > 1)
				goto err;
		} else if (!strncmp((const char *)cur_node->name,
				    "lp_mode_cpus", strlen("lp_mode_cpus"))) {
			if (!strncmp(tmp_value, "-1", strlen("-1")))
				lpmd_config->lp_mode_cpus[0] = '\0';
			else
				copy_user_string(tmp_value, lpmd_config->lp_mode_cpus,
						 sizeof(lpmd_config->lp_mode_cpus));
		} else if (!strcmp((const char *)cur_node->name, "PerformanceDef")) {
			errno = 0;
			lpmd_config->performance_def = strtol(tmp_value, &pos, 10);
			if (errno || *pos != '\0')
				goto err;
			if (lpmd_config->performance_def == -1)
				lpmd_config->performance_def = LPM_FORCE_OFF;
			else if (lpmd_config->performance_def == 1)
				lpmd_config->performance_def = LPM_FORCE_ON;
			else if (lpmd_config->performance_def == 2)
				lpmd_config->performance_def = LPM_PROCESS_PRECONFIG;
			else if (!lpmd_config->performance_def)
				lpmd_config->performance_def = LPM_AUTO;
			else
				goto err;
		} else if (!strcmp((const char *)cur_node->name, "BalancedDef")) {
			errno = 0;
			lpmd_config->balanced_def = strtol(tmp_value, &pos, 10);
			if (errno || *pos != '\0')
				goto err;
			if (lpmd_config->balanced_def == -1)
				lpmd_config->balanced_def = LPM_FORCE_OFF;
			else if (lpmd_config->balanced_def == 1)
				lpmd_config->balanced_def = LPM_FORCE_ON;
			else if (lpmd_config->balanced_def == 2)
				lpmd_config->balanced_def = LPM_PROCESS_PRECONFIG;
			else if (!lpmd_config->balanced_def)
				lpmd_config->balanced_def = LPM_AUTO;
			else
				goto err;
		} else if (!strcmp((const char *)cur_node->name, "PowersaverDef")) {
			errno = 0;
			lpmd_config->powersaver_def = strtol(tmp_value, &pos, 10);
			if (errno || *pos != '\0')
				goto err;
			if (lpmd_config->powersaver_def == -1)
				lpmd_config->powersaver_def = LPM_FORCE_OFF;
			else if (lpmd_config->powersaver_def == 1)
				lpmd_config->powersaver_def = LPM_FORCE_ON;
			else if (lpmd_config->powersaver_def == 2)
				lpmd_config->powersaver_def = LPM_PROCESS_PRECONFIG;
			else if (!lpmd_config->powersaver_def)
				lpmd_config->powersaver_def = LPM_AUTO;
			else
				goto err;
		} else if (!strcmp((const char *)cur_node->name, "States")) {
			errno = 0;
			lpmd_parse_states(doc, cur_node->children, lpmd_config);

			/*
			 * Note that LPMD will run with custom states thereby
			 * changing behavior of hint sources
			 */
			lpmd_config->config_states_present = TRUE;
		} else if (!strcmp((const char *)cur_node->name, "BalancedSliderAC")) {
			if (read_slider_and_validate(&lpmd_config->balance_slider_def_ac,
						     tmp_value, "BalancedSliderAC", -1, SLIDER_TYPE_BALANCE) != 0)
				goto err;
		} else if (!strcmp((const char *)cur_node->name, "BalancedSliderDC")) {
			if (read_slider_and_validate(&lpmd_config->balance_slider_def_dc,
						     tmp_value, "BalancedSliderDC", -1, SLIDER_TYPE_BALANCE) != 0)
				goto err;
		} else if (!strcmp((const char *)cur_node->name, "SliderOffsetAC")) {
			if (read_slider_and_validate(&lpmd_config->slider_offset_def_ac,
						     tmp_value, "SliderOffsetAC", -1, SLIDER_TYPE_OFFSET) != 0)
				goto err;
		} else if (!strcmp((const char *)cur_node->name, "SliderOffsetDC")) {
			if (read_slider_and_validate(&lpmd_config->slider_offset_def_dc,
						     tmp_value, "SliderOffsetDC", -1, SLIDER_TYPE_OFFSET) != 0)
				goto err;
		} else {
			if (!strcmp((const char *)cur_node->name, "HfiSuvEnable")) {
				lpmd_log_debug("Ignore deprecated HfiSuvEnable setting\n");
			} else {
				lpmd_log_info("Invalid configuration data\n");
				goto err;
			}
		}
		xmlFree(tmp_value);
		continue;
err:
		lpmd_log_error("node type: Element, name: %s value: %s\n", cur_node->name,
			       tmp_value);
		xmlFree(tmp_value);
		config_error = 1;  /* Mark that a parsing error occurred */
		break;  /* Exit loop and validate before returning error */
	}

	/* If a parsing error occurred, return error */
	if (config_error)
		return LPMD_ERROR;

	return LPMD_SUCCESS;
}

int match_config_file(int family, int model, int tdp, char *save_file_name)
{
	char file_name[MAX_FILE_NAME_PATH];
	struct stat s;
	int ret;

	/*
	 * Handle the cmdline case first because if it was specified and it
	 * exists then there is no reason to look for the files installed by
	 * default.
	 */
	if (config_file_path) {
		lpmd_log_msg("Looking for cmdline specified config file %s\n", config_file_path);
		ret = stat (config_file_path, &s);
		if (!ret) {
			strncpy(save_file_name, config_file_path, MAX_FILE_NAME_PATH);
			return ret;
		}
	}

	snprintf(file_name, MAX_FILE_NAME_PATH,
		 "%s/intel_lpmd_config_F%d_M%d_T%d.xml", TDCONFDIR, family,
		 model, tdp);

	lpmd_log_msg("Looking for config file %s\n", file_name);
	ret = stat(file_name, &s);
	if (!ret) {
		snprintf(save_file_name, MAX_FILE_NAME_PATH, "%s", file_name);
		return ret;
	}

	snprintf(file_name, MAX_FILE_NAME_PATH,
		 "%s/intel_lpmd_config_F%d_M%d.xml", TDCONFDIR, family, model);

	lpmd_log_msg("Looking for config file %s\n", file_name);

	ret = stat(file_name, &s);
	if (!ret) {
		snprintf(save_file_name, MAX_FILE_NAME_PATH, "%s", file_name);
		return ret;
	}

	return ret;
}

int lpmd_get_config(struct lpmd_config_t *lpmd_config)
{
	char file_name_str[MAX_FILE_NAME_PATH];
	xmlNode *root_element;
	xmlNode *cur_node;
	char *file_name;
	struct stat s;
	xmlDoc *doc;

	if (!lpmd_config)
		return LPMD_ERROR;

	/*
	 * If a config file was already found skip looking for it the second
	 * time.
	 */
	if (strcmp(lpmd_config->file_name, "")) {
		file_name = lpmd_config->file_name;
		goto process_xml;
	}

	/*
	 * If a model specific config file was not found use the generic
	 * config file.
	 */
	file_name = file_name_str;
	snprintf(file_name, MAX_FILE_NAME_PATH, "%s/%s", TDCONFDIR, CONFIG_FILE_NAME);

	lpmd_log_msg("Reading configuration file %s\n", file_name);

	if (stat(file_name, &s)) {
		lpmd_log_msg("error: could not find file %s\n", file_name);
		return LPMD_ERROR;
	}

	snprintf(lpmd_config->file_name, MAX_FILE_NAME_PATH, "%s", file_name);

process_xml:
	doc = xmlReadFile(file_name, NULL, 0);
	if (!doc) {
		lpmd_log_msg("error: could not parse file %s\n", file_name);
		return LPMD_ERROR;
	}

	root_element = xmlDocGetRootElement(doc);
	if (!root_element) {
		lpmd_log_warn("error: could not get root element\n");
		return LPMD_ERROR;
	}

	cur_node = NULL;

	for (cur_node = root_element; cur_node; cur_node = cur_node->next) {
		if (cur_node->type != XML_ELEMENT_NODE)
			continue;

		if (strcmp((const char *)cur_node->name, "Configuration"))
			continue;

		if (lpmd_fill_config(doc, cur_node->children, lpmd_config) != LPMD_SUCCESS) {
			xmlFreeDoc(doc);
			return LPMD_ERROR;
		}
	}

	xmlFreeDoc(doc);

	return LPMD_SUCCESS;
}

/*
 * This function works under the assumption that hfi_lpm_enable, wlt_hint_enable
 * and util_monitor struct fields can only take on values 0 or 1.
 */
int exclude_incompatible_configs(struct lpmd_config_t *config)
{
	int config_option_sum;

	if (config->hfi_lpm_enable && config->config_states_present && !config->config_states_hfi) {
		lpmd_log_warn("HFI enabled but no custom state uses it - disabling!\n");
		config->hfi_lpm_enable = 0;
	}

	/*
	 * If there are no custom config states then only one hint source can
	 * manage LPMD at the same time. Trying to enable more than one will
	 * result in undefined behavior or in one to be silently disabled
	 *
	 * With custom config states HFI can be used together with other
	 * hint sources to manage CPUs while WLT or util manages the
	 * state changes.
	 */
	if (!config->config_states_present)
		config_option_sum = config->hfi_lpm_enable + config->wlt_hint_enable + config->util_monitor;
	else
		config_option_sum = config->wlt_hint_enable + config->util_monitor;

	if (config_option_sum > 1) {
		/*
		 * Exempt the (WLT Polling + GFX) case - these should be
		 * allowed to coexist.
		 */
		if (config->config_states_present && config->wlt_hint_poll_enable && config->util_gfx_enable)
			return LPMD_SUCCESS;

		lpmd_log_error("Check your configuration file:\n");
		lpmd_log_error("\t - Without custom config states HFI, WLT and the util monitor are mutually exclusive!\n");
		lpmd_log_error("\t - With custom config states WLT and the util monitor are mutually exclusive!\n");
		lpmd_log_error("Exceptions:\n");
		lpmd_log_error("\t - WLT is allowed if WTL polling is enabled and GFX util is enabled\n");
		return LPMD_CONFIGURATION_ERROR;
	}

	return LPMD_SUCCESS;
}
