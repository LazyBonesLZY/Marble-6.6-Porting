// SPDX-License-Identifier: GPL-2.0-only
/*
 * Alarmtimer wakeup attribution using native 6.6 tracepoints
 * (no kprobes, no kallsyms_lookup_name).
 */
#define pr_fmt(fmt) "oplus_alarmtimer_hook: " fmt

#include <linux/alarmtimer.h>
#include <linux/capability.h>
#include <linux/cred.h>
#include <linux/kallsyms.h>
#include <linux/ktime.h>
#include <linux/proc_fs.h>
#include <linux/sched.h>
#include <linux/seq_file.h>
#include <linux/spinlock.h>
#include <linux/suspend.h>
#include <linux/tracepoint.h>
#include <linux/uaccess.h>
#include <linux/workqueue.h>

#include "oplus_dfr_power_internal.h"

#define NON_TIMERFD_ALARM_MAX	50
#define ALARM_STAT_ARRAY_SIZE	50
#define ALARM_FIRED_RING_SIZE	16

struct oplus_alarm_info {
	char comm[TASK_COMM_LEN];
	pid_t pid;
	s64 exp_ms;
	void *func;
};

struct oplus_alarm_stat {
	char comm[TASK_COMM_LEN];
	pid_t pid;
	unsigned int cnt;
};

struct oplus_fired_item {
	s64 exp_ms;
	void *func;
	bool from_timerfd;
};

static DEFINE_SPINLOCK(alarm_lock);
static DEFINE_MUTEX(alarm_toggle_lock);

static struct oplus_alarm_info ntf_ring[NON_TIMERFD_ALARM_MAX];
static unsigned int ntf_end;
static struct oplus_alarm_stat alarm_stats[ALARM_STAT_ARRAY_SIZE];
static unsigned int alarm_stats_cnt;
static struct oplus_fired_item fired_ring[ALARM_FIRED_RING_SIZE];
static unsigned int fired_head;
static unsigned int fired_tail;

static struct workqueue_struct *alarm_wq;
static struct work_struct fired_drain_work;
static struct tracepoint *tp_alarm_start;
static struct tracepoint *tp_alarm_fired;
static bool tp_registered;
static bool alarmtimer_hook_on = true;
static void *cached_timerfd_func;

static struct proc_dir_entry *alarm_on_proc;
static struct proc_dir_entry *timer_stats_proc;

static bool is_timerfd_alarmproc_fn(void *fn)
{
	char sym[KSYM_SYMBOL_LEN];

	if (!fn)
		return false;
	if (READ_ONCE(cached_timerfd_func))
		return fn == READ_ONCE(cached_timerfd_func);

	sym[0] = '\0';
	sprint_symbol_no_offset(sym, (unsigned long)fn);
	if (!strcmp(sym, "timerfd_alarmproc")) {
		WRITE_ONCE(cached_timerfd_func, fn);
		return true;
	}
	return false;
}

static void alarm_stat_add_locked(pid_t pid, const char *comm, const char *fallback)
{
	const char *name = (comm && comm[0]) ? comm : fallback;
	unsigned int i;

	for (i = 0; i < alarm_stats_cnt; i++) {
		if (alarm_stats[i].pid == pid &&
		    !strncmp(alarm_stats[i].comm, name, TASK_COMM_LEN)) {
			alarm_stats[i].cnt++;
			return;
		}
	}

	if (alarm_stats_cnt >= ALARM_STAT_ARRAY_SIZE)
		return;

	i = alarm_stats_cnt++;
	alarm_stats[i].pid = pid;
	strscpy(alarm_stats[i].comm, name, sizeof(alarm_stats[i].comm));
	alarm_stats[i].cnt = 1;
}

static void alarm_start_probe(void *unused, struct alarm *alarm, ktime_t now)
{
	unsigned long flags;
	struct oplus_alarm_info *slot;
	void *cached;

	if (!alarm || !alarm->function)
		return;

	/* Never call sprint_symbol_no_offset() inside alarmtimer_start context. */
	cached = READ_ONCE(cached_timerfd_func);
	if (cached && alarm->function == cached)
		return;

	spin_lock_irqsave(&alarm_lock, flags);
	slot = &ntf_ring[ntf_end];
	strscpy(slot->comm, current->comm, sizeof(slot->comm));
	slot->pid = current->pid;
	slot->exp_ms = ktime_to_ms(alarm->node.expires);
	slot->func = alarm->function;
	ntf_end = (ntf_end + 1) % NON_TIMERFD_ALARM_MAX;
	spin_unlock_irqrestore(&alarm_lock, flags);
}

