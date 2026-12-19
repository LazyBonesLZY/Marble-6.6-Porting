/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _OPLUS_DFR_POWER_INTERNAL_H
#define _OPLUS_DFR_POWER_INTERNAL_H

#include <linux/string.h>
#include <linux/tracepoint.h>

struct oplus_tp_lookup {
	const char *name;
	struct tracepoint *tp;
};

static inline void oplus_tp_lookup_cb(struct tracepoint *tp, void *priv)
{
	struct oplus_tp_lookup *ctx = priv;

	if (!ctx->tp && tp && tp->name && !strcmp(tp->name, ctx->name))
		ctx->tp = tp;
}

static inline struct tracepoint *oplus_find_tracepoint(const char *name)
{
	struct oplus_tp_lookup ctx = {
		.name = name,
		.tp = NULL,
	};

	for_each_kernel_tracepoint(oplus_tp_lookup_cb, &ctx);
	return ctx.tp;
}

/* power_monitor internal module interfaces */
struct proc_dir_entry;
struct proc_dir_entry *pm_get_oplus_lpm_dir(void);

int pm_alarmtimer_hook_init(void);
void pm_alarmtimer_hook_exit(void);
int pm_irq_wakeup_hook_init(void);
void pm_irq_wakeup_hook_exit(void);
int pm_netlink_hook_init(void);
void pm_netlink_hook_exit(void);
int pm_subsys_sleepmon_init(void);
void pm_subsys_sleepmon_exit(void);
int pm_power_diag_init(void);
void pm_power_diag_exit(void);
int pm_procs_load_init(void);
void pm_procs_load_exit(void);
int pm_standby_netlink_init(void);
void pm_standby_netlink_exit(void);

#endif /* _OPLUS_DFR_POWER_INTERNAL_H */
