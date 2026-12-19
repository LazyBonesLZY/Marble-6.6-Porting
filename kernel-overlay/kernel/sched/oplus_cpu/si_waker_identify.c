// SPDX-License-Identifier: GPL-2.0-only
/*
 * Marble waker_identify (/proc/waker_identify nodes).
 * Hooks exported tracepoint sched_waking to record top waker->wakee pairs
 * and RT wake statistics in a bounded spinlock-protected table.
 */
#include <linux/proc_fs.h>
#include <linux/sched/rt.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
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

static DEFINE_SPINLOCK(wi_lock);
static struct wi_entry wi_table[WI_MAX_ENTRIES];
static bool wi_enabled;
static bool wi_debug;
static bool wi_hooked;
static u64 wi_total_wakes;
static u64 wi_rt_wakes;
static struct proc_dir_entry *wi_dir;
static struct proc_dir_entry *wi_entries[4];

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
	now = ktime_get_ns();

	spin_lock_irqsave(&wi_lock, flags);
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
	spin_unlock_irqrestore(&wi_lock, flags);
	if (READ_ONCE(wi_debug))
		pr_info_ratelimited("waker_identify: %d(%s) -> %d(%s) rt=%u\n",
				    waker_pid, waker->comm, wakee_pid, p->comm, is_rt);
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
	spin_lock_irqsave(&wi_lock, flags);
	memcpy(snap, wi_table, sizeof(wi_table));
	total = wi_total_wakes;
	rtt = wi_rt_wakes;
	spin_unlock_irqrestore(&wi_lock, flags);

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
	spin_lock_irqsave(&wi_lock, flags);
	if (node == WI_ENABLE) {
		WRITE_ONCE(wi_enabled, val != 0);
		if (!val) {
			memset(wi_table, 0, sizeof(wi_table));
			wi_total_wakes = 0;
			wi_rt_wakes = 0;
		}
	} else {
		WRITE_ONCE(wi_debug, val != 0);
	}
	spin_unlock_irqrestore(&wi_lock, flags);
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
	int ret;

	ret = register_trace_sched_waking(wi_on_waking, NULL);
	if (ret)
		return ret;
	wi_hooked = true;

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
	WRITE_ONCE(wi_enabled, false);
	if (wi_hooked) {
		unregister_trace_sched_waking(wi_on_waking, NULL);
		tracepoint_synchronize_unregister();
		wi_hooked = false;
	}
}
