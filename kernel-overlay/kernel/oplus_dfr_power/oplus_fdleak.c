// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPlus FD-leak detector (/proc/fdleak_detect) for Marble 6.6.165.
 * Uses safe periodic workqueue FD counting (no kretprobes, no kallsyms).
 */
#define pr_fmt(fmt) "oplus_fdleak: " fmt

#include <linux/capability.h>
#include <linux/cred.h>
#include <linux/fdtable.h>
#include <linux/ktime.h>
#include <linux/mutex.h>
#include <linux/proc_fs.h>
#include <linux/rcupdate.h>
#include <linux/sched/signal.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/uidgid.h>
#include <linux/workqueue.h>

#define CREATE_TRACE_POINTS
#include "fdleak_trace.h"
#include "dfr_stability_internal.h"

#define FDLEAK_APPID		20120
#define FDLEAK_DCS_TAG		"CriticalLog"
#define FDLEAK_DCS_EVENTID	"oplus_fdleak"
#define FDLEAK_SCAN_INTERVAL_MS	10000
#define TASK_WHITE_LIST_MAX	64
#define MAX_REPORT_ENTRIES	64
#define FDLEAK_COMM_LEN		24

struct fdleak_wl_entry {
	char comm[FDLEAK_COMM_LEN];
	int load_threshold;
	int dump_threshold;
};

struct fdleak_report_entry {
	pid_t leader_pid;
	u64 start_time;
	bool reported;
};

static DEFINE_MUTEX(fdleak_lock);
static int fdleak_enable;
static struct proc_dir_entry *fdleak_proc;
static struct delayed_work fdleak_scan_work;

static struct fdleak_wl_entry white_list[TASK_WHITE_LIST_MAX] = {
	{ "fdleak_example", 2048, 2560 },
	{ "composer", 19500, 20000 },
	{ "surfaceflinger", 19500, 20000 },
};

static struct fdleak_report_entry report_entries[MAX_REPORT_ENTRIES];
static unsigned int report_next;

static int count_fd_cb(const void *priv, struct file *file, unsigned int fd)
{
	int *cnt = (int *)priv;

	(*cnt)++;
	return 0;
}

static bool fdleak_mark_reported(pid_t pid, u64 start_time)
{
	int i, empty = -1;

	for (i = 0; i < MAX_REPORT_ENTRIES; i++) {
		if (report_entries[i].leader_pid == pid &&
		    report_entries[i].start_time == start_time) {
			if (report_entries[i].reported)
				return false;
			report_entries[i].reported = true;
			return true;
		}
		if (empty < 0 && !report_entries[i].leader_pid)
			empty = i;
	}
	if (empty < 0) {
		empty = (int)(report_next % MAX_REPORT_ENTRIES);
		report_next++;
	}
	report_entries[empty].leader_pid = pid;
	report_entries[empty].start_time = start_time;
	report_entries[empty].reported = true;
	return true;
}

static void fdleak_scan_fn(struct work_struct *work)
{
	struct task_struct *p;
	int i;

	mutex_lock(&fdleak_lock);
	if (!fdleak_enable) {
		mutex_unlock(&fdleak_lock);
		return;
	}

	rcu_read_lock();
	for_each_process(p) {
		int threshold = 0, fd_cnt = 0;
		pid_t pid;
		u64 start_time;
		char comm[TASK_COMM_LEN];

		if (p->flags & PF_KTHREAD)
			continue;

		for (i = 0; i < TASK_WHITE_LIST_MAX; i++) {
			if (!white_list[i].comm[0])
				break;
			if (!strcmp(p->comm, white_list[i].comm)) {
				threshold = white_list[i].load_threshold;
				break;
			}
		}
		if (threshold <= 0)
			continue;

		task_lock(p);
		if (p->files)
			iterate_fd(p->files, 0, count_fd_cb, &fd_cnt);
		task_unlock(p);

		if (fd_cnt < threshold)
			continue;

		pid = p->pid;
		start_time = p->start_time;
		strscpy(comm, p->comm, sizeof(comm));
		if (fdleak_mark_reported(pid, start_time)) {
			trace_oplus_fdleak(ktime_to_ms(ktime_get_boottime()),
					   FDLEAK_APPID, FDLEAK_DCS_TAG,
					   FDLEAK_DCS_EVENTID, pid, comm, fd_cnt);
			pr_warn("FDLEAK %s:%d open_fds=%d threshold=%d\n",
				comm, pid, fd_cnt, threshold);
		}
	}
	rcu_read_unlock();

	queue_delayed_work(system_power_efficient_wq, &fdleak_scan_work,
			   msecs_to_jiffies(FDLEAK_SCAN_INTERVAL_MS));
	mutex_unlock(&fdleak_lock);
}

