// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2019-2021 Oplus. All rights reserved.
 *
 * Marble (SM7475) Linux 6.6 port:
 * - Always exposes /proc/shell-temp (0664 root:system) and registers tripless
 *   virtual sensor zones shell_front, shell_frame, shell_back even without DT.
 * - Seeds zone temperatures from real Marble thermal zones until horae writes
 *   values via /proc/shell-temp.
 * - Pure sensor zones only (zero trips, no cooling device binding). Never
 *   disables or bypasses mi_thermal_interface.
 */

#define pr_fmt(fmt) "%s:%s " fmt, KBUILD_MODNAME, __func__

#include <linux/atomic.h>
#include <linux/err.h>
#include <linux/init.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/limits.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/suspend.h>
#include <linux/thermal.h>
#include <linux/types.h>
#include <linux/uaccess.h>
#include <linux/uidgid.h>
#include <linux/workqueue.h>

#include "horae_shell_temp.h"

#define ANDROID_SYSTEM_GID		1000
#define HORAE_PROC_NAME			"shell-temp"
#define HORAE_BUF_LEN			128
#define HORAE_SEED_POLL_MS		5000
#define HORAE_SEED_IDLE_POLL_MS		30000
#define SHELL_DEFAULT_TEMP_MC		25000
#define SHELL_TEMP_MIN_MC		(-40000)
#define SHELL_TEMP_MAX_MC		150000

enum {
	SHELL_FRONT = 0,
	SHELL_FRAME,
	SHELL_BACK,
	SHELL_MAX,
};

struct horae_shell_zone {
	struct thermal_zone_device *tzd;
	const char *name;
	int shell_id;
};

static const char *const shell_zone_names[SHELL_MAX] = {
	[SHELL_FRONT] = "shell_front",
	[SHELL_FRAME] = "shell_frame",
	[SHELL_BACK]  = "shell_back",
};

/*
 * Candidate real Marble/SM7475 skin/board/ambient thermal zones used solely
 * to seed virtual shell zones before horae provides explicit values. Never
 * includes our own shell_front/shell_frame/shell_back names.
 */
static const char *const marble_seed_candidates[] = {
	"quiet-therm",
	"skin-msm-therm",
	"quiet_therm",
	"conn-therm",
	"skin-therm",
	"skin_therm",
	"chg-skin-therm",
	"xo-therm",
	"xo_therm",
	"battery",
	"batt-therm",
	"batt_therm",
	"sys-therm-0",
	"sys-therm-1",
	"sys_therm1",
	"sys_therm2",
	"pa-therm-0",
	"pa_therm0",
	"board-therm",
	"cpuss-0-usr",
	"gpuss-0-usr",
	"gpuss-1-usr",
	"cpu-0-0-usr",
	"cpu-1-0-usr",
	"aoss-0-usr",
	"ddr-usr",
	"quiet-therm-adc",
	"skin-msm-therm-adc",
	"xo-therm-adc",
	"usb-therm",
	"flash-therm",
	"camera-therm",
	"wifi-therm",
	"wls-therm",
	"cpu-0-0",
	"cpu-1-0",
	"cpuss-0",
	"gpuss-0",
	"gpuss-1",
	"aoss-0",
	"ddr",
};

static DEFINE_SPINLOCK(horae_lock);
static int shell_temp[SHELL_MAX] = {
	SHELL_DEFAULT_TEMP_MC,
	SHELL_DEFAULT_TEMP_MC,
	SHELL_DEFAULT_TEMP_MC,
};
static bool horae_written[SHELL_MAX];
static struct horae_shell_zone shell_zones[SHELL_MAX];
static struct proc_dir_entry *shell_proc_entry;
static struct delayed_work horae_seed_work;
static atomic_t horae_exiting = ATOMIC_INIT(0);
static atomic_t horae_suspended = ATOMIC_INIT(0);
static const char *last_seed_source;

static const struct thermal_zone_params shell_tzp = {
	.no_hwmon = true,
};

static int horae_max_shell_temp(void)
{
	int temp = INT_MIN;
	int index;
	unsigned long flags;

	spin_lock_irqsave(&horae_lock, flags);
	for (index = 0; index < SHELL_MAX; index++) {
		if (shell_temp[index] > temp)
			temp = shell_temp[index];
	}
	spin_unlock_irqrestore(&horae_lock, flags);

	return temp == INT_MIN ? SHELL_DEFAULT_TEMP_MC : temp;
}

int get_current_shell_temp(void)
{
	return horae_max_shell_temp();
}
EXPORT_SYMBOL_GPL(get_current_shell_temp);

int get_current_temp(void)
{
	return horae_max_shell_temp();
}
EXPORT_SYMBOL(get_current_temp);

static int horae_get_shell_temp(struct thermal_zone_device *tz, int *temp)
{
	struct horae_shell_zone *hsz;
	unsigned long flags;

	if (!tz || !temp)
		return -EINVAL;

	hsz = thermal_zone_device_priv(tz);
	if (!hsz || hsz->shell_id < 0 || hsz->shell_id >= SHELL_MAX)
		return -EINVAL;

	spin_lock_irqsave(&horae_lock, flags);
	*temp = shell_temp[hsz->shell_id];
	spin_unlock_irqrestore(&horae_lock, flags);

	return 0;
}

