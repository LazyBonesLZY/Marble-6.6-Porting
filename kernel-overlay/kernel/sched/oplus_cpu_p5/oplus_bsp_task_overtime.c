// SPDX-License-Identifier: GPL-2.0-only
/*
 * Marble abnormal task overtime detection (/proc/atd).
 * Uses exported sched_stat_runtime tracepoint (since android_vh_account_task_time
 * is unavailable on 6.6.165) with bounded lock-protected ring tracking.
 */
#include <linux/cred.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/proc_fs.h>
#include <linux/rcupdate.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/timekeeping.h>
#include <linux/tracepoint.h>
#include <linux/uaccess.h>
#include <trace/events/sched.h>

#define ATD_MAX_RECORDS	64U

struct atd_record {
	pid_t pid;
	pid_t tgid;
	uid_t uid;
	char comm[TASK_COMM_LEN];
	u64 run_ns;
	u64 last_ns;
	bool used;
};

static DEFINE_RAW_SPINLOCK(atd_lock);
static DEFINE_MUTEX(atd_ctrl_lock);
static struct atd_record atd_recs[ATD_MAX_RECORDS];
static unsigned int atd_enable;
static unsigned int atd_level = 500; /* threshold in ms */
static bool atd_hooked;
static struct proc_dir_entry *atd_dir;
static struct proc_dir_entry *atd_entries[3];

enum atd_node {
	ATD_ABNORMAL = 0,
	ATD_ENABLE,
	ATD_LEVEL,
};

static bool atd_privileged(void)
{
	return uid_eq(current_uid(), GLOBAL_ROOT_UID) ||
	       uid_eq(current_uid(), KUIDT_INIT(1000));
}

static void atd_on_stat_runtime(void *unused, struct task_struct *tsk,
				u64 runtime, u64 vruntime)
{
	u64 thresh_ns, now;
	unsigned long flags;
	struct atd_record *slot = NULL, *oldest = NULL;
	uid_t uid;
	int i;

	if (!READ_ONCE(atd_enable) || !tsk || !runtime)
		return;
	thresh_ns = (u64)READ_ONCE(atd_level) * NSEC_PER_MSEC;
	if (!thresh_ns)
		return;
	if (tsk->se.sum_exec_runtime < thresh_ns)
		return;
	now = ktime_get_mono_fast_ns();
	rcu_read_lock();
	uid = __kuid_val(task_uid(tsk));
	rcu_read_unlock();
	if (!raw_spin_trylock_irqsave(&atd_lock, flags))
		return;
	for (i = 0; i < ATD_MAX_RECORDS; i++) {
		struct atd_record *r = &atd_recs[i];

		if (r->used && r->pid == tsk->pid) {
			slot = r;
			break;
		}
		if (!slot && !r->used)
			slot = r;
		if (!oldest || r->last_ns < oldest->last_ns)
			oldest = r;
	}
	if (!slot)
		slot = oldest;
	slot->used = true;
	slot->pid = tsk->pid;
	slot->tgid = tsk->tgid;
	slot->uid = uid;
	memcpy(slot->comm, tsk->comm, TASK_COMM_LEN);
	slot->comm[TASK_COMM_LEN - 1] = '\0';
	slot->run_ns = tsk->se.sum_exec_runtime;
	slot->last_ns = now;
	raw_spin_unlock_irqrestore(&atd_lock, flags);
}

static int atd_show(struct seq_file *m, void *unused)
{
	enum atd_node node = (unsigned long)m->private;
	struct atd_record *snap;
	unsigned long flags;
	int i;

	if (!atd_privileged())
		return -EPERM;
	if (node == ATD_ENABLE) {
		seq_printf(m, "%u\n", READ_ONCE(atd_enable));
		return 0;
	}
	if (node == ATD_LEVEL) {
		seq_printf(m, "%u\n", READ_ONCE(atd_level));
		return 0;
	}
	snap = kvmalloc(sizeof(atd_recs), GFP_KERNEL);
	if (!snap)
		return -ENOMEM;
	raw_spin_lock_irqsave(&atd_lock, flags);
	memcpy(snap, atd_recs, sizeof(atd_recs));
	raw_spin_unlock_irqrestore(&atd_lock, flags);
	for (i = 0; i < ATD_MAX_RECORDS; i++) {
		if (!snap[i].used)
			continue;
		seq_printf(m, "pid=%d tgid=%d uid=%u comm=%s run_ms=%llu\n",
			   snap[i].pid, snap[i].tgid, snap[i].uid, snap[i].comm,
			   div_u64(snap[i].run_ns, NSEC_PER_MSEC));
	}
	kvfree(snap);
	return 0;
}

