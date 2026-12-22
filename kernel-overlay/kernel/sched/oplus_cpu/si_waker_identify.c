// SPDX-License-Identifier: GPL-2.0-only
/*
 * Marble waker_identify (/proc/waker_identify nodes).
 * Hooks exported tracepoint sched_waking to record top waker->wakee pairs
 * and RT wake statistics in a bounded spinlock-protected table.
 */
#include <linux/irq_work.h>
#include <linux/mutex.h>
#include <linux/proc_fs.h>
#include <linux/workqueue.h>
#include <linux/sched/rt.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/timekeeping.h>
#include <linux/tracepoint.h>
#include <linux/uaccess.h>
#include <trace/events/sched.h>
#include "schedinfo_internal.h"

#define WI_MAX_ENTRIES	64U

struct wi_entry {
	pid_t waker_pid;
	pid_t wakee_pid;
	char waker_comm[TASK_COMM_LEN];
	char wakee_comm[TASK_COMM_LEN];
	u64 count;
	u64 rt_count;
	u64 last_ns;
	bool used;
};

static DEFINE_RAW_SPINLOCK(wi_lock);
static DEFINE_MUTEX(wi_ctrl_lock);
static struct wi_entry wi_table[WI_MAX_ENTRIES];
static bool wi_enabled;
static bool wi_debug;
static bool wi_hooked;
static u64 wi_total_wakes;
static u64 wi_rt_wakes;
static struct proc_dir_entry *wi_dir;
static struct proc_dir_entry *wi_entries[4];

#define WI_DBG_RING_SIZE	32U

struct wi_dbg_msg {
	pid_t waker_pid;
	pid_t wakee_pid;
	char waker_comm[TASK_COMM_LEN];
	char wakee_comm[TASK_COMM_LEN];
	bool is_rt;
};

static DEFINE_RAW_SPINLOCK(wi_dbg_lock);
static struct wi_dbg_msg wi_dbg_ring[WI_DBG_RING_SIZE];
static unsigned int wi_dbg_head;
static unsigned int wi_dbg_tail;

static void wi_dbg_work_fn(struct work_struct *work)
{
	struct wi_dbg_msg msg;
	unsigned long flags;

	for (;;) {
		raw_spin_lock_irqsave(&wi_dbg_lock, flags);
		if (wi_dbg_tail == wi_dbg_head) {
			raw_spin_unlock_irqrestore(&wi_dbg_lock, flags);
			break;
		}
		msg = wi_dbg_ring[wi_dbg_tail % WI_DBG_RING_SIZE];
		wi_dbg_tail++;
		raw_spin_unlock_irqrestore(&wi_dbg_lock, flags);

		pr_info_ratelimited("waker_identify: %d(%s) -> %d(%s) rt=%u\n",
				    msg.waker_pid, msg.waker_comm,
				    msg.wakee_pid, msg.wakee_comm, msg.is_rt);
	}
}

static DECLARE_WORK(wi_dbg_work, wi_dbg_work_fn);

static void wi_dbg_irq_fn(struct irq_work *work)
{
	schedule_work(&wi_dbg_work);
}

static DEFINE_IRQ_WORK(wi_dbg_irq_work, wi_dbg_irq_fn);

static void wi_defer_debug_log(pid_t waker_pid, const char *waker_comm,
			       pid_t wakee_pid, const char *wakee_comm, bool is_rt)
{
	unsigned long flags;
	bool kick = false;

	raw_spin_lock_irqsave(&wi_dbg_lock, flags);
	if (wi_dbg_head - wi_dbg_tail < WI_DBG_RING_SIZE) {
		struct wi_dbg_msg *m = &wi_dbg_ring[wi_dbg_head % WI_DBG_RING_SIZE];

		m->waker_pid = waker_pid;
		m->wakee_pid = wakee_pid;
		memcpy(m->waker_comm, waker_comm, TASK_COMM_LEN);
		m->waker_comm[TASK_COMM_LEN - 1] = '\0';
		memcpy(m->wakee_comm, wakee_comm, TASK_COMM_LEN);
		m->wakee_comm[TASK_COMM_LEN - 1] = '\0';
		m->is_rt = is_rt;
		wi_dbg_head++;
		kick = true;
	}
	raw_spin_unlock_irqrestore(&wi_dbg_lock, flags);

	if (kick)
		irq_work_queue(&wi_dbg_irq_work);
}

