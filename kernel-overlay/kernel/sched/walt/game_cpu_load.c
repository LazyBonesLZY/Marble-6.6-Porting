// SPDX-License-Identifier: GPL-2.0-only
/*
 * Marble P1 game_opt CPU load telemetry, GAMT scratch, critical_heavy_boost,
 * hybrid_frame_sync (0xE1 + /proc/sys/game_frame_sync/), and task_load_track
 * (0xE1 tlt_ctrl + tt_user signal 45).
 */
#include <linux/compat.h>
#include <linux/cpufreq.h>
#include <linux/cpuidle.h>
#include <linux/hrtimer.h>
#include <linux/irq_work.h>
#include <linux/marble_sa.h>
#include <linux/math64.h>
#include <linux/mutex.h>
#include <linux/pid.h>
#include <linux/proc_fs.h>
#include <linux/sched/signal.h>
#include <linux/sched/task.h>
#include <linux/sched/topology.h>
#include <linux/seq_file.h>
#include <linux/spinlock.h>
#include <linux/sysctl.h>
#include <linux/timekeeping.h>
#include <linux/tracepoint.h>
#include <linux/uaccess.h>
#include <linux/workqueue.h>
#include <trace/events/sched.h>
#include <trace/hooks/cpuidle.h>
#include "game_opt_internal.h"

/* ---------------- 1. CPU Load & GAMT ---------------- */
struct gcl_cpu_state {
	u64 last_ts;
	u64 busy_ns;
	u64 util_ns;
	u64 freq_gen;
	u32 cur_freq;
	u32 max_freq;
	bool idle;
};

static DEFINE_MUTEX(gcl_hook_lock);
static DEFINE_RAW_SPINLOCK(gcl_lock);
static struct tracepoint *gcl_freq_tp;
static bool gcl_load_hooks_on;
static bool gcl_sched_hook_on;
static bool gcl_exiting;
static int gcl_sync_hooks(void);
static struct gcl_cpu_state gcl_cpus[NR_CPUS];
static u64 gcl_bind_gen;
static u64 gcl_snap_ts;
static u32 gcl_busy_pct[NR_CPUS];
static u32 gcl_util_pct[NR_CPUS];
static u64 gcl_interval_us;
static char gamt_buf[2048];
static pid_t gcl_game_tgid;

static void gcl_account_cpu_locked(int cpu, u64 now)
{
	struct gcl_cpu_state *s = &gcl_cpus[cpu];
	u64 delta;

	if (!s->last_ts) {
		s->last_ts = now;
		return;
	}
	if (now <= s->last_ts)
		return;
	delta = now - s->last_ts;
	s->last_ts = now;
	if (!s->idle) {
		s->busy_ns += delta;
		if (s->cur_freq && s->max_freq)
			s->util_ns += div64_u64(delta * s->cur_freq, s->max_freq);
		else
			s->util_ns += delta;
	}
}

static void gcl_idle_enter(void *unused, int *state, struct cpuidle_device *dev)
{
	unsigned long flags;
	int cpu;

	if (!READ_ONCE(gcl_game_tgid) || !dev)
		return;
	cpu = dev->cpu;
	if (cpu < 0 || cpu >= nr_cpu_ids)
		return;
	raw_spin_lock_irqsave(&gcl_lock, flags);
	gcl_account_cpu_locked(cpu, ktime_get_mono_fast_ns());
	gcl_cpus[cpu].idle = true;
	raw_spin_unlock_irqrestore(&gcl_lock, flags);
}

static void gcl_idle_exit(void *unused, int state, struct cpuidle_device *dev)
{
	unsigned long flags;
	int cpu;

	if (!READ_ONCE(gcl_game_tgid) || !dev)
		return;
	cpu = dev->cpu;
	if (cpu < 0 || cpu >= nr_cpu_ids)
		return;
	raw_spin_lock_irqsave(&gcl_lock, flags);
	gcl_account_cpu_locked(cpu, ktime_get_mono_fast_ns());
	gcl_cpus[cpu].idle = false;
	raw_spin_unlock_irqrestore(&gcl_lock, flags);
}

/* cpu_frequency carries the driver's result, not the requested OPP. It
 * covers fast and slow transitions without disabling fast switching via
 * a CPUFREQ_TRANSITION_NOTIFIER. The tracepoint is built in but not exported.
 */
static void gcl_find_freq_tp(struct tracepoint *tp, void *unused)
{
	if (tp->name && !strcmp(tp->name, "cpu_frequency"))
		gcl_freq_tp = tp;
}

static void gcl_frequency(void *unused, unsigned int freq, unsigned int cpu)
{
	unsigned long flags;

	if (!READ_ONCE(gcl_game_tgid) || !freq || cpu >= nr_cpu_ids)
		return;
	raw_spin_lock_irqsave(&gcl_lock, flags);
	gcl_account_cpu_locked(cpu, ktime_get_mono_fast_ns());
	gcl_cpus[cpu].cur_freq = freq;
	gcl_cpus[cpu].freq_gen = gcl_bind_gen;
	raw_spin_unlock_irqrestore(&gcl_lock, flags);
}

