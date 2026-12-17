// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Fuzz the platform configuration parser: each input is read as an
 * intel_lpmd_config*.xml by lpmd_get_config(), as the daemon reads the
 * file it matched to the CPU model, and then checked by
 * exclude_incompatible_configs().
 */
#include <string.h>

#include "lpmd.h"
#include "fuzz_common.h"

int LLVMFuzzerTestOneInput(const unsigned char *d, size_t n)
{
	struct lpmd_config_t *c = calloc(1, sizeof(*c));
	const char *path = fuzz_write("config", d, n);

	if (!c)
		abort();
	snprintf(c->file_name, sizeof(c->file_name), "%s", path);
	if (lpmd_get_config(c) == LPMD_SUCCESS)
		(void)exclude_incompatible_configs(c);
	free(c);
	unlink(path);
	return 0;
}
