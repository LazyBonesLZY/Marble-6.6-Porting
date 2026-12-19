// SPDX-License-Identifier: GPL-2.0-only
/*
 * Marble ColorOS P5 dump_tasks_mem (/proc/oplus_mem/tasks_memory).
 * Uses exported marble_osvelte_gpu_pid_bytes() and dynamic kvcalloc buffer.
 */
#define pr_fmt(fmt) "oplus_dump_tasks_mm: " fmt

#include <linux/cred.h>
#include <linux/errno.h>
#include <linux/fs.h>
#include <linux/kernel.h>
#include <linux/marble_mm_osvelte.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/oom.h>
#include <linux/proc_fs.h>
#include <linux/rcupdate.h>
#include <linux/sched/clock.h>
#include <linux/sched/signal.h>
#include <linux/sched/task.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

#define JUST_IGNORE	(-1000)
#define MAX_DUMP_TASKS	1024

static int show_uid_limit;
static int just_show_one_uid = JUST_IGNORE;
static int just_show_one_pid = JUST_IGNORE;

static struct proc_dir_entry *tasks_mem_entry;
static struct proc_dir_entry *mem_mon_link;

struct process_mem_rec {
	char comm[TASK_COMM_LEN];
	pid_t pid;
	pid_t ppid;
	int oom_score_adj;
	unsigned long rss_kb;
	unsigned long rssfile_kb;
	unsigned long swap_kb;
	unsigned int uid;
	u64 gpu_kb;
};

static int tasks_memory_show(struct seq_file *m, void *p)
{
	struct process_mem_rec *recs;
	struct task_struct *tsk;
	u64 start, rcu_lock_end, end, lock_max = 0, gpu_time = 0;
	int count = 0, i;
	int uid_lim = READ_ONCE(show_uid_limit);
	int one_uid = READ_ONCE(just_show_one_uid);
	int one_pid = READ_ONCE(just_show_one_pid);

	recs = kvcalloc(MAX_DUMP_TASKS, sizeof(*recs), GFP_KERNEL);
	if (!recs)
		return -ENOMEM;

	seq_puts(m, "-------------------------------------------------------\n");
	seq_puts(m, "memory monitor[node_version:2] for ns\n");
	seq_puts(m, "-------------------------------------------------------\n");
	seq_printf(m, "%-24s\t%-24s\t%-24s\t%-24s\t%-24s\t%-24s\t%-24s\t%-24s\t%-24s\t%-18s\n",
		   "task_name", "pid", "uid", "oom_score_adj", "rss",
		   "swapents_ori", "ion", "GL+dev", "rssfile", "ppid");

	start = sched_clock();
	rcu_read_lock();
	for_each_process(tsk) {
		u64 t0, t1;
		unsigned int uid;

		if (!tsk->signal || (tsk->flags & PF_KTHREAD))
			continue;
		uid = from_kuid_munged(&init_user_ns, task_uid(tsk));
		if (one_uid != JUST_IGNORE && (int)uid != one_uid)
			continue;
		if (one_pid != JUST_IGNORE && tsk->pid != one_pid)
			continue;
		if (uid_lim > (int)uid)
			continue;

		t0 = sched_clock();
		task_lock(tsk);
		if (!tsk->mm) {
			task_unlock(tsk);
			continue;
		}
		recs[count].pid = tsk->pid;
		recs[count].ppid = pid_alive(tsk) ?
			task_tgid_nr(rcu_dereference(tsk->real_parent)) : 0;
		recs[count].uid = uid;
		memcpy(recs[count].comm, tsk->comm, TASK_COMM_LEN);
		recs[count].comm[TASK_COMM_LEN - 1] = '\0';
		recs[count].oom_score_adj = READ_ONCE(tsk->signal->oom_score_adj);
		recs[count].rss_kb = get_mm_rss(tsk->mm) << (PAGE_SHIFT - 10);
#ifdef CONFIG_MMU
		recs[count].rss_kb += (unsigned long)atomic_long_read(&tsk->mm->pgtables_bytes) >> 10;
#endif
		recs[count].rssfile_kb = get_mm_counter(tsk->mm, MM_FILEPAGES) << (PAGE_SHIFT - 10);
		recs[count].swap_kb = get_mm_counter(tsk->mm, MM_SWAPENTS) << (PAGE_SHIFT - 10);
		task_unlock(tsk);
		t1 = sched_clock();
		if (t1 - t0 > lock_max)
			lock_max = t1 - t0;

		count++;
		if (count >= MAX_DUMP_TASKS)
			break;
	}
	rcu_read_unlock();
	rcu_lock_end = sched_clock();

	for (i = 0; i < count; i++) {
		u64 g0 = sched_clock();

		recs[i].gpu_kb = marble_osvelte_gpu_pid_bytes(recs[i].pid) >> 10;
		gpu_time += sched_clock() - g0;
		seq_printf(m, "%-24s\t%-24d\t%-24u\t%-24d\t%-24lu\t%-24lu\t%-24lu\t%-24llu\t%-24lu\t%-18d\n",
			   recs[i].comm, recs[i].pid, recs[i].uid,
			   recs[i].oom_score_adj, recs[i].rss_kb, recs[i].swap_kb,
			   0UL, recs[i].gpu_kb, recs[i].rssfile_kb, recs[i].ppid);
	}
	end = sched_clock();
	seq_printf(m, "read time: %llu ns, rcu_lock: %llu, task_lock_max : %llu, gpu_max_read_time = %llu, record_tasks = %d\n",
		   end - start, rcu_lock_end - start, lock_max, gpu_time, count);
	seq_puts(m, "-------------------------------------------------------\n");
	kvfree(recs);
	return 0;
}

