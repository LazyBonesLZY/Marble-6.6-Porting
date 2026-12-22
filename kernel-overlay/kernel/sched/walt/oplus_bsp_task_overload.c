// SPDX-License-Identifier: GPL-2.0-only
/*
 * Marble P1 task_overload detection & Prime-cluster protection for WALT.
 * Detects sustained CPU-hogging non-UX background tasks and steers them away
 * from Prime (CPU 7) via walt_register_overload_ops().
 */
#include <linux/cred.h>
#include <linux/hash.h>
#include <linux/marble_sa.h>
#include <linux/module.h>
#include <linux/proc_fs.h>
#include <linux/sched/clock.h>
#include <linux/sched/signal.h>
#include <linux/seq_file.h>
#include <linux/spinlock.h>
#include <linux/uaccess.h>

#define OV_RING_SIZE		32
#define OV_WINDOW_NS		(1000ULL * NSEC_PER_MSEC)
#define OV_RUNTIME_THRESH_NS	(800ULL * NSEC_PER_MSEC)
#define OV_PRIME_CPU		7

struct ov_record {
	pid_t pid;
	pid_t tgid;
	char comm[TASK_COMM_LEN];
	u64 ts_ms;
};

#define OV_HASH_BITS		7
#define OV_HASH_SIZE		(1U << OV_HASH_BITS)

struct ov_task_watch {
	raw_spinlock_t lock;
	pid_t pid;
	u64 start_time;
	u64 win_start_ns;
	u64 base_exec_ns;
};

static struct ov_task_watch ov_tbl[OV_HASH_SIZE];
static DEFINE_RAW_SPINLOCK(ov_ring_lock);
static struct ov_record ov_ring[OV_RING_SIZE];
static unsigned int ov_head, ov_count;

static u32 abnormal_enable = 1;
static u32 skip_goplus_enabled = 1;
static struct proc_dir_entry *ov_dir;

static bool ov_privileged(void)
{
	return uid_eq(current_uid(), GLOBAL_ROOT_UID) ||
	       uid_eq(current_uid(), KUIDT_INIT(1000));
}

static bool ov_is_top_or_exempt(struct task_struct *p)
{
	struct pid *top;
	bool exempt = false;

	if (!p || !marble_sa_normal(p) || marble_sa_task_ux(p))
		return true;
	rcu_read_lock();
	top = rcu_dereference(marble_sa.top);
	if (top && task_tgid(p) == top)
		exempt = true;
	rcu_read_unlock();
	return exempt;
}

static void ov_record_task(struct task_struct *p)
{
	unsigned long flags;
	struct ov_record *r;

	raw_spin_lock_irqsave(&ov_ring_lock, flags);
	r = &ov_ring[ov_head % OV_RING_SIZE];
	ov_head++;
	if (ov_count < OV_RING_SIZE)
		ov_count++;
	r->pid = p->pid;
	r->tgid = p->tgid;
	data_race(memcpy(r->comm, p->comm, TASK_COMM_LEN));
	r->comm[TASK_COMM_LEN - 1] = '\0';
	r->ts_ms = div64_u64(ktime_get_boottime_ns(), NSEC_PER_MSEC);
	raw_spin_unlock_irqrestore(&ov_ring_lock, flags);
}

static void marble_test_overload(struct task_struct *p)
{
	struct ov_task_watch *w;
	unsigned long flags;
	u64 now, exec, delta = 0;
	bool eval = false;

	if (!READ_ONCE(abnormal_enable) || !p || !p->pid)
		return;
	if (ov_is_top_or_exempt(p)) {
		if (marble_sa_abnormal_flags(p) & MSA_ABNORMAL_OVERLOAD)
			marble_sa_set_abnormal_flag(p, 0);
		return;
	}
	w = &ov_tbl[hash_32((u32)p->pid ^ (u32)p->start_time, OV_HASH_BITS)];
	now = ktime_get_mono_fast_ns();
	exec = READ_ONCE(p->se.sum_exec_runtime);

	raw_spin_lock_irqsave(&w->lock, flags);
	if (w->pid != p->pid || w->start_time != p->start_time) {
		/* Evict stale or expired slot (>2s idle) without thrashing active windows. */
		if (!w->pid || now < w->win_start_ns ||
		    now - w->win_start_ns > 2 * OV_WINDOW_NS) {
			w->pid = p->pid;
			w->start_time = p->start_time;
			w->win_start_ns = now;
			w->base_exec_ns = exec;
		}
	} else if (now < w->win_start_ns || now - w->win_start_ns > 2 * OV_WINDOW_NS) {
		w->win_start_ns = now;
		w->base_exec_ns = exec;
	} else if (now - w->win_start_ns >= OV_WINDOW_NS) {
		delta = exec > w->base_exec_ns ? exec - w->base_exec_ns : 0;
		w->win_start_ns = now;
		w->base_exec_ns = exec;
		eval = true;
	}
	raw_spin_unlock_irqrestore(&w->lock, flags);

	if (!eval)
		return;
	if (delta >= OV_RUNTIME_THRESH_NS) {
		if (!(marble_sa_abnormal_flags(p) & MSA_ABNORMAL_OVERLOAD)) {
			marble_sa_set_abnormal_flag(p, MSA_ABNORMAL_OVERLOAD);
			ov_record_task(p);
		}
	} else if (marble_sa_abnormal_flags(p) & MSA_ABNORMAL_OVERLOAD) {
		marble_sa_set_abnormal_flag(p, 0);
	}
}

