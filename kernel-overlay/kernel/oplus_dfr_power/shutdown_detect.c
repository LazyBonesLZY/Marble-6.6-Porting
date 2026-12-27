// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPlus shutdown_detect monitor (/proc/shutdown_detect) for Marble 6.6.165.
 * Safe mode: no oplusreserve1/3 partition writes (not present on Marble),
 * no BUG() calls, clean kthread teardown on module unload.
 */
#define pr_fmt(fmt) "oplus_shutdown_detect: " fmt

#include <linux/completion.h>
#include <linux/kthread.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/device.h>
#include <linux/proc_fs.h>
#include <linux/reboot.h>
#include <linux/sched/clock.h>
#include <linux/sched/task.h>
#include <linux/seq_file.h>
#include <linux/string.h>
#include <linux/sysrq.h>
#include <linux/timekeeping.h>
#include <linux/timer.h>
#include <linux/uaccess.h>
#include <linux/uidgid.h>

#include "dfr_stability_internal.h"

#define SHUTDOWN_MAGIC			"ShutDown"
#define SHUTDOWN_STAGE_KERNEL		20
#define SHUTDOWN_STAGE_INIT		30
#define SHUTDOWN_STAGE_SYSTEMSERVER	40
#define SHUTDOWN_STAGE_INIT_POFF	70
#define SHUTDOWN_STAGE_HARDWARE		100
#define SHUTDOWN_TOTAL_TIME_MIN		60
#define SHUTDOWN_DEFAULT_NATIVE_TIME	60
#define SHUTDOWN_DEFAULT_JAVA_TIME	60
#define SHUTDOWN_DEFAULT_TOTAL_TIME	90
#define SHUTDOWN_RUS_MIN		255
#define SHUTDOWN_DELAY_ENABLE		192
#define SHUTDOWN_DELAY_DISABLE		128
#define COUNT_SHUTDOWN_STAGE		5

struct shutdown_stage_entry {
	long stage_id;
	u64 uptime_ms;
	u64 utc_s;
};

struct shutdown_record {
	char magic[16];
	unsigned long action;
	struct shutdown_stage_entry stages[COUNT_SHUTDOWN_STAGE];
};

unsigned int g_shutdown_flag;
EXPORT_SYMBOL_GPL(g_shutdown_flag);

static DEFINE_MUTEX(shd_lock);
static bool shd_enable = true;
static bool shd_started;
static bool shd_is_poweroff;
static unsigned int shd_phase;
static unsigned int shd_total_timeout = SHUTDOWN_DEFAULT_TOTAL_TIME;
static unsigned int shd_java_timeout = SHUTDOWN_DEFAULT_JAVA_TIME;
static unsigned int shd_native_timeout = SHUTDOWN_DEFAULT_NATIVE_TIME;
static u64 shd_start_s;
static u64 shd_ss_start_s;
static u64 shd_init_start_s;
static u64 shd_kernel_start_s;

static struct timer_list shd_timer;
static struct wakeup_source *shd_ws;
static struct task_struct *shd_monitor_task;
static struct proc_dir_entry *shd_proc;
static bool shd_reboot_registered;

static struct shutdown_record curr_record = {
	.magic = SHUTDOWN_MAGIC,
	.stages = {
		{ SHUTDOWN_STAGE_SYSTEMSERVER },
		{ SHUTDOWN_STAGE_INIT },
		{ SHUTDOWN_STAGE_INIT_POFF },
		{ SHUTDOWN_STAGE_KERNEL },
		{ SHUTDOWN_STAGE_HARDWARE },
	},
};

static u64 shd_now_s(void)
{
	return div_u64(local_clock(), NSEC_PER_SEC);
}

static void record_stage_locked(long stage)
{
	struct timespec64 ts;
	int i;

	ktime_get_real_ts64(&ts);
	for (i = 0; i < COUNT_SHUTDOWN_STAGE; i++) {
		if (curr_record.stages[i].stage_id == stage) {
			curr_record.stages[i].uptime_ms = div_u64(local_clock(), NSEC_PER_MSEC);
			curr_record.stages[i].utc_s = (u64)ts.tv_sec;
			break;
		}
	}
}

