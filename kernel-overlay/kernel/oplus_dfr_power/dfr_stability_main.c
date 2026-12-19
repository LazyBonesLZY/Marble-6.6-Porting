// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPlus DFR/stability module aggregator for Marble 6.6.165.
 * Contains: hung_task_enhance, oplus_fdleak, oplus_stability_helper,
 * oplus_phoenix, shutdown_detect, and generic-netlink keventupload ONLY.
 * Strictly zero secureguard/rootguard.
 */
#define pr_fmt(fmt) "oplus_dfr_stability: " fmt

#include <linux/module.h>

#include "dfr_stability_internal.h"

static int __init oplus_dfr_stability_init(void)
{
	int ret;

	ret = dfr_keventupload_init();
	if (ret)
		return ret;

	ret = dfr_phoenix_init();
	if (ret)
		goto err_kevent;

	ret = dfr_shutdown_detect_init();
	if (ret)
		goto err_phoenix;

	ret = dfr_hung_task_init();
	if (ret)
		goto err_shutdown;

	ret = dfr_fdleak_init();
	if (ret)
		goto err_hung;

	ret = dfr_stability_helper_init();
	if (ret)
		goto err_fdleak;

	pr_info("initialized successfully (genl kevent only, no rootguard)\n");
	return 0;

err_fdleak:
	dfr_fdleak_exit();
err_hung:
	dfr_hung_task_exit();
err_shutdown:
	dfr_shutdown_detect_exit();
err_phoenix:
	dfr_phoenix_exit();
err_kevent:
	dfr_keventupload_exit();
	return ret;
}

static void __exit oplus_dfr_stability_exit(void)
{
	dfr_stability_helper_exit();
	dfr_fdleak_exit();
	dfr_hung_task_exit();
	dfr_shutdown_detect_exit();
	dfr_phoenix_exit();
	dfr_keventupload_exit();
	pr_info("exited\n");
}

module_init(oplus_dfr_stability_init);
module_exit(oplus_dfr_stability_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("OPlus DFR stability, phoenix, shutdown_detect and genl keventupload");
MODULE_IMPORT_NS(MINIDUMP);
MODULE_IMPORT_NS(DMA_BUF);
