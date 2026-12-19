// SPDX-License-Identifier: GPL-2.0-only
/* Non-modular readers (including block I/O) must not depend on a .ko. */
#include <linux/export.h>
#include <linux/marble_sa.h>
#include <linux/sched/cputime.h>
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
