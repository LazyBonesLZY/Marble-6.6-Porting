/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Marble 6.6 port of Oplus binder strategy (oplus_binder_strategy.ko).
 *
 * Existing owners in this tree (do not duplicate or conflict):
 *   - drivers/android/binder.c owns binder_transaction::android_oem_data1 bit 0.
 *   - oplus_bsp_sched_assist.ko (sa_binder_async.c) owns /proc/oplus_binder/
 *     {async_ux_enable,sync_ux_enable,async_ux_sts}, bits 1..15 of
 *     binder_transaction::android_oem_data1, and async/sync binder UX core.
 *   - task_struct::android_oem_data1 is owned by marble_p1_task_ext.
 *
 * All per-task, per-node, per-transaction, and per-process state in this
 * module is kept in private bounded hash tables.
 */

#ifndef _OPLUS_OBS_INTERNAL_H_
#define _OPLUS_OBS_INTERNAL_H_

#include <linux/atomic.h>
#include <linux/capability.h>
#include <linux/cred.h>
#include <linux/marble_sa.h>
#include <linux/proc_fs.h>
#include <linux/sched.h>
#include <linux/sched/prio.h>
#include <linux/string.h>
#include <linux/types.h>
#include <linux/uidgid.h>

#define OBS_SYSTEM_UID		KUIDT_INIT(1000)
#define OBS_SYSTEM_GID		KGIDT_INIT(1000)
#define OBS_SYSTEM_SERVER_NAME	"system_server"
#define OBS_SURFACEFLINGER_NAME	"surfaceflinger"
#define OBS_SF_BGEXEC_NAME	"BckgrndExec HP"
#define OBS_APP_UID_BASE	10000U
#define OBS_PER_USER_RANGE	100000U

#define OBS_BINDER_CTX_NAME	"binder"
#define OBS_HWBINDER_CTX_NAME	"hwbinder"
#define OBS_VNDBINDER_CTX_NAME	"vndbinder"
#define OBS_BINDER_THR_NAME	"binder:"
#define OBS_HWBINDER_THR_NAME	"HwBinder:"
#define OBS_VNDBINDER_THR_NAME	"vndbinder:"

#define OBS_BG_THREAD_ORDER	2
#define OBS_CHECK_CYCLE_NS	100000000ULL
#define OBS_BG_TTL_NS		1000000000ULL
#define OBS_INSERT_LIMIT_TTL_NS	2000000000ULL

#define OBS_MAX_UX_IN_LIST	20
#define OBS_CHECK_MAX_NODES	400
#define OBS_MAX_SELECTED_TASK	5
#define OBS_MAX_UX_FOR_RANDOM	5
#define OBS_MAX_MEM_SCAN_NODES	256
#define OBS_MAX_THR_SCAN_NODES	128
#define OBS_MAX_WORKS_IN_FGLIST	10
#define OBS_MAX_CONTINUOUS_FG	3

/* Matches drivers/android/binder.c enum BINDER_LOOPER_STATE_POLL (0x20). */
#define OBS_BINDER_LOOPER_STATE_POLL	0x20

enum obs_async_ux_mode {
	OBS_ASYNC_UX_DISABLE = 0,
	OBS_ASYNC_UX_ENQUEUE = 1,
	OBS_ASYNC_UX_INSERT_QUEUE = 2,
	OBS_ASYNC_UX_MULTI_LEVEL = 3,
	OBS_ASYNC_UX_MAX = 4,
};

enum obs_sched_debug_bits {
	OBS_LOG_SYSTRACE_LVL0	= BIT_ULL(0),
	OBS_LOG_SYSTRACE_LVL1	= BIT_ULL(1),
	OBS_LOG_SET_ASYNC_UX	= BIT_ULL(3),
	OBS_LOG_GET_SELECT_TASK	= BIT_ULL(6),
	OBS_LOG_AFTER_PENDING	= BIT_ULL(8),
	OBS_LOG_TRACK_NODE	= BIT_ULL(13),
	OBS_LOG_SYNC_INSERT	= BIT_ULL(14),
};

struct obs_sched_stats {
	u64 last_async_ux_hit;
	u64 async_after_pending_hit;
	u64 sync_insert_hit;
	u64 random_task_boost;
	u64 poll_idle_fallback;
	u64 fg_list_enqueued;
	u64 fg_list_selected;
	u64 inh_granted;
	u64 inh_released;
	u64 inh_table_full;
};

struct obs_trans_stats {
	u64 async_mem_over_high;
	u64 async_mem_over_low;
	u64 sync_mem_over_high;
	u64 sync_mem_over_low;
	u64 warning_cg_bg;
	u64 warning;
	pid_t target_pid;
	pid_t bg_thread_pid;
};

struct seq_file;

/* Exported by oplus_bsp_sched_assist.ko (sa_binder_async.c). */
extern struct proc_dir_entry *marble_sa_binder_proc_dir(void);

static inline bool obs_privileged(void)
{
	kuid_t uid = current_uid();

	return uid_eq(uid, GLOBAL_ROOT_UID) || uid_eq(uid, OBS_SYSTEM_UID) ||
	       capable(CAP_SYS_NICE);
}

static inline bool obs_task_is_rt(const struct task_struct *p)
{
	return p && READ_ONCE(p->prio) < MAX_RT_PRIO;
}

static inline bool obs_task_is_system_server(const struct task_struct *p,
					     const struct cred *cred)
{
	if (!p || !cred)
		return false;
	return __kuid_val(cred->uid) == __kuid_val(OBS_SYSTEM_UID) &&
	       !strncmp(p->comm, OBS_SYSTEM_SERVER_NAME, TASK_COMM_LEN);
}

/* binder_sched.c */
extern unsigned int obs_sched_enable;
extern unsigned int obs_set_last_async_ux;
extern unsigned int obs_set_async_ux_after_pending;
extern unsigned int obs_unset_ux_match_t;
extern unsigned int obs_sync_insert_queue;
extern unsigned int obs_fg_list_enable;
extern unsigned int obs_fg_list_async_first;
extern unsigned int obs_get_random_binder_task;
extern u64 obs_sched_debug;

int oplus_binder_sched_init(void);
void oplus_binder_sched_unregister_hooks(void);
void oplus_binder_sched_cleanup(void);

int obs_ux_flag_set(pid_t pid, int enable);
int obs_ux_flag_clear(pid_t pid);
int obs_ux_flag_get_task(struct task_struct *task);
void obs_ux_flag_dump_seq(struct seq_file *m);
void obs_fg_list_set_enable(unsigned int enable);
void obs_sched_get_stats(struct obs_sched_stats *out);

/* trans_ctrl.c */
extern unsigned int obs_control_enable;
extern unsigned int obs_status_record;
extern unsigned int obs_debug_enable;

int oplus_trans_ctrl_init(void);
void oplus_trans_ctrl_unregister_hooks(void);
void oplus_trans_ctrl_cleanup(void);
void obs_trans_get_stats(struct obs_trans_stats *out);

/* binder_sysfs.c */
int oplus_binder_sysfs_init(struct proc_dir_entry *parent);
void oplus_binder_sysfs_exit(void);

#endif /* _OPLUS_OBS_INTERNAL_H_ */
