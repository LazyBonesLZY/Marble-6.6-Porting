// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPlus QCOM PMIC watchdog interface in safe observer mode.
 *
 * Disabled by default, performs ZERO PMIC register writes, never panics,
 * never spawns a hard-resetting watchdog thread, and gracefully no-ops when
 * SM8850 PMIC DT nodes/regmaps are absent on Marble (SM7475).
 */

#define pr_fmt(fmt) "[PMICWD] " fmt

#include <linux/capability.h>
#include <linux/device.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/platform_device.h>
#include <linux/proc_fs.h>
#include <linux/regmap.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/suspend.h>
#include <linux/uaccess.h>

#include "qcom_wdog_internal.h"

#define PMIC_WD_DEFAULT_TIMEOUT		254
#define PMIC_WD_DEFAULT_RSTYPE		7	/* PON_POWER_OFF_HARD_RESET */
#define QPNP_PON_GEN3_WD_BASE		0x1500
#define QPNP_PON_GEN3_WD_ENABLE(base)	((base) + 0x46)
#define QPNP_PON_GEN3_WD_RST_S2_CTL2(b)	((b) + 0x4f)
#define QPNP_PON_WD_RST_S2_CTL2(b)	((b) + 0x57)

enum pmicwd_suspend_state {
	PM_SUSPENDED_OR_RESUMED = 0,
	PM_SUSPEND_PRE = 0x10,
	PM_SUSPEND_POST = 0xa0,
};

struct pmicwd_observer {
	struct mutex lock;
	struct regmap *regmap;
	u32 wd_base;
	bool hw_bound;
	bool requested_enable;
	unsigned int pmicwd_state;	/* |reserved|rst type|timeout|enable| */
	int enhance_enable;
	bool test_flag;
	u8 suspend_state;
	unsigned long state_update_time;
};

static bool pmicwd_test_optin;
module_param(pmicwd_test_optin, bool, 0600);
MODULE_PARM_DESC(pmicwd_test_optin,
		 "Opt-in for log-only /proc/pmicwd_test simulation (default: 0)");

static struct pmicwd_observer *pmicwd;
static struct proc_dir_entry *proc_pmicwd_config;
static struct proc_dir_entry *proc_pmicwd_enhance;
static struct proc_dir_entry *proc_pmicwd_test;
static bool pm_nb_registered;
static bool pmicwd_drv_registered;

static int pmicwd_read_hw_ctl_locked(struct pmicwd_observer *wd,
				     unsigned int *out_val)
{
	unsigned int reg;

	if (!wd || !wd->hw_bound || !wd->regmap)
		return -ENODEV;

	if (wd->wd_base == QPNP_PON_GEN3_WD_BASE)
		reg = QPNP_PON_GEN3_WD_ENABLE(wd->wd_base);
	else
		reg = QPNP_PON_GEN3_WD_RST_S2_CTL2(wd->wd_base);

	return regmap_read(wd->regmap, reg, out_val);
}

void set_pmicWd_state(int enable)
{
	struct pmicwd_observer *wd = pmicwd;
	bool req = !!enable;

	if (!wd) {
		pr_debug("set_pmicWd_state(%d): observer not initialized\n", enable);
		return;
	}

	mutex_lock(&wd->lock);
	wd->requested_enable = req;
	/* Safe observer mode keeps hardware enable bit cleared (no PMIC writes). */
	wd->pmicwd_state &= ~0xffU;
	if (req)
		pr_info("observer mode: requested enable=%d ignored (hardware PMIC watchdog remains disabled)\n",
			enable);
	else
		pr_info("PMIC watchdog state disabled (observer mode)\n");
	mutex_unlock(&wd->lock);
}
EXPORT_SYMBOL(set_pmicWd_state);

