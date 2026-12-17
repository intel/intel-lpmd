// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Fuzz the slice placement config (slice.xml): each input is loaded as
 * the daemon loads it, and every entry's CPU list is resolved as the
 * placement code does before writing AllowedCPUs=. Includes
 * lpmd_slice_cpuset.c, whose parser is static.
 */
#include "../../src/lpmd_slice_cpuset.c"
#include "fuzz_common.h"
#include "fuzz_topology.h"

int LLVMFuzzerTestOneInput(const unsigned char *d, size_t n)
{
	const char *path = fuzz_write("slice", d, n);
	char cpus[SLICE_CPULIST_MAX];

	if (!g_resolver)
		g_resolver = lpmd_class_resolver_new(fuzz_config(), NULL, NULL, NULL);
	if (load_config(path) == 0)
		for (int i = 0; i < g_n_entries; i++) {
			(void)entry_want_cpulist(&g_entries[i], cpus, sizeof(cpus));
			(void)entry_empty_reason(&g_entries[i]);
		}
	g_n_entries = 0;
	unlink(path);
	return 0;
}
