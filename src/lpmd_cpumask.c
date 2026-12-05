// SPDX-License-Identifier: GPL-2.0-or-later
/* Copyright (C) 2026 Intel Corporation */

#define _GNU_SOURCE
#include <err.h>

#include "lpmd.h"

static int topo_max_cpus;
static int max_online_cpu;
static size_t size_cpumask;

struct lpm_cpus {
	cpu_set_t *mask;
	char *name;
	char *str;
	char *str_reverse;
	char *hexstr;
	char *hexstr_reverse;
	uint8_t *hexvals;
};

static struct lpm_cpus cpumasks[CPUMASK_MAX] = {
		[CPUMASK_LPM_DEFAULT] = { .name = "Low Power", },
		[CPUMASK_ONLINE] = { .name = "Online", },
		[CPUMASK_HFI] = { .name = "HFI Low Power", },
		[CPUMASK_HFI_BANNED] = { .name = "HFI BANNED", },
		[CPUMASK_HFI_LAST] = { .name = "HFI LAST", },
		[CPUMASK_HFI_CACHED] = { .name = "HFI CACHED", },
		[CPUMASK_HFI_LP_HELD] = { .name = "HFI LP HELD", },
		[CPUMASK_HFI_LP_SHRINK] = { .name = "HFI LP SHRINK", },
		[CPUMASK_BLACKLIST] = { .name = "Blacklist", },
};

int is_cpu_online(int cpu)
{
	if (cpu < 0 || cpu >= topo_max_cpus)
		return 0;

	if (!cpumasks[CPUMASK_ONLINE].mask)
		return 0;

	return CPU_ISSET_S(cpu, size_cpumask, cpumasks[CPUMASK_ONLINE].mask);
}

int cpumask_first_online_cpu(enum cpumask_idx idx)
{
	int cpu;

	if ((unsigned int)idx >= CPUMASK_MAX || !cpumasks[idx].mask)
		return -1;

	for (cpu = 0; cpu < topo_max_cpus; cpu++) {
		if (!is_cpu_online(cpu))
			continue;

		if (CPU_ISSET_S(cpu, size_cpumask, cpumasks[idx].mask))
			return cpu;
	}

	return -1;
}

int get_max_cpus(void)
{
	return topo_max_cpus;
}

void set_max_cpus(int num)
{
	topo_max_cpus = num;
}

int get_max_online_cpu(void)
{
	return max_online_cpu;
}

void set_max_online_cpu(int num)
{
	max_online_cpu = num;
}

static size_t alloc_cpu_set(cpu_set_t **cpu_set)
{
	cpu_set_t *_cpu_set;
	size_t size;

	_cpu_set = CPU_ALLOC((topo_max_cpus + 1));
	if (!_cpu_set)
		err(3, "CPU_ALLOC");
	size = CPU_ALLOC_SIZE((topo_max_cpus + 1));
	CPU_ZERO_S(size, _cpu_set);

	*cpu_set = _cpu_set;

	if (!size_cpumask)
		size_cpumask = size;

	if (size_cpumask && size_cpumask != size) {
		lpmd_log_error("Conflict cpumask size %zu vs. %zu\n", size, size_cpumask);
		exit(-1);
	}
	return size;
}

int cpu_migrate(int cpu)
{
	cpu_set_t *mask;
	int ret;

	alloc_cpu_set(&mask);
	CPU_SET_S(cpu, size_cpumask, mask);
	ret = sched_setaffinity(0, size_cpumask, mask);
	CPU_FREE(mask);

	if (ret == -1)
		return -1;
	else
		return 0;
}

int cpu_clear_affinity(void)
{
	return  sched_setaffinity(0, size_cpumask, cpumasks[CPUMASK_ONLINE].mask);
}

int cpumask_alloc(void)
{
	int idx;

	for (idx = CPUMASK_USER; idx < CPUMASK_MAX; idx++) {
		if (!cpumasks[idx].mask) {
			alloc_cpu_set(&cpumasks[idx].mask);
			break;
		}
	}
	return idx;
}

int cpumask_free(enum cpumask_idx idx)
{
	if (!cpumasks[idx].mask)
		return 0;

	cpumask_reset(idx);
	free(cpumasks[idx].mask);
	cpumasks[idx].mask = NULL;
	return 0;
}