static ssize_t pmicwd_config_proc_read(struct file *file, char __user *buf,
				       size_t count, loff_t *off)
{
	char page[160];
	unsigned int hw_val = 0;
	int hw_rc = -ENODEV;
	int len;

	if (!pmicwd)
		return -ENODEV;

	mutex_lock(&pmicwd->lock);
	if (pmicwd->hw_bound)
		hw_rc = pmicwd_read_hw_ctl_locked(pmicwd, &hw_val);
	len = scnprintf(page, sizeof(page),
			"enable = %u timeout = %u rstype = %u mode = observer hw_bound = %d hw_ctl = 0x%x requested = %d\n",
			pmicwd->pmicwd_state & 0xffU,
			(pmicwd->pmicwd_state >> 8) & 0xffU,
			(pmicwd->pmicwd_state >> 16) & 0xffU,
			pmicwd->hw_bound ? 1 : 0,
			hw_rc == 0 ? hw_val : 0,
			pmicwd->requested_enable ? 1 : 0);
	mutex_unlock(&pmicwd->lock);

	return simple_read_from_buffer(buf, count, off, page, len);
}

static ssize_t pmicwd_config_proc_write(struct file *file,
					const char __user *buf,
					size_t count, loff_t *off)
{
	char kbuf[64];
	char *trimmed;
	size_t len;
	int tmp_enable = 0;
	int tmp_timeout = 0;
	int tmp_rstype = 0;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;

	if (!pmicwd)
		return -ENODEV;

	if (!count)
		return 0;

	len = min(count, sizeof(kbuf) - 1);
	if (copy_from_user(kbuf, buf, len))
		return -EFAULT;
	kbuf[len] = '\0';
	trimmed = strim(kbuf);

	if (sscanf(trimmed, "%d %d %d", &tmp_enable, &tmp_timeout, &tmp_rstype) != 3)
		return -EINVAL;

	if (tmp_timeout < 60 || tmp_timeout > 255)
		tmp_timeout = PMIC_WD_DEFAULT_TIMEOUT;
	if (tmp_rstype <= 0 || tmp_rstype >= 0x10)
		tmp_rstype = PMIC_WD_DEFAULT_RSTYPE;

	mutex_lock(&pmicwd->lock);
	pmicwd->requested_enable = !!tmp_enable;
	/* Never enable hardware PMIC watchdog or write PMIC registers in observer mode. */
	pmicwd->pmicwd_state = ((unsigned int)(tmp_timeout & 0xff) << 8) |
			       ((unsigned int)(tmp_rstype & 0xff) << 16);
	pr_info("config updated (observer mode): req_enable=%d timeout=%d rstype=%d\n",
		pmicwd->requested_enable ? 1 : 0, tmp_timeout, tmp_rstype);
	mutex_unlock(&pmicwd->lock);

	return count;
}

static const struct proc_ops pmicwd_config_proc_ops = {
	.proc_open = simple_open,
	.proc_read = pmicwd_config_proc_read,
	.proc_write = pmicwd_config_proc_write,
	.proc_lseek = default_llseek,
};

static ssize_t pmicwd_enhance_proc_read(struct file *file, char __user *buf,
					size_t count, loff_t *off)
{
	char out[16];
	int val;
	int len;

	if (!pmicwd)
		return -ENODEV;

	mutex_lock(&pmicwd->lock);
	val = pmicwd->enhance_enable;
	mutex_unlock(&pmicwd->lock);

	len = scnprintf(out, sizeof(out), "%d\n", val);
	return simple_read_from_buffer(buf, count, off, out, len);
}

static ssize_t pmicwd_enhance_proc_write(struct file *file,
					 const char __user *buf,
					 size_t count, loff_t *off)
{
	char kbuf[16];
	char *trimmed;
	size_t len;
	int val = 0;
	int ret;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;

	if (!pmicwd)
		return -ENODEV;

	if (!count)
		return 0;

	len = min(count, sizeof(kbuf) - 1);
	if (copy_from_user(kbuf, buf, len))
		return -EFAULT;
	kbuf[len] = '\0';
	trimmed = strim(kbuf);

	ret = kstrtoint(trimmed, 0, &val);
	if (ret)
		return ret;
	if (val != 0 && val != 1)
		return -EINVAL;

	mutex_lock(&pmicwd->lock);
	pmicwd->enhance_enable = val;
	mutex_unlock(&pmicwd->lock);

	return count;
}

