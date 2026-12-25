// SPDX-License-Identifier: GPL-2.0-only
/*
 * Marble P1 sa_ddl control plane (/proc/oplus_scheduler/sched_assist/{ddl_task,ddl_sinfo}).
 * Fixes donor bugs: proper IOCTL cmd dispatch, bounded spinlock hit table, and
 * clean 6.6 WALT integration via marble_p1_task_ext::ddl_ms + walt_register_ddl_ops.
 */
#include <linux/compat.h>
#include <linux/marble_sa.h>
#include <linux/pid.h>
#include <linux/proc_fs.h>
#include <linux/sched/signal.h>
#include <linux/sched/task.h>
#include <linux/seq_file.h>
#include <linux/spinlock.h>
#include <linux/uaccess.h>
#include "sa_internal.h"

#define DDL_MAGIC		0xDD
#define MAX_DDL_LIMIT		5000U
#define NUM_DDL_HIT_ITEM	50

enum ddl_cmd_id {
	SET_THREAD_DDL = 0,
	SET_PROCESS_DDL = 1,
	DDL_CMD_MAX,
};

struct ddl_ioctl_data {
	pid_t pid;
	u64 ddl;
};

static_assert(sizeof(struct ddl_ioctl_data) == 16);

#define IOCTL_SET_THREAD_DDL	_IOW(DDL_MAGIC, SET_THREAD_DDL, struct ddl_ioctl_data)
#define IOCTL_SET_PROCESS_DDL	_IOW(DDL_MAGIC, SET_PROCESS_DDL, struct ddl_ioctl_data)

struct ddl_hit_entry {
	char comm[TASK_COMM_LEN];
	u64 hit;
};

static DEFINE_RAW_SPINLOCK(ddl_hit_lock);
static struct ddl_hit_entry ddl_hits[NUM_DDL_HIT_ITEM];
static unsigned int ddl_hit_cursor;
static u32 sa_ddl_enabled = 1;
static struct proc_dir_entry *ddl_task_entry, *ddl_sinfo_entry, *ddl_en_entry;

static void sa_ddl_on_hit(struct task_struct *p)
{
	char comm[TASK_COMM_LEN];
	unsigned long flags;
	int i;

	if (!READ_ONCE(sa_ddl_enabled))
		return;

	data_race(memcpy(comm, p->comm, sizeof(comm)));
	comm[TASK_COMM_LEN - 1] = '\0';

	raw_spin_lock_irqsave(&ddl_hit_lock, flags);
	for (i = 0; i < NUM_DDL_HIT_ITEM; i++) {
		if (ddl_hits[i].hit && !strncmp(ddl_hits[i].comm, comm, TASK_COMM_LEN)) {
			ddl_hits[i].hit++;
			goto out;
		}
	}
	i = ddl_hit_cursor++ % NUM_DDL_HIT_ITEM;
	memcpy(ddl_hits[i].comm, comm, TASK_COMM_LEN);
	ddl_hits[i].hit = 1;
out:
	raw_spin_unlock_irqrestore(&ddl_hit_lock, flags);
}

static const struct marble_ddl_ops sa_ddl_ops = {
	.on_hit = sa_ddl_on_hit,
};

static int sa_ddl_apply_task(struct task_struct *p, u64 ddl_ms)
{
	struct marble_p1_task_ext *ext;

	if (!p || !marble_sa_normal(p))
		return -EINVAL;
	ext = marble_p1_ext(p);
	WRITE_ONCE(ext->ddl_ms, (u16)min_t(u64, ddl_ms, MAX_DDL_LIMIT));
	if (!ddl_ms)
		marble_walt_sa_refresh(p);
	return 0;
}

static int sa_ddl_set(pid_t nr, u64 ddl_ms, bool process)
{
	struct pid *id;
	struct task_struct *p, *t;
	int ret = 0;

	if (!msa_privileged())
		return -EPERM;
	if (nr <= 0 || ddl_ms > MAX_DDL_LIMIT)
		return -EINVAL;
	if (ddl_ms && !READ_ONCE(sa_ddl_enabled))
		return 0;
	id = find_get_pid(nr);
	p = id ? get_pid_task(id, PIDTYPE_PID) : NULL;
	put_pid(id);
	if (!p)
		return -ESRCH;
	if (!process) {
		ret = sa_ddl_apply_task(p, ddl_ms);
	} else {
		rcu_read_lock();
		for_each_thread(p, t) {
			struct marble_p1_task_ext *ext;
			bool had_ddl;

			if (!marble_sa_normal(t))
				continue;
			ext = marble_p1_ext(t);
			had_ddl = READ_ONCE(ext->ddl_ms) != 0 ||
				  (READ_ONCE(ext->ddl_active) &
				   (MSA_DDL_QUEUED | MSA_DDL_EXPIRED));
			WRITE_ONCE(ext->ddl_ms, (u16)ddl_ms);
			if (!ddl_ms && had_ddl)
				marble_walt_sa_refresh_deferred(t);
		}
		rcu_read_unlock();
	}
	put_task_struct(p);
	return ret;
}

static long ddl_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct ddl_ioctl_data data;

	if (cmd != IOCTL_SET_THREAD_DDL && cmd != IOCTL_SET_PROCESS_DDL)
		return -ENOTTY;
	if (copy_from_user(&data, (void __user *)arg, sizeof(data)))
		return -EFAULT;
	return sa_ddl_set(data.pid, data.ddl, cmd == IOCTL_SET_PROCESS_DDL);
}