int cpumask_reset(enum cpumask_idx idx)
{
	if (!cpumasks[idx].mask)
		alloc_cpu_set(&cpumasks[idx].mask);
	else
		CPU_ZERO_S(size_cpumask, cpumasks[idx].mask);

	free(cpumasks[idx].str);
	free(cpumasks[idx].str_reverse);
	free(cpumasks[idx].hexstr);
	free(cpumasks[idx].hexstr_reverse);
	free(cpumasks[idx].hexvals);
	cpumasks[idx].str = NULL;
	cpumasks[idx].str_reverse = NULL;
	cpumasks[idx].hexstr = NULL;
	cpumasks[idx].hexstr_reverse = NULL;
	cpumasks[idx].hexvals = NULL;
	return 0;
}

int cpumask_add_cpu(int cpu, enum cpumask_idx idx)
{
	if (idx != CPUMASK_ONLINE && !is_cpu_online(cpu))
		return 0;

	if (!cpumasks[idx].mask)
		alloc_cpu_set(&cpumasks[idx].mask);

	CPU_SET_S(cpu, size_cpumask, cpumasks[idx].mask);

	return LPMD_SUCCESS;
}

void free_cpu_type_masks(struct lpmd_config_t *lpmd_config)
{
	int i;

	for (i = 0 ; i < CORE_TYPES_COUNT ; i++)
		free(lpmd_config->core_type_masks[i]);
}

int allocate_cpu_type_masks(struct lpmd_config_t *lpmd_config)
{
	int i;

	for (i = 0 ; i < CORE_TYPES_COUNT ; i++) {
		lpmd_config->core_type_masks[i] = malloc(get_max_cpus() / 8);
		if (!lpmd_config->core_type_masks[i]) {
			free_cpu_type_masks(lpmd_config);
			return -1;
		}
	}
	return 0;
}

static unsigned int count_cpu_type_cores(unsigned char *bitmask)
{
	unsigned int count = 0;
	int i;

	for (i = 0 ; i < get_max_cpus() ; i++) {
		if (!!(bitmask[i / 8] & (1 << (i % 8))))
			count++;
	}
	return count;
}

static unsigned int get_next_cpu_cmask(unsigned int id, enum core_type type, unsigned char *cmask)
{
	bool ret;
	int i;

	for (i = id ; i < get_max_cpus() ; i++) {
		ret = !!(cmask[i / 8] & (1 << (i % 8)));
		if (ret)
			return i;
	}
	return id;
}

int cpumask_init_cpus_type(char *buf, enum cpumask_idx idx, unsigned char **cmasks, enum core_type type)
{
	unsigned int current, next, count;
	int nr_cpus = 0;
	char *end;

	if (!strncmp(buf, "ALL", strlen("ALL")) || !strncmp(buf, "all", strlen("all")) || is_wildcard(buf)) {
		count = count_cpu_type_cores(cmasks[type]);
	} else {
		errno = 0;
		count = strtol(buf, &end, 10);
		if (errno || *end != '\0' || !count)
			return 0;
	}

	current = get_next_cpu_cmask(0, type, cmasks[type]);
	while (nr_cpus != count) {
		cpumask_add_cpu(current, idx);
		next = get_next_cpu_cmask(current + 1, type, cmasks[type]);
		if(next == current) /* Couldn't find next core of the provided type */
			goto blacklist;
		nr_cpus++;
		current = next;
	}

blacklist:
	cpumask_blacklist(idx);

	return CPU_COUNT_S(size_cpumask, cpumasks[idx].mask);
}

int cpumask_init_cpus(char *buf, enum cpumask_idx idx)
{
	unsigned int start, end;
	char *next;

	if (buf[0] == '\0')
		return 0;

	next = buf;

	while (next && *next) {
		if (*next == '\n')
			*next = '\0';
		next++;
	}
	next = buf;

	while (next && *next) {
		if (*next == '\n')
			*next = '\0';

		if (*next == '-') /* no negative cpu numbers */
			goto error;

		start = strtoul(next, &next, 10);

		cpumask_add_cpu(start, idx);

		if (*next == '\0')
			break;

		if (*next == ',') {
			next += 1;
			continue;
		}

		if (*next == '-') {
			next += 1; /* start range */
		} else if (*next == '.') {
			next += 1;
			if (*next == '.')
				next += 1; /* start range */
			else
				goto error;
		}

		end = strtoul(next, &next, 10);
		if (end <= start)
			goto error;

		while (++start <= end)
			cpumask_add_cpu(start, idx);

		if (*next == ',')
			next += 1;
		else if (*next != '\0')
			goto error;
	}

	cpumask_blacklist(idx);

	return CPU_COUNT_S(size_cpumask, cpumasks[idx].mask);
error:
	lpmd_log_error("CPU string malformed: %s\n", buf);
	return -1;
}