enum wi_node {
	WI_INFO = 0,
	WI_RT_INFO,
	WI_ENABLE,
	WI_DEBUG,
};

static void wi_on_waking(void *unused, struct task_struct *p)
{
	struct task_struct *waker = current;
	pid_t waker_pid, wakee_pid;
	unsigned long flags;
	struct wi_entry *slot = NULL, *oldest = NULL;
	bool is_rt;
	u64 now;
	int i;

	if (!READ_ONCE(wi_enabled) || !p || !waker)
		return;
	waker_pid = waker->pid;
	wakee_pid = p->pid;
	is_rt = rt_task(p);
	now = ktime_get_mono_fast_ns();

	if (!raw_spin_trylock_irqsave(&wi_lock, flags))
		return;
	if (!wi_enabled)
		goto out;
	wi_total_wakes++;
	if (is_rt)
		wi_rt_wakes++;
	for (i = 0; i < WI_MAX_ENTRIES; i++) {
		struct wi_entry *e = &wi_table[i];

		if (e->used && e->waker_pid == waker_pid && e->wakee_pid == wakee_pid) {
			slot = e;
			break;
		}
		if (!slot && !e->used)
			slot = e;
		if (!oldest || e->last_ns < oldest->last_ns)
			oldest = e;
	}
	if (!slot)
		slot = oldest;
	if (!slot->used || slot->waker_pid != waker_pid || slot->wakee_pid != wakee_pid) {
		slot->used = true;
		slot->waker_pid = waker_pid;
		slot->wakee_pid = wakee_pid;
		memcpy(slot->waker_comm, waker->comm, TASK_COMM_LEN);
		slot->waker_comm[TASK_COMM_LEN - 1] = '\0';
		memcpy(slot->wakee_comm, p->comm, TASK_COMM_LEN);
		slot->wakee_comm[TASK_COMM_LEN - 1] = '\0';
		slot->count = 0;
		slot->rt_count = 0;
	}
	slot->count++;
	if (is_rt)
		slot->rt_count++;
	slot->last_ns = now;
out:
	raw_spin_unlock_irqrestore(&wi_lock, flags);
	if (READ_ONCE(wi_debug))
		wi_defer_debug_log(waker_pid, waker->comm, wakee_pid, p->comm, is_rt);
}

static int wi_show(struct seq_file *m, void *unused)
{
	enum wi_node node = (unsigned long)m->private;
	struct wi_entry *snap;
	unsigned long flags;
	u64 total, rtt;
	int i;

	if (!si_privileged())
		return -EPERM;
	if (node == WI_ENABLE) {
		seq_printf(m, "%u\n", READ_ONCE(wi_enabled));
		return 0;
	}
	if (node == WI_DEBUG) {
		seq_printf(m, "%u\n", READ_ONCE(wi_debug));
		return 0;
	}
	snap = kvmalloc(sizeof(wi_table), GFP_KERNEL);
	if (!snap)
		return -ENOMEM;
	raw_spin_lock_irqsave(&wi_lock, flags);
	memcpy(snap, wi_table, sizeof(wi_table));
	total = wi_total_wakes;
	rtt = wi_rt_wakes;
	raw_spin_unlock_irqrestore(&wi_lock, flags);

	seq_printf(m, "total_wakes=%llu rt_wakes=%llu\n", total, rtt);
	for (i = 0; i < WI_MAX_ENTRIES; i++) {
		const struct wi_entry *e = &snap[i];

		if (!e->used)
			continue;
		if (node == WI_RT_INFO && !e->rt_count)
			continue;
		seq_printf(m, "waker=%d(%s) wakee=%d(%s) cnt=%llu rt=%llu\n",
			   e->waker_pid, e->waker_comm,
			   e->wakee_pid, e->wakee_comm,
			   e->count, e->rt_count);
	}
	kvfree(snap);
	return 0;
}

