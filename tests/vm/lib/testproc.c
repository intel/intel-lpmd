// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * A process for the VM scenarios to place. Copied under the name a
 * scenario wants, so its comm is that name.
 *
 *   testproc                       wait for signals
 *   testproc exec SECONDS PATH...  wait SECONDS, then exec PATH (same PID),
 *                                  as a launcher does
 *   testproc fork N                fork N children that wait, then wait
 *
 * SIGUSR1 renames the process to the contents of the file named by
 * $TESTPROC_RENAME (prctl(PR_SET_NAME)), as an application that names
 * itself does. SIGTERM exits.
 */
#define _GNU_SOURCE
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <unistd.h>

static volatile sig_atomic_t rename_pending;

static void on_usr1(int sig)
{
	(void)sig;
	rename_pending = 1;
}

static void do_rename(void)
{
	const char *path = getenv("TESTPROC_RENAME");
	char name[64] = "";
	FILE *f;

	if (!path || !(f = fopen(path, "r")))
		return;
	if (fgets(name, sizeof(name), f))
		name[strcspn(name, "\n")] = '\0';
	fclose(f);
	if (name[0])
		prctl(PR_SET_NAME, name);
}

static void wait_forever(void)
{
	for (;;) {
		pause();
		if (rename_pending) {
			rename_pending = 0;
			do_rename();
		}
	}
}

int main(int argc, char **argv)
{
	signal(SIGUSR1, on_usr1);
	if (argc >= 4 && !strcmp(argv[1], "exec")) {
		sleep((unsigned)atoi(argv[2]));
		execv(argv[3], argv + 3);
		perror("execv");
		return 1;
	}
	if (argc >= 3 && !strcmp(argv[1], "fork")) {
		for (int i = 0; i < atoi(argv[2]); i++)
			if (fork() == 0)
				wait_forever();
	}
	wait_forever();
	return 0;
}
