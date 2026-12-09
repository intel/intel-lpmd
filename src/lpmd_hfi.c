// SPDX-License-Identifier: GPL-2.0-or-later
/* Copyright(c) 2023 Intel Corporation */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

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

#include "thermal.h"
#include "lpmd.h"

struct hfi_event_data {
	struct nl_sock *nl_handle;
	struct nl_cb *nl_cb;
};

struct hfi_event_data drv;

int hfi_timeout = HFI_TIMEOUT_LP;
bool going_back_to_perf;

/* Consecutive identical smaller LP hints seen against the held LP set */
static int hfi_lp_shrink_count;

static int ack_handler(struct nl_msg *msg, void *arg)
{
	int *err = arg;
	*err = 0;

	return NL_STOP;
}

static int finish_handler(struct nl_msg *msg, void *arg)
{
	int *ret = arg;
	*ret = 0;

	return NL_SKIP;
}

static int error_handler(struct sockaddr_nl *nla, struct nlmsgerr *err, void *arg)
{
	int *ret = arg;
	*ret = err->error;

	return NL_SKIP;
}

static int seq_check_handler(struct nl_msg *msg, void *arg)
{
	return NL_OK;
}

static int send_and_recv_msgs(struct hfi_event_data *drv, struct nl_msg *msg,
			      int (*valid_handler)(struct nl_msg*, void*),
			      void *valid_data)
{
	struct nl_cb *cb;
	int err = -ENOMEM;

	cb = nl_cb_clone(drv->nl_cb);
	if (!cb)
		goto out;

	err = nl_send_auto_complete(drv->nl_handle, msg);
	if (err < 0)
		goto out;

	err = 1;

	nl_cb_err(cb, NL_CB_CUSTOM, error_handler, &err);
	nl_cb_set(cb, NL_CB_FINISH, NL_CB_CUSTOM, finish_handler, &err);
	nl_cb_set(cb, NL_CB_ACK, NL_CB_CUSTOM, ack_handler, &err);

	if (valid_handler)
		nl_cb_set(cb, NL_CB_VALID, NL_CB_CUSTOM, valid_handler, valid_data);

	while (err > 0)
		err = nl_recvmsgs(drv->nl_handle, cb);
out: nl_cb_put(cb);
	nlmsg_free(msg);
	return err;
}

struct family_data {
	const char *group;
	int id;
};

static int family_handler(struct nl_msg *msg, void *arg)
{
	struct family_data *res = arg;
	struct nlattr *tb[CTRL_ATTR_MAX + 1];
	struct genlmsghdr *gnlh = nlmsg_data(nlmsg_hdr(msg));
	struct nlattr *mcgrp;
	int i;

	nla_parse(tb, CTRL_ATTR_MAX, genlmsg_attrdata(gnlh, 0),
		  genlmsg_attrlen(gnlh, 0), NULL);
	if (!tb[CTRL_ATTR_MCAST_GROUPS])
		return NL_SKIP;

	nla_for_each_nested(mcgrp, tb[CTRL_ATTR_MCAST_GROUPS], i) {
		struct nlattr *tb2[CTRL_ATTR_MCAST_GRP_MAX + 1];

		nla_parse(tb2, CTRL_ATTR_MCAST_GRP_MAX,
			  nla_data(mcgrp), nla_len(mcgrp), NULL);
		if (!tb2[CTRL_ATTR_MCAST_GRP_NAME] ||
		    !tb2[CTRL_ATTR_MCAST_GRP_ID] ||
		    strncmp(nla_data(tb2[CTRL_ATTR_MCAST_GRP_NAME]), res->group,
			    nla_len(tb2[CTRL_ATTR_MCAST_GRP_NAME])) != 0)
			continue;
		res->id = nla_get_u32(tb2[CTRL_ATTR_MCAST_GRP_ID]);
		break;
	};

	return 0;
}

