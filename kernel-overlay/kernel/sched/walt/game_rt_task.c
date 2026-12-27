// SPDX-License-Identifier: GPL-2.0-only
/*
 * Marble P1 game_opt multi-thread render discovery, heavy task load analysis,
 * and multi_task/{rt_info,rt_ctrl,task_util,task_ctrl} (0xE2 / 0xE1 IOCTLs + compat32).
 */
#include <linux/compat.h>
#include <linux/cpufreq.h>
#include <linux/marble_sa.h>
#include <linux/mutex.h>
#include <linux/math64.h>
#include <linux/pid.h>
#include <linux/proc_fs.h>
#include <linux/sched/signal.h>
#include <linux/sched/task.h>
#include <linux/sched/topology.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/sort.h>
#include <linux/spinlock.h>
#include <linux/timekeeping.h>
#include <linux/uaccess.h>
#include <trace/events/sched.h>
#include "game_opt_internal.h"

#define MAX_TRACK_TIDS		64
#define MAX_MULTI_TGIDS		10
#define MAX_TOP_TASKS		18
#define MULTI_CTRL_DATA_LEN	32

#define MULTI_TASK_INFO_MAGIC	0xE1
#define MULTI_RT_INFO_MAGIC	0xE2

struct multi_task_ctrl_info {
	s64 data[MULTI_CTRL_DATA_LEN];
	size_t size;
};

struct multi_rt_ctrl_info {
	s64 data[MULTI_CTRL_DATA_LEN];
	size_t size;
};

static_assert(sizeof(struct multi_task_ctrl_info) == 264);
static_assert(sizeof(struct multi_rt_ctrl_info) == 264);

#define CMD_ID_MULTI_TASK_ENABLE	_IOWR(MULTI_TASK_INFO_MAGIC, 0, struct multi_task_ctrl_info)
#define CMD_ID_MULTI_TASK_TGID		_IOWR(MULTI_TASK_INFO_MAGIC, 1, struct multi_task_ctrl_info)
#define CMD_ID_MULTI_RT_PIDS		_IOWR(MULTI_RT_INFO_MAGIC, 0, struct multi_rt_ctrl_info)

#ifdef CONFIG_COMPAT
struct compat_multi_ctrl_info {
	s64 data[MULTI_CTRL_DATA_LEN];
	u32 size;
} __packed;
#define CMD_ID_MULTI_TASK_ENABLE32	_IOWR(MULTI_TASK_INFO_MAGIC, 0, struct compat_multi_ctrl_info)
#define CMD_ID_MULTI_TASK_TGID32	_IOWR(MULTI_TASK_INFO_MAGIC, 1, struct compat_multi_ctrl_info)
#define CMD_ID_MULTI_RT_PIDS32		_IOWR(MULTI_RT_INFO_MAGIC, 0, struct compat_multi_ctrl_info)
#endif

struct game_thread_stat {
	pid_t tid;
	pid_t tgid;
	char comm[TASK_COMM_LEN];
	u64 wake_count;
	u64 exec_scale;
	u64 last_seen_ns;
	u64 start_time;
};

static DEFINE_MUTEX(grt_hook_lock);
static DEFINE_RAW_SPINLOCK(rt_stat_lock);
static struct game_thread_stat stats[MAX_TRACK_TIDS];
static pid_t tracked_tgids[MAX_MULTI_TGIDS];
static unsigned int tracked_tgid_nr;
static pid_t primary_tgid;
static u32 multi_task_enabled;
static u32 rt_num_cfg = 2;
static struct pid *boosted_pids[8];
static unsigned int boosted_nr;
static bool hooks_registered;
static bool grt_exiting;

static struct proc_dir_entry *multi_dir, *rt_num_e, *heavy_e;

static bool is_tracked_tgid_locked(pid_t tgid)
{
	unsigned int i;

	if (!tgid)
		return false;
	if (tgid == primary_tgid)
		return true;
	if (!READ_ONCE(multi_task_enabled) && !tracked_tgid_nr)
		return false;
	for (i = 0; i < tracked_tgid_nr; i++)
		if (tracked_tgids[i] == tgid)
			return true;
	return false;
}

static struct game_thread_stat *find_or_alloc_stat_locked(struct task_struct *p, u64 now)
{
	int i, free_idx = -1, oldest_idx = 0;
	u64 oldest_ts = U64_MAX;