static const struct proc_ops pmicwd_enhance_proc_ops = {
	.proc_open = simple_open,
	.proc_read = pmicwd_enhance_proc_read,
	.proc_write = pmicwd_enhance_proc_write,
	.proc_lseek = default_llseek,
};

static ssize_t pmicwd_test_read(struct file *file, char __user *buf,
				size_t count, loff_t *off)
{
	char rbuffer[128];
	int len;

	if (!pmicwd)
		return -ENODEV;

	mutex_lock(&pmicwd->lock);
	len = scnprintf(rbuffer, sizeof(rbuffer),
			"pmicwd test flag: %d (optin=%d, mode=observer-log-only)\n",
			pmicwd->test_flag ? 1 : 0, pmicwd_test_optin ? 1 : 0);
	mutex_unlock(&pmicwd->lock);

	return simple_read_from_buffer(buf, count, off, rbuffer, len);
}

static ssize_t pmicwd_test_write(struct file *file, const char __user *buf,
				 size_t count, loff_t *off)
{
	char kbuf[16];
	char *trimmed;
	size_t len;
	int enable = 0;
	int ret;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;

	if (!pmicwd)
		return -ENODEV;

	if (!count)
		return 0;

	len = min(count, sizeof(kbuf) - 1);
	if (copy_from_user(kbuf, buf, len))
		return -EFAULT;
	kbuf[len] = '\0';
	trimmed = strim(kbuf);

	ret = kstrtoint(trimmed, 0, &enable);
	if (ret)
		return ret;
	if (enable != 0 && enable != 1)
		return -EINVAL;

	if (enable && !pmicwd_test_optin) {
		pr_warn("pmicwd_test: refused (safe observer mode; set pmicwd_test_optin=1 for log-only simulation)\n");
		return -EPERM;
	}

	mutex_lock(&pmicwd->lock);
	pmicwd->test_flag = !!enable;
	if (enable)
		pr_info("pmicwd_test: simulated start (log-only, no reset or panic)\n");
	else
		pr_info("pmicwd_test: simulated stop\n");
	mutex_unlock(&pmicwd->lock);

	return count;
}

static const struct proc_ops pmicwd_test_proc_ops = {
	.proc_open = simple_open,
	.proc_read = pmicwd_test_read,
	.proc_write = pmicwd_test_write,
	.proc_lseek = default_llseek,
};

static int pmicwd_pm_notifier(struct notifier_block *nb,
			      unsigned long event, void *unused)
{
	if (!pmicwd)
		return NOTIFY_DONE;

	mutex_lock(&pmicwd->lock);
	if (pmicwd->enhance_enable) {
		switch (event) {
		case PM_SUSPEND_PREPARE:
			pmicwd->suspend_state = PM_SUSPEND_PRE;
			pmicwd->state_update_time = jiffies;
			pr_debug("pmicwd observed PM_SUSPEND_PREPARE\n");
			break;
		case PM_POST_SUSPEND:
			pmicwd->suspend_state = PM_SUSPEND_POST;
			pmicwd->state_update_time = jiffies;
			pr_debug("pmicwd observed PM_POST_SUSPEND\n");
			break;
		default:
			break;
		}
	}
	mutex_unlock(&pmicwd->lock);

	return NOTIFY_DONE;
}

static struct notifier_block pmicwd_pm_nb = {
	.notifier_call = pmicwd_pm_notifier,
};

static int pmicwd_probe(struct platform_device *pdev)
{
	const __be32 *addr;
	struct regmap *map;

	if (!pmicwd)
		return -ENODEV;

	map = pdev->dev.parent ? dev_get_regmap(pdev->dev.parent, NULL) : NULL;
	if (!map) {
		dev_info(&pdev->dev,
			 "parent regmap absent; staying in software observer mode\n");
		return 0;
	}

	addr = of_get_address(pdev->dev.of_node, 0, NULL, NULL);
	mutex_lock(&pmicwd->lock);
	pmicwd->regmap = map;
	pmicwd->wd_base = addr ? be32_to_cpu(*addr) : QPNP_PON_GEN3_WD_BASE;
	pmicwd->hw_bound = true;
	mutex_unlock(&pmicwd->lock);

	dev_info(&pdev->dev,
		 "bound read-only observer at base 0x%x (no register writes)\n",
		 pmicwd->wd_base);
	return 0;
}