static void gcl_snapshot(void)
{
	unsigned long flags;
	u64 now, interval;
	int cpu;

	raw_spin_lock_irqsave(&gcl_lock, flags);
	now = ktime_get_mono_fast_ns();
	interval = gcl_snap_ts && now > gcl_snap_ts ? now - gcl_snap_ts : 0;
	gcl_snap_ts = now;
	gcl_interval_us = div64_u64(interval, NSEC_PER_USEC);
	for_each_possible_cpu(cpu) {
		gcl_account_cpu_locked(cpu, now);
		if (interval) {
			gcl_busy_pct[cpu] = min_t(u64, 100, div64_u64(gcl_cpus[cpu].busy_ns * 100, interval));
			gcl_util_pct[cpu] = min_t(u64, 100, div64_u64(gcl_cpus[cpu].util_ns * 100, interval));
		} else {
			gcl_busy_pct[cpu] = 0;
			gcl_util_pct[cpu] = 0;
		}
		gcl_cpus[cpu].busy_ns = 0;
		gcl_cpus[cpu].util_ns = 0;
	}
	raw_spin_unlock_irqrestore(&gcl_lock, flags);
}

/* ---------------- 2. Critical Task Boost ---------------- */
static u32 ctb_enable;
static u32 ctb_expire_pct = 80;
static char ctb_names[2][TASK_COMM_LEN] = { "UnityMain", "UnityGfxDevice" };
static DEFINE_RAW_SPINLOCK(ctb_lock);
static u64 ctb_frame_start_ns;
static u64 ctb_period_ns = 8333333ULL;

/* ---------------- 3. Hybrid Frame Sync (0xE1) ---------------- */
#define HYBRID_FRAME_SYNC_MAGIC		0xE1
#define HFS_RING_SIZE			16
#define HYBRID_FRAME_PRODUCE		1
#define HYBRID_SCHED_FRAME		3
#define HYBRID_FRAME_COLORX_QUEUE	8
#define HYBRID_FRAME_INSERT_QUEUE	13

struct hybrid_frame_data {
	int mode;
	int end;
	u8 payload[248];
};
static_assert(sizeof(struct hybrid_frame_data) == 256);

#define CMD_ID_FRAME_HYBRID_WR		_IOWR(HYBRID_FRAME_SYNC_MAGIC, 1, struct hybrid_frame_data)
#define CMD_ID_FRAME_HYBRID_RD		_IOWR(HYBRID_FRAME_SYNC_MAGIC, 2, struct hybrid_frame_data)
#define CMD_ID_FRAME_HYBRID_WAKE	_IOWR(HYBRID_FRAME_SYNC_MAGIC, 3, struct hybrid_frame_data)

static DEFINE_RAW_SPINLOCK(hfs_lock);
static struct hybrid_frame_data hfs_ring[HFS_RING_SIZE];
static unsigned int hfs_head, hfs_tail;
static int sysctl_epoll_notify;
static int sysctl_hybrid_frame;
static DEFINE_CTL_TABLE_POLL(hfs_poll_notify);
static struct ctl_table_header *hfs_sysctl_hdr;

/* ---------------- 4. Task Load Track (0xE1) & TT_USER (sig 45) ---------------- */
#define TLT_MAGIC		0xE1
#define TLT_MAX_TASKS		32
#define TLT_DATA_LEN		96
#define TT_USER_SIG		45
#define TT_MAX_LOOPS		30

struct tlt_info {
	int size;
	u64 data[TLT_DATA_LEN];
};
static_assert(sizeof(struct tlt_info) == 776);

#define CMD_ID_TLT_STATE_CHANGE	_IOWR(TLT_MAGIC, 1, struct tlt_info)
#define CMD_ID_TLT_ADD_TASK	_IOWR(TLT_MAGIC, 2, struct tlt_info)
#define CMD_ID_TLT_REMOVE_TASK	_IOWR(TLT_MAGIC, 3, struct tlt_info)
#define CMD_ID_TLT_READ_LOAD	_IOWR(TLT_MAGIC, 4, struct tlt_info)

struct tlt_slot {
	pid_t tid;
	u64 start_time;
	u64 demand_ns;
	u64 run_start_ns;
};

static DEFINE_RAW_SPINLOCK(tlt_lock);
static bool tlt_enabled;
static struct tlt_slot tlt_slots[TLT_MAX_TASKS];

static DEFINE_RAW_SPINLOCK(tt_lock);
static DEFINE_MUTEX(tt_ctl_lock);
static struct pid *tt_target_pid_ref;
static u64 tt_target_start;
static pid_t tt_target_pid = -1;
static unsigned int tt_loops;
static bool tt_cancel;
static struct hrtimer tt_timer;
static struct irq_work tt_irq_work;
static struct work_struct tt_sig_work;

static void tt_sig_work_fn(struct work_struct *work)
{
	struct pid *id = NULL;
	struct task_struct *t = NULL;
	struct kernel_siginfo info;
	u64 start = 0;
	unsigned long flags;
	bool cancel;

	raw_spin_lock_irqsave(&tt_lock, flags);
	if (tt_target_pid_ref) {
		id = get_pid(tt_target_pid_ref);
		start = tt_target_start;
	}
	cancel = tt_cancel;
	raw_spin_unlock_irqrestore(&tt_lock, flags);
	if (!id)
		return;

	rcu_read_lock();
	t = pid_task(id, PIDTYPE_PID);
	if (t && t->start_time == start && !(READ_ONCE(t->flags) & PF_EXITING))
		get_task_struct(t);
	else
		t = NULL;
	rcu_read_unlock();

	if (t) {
		clear_siginfo(&info);
		info.si_signo = TT_USER_SIG;
		info.si_code = SI_QUEUE;
		info.si_int = (cancel ? 0x80 : 0) | 1;
		send_sig_info(TT_USER_SIG, &info, t);
		put_task_struct(t);
	}
	put_pid(id);
}