static void alarm_fired_work_fn(struct work_struct *work)
{
	unsigned long flags;
	char comm[TASK_COMM_LEN];
	char fallback[TASK_COMM_LEN];
	unsigned int i;

	for (;;) {
		struct oplus_fired_item item;
		bool found = false;
		bool from_timerfd;
		pid_t pid = 0;

		spin_lock_irqsave(&alarm_lock, flags);
		if (fired_tail == fired_head) {
			spin_unlock_irqrestore(&alarm_lock, flags);
			break;
		}
		item = fired_ring[fired_tail];
		fired_tail = (fired_tail + 1) % ALARM_FIRED_RING_SIZE;
		spin_unlock_irqrestore(&alarm_lock, flags);

		from_timerfd = item.from_timerfd;
		if (!from_timerfd)
			from_timerfd = is_timerfd_alarmproc_fn(item.func);

		spin_lock_irqsave(&alarm_lock, flags);
		if (!from_timerfd) {
			for (i = 0; i < NON_TIMERFD_ALARM_MAX; i++) {
				if (ntf_ring[i].exp_ms == item.exp_ms &&
				    ntf_ring[i].func == item.func) {
					strscpy(comm, ntf_ring[i].comm,
						sizeof(comm));
					pid = ntf_ring[i].pid;
					memset(&ntf_ring[i], 0,
					       sizeof(ntf_ring[i]));
					found = true;
					break;
				}
			}
		}

		if (found) {
			alarm_stat_add_locked(pid, comm, "kernel_alarm");
		} else {
			strscpy(fallback,
				from_timerfd ? "timerfd" : "kernel_alarm",
				sizeof(fallback));
			comm[0] = '\0';
			alarm_stat_add_locked(0, comm, fallback);
		}
		spin_unlock_irqrestore(&alarm_lock, flags);

		pr_info("fired alarm exp_ms=%lld func=%ps pid=%d comm=%s\n",
			item.exp_ms, item.func, pid,
			found ? comm : (from_timerfd ? "timerfd" : "unknown"));
	}
}

static void alarm_fired_probe(void *unused, struct alarm *alarm, ktime_t now)
{
	unsigned long flags;
	unsigned int next_head;

	if (!alarm || pm_suspend_target_state != PM_SUSPEND_TO_IDLE)
		return;

	spin_lock_irqsave(&alarm_lock, flags);
	next_head = (fired_head + 1) % ALARM_FIRED_RING_SIZE;
	if (next_head != fired_tail) {
		fired_ring[fired_head].exp_ms = ktime_to_ms(alarm->node.expires);
		fired_ring[fired_head].func = alarm->function;
		fired_ring[fired_head].from_timerfd = alarm->function &&
			alarm->function == READ_ONCE(cached_timerfd_func);
		fired_head = next_head;
	}
	spin_unlock_irqrestore(&alarm_lock, flags);

	if (alarm_wq)
		queue_work(alarm_wq, &fired_drain_work);
}

static int alarm_tp_register(void)
{
	int ret;

	if (tp_registered)
		return 0;

	if (!tp_alarm_start)
		tp_alarm_start = oplus_find_tracepoint("alarmtimer_start");
	if (!tp_alarm_fired)
		tp_alarm_fired = oplus_find_tracepoint("alarmtimer_fired");
	if (!tp_alarm_start || !tp_alarm_fired) {
		pr_warn("alarmtimer tracepoints unavailable\n");
		return -ENOENT;
	}

	ret = tracepoint_probe_register(tp_alarm_start, alarm_start_probe, NULL);
	if (ret)
		return ret;

	ret = tracepoint_probe_register(tp_alarm_fired, alarm_fired_probe, NULL);
	if (ret) {
		tracepoint_probe_unregister(tp_alarm_start, alarm_start_probe, NULL);
		tracepoint_synchronize_unregister();
		return ret;
	}

	tp_registered = true;
	return 0;
}

static void alarm_tp_unregister(void)
{
	if (!tp_registered)
		return;

	tracepoint_probe_unregister(tp_alarm_fired, alarm_fired_probe, NULL);
	tracepoint_probe_unregister(tp_alarm_start, alarm_start_probe, NULL);
	tracepoint_synchronize_unregister();
	tp_registered = false;
}

static int alarm_hook_on_show(struct seq_file *seq, void *v)
{
	seq_printf(seq, "%d\n", READ_ONCE(alarmtimer_hook_on));
	return 0;
}

static int alarm_hook_on_open(struct inode *inode, struct file *file)
{
	return single_open(file, alarm_hook_on_show, NULL);
}