static int nl_get_multicast_id(struct hfi_event_data *drv, const char *family,
			       const char *group)
{
	struct nl_msg *msg;
	int ret = -1;
	struct family_data res = { group, -ENOENT };

	msg = nlmsg_alloc();
	if (!msg)
		return -ENOMEM;
	genlmsg_put(msg, 0, 0, genl_ctrl_resolve(drv->nl_handle, "nlctrl"),
		    0, 0, CTRL_CMD_GETFAMILY, 0);
	NLA_PUT_STRING(msg, CTRL_ATTR_FAMILY_NAME, family);

	ret = send_and_recv_msgs(drv, msg, family_handler, &res);
	msg = NULL;
	if (ret == 0)
		ret = res.id;

nla_put_failure: nlmsg_free(msg);
	return ret;
}

/* Process HFI event */
struct perf_cap {
	int cpu;
	int perf;
	int eff;
};

/*
 * Detect different kinds of CPU HFI hint
 * "LPM". EFF == 255
 * "SUV". PERF == EFF == 0, suv bit set. Not supported for now.
 * "BAN". PERF == EFF == 0, suv bit not set.
 * "NOR".
 */
static char *update_one_cpu(struct perf_cap *perf_cap)
{
	if (perf_cap->cpu < 0)
		return NULL;

	if (!perf_cap->cpu) {
		cpumask_reset(CPUMASK_HFI);
		cpumask_reset(CPUMASK_HFI_BANNED);
	}

	if (perf_cap->eff == 255 * 4) {
		cpumask_add_cpu(perf_cap->cpu, CPUMASK_HFI);
		return "LPM";
	}
	if (!perf_cap->perf && !perf_cap->eff) {
		cpumask_add_cpu(perf_cap->cpu, CPUMASK_HFI_BANNED);
		return "BAN";
	}
	return "NOR";
}

static struct timespec hfi_timer;
static void hfi_time_start(void)
{
	clock_gettime(CLOCK_MONOTONIC, &hfi_timer);
}

static void hfi_time_stop(void)
{
	memset(&hfi_timer, 0, sizeof(hfi_timer));
}

unsigned long hfi_time_delta(void)
{
	static struct timespec tp1;

	clock_gettime(CLOCK_MONOTONIC, &tp1);
	unsigned long delta = 1000000000 * (tp1.tv_sec - hfi_timer.tv_sec) + tp1.tv_nsec - hfi_timer.tv_nsec;
	return delta;
}

int hfi_timeout_over(int timeout_ms)
{
	unsigned long timer = hfi_time_delta();

	if (!timer)
		return -1;

	/* hfi_time_delta() returns nano seconds */
	return ((timer / 1000000) > timeout_ms);
}