static void tt_irq_fn(struct irq_work *work)
{
	schedule_work(&tt_sig_work);
}

static enum hrtimer_restart tt_timer_fn(struct hrtimer *timer)
{
	unsigned long flags;
	enum hrtimer_restart res = HRTIMER_NORESTART;

	raw_spin_lock_irqsave(&tt_lock, flags);
	if (tt_target_pid_ref && tt_loops < TT_MAX_LOOPS) {
		tt_loops++;
		irq_work_queue(&tt_irq_work);
		if (tt_loops < TT_MAX_LOOPS) {
			hrtimer_forward_now(timer, ns_to_ktime(5ULL * NSEC_PER_MSEC));
			res = HRTIMER_RESTART;
		}
	}
	raw_spin_unlock_irqrestore(&tt_lock, flags);
	return res;
}

static void game_on_sched_switch(void *unused, bool preempt, struct task_struct *prev,
				 struct task_struct *next, unsigned int prev_state)
{
	u64 now = 0;
	unsigned long flags;
	int i;

	if (READ_ONCE(tlt_enabled)) {
		now = ktime_get_mono_fast_ns();
		raw_spin_lock_irqsave(&tlt_lock, flags);
		for (i = 0; i < TLT_MAX_TASKS; i++) {
			if (!tlt_slots[i].tid)
				continue;
			if (tlt_slots[i].tid == prev->pid &&
			    tlt_slots[i].start_time == prev->start_time &&
			    tlt_slots[i].run_start_ns) {
				u64 delta = now > tlt_slots[i].run_start_ns ?
					    now - tlt_slots[i].run_start_ns : 0;
				unsigned int cpu = task_cpu(prev);
				unsigned long cap = arch_scale_cpu_capacity(cpu);
				unsigned long freq_cap = arch_scale_freq_capacity(cpu);

				delta = mul_u64_u32_shr(delta,
							(u32)((cap * freq_cap) >> SCHED_CAPACITY_SHIFT),
							SCHED_CAPACITY_SHIFT);
				tlt_slots[i].demand_ns += delta;
				tlt_slots[i].run_start_ns = 0;
			}
			if (tlt_slots[i].tid == next->pid &&
			    tlt_slots[i].start_time == next->start_time)
				tlt_slots[i].run_start_ns = now;
		}
		raw_spin_unlock_irqrestore(&tlt_lock, flags);
	}

	if (READ_ONCE(ctb_enable) && READ_ONCE(gcl_game_tgid) &&
	    next->tgid == READ_ONCE(gcl_game_tgid)) {
		u64 start, period, thresh, deadline = 0;

		if (!now)
			now = ktime_get_mono_fast_ns();
		raw_spin_lock_irqsave(&ctb_lock, flags);
		start = ctb_frame_start_ns;
		period = ctb_period_ns;
		if (start && period &&
		    (!strncmp(next->comm, ctb_names[0], TASK_COMM_LEN) ||
		     !strncmp(next->comm, ctb_names[1], TASK_COMM_LEN))) {
			thresh = mult_frac(period, clamp(ctb_expire_pct, 10U, 100U), 100);
			if (now > start + thresh && now < start + 2 * period)
				deadline = start + 2 * period;
		}
		raw_spin_unlock_irqrestore(&ctb_lock, flags);
		if (deadline && marble_sa_normal(next) && READ_ONCE(marble_sa.enabled)) {
			/* Never call marble_sa_game_hint() under rq->__lock (ABBA deadlock). */
			u64 until = (min_t(u64, deadline, now + 50ULL * NSEC_PER_MSEC) & ~1ULL) | 1ULL;

			if (xchg(&marble_sa_wts(next)->sa_game_until, until) != until)
				marble_walt_sa_refresh_deferred(next);
		}
	}
}

static void gcl_sample_cpufreq(u32 *cur_f, u32 *max_f)
{
	int cpu;

	for_each_possible_cpu(cpu) {
		struct cpufreq_policy *policy;
		unsigned int cur, max, member;

		if (max_f[cpu])
			continue;
		policy = cpufreq_cpu_get(cpu);
		if (!policy)
			continue;
		cur = READ_ONCE(policy->cur);
		max = READ_ONCE(policy->cpuinfo.max_freq);
		/* Seed offline siblings too. The per-CPU event only
		 * carries kHz, not the hardware normalization limit.
		 */
		for_each_cpu(member, policy->related_cpus) {
			if (cur_f)
				cur_f[member] = cur;
			max_f[member] = max;
		}
		cpufreq_cpu_put(policy);
	}
}

