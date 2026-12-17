// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Fuzz the per-process placement config. The first input byte picks how
 * the rest is read: even, as the system process_cpuset.xml; odd, as the
 * user's process_cpuset_user.xml layered over the shipped system file.
 * Then every class and a few names are looked up, as GET-CLASSIFICATION
 * and the placement code do.
 */
#include "process_cpuset.h"
#include "fuzz_common.h"
#include "fuzz_topology.h"

#ifndef LPMD_SRCDIR
#error LPMD_SRCDIR must name the source tree
#endif

static const char *const names[] = {
	"firefox", "gnome-shell", "kwin_wayland", "systemd-journal",
	"Web Content", "a", "", "*", "baloo_file_extr",
};
static const char *const classes[] = {
	"realtime", "user_interactive", "user_initiated", "Unclassified",
	"utility", "background", "GameProfileCPU", "nonsense",
};

int LLVMFuzzerTestOneInput(const unsigned char *d, size_t n)
{
	struct lpmd_config_t *c = fuzz_config();
	const char *path;
	process_cpuset_t *ctx;
	const char *cls;
	char cpus[512];
	int user;

	if (!n)
		return 0;
	user = d[0] & 1;
	path = fuzz_write("process", d + 1, n - 1);
	ctx = user ? lpmd_class_resolver_new(c, LPMD_SRCDIR "/data/process_cpuset.xml",
					     path, NULL) :
		     lpmd_class_resolver_new(c, path, NULL, NULL);
	if (ctx) {
		for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
			(void)process_cpuset_classify_name(ctx, names[i], &cls,
							   cpus, sizeof(cpus));
		for (size_t i = 0; i < sizeof(classes) / sizeof(classes[0]); i++)
			(void)process_cpuset_get_class_cpulist(ctx, classes[i],
							       cpus, sizeof(cpus));
		process_cpuset_free(ctx);
	}
	unlink(path);
	return 0;
}
