// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPlus RF cable monitor (/proc/rf_cable_config and /proc/oplus_rf/rf_cable)
 * with graceful DT/GPIO fallback on Marble (returns 0 when no OEM RF cable
 * GPIO exists).
 */

#include <linux/gpio/consumer.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>

#define RF_CABLE_PROC_NAME	"rf_cable_config"
#define OPLUS_RF_PROC_DIR	"oplus_rf"
#define OPLUS_RF_CABLE_NAME	"rf_cable"

static DEFINE_MUTEX(rf_cable_lock);
static struct gpio_desc *rf_cable_gpiod;
static struct proc_dir_entry *rf_cable_proc;
static struct proc_dir_entry *oplus_rf_dir;
static struct proc_dir_entry *oplus_rf_cable_proc;

static int rf_cable_show(struct seq_file *m, void *v)
{
	int val = 0;

	mutex_lock(&rf_cable_lock);
	if (rf_cable_gpiod)
		val = gpiod_get_value_cansleep(rf_cable_gpiod);
	mutex_unlock(&rf_cable_lock);

	seq_printf(m, "%d\n", val < 0 ? 0 : val);
	return 0;
}

static int rf_cable_probe(struct platform_device *pdev)
{
	struct gpio_desc *gpiod;

	gpiod = devm_gpiod_get_optional(&pdev->dev, "rf-cable", GPIOD_IN);
	if (IS_ERR(gpiod)) {
		dev_info(&pdev->dev, "rf-cable gpio unavailable: %ld\n",
			 PTR_ERR(gpiod));
		return 0;
	}
	mutex_lock(&rf_cable_lock);
	rf_cable_gpiod = gpiod;
	mutex_unlock(&rf_cable_lock);
	return 0;
}

static int rf_cable_remove(struct platform_device *pdev)
{
	mutex_lock(&rf_cable_lock);
	rf_cable_gpiod = NULL;
	mutex_unlock(&rf_cable_lock);
	return 0;
}

static const struct of_device_id rf_cable_of_match[] = {
	{ .compatible = "oplus,rf_cable" },
	{ .compatible = "oplus,rf-cable-monitor" },
	{}
};
MODULE_DEVICE_TABLE(of, rf_cable_of_match);

static struct platform_driver rf_cable_driver = {
	.probe = rf_cable_probe,
	.remove = rf_cable_remove,
	.driver = {
		.name = "oplus_rf_cable_monitor",
		.of_match_table = rf_cable_of_match,
	},
};

static int __init op_rf_cable_init(void)
{
	int ret;

	rf_cable_proc = proc_create_single(RF_CABLE_PROC_NAME, 0444, NULL,
					   rf_cable_show);
	if (!rf_cable_proc)
		return -ENOMEM;

	oplus_rf_dir = proc_mkdir(OPLUS_RF_PROC_DIR, NULL);
	if (!oplus_rf_dir) {
		ret = -ENOMEM;
		goto err_rf_cable;
	}

	oplus_rf_cable_proc = proc_create_single(OPLUS_RF_CABLE_NAME, 0444,
						 oplus_rf_dir, rf_cable_show);
	if (!oplus_rf_cable_proc) {
		ret = -ENOMEM;
		goto err_oplus_rf_dir;
	}

	ret = platform_driver_register(&rf_cable_driver);
	if (ret)
		goto err_oplus_rf_cable;
	return 0;

err_oplus_rf_cable:
	proc_remove(oplus_rf_cable_proc);
	oplus_rf_cable_proc = NULL;
err_oplus_rf_dir:
	proc_remove(oplus_rf_dir);
	oplus_rf_dir = NULL;
err_rf_cable:
	proc_remove(rf_cable_proc);
	rf_cable_proc = NULL;
	return ret;
}

static void __exit op_rf_cable_exit(void)
{
	proc_remove(oplus_rf_cable_proc);
	oplus_rf_cable_proc = NULL;
	proc_remove(oplus_rf_dir);
	oplus_rf_dir = NULL;
	proc_remove(rf_cable_proc);
	rf_cable_proc = NULL;
	platform_driver_unregister(&rf_cable_driver);
}

module_init(op_rf_cable_init);
module_exit(op_rf_cable_exit);
MODULE_DESCRIPTION("OPlus RF cable monitor with graceful DT/GPIO fallback");
MODULE_LICENSE("GPL v2");
