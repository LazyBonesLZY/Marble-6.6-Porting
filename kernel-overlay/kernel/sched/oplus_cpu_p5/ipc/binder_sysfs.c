// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2020 Oplus. All rights reserved.
 * Marble 6.6 port: /proc/oplus_binder/ entries owned by oplus_binder_strategy.
 *
 * async_ux_enable, sync_ux_enable, and async_ux_sts are owned by
 * oplus_bsp_sched_assist.ko (sa_binder_async.c) and are NOT duplicated here.
 */

#include <linux/compat.h>
#include <linux/errno.h>
#include <linux/ioctl.h>
#include <linux/proc_fs.h>
#include <linux/sched/signal.h>
#include <linux/seq_file.h>
#include <linux/string.h>
#include <linux/uaccess.h>

#include "obs_internal.h"

/*
 * ColorOS libSchedAssistExtImpl.so passes an 8-byte int[2]{tid, flag} buffer,
 * while its header macro encodes 'z' (0x7a) in the ioctl size field.
 * Always copy sizeof(args), never _IOC_SIZE(cmd).
 */
#define OBS_IOCTL_SET_UX_FLAG	_IOC(_IOC_WRITE, 'i', 0, 'z') /* 0x407a6900 */

enum obs_proc_node {
	OBS_NODE_SET_LAST_ASYNC_UX = 0,
	OBS_NODE_SET_ASYNC_AFTER_PENDING,
	OBS_NODE_UX_FLAG,
	OBS_NODE_ALL_TASKS_UX_STS,
	OBS_NODE_SCHED_DEBUG,
	OBS_NODE_UNSET_UX_MATCH_T,
	OBS_NODE_SYNC_INSERT_QUEUE,
	OBS_NODE_FG_LIST_ENABLE,
	OBS_NODE_FG_LIST_ASYNC_FIRST,
	OBS_NODE_GET_RANDOM_BINDER_TASK,
	OBS_NODE_OBS_ENABLED,
	OBS_NODE_OBS_BG_THREAD,
	OBS_NODE_OBS_DEBUG,
	OBS_NODE_SYSTEMSERVER,
	OBS_NODE_MAX,
};

struct obs_proc_spec {
	const char *name;
	umode_t mode;
	enum obs_proc_node id;
};

static const struct obs_proc_spec obs_specs[OBS_NODE_MAX] = {
	{ "set_last_async_ux",		0660, OBS_NODE_SET_LAST_ASYNC_UX },
	{ "set_async_ux_after_pending",	0660, OBS_NODE_SET_ASYNC_AFTER_PENDING },
	{ "ux_flag",			0666, OBS_NODE_UX_FLAG },
	{ "all_tasks_ux_sts",		0440, OBS_NODE_ALL_TASKS_UX_STS },
	{ "sched_debug",		0660, OBS_NODE_SCHED_DEBUG },
	{ "unset_ux_match_t",		0660, OBS_NODE_UNSET_UX_MATCH_T },
	{ "sync_insert_queue",		0660, OBS_NODE_SYNC_INSERT_QUEUE },
	{ "fg_list_enable",		0660, OBS_NODE_FG_LIST_ENABLE },
	{ "fg_list_async_first",	0660, OBS_NODE_FG_LIST_ASYNC_FIRST },
	{ "get_random_binder_task",	0660, OBS_NODE_GET_RANDOM_BINDER_TASK },
	{ "obs_enabled",		0660, OBS_NODE_OBS_ENABLED },
	{ "obs_bg_thread",		0440, OBS_NODE_OBS_BG_THREAD },
	{ "obs_debug",			0660, OBS_NODE_OBS_DEBUG },
	{ "systemserver",		0440, OBS_NODE_SYSTEMSERVER },
};

static struct proc_dir_entry *obs_parent_dir;
static struct proc_dir_entry *obs_entries[OBS_NODE_MAX];