/*
 * Non-const because 6.6 thermal_zone_device_register_with_trips() fills in
 * ops->critical when NULL.
 */
static struct thermal_zone_device_ops shell_thermal_zone_ops = {
	.get_temp = horae_get_shell_temp,
};

static bool horae_all_written(void)
{
	bool all = true;
	int i;
	unsigned long flags;

	spin_lock_irqsave(&horae_lock, flags);
	for (i = 0; i < SHELL_MAX; i++) {
		if (!horae_written[i]) {
			all = false;
			break;
		}
	}
	spin_unlock_irqrestore(&horae_lock, flags);

	return all;
}

static bool horae_read_seed_temp(int *out_temp, const char **out_name)
{
	size_t i;

	for (i = 0; i < ARRAY_SIZE(marble_seed_candidates); i++) {
		const char *name = marble_seed_candidates[i];
		struct thermal_zone_device *tz;
		int temp = 0;
		int ret;

		tz = thermal_zone_get_zone_by_name(name);
		if (IS_ERR(tz))
			continue;

		ret = thermal_zone_get_temp(tz, &temp);
		if (ret)
			continue;

		if (temp < SHELL_TEMP_MIN_MC || temp > SHELL_TEMP_MAX_MC)
			continue;

		*out_temp = temp;
		*out_name = name;
		return true;
	}

	return false;
}

static void horae_seed_once(void)
{
	const char *src = NULL;
	unsigned long flags;
	int seed_temp = 0;
	int i;

	if (horae_all_written())
		return;

	if (!horae_read_seed_temp(&seed_temp, &src))
		return;

	spin_lock_irqsave(&horae_lock, flags);
	for (i = 0; i < SHELL_MAX; i++) {
		if (!horae_written[i])
			shell_temp[i] = seed_temp;
	}
	spin_unlock_irqrestore(&horae_lock, flags);

	if (READ_ONCE(last_seed_source) != src) {
		WRITE_ONCE(last_seed_source, src);
		pr_info("seeding virtual shell zones from %s (%d mC)\n",
			src, seed_temp);
	}
}

static void horae_seed_work_fn(struct work_struct *work)
{
	unsigned int next_ms;

	if (atomic_read(&horae_exiting) || atomic_read(&horae_suspended))
		return;

	horae_seed_once();

	if (!atomic_read(&horae_exiting) && !atomic_read(&horae_suspended) &&
	    !horae_all_written()) {
		next_ms = READ_ONCE(last_seed_source) ?
			  HORAE_SEED_IDLE_POLL_MS : HORAE_SEED_POLL_MS;
		queue_delayed_work(system_power_efficient_wq, &horae_seed_work,
				   msecs_to_jiffies(next_ms));
	}
}

static int horae_pm_notify(struct notifier_block *nb, unsigned long mode,
			   void *unused)
{
	switch (mode) {
	case PM_SUSPEND_PREPARE:
		atomic_set(&horae_suspended, 1);
		cancel_delayed_work_sync(&horae_seed_work);
		break;
	case PM_POST_SUSPEND:
		atomic_set(&horae_suspended, 0);
		if (!atomic_read(&horae_exiting) && !horae_all_written())
			queue_delayed_work(system_power_efficient_wq,
					   &horae_seed_work,
					   msecs_to_jiffies(HORAE_SEED_IDLE_POLL_MS));
		break;
	default:
		break;
	}
	return NOTIFY_DONE;
}

static struct notifier_block horae_pm_nb = {
	.notifier_call = horae_pm_notify,
};

static ssize_t proc_shell_write(struct file *filp, const char __user *buf,
				size_t count, loff_t *pos)
{
	char tmp[HORAE_BUF_LEN];
	char *trimmed;
	char extra;
	int index_in;
	int temp;
	unsigned long flags;

	if (count == 0)
		return 0;

	if (count >= HORAE_BUF_LEN)
		return -EINVAL;

	if (copy_from_user(tmp, buf, count))
		return -EFAULT;

	tmp[count] = '\0';
	trimmed = strim(tmp);
	if (*trimmed == '\0')
		return -EINVAL;

	if (sscanf(trimmed, "%d %d %c", &index_in, &temp, &extra) != 2)
		return -EINVAL;

	if (index_in < 0 || index_in >= SHELL_MAX)
		return -EINVAL;

	if (temp < SHELL_TEMP_MIN_MC || temp > SHELL_TEMP_MAX_MC)
		return -ERANGE;

	spin_lock_irqsave(&horae_lock, flags);
	shell_temp[index_in] = temp;
	horae_written[index_in] = true;
	spin_unlock_irqrestore(&horae_lock, flags);

	return count;
}

static int proc_shell_show(struct seq_file *m, void *v)
{
	seq_printf(m, "%d\n", horae_max_shell_temp());
	return 0;
}

static int proc_shell_open(struct inode *inode, struct file *file)
{
	return single_open(file, proc_shell_show, NULL);
}