	for (i = 0; i < MAX_TRACK_TIDS; i++) {
		if (stats[i].tid == p->pid && stats[i].tgid == p->tgid) {
			if (stats[i].start_time != p->start_time) {
				free_idx = i;
				break;
			}
			stats[i].last_seen_ns = now;
			return &stats[i];
		}
		if (!stats[i].tid && free_idx < 0)
			free_idx = i;
		if (stats[i].last_seen_ns < oldest_ts) {
			oldest_ts = stats[i].last_seen_ns;
			oldest_idx = i;
		}
	}
	i = free_idx >= 0 ? free_idx : oldest_idx;
	memset(&stats[i], 0, sizeof(stats[i]));
	stats[i].tid = p->pid;
	stats[i].tgid = p->tgid;
	stats[i].start_time = p->start_time;
	data_race(memcpy(stats[i].comm, p->comm, TASK_COMM_LEN));
	stats[i].comm[TASK_COMM_LEN - 1] = '\0';
	stats[i].last_seen_ns = now;
	return &stats[i];
}

static void game_on_sched_waking(void *unused, struct task_struct *p)
{
	struct game_thread_stat *st;
	unsigned long flags;
	pid_t ptgid;

	if (!p || (!READ_ONCE(primary_tgid) && !READ_ONCE(tracked_tgid_nr)))
		return;
	ptgid = p->tgid;
	if (ptgid != READ_ONCE(primary_tgid) && !READ_ONCE(tracked_tgid_nr))
		return;

	raw_spin_lock_irqsave(&rt_stat_lock, flags);
	if (is_tracked_tgid_locked(ptgid) && current->tgid == ptgid && current != p) {
		st = find_or_alloc_stat_locked(p, ktime_get_mono_fast_ns());
		if (st)
			st->wake_count++;
	}
	raw_spin_unlock_irqrestore(&rt_stat_lock, flags);
}

static void game_on_stat_runtime(void *unused, struct task_struct *tsk, u64 runtime, u64 vruntime)
{
	struct game_thread_stat *st;
	unsigned long flags;
	unsigned int cpu;
	unsigned long cap, freq_cap;
	u64 scaled;

	if (!tsk || !runtime)
		return;
	if (tsk->tgid != READ_ONCE(primary_tgid) && !READ_ONCE(tracked_tgid_nr))
		return;

	cpu = task_cpu(tsk);
	cap = arch_scale_cpu_capacity(cpu);
	freq_cap = arch_scale_freq_capacity(cpu);
	scaled = mul_u64_u32_shr(runtime,
				 (u32)((cap * freq_cap) >> SCHED_CAPACITY_SHIFT),
				 SCHED_CAPACITY_SHIFT);

	raw_spin_lock_irqsave(&rt_stat_lock, flags);
	if (is_tracked_tgid_locked(tsk->tgid)) {
		st = find_or_alloc_stat_locked(tsk, ktime_get_mono_fast_ns());
		if (st)
			st->exec_scale += scaled;
	}
	raw_spin_unlock_irqrestore(&rt_stat_lock, flags);
}

static int grt_sync_hooks(void)
{
	bool need;
	int ret = 0;

	mutex_lock(&grt_hook_lock);
	need = !grt_exiting &&
	       (READ_ONCE(primary_tgid) != 0 || READ_ONCE(tracked_tgid_nr) != 0);
	if (need && !hooks_registered) {
		ret = register_trace_sched_waking(game_on_sched_waking, NULL);
		if (ret)
			goto out;
		ret = register_trace_sched_stat_runtime(game_on_stat_runtime, NULL);
		if (ret) {
			unregister_trace_sched_waking(game_on_sched_waking, NULL);
			tracepoint_synchronize_unregister();
			goto out;
		}
		hooks_registered = true;
	} else if (!need && hooks_registered) {
		hooks_registered = false;
		unregister_trace_sched_stat_runtime(game_on_stat_runtime, NULL);
		unregister_trace_sched_waking(game_on_sched_waking, NULL);
		tracepoint_synchronize_unregister();
	}
out:
	mutex_unlock(&grt_hook_lock);
	return ret;
}

static int cmp_by_exec(const void *a, const void *b)
{
	const struct game_thread_stat *x = a, *y = b;

	if (x->exec_scale == y->exec_scale)
		return 0;
	return x->exec_scale < y->exec_scale ? 1 : -1;
}

static int cmp_by_wake(const void *a, const void *b)
{
	const struct game_thread_stat *x = a, *y = b;

	if (x->wake_count == y->wake_count)
		return cmp_by_exec(a, b);
	return x->wake_count < y->wake_count ? 1 : -1;
}