void game_cpu_load_on_bind(pid_t game_tgid)
{
	u32 cur_f[NR_CPUS] = {}, max_f[NR_CPUS] = {};
	unsigned long flags;
	int cpu;

	/* game_lock serializes binds and frames. Arm idle exit before sampling
	 * the initial state, or a CPU waking during registration stays idle in
	 * the load history until its next idle cycle.
	 */
	raw_spin_lock_irqsave(&gcl_lock, flags);
	gcl_bind_gen++;
	WRITE_ONCE(gcl_game_tgid, game_tgid);
	raw_spin_unlock_irqrestore(&gcl_lock, flags);
	gcl_sync_hooks();

	/* Do not nest cpufreq_driver_lock under gcl_lock. */
	if (game_tgid)
		gcl_sample_cpufreq(cur_f, max_f);

	raw_spin_lock_irqsave(&gcl_lock, flags);
	gcl_snap_ts = ktime_get_mono_fast_ns();
	gcl_interval_us = 0;
	for_each_possible_cpu(cpu) {
		if (cpu >= NR_CPUS)
			continue;
		gcl_cpus[cpu].last_ts = gcl_snap_ts;
		gcl_cpus[cpu].busy_ns = 0;
		gcl_cpus[cpu].util_ns = 0;
		gcl_cpus[cpu].idle = !cpu_online(cpu) || available_idle_cpu(cpu);
		gcl_busy_pct[cpu] = 0;
		gcl_util_pct[cpu] = 0;
		/* A transition during this bind supersedes the unlocked seed. */
		if (!game_tgid || gcl_cpus[cpu].freq_gen != gcl_bind_gen)
			gcl_cpus[cpu].cur_freq = cur_f[cpu];
		/* Keep known hardware max if a single-CPU cluster is offline at bind. */
		if (max_f[cpu])
			gcl_cpus[cpu].max_freq = max_f[cpu];
	}
	raw_spin_unlock_irqrestore(&gcl_lock, flags);
}

void game_cpu_load_on_frame(u64 period_ns)
{
	unsigned long flags;

	gcl_snapshot();
	raw_spin_lock_irqsave(&ctb_lock, flags);
	ctb_frame_start_ns = ktime_get_mono_fast_ns();
	if (period_ns)
		ctb_period_ns = period_ns;
	raw_spin_unlock_irqrestore(&ctb_lock, flags);
}

/* ---------------- Procfs & IOCTL Handlers ---------------- */
enum gcl_node {
	GCL_CPU_LOAD, GCL_GAMT, GCL_CT_ENABLE, GCL_CT_EXPIRE, GCL_CT_NAME, GCL_TT_USER,
};

static int gcl_show(struct seq_file *m, void *unused)
{
	enum gcl_node node = (unsigned long)m->private;
	unsigned long flags;
	int cpu;

	if (!game_opt_privileged())
		return -EPERM;
	switch (node) {
	case GCL_CPU_LOAD:
		raw_spin_lock_irqsave(&gcl_lock, flags);
		for_each_present_cpu(cpu)
			seq_printf(m, "CPU:%d busy_pct:%u util_pct:%u\n",
				   cpu, gcl_busy_pct[cpu], gcl_util_pct[cpu]);
		seq_printf(m, "interval:%llu\n", gcl_interval_us);
		raw_spin_unlock_irqrestore(&gcl_lock, flags);
		break;
	case GCL_GAMT:
		raw_spin_lock_irqsave(&gcl_lock, flags);
		seq_printf(m, "%s\n", gamt_buf);
		raw_spin_unlock_irqrestore(&gcl_lock, flags);
		break;
	case GCL_CT_ENABLE:
		seq_printf(m, "%u\n", READ_ONCE(ctb_enable));
		break;
	case GCL_CT_EXPIRE:
		seq_printf(m, "%u\n", READ_ONCE(ctb_expire_pct));
		break;
	case GCL_CT_NAME:
		raw_spin_lock_irqsave(&ctb_lock, flags);
		seq_printf(m, "%s %s\n", ctb_names[0], ctb_names[1]);
		raw_spin_unlock_irqrestore(&ctb_lock, flags);
		break;
	case GCL_TT_USER:
		raw_spin_lock_irqsave(&tt_lock, flags);
		seq_printf(m, "pid=%d loops=%u\n", tt_target_pid, tt_loops);
		raw_spin_unlock_irqrestore(&tt_lock, flags);
		break;
	}
	return 0;
}

static int gcl_open(struct inode *inode, struct file *file)
{
	return single_open(file, gcl_show, pde_data(inode));
}

