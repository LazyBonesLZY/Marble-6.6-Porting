// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPlus hung-task enhancement using native 6.6 vendor hooks
 * (android_vh_check_uninterruptible_tasks{,_dn}).
 * Safe defaults on Marble: panic_on_hung=0, kill_on_hung=0 (no BUG()).
 */
#define pr_fmt(fmt) "oplus_hung_task: " fmt

#include <linux/cred.h>
#include <linux/debug_locks.h>
#include <linux/jiffies.h>
#include <linux/ktime.h>
#include <linux/nmi.h>
#include <linux/proc_fs.h>
#include <linux/sched/debug.h>
#include <linux/sched/signal.h>
#include <linux/seq_file.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/tracepoint.h>
#include <linux/uaccess.h>
#include <trace/hooks/hung_task.h>

#define CREATE_TRACE_POINTS
#include "hungtask_trace.h"
#include "dfr_stability_internal.h"

#define HUNG_TASK_KILL_LEN		128
#define MAX_IO_WAIT_HUNG		5
#define THEIA_KEY_PROCESS_HUNG_APPID	20120
#define THEIA_LOG_TAG			"CriticalLog"
#define THEIA_EVENT_ID			"Theia"
#define THEIA_LOG_TYPE_INIT_HUNG	"hung_task"

static DEFINE_SPINLOCK(hung_lock);
static char hung_task_kill_buf[HUNG_TASK_KILL_LEN];
static int max_iowait_count = MAX_IO_WAIT_HUNG;
static int io_wait_count;
static int hung_warnings = 10;
static bool enhance_enable = true;
static bool panic_on_hung;
static bool kill_on_hung;
static struct proc_dir_entry *hung_proc_entry;

static bool is_key_process(struct task_struct *t)
{
	const struct cred *tcred;

	if (!t)
		return false;

	tcred = __task_cred(t);
	if (!strcmp(t->comm, "main") && tcred->uid.val == 0 &&
	    t->parent && !strcmp(t->parent->comm, "init"))
		return true;
	if (!strncmp(t->comm, "system_server", TASK_COMM_LEN) ||
	    !strncmp(t->comm, "surfaceflinger", TASK_COMM_LEN))
		return true;
	if (!strcmp(t->comm, "init") && tcred->uid.val == 0 &&
	    (t->pid == 1 || (t->parent && !strcmp(t->parent->comm, "init"))))
		return true;
	if (!strcmp(t->comm, "watchdog") && t->group_leader &&
	    !strcmp(t->group_leader->comm, "system_server"))
		return true;
	return false;
}

static bool is_ignored_task(struct task_struct *t)
{
	if (!t)
		return true;
	return !strncmp(t->comm, "mdss_dsi_event", TASK_COMM_LEN) ||
	       !strncmp(t->comm, "mdss_fb0", TASK_COMM_LEN) ||
	       !strncmp(t->comm, "crtc_commit", 10) ||
	       !strncmp(t->comm, "crtc_event", 10) ||
	       !strncmp(t->comm, "hdcp_2x", TASK_COMM_LEN) ||
	       !strncmp(t->comm, "panic_flush", TASK_COMM_LEN) ||
	       !strncmp(t->comm, "fb_flush", TASK_COMM_LEN);
}

static void oplus_check_hung_cb(void *ignore, struct task_struct *t,
				unsigned long timeout, bool *need_check)
{
	unsigned int state;
	unsigned long switch_count;
	char info[128];

	if (!READ_ONCE(enhance_enable) || !t || is_ignored_task(t))
		return;

	state = READ_ONCE(t->__state);
	if (state == TASK_FROZEN)
		return;
	if (state != TASK_UNINTERRUPTIBLE &&
	    state != TASK_STOPPED &&
	    state != TASK_TRACED)
		return;

	switch_count = t->nvcsw + t->nivcsw;
	if (!switch_count)
		return;
	if (switch_count != t->last_switch_count)
		return;
	if (time_is_after_jiffies(t->last_switch_time + timeout * HZ))
		return;

	if (t->in_iowait && t->mm && t == t->group_leader) {
		spin_lock(&hung_lock);
		io_wait_count++;
		spin_unlock(&hung_lock);
		pr_warn("task %s:%d blocked in iowait for >%lu s\n",
			t->comm, t->pid, timeout);
	}

	if (is_key_process(t)) {
		spin_lock(&hung_lock);
		snprintf(hung_task_kill_buf, sizeof(hung_task_kill_buf),
			 "%s,state=0x%x for %lu seconds", t->comm, state, timeout);
		spin_unlock(&hung_lock);

		snprintf(info, sizeof(info),
			 "task %s:%d blocked >%lu s state=0x%x",
			 t->comm, t->pid, timeout, state);
		trace_init_hung(ktime_to_ms(ktime_get_boottime()),
				THEIA_KEY_PROCESS_HUNG_APPID, THEIA_LOG_TAG,
				THEIA_EVENT_ID, THEIA_LOG_TYPE_INIT_HUNG, info);
		sched_show_task(t);
		debug_show_held_locks(t);

		if (READ_ONCE(kill_on_hung)) {
			send_sig_info(SIGKILL, SEND_SIG_PRIV, t);
			wake_up_process(t);
		}
		if (READ_ONCE(panic_on_hung))
			panic("oplus hung_task: key task %s blocked", t->comm);
	} else {
		bool do_warn = false;

		spin_lock(&hung_lock);
		if (hung_warnings > 0) {
			hung_warnings--;
			do_warn = true;
		}
		spin_unlock(&hung_lock);
		if (do_warn) {
			pr_warn("task %s:%d blocked >%lu s\n", t->comm, t->pid, timeout);
			sched_show_task(t);
		}
	}

	touch_nmi_watchdog();
}