static DEFINE_MUTEX(game_rt_boost_lock);
/* Only one frame can select workers at a time. Keep the 64-entry snapshot
 * off the kernel stack and out of the allocator on the frame path.
 */
static struct game_thread_stat frame_stats[MAX_TRACK_TIDS];

static void game_rt_drop_previous(struct pid **prev, unsigned int nr)
{
	unsigned int i, j;

	lockdep_assert_held(&game_rt_boost_lock);
	for (i = 0; i < nr; i++) {
		struct pid *id = prev[i];
		struct task_struct *p;

		/* Renewed threads already have the new deadline and cluster. */
		for (j = 0; j < boosted_nr; j++)
			if (boosted_pids[j] == id)
				break;
		p = j == boosted_nr ? get_pid_task(id, PIDTYPE_PID) : NULL;
		prev[i] = NULL;
		put_pid(id);
		if (p) {
			marble_sa_game_hint(p, 0, false);
			marble_sa_set_pref_cluster(p, -1);
			put_task_struct(p);
		}
	}
}

static void game_rt_task_clear_hints_locked(void)
{
	unsigned int nr = boosted_nr;

	boosted_nr = 0;
	game_rt_drop_previous(boosted_pids, nr);
}

void game_rt_task_clear_hints(void)
{
	mutex_lock(&game_rt_boost_lock);
	game_rt_task_clear_hints_locked();
	mutex_unlock(&game_rt_boost_lock);
}

void game_rt_task_on_bind(pid_t game_tgid)
{
	unsigned long flags;

	mutex_lock(&game_rt_boost_lock);
	game_rt_task_clear_hints_locked();
	raw_spin_lock_irqsave(&rt_stat_lock, flags);
	WRITE_ONCE(primary_tgid, game_tgid);
	if (!game_tgid)
		memset(stats, 0, sizeof(stats));
	raw_spin_unlock_irqrestore(&rt_stat_lock, flags);
	mutex_unlock(&game_rt_boost_lock);
	grt_sync_hooks();
}

static void game_rt_try_promote_tid(pid_t tgid, pid_t tid, u64 start_time, u64 until_ns,
				    bool rescue, int pref_cluster)
{
	unsigned int j;
	struct pid *id;
	struct task_struct *p;

	if (tid <= 0 || boosted_nr >= ARRAY_SIZE(boosted_pids))
		return;
	for (j = 0; j < boosted_nr; j++)
		if (pid_nr(boosted_pids[j]) == tid)
			return;
	rcu_read_lock();
	id = get_pid(find_pid_ns(tid, &init_pid_ns));
	rcu_read_unlock();
	p = id ? get_pid_task(id, PIDTYPE_PID) : NULL;
	if (p && p->tgid == tgid && p->start_time == start_time &&
	    marble_sa_normal(p)) {
		marble_sa_game_hint(p, until_ns, rescue);
		if (pref_cluster >= 1)
			marble_sa_set_pref_cluster(p, pref_cluster);
		/* Expiry may run after the numeric TID has been reused. */
		boosted_pids[boosted_nr++] = id;
	} else {
		put_pid(id);
	}
	if (p)
		put_task_struct(p);
}