static ssize_t gcl_write(struct file *file, const char __user *buf, size_t count, loff_t *pos)
{
	enum gcl_node node = (unsigned long)pde_data(file_inode(file));
	char text[128];
	unsigned long flags;
	u32 val;

	if (!game_opt_privileged() || node == GCL_CPU_LOAD)
		return -EPERM;
	if (node == GCL_GAMT) {
		size_t n = min_t(size_t, count, sizeof(gamt_buf) - 1);
		char *tmp = kmalloc(n + 1, GFP_KERNEL);

		if (!tmp)
			return -ENOMEM;
		if (copy_from_user(tmp, buf, n)) {
			kfree(tmp);
			return -EFAULT;
		}
		tmp[n] = '\0';
		raw_spin_lock_irqsave(&gcl_lock, flags);
		strscpy(gamt_buf, tmp, sizeof(gamt_buf));
		raw_spin_unlock_irqrestore(&gcl_lock, flags);
		kfree(tmp);
		return count;
	}
	if (!count || count >= sizeof(text))
		return -EINVAL;
	if (copy_from_user(text, buf, count))
		return -EFAULT;
	if (memchr(text, '\0', count))
		return -EINVAL;
	text[count] = '\0';

	if (node == GCL_CT_ENABLE) {
		if (kstrtou32(strim(text), 10, &val) || val > 1)
			return -EINVAL;
		WRITE_ONCE(ctb_enable, val);
		gcl_sync_hooks();
	} else if (node == GCL_CT_EXPIRE) {
		if (kstrtou32(strim(text), 10, &val) || val < 10 || val > 100)
			return -EINVAL;
		WRITE_ONCE(ctb_expire_pct, val);
	} else if (node == GCL_CT_NAME) {
		char n0[TASK_COMM_LEN] = {}, n1[TASK_COMM_LEN] = {};
		int matched = sscanf(strim(text), "%15s %15s", n0, n1);

		if (matched < 1)
			return -EINVAL;
		raw_spin_lock_irqsave(&ctb_lock, flags);
		strscpy(ctb_names[0], n0, TASK_COMM_LEN);
		if (matched >= 2)
			strscpy(ctb_names[1], n1, TASK_COMM_LEN);
		raw_spin_unlock_irqrestore(&ctb_lock, flags);
	} else if (node == GCL_TT_USER) {
		int pid, kind, set;
		struct pid *next_id = NULL, *old_id;
		u64 start_time = 0;

		if (sscanf(strim(text), "%d %d %d", &pid, &kind, &set) != 3)
			return -EINVAL;
		if (pid > 0 && set) {
			struct task_struct *t;

			next_id = find_get_pid(pid);
			if (!next_id)
				return -ESRCH;
			rcu_read_lock();
			t = pid_task(next_id, PIDTYPE_PID);
			if (t && !(READ_ONCE(t->flags) & PF_EXITING))
				start_time = t->start_time;
			else
				t = NULL;
			rcu_read_unlock();
			if (!t) {
				put_pid(next_id);
				return -ESRCH;
			}
		}
		/* Drain callbacks for the old PID before publishing the new one. */
		mutex_lock(&tt_ctl_lock);
		hrtimer_cancel(&tt_timer);
		irq_work_sync(&tt_irq_work);
		cancel_work_sync(&tt_sig_work);
		raw_spin_lock_irqsave(&tt_lock, flags);
		old_id = tt_target_pid_ref;
		tt_target_pid_ref = next_id;
		tt_target_start = start_time;
		tt_target_pid = next_id ? pid : -1;
		tt_loops = 0;
		tt_cancel = !set;
		if (next_id)
			hrtimer_start(&tt_timer, ns_to_ktime(5ULL * NSEC_PER_MSEC), HRTIMER_MODE_REL);
		raw_spin_unlock_irqrestore(&tt_lock, flags);
		mutex_unlock(&tt_ctl_lock);
		put_pid(old_id);
	}
	return count;
}

static const struct proc_ops gcl_ops = {
	.proc_open = gcl_open,
	.proc_read = seq_read,
	.proc_write = gcl_write,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

/* HFS ioctl: copy_from_user / copy_to_user strictly OUTSIDE spinlock! */
static long hfs_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct hybrid_frame_data tmp;
	unsigned long flags;
	bool has_data = false;

	if (!game_opt_privileged())
		return -EPERM;
	if (cmd == CMD_ID_FRAME_HYBRID_WR) {
		if (copy_from_user(&tmp, (void __user *)arg, sizeof(tmp)))
			return -EFAULT;
		raw_spin_lock_irqsave(&hfs_lock, flags);
		hfs_ring[hfs_head % HFS_RING_SIZE] = tmp;
		hfs_head++;
		if (hfs_head - hfs_tail > HFS_RING_SIZE)
			hfs_tail = hfs_head - HFS_RING_SIZE;
		sysctl_epoll_notify++;
		sysctl_hybrid_frame++;
		raw_spin_unlock_irqrestore(&hfs_lock, flags);
		proc_sys_poll_notify(&hfs_poll_notify);
		if (tmp.mode == HYBRID_FRAME_PRODUCE ||
		    tmp.mode == HYBRID_SCHED_FRAME ||
		    tmp.mode == HYBRID_FRAME_COLORX_QUEUE ||
		    tmp.mode == HYBRID_FRAME_INSERT_QUEUE)
			game_opt_on_external_frame(ktime_get_ns(), tmp.end, false);
		return 0;
	}
	if (cmd == CMD_ID_FRAME_HYBRID_RD) {
		raw_spin_lock_irqsave(&hfs_lock, flags);
		if (hfs_head != hfs_tail) {
			tmp = hfs_ring[hfs_tail % HFS_RING_SIZE];
			hfs_tail++;
			tmp.end = (hfs_head == hfs_tail);
			has_data = true;
		}
		raw_spin_unlock_irqrestore(&hfs_lock, flags);
		if (!has_data)
			return -EAGAIN;
		return copy_to_user((void __user *)arg, &tmp, sizeof(tmp)) ? -EFAULT : 0;
	}
	if (cmd == CMD_ID_FRAME_HYBRID_WAKE) {
		raw_spin_lock_irqsave(&hfs_lock, flags);
		sysctl_epoll_notify++;
		sysctl_hybrid_frame++;
		raw_spin_unlock_irqrestore(&hfs_lock, flags);
		proc_sys_poll_notify(&hfs_poll_notify);
		return 0;
	}
	return -ENOTTY;
}

