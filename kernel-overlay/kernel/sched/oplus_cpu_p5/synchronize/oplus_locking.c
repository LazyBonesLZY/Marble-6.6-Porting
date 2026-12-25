// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2022 Oplus. All rights reserved.
 * Marble 6.6 port: /proc/boot_reliab_dir contention telemetry.
 *
 * Default OFF (debug_enable=0). Shares the deadlock-free waiter table in
 * kern_lock_stat.c instead of acquiring sem->wait_lock / lock->wait_lock or
 * registering duplicate hooks.
 *
 * Note: android_vh_record_{mutex,rtmutex,rwsem,pcpu_rwsem}_*_starttime and
 * android_vh_rtmutex_wait_start are not exported in P4 Module.symvers, so
 * cs_duration, max_depth, switch_in_cs, rtmutex, and pcp-rwsem remain 0
 * (honest telemetry, never faked).
 */

#include <linux/atomic.h>
#include <linux/kernel.h>
#include <linux/mutex.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/string.h>
#include <linux/uaccess.h>

#include "kern_lock_stat.h"
#include "locking_main.h"

#define KRN_RELIAB_DIR		"boot_reliab_dir"
#define LK_REL_CS_LVLS		6

static const char * const rel_lock_str[LK_REL_LOCK_TYPES] = {
	[LK_REL_MUTEX]		= "mutex",
	[LK_REL_RWSEM]		= "rwsem",
	[LK_REL_RTMUTEX]	= "rtmutex",
	[LK_REL_PCP_RWSEM]	= "pcp-rwsem",
};

static const char * const rel_cs_labels[LK_REL_CS_LVLS] = {
	"0us~2ms", "2ms~10ms", "10ms~50ms",
	"50ms~200ms", "200ms~1s", "1s~UL_MAX",
};

static DEFINE_MUTEX(reliab_ctrl_lock);
static bool reliab_enabled;

static atomic64_t rel_wait_cnt[LK_REL_LOCK_TYPES];
static atomic64_t rel_max_wait_cnt[LK_REL_LOCK_TYPES];

enum lk_rel_node {
	LK_REL_NODE_CONTEND = 0,
	LK_REL_NODE_WAITERS,
	LK_REL_NODE_CS_DUR,
	LK_REL_NODE_MAX_DEPTH,
	LK_REL_NODE_SWITCH_CS,
	LK_REL_NODE_COUNT,
};

static const char * const rel_node_names[LK_REL_NODE_COUNT] = {
	[LK_REL_NODE_CONTEND]	= "boot_reliab_dir/contend_info",
	[LK_REL_NODE_WAITERS]	= "boot_reliab_dir/waiter_cnts",
	[LK_REL_NODE_CS_DUR]	= "boot_reliab_dir/cs_duration",
	[LK_REL_NODE_MAX_DEPTH]	= "boot_reliab_dir/max_depth",
	[LK_REL_NODE_SWITCH_CS]	= "boot_reliab_dir/switch_in_cs",
};

static struct proc_dir_entry *d_krn_reliab;
static struct proc_dir_entry *d_debug_enable;
static struct proc_dir_entry *rel_nodes[LK_REL_NODE_COUNT];

bool krn_reliab_enabled(void)
{
	return READ_ONCE(reliab_enabled);
}

void krn_reliab_record_wait(int wait_kind, u32 active_waiters)
{
	s64 cur_max;

	if (wait_kind < 0 || wait_kind >= LK_REL_LOCK_TYPES)
		return;
	if (!READ_ONCE(reliab_enabled))
		return;

	atomic64_inc(&rel_wait_cnt[wait_kind]);
	cur_max = atomic64_read(&rel_max_wait_cnt[wait_kind]);
	while ((s64)active_waiters > cur_max) {
		if (atomic64_try_cmpxchg(&rel_max_wait_cnt[wait_kind],
					 &cur_max, (s64)active_waiters))
			break;
	}
}

static int rel_node_show(struct seq_file *m, void *v)
{
	enum lk_rel_node node = (enum lk_rel_node)(unsigned long)m->private;
	int i, j;

	(void)v;

	switch (node) {
	case LK_REL_NODE_CONTEND:
		seq_printf(m, "%-16s%-16s%-16s\n", "", "total", "contend");
		for (i = 0; i < LK_REL_LOCK_TYPES; i++) {
			seq_printf(m, "%-16s%-16lld%-16lld\n",
				   rel_lock_str[i], 0LL,
				   atomic64_read(&rel_wait_cnt[i]));
		}
		return 0;
	case LK_REL_NODE_WAITERS:
		seq_printf(m, "%-16s%-16s\n", "", "max_cnts");
		for (i = 0; i < LK_REL_LOCK_TYPES; i++) {
			seq_printf(m, "%-16s%-16lld\n", rel_lock_str[i],
				   atomic64_read(&rel_max_wait_cnt[i]));
		}
		return 0;
	case LK_REL_NODE_CS_DUR:
		seq_printf(m, "%-16s", "");
		for (j = 0; j < LK_REL_CS_LVLS; j++)
			seq_printf(m, "%-12s", rel_cs_labels[j]);
		seq_putc(m, '\n');
		for (i = 0; i < LK_REL_LOCK_TYPES; i++) {
			seq_printf(m, "%-16s", rel_lock_str[i]);
			for (j = 0; j < LK_REL_CS_LVLS; j++)
				seq_printf(m, "%-12d", 0);
			seq_putc(m, '\n');
		}
		return 0;
	case LK_REL_NODE_MAX_DEPTH:
		seq_printf(m, "%-16s%-16d\n", "max_depth:", 0);
		return 0;
	case LK_REL_NODE_SWITCH_CS:
		seq_printf(m, "%-16s%-16s\n%-16lld%-16lld\n",
			   "total", "switch_incs", 0LL, 0LL);
		return 0;
	default:
		return -EINVAL;
	}
}