void game_rt_task_on_frame(struct task_struct *render, u64 until_ns, bool rescue)
{
	struct game_thread_stat *snap = frame_stats;
	struct pid *prev[ARRAY_SIZE(boosted_pids)], *id;
	unsigned long flags;
	unsigned int k, rem, heavy_target, i, n = 0, prev_nr;
	pid_t tgid;

	k = clamp_t(unsigned int, READ_ONCE(rt_num_cfg), 1U, ARRAY_SIZE(boosted_pids));
	mutex_lock(&game_rt_boost_lock);
	tgid = READ_ONCE(primary_tgid);
	prev_nr = boosted_nr;
	memcpy(prev, boosted_pids, prev_nr * sizeof(*prev));
	boosted_nr = 0;
	if (!tgid || render->tgid != tgid)
		goto out;
	/* The caller already resolved and pinned this exact render task. */
	id = get_task_pid(render, PIDTYPE_PID);
	if (!id)
		goto out;
	boosted_pids[boosted_nr++] = id;
	marble_sa_game_hint(render, until_ns, rescue);
	marble_sa_set_pref_cluster(render, rescue ? 2 : 1);
	if (k == 1)
		goto out;

	raw_spin_lock_irqsave(&rt_stat_lock, flags);
	for (i = 0; i < MAX_TRACK_TIDS; i++) {
		if (stats[i].tid && stats[i].tgid == tgid &&
		    (stats[i].exec_scale || stats[i].wake_count))
			snap[n++] = stats[i];
	}
	raw_spin_unlock_irqrestore(&rt_stat_lock, flags);

	/* Marble defaults to two slots. A unique heaviest non-render worker
	 * needs only a linear scan. Keep the existing sort for ties and exits.
	 */
	if (k == 2) {
		const struct game_thread_stat *best = NULL;
		bool tied = false;

		for (i = 0; i < n; i++) {
			if (snap[i].tid == render->pid)
				continue;
			if (!best || snap[i].exec_scale > best->exec_scale) {
				best = &snap[i];
				tied = false;
			} else if (snap[i].exec_scale == best->exec_scale) {
				tied = true;
			}
		}
		if (!best)
			goto out;
		if (!tied) {
			game_rt_try_promote_tid(tgid, best->tid, best->start_time,
						until_ns, rescue, 1);
			if (boosted_nr == k)
				goto out;
		}
	}

	if (n) {
		/*
		 * 2. Split remaining slots after RenderThread so default rt_num=2
		 * always promotes the heaviest exec_scale RHI/render worker into slot 2.
		 */
		sort(snap, n, sizeof(snap[0]), cmp_by_exec, NULL);
		rem = k - boosted_nr;
		heavy_target = boosted_nr + (rem + 1U) / 2U;
		for (i = 0; i < n && boosted_nr < heavy_target; i++)
			game_rt_try_promote_tid(tgid, snap[i].tid, snap[i].start_time,
						until_ns, rescue, 1);

		/* 3. Top intra-process wake_count critical pipeline threads -> Gold cluster (1). */
		if (boosted_nr < k) {
			sort(snap, n, sizeof(snap[0]), cmp_by_wake, NULL);
			for (i = 0; i < n && boosted_nr < k; i++)
				game_rt_try_promote_tid(tgid, snap[i].tid, snap[i].start_time,
							until_ns, rescue, 1);
		}
	}
out:
	game_rt_drop_previous(prev, prev_nr);
	mutex_unlock(&game_rt_boost_lock);
}

enum grt_node {
	GRT_RT_NUM,
	GRT_HEAVY,
	GRT_MULTI_RT,
	GRT_MULTI_UTIL,
	GRT_MULTI_UTIL_EN,
	GRT_MULTI_HEAVY,
};

static int grt_show(struct seq_file *m, void *unused)
{
	enum grt_node node = (unsigned long)m->private;
	struct game_thread_stat *snap;
	unsigned long flags;
	unsigned int i, n = 0, limit;

	if (!game_opt_privileged())
		return -EPERM;
	if (node == GRT_RT_NUM) {
		seq_printf(m, "%u\n", READ_ONCE(rt_num_cfg));
		return 0;
	}
	if (node == GRT_MULTI_UTIL_EN) {
		seq_printf(m, "%u\n", READ_ONCE(multi_task_enabled));
		return 0;
	}
	snap = kmalloc_array(MAX_TRACK_TIDS, sizeof(*snap), GFP_KERNEL);
	if (!snap)
		return -ENOMEM;
	raw_spin_lock_irqsave(&rt_stat_lock, flags);
	for (i = 0; i < MAX_TRACK_TIDS; i++) {
		if (!stats[i].tid)
			continue;
		if (node == GRT_HEAVY && stats[i].tgid != primary_tgid)
			continue;
		snap[n++] = stats[i];
		if (node == GRT_HEAVY || node == GRT_MULTI_UTIL)
			stats[i].exec_scale = 0;
		else if (node == GRT_MULTI_RT)
			stats[i].wake_count = 0;
	}
	raw_spin_unlock_irqrestore(&rt_stat_lock, flags);

	sort(snap, n, sizeof(snap[0]),
	     node == GRT_MULTI_RT ? cmp_by_wake : cmp_by_exec, NULL);
	limit = min_t(unsigned int, n, MAX_TOP_TASKS);
	for (i = 0; i < limit; i++) {
		if (node == GRT_MULTI_RT)
			seq_printf(m, "tgid=%-6d pid=%-6d comm=%-16s wake=%llu\n",
				   snap[i].tgid, snap[i].tid, snap[i].comm, snap[i].wake_count);
		else
			seq_printf(m, "%d %s %llu\n",
				   snap[i].tid, snap[i].comm,
				   div64_u64(snap[i].exec_scale, NSEC_PER_USEC));
	}
	kfree(snap);
	return 0;
}