static int obs_proc_show(struct seq_file *m, void *unused)
{
	enum obs_proc_node id = (unsigned long)m->private;
	struct obs_trans_stats ts;
	struct obs_sched_stats ss;

	if (id != OBS_NODE_UX_FLAG && !obs_privileged())
		return -EPERM;

	switch (id) {
	case OBS_NODE_SET_LAST_ASYNC_UX:
		seq_printf(m, "%u\n", READ_ONCE(obs_set_last_async_ux));
		break;
	case OBS_NODE_SET_ASYNC_AFTER_PENDING:
		seq_printf(m, "%u\n", READ_ONCE(obs_set_async_ux_after_pending));
		break;
	case OBS_NODE_UX_FLAG:
		seq_printf(m, "comm=%s pid=%d tgid=%d enable=%d ux=%d ux_prio=%d\n",
			   current->comm, current->pid, current->tgid,
			   obs_ux_flag_get_task(current),
			   marble_sa_task_ux(current) ? 1 : 0,
			   marble_sa_ux_prio(current));
		break;
	case OBS_NODE_ALL_TASKS_UX_STS:
		obs_ux_flag_dump_seq(m);
		break;
	case OBS_NODE_SCHED_DEBUG:
		obs_sched_get_stats(&ss);
		seq_printf(m, "mask=%llu last_async_ux_hit=%llu after_pending_hit=%llu sync_insert_hit=%llu random_task_boost=%llu poll_idle_fallback=%llu fg_enqueued=%llu fg_selected=%llu inh_granted=%llu inh_released=%llu inh_full=%llu\n",
			   READ_ONCE(obs_sched_debug),
			   ss.last_async_ux_hit, ss.async_after_pending_hit,
			   ss.sync_insert_hit, ss.random_task_boost,
			   ss.poll_idle_fallback, ss.fg_list_enqueued,
			   ss.fg_list_selected,
			   ss.inh_granted, ss.inh_released, ss.inh_table_full);
		break;
	case OBS_NODE_UNSET_UX_MATCH_T:
		seq_printf(m, "%u\n", READ_ONCE(obs_unset_ux_match_t));
		break;
	case OBS_NODE_SYNC_INSERT_QUEUE:
		seq_printf(m, "%u\n", READ_ONCE(obs_sync_insert_queue));
		break;
	case OBS_NODE_FG_LIST_ENABLE:
		seq_printf(m, "%u\n", READ_ONCE(obs_fg_list_enable));
		break;
	case OBS_NODE_FG_LIST_ASYNC_FIRST:
		seq_printf(m, "%u\n", READ_ONCE(obs_fg_list_async_first));
		break;
	case OBS_NODE_GET_RANDOM_BINDER_TASK:
		seq_printf(m, "%u\n", READ_ONCE(obs_get_random_binder_task));
		break;
	case OBS_NODE_OBS_ENABLED:
		seq_printf(m, "obs enable=%u\n", READ_ONCE(obs_control_enable));
		break;
	case OBS_NODE_OBS_BG_THREAD:
		obs_trans_get_stats(&ts);
		seq_printf(m, "obs bg_thread pid=%d\n", ts.bg_thread_pid);
		break;
	case OBS_NODE_OBS_DEBUG:
		seq_printf(m, "obs debug=%u\n", READ_ONCE(obs_debug_enable));
		break;
	case OBS_NODE_SYSTEMSERVER:
		obs_trans_get_stats(&ts);
		seq_printf(m,
			   "async_mem_over_high: %llu\n"
			   "async_mem_over_low: %llu\n"
			   "sync_mem_over_high: %llu\n"
			   "sync_mem_over_low: %llu\n"
			   "warning_cg_bg: %llu\n"
			   "warning: %llu\n",
			   ts.async_mem_over_high, ts.async_mem_over_low,
			   ts.sync_mem_over_high, ts.sync_mem_over_low,
			   ts.warning_cg_bg, ts.warning);
		break;
	default:
		return -EINVAL;
	}
	return 0;
}

static int obs_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, obs_proc_show, pde_data(inode));
}

