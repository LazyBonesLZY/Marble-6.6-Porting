/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Shared internal definitions for oplus_linkpower.ko.
 */

#ifndef _OPLUS_LINKPOWER_H_
#define _OPLUS_LINKPOWER_H_

#include <linux/types.h>
#include <net/genetlink.h>

#define LINKPOWER_NETLINK_FAMILY_NAME		"linkpower"
#define LINKPOWER_NETLINK_FAMILY_VERSION	1

enum {
	LINKPOWER_NETLINK_CMD_UNSPEC,
	LINKPOWER_NETLINK_CMD_DOWNLINK,
	LINKPOWER_NETLINK_CMD_UPLINK,
	__LINKPOWER_NETLINK_CMD_MAX,
};
#define LINKPOWER_NETLINK_CMD_MAX (__LINKPOWER_NETLINK_CMD_MAX - 1)

enum {
	NETLINK_ID_SK_PID_HOOK_BEGIN = 0,
	NETLINK_REQUEST_SK_PORT_AND_PID = 1,
	NETLINK_RESPONSE_SK_PORT_AND_PID = 2,
	NETLINK_ID_SK_PID_HOOK_END = 99,

	NETLINK_ID_HBA_PROXY_QCOM_BEGIN = 300,
	NETLINK_REQUEST_HBA_ESTABLISH_QCOM = 301,
	NETLINK_ID_HBA_PROXY_QCOM_END = 399,

	NETLINK_ID_QRTR_HOOK_BEGIN = 400,
	NETLINK_REQUEST_QRTR_WAKEUP = 401,
	NETLINK_RESPONSE_QRTR_WAKEUP = 402,
	NETLINK_ID_QRTR_HOOK_END = 499,

	__LINKPOWER_NETLINK_MSG_MAX = 1000,
};
#define LINKPOWER_NETLINK_MSG_MAX (__LINKPOWER_NETLINK_MSG_MAX - 1)

/* oplus_linkpower_netlink.c */
int lp_netlink_init(void);
void lp_netlink_fini(void);
int lp_netlink_send_to_user(int msg_type, const void *data, int data_len);

/* oplus_sk_pid_hook.c */
int lp_sk_pid_hook_init(void);
void lp_sk_pid_hook_fini(void);
int lp_sk_pid_hook_nlmsg(const struct nlattr *nla);
u16 lp_lookup_pid_by_sport(u16 sport);

/* oplus_data_wakeup_hook.c */
int lp_data_wakeup_hook_init(void);
void lp_data_wakeup_hook_fini(void);

/* oplus_qrtr_hba_qcom.c */
int lp_hba_proxy_qcom_init(void);
void lp_hba_proxy_qcom_fini(void);
int lp_qrtr_hook_init(void);
void lp_qrtr_hook_fini(void);
int lp_qrtr_hook_nlmsg(const struct nlattr *nla);
void oplus_lp_record_qrtr_wakeup(u16 service_id, u16 msg_id);

#endif /* _OPLUS_LINKPOWER_H_ */
