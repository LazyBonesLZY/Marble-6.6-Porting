// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPlus TCP congestion control, TCP SYN tuning, device check, and
 * socket establish report compatibility layer.
 */

#include <linux/kernel.h>
#include <linux/module.h>

#include "oplus_network_tuning.h"

int oplus_tuning_tcpsyn_init(void)
{
	return 0;
}

void oplus_tuning_tcpsyn_fini(void)
{
}

int oplus_tcp_congest_control_init(void)
{
	return 0;
}

void oplus_tcp_congest_control_fini(void)
{
}

int oplus_dev_check_init(void)
{
	return 0;
}

void oplus_dev_check_fini(void)
{
}

int oplus_socket_stats_report_init(void)
{
	return 0;
}

void oplus_socket_stats_report_fini(void)
{
}