static int grt_open(struct inode *inode, struct file *file)
{
	return single_open(file, grt_show, pde_data(inode));
}

static ssize_t grt_write(struct file *file, const char __user *buf, size_t count, loff_t *pos)
{
	enum grt_node node = (unsigned long)pde_data(file_inode(file));
	char text[32];
	u32 val;

	if (!game_opt_privileged() || (node != GRT_RT_NUM && node != GRT_MULTI_UTIL_EN))
		return -EPERM;
	if (!count || count >= sizeof(text))
		return -EINVAL;
	if (copy_from_user(text, buf, count))
		return -EFAULT;
	if (memchr(text, '\0', count))
		return -EINVAL;
	text[count] = '\0';
	if (node == GRT_MULTI_UTIL_EN) {
		unsigned long flags;

		if (kstrtou32(strim(text), 10, &val) || val > 1)
			return -EINVAL;
		raw_spin_lock_irqsave(&rt_stat_lock, flags);
		WRITE_ONCE(multi_task_enabled, val);
		if (!val) {
			WRITE_ONCE(tracked_tgid_nr, 0);
			memset(tracked_tgids, 0, sizeof(tracked_tgids));
		}
		raw_spin_unlock_irqrestore(&rt_stat_lock, flags);
		grt_sync_hooks();
		return count;
	}
	if (kstrtou32(strim(text), 10, &val) || val < 1 || val > 8)
		return -EINVAL;
	WRITE_ONCE(rt_num_cfg, val);
	return count;
}

static const struct proc_ops grt_ops = {
	.proc_open = grt_open,
	.proc_read = seq_read,
	.proc_write = grt_write,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

static long grt_ctrl_dispatch(unsigned int cmd, const s64 *data, size_t size)
{
	unsigned long flags;
	unsigned int i, n;

	if (!game_opt_privileged())
		return -EPERM;
	if (size > MULTI_CTRL_DATA_LEN)
		return -EINVAL;

	raw_spin_lock_irqsave(&rt_stat_lock, flags);
	if (cmd == CMD_ID_MULTI_TASK_ENABLE) {
		WRITE_ONCE(multi_task_enabled, size && data[0] ? 1 : 0);
		if (!multi_task_enabled) {
			WRITE_ONCE(tracked_tgid_nr, 0);
			memset(tracked_tgids, 0, sizeof(tracked_tgids));
		}
	} else if (cmd == CMD_ID_MULTI_TASK_TGID || cmd == CMD_ID_MULTI_RT_PIDS) {
		unsigned int nr = 0;

		n = min_t(unsigned int, (unsigned int)size, MAX_MULTI_TGIDS);
		for (i = 0; i < n; i++) {
			if (data[i] > 0 && data[i] <= PID_MAX_LIMIT)
				tracked_tgids[nr++] = (pid_t)data[i];
		}
		WRITE_ONCE(tracked_tgid_nr, nr);
		if (nr)
			WRITE_ONCE(multi_task_enabled, 1);
	}
	raw_spin_unlock_irqrestore(&rt_stat_lock, flags);
	return grt_sync_hooks();
}

static long grt_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct multi_task_ctrl_info info;

	if (cmd != CMD_ID_MULTI_TASK_ENABLE && cmd != CMD_ID_MULTI_TASK_TGID &&
	    cmd != CMD_ID_MULTI_RT_PIDS)
		return -ENOTTY;
	if (copy_from_user(&info, (void __user *)arg, sizeof(info)))
		return -EFAULT;
	return grt_ctrl_dispatch(cmd, info.data, info.size);
}

#ifdef CONFIG_COMPAT
static long grt_compat_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct compat_multi_ctrl_info c;
	unsigned int mapped;

	if (cmd == CMD_ID_MULTI_TASK_ENABLE32)
		mapped = CMD_ID_MULTI_TASK_ENABLE;
	else if (cmd == CMD_ID_MULTI_TASK_TGID32)
		mapped = CMD_ID_MULTI_TASK_TGID;
	else if (cmd == CMD_ID_MULTI_RT_PIDS32)
		mapped = CMD_ID_MULTI_RT_PIDS;
	else
		return -ENOTTY;
	if (copy_from_user(&c, compat_ptr(arg), sizeof(c)))
		return -EFAULT;
	return grt_ctrl_dispatch(mapped, c.data, c.size);
}
#endif

