// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2022 Oplus. All rights reserved.
 * Marble 6.6 port: /proc/oplus_locking control nodes added under sched-walt's
 * existing directory (does NOT recreate oplus_locking or thread_info_ctrl).
 */

#include <linux/atomic.h>
#include <linux/kernel.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/string.h>
#include <linux/uaccess.h>

#include "locking_main.h"

enum lk_ctrl_node {
	LK_CTRL_ENABLE = 0,
	LK_CTRL_DEBUG,
	LK_CTRL_OSQ,
	LK_CTRL_SCHED_STATS,
	LK_CTRL_MAX,
};

static const char * const lk_ctrl_paths[LK_CTRL_MAX] = {
	[LK_CTRL_ENABLE]	= "oplus_locking/locking_enable",
	[LK_CTRL_DEBUG]		= "oplus_locking/locking_debug",
	[LK_CTRL_OSQ]		= "oplus_locking/opt_spin_ctrl",
	[LK_CTRL_SCHED_STATS]	= "oplus_locking/locking_sched_stats",
};

static struct proc_dir_entry *lk_ctrl_entries[LK_CTRL_MAX];
static bool osq_veto_non_ux_flag;

bool lk_osq_veto_non_ux(void)
{
	return READ_ONCE(osq_veto_non_ux_flag);
}

void lk_osq_set_veto_non_ux(bool veto)
{
	WRITE_ONCE(osq_veto_non_ux_flag, veto);
}

static int lk_ctrl_show(struct seq_file *m, void *v)
{
	enum lk_ctrl_node node = (enum lk_ctrl_node)(unsigned long)m->private;
	unsigned int m_ns, m_ux_ns, r_ns, r_ux_ns;
	u64 a, t, to, d;

	(void)v;

	switch (node) {
	case LK_CTRL_ENABLE:
		seq_printf(m, "0x%x\n", READ_ONCE(g_opt_enable));
		return 0;
	case LK_CTRL_DEBUG:
		seq_printf(m, "0x%x\n", READ_ONCE(g_opt_debug));
		return 0;
	case LK_CTRL_OSQ:
		mutex_osq_get_cfg(&m_ns, &m_ux_ns);
		rwsem_osq_get_cfg(&r_ns, &r_ux_ns);
		seq_printf(m, "budget_ns %u %u %u %u veto_non_ux %d\n",
			   m_ns, m_ux_ns, r_ns, r_ux_ns,
			   lk_osq_veto_non_ux() ? 1 : 0);
		seq_puts(m, "lock attempts taken timeouts deferred\n");
		mutex_osq_get_stats(&a, &t, &to, &d);
		seq_printf(m, "mutex %llu %llu %llu %llu\n", a, t, to, d);
		rwsem_osq_get_stats(&a, &t, &to, &d);
		seq_printf(m, "rwsem_write %llu %llu %llu %llu\n", a, t, to, d);
		return 0;
	case LK_CTRL_SCHED_STATS:
		sched_assist_locking_show_seq(m);
		return 0;
	default:
		return -EINVAL;
	}
}

static int lk_ctrl_open(struct inode *inode, struct file *file)
{
	if (!locking_opt_ready() || !lk_proc_allowed())
		return -EACCES;
	return single_open(file, lk_ctrl_show, pde_data(inode));
}

static ssize_t lk_ctrl_read(struct file *file, char __user *buf, size_t count,
			    loff_t *ppos)
{
	if (!lk_proc_allowed())
		return -EACCES;
	return seq_read(file, buf, count, ppos);
}

static int lk_ctrl_parse_u32_list(char *text, unsigned int *vals, int max_vals)
{
	char *p = text, *tok;
	int n = 0, ret;

	while ((tok = strsep(&p, " \t\n\r")) != NULL) {
		if (!*tok)
			continue;
		if (n >= max_vals)
			return -E2BIG;
		ret = kstrtouint(tok, 0, &vals[n++]);
		if (ret)
			return ret;
	}
	return n;
}

static ssize_t lk_ctrl_write(struct file *file, const char __user *buf,
			     size_t count, loff_t *ppos)
{
	enum lk_ctrl_node node =
		(enum lk_ctrl_node)(unsigned long)pde_data(file_inode(file));
	unsigned int vals[5];
	char kbuf[96];
	int n, ret;

	(void)ppos;

	if (!locking_opt_ready() || !lk_proc_allowed())
		return -EACCES;
	if (!count || count >= sizeof(kbuf))
		return -EINVAL;
	if (copy_from_user(kbuf, buf, count))
		return -EFAULT;
	if (memchr(kbuf, '\0', count))
		return -EINVAL;
	kbuf[count] = '\0';

	n = lk_ctrl_parse_u32_list(kbuf, vals, ARRAY_SIZE(vals));
	if (n <= 0)
		return n ? n : -EINVAL;

	switch (node) {
	case LK_CTRL_ENABLE:
		if (n != 1 || (vals[0] & ~LK_ENABLE_VALID_MASK))
			return -EINVAL;
		ret = locking_opt_set_enable(vals[0]);
		return ret ? ret : (ssize_t)count;
	case LK_CTRL_DEBUG:
		if (n != 1 || (vals[0] & ~LK_DEBUG_VALID_MASK))
			return -EINVAL;
		WRITE_ONCE(g_opt_debug, vals[0]);
		return (ssize_t)count;
	case LK_CTRL_OSQ:
		if (n < 4 || n > 5)
			return -EINVAL;
		if (n == 5 && vals[4] > 1U)
			return -EINVAL;
		ret = mutex_osq_set_cfg(vals[0], vals[1]);
		if (ret)
			return ret;
		ret = rwsem_osq_set_cfg(vals[2], vals[3]);
		if (ret)
			return ret;
		if (n == 5)
			lk_osq_set_veto_non_ux(vals[4] != 0);
		return (ssize_t)count;
	default:
		return -EACCES;
	}
}

static const struct proc_ops lk_ctrl_ops = {
	.proc_open	= lk_ctrl_open,
	.proc_read	= lk_ctrl_read,
	.proc_write	= lk_ctrl_write,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static const struct proc_ops lk_ctrl_ro_ops = {
	.proc_open	= lk_ctrl_open,
	.proc_read	= lk_ctrl_read,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

int lk_sysfs_init(void)
{
	int i;

	for (i = 0; i < LK_CTRL_MAX; i++) {
		bool ro = (i == LK_CTRL_SCHED_STATS);
		const struct proc_ops *ops = ro ? &lk_ctrl_ro_ops : &lk_ctrl_ops;
		umode_t mode = ro ? 0440 : 0660;

		lk_ctrl_entries[i] = lk_proc_create_file(
			lk_ctrl_paths[i], mode, ops, (void *)(unsigned long)i);
		if (!lk_ctrl_entries[i]) {
			lk_sysfs_exit();
			return -ENOENT;
		}
	}
	return 0;
}

void lk_sysfs_exit(void)
{
	int i;

	for (i = LK_CTRL_MAX - 1; i >= 0; i--) {
		proc_remove(lk_ctrl_entries[i]);
		lk_ctrl_entries[i] = NULL;
	}
}
