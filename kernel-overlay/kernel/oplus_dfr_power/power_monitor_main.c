// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPlus standby power monitoring aggregator for Marble 6.6.165.
 */
#define pr_fmt(fmt) "oplus_power_monitor: " fmt

#include <linux/module.h>
#include <linux/proc_fs.h>
#include <linux/uidgid.h>

#include "oplus_dfr_power_internal.h"

static struct proc_dir_entry *g_oplus_lpm_dir;

struct proc_dir_entry *pm_get_oplus_lpm_dir(void)
{
	return g_oplus_lpm_dir;
}

static int __init oplus_power_monitor_init(void)
{
	int ret;

	g_oplus_lpm_dir = proc_mkdir("oplus_lpm", NULL);
	if (!g_oplus_lpm_dir)
		return -ENOMEM;

	ret = pm_irq_wakeup_hook_init();
	if (ret)
		goto err_lpm;

	ret = pm_alarmtimer_hook_init();
	if (ret)
		goto err_irq;

	ret = pm_netlink_hook_init();
	if (ret)
		goto err_alarm;

	ret = pm_subsys_sleepmon_init();
	if (ret)
		goto err_nl_hook;

	ret = pm_power_diag_init();
	if (ret)
		goto err_sleepmon;

	ret = pm_procs_load_init();
	if (ret)
		goto err_diag;

	ret = pm_standby_netlink_init();
	if (ret)
		goto err_procs;

	pr_info("initialized successfully\n");
	return 0;

err_procs:
	pm_procs_load_exit();
err_diag:
	pm_power_diag_exit();
err_sleepmon:
	pm_subsys_sleepmon_exit();
err_nl_hook:
	pm_netlink_hook_exit();
err_alarm:
	pm_alarmtimer_hook_exit();
err_irq:
	pm_irq_wakeup_hook_exit();
err_lpm:
	proc_remove(g_oplus_lpm_dir);
	g_oplus_lpm_dir = NULL;
	return ret;
}

static void __exit oplus_power_monitor_exit(void)
{
	pm_standby_netlink_exit();
	pm_procs_load_exit();
	pm_power_diag_exit();
	pm_subsys_sleepmon_exit();
	pm_netlink_hook_exit();
	pm_alarmtimer_hook_exit();
	pm_irq_wakeup_hook_exit();
	proc_remove(g_oplus_lpm_dir);
	g_oplus_lpm_dir = NULL;
	pr_info("exited\n");
}

module_init(oplus_power_monitor_init);
module_exit(oplus_power_monitor_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("OPlus standby power monitor stack for Marble 6.6");
