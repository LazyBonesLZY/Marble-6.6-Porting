// SPDX-License-Identifier: GPL-2.0-only
/*
 * Entry point for oplus_bsp_dfr_qcom_wdog.ko.
 * Combines enhanced watchdog helpers, safe-observer PMIC watchdog, and
 * read-only PMIC monitor (/sys/kernel/pmic_info/).
 */

#define pr_fmt(fmt) "oplus_qcom_wdog: " fmt

#include <linux/init.h>
#include <linux/module.h>

#include "qcom_wdog_internal.h"

static int __init oplus_dfr_qcom_wdog_init(void)
{
	int ret;

	ret = oplus_enhance_wdog_init();
	if (ret) {
		pr_err("enhance_wdog init failed: %d\n", ret);
		return ret;
	}

	ret = oplus_pmic_nvmem_init();
	if (ret) {
		pr_err("pmic_nvmem init failed: %d\n", ret);
		goto err_wdog;
	}

	ret = oplus_pmic_monitor_init();
	if (ret) {
		pr_err("pmic_monitor init failed: %d\n", ret);
		goto err_nvmem;
	}

	ret = oplus_pmicwd_init();
	if (ret) {
		pr_err("pmicwd init failed: %d\n", ret);
		goto err_monitor;
	}

	pr_info("loaded in safe observer mode\n");
	return 0;

err_monitor:
	oplus_pmic_monitor_exit();
err_nvmem:
	oplus_pmic_nvmem_exit();
err_wdog:
	oplus_enhance_wdog_exit();
	return ret;
}

static void __exit oplus_dfr_qcom_wdog_exit(void)
{
	oplus_pmicwd_exit();
	oplus_pmic_monitor_exit();
	oplus_pmic_nvmem_exit();
	oplus_enhance_wdog_exit();
}

module_init(oplus_dfr_qcom_wdog_init);
module_exit(oplus_dfr_qcom_wdog_exit);

MODULE_SOFTDEP("pre: smem");
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("OPlus DFR QCOM watchdog and PMIC monitor (safe observer)");
