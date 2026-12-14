// SPDX-License-Identifier: GPL-2.0-or-later
/* Copyright (C) 2026 Intel Corporation */

#define _GNU_SOURCE
#include <stdio.h>
#include <err.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/types.h>
#include <sys/time.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <errno.h>
#include <getopt.h>
#include <sched.h>
#include <dirent.h>
#include <ctype.h>
#include <signal.h>
#include <pthread.h>
#include <netlink/genl/genl.h>
#include <netlink/genl/family.h>
#include <netlink/genl/ctrl.h>

#include "lpmd.h"

static char irq_socket_name[64];

static int irqbalance_pid = -1;

#define MAX_IRQS		128

struct info_irq {
	int irq;
	char affinity[MAX_STR_LENGTH];
};

struct info_irqs {
	/* Cached IRQ smp_affinity info */
	int nr_irqs;
	struct info_irq irq[MAX_IRQS];
};

struct info_irqs info_irqs;
struct info_irqs *info = &info_irqs;

/*
 * Set once the pre-restriction smp_affinity of every IRQ has been cached in
 * info, so that a later low power state does not overwrite the cache with the
 * already restricted affinities. It has to be cleared wherever the cache is
 * cleared: the two are one piece of state.
 */
static int irq_updated;

/* Interrupt Management */
#define SOCKET_PATH "irqbalance"
#define SOCKET_TMPFS "/run/irqbalance"

/*
 * irqbalance commands are sent from their own thread.
 *
 * irqbalance only services its socket between scans, and after a ban list
 * change it spends a whole sleep interval (10 s by default) in the rescan.
 * Its listen backlog is 1, so a sender waits for the reply, and the next
 * connect() waits for the backlog, for up to that long. Done on the core
 * thread, that held up every other request: mode changes, power source
 * changes, process requests.
 *
 * Only the newest ban list matters, so there is one slot: the core thread
 * overwrites it and moves on, and the sender sends whatever is newest when
 * it is free. Ban lists posted while a send is in progress collapse into
 * one, which also saves irqbalance a rescan per state change.
 */
static pthread_mutex_t irqbalance_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t irqbalance_cond = PTHREAD_COND_INITIALIZER;
static char irqbalance_cmd[MAX_STR_LENGTH];
static int irqbalance_cmd_pending;
static int irqbalance_stop;
static pthread_t irqbalance_thread;
static int irqbalance_thread_running;

static void irqbalance_send(char *cmd)
{
	socket_send_cmd(irq_socket_name, cmd);
	lpmd_log_debug("\tSend socket command %s\n", cmd);
}

static void *irqbalance_sender(void *arg)
{
	char cmd[MAX_STR_LENGTH];

	pthread_mutex_lock(&irqbalance_lock);
	for (;;) {
		while (!irqbalance_cmd_pending && !irqbalance_stop)
			pthread_cond_wait(&irqbalance_cond, &irqbalance_lock);
		/* On stop, still send what is pending: it is the cleanup's NULL. */
		if (!irqbalance_cmd_pending)
			break;
		snprintf(cmd, sizeof(cmd), "%s", irqbalance_cmd);
		irqbalance_cmd_pending = 0;
		pthread_mutex_unlock(&irqbalance_lock);

		irqbalance_send(cmd);

		pthread_mutex_lock(&irqbalance_lock);
	}
	pthread_mutex_unlock(&irqbalance_lock);

	return NULL;
}

static int irqbalance_ban_cpus(char *irq_str)
{
	char socket_cmd[MAX_STR_LENGTH];

	lpmd_log_debug("\tUpdate IRQ affinity (irqbalance)\n");
	snprintf(socket_cmd, MAX_STR_LENGTH, "settings cpus %s", irq_str);

	if (!irqbalance_thread_running) {
		irqbalance_send(socket_cmd);
		return 0;
	}

	pthread_mutex_lock(&irqbalance_lock);
	snprintf(irqbalance_cmd, sizeof(irqbalance_cmd), "%s", socket_cmd);
	irqbalance_cmd_pending = 1;
	pthread_cond_signal(&irqbalance_cond);
	pthread_mutex_unlock(&irqbalance_lock);

	return 0;
}

