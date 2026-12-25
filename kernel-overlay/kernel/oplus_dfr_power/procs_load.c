// SPDX-License-Identifier: GPL-2.0-only
/*
 * Top-process CPU load reporter (/proc/oplus_power/top_process).
 */
#define pr_fmt(fmt) "oplus_procs_load: " fmt

#include <linux/cpumask.h>
#include <linux/kernel_stat.h>
#include <linux/ktime.h>
#include <linux/mutex.h>
#include <linux/proc_fs.h>
#include <linux/rcupdate.h>
#include <linux/sched.h>
#include <linux/sched/cputime.h>
#include <linux/sched/signal.h>
#include <linux/seq_file.h>
#include <linux/sort.h>
#include <linux/tick.h>
#include <linux/vmalloc.h>

#include "oplus_dfr_power_internal.h"

#define MIN_WINDOW_NS		(1000000000LL)
#define MAX_WINDOW_NS		(10LL * 60LL * MIN_WINDOW_NS)
#define MAX_THREAD_INFO		4096
#define TASK_INFO_MEM_SIZE	(MAX_THREAD_INFO * sizeof(struct pcu_task_info))

struct pcu_task_info {
	u64 sum_exec;
	pid_t pid;
	char comm[TASK_COMM_LEN];
};

struct procs_cpu_usage {
	struct pcu_task_info *curr_tasks;
	int curr_num;
	struct pcu_task_info *last_tasks;
	int last_num;
	struct pcu_task_info *rank_tasks;
	int rank_num;
	ktime_t last_win_start;
	struct kernel_cpustat last_cpustat;
	struct mutex lock;
};

static struct procs_cpu_usage g_pcu;
static struct proc_dir_entry *oplus_power_dir;
static struct proc_dir_entry *top_proc_entry;

static u64 pcu_cpu_idle_time(int cpu)
{
	u64 idle_us = -1ULL;

	if (cpu_online(cpu))
		idle_us = get_cpu_idle_time_us(cpu, NULL);
	if (idle_us == -1ULL)
		return kcpustat_cpu(cpu).cpustat[CPUTIME_IDLE];
	return idle_us * NSEC_PER_USEC;
}

static u64 pcu_cpu_iowait_time(int cpu)
{
	u64 iowait_us = -1ULL;

	if (cpu_online(cpu))
		iowait_us = get_cpu_iowait_time_us(cpu, NULL);
	if (iowait_us == -1ULL)
		return kcpustat_cpu(cpu).cpustat[CPUTIME_IOWAIT];
	return iowait_us * NSEC_PER_USEC;
}

static u64 pcu_cpustat_delta(const struct kernel_cpustat *now,
			     const struct kernel_cpustat *last)
{
	u64 total = 0;
	int i;
	int ncpus = num_possible_cpus();

	for (i = CPUTIME_USER; i < NR_STATS; i++) {
		if (now->cpustat[i] >= last->cpustat[i])
			total += now->cpustat[i] - last->cpustat[i];
	}
	if (ncpus <= 0)
		ncpus = 1;
	return div_u64(total, ncpus);
}

static void pcu_get_cpustat(struct kernel_cpustat *stat)
{
	int cpu, i;

	memset(stat, 0, sizeof(*stat));
	for_each_possible_cpu(cpu) {
		for (i = 0; i < NR_STATS; i++) {
			if (i == CPUTIME_IDLE)
				stat->cpustat[i] += pcu_cpu_idle_time(cpu);
			else if (i == CPUTIME_IOWAIT)
				stat->cpustat[i] += pcu_cpu_iowait_time(cpu);
			else
				stat->cpustat[i] += kcpustat_cpu(cpu).cpustat[i];
		}
	}
}

static int pcu_cmp_tasks(const void *a, const void *b)
{
	const struct pcu_task_info *s1 = a;
	const struct pcu_task_info *s2 = b;

	if (s1->sum_exec > s2->sum_exec)
		return -1;
	if (s1->sum_exec < s2->sum_exec)
		return 1;
	return 0;
}

static void pcu_calc_deltas(const struct pcu_task_info *curr, int total)
{
	int i, j, cnt = 0;

	for (i = 0; i < g_pcu.last_num && cnt < MAX_THREAD_INFO; i++) {
		for (j = 0; j < total; j++) {
			if (g_pcu.last_tasks[i].pid != curr[j].pid)
				continue;
			if (curr[j].sum_exec > g_pcu.last_tasks[i].sum_exec) {
				u64 diff = curr[j].sum_exec - g_pcu.last_tasks[i].sum_exec;

				if (diff < (u64)MAX_WINDOW_NS) {
					g_pcu.rank_tasks[cnt] = g_pcu.last_tasks[i];
					g_pcu.rank_tasks[cnt].sum_exec = diff;
					cnt++;
				}
			}
			break;
		}
	}
	g_pcu.rank_num = cnt;
}

