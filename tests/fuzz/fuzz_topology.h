/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef LPMD_FUZZ_TOPOLOGY_H
#define LPMD_FUZZ_TOPOLOGY_H

#include <stdlib.h>
#include <string.h>

#include "lpmd.h"

/*
 * A config with P-cores 0-1, E-cores 2-5 and LP E-cores 6-7 and every
 * class default of a shipped config set, so class lookups and <Cores>
 * expressions resolve to real masks. Built once and kept.
 */
static inline void fuzz_set_bits(unsigned char *m, int first, int last)
{
	for (int c = first; c <= last; c++)
		m[c / 8] |= (unsigned char)(1u << (c % 8));
}

static inline struct lpmd_config_t *fuzz_config(void)
{
	static struct lpmd_config_t *c;

	if (c)
		return c;
	/* As the daemon sizes things on a machine with up to 32 CPUs: one
	 * 32-bit word of thread_siblings, masks of get_max_cpus() / 8 bytes
	 * (allocate_cpu_type_masks()). */
	set_max_cpus(32);
	c = calloc(1, sizeof(*c));
	if (!c)
		abort();
	for (int i = 0; i < CORE_TYPES_COUNT; i++) {
		c->core_type_masks[i] = calloc(1, (size_t)get_max_cpus() / 8);
		if (!c->core_type_masks[i])
			abort();
	}
	fuzz_set_bits(c->core_type_masks[P_CORE], 0, 1);
	fuzz_set_bits(c->core_type_masks[E_CORE], 2, 5);
	fuzz_set_bits(c->core_type_masks[L_CORE], 6, 7);
#define SETCLS(f, v) snprintf(c->f, sizeof(c->f), "%s", v)
	SETCLS(pc_class_default_realtime, "ActivePcores, ActiveEcores, ActiveLcores");
	SETCLS(pc_class_default_user_interactive, "ActivePcores, ActiveEcores, ActiveLcores");
	SETCLS(pc_class_default_user_initiated, "ActiveEcores, ActiveLcores");
	SETCLS(pc_class_default_utility, "ActiveEcores, ActiveLcores");
	SETCLS(pc_class_default_background, "ActiveLcores");
#undef SETCLS
	return c;
}

#endif
