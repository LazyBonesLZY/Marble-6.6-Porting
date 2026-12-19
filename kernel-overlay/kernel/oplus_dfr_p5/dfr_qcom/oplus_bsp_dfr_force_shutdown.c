// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPlus force shutdown proc interface (/proc/oplus_ke/force_shutdown).
 * Root-only (0600), requires CAP_SYS_BOOT and explicit write of "1" or
 * "force_shutdown". Never triggers during module initialization.
 */

#define pr_fmt(fmt) "oplus_force_shutdown: " fmt

#include <linux/capability.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/proc_fs.h>
#include <linux/reboot.h>
#include <linux/sched.h>
#include <linux/string.h>
#include <linux/uaccess.h>

static struct proc_dir_entry *oplus_ke_proc_dir;
static struct proc_dir_entry *force_shutdown_entry;

static ssize_t proc_force_shutdown_read(struct file *file, char __user *buf,
					size_t size, loff_t *ppos)
{
	static const char msg[] = "0\n";

	if (!capable(CAP_SYS_BOOT))
		return -EPERM;

	return simple_read_from_buffer(buf, size, ppos, msg, sizeof(msg) - 1);
}

static ssize_t proc_force_shutdown_write(struct file *file,
					 const char __user *buf,
					 size_t size, loff_t *ppos)
{
	char kbuf[32];
	char *trimmed;
	size_t len;

	if (!capable(CAP_SYS_BOOT))
		return -EPERM;

	if (!size)
		return -EINVAL;

	len = min(size, sizeof(kbuf) - 1);
	if (copy_from_user(kbuf, buf, len))
		return -EFAULT;
	kbuf[len] = '\0';
	trimmed = strim(kbuf);

	if (!strcmp(trimmed, "0"))
		return size;

	if (strcmp(trimmed, "1") && strcmp(trimmed, "force_shutdown"))
		return -EINVAL;

	pr_crit("force shutdown explicitly triggered by pid=%d (%s)\n",
		current->pid, current->comm);
	kernel_power_off();

	return size;
}

static const struct proc_ops proc_force_shutdown_fops = {
	.proc_open = simple_open,
	.proc_read = proc_force_shutdown_read,
	.proc_write = proc_force_shutdown_write,
	.proc_lseek = default_llseek,
};

static int __init force_shutdown_init(void)
{
	oplus_ke_proc_dir = proc_mkdir("oplus_ke", NULL);
	if (!oplus_ke_proc_dir) {
		pr_err("failed to create /proc/oplus_ke\n");
		return -ENOMEM;
	}

	force_shutdown_entry = proc_create("force_shutdown", 0600,
					   oplus_ke_proc_dir,
					   &proc_force_shutdown_fops);
	if (!force_shutdown_entry) {
		pr_err("failed to create /proc/oplus_ke/force_shutdown\n");
		remove_proc_entry("oplus_ke", NULL);
		oplus_ke_proc_dir = NULL;
		return -ENOMEM;
	}

	pr_info("registered root-only /proc/oplus_ke/force_shutdown\n");
	return 0;
}

static void __exit force_shutdown_exit(void)
{
	if (force_shutdown_entry) {
		remove_proc_entry("force_shutdown", oplus_ke_proc_dir);
		force_shutdown_entry = NULL;
	}
	if (oplus_ke_proc_dir) {
		remove_proc_entry("oplus_ke", NULL);
		oplus_ke_proc_dir = NULL;
	}
}

module_init(force_shutdown_init);
module_exit(force_shutdown_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("OPlus DFR root-only force shutdown interface");