static void process_one_event(int first, int last, int nr)
{
	int held_nr;

	/* Need to update more CPUs */
	if (nr == 16 && last != get_max_online_cpu())
		return;

	if (cpumask_has_cpu(CPUMASK_HFI)) {
		/* Ignore duplicate event */
		if (cpumask_equal(CPUMASK_HFI_LAST, CPUMASK_HFI)) {
			lpmd_log_debug("\tDuplicated HFI LPM hints ignored\n\n");
			return;
		}
		lpmd_log_debug("\tDetect HFI LPM event\n");
		if (hfi_timeout == HFI_TIMEOUT_PERF) {
			lpmd_log_debug("\thfi_timeout: LPM event during PERF, start TIMER\n");
			hfi_timeout = HFI_TIMEOUT_TIMER;
			hfi_timeout_state_action(hfi_timeout);
			return;
		}

		/*
		 * Prefer keeping more CPUs in LP mode. Rather than compare LP set
		 * sizes (which cannot tell "the set shrank" from "the set moved to
		 * different cores", e.g. when a previously banned CPU becomes
		 * efficient), accumulate every CPU the HW has marked efficient into
		 * the held LP set and never drop CPUs until the set is released.
		 * The held set is tracked in CPUMASK_HFI_LP_HELD, which is grown
		 * only here (LPM events) - never by BANNED events, whose mask is not
		 * an LP set - and is released on a recover-to-perf event and on HFI
		 * timeout expiry (see hfi_timeout_state_action()).
		 */
		if (hfi_timeout == HFI_TIMEOUT_TIMER) {
			/*
			 * During the timeout the LP mask to apply is staged in
			 * CPUMASK_HFI_CACHED. Accumulate any newly-efficient CPUs so
			 * the grown LP set is applied once the timeout expires.
			 */
			lpmd_log_debug("\thfi_timeout: merging LP hint into cached LP mask\n");
			cpumask_or_copy(CPUMASK_HFI, CPUMASK_HFI_CACHED);
			return;
		}

		/*
		 * Accumulate any newly-efficient CPUs; never drop CPUs immediately.
		 * cpumask_or_copy() only writes CPUMASK_HFI_LP_HELD, so CPUMASK_HFI
		 * still holds this hint's LP set afterwards.
		 */
		held_nr = cpumask_nr_cpus(CPUMASK_HFI_LP_HELD);
		cpumask_or_copy(CPUMASK_HFI, CPUMASK_HFI_LP_HELD);

		/*
		 * If the held set grew, this hint added new efficient CPUs. Reset
		 * the shrink tracking and apply the accumulated (grown) LP set.
		 */
		if (cpumask_nr_cpus(CPUMASK_HFI_LP_HELD) != held_nr) {
			hfi_lp_shrink_count = 0;
			cpumask_copy(CPUMASK_HFI_LP_HELD, CPUMASK_HFI);
			cpumask_copy(CPUMASK_HFI, CPUMASK_HFI_LAST);
		} else if (cpumask_nr_cpus(CPUMASK_HFI) < held_nr) {
			/*
			 * The hint added no new efficient CPUs and is strictly smaller
			 * than the held set. Track it as a shrink candidate and only
			 * shrink once the same smaller set has been seen
			 * DEF_HFI_LP_SHRINK_COUNT times in a row, to avoid ping-ponging
			 * on a transient smaller hint.
			 */
			if (cpumask_equal(CPUMASK_HFI, CPUMASK_HFI_LP_SHRINK)) {
				hfi_lp_shrink_count++;
			} else {
				/* New candidate; start counting over */
				cpumask_copy(CPUMASK_HFI, CPUMASK_HFI_LP_SHRINK);
				hfi_lp_shrink_count = 1;
			}

			if (hfi_lp_shrink_count >= DEF_HFI_LP_SHRINK_COUNT) {
				lpmd_log_debug("\tLPM hint smaller for %d events, shrinking held LP set\n",
					       hfi_lp_shrink_count);
				hfi_lp_shrink_count = 0;
				cpumask_copy(CPUMASK_HFI, CPUMASK_HFI_LP_HELD);
				cpumask_copy(CPUMASK_HFI, CPUMASK_HFI_LAST);
			} else {
				lpmd_log_debug("\tSmaller LP hint (%d/%d), holding larger LP set\n",
					       hfi_lp_shrink_count, DEF_HFI_LP_SHRINK_COUNT);
				/* Hold: restore CPUMASK_HFI to the held (larger) set */
				cpumask_copy(CPUMASK_HFI_LP_HELD, CPUMASK_HFI);
				return;
			}
		} else {
			/* Same size, different cores: not a shrink, just hold */
			hfi_lp_shrink_count = 0;
			cpumask_copy(CPUMASK_HFI_LP_HELD, CPUMASK_HFI);
			return;
		}
	} else if (cpumask_has_cpu(CPUMASK_HFI_BANNED)) {
		cpumask_exclude_copy(CPUMASK_ONLINE, CPUMASK_HFI, CPUMASK_HFI_BANNED);
		/* Ignore duplicate event */
		if (cpumask_equal(CPUMASK_HFI_LAST, CPUMASK_HFI)) {
			lpmd_log_debug("\tDuplicated HFI BANNED hints ignored\n\n");
			return;
		}
		lpmd_log_debug("\tDetect HFI LPM event with banned CPUs\n");
		cpumask_copy(CPUMASK_HFI, CPUMASK_HFI_LAST);
	} else if (cpumask_has_cpu(CPUMASK_HFI_LAST)) {
		lpmd_log_debug("\tHFI LPM recover\n");
		/*
		 * Set flag to mark that we're going back to PERF during
		 * timeout running
		 */
		if (hfi_timeout == HFI_TIMEOUT_TIMER) {
			going_back_to_perf = true;
			return;
		}

//		 Don't override the DETECT_LPM_CPU_DEFAULT so it is auto recovered
		cpumask_copy(CPUMASK_ONLINE, CPUMASK_HFI);
		cpumask_reset(CPUMASK_HFI_LAST);
		/* Back to performance: release the held LP set for a fresh episode */
		cpumask_reset(CPUMASK_HFI_LP_HELD);
		hfi_lp_shrink_count = 0;

		/* Set timeout state to HFI PERF */
		if (hfi_timeout == HFI_TIMEOUT_LP)
			hfi_timeout = HFI_TIMEOUT_PERF;
	} else {
		/*
		 * No LP CPUs in this update and none in use from an earlier one:
		 * nothing changes. Firmware without LP hints (e.g. Alder Lake)
		 * sends only updates like this, so keep it out of the info log.
		 */
		lpmd_log_debug("\t\t\tHFI update without LP CPUs ignored\n");
		return;
	}

	/* Don't update the config states during timeout */
	if (hfi_timeout < HFI_TIMEOUT_TIMER)
		update_reason(UPDATE_HFI);
}