static int native_restore_irqs(void)
{
	char path[MAX_STR_LENGTH];
	int i;

	lpmd_log_debug("\tRestore IRQ affinity (native)\n");

	for (i = 0; i < info->nr_irqs; i++) {
		char *str = info->irq[i].affinity;

		snprintf(path, MAX_STR_LENGTH, "/proc/irq/%i/smp_affinity", info->irq[i].irq);

		lpmd_write_str(path, str, LPMD_LOG_DEBUG);
	}
	memset(info, 0, sizeof(*info));
	irq_updated = 0;
	return 0;
}

/* Whether this IRQ's original affinity is in the cache, and so restorable. */
static int irq_is_cached(int irq)
{
	int i;

	for (i = 0; i < info->nr_irqs; i++) {
		if (info->irq[i].irq == irq)
			return 1;
	}

	return 0;
}

static int update_one_irq(int irq, char *irq_str)
{
	char path[MAX_STR_LENGTH];
	char *str = NULL;
	size_t size = 0;
	FILE *filep;

	snprintf(path, MAX_STR_LENGTH, "/proc/irq/%i/smp_affinity", irq);

	/*
	 * The cache is what makes the restore possible, so an IRQ that is not in
	 * it is left alone rather than migrated with no way back. Once the cache
	 * is populated that is a lookup, not a count: testing nr_irqs against
	 * the limit here would refuse every IRQ on a machine whose IRQ count
	 * filled the cache, so a second low power state would migrate nothing
	 * and silently keep the first state's affinities.
	 */
	if (irq_updated) {
		if (!irq_is_cached(irq)) {
			lpmd_log_debug("\tIRQ%d not cached, not migrated\n", irq);
			return -1;
		}

		return lpmd_write_str(path, irq_str, LPMD_LOG_DEBUG);
	}

	if (info->nr_irqs >= MAX_IRQS) {
		lpmd_log_error("Too many IRQs, IRQ%d not migrated\n", irq);
		return -1;
	}

	info->irq[info->nr_irqs].irq = irq;
	filep = fopen(path, "r");
	if (!filep)
		return -1;

	if (getline(&str, &size, filep) <= 0) {
		lpmd_log_error("Failed to get IRQ%d smp_affinity\n", irq);
		free(str);
		fclose(filep);
		return -1;
	}

	fclose(filep);

	snprintf(info->irq[info->nr_irqs].affinity, MAX_STR_LENGTH, "%s", str);

	free(str);

	/* Remove the Newline */
	size = strnlen(info->irq[info->nr_irqs].affinity, MAX_STR_LENGTH);
	info->irq[info->nr_irqs].affinity[size - 1] = '\0';

	info->nr_irqs++;

	return lpmd_write_str(path, irq_str, LPMD_LOG_DEBUG);
}

static int native_update_irqs(char *irq_str)
{
	char *line = NULL;
	size_t size = 0;
	FILE *filep;

	lpmd_log_debug("\tUpdate IRQ affinity (native)\n");

	filep = fopen("/proc/interrupts", "r");
	if (!filep) {
		perror("Error open /proc/interrupts\n");
		return -1;
	}

	/* first line is the header we don't need; nuke it */
	if (getline(&line, &size, filep) <= 0) {
		perror("Error getline\n");
		free(line);
		fclose(filep);
		return -1;
	}
	free(line);

	while (!feof(filep)) {
		int number;
		char *c;

		line = NULL;
		size = 0;

		if (getline(&line, &size, filep) <= 0) {
			free(line);
			break;
		}

		/* lines with letters in front are special, like NMI count. Ignore */
		c = line;
		while (isblank(*(c)))
			c++;

		if (!isdigit(*c)) {
			free(line);
			break;
		}
		c = strchr(line, ':');
		if (!c) {
			free(line);
			continue;
		}

		*c = 0;
		number = strtoul(line, NULL, 10);

		update_one_irq(number, irq_str);
		free(line);
	}

	fclose(filep);

	/*
	 * Only claim the originals are cached if something actually went into
	 * the cache. Setting this unconditionally hits the same problem a
	 * missing reset does: the restore has nothing to put back, while every
	 * later low power state believes the originals are already saved and so
	 * never saves them.
	 */
	if (info->nr_irqs)
		irq_updated = 1;

	return 0;
}