static int wi_open(struct inode *inode, struct file *file)
{
	return single_open(file, wi_show, pde_data(inode));
}

static ssize_t wi_write(struct file *f, const char __user *buf, size_t n, loff_t *pos)
{
	enum wi_node node = (unsigned long)pde_data(file_inode(f));
	char text[16];
	unsigned int val;
	unsigned long flags;

	if (!si_privileged())
		return -EPERM;
	if (node != WI_ENABLE && node != WI_DEBUG)
		return -EPERM;
	if (!n || n >= sizeof(text))
		return -EINVAL;
	if (copy_from_user(text, buf, n))
		return -EFAULT;
	if (memchr(text, 0, n))
		return -EINVAL;
	text[n] = '\0';
	if (kstrtouint(strim(text), 10, &val) || val > 1)
		return -EINVAL;
	mutex_lock(&wi_ctrl_lock);
	if (node == WI_ENABLE) {
		int ret = 0;

		if (val) {
			if (!wi_hooked) {
				ret = register_trace_sched_waking(wi_on_waking, NULL);
				if (ret) {
					mutex_unlock(&wi_ctrl_lock);
					return ret;
				}
				wi_hooked = true;
			}
			raw_spin_lock_irqsave(&wi_lock, flags);
			WRITE_ONCE(wi_enabled, true);
			raw_spin_unlock_irqrestore(&wi_lock, flags);
		} else {
			raw_spin_lock_irqsave(&wi_lock, flags);
			WRITE_ONCE(wi_enabled, false);
			memset(wi_table, 0, sizeof(wi_table));
			wi_total_wakes = 0;
			wi_rt_wakes = 0;
			raw_spin_unlock_irqrestore(&wi_lock, flags);
			if (wi_hooked) {
				unregister_trace_sched_waking(wi_on_waking, NULL);
				tracepoint_synchronize_unregister();
				wi_hooked = false;
			}
		}
	} else {
		raw_spin_lock_irqsave(&wi_lock, flags);
		WRITE_ONCE(wi_debug, val != 0);
		raw_spin_unlock_irqrestore(&wi_lock, flags);
	}
	mutex_unlock(&wi_ctrl_lock);
	return n;
}

static const struct proc_ops wi_ops = {
	.proc_open = wi_open,
	.proc_read = seq_read,
	.proc_write = wi_write,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

int si_waker_identify_init(void)
{
	static const char * const names[4] = {
		[WI_INFO] = "waker_info",
		[WI_RT_INFO] = "rt_info",
		[WI_ENABLE] = "enable",
		[WI_DEBUG] = "debug_enable",
	};
	unsigned long i;

	wi_dir = proc_mkdir("waker_identify", NULL);
	if (!wi_dir) {
		si_waker_identify_exit();
		return -ENOMEM;
	}
	for (i = 0; i < ARRAY_SIZE(names); i++) {
		wi_entries[i] = proc_create_data(names[i],
						 i <= WI_RT_INFO ? 0440 : 0660,
						 wi_dir, &wi_ops, (void *)i);
		if (!wi_entries[i]) {
			si_waker_identify_exit();
			return -ENOMEM;
		}
		proc_set_user(wi_entries[i], GLOBAL_ROOT_UID, KGIDT_INIT(1000));
	}
	return 0;
}

void si_waker_identify_exit(void)
{
	int i;

	for (i = ARRAY_SIZE(wi_entries) - 1; i >= 0; i--) {
		proc_remove(wi_entries[i]);
		wi_entries[i] = NULL;
	}
	proc_remove(wi_dir);
	wi_dir = NULL;
	mutex_lock(&wi_ctrl_lock);
	WRITE_ONCE(wi_enabled, false);
	if (wi_hooked) {
		unregister_trace_sched_waking(wi_on_waking, NULL);
		tracepoint_synchronize_unregister();
		wi_hooked = false;
	}
	mutex_unlock(&wi_ctrl_lock);
	irq_work_sync(&wi_dbg_irq_work);
	cancel_work_sync(&wi_dbg_work);
}
