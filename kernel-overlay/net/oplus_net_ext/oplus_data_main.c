// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPlus network data_module entry point (DPI, TMGP SGame tagging,
 * comm_netlink generic netlink bus, and TC cls_dpi classifier).
 */

#include <linux/kernel.h>
#include <linux/module.h>

#include "oplus_data_module.h"

static int __init oplus_data_module_init(void)
{
	int ret;

	ret = comm_netlink_module_init();
	if (ret)
		return ret;

	ret = oplus_dpi_module_init();
	if (ret)
		goto err_comm;

	ret = oplus_cls_dpi_init();
	if (ret)
		goto err_dpi;

	ret = oplus_dpi_apps_init();
	if (ret)
		goto err_cls;

	pr_info("oplus_network_data_module: initialized\n");
	return 0;

err_cls:
	oplus_cls_dpi_exit();
err_dpi:
	oplus_dpi_module_fini();
err_comm:
	comm_netlink_module_exit();
	return ret;
}

static void __exit oplus_data_module_exit(void)
{
	comm_netlink_unregister_family();
	oplus_dpi_apps_fini();
	oplus_cls_dpi_exit();
	oplus_dpi_module_fini();
	comm_netlink_module_exit();
	pr_info("oplus_network_data_module: exited\n");
}

module_init(oplus_data_module_init);
module_exit(oplus_data_module_exit);
MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("OPlus network data module (DPI, comm_netlink, cls_dpi)");
