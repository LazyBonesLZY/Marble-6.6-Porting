// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2018-2020 Oplus. All rights reserved.
 * Marble Linux 6.6 port: uses android_vh_update_unmapped_area_info and
 * android_vh_exit_mm (zero missing vendor hooks, zero android_debug_symbols).
 */
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <trace/hooks/mm.h>

#include "gloom_common.h"
#include "reserve_area.h"
#include "va_feature_hash.h"
#include "va_feature_node.h"

static DEFINE_MUTEX(gloom_hooks_lock);
static bool gloom_hooks_registered;
static bool gloom_hooks_exiting;

static void vh_update_unmapped_area_info(void *data,
					 struct vm_unmapped_area_info *info)
{
	if (likely(!test_thread_flag(TIF_32BIT)) || !current->mm || !info)
		return;
	get_unmapped_area_exclude_reserved_zone_handler(data, current->mm, info);
}

static int register_gloom_vendor_hooks(void)
{
	int ret;

	ret = register_trace_android_vh_update_unmapped_area_info(
		vh_update_unmapped_area_info, NULL);
	if (ret) {
		pr_err("Failed to register android_vh_update_unmapped_area_info: %d\n", ret);
		return ret;
	}
	ret = register_trace_android_vh_exit_mm(exit_mm_handler, NULL);
	if (ret) {
		unregister_trace_android_vh_update_unmapped_area_info(
			vh_update_unmapped_area_info, NULL);
		tracepoint_synchronize_unregister();
		pr_err("Failed to register android_vh_exit_mm: %d\n", ret);
		return ret;
	}
	return 0;
}

static void unregister_gloom_vendor_hooks(void)
{
	unregister_trace_android_vh_exit_mm(exit_mm_handler, NULL);
	unregister_trace_android_vh_update_unmapped_area_info(
		vh_update_unmapped_area_info, NULL);
	tracepoint_synchronize_unregister();
}

int gloom_ensure_vendor_hooks(void);
int gloom_ensure_vendor_hooks(void)
{
	int ret = 0;

	if (likely(smp_load_acquire(&gloom_hooks_registered)))
		return 0;

	mutex_lock(&gloom_hooks_lock);
	if (gloom_hooks_exiting) {
		ret = -ENODEV;
	} else if (!gloom_hooks_registered) {
		ret = register_gloom_vendor_hooks();
		if (!ret)
			smp_store_release(&gloom_hooks_registered, true);
	}
	mutex_unlock(&gloom_hooks_lock);
	return ret;
}

static int __init oplus_gloom_init(void)
{
	int ret;

	ret = pid_va_feature_hash_init();
	if (ret)
		return ret;
	ret = oplus_gloom_proc_init();
	if (ret) {
		pid_va_feature_hash_deinit();
		return ret;
	}
	pr_info("oplus_bsp_gloom initialized (6.6 native hooks, lazy registration)\n");
	return 0;
}

static void __exit oplus_gloom_exit(void)
{
	oplus_gloom_proc_deinit();
	mutex_lock(&gloom_hooks_lock);
	gloom_hooks_exiting = true;
	if (gloom_hooks_registered) {
		WRITE_ONCE(gloom_hooks_registered, false);
		unregister_gloom_vendor_hooks();
	}
	mutex_unlock(&gloom_hooks_lock);
	pid_va_feature_hash_deinit();
	pr_info("oplus_bsp_gloom exited cleanly\n");
}

module_init(oplus_gloom_init);
module_exit(oplus_gloom_exit);

MODULE_SOFTDEP("pre: oplus_bsp_mm_osvelte");
MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("OPlus Gloom VA reservation and anti-fragmentation");