int cpumask_nr_cpus(enum cpumask_idx idx)
{
	if (idx == CPUMASK_NONE)
		return 0;

	if (!cpumasks[idx].mask)
		return 0;

	return CPU_COUNT_S(size_cpumask, cpumasks[idx].mask);
}

int cpumask_has_cpu(enum cpumask_idx idx)
{
	return cpumask_nr_cpus(idx);
}

int cpumask_equal(enum cpumask_idx idx1, enum cpumask_idx idx2)
{
	if (!cpumasks[idx1].mask || !cpumasks[idx2].mask)
		return 0;

	if (CPU_EQUAL_S(size_cpumask, cpumasks[idx1].mask, cpumasks[idx2].mask))
		return 1;

	return 0;
}

void cpumask_copy(enum cpumask_idx source, enum cpumask_idx dest)
{
	int i;

	cpumask_reset(dest);
	for (i = 0; i < topo_max_cpus; i++) {
		if (!CPU_ISSET_S(i, size_cpumask, cpumasks[source].mask))
			continue;

		cpumask_add_cpu(i, dest);
	}
}

/* Merge (union) the CPUs of source into dest without clearing dest first */
void cpumask_or_copy(enum cpumask_idx source, enum cpumask_idx dest)
{
	int i;

	for (i = 0; i < topo_max_cpus; i++) {
		if (!CPU_ISSET_S(i, size_cpumask, cpumasks[source].mask))
			continue;

		cpumask_add_cpu(i, dest);
	}
}

void cpumask_exclude_copy(enum cpumask_idx source, enum cpumask_idx dest, enum cpumask_idx exclude)
{
	int i;

	cpumask_reset(dest);
	for (i = 0; i < topo_max_cpus; i++) {
		if (!CPU_ISSET_S(i, size_cpumask, cpumasks[source].mask))
			continue;

		if (CPU_ISSET_S(i, size_cpumask, cpumasks[exclude].mask))
			continue;

		cpumask_add_cpu(i, dest);
	}
}

static int cpumask_to_str(cpu_set_t *mask, char *buf, int length)
{
	int i;
	int offset = 0;

	buf[0] = '\0';
	for (i = 0; i < topo_max_cpus; i++) {
		if (!CPU_ISSET_S(i, size_cpumask, mask))
			continue;
		if (length < offset) {
			lpmd_log_debug("%s: Too many cpus\n", __func__);
			return 1;
		}
		offset += snprintf(buf + offset, length - offset, "%d,", i);
	}

	/* Clear last comma for clean CPU string */
	if (offset)
		buf[offset - 1] = '\0';

	return 0;
}

static char to_hexchar(int val)
{
	if (val <= 9)
		return val + '0';
	if (val >= 16)
		return -1;
	return val - 10 + 'a';
}

static int cpumask_to_hexstr(cpu_set_t *mask, char *str, int size)
{
	int cpu;
	int i;
	int pos = 0;
	char c = 0;

	for (cpu = 0; cpu < topo_max_cpus; cpu++) {
		i = cpu % 4;

		if (!i)
			c = 0;

		if (CPU_ISSET_S(cpu, size_cpumask, mask))
			c += (1 << i);

		if (i == 3) {
			str[pos] = to_hexchar (c);
			pos++;
			if (pos >= size)
				return -1;
		}
	}
	str[pos] = '\0';

	pos--;
	for (i = 0; i <= pos / 2; i++) {
		c = str[i];
		str[i] = str[pos - i];
		str[pos - i] = c;
	}

	return 0;
}

int get_cached_value_init(enum cpumask_idx idx, bool refresh,
			  char **cached_str, const char *cached_name)
{
	/* CPUMASK_NONE is CPUMASK_MAX: one past the end of cpumasks[]. */
	if ((int)idx < 0 || idx >= CPUMASK_MAX)
		return LPMD_ERROR;

	if (!cpumasks[idx].mask)
		return LPMD_ERROR;

	if (!CPU_COUNT_S(size_cpumask, cpumasks[idx].mask))
		return LPMD_ERROR;

	if (*cached_str) {
		if (!refresh)
			return LPMD_SUCCESS;
	} else {
		*cached_str = calloc(MAX_STR_LENGTH, 1);
	}

	if (!(*cached_str))
		err(3, "%s_ALLOC", cached_name);

	return LPMD_SUCCESS;
}

char *get_cpus_str(enum cpumask_idx idx, bool refresh)
{
	int ret = get_cached_value_init(idx, refresh, &cpumasks[idx].str, "STR");

	if (ret)
		return NULL;

	cpumask_to_str(cpumasks[idx].mask, cpumasks[idx].str, MAX_STR_LENGTH);
	return cpumasks[idx].str;
}