#ifdef CONFIG_COMPAT
static long ddl_compat_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	return ddl_ioctl(file, cmd, (unsigned long)compat_ptr(arg));
}
#endif

static ssize_t ddl_task_write(struct file *file, const char __user *buf, size_t count, loff_t *pos)
{
	char text[64];
	int pid;
	u64 ddl;
	int ret;

	if (!count || count >= sizeof(text))
		return -EINVAL;
	if (copy_from_user(text, buf, count))
		return -EFAULT;
	if (memchr(text, '\0', count))
		return -EINVAL;
	text[count] = '\0';
	if (sscanf(text, "%d %llu", &pid, &ddl) != 2)
		return -EINVAL;
	ret = sa_ddl_set(pid, ddl, false);
	return ret ? ret : count;
}

static int ddl_sinfo_show(struct seq_file *m, void *unused)
{
	struct ddl_hit_entry snap[NUM_DDL_HIT_ITEM];
	unsigned long flags;
	int i;

	if (!msa_privileged())
		return -EPERM;
	raw_spin_lock_irqsave(&ddl_hit_lock, flags);
	memcpy(snap, ddl_hits, sizeof(snap));
	raw_spin_unlock_irqrestore(&ddl_hit_lock, flags);

	for (i = 0; i < NUM_DDL_HIT_ITEM; i++)
		if (snap[i].hit)
			seq_printf(m, "%-16s %llu\n", snap[i].comm, snap[i].hit);
	return 0;
}

static int ddl_en_show(struct seq_file *m, void *unused)
{
	if (!msa_privileged())
		return -EPERM;
	seq_printf(m, "%u\n", READ_ONCE(sa_ddl_enabled));
	return 0;
}

static int ddl_en_open(struct inode *inode, struct file *file)
{
	return single_open(file, ddl_en_show, NULL);
}

static ssize_t ddl_en_write(struct file *file, const char __user *buf, size_t count, loff_t *pos)
{
	char text[16];
	u32 val;

	if (!msa_privileged())
		return -EPERM;
	if (!count || count >= sizeof(text))
		return -EINVAL;
	if (copy_from_user(text, buf, count))
		return -EFAULT;
	if (memchr(text, '\0', count))
		return -EINVAL;
	text[count] = '\0';
	if (kstrtou32(strim(text), 10, &val) || val > 1)
		return -EINVAL;
	WRITE_ONCE(sa_ddl_enabled, val);
	if (!val) {
		struct task_struct *g, *p;

		rcu_read_lock();
		for_each_process_thread(g, p) {
			if (READ_ONCE(marble_p1_ext(p)->ddl_ms)) {
				WRITE_ONCE(marble_p1_ext(p)->ddl_ms, 0);
				marble_walt_sa_refresh_deferred(p);
			}
		}
		rcu_read_unlock();
	}
	return count;
}

static const struct proc_ops ddl_en_ops = {
	.proc_open = ddl_en_open,
	.proc_read = seq_read,
	.proc_write = ddl_en_write,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

static const struct proc_ops ddl_task_ops = {
	.proc_write = ddl_task_write,
	.proc_ioctl = ddl_ioctl,
#ifdef CONFIG_COMPAT
	.proc_compat_ioctl = ddl_compat_ioctl,
#endif
	.proc_lseek = default_llseek,
};

int sa_ddl_init(struct proc_dir_entry *sa_dir)
{
	int ret;

	if (!sa_dir)
		return -EINVAL;
	ret = walt_register_ddl_ops(&sa_ddl_ops);
	if (ret)
		return ret;
	ddl_task_entry = proc_create("ddl_task", 0660, sa_dir, &ddl_task_ops);
	if (!ddl_task_entry)
		goto err_ops;
	proc_set_user(ddl_task_entry, GLOBAL_ROOT_UID, KGIDT_INIT(1000));

	ddl_sinfo_entry = proc_create_single("ddl_sinfo", 0440, sa_dir, ddl_sinfo_show);
	if (!ddl_sinfo_entry)
		goto err_task;
	proc_set_user(ddl_sinfo_entry, GLOBAL_ROOT_UID, KGIDT_INIT(1000));

	ddl_en_entry = proc_create("sched_ddl_enabled", 0660, sa_dir, &ddl_en_ops);
	if (!ddl_en_entry)
		goto err_sinfo;
	proc_set_user(ddl_en_entry, GLOBAL_ROOT_UID, KGIDT_INIT(1000));
	return 0;

err_sinfo:
	proc_remove(ddl_sinfo_entry);
	ddl_sinfo_entry = NULL;
err_task:
	proc_remove(ddl_task_entry);
	ddl_task_entry = NULL;
err_ops:
	walt_unregister_ddl_ops(&sa_ddl_ops);
	return -ENOMEM;
}

void sa_ddl_exit(void)
{
	struct task_struct *g, *p;

	proc_remove(ddl_en_entry);
	proc_remove(ddl_sinfo_entry);
	proc_remove(ddl_task_entry);
	ddl_en_entry = ddl_sinfo_entry = ddl_task_entry = NULL;
	walt_unregister_ddl_ops(&sa_ddl_ops);

	rcu_read_lock();
	for_each_process_thread(g, p) {
		struct marble_p1_task_ext *ext = marble_p1_ext(p);

		if (READ_ONCE(ext->ddl_ms) ||
		    (READ_ONCE(ext->ddl_active) & (MSA_DDL_QUEUED | MSA_DDL_EXPIRED))) {
			WRITE_ONCE(ext->ddl_ms, 0);
			marble_walt_sa_refresh_deferred(p);
		}
	}
	rcu_read_unlock();
}