static pid_t obs_resolve_ux_pid(int raw_pid, bool allow_zero)
{
	if (raw_pid == -1 || (allow_zero && raw_pid == 0))
		return task_pid_vnr(current);
	return (pid_t)raw_pid;
}

static int obs_ux_flag_check_perm(pid_t pid)
{
	struct task_struct *task;
	bool allowed;

	if (pid <= 0 || pid > PID_MAX_LIMIT)
		return -EINVAL;
	if (obs_privileged())
		return 0;

	rcu_read_lock();
	task = find_task_by_vpid(pid);
	if (!task) {
		rcu_read_unlock();
		return -ESRCH;
	}
	allowed = same_thread_group(task, current) &&
		  uid_eq(task_uid(task), current_uid());
	rcu_read_unlock();
	return allowed ? 0 : -EPERM;
}

static int obs_handle_ux_flag_write(char *str)
{
	char *tok;
	char opt[3][16];
	int cnt = 0;
	int pid, val, ret;

	while ((tok = strsep(&str, " \t")) != NULL) {
		if (!*tok)
			continue;
		if (cnt >= 3)
			return -EINVAL;
		if (strscpy(opt[cnt], tok, sizeof(opt[cnt])) < 0)
			return -EINVAL;
		cnt++;
	}

	if (cnt == 2 && !strcmp(opt[0], "r")) {
		ret = kstrtoint(opt[1], 10, &pid);
		if (ret)
			return ret;
		pid = obs_resolve_ux_pid(pid, false);
		ret = obs_ux_flag_check_perm(pid);
		if (ret)
			return ret;
		return obs_ux_flag_clear(pid);
	}

	if (cnt == 3 && !strcmp(opt[0], "p")) {
		ret = kstrtoint(opt[1], 10, &pid);
		if (ret)
			return ret;
		ret = kstrtoint(opt[2], 10, &val);
		if (ret)
			return ret;
		pid = obs_resolve_ux_pid(pid, false);
		ret = obs_ux_flag_check_perm(pid);
		if (ret)
			return ret;
		return obs_ux_flag_set(pid, val);
	}

	return -EINVAL;
}

static ssize_t obs_proc_write(struct file *file, const char __user *buf,
			      size_t count, loff_t *ppos)
{
	enum obs_proc_node id = (unsigned long)pde_data(file_inode(file));
	char text[64];
	u32 val;
	u64 val64;
	int ret;

	if (id != OBS_NODE_UX_FLAG && !obs_privileged())
		return -EPERM;

	if (id == OBS_NODE_ALL_TASKS_UX_STS ||
	    id == OBS_NODE_OBS_BG_THREAD ||
	    id == OBS_NODE_SYSTEMSERVER)
		return -EPERM;

	if (!count || count >= sizeof(text))
		return -EINVAL;
	if (copy_from_user(text, buf, count))
		return -EFAULT;
	if (memchr(text, '\0', count))
		return -EINVAL;
	text[count] = '\0';

	if (id == OBS_NODE_UX_FLAG) {
		ret = obs_handle_ux_flag_write(strim(text));
		return ret ? ret : (ssize_t)count;
	}

	if (id == OBS_NODE_SCHED_DEBUG) {
		ret = kstrtou64(strim(text), 10, &val64);
		if (ret)
			return -EINVAL;
		WRITE_ONCE(obs_sched_debug, val64);
		return (ssize_t)count;
	}

	ret = kstrtou32(strim(text), 10, &val);
	if (ret || val > 1)
		return -EINVAL;

	switch (id) {
	case OBS_NODE_SET_LAST_ASYNC_UX:
		WRITE_ONCE(obs_set_last_async_ux, val);
		break;
	case OBS_NODE_SET_ASYNC_AFTER_PENDING:
		WRITE_ONCE(obs_set_async_ux_after_pending, val);
		break;
	case OBS_NODE_UNSET_UX_MATCH_T:
		WRITE_ONCE(obs_unset_ux_match_t, val);
		break;
	case OBS_NODE_SYNC_INSERT_QUEUE:
		WRITE_ONCE(obs_sync_insert_queue, val);
		break;
	case OBS_NODE_FG_LIST_ENABLE:
		obs_fg_list_set_enable(val);
		break;
	case OBS_NODE_FG_LIST_ASYNC_FIRST:
		WRITE_ONCE(obs_fg_list_async_first, val);
		break;
	case OBS_NODE_GET_RANDOM_BINDER_TASK:
		WRITE_ONCE(obs_get_random_binder_task, val);
		break;
	case OBS_NODE_OBS_ENABLED:
		WRITE_ONCE(obs_control_enable, val);
		break;
	case OBS_NODE_OBS_DEBUG:
		WRITE_ONCE(obs_debug_enable, val);
		break;
	default:
		return -EINVAL;
	}

	return (ssize_t)count;
}