static int pcu_ensure_buffers_locked(void)
{
	if (g_pcu.curr_tasks && g_pcu.last_tasks && g_pcu.rank_tasks)
		return 0;

	if (!g_pcu.curr_tasks)
		g_pcu.curr_tasks = vzalloc(TASK_INFO_MEM_SIZE);
	if (!g_pcu.last_tasks)
		g_pcu.last_tasks = vzalloc(TASK_INFO_MEM_SIZE);
	if (!g_pcu.rank_tasks)
		g_pcu.rank_tasks = vzalloc(TASK_INFO_MEM_SIZE);

	if (!g_pcu.curr_tasks || !g_pcu.last_tasks || !g_pcu.rank_tasks) {
		vfree(g_pcu.rank_tasks);
		vfree(g_pcu.last_tasks);
		vfree(g_pcu.curr_tasks);
		g_pcu.rank_tasks = NULL;
		g_pcu.last_tasks = NULL;
		g_pcu.curr_tasks = NULL;
		return -ENOMEM;
	}
	return 0;
}

static int procs_cpu_usage_show(struct seq_file *m, void *v)
{
	struct task_struct *p, *t;
	struct pcu_task_info *tmp;
	struct kernel_cpustat cpustat;
	ktime_t now;
	s64 window_ns;
	int total = 0, i;

	mutex_lock(&g_pcu.lock);
	now = ktime_get();
	window_ns = ktime_to_ns(ktime_sub(now, g_pcu.last_win_start));
	if (g_pcu.last_num > 0 && window_ns < MIN_WINDOW_NS) {
		mutex_unlock(&g_pcu.lock);
		return -EAGAIN;
	}
	if (pcu_ensure_buffers_locked()) {
		mutex_unlock(&g_pcu.lock);
		return -ENOMEM;
	}

	g_pcu.last_win_start = now;
	pcu_get_cpustat(&cpustat);

	rcu_read_lock();
	for_each_process(p) {
		u64 sum_thread = 0;

		for_each_thread(p, t)
			sum_thread += READ_ONCE(t->se.sum_exec_runtime);
		g_pcu.curr_tasks[total].sum_exec = sum_thread;
		g_pcu.curr_tasks[total].pid = p->pid;
		strscpy(g_pcu.curr_tasks[total].comm, p->comm,
			sizeof(g_pcu.curr_tasks[total].comm));
		total++;
		if (total >= MAX_THREAD_INFO)
			break;
	}
	rcu_read_unlock();
	g_pcu.curr_num = total;

	if (g_pcu.last_num > 0) {
		u64 total_cpu = pcu_cpustat_delta(&cpustat, &g_pcu.last_cpustat);
		int n_rank;

		if (total_cpu > 0) {
			pcu_calc_deltas(g_pcu.curr_tasks, total);
			sort(g_pcu.rank_tasks, g_pcu.rank_num,
			     sizeof(struct pcu_task_info), pcu_cmp_tasks, NULL);
			n_rank = min(g_pcu.rank_num, 5);
			for (i = 0; i < n_rank; i++) {
				u64 pct = div64_u64(g_pcu.rank_tasks[i].sum_exec * 100ULL,
						    total_cpu);
				seq_printf(m, "%d %llu %s\n",
					   g_pcu.rank_tasks[i].pid, pct,
					   g_pcu.rank_tasks[i].comm);
			}
		}
	}

	tmp = g_pcu.last_tasks;
	g_pcu.last_tasks = g_pcu.curr_tasks;
	g_pcu.curr_tasks = tmp;
	g_pcu.last_num = g_pcu.curr_num;
	g_pcu.curr_num = 0;
	g_pcu.rank_num = 0;
	g_pcu.last_cpustat = cpustat;
	mutex_unlock(&g_pcu.lock);
	return 0;
}

static int procs_cpu_usage_open(struct inode *inode, struct file *filp)
{
	return single_open(filp, procs_cpu_usage_show, NULL);
}

static const struct proc_ops procs_cpu_usage_fops = {
	.proc_open	= procs_cpu_usage_open,
	.proc_read	= seq_read,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

int pm_procs_load_init(void)
{
	mutex_init(&g_pcu.lock);

	oplus_power_dir = proc_mkdir("oplus_power", NULL);
	if (!oplus_power_dir) {
		pm_procs_load_exit();
		return -ENOMEM;
	}

	top_proc_entry = proc_create("top_process", 0444, oplus_power_dir,
				     &procs_cpu_usage_fops);
	if (!top_proc_entry) {
		pm_procs_load_exit();
		return -ENOMEM;
	}
	return 0;
}

void pm_procs_load_exit(void)
{
	proc_remove(top_proc_entry);
	proc_remove(oplus_power_dir);
	top_proc_entry = NULL;
	oplus_power_dir = NULL;
	vfree(g_pcu.rank_tasks);
	vfree(g_pcu.last_tasks);
	vfree(g_pcu.curr_tasks);
	g_pcu.rank_tasks = NULL;
	g_pcu.last_tasks = NULL;
	g_pcu.curr_tasks = NULL;
	g_pcu.curr_num = 0;
	g_pcu.last_num = 0;
	g_pcu.rank_num = 0;
}