/* Action tied to a specific state in the hfi timeout state machine */
void hfi_timeout_state_action(int state)
{
	switch (state) {
	case HFI_TIMEOUT_TIMER:
		/* Start timer and polling */
		hfi_time_start();
		set_polling(DEF_POLLING_INTERVAL);
		/* Cache the LP cpumask to apply after the timeout finishes */
		cpumask_copy(CPUMASK_HFI, CPUMASK_HFI_CACHED);
		/*
		 * Writing something to CPUMASK_HFI_LAST is required so that the
		 * 'going to performance' event can be caught. In this case the
		 * LP cpumask is written there even though it's not applied and
		 * LPMD keeps using the performance cpumask.
		 */
		cpumask_copy(CPUMASK_HFI, CPUMASK_HFI_LAST);
		/*
		 * Save online cpumask to CPUMASK_HFI since this state assumes
		 * HFI is in performance mode, waiting to switch to LPM. In case
		 * an update happens due to state change this cpumask might be
		 * written to the current cgroup.
		 */
		cpumask_copy(CPUMASK_ONLINE, CPUMASK_HFI);
		break;
	case HFI_TIMEOUT_CACHED:
		cpumask_copy(CPUMASK_HFI_CACHED, CPUMASK_HFI);
		hfi_time_stop();
		reset_polling();
		update_reason(UPDATE_HFI);
		/*
		 * Timeout expired and the LP set is now applied: re-baseline the
		 * held LP set to what was just committed so subsequent smaller LP
		 * hints are held against it.
		 */
		cpumask_copy(CPUMASK_HFI, CPUMASK_HFI_LP_HELD);
		cpumask_copy(CPUMASK_HFI, CPUMASK_HFI_LAST);
		break;
	case HFI_TIMEOUT_FINAL:
		hfi_time_stop();
		reset_polling();
		going_back_to_perf = false;
		cpumask_copy(CPUMASK_ONLINE, CPUMASK_HFI);
		cpumask_reset(CPUMASK_HFI_LAST);
		/* Canceled back to performance: release the held LP set */
		cpumask_reset(CPUMASK_HFI_LP_HELD);
		hfi_lp_shrink_count = 0;
		break;
	case HFI_TIMEOUT_LP:
	case HFI_TIMEOUT_PERF:
	default:
		/* No action needed for these events - just gating for other states*/
		break;
	}
}