#ifdef CONFIG_COMPAT
static long hfs_compat_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	return hfs_ioctl(file, cmd, (unsigned long)compat_ptr(arg));
}
#endif

static const struct proc_ops hfs_ops = {
	.proc_ioctl = hfs_ioctl,
#ifdef CONFIG_COMPAT
	.proc_compat_ioctl = hfs_compat_ioctl,
#endif
	.proc_lseek = default_llseek,
};

static long tlt_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct tlt_info info;
	unsigned long flags;
	int i, j, cnt;

	if (!game_opt_privileged())
		return -EPERM;
	if (cmd != CMD_ID_TLT_STATE_CHANGE && cmd != CMD_ID_TLT_ADD_TASK &&
	    cmd != CMD_ID_TLT_REMOVE_TASK && cmd != CMD_ID_TLT_READ_LOAD)
		return -ENOTTY;
	if (copy_from_user(&info, (void __user *)arg, sizeof(info)))
		return -EFAULT;
	if (info.size < 0 || info.size > TLT_DATA_LEN)
		return -EINVAL;

	raw_spin_lock_irqsave(&tlt_lock, flags);
	if (cmd == CMD_ID_TLT_STATE_CHANGE) {
		WRITE_ONCE(tlt_enabled, info.size && info.data[0]);
		if (!tlt_enabled)
			memset(tlt_slots, 0, sizeof(tlt_slots));
	} else if (cmd == CMD_ID_TLT_ADD_TASK) {
		rcu_read_lock();
		for (i = 0; i < info.size; i++) {
			pid_t req_tid = (pid_t)info.data[i], tid;
			struct task_struct *t;
			u64 start_time;

			if (req_tid <= 0)
				continue;
			t = find_task_by_vpid(req_tid);
			if (!t || (READ_ONCE(t->flags) & PF_EXITING))
				continue;
			tid = task_pid_nr(t);
			start_time = t->start_time;

			for (j = 0; j < TLT_MAX_TASKS; j++) {
				if (tlt_slots[j].tid == tid) {
					if (tlt_slots[j].start_time != start_time) {
						tlt_slots[j].start_time = start_time;
						tlt_slots[j].demand_ns = 0;
						tlt_slots[j].run_start_ns = 0;
					}
					break;
				}
			}
			if (j < TLT_MAX_TASKS)
				continue;

			for (j = 0; j < TLT_MAX_TASKS; j++) {
				if (!tlt_slots[j].tid)
					break;
			}
			if (j == TLT_MAX_TASKS) {
				int free_idx = -1, k;

				for (k = 0; k < TLT_MAX_TASKS; k++) {
					struct task_struct *st =
						pid_task(find_pid_ns(tlt_slots[k].tid, &init_pid_ns),
							 PIDTYPE_PID);

					if (!st || st->start_time != tlt_slots[k].start_time ||
					    (READ_ONCE(st->flags) & PF_EXITING)) {
						memset(&tlt_slots[k], 0, sizeof(tlt_slots[k]));
						if (free_idx < 0)
							free_idx = k;
					}
				}
				if (free_idx >= 0)
					j = free_idx;
			}
			if (j < TLT_MAX_TASKS) {
				tlt_slots[j].tid = tid;
				tlt_slots[j].start_time = start_time;
				tlt_slots[j].demand_ns = 0;
				tlt_slots[j].run_start_ns = 0;
			}
		}
		rcu_read_unlock();
	} else if (cmd == CMD_ID_TLT_REMOVE_TASK) {
		rcu_read_lock();
		for (i = 0; i < info.size; i++) {
			pid_t req_tid = (pid_t)info.data[i], tid;
			struct task_struct *t;

			if (req_tid <= 0)
				continue;
			t = find_task_by_vpid(req_tid);
			tid = t ? task_pid_nr(t) : req_tid;
			for (j = 0; j < TLT_MAX_TASKS; j++)
				if (tlt_slots[j].tid == tid)
					memset(&tlt_slots[j], 0, sizeof(tlt_slots[j]));
		}
		rcu_read_unlock();
	} else if (cmd == CMD_ID_TLT_READ_LOAD) {
		cnt = 0;
		for (j = 0; j < TLT_MAX_TASKS && cnt + 1 < TLT_DATA_LEN; j++) {
			if (!tlt_slots[j].tid)
				continue;
			info.data[cnt++] = tlt_slots[j].tid;
			info.data[cnt++] = div64_u64(tlt_slots[j].demand_ns, NSEC_PER_USEC);
			tlt_slots[j].demand_ns = 0;
		}
		info.size = cnt;
	}
	raw_spin_unlock_irqrestore(&tlt_lock, flags);

	if (cmd == CMD_ID_TLT_STATE_CHANGE)
		return gcl_sync_hooks();

	if (cmd == CMD_ID_TLT_READ_LOAD &&
	    copy_to_user((void __user *)arg, &info, sizeof(info)))
		return -EFAULT;
	return 0;
}

#ifdef CONFIG_COMPAT
static long tlt_compat_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	return tlt_ioctl(file, cmd, (unsigned long)compat_ptr(arg));
}
#endif

