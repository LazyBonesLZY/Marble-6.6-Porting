// SPDX-License-Identifier: GPL-2.0-only
/*
 * Combined OPlus network tuning module: TCP congestion/SYN hooks,
 * DNS hook, apps RTT/power monitor, socket stats report, and
 * per-interface/UID traffic stats calc.
 */

#include <linux/kernel.h>
#include <linux/module.h>

#include "oplus_network_tuning.h"

static int __init oplus_network_tuning_init(void)
{
	int ret;

	ret = oplus_tuning_tcpsyn_init();
	if (ret)
		return ret;
	ret = oplus_tcp_congest_control_init();
	if (ret)
		goto err_syn;
	ret = oplus_dev_check_init();
	if (ret)
		goto err_cc;
	ret = oplus_socket_stats_report_init();
	if (ret)
		goto err_dev;
	ret = oplus_dns_hook_init();
	if (ret)
		goto err_es;
	ret = oplus_apps_monitor_init();
	if (ret)
		goto err_dns;
	ret = oplus_stats_calc_init();
	if (ret)
		goto err_apps;

	pr_info("oplus_network_tuning: initialized\n");
	return 0;

err_apps:
	oplus_apps_monitor_fini();
err_dns:
	oplus_dns_hook_fini();
err_es:
	oplus_socket_stats_report_fini();
err_dev:
	oplus_dev_check_fini();
err_cc:
	oplus_tcp_congest_control_fini();
err_syn:
	oplus_tuning_tcpsyn_fini();
	return ret;
}

static void __exit oplus_network_tuning_exit(void)
{
	oplus_stats_calc_fini();
	oplus_apps_monitor_fini();
	oplus_dns_hook_fini();
	oplus_socket_stats_report_fini();
	oplus_dev_check_fini();
	oplus_tcp_congest_control_fini();
	oplus_tuning_tcpsyn_fini();
	pr_info("oplus_network_tuning: exited\n");
}

module_init(oplus_network_tuning_init);
module_exit(oplus_network_tuning_exit);
MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("OPlus network tuning, DNS hook, apps monitor and stats");