static int rel_node_open(struct inode *inode, struct file *file)
{
	if (!locking_opt_ready() || !lk_proc_allowed())
		return -EACCES;
	return single_open(file, rel_node_show, pde_data(inode));
}

static ssize_t rel_node_read(struct file *file, char __user *buf, size_t count,
			     loff_t *ppos)
{
	if (!lk_proc_allowed())
		return -EACCES;
	return seq_read(file, buf, count, ppos);
}

static const struct proc_ops rel_node_ops = {
	.proc_open	= rel_node_open,
	.proc_read	= rel_node_read,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static void reliab_remove_subnodes_locked(void)
{
	int i;

	for (i = LK_REL_NODE_COUNT - 1; i >= 0; i--) {
		proc_remove(rel_nodes[i]);
		rel_nodes[i] = NULL;
	}
}

static int reliab_create_subnodes_locked(void)
{
	int i;

	for (i = 0; i < LK_REL_NODE_COUNT; i++) {
		rel_nodes[i] = lk_proc_create_file(
			rel_node_names[i], 0440, &rel_node_ops,
			(void *)(unsigned long)i);
		if (!rel_nodes[i]) {
			reliab_remove_subnodes_locked();
			return -ENOENT;
		}
	}
	return 0;
}

static ssize_t reliab_enable_read(struct file *file, char __user *buf,
				  size_t count, loff_t *ppos)
{
	char out[32];
	int len;

	(void)file;

	if (!locking_opt_ready() || !lk_proc_allowed())
		return -EACCES;
	len = scnprintf(out, sizeof(out), "debug_enable_flag=%d\n",
			READ_ONCE(reliab_enabled) ? 1 : 0);
	return simple_read_from_buffer(buf, count, ppos, out, len);
}

static ssize_t reliab_enable_write(struct file *file, const char __user *buf,
				   size_t count, loff_t *ppos)
{
	char kbuf[8];
	int val, ret;

	(void)file;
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

	ret = kstrtoint(strim(kbuf), 10, &val);
	if (ret || (val != 0 && val != 1))
		return -EINVAL;

	mutex_lock(&reliab_ctrl_lock);
	if (!d_krn_reliab) {
		mutex_unlock(&reliab_ctrl_lock);
		return -ENODEV;
	}
	if (val && !reliab_enabled) {
		ret = reliab_create_subnodes_locked();
		if (ret) {
			mutex_unlock(&reliab_ctrl_lock);
			return ret;
		}
		WRITE_ONCE(reliab_enabled, true);
		ret = locking_opt_sync_hooks();
		if (ret) {
			WRITE_ONCE(reliab_enabled, false);
			reliab_remove_subnodes_locked();
			mutex_unlock(&reliab_ctrl_lock);
			return ret;
		}
	} else if (!val && reliab_enabled) {
		WRITE_ONCE(reliab_enabled, false);
		reliab_remove_subnodes_locked();
		locking_opt_sync_hooks();
	}
	mutex_unlock(&reliab_ctrl_lock);
	return (ssize_t)count;
}

static const struct proc_ops reliab_enable_ops = {
	.proc_read	= reliab_enable_read,
	.proc_write	= reliab_enable_write,
	.proc_lseek	= default_llseek,
};

int krn_reliab_init(void)
{
	mutex_lock(&reliab_ctrl_lock);
	d_krn_reliab = lk_proc_create_dir(KRN_RELIAB_DIR, 0550);
	if (!d_krn_reliab) {
		mutex_unlock(&reliab_ctrl_lock);
		return -ENOMEM;
	}
	d_debug_enable = lk_proc_create_file(
		KRN_RELIAB_DIR "/debug_enable", 0660, &reliab_enable_ops, NULL);
	if (!d_debug_enable) {
		proc_remove(d_krn_reliab);
		d_krn_reliab = NULL;
		mutex_unlock(&reliab_ctrl_lock);
		return -ENOMEM;
	}
	WRITE_ONCE(reliab_enabled, false);
	mutex_unlock(&reliab_ctrl_lock);
	return 0;
}

void krn_reliab_remove_procs(void)
{
	struct proc_dir_entry *sub[LK_REL_NODE_COUNT];
	struct proc_dir_entry *en_entry;
	struct proc_dir_entry *dir_entry;
	int i;

	mutex_lock(&reliab_ctrl_lock);
	WRITE_ONCE(reliab_enabled, false);
	for (i = 0; i < LK_REL_NODE_COUNT; i++) {
		sub[i] = rel_nodes[i];
		rel_nodes[i] = NULL;
	}
	en_entry = d_debug_enable;
	d_debug_enable = NULL;
	dir_entry = d_krn_reliab;
	d_krn_reliab = NULL;
	mutex_unlock(&reliab_ctrl_lock);

	/* Never hold reliab_ctrl_lock across proc_remove() (AB-BA with reliab_enable_write). */
	for (i = LK_REL_NODE_COUNT - 1; i >= 0; i--)
		proc_remove(sub[i]);
	proc_remove(en_entry);
	proc_remove(dir_entry);
}

void krn_reliab_exit(void)
{
	/* All proc nodes already removed in krn_reliab_remove_procs(). */
	WRITE_ONCE(reliab_enabled, false);
}