static int tasks_memory_open(struct inode *inode, struct file *file)
{
	return single_open(file, tasks_memory_show, NULL);
}

static ssize_t tasks_memory_write(struct file *file, const char __user *buff,
				  size_t len, loff_t *ppos)
{
	char kbuf[24];
	char *s;
	int val;

	if (!capable(CAP_SYS_ADMIN) && !uid_eq(current_uid(), KUIDT_INIT(1000)))
		return -EPERM;
	if (!buff || !len || len >= sizeof(kbuf))
		return -EINVAL;
	if (copy_from_user(kbuf, buff, len))
		return -EFAULT;
	if (memchr(kbuf, '\0', len))
		return -EINVAL;
	kbuf[len] = '\0';
	s = strim(kbuf);

	if (s[0] == 'u') {
		if (kstrtoint(s + 1, 10, &val))
			return -EINVAL;
		WRITE_ONCE(just_show_one_uid, val);
		WRITE_ONCE(just_show_one_pid, JUST_IGNORE);
		return len;
	}
	if (s[0] == 'p') {
		if (kstrtoint(s + 1, 10, &val))
			return -EINVAL;
		WRITE_ONCE(just_show_one_pid, val);
		WRITE_ONCE(just_show_one_uid, JUST_IGNORE);
		return len;
	}
	if (kstrtoint(s, 10, &val))
		return -EINVAL;
	WRITE_ONCE(show_uid_limit, val);
	WRITE_ONCE(just_show_one_pid, JUST_IGNORE);
	WRITE_ONCE(just_show_one_uid, JUST_IGNORE);
	return len;
}

static const struct proc_ops tasks_memory_ops = {
	.proc_open	= tasks_memory_open,
	.proc_read	= seq_read,
	.proc_write	= tasks_memory_write,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static int __init oplus_dump_tasks_mm_init(void)
{
	if (!oplus_mem_proc_dir)
		return -ENOENT;

	tasks_mem_entry = proc_create("tasks_memory", 0660, oplus_mem_proc_dir,
				      &tasks_memory_ops);
	if (!tasks_mem_entry)
		return -ENOMEM;
	proc_set_user(tasks_mem_entry, GLOBAL_ROOT_UID, KGIDT_INIT(1000));

	/* Donor compatibility alias when memory_monitor is not already present. */
	mem_mon_link = proc_symlink("memory_monitor", oplus_mem_proc_dir,
				    "tasks_memory");
	return 0;
}

static void __exit oplus_dump_tasks_mm_exit(void)
{
	proc_remove(mem_mon_link);
	mem_mon_link = NULL;
	proc_remove(tasks_mem_entry);
	tasks_mem_entry = NULL;
}

module_init(oplus_dump_tasks_mm_init);
module_exit(oplus_dump_tasks_mm_exit);

MODULE_SOFTDEP("pre: oplus_bsp_mm_osvelte");
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("OPlus dump all tasks memory (/proc/oplus_mem/tasks_memory)");