char *get_cpus_hexstr(enum cpumask_idx idx, bool refresh)
{
	int ret = get_cached_value_init(idx, refresh, &cpumasks[idx].hexstr, "HEXSTR");

	if (ret)
		return NULL;

	cpumask_to_hexstr(cpumasks[idx].mask, cpumasks[idx].hexstr, MAX_STR_LENGTH);
	return cpumasks[idx].hexstr;
}

static char *get_cpus_str_reverse(enum cpumask_idx idx, bool refresh)
{
	cpu_set_t *mask;
	int ret;

	ret = get_cached_value_init(idx, refresh, &cpumasks[idx].str_reverse, "STR_REVERSE");
	if (ret)
		return NULL;

	alloc_cpu_set(&mask);
	CPU_XOR_S(size_cpumask, mask, cpumasks[idx].mask, cpumasks[CPUMASK_ONLINE].mask);
	cpumask_to_str(mask, cpumasks[idx].str_reverse, MAX_STR_LENGTH);
	CPU_FREE(mask);

	return cpumasks[idx].str_reverse;
}

static uint8_t *get_cpus_hexvals(enum cpumask_idx idx, bool refresh)
{
	int size = topo_max_cpus / 8;
	uint8_t v = 0;
	uint8_t *vals;
	int i, j, k;

	if (!cpumasks[idx].mask)
		return NULL;

	if (!CPU_COUNT_S(size_cpumask, cpumasks[idx].mask))
		return NULL;

	if (cpumasks[idx].hexvals)
		if (!refresh)
			return cpumasks[idx].hexvals;

	vals = calloc(size, 1);
	if (!vals)
		return NULL;

	for (i = 0; i < topo_max_cpus; i++) {
		j = i % 8;
		k = i / 8;

		if (k >= size) {
			lpmd_log_error("size too big\n");
			free(vals);
			return NULL;
		}

		if (!CPU_ISSET_S(i, size_cpumask, cpumasks[idx].mask))
			goto set_val;

		v |= 1 << j;
set_val:
		if (j == 7) {
			vals[k] = v;
			v = 0;
		}
	}

	cpumasks[idx].hexvals = vals;
	return cpumasks[idx].hexvals;
}

int cpumask_blacklist(enum cpumask_idx idx)
{
	char *state_name;

	if (!cpumasks[idx].mask)
		alloc_cpu_set(&cpumasks[idx].mask);

	/* Return due to blacklist not getting initialized yet. */
	if (!cpumasks[CPUMASK_BLACKLIST].mask) {
		alloc_cpu_set(&cpumasks[CPUMASK_BLACKLIST].mask);
		return LPMD_ERROR;
	}

	/* Return due to blacklist being empty. */
	if (!CPU_COUNT_S(size_cpumask, cpumasks[CPUMASK_BLACKLIST].mask))
		return LPMD_ERROR;

	/* Otherwise clear blacklisted cpus from the chosen cpumask */
	for (int i = 0 ; i < topo_max_cpus ; i++)
		if (CPU_ISSET_S(i, size_cpumask, cpumasks[CPUMASK_BLACKLIST].mask))
			CPU_CLR_S(i, size_cpumask, cpumasks[idx].mask);

	/* Update any relevant cached data. */
	cpumasks[idx].hexstr = get_cpus_hexstr(idx, true);
	cpumasks[idx].str = get_cpus_str(idx, true);
	cpumasks[idx].str_reverse = get_cpus_str_reverse(idx, true);
	cpumasks[idx].hexvals = get_cpus_hexvals(idx, true);

	if (!CPU_COUNT_S(size_cpumask, cpumasks[idx].mask)) {
		state_name = user_cpumask_idx_to_state_name(idx);
		lpmd_log_error("%s: cpumask[%d] is empty after blacklisting due to unavailable cpus\n", state_name, idx);
		lpmd_log_error("It's possible another cgroup claimed all cores required by cpumask[%d]\n", idx);
	}

	return LPMD_SUCCESS;
}

char *get_proc_irq_str(enum cpumask_idx idx)
{
	return get_cpus_hexstr(idx, false);
}

char *get_irqbalance_str(enum cpumask_idx idx)
{
	return get_cpus_str_reverse(idx, false);
}

char *get_cpu_isolation_str(enum cpumask_idx idx)
{
	if (idx == CPUMASK_ONLINE)
		return get_cpus_str(idx, false);
	else
		return get_cpus_str_reverse(idx, false);
}

uint8_t *get_cgroup_systemd_vals(enum cpumask_idx idx)
{
	return get_cpus_hexvals(idx, false);
}