static const struct proc_ops tlt_ops = {
	.proc_ioctl = tlt_ioctl,
#ifdef CONFIG_COMPAT
	.proc_compat_ioctl = tlt_compat_ioctl,
#endif
	.proc_lseek = default_llseek,
};

static struct ctl_table game_fs_ctl_table[] = {
	{
		.procname = "epoll_notify",
		.data = &sysctl_epoll_notify,
		.maxlen = sizeof(int),
		.mode = 0664,
		.proc_handler = proc_dointvec,
		.poll = &hfs_poll_notify,
	},
	{
		.procname = "hybrid_frame",
		.data = &sysctl_hybrid_frame,
		.maxlen = sizeof(int),
		.mode = 0664,
		.proc_handler = proc_dointvec,
		.poll = &hfs_poll_notify,
	},
	{}
};

static struct proc_dir_entry *gcl_e, *gamt_e, *chb_dir, *hfs_e, *tlt_e, *tt_e;
static struct proc_dir_entry *tb_ct_en_e, *tb_ct_exp_e, *tb_ct_name_e;

static int gcl_sync_hooks(void)
{
	bool need_load, need_sched, need_sync = false;
	int ret = 0;

	mutex_lock(&gcl_hook_lock);
	need_load = !gcl_exiting && READ_ONCE(gcl_game_tgid) != 0;
	need_sched = !gcl_exiting &&
		     (READ_ONCE(tlt_enabled) ||
		      (READ_ONCE(ctb_enable) && READ_ONCE(gcl_game_tgid) != 0));

	if (need_load && !gcl_load_hooks_on) {
		ret = register_trace_android_vh_cpu_idle_enter(gcl_idle_enter, NULL);
		if (ret)
			goto out;
		ret = register_trace_android_vh_cpu_idle_exit(gcl_idle_exit, NULL);
		if (ret) {
			unregister_trace_android_vh_cpu_idle_enter(gcl_idle_enter, NULL);
			tracepoint_synchronize_unregister();
			goto out;
		}
		ret = gcl_freq_tp ? tracepoint_probe_register(gcl_freq_tp, gcl_frequency, NULL) :
			-ENOENT;
		if (ret) {
			unregister_trace_android_vh_cpu_idle_exit(gcl_idle_exit, NULL);
			unregister_trace_android_vh_cpu_idle_enter(gcl_idle_enter, NULL);
			tracepoint_synchronize_unregister();
			goto out;
		}
		gcl_load_hooks_on = true;
	} else if (!need_load && gcl_load_hooks_on) {
		gcl_load_hooks_on = false;
		tracepoint_probe_unregister(gcl_freq_tp, gcl_frequency, NULL);
		unregister_trace_android_vh_cpu_idle_exit(gcl_idle_exit, NULL);
		unregister_trace_android_vh_cpu_idle_enter(gcl_idle_enter, NULL);
		need_sync = true;
	}

	if (need_sched && !gcl_sched_hook_on) {
		ret = register_trace_sched_switch(game_on_sched_switch, NULL);
		if (ret)
			goto out_sync;
		gcl_sched_hook_on = true;
	} else if (!need_sched && gcl_sched_hook_on) {
		gcl_sched_hook_on = false;
		unregister_trace_sched_switch(game_on_sched_switch, NULL);
		need_sync = true;
	}

out_sync:
	if (need_sync)
		tracepoint_synchronize_unregister();
out:
	mutex_unlock(&gcl_hook_lock);
	return ret;
}

int game_cpu_load_init(struct proc_dir_entry *root,
		       struct proc_dir_entry *task_boost)
{
	struct proc_dir_entry *e;
	int ret = -ENOMEM;

