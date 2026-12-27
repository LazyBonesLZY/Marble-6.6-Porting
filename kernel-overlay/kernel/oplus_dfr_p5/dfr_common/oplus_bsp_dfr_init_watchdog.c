// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPlus init process watchdog (/proc/oplus_init_watchdog/{kick,debug}).
 * Safe log-only mode: never triggers panic or reboot.
 */
#define pr_fmt(fmt) "oplus_init_watchdog: " fmt

#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/nmi.h>
#include <linux/proc_fs.h>
#include <linux/rcupdate.h>
#include <linux/sched/debug.h>
#include <linux/sched/signal.h>
#include <linux/sched/task.h>
#include <linux/seq_file.h>
#include <linux/string.h>
#include <linux/timer.h>
#include <linux/uaccess.h>
#include <linux/uidgid.h>
#include <linux/workqueue.h>

#define INIT_WDG_INTERVAL_S	30

enum init_wdg_state {
	STATE_DISABLE = 0,
	STATE_ENABLE,
	STATE_CHECKED,
};

static DEFINE_MUTEX(wdg_lock);
static struct proc_dir_entry *wdg_dir;
static struct timer_list wdg_timer;
static struct work_struct wdg_work;
static enum init_wdg_state wdg_state = STATE_DISABLE;
static bool wdg_kicked;
static bool wdg_debug;
static bool wdg_unloading;
static unsigned int wdg_block_count;

static void wdg_dump_d_tasks(void)
{
	struct task_struct *g, *p;

	rcu_read_lock();
	for_each_process_thread(g, p) {
		unsigned int st = READ_ONCE(p->__state);

		touch_nmi_watchdog();
		if ((st & TASK_UNINTERRUPTIBLE) &&
		    st != TASK_IDLE && st != TASK_FROZEN)
			sched_show_task(p);
	}
	rcu_read_unlock();
}

static void wdg_work_fn(struct work_struct *work)
{
	struct task_struct *init_t;
	unsigned int st;
	bool debug;

	mutex_lock(&wdg_lock);
	if (wdg_unloading) {
		mutex_unlock(&wdg_lock);
		return;
	}
	debug = wdg_debug;
	if (!debug && wdg_state != STATE_CHECKED) {
		mutex_unlock(&wdg_lock);
		return;
	}
	if (!debug && wdg_kicked) {
		wdg_kicked = false;
		wdg_block_count = 0;
		mutex_unlock(&wdg_lock);
		return;
	}
	mutex_unlock(&wdg_lock);

	rcu_read_lock();
	init_t = find_task_by_vpid(1);
	if (init_t)
		get_task_struct(init_t);
	rcu_read_unlock();
	if (!init_t)
		return;

	st = READ_ONCE(init_t->__state);
	if (!debug && st == TASK_FROZEN) {
		mutex_lock(&wdg_lock);
		wdg_block_count = 0;
		mutex_unlock(&wdg_lock);
		put_task_struct(init_t);
		return;
	}

	{
		unsigned int cnt;
		bool do_dump = (debug || st == TASK_UNINTERRUPTIBLE);

		mutex_lock(&wdg_lock);
		if (wdg_unloading || (!debug && (wdg_kicked || wdg_state != STATE_CHECKED))) {
			mutex_unlock(&wdg_lock);
			put_task_struct(init_t);
			return;
		}
		cnt = ++wdg_block_count;
		wdg_state = STATE_DISABLE;
		mutex_unlock(&wdg_lock);
		if (do_dump) {
			pr_warn("init blocked in D-state (count=%u, log-only)\n", cnt);
			sched_show_task(init_t);
			if (debug || cnt == 1)
				wdg_dump_d_tasks();
		}
	}
	put_task_struct(init_t);
}

static void wdg_timer_cb(struct timer_list *t)
{
	if (READ_ONCE(wdg_unloading))
		return;
	if (!READ_ONCE(wdg_debug) && READ_ONCE(wdg_state) == STATE_DISABLE)
		return;
	schedule_work(&wdg_work);
	mod_timer(t, jiffies + INIT_WDG_INTERVAL_S * HZ);
}

static int kick_show(struct seq_file *s, void *v)
{
	mutex_lock(&wdg_lock);
	if (wdg_kicked)
		seq_puts(s, "kicked\n");
	else if (wdg_state == STATE_CHECKED)
		seq_puts(s, "checked\n");
	else if (wdg_state == STATE_ENABLE)
		seq_puts(s, "enabled\n");
	else
		seq_puts(s, "disabled\n");
	mutex_unlock(&wdg_lock);
	return 0;
}