static const struct proc_ops grt_ctrl_ops = {
	.proc_ioctl = grt_ioctl,
#ifdef CONFIG_COMPAT
	.proc_compat_ioctl = grt_compat_ioctl,
#endif
	.proc_lseek = default_llseek,
};

int game_rt_task_init(struct proc_dir_entry *root)
{
	struct proc_dir_entry *e;
	int ret = -ENOMEM;

	rt_num_e = proc_create_data("rt_num", 0660, root, &grt_ops, (void *)GRT_RT_NUM);
	if (!rt_num_e)
		return -ENOMEM;
	proc_set_user(rt_num_e, GLOBAL_ROOT_UID, KGIDT_INIT(1000));

	heavy_e = proc_create_data("heavy_task_info", 0440, root, &grt_ops, (void *)GRT_HEAVY);
	if (!heavy_e)
		goto err_rt;
	proc_set_user(heavy_e, GLOBAL_ROOT_UID, KGIDT_INIT(1000));

	multi_dir = proc_mkdir("multi_task", root);
	if (!multi_dir)
		goto err_heavy;

	e = proc_create_data("rt_info", 0440, multi_dir, &grt_ops, (void *)GRT_MULTI_RT);
	if (!e)
		goto err_multi;
	proc_set_user(e, GLOBAL_ROOT_UID, KGIDT_INIT(1000));

	e = proc_create_data("task_util", 0440, multi_dir, &grt_ops, (void *)GRT_MULTI_UTIL);
	if (!e)
		goto err_multi;
	proc_set_user(e, GLOBAL_ROOT_UID, KGIDT_INIT(1000));

	e = proc_create("rt_ctrl", 0660, multi_dir, &grt_ctrl_ops);
	if (!e)
		goto err_multi;
	proc_set_user(e, GLOBAL_ROOT_UID, KGIDT_INIT(1000));

	e = proc_create("task_ctrl", 0660, multi_dir, &grt_ctrl_ops);
	if (!e)
		goto err_multi;
	proc_set_user(e, GLOBAL_ROOT_UID, KGIDT_INIT(1000));

	/* ColorOS 17 canonical multi_task control nodes alongside compat aliases. */
	e = proc_create("multi_rt_ctrl", 0660, multi_dir, &grt_ctrl_ops);
	if (!e)
		goto err_multi;
	proc_set_user(e, GLOBAL_ROOT_UID, KGIDT_INIT(1000));

	e = proc_create("multi_task_ctrl", 0660, multi_dir, &grt_ctrl_ops);
	if (!e)
		goto err_multi;
	proc_set_user(e, GLOBAL_ROOT_UID, KGIDT_INIT(1000));

	e = proc_create_data("multi_task_util_enable", 0660, multi_dir,
			     &grt_ops, (void *)GRT_MULTI_UTIL_EN);
	if (!e)
		goto err_multi;
	proc_set_user(e, GLOBAL_ROOT_UID, KGIDT_INIT(1000));

	e = proc_create_data("multi_rt_num", 0660, multi_dir,
			     &grt_ops, (void *)GRT_RT_NUM);
	if (!e)
		goto err_multi;
	proc_set_user(e, GLOBAL_ROOT_UID, KGIDT_INIT(1000));

	e = proc_create_data("multi_heavy_task_info", 0440, multi_dir,
			     &grt_ops, (void *)GRT_MULTI_HEAVY);
	if (!e)
		goto err_multi;
	proc_set_user(e, GLOBAL_ROOT_UID, KGIDT_INIT(1000));

	mutex_lock(&grt_hook_lock);
	grt_exiting = false;
	mutex_unlock(&grt_hook_lock);
	return 0;

err_multi:
	proc_remove(multi_dir);
	multi_dir = NULL;
err_heavy:
	proc_remove(heavy_e);
	heavy_e = NULL;
err_rt:
	proc_remove(rt_num_e);
	/* A multi_rt_ctrl write can have registered the scheduling probes. */
	game_rt_task_exit();
	return ret ? ret : -ENOMEM;
}

void game_rt_task_exit(void)
{
	mutex_lock(&grt_hook_lock);
	grt_exiting = true;
	if (hooks_registered) {
		hooks_registered = false;
		unregister_trace_sched_stat_runtime(game_on_stat_runtime, NULL);
		unregister_trace_sched_waking(game_on_sched_waking, NULL);
		tracepoint_synchronize_unregister();
	}
	mutex_unlock(&grt_hook_lock);
	game_rt_task_clear_hints();
	multi_dir = heavy_e = rt_num_e = NULL;
}
