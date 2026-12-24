// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPlus linkpower module entry point (QCOM platform, zero offset kprobes).
 */

#include <linux/kernel.h>
#include <linux/module.h>

#include "oplus_linkpower.h"

static int __init oplus_linkpower_init(void)
{
	int ret;

	ret = lp_netlink_init();
	if (ret)
		return ret;

	ret = lp_sk_pid_hook_init();
	if (ret)
		goto err_nl;

	ret = lp_data_wakeup_hook_init();
	if (ret)
		goto err_sk_pid;

	ret = lp_hba_proxy_qcom_init();
	if (ret)
		goto err_wakeup;

	ret = lp_qrtr_hook_init();
	if (ret)
		goto err_hba;

	pr_info("oplus_linkpower: initialized\n");
	return 0;

err_hba:
	lp_hba_proxy_qcom_fini();
err_wakeup:
	lp_data_wakeup_hook_fini();
err_sk_pid:
	lp_sk_pid_hook_fini();
err_nl:
	lp_netlink_fini();
	return ret;
}

static void __exit oplus_linkpower_exit(void)
{
	lp_netlink_fini();
	lp_qrtr_hook_fini();
	lp_hba_proxy_qcom_fini();
	lp_data_wakeup_hook_fini();
	lp_sk_pid_hook_fini();
	pr_info("oplus_linkpower: exited\n");
}

module_init(oplus_linkpower_init);
module_exit(oplus_linkpower_exit);
MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("OPlus linkpower telemetry module (QCOM 6.6)");
