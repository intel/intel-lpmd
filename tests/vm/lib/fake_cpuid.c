// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * LD_PRELOAD shim: give a process a hybrid CPU topology it does not have.
 *
 * Turns on CPUID faulting for the process (arch_prctl(ARCH_SET_CPUID, 0)),
 * so every CPUID instruction raises SIGSEGV, and answers it here: leaves
 * 1 (family/model), 7 (hybrid flag), 0x1a (core type) and 4 (caches: no L3
 * for an LP E-core) from LPMD_FAKE_TOPOLOGY, the rest from the real CPU.
 *
 *   LPMD_FAKE_TOPOLOGY="model=189 P=0-1 E=2-5 L=6-7"
 *   LPMD_FAKE_TOPOLOGY="family=18 model=1 P=0-3 E=4-7"
 *
 * family defaults to 6.
 *
 * The CPU a CPUID "runs on" is the one the thread is on (sched_getcpu()),
 * as lpmd pins itself to each CPU before asking.
 */
#define _GNU_SOURCE
#include <asm/prctl.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <ucontext.h>
#include <unistd.h>

#define MAXCPU 256
enum { T_NONE, T_P, T_E, T_L };
static unsigned char g_type[MAXCPU];
static unsigned g_model;
static unsigned g_family = 6;

static long set_cpuid(int on)
{
	return syscall(SYS_arch_prctl, ARCH_SET_CPUID, on);
}

static void real_cpuid(uint32_t leaf, uint32_t sub, uint32_t r[4])
{
	set_cpuid(1);
	__asm__ volatile("cpuid" : "=a"(r[0]), "=b"(r[1]), "=c"(r[2]), "=d"(r[3])
			 : "a"(leaf), "c"(sub));
	set_cpuid(0);
}

static void fake_cpuid(uint32_t leaf, uint32_t sub, uint32_t r[4])
{
	int cpu = sched_getcpu();
	int t = cpu >= 0 && cpu < MAXCPU ? g_type[cpu] : T_NONE;

	real_cpuid(leaf, sub, r);
	switch (leaf) {
	case 0:
		if (r[0] < 0x1a)
			r[0] = 0x1a;
		break;
	case 1:
		/* Family above 15 is 0xf plus the extended family in bits
		 * 27:20; the extended model is in bits 19:16. */
		if (g_model)
			r[0] = (r[0] & 0xf000000f) |
			       ((g_family > 15 ? 0xf : g_family) << 8) |
			       ((g_family > 15 ? g_family - 15 : 0) << 20) |
			       ((g_model & 0xf) << 4) | ((g_model >> 4) << 16);
		break;
	case 7:
		if (sub == 0)
			r[3] |= 1u << 15; /* hybrid */
		break;
	case 0x1a:
		r[0] = (t == T_P ? 0x40u : t ? 0x20u : 0) << 24;
		break;
	case 4: {
		/* L1d, L1i, L2 and, except on an LP E-core, L3. Sizes are not
		 * real; lpmd only looks for a level 3 unified cache. */
		static const uint32_t caches[] = {
			1 | 1 << 5, 2 | 1 << 5, 3 | 2 << 5, 3 | 3 << 5,
		};
		uint32_t n = t == T_L ? 3 : 4;

		r[1] = r[2] = r[3] = 0;
		r[0] = !t ? r[0] : sub < n ? caches[sub] | 1 << 8 : 0;
		break;
	}
	}
}

static void on_segv(int sig, siginfo_t *si, void *uc_)
{
	ucontext_t *uc = uc_;
	greg_t *g = uc->uc_mcontext.gregs;
	const unsigned char *ip = (const unsigned char *)g[REG_RIP];
	uint32_t r[4];

	(void)si;
	if (ip[0] != 0x0f || ip[1] != 0xa2) {
		signal(sig, SIG_DFL); /* a real crash */
		return;
	}
	fake_cpuid((uint32_t)g[REG_RAX], (uint32_t)g[REG_RCX], r);
	g[REG_RAX] = r[0];
	g[REG_RBX] = r[1];
	g[REG_RCX] = r[2];
	g[REG_RDX] = r[3];
	g[REG_RIP] += 2;
}

static void set_range(const char *spec, int type)
{
	char *end;
	long a, b;

	while (*spec && *spec != ' ') {
		a = b = strtol(spec, &end, 10);
		if (*end == '-')
			b = strtol(end + 1, &end, 10);
		for (long c = a; c <= b && c < MAXCPU; c++)
			g_type[c] = (unsigned char)type;
		spec = *end == ',' ? end + 1 : end;
		if (end == spec && *spec != ',')
			break;
	}
}

__attribute__((constructor)) static void init(void)
{
	const char *topo = getenv("LPMD_FAKE_TOPOLOGY");
	struct sigaction sa;

	if (!topo)
		return;
	for (const char *p = topo; *p; p++) {
		if (p != topo && p[-1] != ' ')
			continue;
		if (!strncmp(p, "family=", 7))
			g_family = (unsigned)strtoul(p + 7, NULL, 0);
		else if (!strncmp(p, "model=", 6))
			g_model = (unsigned)strtoul(p + 6, NULL, 0);
		else if (!strncmp(p, "P=", 2))
			set_range(p + 2, T_P);
		else if (!strncmp(p, "E=", 2))
			set_range(p + 2, T_E);
		else if (!strncmp(p, "L=", 2))
			set_range(p + 2, T_L);
	}
	memset(&sa, 0, sizeof(sa));
	sa.sa_sigaction = on_segv;
	sa.sa_flags = SA_SIGINFO | SA_NODEFER;
	sigaction(SIGSEGV, &sa, NULL);
	if (set_cpuid(0) < 0) {
		fprintf(stderr, "fake_cpuid: no CPUID faulting on this CPU\n");
		_exit(77);
	}
}