static void oplus_check_hung_done_cb(void *ignore, void *unused)
{
	int count;

	spin_lock(&hung_lock);
	count = io_wait_count;
	io_wait_count = 0;
	spin_unlock(&hung_lock);

	if (READ_ONCE(enhance_enable) && count >= READ_ONCE(max_iowait_count)) {
		pr_warn("%d tasks blocked in iowait\n", count);
		if (READ_ONCE(panic_on_hung))
			panic("oplus hung_task: %d tasks blocked in iowait", count);
	}
}

static int hung_proc_show(struct seq_file *m, void *v)
{
	spin_lock(&hung_lock);
	seq_printf(m, "enable=%d panic=%d kill=%d max_iowait=%d last=%s\n",
		   READ_ONCE(enhance_enable), READ_ONCE(panic_on_hung),
		   READ_ONCE(kill_on_hung), READ_ONCE(max_iowait_count),
		   hung_task_kill_buf[0] ? hung_task_kill_buf : "none");
	spin_unlock(&hung_lock);
	return 0;
}

static int hung_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, hung_proc_show, NULL);
}

static ssize_t hung_proc_write(struct file *file, const char __user *buf,
			       size_t count, loff_t *ppos)
{
	char kbuf[64], key[24];
	int val;
	size_t n = min_t(size_t, count, sizeof(kbuf) - 1);

	if (copy_from_user(kbuf, buf, n))
		return -EFAULT;
	kbuf[n] = '\0';

	if (sscanf(kbuf, "%23s %d", key, &val) != 2)
		return -EINVAL;

	if (!strcmp(key, "enable"))
		WRITE_ONCE(enhance_enable, !!val);
	else if (!strcmp(key, "panic"))
		WRITE_ONCE(panic_on_hung, !!val);
	else if (!strcmp(key, "kill"))
		WRITE_ONCE(kill_on_hung, !!val);
	else if (!strcmp(key, "max_iowait") && val > 0 && val <= 64)
		WRITE_ONCE(max_iowait_count, val);
	else
		return -EINVAL;

	return count;
}

static const struct proc_ops hung_proc_fops = {
	.proc_open	= hung_proc_open,
	.proc_read	= seq_read,
	.proc_write	= hung_proc_write,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

int dfr_hung_task_init(void)
{
	int ret;

	ret = register_trace_android_vh_check_uninterruptible_tasks(
		oplus_check_hung_cb, NULL);
	if (ret)
		return ret;

	ret = register_trace_android_vh_check_uninterruptible_tasks_dn(
		oplus_check_hung_done_cb, NULL);
	if (ret) {
		unregister_trace_android_vh_check_uninterruptible_tasks(
			oplus_check_hung_cb, NULL);
		tracepoint_synchronize_unregister();
		return ret;
	}

	hung_proc_entry = proc_create("hung_task_enhance", 0640, NULL, &hung_proc_fops);
	return 0;
}

void dfr_hung_task_exit(void)
{
	proc_remove(hung_proc_entry);
	hung_proc_entry = NULL;
	unregister_trace_android_vh_check_uninterruptible_tasks_dn(
		oplus_check_hung_done_cb, NULL);
	unregister_trace_android_vh_check_uninterruptible_tasks(
		oplus_check_hung_cb, NULL);
	tracepoint_synchronize_unregister();
}
