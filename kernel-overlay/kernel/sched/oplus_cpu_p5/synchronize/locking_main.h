/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2020-2022 Oplus. All rights reserved.
 * Marble 6.6 port: stats/contention telemetry and opt-in tuning only.
 * Coexists with sched-walt (marble_task_info.c) and oplus_bsp_sched_assist (sa_locking.c).
 */

#ifndef _OPLUS_LOCKING_MAIN_H_
#define _OPLUS_LOCKING_MAIN_H_

#include <linux/atomic.h>
#include <linux/mutex.h>
#include <linux/pid_namespace.h>
#include <linux/proc_fs.h>
#include <linux/rwsem.h>
#include <linux/sched.h>
#include <linux/types.h>
#include <linux/uidgid.h>

#define LK_SYSTEM_UID		KUIDT_INIT(1000)
#define LK_SYSTEM_GID		KGIDT_INIT(1000)

/* Donor futex_uinfo protocol constants (read-only inspection here). */
#define MAGIC_NUM		(0xdead0000U)
#define MAGIC_MASK		(0xffff0000U)
#define OWNER_BIT		(1U << 0)
#define THREAD_INFO_BIT		(1U << 1)
#define TYPE_BIT		(1U << 2)

#define LOCK_ART		(1U)
#define LOCK_JUC		(2U)
#define LOCK_GC_COND		(4U)

struct lk_futex_uinfo {
	u32 cmd;
	u32 owner_tid;
	u32 type;
	__aligned_u64 inform_user;
};

/* Feature enable bitmask (g_opt_enable; default 0 = no behavior change). */
#define LK_MUTEX_ENABLE		BIT(0)
#define LK_RWSEM_ENABLE		BIT(1)
#define LK_FUTEX_ENABLE		BIT(2)
#define LK_OSQ_ENABLE		BIT(3)
#define LK_PIFUTEX_ENABLE	BIT(4)
#define LK_PROTECT_ENABLE		BIT(5)
#define LK_MONITOR_ENABLE		BIT(6)
#define LK_RWSEM_PRIORITY_ENABLE	BIT(12)
#define LK_SCHED_ENABLE			BIT(15)

#define LK_FEATURE_MASK		(LK_MUTEX_ENABLE | LK_RWSEM_ENABLE | \
				 LK_FUTEX_ENABLE | LK_OSQ_ENABLE | \
				 LK_PIFUTEX_ENABLE | LK_PROTECT_ENABLE | \
				 LK_MONITOR_ENABLE | \
				 LK_RWSEM_PRIORITY_ENABLE | LK_SCHED_ENABLE)

/* Monitor control level bits (bits 8..10, mutually exclusive). */
#define LK_MONITOR_SHIFT	(8)
#define LK_MONITOR_MASK		(7U << LK_MONITOR_SHIFT)
#define LK_MONITOR_LEVEL0	(1U << LK_MONITOR_SHIFT)
#define LK_MONITOR_LEVEL1	(2U << LK_MONITOR_SHIFT)
#define LK_MONITOR_LEVEL2	(3U << LK_MONITOR_SHIFT)

#define LK_ENABLE_VALID_MASK	(LK_FEATURE_MASK | LK_MONITOR_MASK)

#define LK_DEBUG_PRINTK		BIT(0)
#define LK_DEBUG_FTRACE		BIT(1)
#define LK_DEBUG_VALID_MASK	(LK_DEBUG_PRINTK | LK_DEBUG_FTRACE)

/* Bounds for opt-in OSQ spin budget overrides (in nanoseconds). */
#define LK_OSQ_BUDGET_MIN_NS	(1000U)
#define LK_OSQ_BUDGET_MAX_NS	(5000000U)

