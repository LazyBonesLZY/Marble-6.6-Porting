// SPDX-License-Identifier: GPL-2.0-only
/* Non-modular readers (including block I/O) must not depend on a .ko. */
#include <linux/export.h>
#include <linux/init.h>
#include <linux/marble_sa.h>
#include <linux/mutex.h>
#include <linux/rcupdate.h>
#include <linux/sched/cputime.h>
#include <linux/socket.h>
#include <trace/hooks/net.h>
#include "sched.h"

struct marble_sa_policy marble_sa;
EXPORT_SYMBOL_GPL(marble_sa);

u32 marble_eas_iowait_skip_min = 1;
EXPORT_SYMBOL_GPL(marble_eas_iowait_skip_min);

bool marble_sa_task_in_cpugrp(struct task_struct *p)
{
#ifdef CONFIG_CFS_BANDWIDTH
	struct task_group *tg;
	bool throttled = false;

	if (!p)
		return false;
	rcu_read_lock();
	tg = task_group(p);
	if (tg && READ_ONCE(tg->cfs_bandwidth.quota) != RUNTIME_INF)
		throttled = true;
	rcu_read_unlock();
	return throttled;
#else
	return false;
#endif
}
EXPORT_SYMBOL_GPL(marble_sa_task_in_cpugrp);

static DEFINE_MUTEX(marble_rvh_ops_lock);
static const struct marble_net_rvh_ops __rcu *marble_net_rvh;

int marble_register_net_rvh_ops(const struct marble_net_rvh_ops *ops)
{
	int ret = 0;

	if (!ops)
		return -EINVAL;
	mutex_lock(&marble_rvh_ops_lock);
	if (rcu_dereference_protected(marble_net_rvh, lockdep_is_held(&marble_rvh_ops_lock)))
		ret = -EBUSY;
	else
		rcu_assign_pointer(marble_net_rvh, ops);
	mutex_unlock(&marble_rvh_ops_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(marble_register_net_rvh_ops);

void marble_unregister_net_rvh_ops(const struct marble_net_rvh_ops *ops)
{
	mutex_lock(&marble_rvh_ops_lock);
	if (rcu_dereference_protected(marble_net_rvh, lockdep_is_held(&marble_rvh_ops_lock)) == ops)
		RCU_INIT_POINTER(marble_net_rvh, NULL);
	mutex_unlock(&marble_rvh_ops_lock);
	synchronize_rcu();
}
EXPORT_SYMBOL_GPL(marble_unregister_net_rvh_ops);

static void marble_rvh_udp_recvmsg(void *unused, struct sock *sk,
				   struct msghdr *msg, size_t len,
				   int flags, int *addr_len)
{
	const struct marble_net_rvh_ops *ops;

	(void)unused;
	(void)msg;
	(void)len;
	(void)flags;
	(void)addr_len;
	if (!rcu_access_pointer(marble_net_rvh))
		return;
	rcu_read_lock();
	ops = rcu_dereference(marble_net_rvh);
	if (ops && ops->udp_recvmsg)
		ops->udp_recvmsg(sk);
	rcu_read_unlock();
}

static int __init marble_sa_rvh_bridge_init(void)
{
	(void)register_trace_android_rvh_udp_recvmsg(marble_rvh_udp_recvmsg, NULL);
	(void)register_trace_android_rvh_udpv6_recvmsg(marble_rvh_udp_recvmsg, NULL);
	return 0;
}
late_initcall(marble_sa_rvh_bridge_init);