static int pmicwd_remove(struct platform_device *pdev)
{
	if (pmicwd) {
		mutex_lock(&pmicwd->lock);
		pmicwd->hw_bound = false;
		pmicwd->regmap = NULL;
		pmicwd->wd_base = 0;
		mutex_unlock(&pmicwd->lock);
	}
	return 0;
}

static const struct of_device_id pmicwd_match_table[] = {
	{ .compatible = "oplus,pmicwd_qpnp-power-on" },
	{ }
};
MODULE_DEVICE_TABLE(of, pmicwd_match_table);

static struct platform_driver pmicwd_driver = {
	.driver = {
		.name = "oplus_pmicwd_observer",
		.of_match_table = pmicwd_match_table,
	},
	.probe = pmicwd_probe,
	.remove = pmicwd_remove,
};

int oplus_pmicwd_init(void)
{
	int ret;

	pmicwd = kzalloc(sizeof(*pmicwd), GFP_KERNEL);
	if (!pmicwd)
		return -ENOMEM;

	mutex_init(&pmicwd->lock);
	pmicwd->pmicwd_state = ((unsigned int)PMIC_WD_DEFAULT_TIMEOUT << 8) |
			       ((unsigned int)PMIC_WD_DEFAULT_RSTYPE << 16);
	pmicwd->enhance_enable = 0;
	pmicwd->test_flag = false;

	proc_pmicwd_config = proc_create("pmicwd_config", 0644, NULL,
					 &pmicwd_config_proc_ops);
	if (!proc_pmicwd_config) {
		ret = -ENOMEM;
		goto err_free;
	}

	proc_pmicwd_enhance = proc_create("pmicwd_enhance", 0644, NULL,
					  &pmicwd_enhance_proc_ops);
	if (!proc_pmicwd_enhance) {
		ret = -ENOMEM;
		goto err_config;
	}

	proc_pmicwd_test = proc_create("pmicwd_test", 0600, NULL,
				       &pmicwd_test_proc_ops);
	if (!proc_pmicwd_test) {
		ret = -ENOMEM;
		goto err_enhance;
	}

	ret = register_pm_notifier(&pmicwd_pm_nb);
	if (ret)
		pr_warn("failed to register pm notifier: %d\n", ret);
	else
		pm_nb_registered = true;

	ret = platform_driver_register(&pmicwd_driver);
	if (ret)
		pr_warn("failed to register pmicwd platform driver: %d\n", ret);
	else
		pmicwd_drv_registered = true;

	pr_info("initialized in safe observer mode (watchdog disabled, no PMIC writes)\n");
	return 0;

err_enhance:
	remove_proc_entry("pmicwd_enhance", NULL);
	proc_pmicwd_enhance = NULL;
err_config:
	remove_proc_entry("pmicwd_config", NULL);
	proc_pmicwd_config = NULL;
err_free:
	kfree(pmicwd);
	pmicwd = NULL;
	return ret;
}

void oplus_pmicwd_exit(void)
{
	if (proc_pmicwd_test) {
		remove_proc_entry("pmicwd_test", NULL);
		proc_pmicwd_test = NULL;
	}
	if (proc_pmicwd_enhance) {
		remove_proc_entry("pmicwd_enhance", NULL);
		proc_pmicwd_enhance = NULL;
	}
	if (proc_pmicwd_config) {
		remove_proc_entry("pmicwd_config", NULL);
		proc_pmicwd_config = NULL;
	}
	if (pmicwd_drv_registered) {
		platform_driver_unregister(&pmicwd_driver);
		pmicwd_drv_registered = false;
	}
	if (pm_nb_registered) {
		unregister_pm_notifier(&pmicwd_pm_nb);
		pm_nb_registered = false;
	}
	kfree(pmicwd);
	pmicwd = NULL;
}