static int atd_open(struct inode *inode, struct file *file)
{
	return single_open(file, atd_show, pde_data(inode));
}

static ssize_t atd_write(struct file *f, const char __user *buf, size_t n, loff_t *pos)
{
	enum atd_node node = (unsigned long)pde_data(file_inode(f));
	char text[16];
	unsigned int val;
	unsigned long flags;

	if (!atd_privileged() || node == ATD_ABNORMAL)
		return -EPERM;
	if (!n || n >= sizeof(text))
		return -EINVAL;
	if (copy_from_user(text, buf, n))
		return -EFAULT;
	if (memchr(text, '\0', n))
		return -EINVAL;
	text[n] = '\0';
	if (kstrtouint(strim(text), 10, &val))
		return -EINVAL;
	mutex_lock(&atd_ctrl_lock);
	if (node == ATD_ENABLE) {
		int ret = 0;

		if (val > 1) {
			mutex_unlock(&atd_ctrl_lock);
			return -EINVAL;
		}
		if (val) {
			if (!atd_hooked) {
				ret = register_trace_sched_stat_runtime(atd_on_stat_runtime, NULL);
				if (ret) {
					mutex_unlock(&atd_ctrl_lock);
					return ret;
				}
				atd_hooked = true;
			}
			raw_spin_lock_irqsave(&atd_lock, flags);
			WRITE_ONCE(atd_enable, 1);
			raw_spin_unlock_irqrestore(&atd_lock, flags);
		} else {
			raw_spin_lock_irqsave(&atd_lock, flags);
			WRITE_ONCE(atd_enable, 0);
			memset(atd_recs, 0, sizeof(atd_recs));
			raw_spin_unlock_irqrestore(&atd_lock, flags);
			if (atd_hooked) {
				unregister_trace_sched_stat_runtime(atd_on_stat_runtime, NULL);
				tracepoint_synchronize_unregister();
				atd_hooked = false;
			}
		}
	} else {
		if (val < 10 || val > 60000) {
			mutex_unlock(&atd_ctrl_lock);
			return -EINVAL;
		}
		raw_spin_lock_irqsave(&atd_lock, flags);
		WRITE_ONCE(atd_level, val);
		raw_spin_unlock_irqrestore(&atd_lock, flags);
	}
	mutex_unlock(&atd_ctrl_lock);
	return n;
}

static const struct proc_ops atd_ops = {
	.proc_open = atd_open,
	.proc_read = seq_read,
	.proc_write = atd_write,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

static void atd_cleanup(void)
{
	int i;

	for (i = ARRAY_SIZE(atd_entries) - 1; i >= 0; i--) {
		proc_remove(atd_entries[i]);
		atd_entries[i] = NULL;
	}
	proc_remove(atd_dir);
	atd_dir = NULL;
	mutex_lock(&atd_ctrl_lock);
	WRITE_ONCE(atd_enable, 0);
	if (atd_hooked) {
		unregister_trace_sched_stat_runtime(atd_on_stat_runtime, NULL);
		tracepoint_synchronize_unregister();
		atd_hooked = false;
	}
	mutex_unlock(&atd_ctrl_lock);
}

static void __exit atd_exit(void)
{
	atd_cleanup();
}

static int __init atd_init(void)
{
	static const char * const names[3] = {
		[ATD_ABNORMAL] = "abnormal_task",
		[ATD_ENABLE] = "atd_enable",
		[ATD_LEVEL] = "atd_level",
	};
	unsigned long i;

	atd_dir = proc_mkdir("atd", NULL);
	if (!atd_dir)
		return -ENOMEM;
	for (i = 0; i < ARRAY_SIZE(names); i++) {
		atd_entries[i] = proc_create_data(names[i],
						  i == ATD_ABNORMAL ? 0440 : 0660,
						  atd_dir, &atd_ops, (void *)i);
		if (!atd_entries[i]) {
			atd_cleanup();
			return -ENOMEM;
		}
		proc_set_user(atd_entries[i], GLOBAL_ROOT_UID, KGIDT_INIT(1000));
	}
	return 0;
}

module_init(atd_init);
module_exit(atd_exit);
MODULE_SOFTDEP("pre: sched-walt");
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Marble ColorOS abnormal task overtime detector");