static int shd_monitor_fn(void *unused)
{
	unsigned int remain_s = READ_ONCE(shd_total_timeout);

	while (remain_s > 0 && !kthread_should_stop()) {
		schedule_timeout_interruptible(HZ);
		remain_s--;
	}
	if (kthread_should_stop())
		return 0;

	pr_warn("shutdown timeout reached at phase=%u poweroff=%d\n",
		READ_ONCE(shd_phase), READ_ONCE(shd_is_poweroff));
	handle_sysrq('w');
	handle_sysrq('l');
	return 0;
}

static void shd_timer_cb(struct timer_list *t)
{
	pr_warn("shutdown_delay timer expired\n");
	if (shd_ws)
		__pm_relax(shd_ws);
}

static int shd_reboot_cb(struct notifier_block *nb, unsigned long action, void *cmd)
{
	mutex_lock(&shd_lock);
	curr_record.action = action;
	g_shutdown_flag = (action == SYS_POWER_OFF) ? 1 : 2;
	record_stage_locked(SHUTDOWN_STAGE_HARDWARE);
	mutex_unlock(&shd_lock);
	return NOTIFY_DONE;
}

static struct notifier_block shd_reboot_nb = {
	.notifier_call = shd_reboot_cb,
};

static int shd_proc_show(struct seq_file *m, void *v)
{
	int i;

	mutex_lock(&shd_lock);
	seq_printf(m,
		   "enable=%d started=%d phase=%u poweroff=%d total=%u java=%u native=%u flag=%u\n",
		   shd_enable, shd_started, shd_phase, shd_is_poweroff,
		   shd_total_timeout, shd_java_timeout, shd_native_timeout,
		   g_shutdown_flag);
	seq_printf(m, "action=%lu\n", curr_record.action);
	for (i = 0; i < COUNT_SHUTDOWN_STAGE; i++) {
		seq_printf(m, "stage=%ld uptime_ms=%llu utc_s=%llu\n",
			   curr_record.stages[i].stage_id,
			   curr_record.stages[i].uptime_ms,
			   curr_record.stages[i].utc_s);
	}
	mutex_unlock(&shd_lock);
	return 0;
}

static int shd_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, shd_proc_show, NULL);
}