	for_each_kernel_tracepoint(gcl_find_freq_tp, NULL);
	{
		u32 max_f[NR_CPUS] = {};
		unsigned long flags;
		int cpu;

		gcl_sample_cpufreq(NULL, max_f);
		raw_spin_lock_irqsave(&gcl_lock, flags);
		for_each_possible_cpu(cpu) {
			if (cpu < NR_CPUS && max_f[cpu])
				gcl_cpus[cpu].max_freq = max_f[cpu];
		}
		raw_spin_unlock_irqrestore(&gcl_lock, flags);
	}
	INIT_WORK(&tt_sig_work, tt_sig_work_fn);
	init_irq_work(&tt_irq_work, tt_irq_fn);
	hrtimer_init(&tt_timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
	tt_timer.function = tt_timer_fn;

	gcl_e = proc_create_data("cpu_load", 0440, root, &gcl_ops, (void *)GCL_CPU_LOAD);
	if (!gcl_e)
		return -ENOMEM;
	proc_set_user(gcl_e, GLOBAL_ROOT_UID, KGIDT_INIT(1000));

	gamt_e = proc_create_data("gamt", 0660, root, &gcl_ops, (void *)GCL_GAMT);
	if (!gamt_e)
		goto err;
	proc_set_user(gamt_e, GLOBAL_ROOT_UID, KGIDT_INIT(1000));

	/* ColorOS 17 canonical critical-task boost nodes under /proc/game_opt/task_boost/. */
	if (task_boost) {
		tb_ct_en_e = proc_create_data("ct_enable", 0660, task_boost,
					      &gcl_ops, (void *)GCL_CT_ENABLE);
		if (!tb_ct_en_e)
			goto err;
		proc_set_user(tb_ct_en_e, GLOBAL_ROOT_UID, KGIDT_INIT(1000));

		tb_ct_exp_e = proc_create_data("expire_time_percentage", 0660,
					       task_boost, &gcl_ops,
					       (void *)GCL_CT_EXPIRE);
		if (!tb_ct_exp_e)
			goto err;
		proc_set_user(tb_ct_exp_e, GLOBAL_ROOT_UID, KGIDT_INIT(1000));

		tb_ct_name_e = proc_create_data("critical_task_name", 0660,
						task_boost, &gcl_ops,
						(void *)GCL_CT_NAME);
		if (!tb_ct_name_e)
			goto err;
		proc_set_user(tb_ct_name_e, GLOBAL_ROOT_UID, KGIDT_INIT(1000));
	}

	/* Retain legacy critical_heavy_boost/ compat aliases. */
	chb_dir = proc_mkdir("critical_heavy_boost", root);
	if (!chb_dir)
		goto err;
	e = proc_create_data("ct_enable", 0660, chb_dir, &gcl_ops, (void *)GCL_CT_ENABLE);
	if (!e)
		goto err;
	proc_set_user(e, GLOBAL_ROOT_UID, KGIDT_INIT(1000));

	e = proc_create_data("expire_time_percentage", 0660, chb_dir, &gcl_ops, (void *)GCL_CT_EXPIRE);
	if (!e)
		goto err;
	proc_set_user(e, GLOBAL_ROOT_UID, KGIDT_INIT(1000));

	e = proc_create_data("critical_task_name", 0660, chb_dir, &gcl_ops, (void *)GCL_CT_NAME);
	if (!e)
		goto err;
	proc_set_user(e, GLOBAL_ROOT_UID, KGIDT_INIT(1000));

	hfs_e = proc_create("hfs_ctrl", 0660, root, &hfs_ops);
	if (!hfs_e)
		goto err;
	proc_set_user(hfs_e, GLOBAL_ROOT_UID, KGIDT_INIT(1000));

	tlt_e = proc_create("tlt_ctrl", 0660, root, &tlt_ops);
	if (!tlt_e)
		goto err;
	proc_set_user(tlt_e, GLOBAL_ROOT_UID, KGIDT_INIT(1000));

	tt_e = proc_create_data("tt_user", 0660, root, &gcl_ops, (void *)GCL_TT_USER);
	if (!tt_e)
		goto err;
	proc_set_user(tt_e, GLOBAL_ROOT_UID, KGIDT_INIT(1000));

	hfs_sysctl_hdr = register_sysctl("game_frame_sync", game_fs_ctl_table);
	if (!hfs_sysctl_hdr)
		goto err;

	mutex_lock(&gcl_hook_lock);
	gcl_exiting = false;
	mutex_unlock(&gcl_hook_lock);
	return 0;

err:
	proc_remove(tt_e);
	proc_remove(tlt_e);
	proc_remove(hfs_e);
	proc_remove(chb_dir);
	proc_remove(tb_ct_name_e);
	proc_remove(tb_ct_exp_e);
	proc_remove(tb_ct_en_e);
	proc_remove(gamt_e);
	proc_remove(gcl_e);
	/* tlt_ctrl may already have installed the sched_switch probe. */
	game_cpu_load_exit();
	return ret ? ret : -ENOMEM;
}

void game_cpu_load_exit(void)
{
	struct pid *old;
	unsigned long flags;

	if (hfs_sysctl_hdr) {
		unregister_sysctl_table(hfs_sysctl_hdr);
		hfs_sysctl_hdr = NULL;
	}
	/* Parent /proc/game_opt root is already recursively removed by oplus_bsp_game_opt_main.c */
	tt_e = tlt_e = hfs_e = chb_dir = gamt_e = gcl_e = NULL;
	tb_ct_name_e = tb_ct_exp_e = tb_ct_en_e = NULL;
	mutex_lock(&gcl_hook_lock);
	gcl_exiting = true;
	if (gcl_sched_hook_on || gcl_load_hooks_on) {
		if (gcl_sched_hook_on) {
			gcl_sched_hook_on = false;
			unregister_trace_sched_switch(game_on_sched_switch, NULL);
		}
		if (gcl_load_hooks_on) {
			gcl_load_hooks_on = false;
			tracepoint_probe_unregister(gcl_freq_tp, gcl_frequency, NULL);
			unregister_trace_android_vh_cpu_idle_exit(gcl_idle_exit, NULL);
			unregister_trace_android_vh_cpu_idle_enter(gcl_idle_enter, NULL);
		}
		tracepoint_synchronize_unregister();
	}
	mutex_unlock(&gcl_hook_lock);
	hrtimer_cancel(&tt_timer);
	irq_work_sync(&tt_irq_work);
	cancel_work_sync(&tt_sig_work);
	raw_spin_lock_irqsave(&tt_lock, flags);
	old = tt_target_pid_ref;
	tt_target_pid_ref = NULL;
	tt_target_start = 0;
	tt_target_pid = -1;
	raw_spin_unlock_irqrestore(&tt_lock, flags);
	put_pid(old);
}