static int kick_open(struct inode *inode, struct file *file)
{
	return single_open(file, kick_show, NULL);
}

static ssize_t kick_write(struct file *filp, const char __user *buf,
			  size_t count, loff_t *off)
{
	char str[16];
	size_t n = min_t(size_t, count, sizeof(str) - 1);

	if (copy_from_user(str, buf, n))
		return -EFAULT;
	str[n] = '\0';

	mutex_lock(&wdg_lock);
	if (!strncmp(strim(str), "kick", 4)) {
		WRITE_ONCE(wdg_state, STATE_CHECKED);
		wdg_kicked = true;
		if (!wdg_unloading)
			mod_timer(&wdg_timer, jiffies + INIT_WDG_INTERVAL_S * HZ);
	} else if (!strncmp(strim(str), "enable", 6)) {
		WRITE_ONCE(wdg_state, STATE_ENABLE);
		if (!wdg_unloading)
			mod_timer(&wdg_timer, jiffies + INIT_WDG_INTERVAL_S * HZ);
	} else if (!strncmp(strim(str), "disable", 7)) {
		WRITE_ONCE(wdg_state, STATE_DISABLE);
		if (!wdg_debug)
			timer_delete(&wdg_timer);
	} else {
		mutex_unlock(&wdg_lock);
		return -EINVAL;
	}
	mutex_unlock(&wdg_lock);
	return count;
}

static const struct proc_ops kick_fops = {
	.proc_open	= kick_open,
	.proc_read	= seq_read,
	.proc_write	= kick_write,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static int debug_show(struct seq_file *s, void *v)
{
	mutex_lock(&wdg_lock);
	seq_printf(s, "%d\n", wdg_debug ? 1 : 0);
	mutex_unlock(&wdg_lock);
	return 0;
}

static int debug_open(struct inode *inode, struct file *file)
{
	return single_open(file, debug_show, NULL);
}

static ssize_t debug_write(struct file *filp, const char __user *buf,
			   size_t count, loff_t *off)
{
	char str[8];
	bool val;
	int ret;
	size_t n = min_t(size_t, count, sizeof(str) - 1);

	if (copy_from_user(str, buf, n))
		return -EFAULT;
	str[n] = '\0';

	ret = kstrtobool(strim(str), &val);
	if (ret)
		return ret;

	mutex_lock(&wdg_lock);
	WRITE_ONCE(wdg_debug, val);
	if (val && !wdg_unloading)
		mod_timer(&wdg_timer, jiffies + INIT_WDG_INTERVAL_S * HZ);
	else if (!val && wdg_state == STATE_DISABLE)
		timer_delete(&wdg_timer);
	mutex_unlock(&wdg_lock);
	return count;
}

static const struct proc_ops debug_fops = {
	.proc_open	= debug_open,
	.proc_read	= seq_read,
	.proc_write	= debug_write,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static void wdg_cleanup(void)
{
	proc_remove(wdg_dir);
	wdg_dir = NULL;
	mutex_lock(&wdg_lock);
	WRITE_ONCE(wdg_unloading, true);
	mutex_unlock(&wdg_lock);
	timer_shutdown_sync(&wdg_timer);
	cancel_work_sync(&wdg_work);
}

static int __init oplus_init_watchdog_init(void)
{
	struct proc_dir_entry *e;

	INIT_WORK(&wdg_work, wdg_work_fn);
	timer_setup(&wdg_timer, wdg_timer_cb, TIMER_DEFERRABLE);

	wdg_dir = proc_mkdir("oplus_init_watchdog", NULL);
	if (!wdg_dir)
		return -ENOMEM;

	e = proc_create("kick", 0640, wdg_dir, &kick_fops);
	if (!e)
		goto err;
	proc_set_user(e, GLOBAL_ROOT_UID, KGIDT_INIT(1000));

	e = proc_create("debug", 0640, wdg_dir, &debug_fops);
	if (!e)
		goto err;
	proc_set_user(e, GLOBAL_ROOT_UID, KGIDT_INIT(1000));

	return 0;

err:
	/* The kick node may have armed the timer before debug failed. */
	wdg_cleanup();
	return -ENOMEM;
}

static void __exit oplus_init_watchdog_exit(void)
{
	wdg_cleanup();
}

module_init(oplus_init_watchdog_init);
module_exit(oplus_init_watchdog_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("OPlus init watchdog in safe log-only mode (Marble 6.6)");