static const struct proc_ops proc_shell_fops = {
	.proc_open    = proc_shell_open,
	.proc_write   = proc_shell_write,
	.proc_read    = seq_read,
	.proc_release = single_release,
	.proc_lseek   = seq_lseek,
};

static const struct of_device_id horae_shell_of_match[] = {
	{ .compatible = "oplus,shell-temp" },
	{},
};
MODULE_DEVICE_TABLE(of, horae_shell_of_match);

static int horae_shell_probe(struct platform_device *pdev)
{
	struct device_node *dev_node = pdev->dev.of_node;
	int i;

	if (!dev_node || !of_device_is_available(dev_node))
		return -ENODEV;

	/*
	 * Core shell_front/shell_frame/shell_back zones are registered in
	 * horae_shell_init() so they exist even without DT nodes; just bind
	 * matching optional DT nodes without duplicating zones.
	 */
	for (i = 0; i < SHELL_MAX; i++) {
		if (!strcmp(dev_node->name, shell_zone_names[i])) {
			platform_set_drvdata(pdev, &shell_zones[i]);
			return 0;
		}
	}

	dev_info(&pdev->dev, "ignoring unknown oplus,shell-temp node %s\n",
		 dev_node->name);
	return 0;
}

static int horae_shell_remove(struct platform_device *pdev)
{
	platform_set_drvdata(pdev, NULL);
	return 0;
}

static struct platform_driver horae_shell_platdrv = {
	.driver = {
		.name		= "horae-shell-temp",
		.owner		= THIS_MODULE,
		.of_match_table	= horae_shell_of_match,
	},
	.probe	= horae_shell_probe,
	.remove	= horae_shell_remove,
};

static void horae_unregister_zones(void)
{
	int i;

	for (i = SHELL_MAX - 1; i >= 0; i--) {
		if (shell_zones[i].tzd) {
			thermal_zone_device_unregister(shell_zones[i].tzd);
			shell_zones[i].tzd = NULL;
		}
	}
}

static int __init horae_shell_init(void)
{
	int i, ret;

	atomic_set(&horae_exiting, 0);
	atomic_set(&horae_suspended, 0);
	INIT_DEFERRABLE_WORK(&horae_seed_work, horae_seed_work_fn);

	/* Seed from real Marble sensors before exposing virtual zones. */
	horae_seed_once();

	shell_proc_entry = proc_create(HORAE_PROC_NAME, 0664, NULL,
				       &proc_shell_fops);
	if (!shell_proc_entry) {
		pr_err("failed to create /proc/%s\n", HORAE_PROC_NAME);
		return -ENOMEM;
	}
	proc_set_user(shell_proc_entry, GLOBAL_ROOT_UID,
		      KGIDT_INIT(ANDROID_SYSTEM_GID));

	for (i = 0; i < SHELL_MAX; i++) {
		struct thermal_zone_device *tzd;

		shell_zones[i].name = shell_zone_names[i];
		shell_zones[i].shell_id = i;
		tzd = thermal_zone_device_register_with_trips(
			shell_zone_names[i], NULL, 0, 0, &shell_zones[i],
			&shell_thermal_zone_ops, &shell_tzp, 0, 0);
		if (IS_ERR(tzd)) {
			ret = PTR_ERR(tzd);
			pr_err("failed to register thermal zone %s: %d\n",
			       shell_zone_names[i], ret);
			goto err_unreg_zones;
		}
		shell_zones[i].tzd = tzd;
		thermal_zone_device_enable(tzd);
	}

	ret = platform_driver_register(&horae_shell_platdrv);
	if (ret) {
		pr_err("failed to register horae shell platform driver: %d\n",
		       ret);
		goto err_unreg_zones;
	}

	ret = register_pm_notifier(&horae_pm_nb);
	if (ret) {
		pr_err("failed to register pm notifier: %d\n", ret);
		goto err_unreg_platdrv;
	}

	if (!horae_all_written()) {
		unsigned int init_ms = READ_ONCE(last_seed_source) ?
				       HORAE_SEED_IDLE_POLL_MS : HORAE_SEED_POLL_MS;
		queue_delayed_work(system_power_efficient_wq, &horae_seed_work,
				   msecs_to_jiffies(init_ms));
	}

	return 0;

err_unreg_platdrv:
	platform_driver_unregister(&horae_shell_platdrv);
err_unreg_zones:
	atomic_set(&horae_exiting, 1);
	proc_remove(shell_proc_entry);
	shell_proc_entry = NULL;
	horae_unregister_zones();
	cancel_delayed_work_sync(&horae_seed_work);
	return ret;
}

static void __exit horae_shell_exit(void)
{
	atomic_set(&horae_exiting, 1);
	unregister_pm_notifier(&horae_pm_nb);

	if (shell_proc_entry) {
		proc_remove(shell_proc_entry);
		shell_proc_entry = NULL;
	}

	horae_unregister_zones();
	platform_driver_unregister(&horae_shell_platdrv);
	cancel_delayed_work_sync(&horae_seed_work);
}

module_init(horae_shell_init);
module_exit(horae_shell_exit);

MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("OPlus horae virtual shell temperature zones for Marble");
