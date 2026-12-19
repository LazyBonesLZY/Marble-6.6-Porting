// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2020 Oplus. All rights reserved.
 * Marble 6.6 port: oplus_binder_strategy.ko module lifecycle.
 */

#define pr_fmt(fmt) "oplus_binder_strategy: " fmt

#include <linux/errno.h>
#include <linux/module.h>
#include <linux/tracepoint.h>

#include "obs_internal.h"

static int __init oplus_binder_strategy_init(void)
{
	struct proc_dir_entry *parent;
	int ret;

	/*
	 * Attach under oplus_bsp_sched_assist.ko's /proc/oplus_binder directory.
	 * Referencing marble_sa_binder_proc_dir() establishes a hard module
	 * dependency so oplus_bsp_sched_assist cannot unload beneath us.
	 */
	parent = marble_sa_binder_proc_dir();
	if (!parent) {
		pr_err("oplus_binder proc dir unavailable\n");
		return -ENODEV;
	}

	ret = oplus_binder_sched_init();
	if (ret) {
		pr_err("binder_sched init failed: %d\n", ret);
		return ret;
	}

	ret = oplus_trans_ctrl_init();
	if (ret) {
		pr_err("trans_ctrl init failed: %d\n", ret);
		goto err_sched;
	}

	ret = oplus_binder_sysfs_init(parent);
	if (ret) {
		pr_err("binder_sysfs init failed: %d\n", ret);
		goto err_trans;
	}

	pr_info("loaded\n");
	return 0;

err_trans:
	oplus_trans_ctrl_unregister_hooks();
	oplus_binder_sched_unregister_hooks();
	tracepoint_synchronize_unregister();
	oplus_trans_ctrl_cleanup();
	oplus_binder_sched_cleanup();
	return ret;

err_sched:
	oplus_binder_sched_unregister_hooks();
	tracepoint_synchronize_unregister();
	oplus_binder_sched_cleanup();
	return ret;
}

static void __exit oplus_binder_strategy_exit(void)
{
	/* Strict teardown order: proc entries, hooks + sync, then tables. */
	oplus_binder_sysfs_exit();
	oplus_trans_ctrl_unregister_hooks();
	oplus_binder_sched_unregister_hooks();
	tracepoint_synchronize_unregister();
	oplus_trans_ctrl_cleanup();
	oplus_binder_sched_cleanup();
	pr_info("unloaded\n");
}

module_init(oplus_binder_strategy_init);
module_exit(oplus_binder_strategy_exit);

MODULE_SOFTDEP("pre: sched-walt oplus_bsp_sched_assist");
MODULE_DESCRIPTION("Oplus Binder Strategy Vendor Hooks Driver (Marble 6.6)");
MODULE_LICENSE("GPL");