static ssize_t shd_proc_write(struct file *filp, const char __user *ubuf,
			      size_t cnt, loff_t *data)
{
	struct task_struct *stop_task = NULL;
	char buf[64];
	unsigned long val;
	int ret;
	size_t n = min_t(size_t, cnt, sizeof(buf) - 1);

	if (copy_from_user(buf, ubuf, n))
		return -EFAULT;
	buf[n] = '\0';

	ret = kstrtoul(strim(buf), 0, &val);
	if (ret)
		return ret;

	mutex_lock(&shd_lock);
	if (!shd_enable) {
		mutex_unlock(&shd_lock);
		return -EPERM;
	}

	record_stage_locked((long)val);
	if (val == SHUTDOWN_STAGE_INIT_POFF) {
		shd_is_poweroff = true;
		val = SHUTDOWN_STAGE_INIT;
	}

	if (val > SHUTDOWN_RUS_MIN) {
		unsigned long temp = val / 256;

		shd_native_timeout = val % 16;
		shd_java_timeout = ((val - shd_native_timeout) % 256) / 16;
		shd_total_timeout = max_t(unsigned int, (unsigned int)temp,
					  SHUTDOWN_TOTAL_TIME_MIN);
		mutex_unlock(&shd_lock);
		return cnt;
	}

	if (val >= SHUTDOWN_DELAY_ENABLE && val < SHUTDOWN_RUS_MIN) {
		unsigned int delay_s = (unsigned int)((val % SHUTDOWN_DELAY_ENABLE) * 5);

		/* An expiring delay must not relax the new wakeup request. */
		timer_delete_sync(&shd_timer);
		if (shd_ws)
			__pm_stay_awake(shd_ws);
		mod_timer(&shd_timer, jiffies + delay_s * HZ);
	} else if (val == SHUTDOWN_DELAY_DISABLE) {
		timer_delete(&shd_timer);
		if (shd_ws)
			__pm_relax(shd_ws);
	}

	switch (val) {
	case 0:
		shd_started = false;
		shd_phase = 0;
		shd_enable = false;
		stop_task = shd_monitor_task;
		shd_monitor_task = NULL;
		timer_delete(&shd_timer);
		if (shd_ws)
			__pm_relax(shd_ws);
		break;
	case SHUTDOWN_STAGE_SYSTEMSERVER:
		shd_ss_start_s = shd_now_s();
		shd_phase = (unsigned int)val;
		break;
	case SHUTDOWN_STAGE_INIT:
		shd_init_start_s = shd_now_s();
		shd_phase = (unsigned int)val;
		if (!shd_started) {
			shd_started = true;
			shd_start_s = shd_init_start_s;
			if (!shd_monitor_task) {
				struct task_struct *t;

				t = kthread_create(shd_monitor_fn, NULL, "shd_detect");
				if (!IS_ERR(t)) {
					/* Pin task_struct so exit kthread_stop() never UAFs after timeout. */
					get_task_struct(t);
					shd_monitor_task = t;
					wake_up_process(t);
				}
			}
		}
		timer_delete(&shd_timer);
		if (shd_ws)
			__pm_relax(shd_ws);
		break;
	case SHUTDOWN_STAGE_KERNEL:
		shd_kernel_start_s = shd_now_s();
		shd_phase = (unsigned int)val;
		if (shd_init_start_s &&
		    (shd_kernel_start_s - shd_init_start_s) > shd_native_timeout)
			pr_warn("native shutdown stage exceeded %u s\n", shd_native_timeout);
		else if (shd_ss_start_s && shd_init_start_s &&
			 (shd_init_start_s - shd_ss_start_s) > shd_java_timeout)
			pr_warn("java shutdown stage exceeded %u s\n", shd_java_timeout);
		break;
	default:
		break;
	}
	mutex_unlock(&shd_lock);
	if (stop_task) {
		kthread_stop(stop_task);
		put_task_struct(stop_task);
	}
	return cnt;
}

static const struct proc_ops shd_proc_fops = {
	.proc_open	= shd_proc_open,
	.proc_read	= seq_read,
	.proc_write	= shd_proc_write,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

int dfr_shutdown_detect_init(void)
{
	int ret;

	/* A write can arm the timer as soon as proc_create() publishes it. */
	shd_ws = wakeup_source_register(NULL, "shutdown_wakelock");
	timer_setup(&shd_timer, shd_timer_cb, 0);

	shd_proc = proc_create("shutdown_detect", 0660, NULL, &shd_proc_fops);
	if (!shd_proc) {
		wakeup_source_unregister(shd_ws);
		shd_ws = NULL;
		return -ENOMEM;
	}
	proc_set_user(shd_proc, GLOBAL_ROOT_UID, KGIDT_INIT(1000));

	ret = register_reboot_notifier(&shd_reboot_nb);
	if (!ret)
		shd_reboot_registered = true;
	return 0;
}

void dfr_shutdown_detect_exit(void)
{
	struct task_struct *t;

	proc_remove(shd_proc);
	shd_proc = NULL;

	if (shd_reboot_registered) {
		unregister_reboot_notifier(&shd_reboot_nb);
		shd_reboot_registered = false;
	}
	timer_delete_sync(&shd_timer);

	mutex_lock(&shd_lock);
	t = shd_monitor_task;
	shd_monitor_task = NULL;
	mutex_unlock(&shd_lock);
	if (t) {
		kthread_stop(t);
		put_task_struct(t);
	}

	if (shd_ws) {
		__pm_relax(shd_ws);
		wakeup_source_unregister(shd_ws);
		shd_ws = NULL;
	}
}
