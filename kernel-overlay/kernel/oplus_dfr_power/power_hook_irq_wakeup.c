// SPDX-License-Identifier: GPL-2.0-only
/*
 * NO_SUSPEND IRQ wakeup monitor using native irq_handler_entry tracepoint
 * and exported s2idle_state (no kprobes, no offset hacks).
 */
#define pr_fmt(fmt) "oplus_irq_wakeup_hook: " fmt

#include <linux/capability.h>
#include <linux/cred.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/irqdesc.h>
#include <linux/mutex.h>
#include <linux/notifier.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/suspend.h>
#include <linux/uaccess.h>
#include <linux/wakeup_reason.h>
#include <trace/events/irq.h>

#include "oplus_dfr_power_internal.h"

static DEFINE_MUTEX(irq_hook_lock);
static struct proc_dir_entry *irq_hook_proc;
static struct notifier_block irq_pm_nb;
static bool irq_pm_registered;
static bool irq_in_suspend;
static bool irq_hook_on = true;
static bool irq_tp_registered;

static void oplus_irq_entry_probe(void *unused, int irq, struct irqaction *action)
{
	struct irq_desc *desc;
	const char *name;

	if (pm_suspend_target_state != PM_SUSPEND_TO_IDLE)
		return;
	if (!idle_should_enter_s2idle())
		return;

	desc = irq_to_desc(irq);
	if (!desc)
		return;

	if (desc->no_suspend_depth && !irqd_is_wakeup_set(&desc->irq_data)) {
		name = (action && action->name) ? action->name : "(unnamed)";
		log_abnormal_wakeup_reason("NO_SUSPEND IRQ %d %s", irq, name);
	}
}

static int irq_tp_enable(void)
{
	int ret;

	if (irq_tp_registered)
		return 0;

	ret = register_trace_irq_handler_entry(oplus_irq_entry_probe, NULL);
	if (!ret)
		irq_tp_registered = true;
	return ret;
}

static void irq_tp_disable(void)
{
	if (!irq_tp_registered)
		return;

	unregister_trace_irq_handler_entry(oplus_irq_entry_probe, NULL);
	tracepoint_synchronize_unregister();
	irq_tp_registered = false;
}

static int irq_hook_pm_event(struct notifier_block *nb, unsigned long event,
			     void *unused)
{
	switch (event) {
	case PM_SUSPEND_PREPARE:
		mutex_lock(&irq_hook_lock);
		irq_in_suspend = true;
		if (irq_hook_on) {
			int ret = irq_tp_enable();

			if (ret)
				pr_warn_ratelimited("failed to register irq_handler_entry on suspend: %d\n",
						    ret);
		}
		mutex_unlock(&irq_hook_lock);
		break;
	case PM_POST_SUSPEND:
		mutex_lock(&irq_hook_lock);
		irq_in_suspend = false;
		irq_tp_disable();
		mutex_unlock(&irq_hook_lock);
		break;
	default:
		break;
	}
	return NOTIFY_DONE;
}

static int irq_hook_show(struct seq_file *seq, void *v)
{
	seq_printf(seq, "%d\n", READ_ONCE(irq_hook_on));
	return 0;
}

static int irq_hook_open(struct inode *inode, struct file *file)
{
	return single_open(file, irq_hook_show, NULL);
}

static ssize_t irq_hook_write(struct file *file, const char __user *buff,
			      size_t len, loff_t *data)
{
	char buf[16];
	unsigned int val = 0;
	int ret;

	if (!capable(CAP_SYS_ADMIN) && !uid_eq(current_uid(), KUIDT_INIT(1000)))
		return -EPERM;
	if (len == 0 || len >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, buff, len))
		return -EFAULT;
	buf[len] = '\0';

	ret = kstrtouint(strim(buf), 10, &val);
	if (ret)
		return ret;

	mutex_lock(&irq_hook_lock);
	if (val && !irq_hook_on) {
		if (!irq_pm_registered) {
			ret = -ENODEV;
		} else {
			if (irq_in_suspend)
				ret = irq_tp_enable();
			if (!ret)
				WRITE_ONCE(irq_hook_on, true);
		}
	} else if (!val && irq_hook_on) {
		irq_tp_disable();
		WRITE_ONCE(irq_hook_on, false);
	}
	mutex_unlock(&irq_hook_lock);

	return ret ? ret : (ssize_t)len;
}

static const struct proc_ops irq_hook_fops = {
	.proc_open	= irq_hook_open,
	.proc_read	= seq_read,
	.proc_write	= irq_hook_write,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

int pm_irq_wakeup_hook_init(void)
{
	struct proc_dir_entry *dir = pm_get_oplus_lpm_dir();
	int ret;

	irq_pm_nb.notifier_call = irq_hook_pm_event;
	ret = register_pm_notifier(&irq_pm_nb);
	if (!ret) {
		irq_pm_registered = true;
	} else {
		pr_warn("failed to register pm notifier: %d\n", ret);
		WRITE_ONCE(irq_hook_on, false);
	}

	if (dir) {
		irq_hook_proc = proc_create("oplus_irq_hook_on", 0660, dir, &irq_hook_fops);
		if (irq_hook_proc)
			proc_set_user(irq_hook_proc, GLOBAL_ROOT_UID, KGIDT_INIT(1000));
	}
	return 0;
}

void pm_irq_wakeup_hook_exit(void)
{
	proc_remove(irq_hook_proc);
	irq_hook_proc = NULL;

	if (irq_pm_registered) {
		unregister_pm_notifier(&irq_pm_nb);
		irq_pm_registered = false;
	}

	mutex_lock(&irq_hook_lock);
	irq_in_suspend = false;
	irq_tp_disable();
	WRITE_ONCE(irq_hook_on, false);
	mutex_unlock(&irq_hook_lock);
}
