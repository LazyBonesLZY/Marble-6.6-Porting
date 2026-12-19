// SPDX-License-Identifier: GPL-2.0-only
/*
 * Marble P1 /proc/sys/fbg/ sysctl controls (Linux 6.6 ctl_table ABI).
 */
#include <linux/hrtimer.h>
#include <linux/sysctl.h>
#include "fbg_internal.h"

#define FBG_INPUT_BOOST_TIMEOUT_NS	(1500ULL * NSEC_PER_MSEC)

static unsigned int sysctl_fbg_enabled = 1;
static unsigned int sysctl_fbg_debug;
static unsigned int sysctl_fbg_slide;
static unsigned int sysctl_fbg_input;
static unsigned int sysctl_fbg_stage;
static char sysctl_fbg_fps_data[64] = "60,3,4,4,400,600";

static unsigned int fbg_zero;
static unsigned int fbg_one = 1;
static struct hrtimer fbg_input_timer;
static struct ctl_table_header *fbg_sysctl_hdr;

u32 fbg_sysctl_enabled(void) { return READ_ONCE(sysctl_fbg_enabled); }
u32 fbg_sysctl_debug(void) { return READ_ONCE(sysctl_fbg_debug); }
u32 fbg_sysctl_slide(void) { return READ_ONCE(sysctl_fbg_slide); }
u32 fbg_sysctl_input(void) { return READ_ONCE(sysctl_fbg_input); }

static enum hrtimer_restart fbg_input_timeout(struct hrtimer *timer)
{
	WRITE_ONCE(sysctl_fbg_input, 0);
	return HRTIMER_NORESTART;
}

static int fbg_slide_handler(struct ctl_table *table, int write,
			     void *buffer, size_t *lenp, loff_t *ppos)
{
	int ret = proc_dointvec_minmax(table, write, buffer, lenp, ppos);

	if (!ret && write && READ_ONCE(sysctl_fbg_slide)) {
		hrtimer_try_to_cancel(&fbg_input_timer);
		WRITE_ONCE(sysctl_fbg_input, 0);
	}
	return ret;
}

static int fbg_input_handler(struct ctl_table *table, int write,
			     void *buffer, size_t *lenp, loff_t *ppos)
{
	int ret = proc_dointvec_minmax(table, write, buffer, lenp, ppos);

	if (!ret && write) {
		if (READ_ONCE(sysctl_fbg_input))
			hrtimer_start(&fbg_input_timer,
				      ns_to_ktime(FBG_INPUT_BOOST_TIMEOUT_NS),
				      HRTIMER_MODE_REL);
		else
			hrtimer_try_to_cancel(&fbg_input_timer);
	}
	return ret;
}

static int fbg_fps_data_handler(struct ctl_table *table, int write,
				void *buffer, size_t *lenp, loff_t *ppos)
{
	return proc_dostring(table, write, buffer, lenp, ppos);
}

static struct ctl_table fbg_ctl_table[] = {
	{
		.procname = "frame_boost_enabled",
		.data = &sysctl_fbg_enabled,
		.maxlen = sizeof(unsigned int),
		.mode = 0664,
		.proc_handler = proc_dointvec_minmax,
		.extra1 = &fbg_zero,
		.extra2 = &fbg_one,
	},
	{
		.procname = "frame_boost_debug",
		.data = &sysctl_fbg_debug,
		.maxlen = sizeof(unsigned int),
		.mode = 0664,
		.proc_handler = proc_dointvec_minmax,
		.extra1 = &fbg_zero,
		.extra2 = &fbg_one,
	},
	{
		.procname = "slide_boost_enabled",
		.data = &sysctl_fbg_slide,
		.maxlen = sizeof(unsigned int),
		.mode = 0664,
		.proc_handler = fbg_slide_handler,
		.extra1 = &fbg_zero,
		.extra2 = &fbg_one,
	},
	{
		.procname = "input_boost_enabled",
		.data = &sysctl_fbg_input,
		.maxlen = sizeof(unsigned int),
		.mode = 0664,
		.proc_handler = fbg_input_handler,
		.extra1 = &fbg_zero,
		.extra2 = &fbg_one,
	},
	{
		.procname = "frame_boost_stage_enabled",
		.data = &sysctl_fbg_stage,
		.maxlen = sizeof(unsigned int),
		.mode = 0664,
		.proc_handler = proc_dointvec_minmax,
		.extra1 = &fbg_zero,
		.extra2 = &fbg_one,
	},
	{
		.procname = "frame_boost_fps_data",
		.data = sysctl_fbg_fps_data,
		.maxlen = sizeof(sysctl_fbg_fps_data),
		.mode = 0664,
		.proc_handler = fbg_fps_data_handler,
	},
	{}
};

int fbg_sysctl_init(void)
{
	hrtimer_init(&fbg_input_timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
	fbg_input_timer.function = fbg_input_timeout;
	fbg_sysctl_hdr = register_sysctl("fbg", fbg_ctl_table);
	return fbg_sysctl_hdr ? 0 : -ENOMEM;
}

void fbg_sysctl_exit(void)
{
	if (fbg_sysctl_hdr) {
		unregister_sysctl_table(fbg_sysctl_hdr);
		fbg_sysctl_hdr = NULL;
	}
	hrtimer_cancel(&fbg_input_timer);
}