static long obs_ux_flag_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	int args[2];
	pid_t pid;
	int ret;

	if (cmd != OBS_IOCTL_SET_UX_FLAG)
		return -ENOTTY;
	if (copy_from_user(args, (void __user *)arg, sizeof(args)))
		return -EFAULT;
	if (args[1] < 0 || args[1] >= OBS_ASYNC_UX_MAX)
		return -EINVAL;
	pid = obs_resolve_ux_pid(args[0], true);
	ret = obs_ux_flag_check_perm(pid);
	if (ret)
		return ret;
	return obs_ux_flag_set(pid, args[1]);
}

#ifdef CONFIG_COMPAT
static long obs_ux_flag_compat_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	return obs_ux_flag_ioctl(file, cmd, (unsigned long)compat_ptr(arg));
}
#endif

static const struct proc_ops obs_ux_flag_ops = {
	.proc_open	= obs_proc_open,
	.proc_read	= seq_read,
	.proc_write	= obs_proc_write,
	.proc_ioctl	= obs_ux_flag_ioctl,
#ifdef CONFIG_COMPAT
	.proc_compat_ioctl = obs_ux_flag_compat_ioctl,
#endif
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static const struct proc_ops obs_rw_ops = {
	.proc_open	= obs_proc_open,
	.proc_read	= seq_read,
	.proc_write	= obs_proc_write,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static const struct proc_ops obs_ro_ops = {
	.proc_open	= obs_proc_open,
	.proc_read	= seq_read,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

int oplus_binder_sysfs_init(struct proc_dir_entry *parent)
{
	int i;

	if (!parent)
		return -ENODEV;
	obs_parent_dir = parent;

	for (i = 0; i < OBS_NODE_MAX; i++) {
		const struct obs_proc_spec *s = &obs_specs[i];
		const struct proc_ops *ops = (s->id == OBS_NODE_UX_FLAG) ? &obs_ux_flag_ops :
					     ((s->mode & 0222) ? &obs_rw_ops : &obs_ro_ops);
		struct proc_dir_entry *e;

		e = proc_create_data(s->name, s->mode, parent, ops,
				     (void *)(unsigned long)s->id);
		if (!e)
			goto err_unwind;
		if (s->id != OBS_NODE_UX_FLAG)
			proc_set_user(e, GLOBAL_ROOT_UID, OBS_SYSTEM_GID);
		obs_entries[i] = e;
	}

	return 0;

err_unwind:
	while (--i >= 0) {
		remove_proc_entry(obs_specs[i].name, parent);
		obs_entries[i] = NULL;
	}
	obs_parent_dir = NULL;
	return -ENOMEM;
}

void oplus_binder_sysfs_exit(void)
{
	int i;

	if (!obs_parent_dir)
		return;
	/* Remove only our entries; oplus_bsp_sched_assist owns /proc/oplus_binder. */
	for (i = OBS_NODE_MAX - 1; i >= 0; i--) {
		if (obs_entries[i]) {
			remove_proc_entry(obs_specs[i].name, obs_parent_dir);
			obs_entries[i] = NULL;
		}
	}
	obs_parent_dir = NULL;
}
