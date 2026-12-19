// SPDX-License-Identifier: GPL-2.0-only
/*
 * OLC /proc debug interface (/proc/olc/generate-exception, /proc/olc/status).
 */

#define pr_fmt(fmt) "oplus_olc: " fmt

#include <linux/capability.h>
#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/string.h>
#include <linux/uaccess.h>

#include "olc.h"

static struct proc_dir_entry *olc_proc_dir;

static ssize_t proc_generate_exception_write(struct file *file,
					     const char __user *buf,
					     size_t size, loff_t *ppos)
{
	struct exception_info exp = {};
	char msg[256];
	char *instr;
	char *token;
	char *value;
	int ret;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;

	if (size < 5 || size >= sizeof(msg))
		return -EINVAL;

	if (copy_from_user(msg, buf, size))
		return -EFAULT;

	msg[size] = '\0';
	instr = msg;
	while ((token = strsep(&instr, ",")) != NULL) {
		value = strchr(token, '=');
		if (!value)
			continue;
		value++;

		if (strncmp(token, "id=", 3) == 0) {
			if (kstrtouint(value, 16, &exp.exceptionId))
				return -EINVAL;
		} else if (strncmp(token, "time=", 5) == 0) {
			if (kstrtoull(value, 10, &exp.time))
				return -EINVAL;
		} else if (strncmp(token, "level=", 6) == 0) {
			if (kstrtouint(value, 10, &exp.level))
				return -EINVAL;
		} else if (strncmp(token, "exceptionType=", 14) == 0) {
			if (kstrtouint(value, 10, &exp.exceptionType))
				return -EINVAL;
		} else if (strncmp(token, "atomicLogs=", 11) == 0) {
			if (kstrtoull(value, 10, &exp.atomicLogs))
				return -EINVAL;
		} else if (strncmp(token, "logParams=", 10) == 0) {
			strscpy(exp.logParams, value, sizeof(exp.logParams));
		}
	}

	if (exp.exceptionId != 0) {
		ret = olc_raise_exception(&exp);
		if (ret < 0 && ret != -EAGAIN)
			pr_debug("olc_raise_exception returned %d\n", ret);
	}

	return size;
}

static const struct proc_ops proc_generate_exception_fops = {
	.proc_write = proc_generate_exception_write,
	.proc_lseek = noop_llseek,
};

static int olc_status_show(struct seq_file *m, void *v)
{
	struct olc_stats st = {};

	olc_get_stats(&st);
	seq_printf(m, "enabled=%d\nuser_pid=%u\nraised=%llu\ndropped=%llu\nsent=%llu\ntracked_nodes=%u\n",
		   st.enabled, st.user_pid, st.raised, st.dropped,
		   st.sent, st.tracked_nodes);
	return 0;
}

static int olc_status_open(struct inode *inode, struct file *file)
{
	return single_open(file, olc_status_show, NULL);
}

static const struct proc_ops olc_status_fops = {
	.proc_open = olc_status_open,
	.proc_read = seq_read,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

int olc_proc_debug_init(void)
{
	olc_proc_dir = proc_mkdir("olc", NULL);
	if (!olc_proc_dir)
		return -ENOMEM;

	if (!proc_create("generate-exception", 0600, olc_proc_dir,
			 &proc_generate_exception_fops))
		pr_warn("failed to create /proc/olc/generate-exception\n");

	if (!proc_create("status", 0444, olc_proc_dir, &olc_status_fops))
		pr_warn("failed to create /proc/olc/status\n");

	return 0;
}

void olc_proc_debug_done(void)
{
	proc_remove(olc_proc_dir);
	olc_proc_dir = NULL;
}
