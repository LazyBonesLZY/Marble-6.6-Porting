// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2020-2022 Oplus. All rights reserved.
 * Marble 6.6 port: default-safe locking telemetry & opt-in OSQ tuning module.
 */

#define pr_fmt(fmt) "oplus_locking_strategy: " fmt

#include <linux/marble_sa.h>
#include <linux/module.h>
#include <linux/proc_fs.h>
#include <linux/sched.h>
#include <linux/tracepoint.h>

#include "locking_main.h"

/* Default off: zero behavioral change until explicitly enabled. */
unsigned int g_opt_enable;
unsigned int g_opt_debug;
bool g_opt_ready;

module_param_named(locking_enable, g_opt_enable, uint, 0660);
MODULE_PARM_DESC(locking_enable,
		 "Opt-in locking feature bitmask (default 0 = disabled)");
module_param_named(locking_debug, g_opt_debug, uint, 0660);
MODULE_PARM_DESC(locking_debug,
		 "Debug logging bitmask (default 0 = disabled)");

struct proc_dir_entry *lk_proc_create_file(const char *path, umode_t mode,
					   const struct proc_ops *ops,
					   void *data)
{
	struct proc_dir_entry *p;

	p = proc_create_data(path, mode, NULL, ops, data);
	if (p)
		proc_set_user(p, GLOBAL_ROOT_UID, LK_SYSTEM_GID);
	return p;
}

struct proc_dir_entry *lk_proc_create_dir(const char *path, umode_t mode)
{
	struct proc_dir_entry *dir;

	dir = proc_mkdir_mode(path, mode, NULL);
	if (dir)
		proc_set_user(dir, GLOBAL_ROOT_UID, LK_SYSTEM_GID);
	return dir;
}

static int __init locking_opt_init(void)
{
	int ret;

	/* Guarantee sched-walt is initialized before adding under /proc/oplus_locking. */
	if (!marble_walt_sa_ready()) {
		pr_err("sched-walt not ready\n");
		return -ENODEV;
	}

	g_opt_enable &= LK_ENABLE_VALID_MASK;
	g_opt_debug &= LK_DEBUG_VALID_MASK;

	ret = kern_lstat_init_state();
	if (ret)
		return ret;

	ret = mutex_osq_alloc();
	if (ret)
		goto err_lstat_free;

	ret = rwsem_osq_alloc();
	if (ret)
		goto err_mutex_free;

	ret = futex_stats_alloc();
	if (ret)
		goto err_rwsem_free;

	ret = sched_assist_locking_alloc();
	if (ret)
		goto err_futex_free;

	ret = kern_lstat_register_hooks();
	if (ret)
		goto err_sa_free;

	ret = register_mutex_vendor_hooks();
	if (ret)
		goto err_lstat_hooks;

	ret = register_rwsem_vendor_hooks();
	if (ret)
		goto err_mutex_hooks;

	ret = register_futex_vendor_hooks();
	if (ret)
		goto err_rwsem_hooks;

	ret = sched_assist_locking_init();
	if (ret)
		goto err_futex_hooks;

	ret = kern_lstat_create_procs();
	if (ret)
		goto err_sa_hooks;

	ret = lk_sysfs_init();
	if (ret)
		goto err_lstat_procs;

	ret = krn_reliab_init();
	if (ret)
		goto err_sysfs;

	smp_store_release(&g_opt_ready, true);
	pr_info("loaded (default g_opt_enable=0x%x)\n", READ_ONCE(g_opt_enable));
	return 0;

err_sysfs:
	lk_sysfs_exit();
err_lstat_procs:
	kern_lstat_remove_procs();
err_sa_hooks:
	sched_assist_locking_exit();
err_futex_hooks:
	unregister_futex_vendor_hooks();
err_rwsem_hooks:
	unregister_rwsem_vendor_hooks();
err_mutex_hooks:
	unregister_mutex_vendor_hooks();
err_lstat_hooks:
	kern_lstat_unregister_hooks();
	tracepoint_synchronize_unregister();
err_sa_free:
	sched_assist_locking_free();
err_futex_free:
	futex_stats_free();
err_rwsem_free:
	rwsem_osq_free();
err_mutex_free:
	mutex_osq_free();
err_lstat_free:
	kern_lstat_free();
	return ret;
}

static void __exit locking_opt_exit(void)
{
	/* 1. Stop new feature work immediately. */
	WRITE_ONCE(g_opt_enable, 0);
	smp_store_release(&g_opt_ready, false);

	/* 2. Remove proc entries first so no new userspace calls enter. */
	krn_reliab_remove_procs();
	lk_sysfs_exit();
	kern_lstat_remove_procs();

	/* 3. Unregister all hooks/tracepoints and wait for active probes. */
	sched_assist_locking_exit();
	unregister_futex_vendor_hooks();
	unregister_rwsem_vendor_hooks();
	unregister_mutex_vendor_hooks();
	kern_lstat_unregister_hooks();
	tracepoint_synchronize_unregister();

	/* 4. Final cleanup and free memory. */
	krn_reliab_exit();
	sched_assist_locking_free();
	futex_stats_free();
	rwsem_osq_free();
	mutex_osq_free();
	kern_lstat_free();
}

module_init(locking_opt_init);
module_exit(locking_opt_exit);

MODULE_SOFTDEP("pre: sched-walt oplus_bsp_sched_assist");
MODULE_DESCRIPTION("Oplus Locking Strategy Telemetry and Opt-in Tuning Driver");
MODULE_LICENSE("GPL v2");
