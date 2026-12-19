// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPlus linkpower QCOM heartbeat proxy and QRTR wakeup counter table.
 * Note: intentionally avoids the donor's fragile offset kprobes into
 * qrtr_print_wakeup_reason (offsets 0x134 / 0x184). Callers may report
 * wakeup events safely via oplus_lp_record_qrtr_wakeup().
 */

#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/spinlock.h>
#include <linux/string.h>

#include "oplus_linkpower.h"

#define QRTR_WAKEUP_ARRAY_LEN	30

struct qrtr_wakeup_st {
	u16 service_id;
	u16 msg_id;
	u32 count;
};

static DEFINE_SPINLOCK(s_qrtr_lock);
static struct qrtr_wakeup_st s_qrtr_wakeups[QRTR_WAKEUP_ARRAY_LEN];

int lp_hba_proxy_qcom_init(void)
{
	return 0;
}

void lp_hba_proxy_qcom_fini(void)
{
}

void oplus_lp_record_qrtr_wakeup(u16 service_id, u16 msg_id)
{
	int i;

	if (!msg_id)
		return;
	spin_lock_bh(&s_qrtr_lock);
	for (i = 0; i < QRTR_WAKEUP_ARRAY_LEN; i++) {
		if (s_qrtr_wakeups[i].service_id == service_id &&
		    s_qrtr_wakeups[i].msg_id == msg_id) {
			s_qrtr_wakeups[i].count++;
			break;
		}
		if (!s_qrtr_wakeups[i].service_id &&
		    !s_qrtr_wakeups[i].msg_id) {
			s_qrtr_wakeups[i].service_id = service_id;
			s_qrtr_wakeups[i].msg_id = msg_id;
			s_qrtr_wakeups[i].count = 1;
			break;
		}
	}
	spin_unlock_bh(&s_qrtr_lock);
}
EXPORT_SYMBOL_GPL(oplus_lp_record_qrtr_wakeup);

int lp_qrtr_hook_nlmsg(const struct nlattr *nla)
{
	struct qrtr_wakeup_st snap[QRTR_WAKEUP_ARRAY_LEN];

	if (nla_type(nla) != NETLINK_REQUEST_QRTR_WAKEUP)
		return -EINVAL;

	spin_lock_bh(&s_qrtr_lock);
	memcpy(snap, s_qrtr_wakeups, sizeof(snap));
	memset(s_qrtr_wakeups, 0, sizeof(s_qrtr_wakeups));
	spin_unlock_bh(&s_qrtr_lock);

	return lp_netlink_send_to_user(NETLINK_RESPONSE_QRTR_WAKEUP,
				       snap, sizeof(snap));
}

int lp_qrtr_hook_init(void)
{
	memset(s_qrtr_wakeups, 0, sizeof(s_qrtr_wakeups));
	return 0;
}

void lp_qrtr_hook_fini(void)
{
}