#define lk_err(fmt, ...) \
	pr_err("[oplus_locking][%s] " fmt, __func__, ##__VA_ARGS__)
#define lk_warn(fmt, ...) \
	pr_warn("[oplus_locking][%s] " fmt, __func__, ##__VA_ARGS__)
#define lk_info(fmt, ...) \
	pr_info("[oplus_locking][%s] " fmt, __func__, ##__VA_ARGS__)

extern unsigned int g_opt_enable;
extern unsigned int g_opt_debug;
extern bool g_opt_ready;

static inline bool locking_opt_ready(void)
{
	return smp_load_acquire(&g_opt_ready);
}

static inline bool locking_opt_enable(unsigned int mask)
{
	return (READ_ONCE(g_opt_enable) & mask) != 0;
}

static inline bool locking_opt_debug(unsigned int mask)
{
	return (READ_ONCE(g_opt_debug) & mask) != 0;
}

static inline bool lk_proc_allowed(void)
{
	kuid_t uid = current_uid();

	return task_active_pid_ns(current) == &init_pid_ns &&
	       (uid_eq(uid, GLOBAL_ROOT_UID) || uid_eq(uid, LK_SYSTEM_UID));
}

struct proc_dir_entry *lk_proc_create_file(const char *path, umode_t mode,
					   const struct proc_ops *ops,
					   void *data);
struct proc_dir_entry *lk_proc_create_dir(const char *path, umode_t mode);

/* Shared waiter tracking & contention stats queries. */
bool lk_has_ux_waiter(const void *lock);
void krn_reliab_record_wait(int wait_kind, u32 active_waiters);
bool krn_reliab_enabled(void);
int locking_opt_set_enable(unsigned int mask);
int locking_opt_sync_hooks(void);

/* Subsystem lifecycle (strict exit order in locking_main.c). */
int mutex_osq_alloc(void);
void mutex_osq_free(void);
int register_mutex_vendor_hooks(void);
void unregister_mutex_vendor_hooks(void);
void mutex_osq_get_stats(u64 *attempts, u64 *taken, u64 *timeouts,
			 u64 *deferred);
void mutex_osq_get_cfg(unsigned int *non_ux_ns, unsigned int *ux_ns);
int mutex_osq_set_cfg(unsigned int non_ux_ns, unsigned int ux_ns);

int rwsem_osq_alloc(void);
void rwsem_osq_free(void);
int register_rwsem_vendor_hooks(void);
void unregister_rwsem_vendor_hooks(void);
void rwsem_osq_get_stats(u64 *attempts, u64 *taken, u64 *timeouts,
			 u64 *deferred);
void rwsem_osq_get_cfg(unsigned int *non_ux_ns, unsigned int *ux_ns);
int rwsem_osq_set_cfg(unsigned int non_ux_ns, unsigned int ux_ns);
void rwsem_get_trylock_fail_stats(u64 *ux_fail, u64 *rt_fail, u64 *ot_fail);
int rwsem_priority_create_procs(void);
void rwsem_priority_remove_procs(void);

int futex_stats_alloc(void);
void futex_stats_free(void);
int register_futex_vendor_hooks(void);
void unregister_futex_vendor_hooks(void);
void futex_stats_show_seq(struct seq_file *m);

int kern_lstat_init_state(void);
int kern_lstat_register_hooks(void);
void kern_lstat_unregister_hooks(void);
int kern_lstat_create_procs(void);
void kern_lstat_remove_procs(void);
void kern_lstat_free(void);

int sched_assist_locking_alloc(void);
void sched_assist_locking_free(void);
int sched_assist_locking_init(void);
void sched_assist_locking_exit(void);
void sched_assist_locking_show_seq(struct seq_file *m);

int lk_sysfs_init(void);
void lk_sysfs_exit(void);
bool lk_osq_veto_non_ux(void);
void lk_osq_set_veto_non_ux(bool veto);

int krn_reliab_init(void);
void krn_reliab_remove_procs(void);
void krn_reliab_exit(void);

#endif /* _OPLUS_LOCKING_MAIN_H_ */
