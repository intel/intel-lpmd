// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * What lpmd_main.c provides to the rest of the daemon, for the fuzz
 * targets, which link every daemon source except lpmd_main.c.
 *
 * lpmd's log messages are dropped unless LPMD_FUZZ_LOG=1.
 */
#include <stdlib.h>
#include <string.h>

#include "lpmd.h"

gchar *config_file_path;
gint watcher_id;

int in_debug_mode(void)
{
	return 0;
}

int do_platform_check(void)
{
	return 1;
}

static void quiet(const gchar *domain, GLogLevelFlags level,
		  const gchar *message, gpointer data)
{
	(void)domain;
	(void)level;
	(void)message;
	(void)data;
}

int LLVMFuzzerInitialize(int *argc, char ***argv)
{
	const char *log = getenv("LPMD_FUZZ_LOG");

	(void)argc;
	(void)argv;
	if (!log || strcmp(log, "1"))
		g_log_set_default_handler(quiet, NULL);
	return 0;
}
