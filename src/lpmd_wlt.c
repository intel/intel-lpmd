// SPDX-License-Identifier: GPL-2.0-or-later
/* Copyright (C) 2026 Intel Corporation */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "lpmd.h"

// Workload type classification
#define WORKLOAD_NOTIFICATION_DELAY_ATTRIBUTE "/sys/bus/pci/devices/0000:00:04.0/workload_hint/notification_delay_ms"
#define WORKLOAD_ENABLE_ATTRIBUTE "/sys/bus/pci/devices/0000:00:04.0/workload_hint/workload_hint_enable"
#define WORKLOAD_TYPE_INDEX_ATTRIBUTE  "/sys/bus/pci/devices/0000:00:04.0/workload_hint/workload_type_index"

#define NOTIFICATION_DELAY	100

/*
 * intel_lpmd can start before proc_thermal_pci has finished probing and
 * created the workload_hint attributes. Wait for them instead of running
 * without WLT hints until the next restart.
 */
#define WLT_SYSFS_WAIT_MS	10000
#define WLT_SYSFS_WAIT_STEP_MS	100

static int wlt_wait_for_sysfs(void)
{
	int waited = 0;

	while (access(WORKLOAD_TYPE_INDEX_ATTRIBUTE, R_OK)) {
		if (waited >= WLT_SYSFS_WAIT_MS)
			return -1;
		usleep(WLT_SYSFS_WAIT_STEP_MS * 1000);
		waited += WLT_SYSFS_WAIT_STEP_MS;
	}

	if (waited)
		lpmd_log_info("WLT sysfs appeared after %d ms\n", waited);

	return 0;
}

// Read current Workload type
int wlt_update(int fd)
{
	/* The index is 8 bits wide: up to "255\n" and the terminator */
	char index_str[8];
	int index, ret;

	if (fd < 0)
		return WLT_INVALID;

	if ((lseek(fd, 0L, SEEK_SET)) < 0)
		return WLT_INVALID;

	ret = read(fd, index_str, sizeof(index_str) - 1);
	if (ret <= 0)
		return WLT_INVALID;
	index_str[ret] = '\0';

	if (sscanf(index_str, "%d", &index) != 1)
		return WLT_INVALID;

	lpmd_log_debug("wlt: %d\n", index);

	return index;
}

// Clear workload type notifications
int wlt_exit(void)
{
	int fd;

	/* Disable feature via sysfs knob */
	fd = open(WORKLOAD_ENABLE_ATTRIBUTE, O_RDWR);
	if (fd < 0)
		return 0;

	// Disable WLT notification
	if (write(fd, "0\n", 2) < 0) {
		close(fd);
		return 0;
	}

	close(fd);

	return 0;
}

// Initialize Workload type notifications
int wlt_init(void)
{
	char delay_str[64];
	int fd;

	lpmd_log_debug("init_wlt begin\n");

	if (wlt_wait_for_sysfs()) {
		lpmd_log_error("WLT sysfs not found: %s\n", WORKLOAD_TYPE_INDEX_ATTRIBUTE);
		return -1;
	}

	// Set notification delay
	fd = open(WORKLOAD_NOTIFICATION_DELAY_ATTRIBUTE, O_RDWR);
	if (fd < 0)
		return fd;

	sprintf(delay_str, "%d\n", NOTIFICATION_DELAY);

	if (write(fd, delay_str, strlen(delay_str)) < 0) {
		close(fd);
		return -1;
	}

	close(fd);

	// Enable WLT notification
	fd = open(WORKLOAD_ENABLE_ATTRIBUTE, O_RDWR);
	if (fd < 0)
		return fd;

	if (write(fd, "1\n", 2) < 0) {
		close(fd);
		return -1;
	}

	close(fd);

	// Open FD for workload type attribute
	fd = open(WORKLOAD_TYPE_INDEX_ATTRIBUTE, O_RDONLY);
	if (fd < 0) {
		wlt_exit();
		return fd;
	}

	lpmd_log_debug("init_wlt end wlt fd:%d\n", fd);

	return fd;
}

int wlt_set_notification_delay(int delay)
{
	char delay_str[64];
	int fd;

	// Set notification delay
	fd = open(WORKLOAD_NOTIFICATION_DELAY_ATTRIBUTE, O_RDWR);
	if (fd < 0)
		return -1;

	snprintf(delay_str, sizeof(delay_str), "%d\n", delay);

	if (write(fd, delay_str, strlen(delay_str)) < 0) {
		close(fd);
		return -1;
	}

	close(fd);

	return 0;
}