static bool marble_skip_fbt_cpu(struct task_struct *p, int src_cpu, int dst_cpu)
{
	const struct walt_task_struct *wts;

	(void)src_cpu;
	if (!READ_ONCE(skip_goplus_enabled) || dst_cpu != OV_PRIME_CPU || !p)
		return false;
	wts = marble_sa_wts(p);
	if (marble_sa_current(wts) &&
	    (READ_ONCE(wts->sa_im) & MSA_IM_COMPRESS_THREAD) &&
	    (READ_ONCE(marble_sa.scene) &
	     (MSA_LAUNCH | MSA_SLIDE | MSA_ANIM_START | MSA_ANIM |
	      MSA_INPUT | MSA_LAUNCHER_SI)))
		return true;
	if (!(marble_sa_abnormal_flags(p) & MSA_ABNORMAL_OVERLOAD))
		return false;
	return !ov_is_top_or_exempt(p);
}

static const struct marble_overload_ops ov_walt_ops = {
	.test_overload = marble_test_overload,
	.skip_fbt_cpu = marble_skip_fbt_cpu,
};

enum ov_node { OV_ENABLE, OV_SKIP_GOPLUS, OV_INFO };

static int ov_show(struct seq_file *m, void *unused)
{
	enum ov_node node = (unsigned long)m->private;
	struct ov_record snap[OV_RING_SIZE];
	unsigned long flags;
	unsigned int i, cnt, first;

	if (!ov_privileged())
		return -EPERM;
	if (node == OV_ENABLE) {
		seq_printf(m, "%u\n", READ_ONCE(abnormal_enable));
	} else if (node == OV_SKIP_GOPLUS) {
		seq_printf(m, "%u\n", READ_ONCE(skip_goplus_enabled));
	} else {
		raw_spin_lock_irqsave(&ov_ring_lock, flags);
		cnt = ov_count;
		first = ov_head - cnt;
		memcpy(snap, ov_ring, sizeof(snap));
		raw_spin_unlock_irqrestore(&ov_ring_lock, flags);
		for (i = 0; i < cnt; i++) {
			struct ov_record *r = &snap[(first + i) % OV_RING_SIZE];

			seq_printf(m, "ts=%llu pid=%d tgid=%d comm=%s\n",
				   r->ts_ms, r->pid, r->tgid, r->comm);
		}
	}
	return 0;
}

static int ov_open(struct inode *inode, struct file *file)
{
	return single_open(file, ov_show, pde_data(inode));
}

static ssize_t ov_write(struct file *file, const char __user *buf, size_t count, loff_t *pos)
{
	enum ov_node node = (unsigned long)pde_data(file_inode(file));
	char text[16];
	u32 val;

	if (!ov_privileged() || node == OV_INFO)
		return -EPERM;
	if (!count || count >= sizeof(text))
		return -EINVAL;
	if (copy_from_user(text, buf, count))
		return -EFAULT;
	if (memchr(text, '\0', count))
		return -EINVAL;
	text[count] = '\0';
	if (kstrtou32(strim(text), 10, &val) || val > 1)
		return -EINVAL;
	if (node == OV_ENABLE) {
		WRITE_ONCE(abnormal_enable, val);
		if (!val)
			marble_sa_clear_all_abnormal();
	} else {
		WRITE_ONCE(skip_goplus_enabled, val);
	}
	return count;
}

static const struct proc_ops ov_ops = {
	.proc_open = ov_open,
	.proc_read = seq_read,
	.proc_write = ov_write,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

static int __init marble_ov_init(void)
{
	struct proc_dir_entry *parent = marble_sa_proc_root();
	struct proc_dir_entry *e;
	unsigned int i;
	int ret = -ENOMEM;

	for (i = 0; i < OV_HASH_SIZE; i++)
		raw_spin_lock_init(&ov_tbl[i].lock);

	ov_dir = proc_mkdir("task_overload", parent);
	if (!ov_dir)
		return -ENOMEM;

	e = proc_create_data("abnormal_enable", 0660, ov_dir, &ov_ops, (void *)OV_ENABLE);
	if (!e)
		goto err;
	proc_set_user(e, GLOBAL_ROOT_UID, KGIDT_INIT(1000));

	e = proc_create_data("skip_goplus_enabled", 0660, ov_dir, &ov_ops, (void *)OV_SKIP_GOPLUS);
	if (!e)
		goto err;
	proc_set_user(e, GLOBAL_ROOT_UID, KGIDT_INIT(1000));

	e = proc_create_data("abnormal_task_info", 0440, ov_dir, &ov_ops, (void *)OV_INFO);
	if (!e)
		goto err;
	proc_set_user(e, GLOBAL_ROOT_UID, KGIDT_INIT(1000));

	ret = walt_register_overload_ops(&ov_walt_ops);
	if (ret)
		goto err;
	return 0;

err:
	proc_remove(ov_dir);
	ov_dir = NULL;
	return ret ? ret : -ENOMEM;
}

static void __exit marble_ov_exit(void)
{
	walt_unregister_overload_ops(&ov_walt_ops);
	marble_sa_clear_all_abnormal();
	proc_remove(ov_dir);
	ov_dir = NULL;
}

module_init(marble_ov_init);
module_exit(marble_ov_exit);
MODULE_SOFTDEP("pre: sched-walt oplus_bsp_sched_assist");
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Marble task overload detector and Prime CPU guard");
