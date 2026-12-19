/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Shared internal declarations for oplus_network_tuning.ko.
 */

#ifndef _OPLUS_NETWORK_TUNING_H_
#define _OPLUS_NETWORK_TUNING_H_

/* oplus_tcp_tuning.c */
int oplus_tuning_tcpsyn_init(void);
void oplus_tuning_tcpsyn_fini(void);
int oplus_tcp_congest_control_init(void);
void oplus_tcp_congest_control_fini(void);
int oplus_dev_check_init(void);
void oplus_dev_check_fini(void);
int oplus_socket_stats_report_init(void);
void oplus_socket_stats_report_fini(void);

/* oplus_dns_hook.c */
int oplus_dns_hook_init(void);
void oplus_dns_hook_fini(void);

/* oplus_apps_monitor.c */
int oplus_apps_monitor_init(void);
void oplus_apps_monitor_fini(void);

/* oplus_stats_calc.c */
int oplus_stats_calc_init(void);
void oplus_stats_calc_fini(void);

#endif /* _OPLUS_NETWORK_TUNING_H_ */