static bool pm_lpm_write_privileged(void)
{
	return capable(CAP_SYS_ADMIN) ||
	       uid_eq(current_uid(), KUIDT_INIT(1000));
}

static ssize_t alarm_hook_on_write(struct file *file, const char __user *buff,
				   size_t len, loff_t *data)
{
	char buf[16];
	unsigned int val = 0;
	int ret;

	if (!pm_lpm_write_privileged())
		return -EPERM;
	if (len == 0 || len >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, buff, len))
		return -EFAULT;
	buf[len] = '\0';

	ret = kstrtouint(strim(buf), 10, &val);
	if (ret)
		return ret;

	mutex_lock(&alarm_toggle_lock);
	if (val && !alarmtimer_hook_on) {
		ret = alarm_tp_register();
		if (!ret)
			alarmtimer_hook_on = true;
	} else if (!val && alarmtimer_hook_on) {
		alarm_tp_unregister();
		alarmtimer_hook_on = false;
	}
	mutex_unlock(&alarm_toggle_lock);

	return ret ? ret : (ssize_t)len;
}

static const struct proc_ops alarm_hook_on_fops = {
	.proc_open	= alarm_hook_on_open,
	.proc_read	= seq_read,
	.proc_write	= alarm_hook_on_write,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static int timer_stats_show(struct seq_file *seq, void *v)
{
	unsigned long flags;
	unsigned int i;

	seq_puts(seq, "PID      comm                 cnt\n");
	spin_lock_irqsave(&alarm_lock, flags);
	for (i = 0; i < alarm_stats_cnt; i++) {
		seq_printf(seq, "%-8d %-20s %u\n",
			   alarm_stats[i].pid,
			   alarm_stats[i].comm[0] ? alarm_stats[i].comm : "unnamed",
			   alarm_stats[i].cnt);
	}
	spin_unlock_irqrestore(&alarm_lock, flags);
	return 0;
}

static int timer_stats_open(struct inode *inode, struct file *file)
{
	return single_open(file, timer_stats_show, NULL);
}

static ssize_t timer_stats_write(struct file *file, const char __user *buff,
				 size_t len, loff_t *data)
{
	char buf[16];
	unsigned int val = 1;
	unsigned long flags;
	int ret;

	if (!pm_lpm_write_privileged())
		return -EPERM;
	if (len == 0 || len >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, buff, len))
		return -EFAULT;
	buf[len] = '\0';

	ret = kstrtouint(strim(buf), 10, &val);
	if (ret)
		return ret;

	if (!val) {
		spin_lock_irqsave(&alarm_lock, flags);
		memset(alarm_stats, 0, sizeof(alarm_stats));
		alarm_stats_cnt = 0;
		spin_unlock_irqrestore(&alarm_lock, flags);
	}
	return (ssize_t)len;
}

static const struct proc_ops timer_stats_fops = {
	.proc_open	= timer_stats_open,
	.proc_read	= seq_read,
	.proc_write	= timer_stats_write,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

int pm_alarmtimer_hook_init(void)
{
	struct proc_dir_entry *dir = pm_get_oplus_lpm_dir();

	alarm_wq = alloc_workqueue("oplus_alarm_wq", WQ_UNBOUND | WQ_MEM_RECLAIM, 1);
	if (!alarm_wq)
		return -ENOMEM;

	INIT_WORK(&fired_drain_work, alarm_fired_work_fn);

	if (alarm_tp_register()) {
		alarmtimer_hook_on = false;
		pr_warn("continuing without alarmtimer tracepoints\n");
	}

	if (dir) {
		alarm_on_proc = proc_create("oplus_alarmtimer_hook_on", 0660,
					    dir, &alarm_hook_on_fops);
		if (alarm_on_proc)
			proc_set_user(alarm_on_proc, GLOBAL_ROOT_UID,
				      KGIDT_INIT(1000));
		timer_stats_proc = proc_create("oplus_timer_stats", 0660,
					       dir, &timer_stats_fops);
		if (timer_stats_proc)
			proc_set_user(timer_stats_proc, GLOBAL_ROOT_UID,
				      KGIDT_INIT(1000));
	}
	return 0;
}

void pm_alarmtimer_hook_exit(void)
{
	proc_remove(timer_stats_proc);
	proc_remove(alarm_on_proc);
	timer_stats_proc = NULL;
	alarm_on_proc = NULL;

	mutex_lock(&alarm_toggle_lock);
	alarm_tp_unregister();
	alarmtimer_hook_on = false;
	mutex_unlock(&alarm_toggle_lock);

	if (alarm_wq) {
		cancel_work_sync(&fired_drain_work);
		destroy_workqueue(alarm_wq);
		alarm_wq = NULL;
	}
}
