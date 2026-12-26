// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2020-2022 Oplus. All rights reserved.
 * Marble 6.6 port: default-safe locking telemetry & opt-in OSQ tuning module.
 */

#define pr_fmt(fmt) "oplus_locking_strategy: " fmt

#include <linux/marble_sa.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/proc_fs.h>
#include <linux/sched.h>
#include <linux/tracepoint.h>

#include "locking_main.h"

/* Default off: zero behavioral change until explicitly enabled. */
unsigned int g_opt_enable;
unsigned int g_opt_debug;
bool g_opt_ready;

static DEFINE_MUTEX(lk_hook_lock);
static bool lk_initialized;
static bool lk_exiting;
static bool lk_lstat_hooked;
static bool lk_mutex_hooked;
static bool lk_rwsem_hooked;
static bool lk_futex_hooked;
static bool lk_sched_hooked;

static int locking_opt_sync_hooks_locked(void)
{
	unsigned int en = READ_ONCE(g_opt_enable);
	bool rel = krn_reliab_enabled();
	bool need_lstat = lk_initialized && !lk_exiting &&
			  ((en & (LK_MONITOR_ENABLE | LK_OSQ_ENABLE)) || rel);
	bool need_mutex = lk_initialized && !lk_exiting &&
			  (en & (LK_OSQ_ENABLE | LK_MONITOR_ENABLE));
	bool need_rwsem = lk_initialized && !lk_exiting &&
			  (en & (LK_OSQ_ENABLE | LK_MONITOR_ENABLE |
				 LK_RWSEM_ENABLE | LK_RWSEM_PRIORITY_ENABLE));
	bool need_futex = lk_initialized && !lk_exiting &&
			  (en & (LK_FUTEX_ENABLE | LK_MONITOR_ENABLE));
	bool need_sched = lk_initialized && !lk_exiting &&
			  (en & LK_SCHED_ENABLE);
	bool need_sync = false;
	int ret = 0;

	if (need_lstat && !lk_lstat_hooked) {
		ret = kern_lstat_register_hooks();
		if (ret)
			return ret;
		lk_lstat_hooked = true;
	} else if (!need_lstat && lk_lstat_hooked) {
		lk_lstat_hooked = false;
		kern_lstat_unregister_hooks();
		need_sync = true;
	}

	if (need_mutex && !lk_mutex_hooked) {
		ret = register_mutex_vendor_hooks();
		if (ret)
			goto out_sync;
		lk_mutex_hooked = true;
	} else if (!need_mutex && lk_mutex_hooked) {
		lk_mutex_hooked = false;
		unregister_mutex_vendor_hooks();
		need_sync = true;
	}

	if (need_rwsem && !lk_rwsem_hooked) {
		ret = register_rwsem_vendor_hooks();
		if (ret)
			goto out_sync;
		lk_rwsem_hooked = true;
	} else if (!need_rwsem && lk_rwsem_hooked) {
		lk_rwsem_hooked = false;
		unregister_rwsem_vendor_hooks();
		need_sync = true;
	}

	if (need_futex && !lk_futex_hooked) {
		ret = register_futex_vendor_hooks();
		if (ret)
			goto out_sync;
		lk_futex_hooked = true;
	} else if (!need_futex && lk_futex_hooked) {
		lk_futex_hooked = false;
		unregister_futex_vendor_hooks();
		need_sync = true;
	}

	if (need_sched && !lk_sched_hooked) {
		ret = sched_assist_locking_init();
		if (ret)
			goto out_sync;
		lk_sched_hooked = true;
	} else if (!need_sched && lk_sched_hooked) {
		lk_sched_hooked = false;
		sched_assist_locking_exit();
		need_sync = true;
	}

out_sync:
	if (need_sync)
		tracepoint_synchronize_unregister();
	return ret;
}

int locking_opt_sync_hooks(void)
{
	int ret;

	mutex_lock(&lk_hook_lock);
	ret = locking_opt_sync_hooks_locked();
	mutex_unlock(&lk_hook_lock);
	return ret;
}

int locking_opt_set_enable(unsigned int mask)
{
	unsigned int old;
	int ret;

	if (mask & ~LK_ENABLE_VALID_MASK)
		return -EINVAL;

	mutex_lock(&lk_hook_lock);
	if (lk_exiting) {
		mutex_unlock(&lk_hook_lock);
		return -ENODEV;
	}
	old = READ_ONCE(g_opt_enable);
	WRITE_ONCE(g_opt_enable, mask);
	ret = locking_opt_sync_hooks_locked();
	if (ret) {
		WRITE_ONCE(g_opt_enable, old);
		locking_opt_sync_hooks_locked();
	}
	mutex_unlock(&lk_hook_lock);
	return ret;
}

static int lk_enable_param_set(const char *val, const struct kernel_param *kp)
{
	unsigned int v;
	int ret;

	ret = kstrtouint(val, 0, &v);
	if (ret)
		return ret;
	if (v & ~LK_ENABLE_VALID_MASK)
		return -EINVAL;

	mutex_lock(&lk_hook_lock);
	if (lk_exiting) {
		mutex_unlock(&lk_hook_lock);
		return -ENODEV;
	}
	if (!lk_initialized) {
		WRITE_ONCE(g_opt_enable, v);
		mutex_unlock(&lk_hook_lock);
		return 0;
	}
	{
		unsigned int old = READ_ONCE(g_opt_enable);

		WRITE_ONCE(g_opt_enable, v);
		ret = locking_opt_sync_hooks_locked();
		if (ret) {
			WRITE_ONCE(g_opt_enable, old);
			locking_opt_sync_hooks_locked();
		}
	}
	mutex_unlock(&lk_hook_lock);
	return ret;
}

static const struct kernel_param_ops lk_enable_param_ops = {
	.set = lk_enable_param_set,
	.get = param_get_uint,
};

module_param_cb(locking_enable, &lk_enable_param_ops, &g_opt_enable, 0660);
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

	ret = kern_lstat_create_procs();
	if (ret)
		goto err_sa_free;

	ret = lk_sysfs_init();
	if (ret)
		goto err_lstat_procs;

	ret = rwsem_priority_create_procs();
	if (ret)
		goto err_sysfs;

	ret = krn_reliab_init();
	if (ret)
		goto err_rwsem_prio_procs;

	mutex_lock(&lk_hook_lock);
	lk_exiting = false;
	lk_initialized = true;
	ret = locking_opt_sync_hooks_locked();
	if (ret) {
		lk_exiting = true;
		lk_initialized = false;
		locking_opt_sync_hooks_locked();
		mutex_unlock(&lk_hook_lock);
		goto err_reliab;
	}
	mutex_unlock(&lk_hook_lock);

	smp_store_release(&g_opt_ready, true);
	pr_info("loaded (default g_opt_enable=0x%x)\n", READ_ONCE(g_opt_enable));
	return 0;

err_reliab:
	krn_reliab_remove_procs();
	krn_reliab_exit();
err_rwsem_prio_procs:
	rwsem_priority_remove_procs();
err_sysfs:
	lk_sysfs_exit();
err_lstat_procs:
	kern_lstat_remove_procs();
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
	rwsem_priority_remove_procs();
	lk_sysfs_exit();
	kern_lstat_remove_procs();

	/* 3. Unregister any lazily-activated hooks/tracepoints and sync. */
	mutex_lock(&lk_hook_lock);
	lk_exiting = true;
	lk_initialized = false;
	locking_opt_sync_hooks_locked();
	mutex_unlock(&lk_hook_lock);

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
