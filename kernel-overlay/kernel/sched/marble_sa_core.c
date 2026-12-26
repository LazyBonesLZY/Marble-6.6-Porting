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
static const struct marble_binder_fg_ops __rcu *marble_binder_fg;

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

int marble_register_binder_fg_ops(const struct marble_binder_fg_ops *ops)
{
	int ret = 0;

	if (!ops || !ops->fg_list_head)
		return -EINVAL;
	mutex_lock(&marble_rvh_ops_lock);
	if (rcu_dereference_protected(marble_binder_fg, lockdep_is_held(&marble_rvh_ops_lock)))
		ret = -EBUSY;
	else
		rcu_assign_pointer(marble_binder_fg, ops);
	mutex_unlock(&marble_rvh_ops_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(marble_register_binder_fg_ops);

void marble_unregister_binder_fg_ops(const struct marble_binder_fg_ops *ops)
{
	mutex_lock(&marble_rvh_ops_lock);
	if (rcu_dereference_protected(marble_binder_fg, lockdep_is_held(&marble_rvh_ops_lock)) == ops)
		RCU_INIT_POINTER(marble_binder_fg, NULL);
	mutex_unlock(&marble_rvh_ops_lock);
	synchronize_rcu();
}
EXPORT_SYMBOL_GPL(marble_unregister_binder_fg_ops);

/*
 * Non-sleeping RCU bridge from oplus_hans.ko to oplus_binder_strategy.ko
 * (zero hard module dependency). Caller MUST hold proc->inner_lock and
 * rcu_read_lock() across the returned list_head traversal.
 */
struct list_head *marble_binder_fg_list_head(struct binder_proc *proc)
{
	const struct marble_binder_fg_ops *ops;

	if (!proc || !rcu_access_pointer(marble_binder_fg))
		return NULL;
	ops = rcu_dereference(marble_binder_fg);
	if (!ops || !ops->fg_list_head)
		return NULL;
	return ops->fg_list_head(proc);
}
EXPORT_SYMBOL_GPL(marble_binder_fg_list_head);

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