static void __handle_event(struct nlattr *cap, int *index,
			   int *offset, char *buf, struct perf_cap *perf_cap,
			   int *first_cpu, int *last_cpu, int *nr_cpus)
{
	switch (*index) {
	case 0:
		*offset += snprintf(buf + *offset, MAX_STR_LENGTH -
				    *offset, "\tCPU %3d: ", nla_get_u32(cap));
		perf_cap->cpu = nla_get_u32(cap);
		break;
	case 1:
		*offset += snprintf(buf + *offset, MAX_STR_LENGTH -
				    *offset, " PERF [%4d] ", nla_get_u32(cap));
		perf_cap->perf = nla_get_u32(cap);
		break;
	case 2:
		*offset += snprintf(buf + *offset, MAX_STR_LENGTH -
				    *offset, " EFF [%4d] ", nla_get_u32(cap));
		perf_cap->eff = nla_get_u32(cap);
		break;
	default:
		break;
	}
	*index += 1;

	if (*index == 3) {
		char *str;

		str = update_one_cpu(perf_cap);
		*offset += snprintf(buf + *offset, MAX_STR_LENGTH -
				    *offset, " TYPE [%s]", str);
		lpmd_log_debug("\t\t\t%s\n", buf);

		*index = 0;
		*offset = 0;

		if (*first_cpu == -1)
			*first_cpu = perf_cap->cpu;
		*last_cpu = perf_cap->cpu;
		*nr_cpus += 1;
	}
}

static int handle_event(struct nl_msg *n, void *arg)
{
	struct nlmsghdr *nlh = nlmsg_hdr(n);
	struct genlmsghdr *genlhdr = genlmsg_hdr(nlh);
	struct nlattr *attrs[THERMAL_GENL_ATTR_MAX + 1];
	struct nlattr *cap;
	struct perf_cap perf_cap;
	int first_cpu = -1, last_cpu = -1, nr_cpus = 0;
	int j, index = 0, offset = 0;
	char buf[MAX_STR_LENGTH];

	if (genlhdr->cmd != THERMAL_GENL_EVENT_CAPACITY_CHANGE)
		return 0;

	if (genlmsg_parse(nlh, 0, attrs, THERMAL_GENL_ATTR_MAX, NULL))
		return -1;

	perf_cap.eff = -1;
	perf_cap.perf = -1;
	perf_cap.cpu = -1;

	nla_for_each_nested(cap, attrs[THERMAL_GENL_ATTR_CAPACITY], j)
		__handle_event(cap, &index, &offset, buf, &perf_cap,
			       &first_cpu, &last_cpu, &nr_cpus);
	process_one_event(first_cpu, last_cpu, nr_cpus);

	return 0;
}

static int done;

int hfi_kill(void)
{
	nl_socket_free(drv.nl_handle);
	done = 1;
	return 0;
}

int hfi_update(void)
{
	int err = 0;

	while (!err)
		err = nl_recvmsgs(drv.nl_handle, drv.nl_cb);

	return 0;
}

int hfi_init(void)
{
	struct nl_sock *sock;
	struct nl_cb *cb;
	int mcast_id;

	cpumask_reset(CPUMASK_HFI_LAST);

	signal(SIGPIPE, SIG_IGN);

	sock = nl_socket_alloc();
	if (!sock) {
		lpmd_log_error("nl_socket_alloc failed\n");
		goto err_proc;
	}

	if (genl_connect(sock)) {
		lpmd_log_error("genl_connect(sk_event) failed\n");
		goto err_proc;
	}

	drv.nl_handle = sock;
	cb = nl_cb_alloc(NL_CB_DEFAULT);
	drv.nl_cb = cb;
	if (!drv.nl_cb) {
		lpmd_log_error("Failed to allocate netlink callbacks");
		goto err_proc;
	}

	mcast_id = nl_get_multicast_id(&drv, THERMAL_GENL_FAMILY_NAME,
				       THERMAL_GENL_EVENT_GROUP_NAME);
	if (mcast_id < 0) {
		lpmd_log_error("nl_get_multicast_id failed\n");
		goto err_proc;
	}

	if (nl_socket_add_membership(sock, mcast_id)) {
		lpmd_log_error("nl_socket_add_membership failed");
		goto err_proc;
	}

	nl_cb_set(cb, NL_CB_SEQ_CHECK, NL_CB_CUSTOM, seq_check_handler, &done);
	nl_cb_set(cb, NL_CB_VALID, NL_CB_CUSTOM, handle_event, NULL);

	nl_socket_set_nonblocking(sock);

	if (drv.nl_handle)
		return nl_socket_get_fd(drv.nl_handle);

err_proc: return -1;
}