int process_irq(struct lpmd_config_state_t *state)
{
	switch (state->irq_migrate) {
	case SETTING_IGNORE:
		lpmd_log_info("Ignore IRQ migration\n");
		return 0;
	case SETTING_RESTORE:
		if (irqbalance_pid == -1)
			native_restore_irqs();
		else
			irqbalance_ban_cpus("NULL");
		return 0;
	default:
		if (state->cpumask_idx == CPUMASK_NONE)
			return 0;
		if (irqbalance_pid == -1)
			native_update_irqs(get_proc_irq_str(state->cpumask_idx));
		else
			irqbalance_ban_cpus(get_irqbalance_str(state->cpumask_idx));
		return 0;
	}
	return 0;
}

/*
 * Put IRQ affinity back on the way out.
 *
 * Without this, stopping the daemon while a low power state is active leaves
 * every IRQ pinned to the low power CPUs for as long as the machine stays up,
 * because nothing else moves them back. A state with IRQMigrate set to
 * SETTING_RESTORE is the only thing that used to undo the migration, and there
 * is no guarantee the daemon passes through one before it exits.
 *
 * Safe to call when nothing was migrated: the cache is empty and the restore
 * loop does nothing. With irqbalance driving the migration the ban list is
 * cleared instead, which is the same thing SETTING_RESTORE does.
 */
void irq_cleanup(void)
{
	if (irqbalance_pid == -1) {
		if (!irq_updated)
			return;
		native_restore_irqs();
		return;
	}

	irqbalance_ban_cpus("NULL");

	if (!irqbalance_thread_running)
		return;

	/* Wait for the sender to deliver the NULL above, then let it exit. */
	pthread_mutex_lock(&irqbalance_lock);
	irqbalance_stop = 1;
	pthread_cond_signal(&irqbalance_cond);
	pthread_mutex_unlock(&irqbalance_lock);
	pthread_join(irqbalance_thread, NULL);
	irqbalance_thread_running = 0;
}

int irq_init(void)
{
	DIR *dir;
	int socket_fd;
	int ret;

	lpmd_log_info("Detecting IRQs ...\n");

	dir = opendir("/run/irqbalance");
	if (dir) {
		struct dirent *entry;

		do {
			entry = readdir(dir);
			if (entry) {
				/* Match patterns like irqbalance%d.sock */
				if (!strncmp(entry->d_name, "irqbalance", 10)) {
					ret = sscanf(entry->d_name, "irqbalance%d.sock", &irqbalance_pid);
					if (!ret)
						irqbalance_pid = -1;
				}
			}
		} while ((entry) && (irqbalance_pid == -1));

		closedir(dir);
	}

	if (irqbalance_pid == -1) {
		lpmd_log_info("\tirqbalance not running, run in native mode\n");
		return LPMD_SUCCESS;
	}

	snprintf(irq_socket_name, 64, "%s/%s%d.sock", SOCKET_TMPFS, SOCKET_PATH, irqbalance_pid);
	socket_fd = socket_init_connection(irq_socket_name);
	if (socket_fd < 0) {
		lpmd_log_error("Can not connect to irqbalance socket /run/irqbalance/irqbalance%d.sock\n",
			       irqbalance_pid);
		return LPMD_ERROR;
	}
	close(socket_fd);
	lpmd_log_info("\tFind irqbalance socket %s\n", irq_socket_name);

	if (pthread_create(&irqbalance_thread, NULL, irqbalance_sender, NULL))
		lpmd_log_info("\tCan't start the irqbalance sender, sending inline\n");
	else
		irqbalance_thread_running = 1;

	return LPMD_SUCCESS;
}