static int fdleak_show(struct seq_file *m, void *v)
{
	int i;

	mutex_lock(&fdleak_lock);
	seq_printf(m, "fdleak_enable = %d\n\n", fdleak_enable);
	for (i = 0; i < TASK_WHITE_LIST_MAX; i++) {
		if (!white_list[i].comm[0])
			break;
		seq_printf(m,
			   "fdleak_detect_task = %s load_threshold = %d dump_threshold = %d\n",
			   white_list[i].comm, white_list[i].load_threshold,
			   white_list[i].dump_threshold);
	}
	mutex_unlock(&fdleak_lock);
	return 0;
}

static int fdleak_open(struct inode *inode, struct file *file)
{
	return single_open(file, fdleak_show, NULL);
}

static ssize_t fdleak_write(struct file *file, const char __user *buf,
			    size_t count, loff_t *off)
{
	char kbuf[64], cmd[FDLEAK_COMM_LEN];
	int load_th, dump_th, enable_val, i;
	size_t n = min_t(size_t, count, sizeof(kbuf) - 1);

	if (!capable(CAP_SYS_ADMIN) && !uid_eq(current_uid(), KUIDT_INIT(1000)))
		return -EPERM;

	if (copy_from_user(kbuf, buf, n))
		return -EFAULT;
	kbuf[n] = '\0';

	if (sscanf(kbuf, "%15s %d %d", cmd, &load_th, &dump_th) == 3) {
		if (load_th <= 0 || dump_th < load_th)
			return -EINVAL;
		mutex_lock(&fdleak_lock);
		for (i = 0; i < TASK_WHITE_LIST_MAX; i++) {
			if (!white_list[i].comm[0] || !strcmp(white_list[i].comm, cmd)) {
				strscpy(white_list[i].comm, cmd, sizeof(white_list[i].comm));
				white_list[i].load_threshold = load_th;
				white_list[i].dump_threshold = dump_th;
				break;
			}
		}
		mutex_unlock(&fdleak_lock);
		return count;
	}

	if (sscanf(kbuf, "%15s %d", cmd, &enable_val) == 2 && !strcmp(cmd, "enable")) {
		mutex_lock(&fdleak_lock);
		fdleak_enable = enable_val ? 1 : 0;
		if (fdleak_enable)
			queue_delayed_work(system_power_efficient_wq,
					   &fdleak_scan_work,
					   msecs_to_jiffies(FDLEAK_SCAN_INTERVAL_MS));
		else
			cancel_delayed_work(&fdleak_scan_work);
		mutex_unlock(&fdleak_lock);
		return count;
	}

	return -EINVAL;
}

static const struct proc_ops fdleak_fops = {
	.proc_open	= fdleak_open,
	.proc_read	= seq_read,
	.proc_write	= fdleak_write,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

int dfr_fdleak_init(void)
{
	INIT_DEFERRABLE_WORK(&fdleak_scan_work, fdleak_scan_fn);
	fdleak_proc = proc_create("fdleak_detect", 0660, NULL, &fdleak_fops);
	if (!fdleak_proc)
		return -ENOMEM;
	proc_set_user(fdleak_proc, GLOBAL_ROOT_UID, KGIDT_INIT(1000));
	return 0;
}

void dfr_fdleak_exit(void)
{
	proc_remove(fdleak_proc);
	fdleak_proc = NULL;
	mutex_lock(&fdleak_lock);
	fdleak_enable = 0;
	mutex_unlock(&fdleak_lock);
	cancel_delayed_work_sync(&fdleak_scan_work);
}
