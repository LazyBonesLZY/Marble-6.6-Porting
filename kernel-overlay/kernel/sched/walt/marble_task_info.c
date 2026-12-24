// SPDX-License-Identifier: GPL-2.0-only
/* Marble: Oplus task telemetry and bounded optimistic spinning for sched-walt. */
#include <linux/cpufreq.h>
#include <linux/energy_model.h>
#include <linux/futex.h>
#include <linux/hash.h>
#include <linux/pid_namespace.h>
#include <linux/proc_fs.h>
#include <linux/sched/signal.h>
#include <linux/seq_file.h>
#include <linux/sort.h>
#include <linux/tracepoint.h>
#include <linux/uaccess.h>
#include <trace/hooks/dtask.h>
#include <trace/hooks/futex.h>
#include <trace/hooks/sched.h>
#include "walt.h"

#define TI_SYSTEM KUIDT_INIT(1000)

static DEFINE_MUTEX(ti_control);
static bool ti_ready;

/* Global, initial-namespace data. Recheck on I/O, including passed fds. */
static bool ti_allowed(void)
{
	kuid_t uid = current_uid();

	return task_active_pid_ns(current) == &init_pid_ns &&
		(uid_eq(uid, GLOBAL_ROOT_UID) || uid_eq(uid, TI_SYSTEM));
}

/*
 * Oplus OSQ budgets, in us. Both slowpaths disable preemption across the
 * entire spin attempt. Keep our own counter: other callbacks may use *cnt,
 * and the kernel resets it on owner changes and in the nested rwsem loop.
 * Never undo a veto, touch an owner, or change handoff / MVP waiter order.
 */
enum ti_lock_type { TI_MUTEX, TI_WRITE, TI_READ, TI_LOCK_TYPES };
static const unsigned int ti_budget[][2] = { { 60, 100 }, { 15, 40 } };
struct ti_spin {
	u64 start, budget;
	u64 attempts, taken, timeouts, skipped;
	unsigned int loops;
	bool expired;
};
struct ti_spin_cpu {
	struct ti_spin lock[2];
};
static struct ti_spin_cpu __percpu *ti_spins;

static __always_inline void ti_spin_check(int type, bool *timeout, bool check_only)
{
	struct ti_spin *s;

	if (*timeout || unlikely(!ti_spins))
		return;
	s = &this_cpu_ptr(ti_spins)->lock[type];
	if (!s->budget) {
		if (check_only || unlikely(!READ_ONCE(ti_ready)))
			return;
		s->start = sched_clock();
		s->budget = ti_budget[type][marble_sa_task_ux(current)] * NSEC_PER_USEC;
		s->loops = 0;
		s->attempts++;
	} else if (s->expired) {
		/* A timeout inside rwsem_spin_on_owner must also stop the outer loop. */
		*timeout = true;
	} else if (!(++s->loops & 15) && sched_clock() - s->start >= s->budget) {
		s->timeouts++;
		s->expired = true;
		*timeout = true;
	}
}

static void ti_spin_done(int type, bool taken)
{
	struct ti_spin *s;

	if (unlikely(!ti_spins))
		return;
	s = &this_cpu_ptr(ti_spins)->lock[type];

	if (s->budget) {
		s->taken += taken;
		s->budget = 0;
		s->expired = false;
	}
}

static void ti_mutex_spin(void *d, struct mutex *lock, bool *timeout, int *cnt)
{
	ti_spin_check(TI_MUTEX, timeout, false);
}

static void ti_mutex_done(void *d, struct mutex *lock, bool taken)
{
	ti_spin_done(TI_MUTEX, taken);
}

static void ti_rwsem_spin(void *d, struct rw_semaphore *sem, bool *timeout,
			  int *cnt, bool check_only)
{
	ti_spin_check(TI_WRITE, timeout, check_only);
}

static void ti_rwsem_done(void *d, struct rw_semaphore *sem, bool taken)
{
	ti_spin_done(TI_WRITE, taken);
}

/* Waiters can migrate. Match both identities, never dereference a saved
 * pointer. Overflow only loses a sample/veto; no allocations or list walks.
 */
#define TI_WAIT_BITS 8
#define TI_WAIT_STALE_NS (10ULL * NSEC_PER_SEC)
enum ti_group { TI_UX, TI_RT, TI_OTHER, TI_GROUPS };
struct ti_waiter {
	const void *lock;
	struct task_struct *task;
	u64 birth;
	u64 start;
	int group;
};
struct ti_bucket {
	raw_spinlock_t guard;
	struct ti_waiter waiters[8];
};
static struct ti_bucket ti_waits[1 << TI_WAIT_BITS];
static const char * const ti_groups[] = { "GRP_UX", "GRP_RT", "GRP_OT" };
static const char * const ti_locks[] = { "mutex", "rwsem_write", "rwsem_read" };
static atomic64_t ti_levels[TI_GROUPS][TI_LOCK_TYPES][3];
static const u8 ti_limits_ms[TI_GROUPS][TI_LOCK_TYPES][3] = {
	[TI_UX] = { { 8, 15, 30 }, { 8, 15, 30 }, { 8, 15, 30 } },
	[TI_RT] = { { 2, 5, 20 }, { 2, 5, 20 }, { 2, 5, 20 } },
	[TI_OTHER] = { { 12, 25, 40 }, { 12, 25, 50 }, { 12, 25, 50 } },
};

static void ti_wait(const void *lock, int type, bool start)
{
	struct ti_bucket *b = &ti_waits[hash_ptr(lock, TI_WAIT_BITS)];
	unsigned long flags;
	u64 now, delta = 0;
	int i, group = TI_OTHER;

	if (start && unlikely(!READ_ONCE(ti_ready)))
		return;
	now = ktime_get_ns();
	raw_spin_lock_irqsave(&b->guard, flags);
	if (start) {
		int slot = -1, stale = -1, other = -1;
		u64 oldest_other = U64_MAX;

		group = rt_task(current) ? TI_RT :
			(marble_sa_task_ux(current) ? TI_UX : TI_OTHER);
		for (i = 0; i < ARRAY_SIZE(b->waiters); i++) {
			struct ti_waiter *w = &b->waiters[i];

			if (!w->task) {
				if (slot < 0)
					slot = i;
				continue;
			}
			if (stale < 0 && now > w->start &&
			    now - w->start > TI_WAIT_STALE_NS)
				stale = i;
			if (group != TI_OTHER && w->group == TI_OTHER &&
			    w->start < oldest_other) {
				oldest_other = w->start;
				other = i;
			}
		}
		if (slot < 0)
			slot = stale >= 0 ? stale : other;
		if (slot >= 0) {
			struct ti_waiter *w = &b->waiters[slot];

			w->lock = lock;
			w->task = current;
			w->birth = current->start_boottime;
			w->start = now;
			w->group = group;
		}
	} else {
		for (i = 0; i < ARRAY_SIZE(b->waiters); i++) {
			struct ti_waiter *w = &b->waiters[i];

			if (w->task == current &&
			    w->birth == current->start_boottime &&
			    w->lock == lock) {
				if (now > w->start)
					delta = now - w->start;
				group = w->group;
				w->task = NULL;
				w->lock = NULL;
				break;
			}
		}
	}
	raw_spin_unlock_irqrestore(&b->guard, flags);
	if (!delta || unlikely(!READ_ONCE(ti_ready)))
		return;
	for (i = 2; i >= 0; i--)
		if (delta > ti_limits_ms[group][type][i] * NSEC_PER_MSEC) {
			atomic64_inc(&ti_levels[group][type][i]);
			break;
		}
}

#define TI_WAIT_HOOKS(name, obj, type) \
static void ti_##name##_start(void *d, struct obj *lock) \
{ ti_wait(lock, type, true); } \
static void ti_##name##_finish(void *d, struct obj *lock) \
{ ti_wait(lock, type, false); }
TI_WAIT_HOOKS(mutex, mutex, TI_MUTEX)
TI_WAIT_HOOKS(write, rw_semaphore, TI_WRITE)
TI_WAIT_HOOKS(read, rw_semaphore, TI_READ)

/* Only suppress new, unqueued spinners if an actual UX/RT waiter is queued. */
static bool ti_defer_spin(const void *lock, int type)
{
	struct ti_bucket *b = &ti_waits[hash_ptr(lock, TI_WAIT_BITS)];
	unsigned long flags;
	u64 now;
	bool found = false;
	int i;

	if (unlikely(!READ_ONCE(ti_ready)) || rt_task(current) || marble_sa_task_ux(current))
		return false;
	now = ktime_get_ns();
	raw_spin_lock_irqsave(&b->guard, flags);
	for (i = 0; i < ARRAY_SIZE(b->waiters); i++) {
		struct ti_waiter *w = &b->waiters[i];

		if (w->lock != lock)
			continue;
		if (now > w->start && now - w->start > TI_WAIT_STALE_NS) {
			w->task = NULL;
			w->lock = NULL;
			continue;
		}
		if (w->group != TI_OTHER) {
			found = true;
			break;
		}
	}
	raw_spin_unlock_irqrestore(&b->guard, flags);
	if (!found)
		return false;
	if (likely(ti_spins))
		this_cpu_ptr(ti_spins)->lock[type].skipped++;
	return true;
}

static void ti_mutex_can_spin(void *d, struct mutex *lock, int *can_spin)
{
	if (*can_spin && ti_defer_spin(lock, TI_MUTEX))
		*can_spin = 0;
}

static void ti_rwsem_can_spin(void *d, struct rw_semaphore *sem, bool *can_spin)
{
	if (*can_spin && ti_defer_spin(sem, TI_WRITE))
		*can_spin = false;
}

/* Only the donor THREAD_INFO query. Never import userspace owner/priority
 * hints into futex flags, and never enable faults inside a trace callback.
 */
static bool ti_thread_info;
struct ti_futex_info {
	u32 cmd, owner_tid, type;
	__aligned_u64 inform_user;
};

static void ti_futex(void *d, int cmd, unsigned int *flags, u32 __user *addr)
{
	struct ti_futex_info __user *info = (void __user *)addr;
	struct cgroup_subsys_state *css;
	char name[16];
	u64 result;
	u32 query;
	bool ux;

	if (!addr || (cmd != FUTEX_WAIT && cmd != FUTEX_WAIT_BITSET) ||
	    unlikely(!READ_ONCE(ti_ready)))
		return;
	ux = marble_sa_task_ux(current);
	if (!ux && !READ_ONCE(ti_thread_info))
		return;
	if (copy_from_user_nofault(&query, addr, sizeof(query)) ||
	    (query & 0xffff0002U) != 0xdead0002U)
		return;
	result = ux ? BIT(0) : 0;
	rcu_read_lock();
	if (uid_eq(current_uid(), TI_SYSTEM) &&
	    !strncmp(current->group_leader->comm, "system_server", TASK_COMM_LEN))
		result |= BIT(1);
	css = task_css(current, cpu_cgrp_id);
	if (!css || css->cgroup->level != 1 ||
	    cgroup_path(css->cgroup, name, sizeof(name)) < 0)
		name[0] = '\0';
	rcu_read_unlock();
	if (!strcmp(name, "/top-app"))
		result |= 4 << 2;
	else if (!strcmp(name, "/foreground"))
		result |= 3 << 2;
	else if (!strcmp(name, "/background"))
		result |= 2 << 2;
	else
		result |= 1 << 2;
	copy_to_user_nofault(&info->inform_user, &result, sizeof(result));
}

/* task_sched_info: CTP v3, two u64s per event. Slots 0/1 are reserved for
 * system_server and surfaceflinger, and slot 9 denotes a tid-only match.
 */
#define TI_PIDS 9
#define TI_TIDS 10
#define TI_TRACK_BITS 10
#define TI_EVENTS 2880
enum ti_state { TI_RUNNING, TI_RUNNABLE, TI_IO, TI_D, TI_S, TI_STATES };
struct ti_event { u64 first, second; };
struct ti_ring {
	unsigned int head, count;
	struct ti_event events[TI_EVENTS];
};
struct ti_track {
	u64 birth, since, generation;
	pid_t tid;
	u32 wake;
	u8 state, slot;
};
static struct ti_track ti_tracks[1 << TI_TRACK_BITS];
static DEFINE_RAW_SPINLOCK(ti_sched_lock);
static struct ti_ring *ti_active;
static struct pid *ti_pids[TI_PIDS], *ti_tids[TI_TIDS];
static unsigned int ti_npid, ti_ntid;
static u64 ti_pid_us, ti_tid_us, ti_generation;
static u64 ti_threshold[TI_STATES] = { [0 ... TI_STATES - 1] = S64_MAX };

/* Caller holds ti_sched_lock. Select by referenced struct pid, not a numeric
 * pid which can be recycled. A hash collision drops an incomplete interval.
 */
static struct ti_track *ti_track_task(struct task_struct *p)
{
	struct ti_track *t;
	unsigned int i, slot = TI_PIDS;

	if (!p->pid || p->pid > U16_MAX)
		return NULL;
	for (i = 0; i < ti_npid; i++)
		if (ti_pids[i] && ti_pids[i] == task_tgid(p)) {
			slot = i;
			break;
		}
	if (slot == TI_PIDS) {
		for (i = 0; i < ti_ntid; i++)
			if (ti_tids[i] == rcu_access_pointer(p->thread_pid))
				break;
		if (i == ti_ntid)
			return NULL;
	}
	t = &ti_tracks[hash_32(p->pid, TI_TRACK_BITS)];
	if (t->generation != ti_generation || t->tid != p->pid ||
	    t->birth != p->start_boottime) {
		*t = (struct ti_track) { .tid = p->pid, .birth = p->start_boottime,
			.generation = ti_generation, .slot = slot };
	}
	return t;
}

static void ti_transition(struct ti_track *t, int cpu, int state, u32 wake)
{
	struct ti_ring *r = ti_active;
	u64 now = cpu_clock(cpu), delta = now - t->since;
	u64 source = t->wake;

	if (t->since && now >= t->since && cpu < 8 &&
	    delta >= ti_threshold[t->state]) {
		struct ti_event *e = &r->events[r->head];

		if (t->state != TI_RUNNABLE)
			source &= U16_MAX;
		e->first = (now << 8) | (cpu << 5) | t->state;
		e->second = min_t(u64, delta >> 20, 0xffffff) |
			((u64)t->tid << 24) | (source << 40) | ((u64)t->slot << 58);
		r->head = (r->head + 1) % TI_EVENTS;
		if (r->count < TI_EVENTS)
			r->count++;
	}
	t->since = now;
	t->state = state;
	t->wake = wake;
}

/* Derive sleep/wait intervals even when kernel.sched_schedstats is off.
 * sched_waking runs in the waker, sched_wakeup can run on another CPU.
 */
static void ti_waking(void *data, struct task_struct *p)
{
	struct ti_track *t;
	unsigned long flags;

	if (!READ_ONCE(ti_active))
		return;
	raw_spin_lock_irqsave(&ti_sched_lock, flags);
	t = ti_active ? ti_track_task(p) : NULL;
	if (t && t->state >= TI_IO)
		t->wake = current->pid <= U16_MAX ? current->pid : 0;
	raw_spin_unlock_irqrestore(&ti_sched_lock, flags);
}

static void ti_wakeup(void *data, struct task_struct *p)
{
	struct ti_track *t;
	unsigned long flags;

	if (!READ_ONCE(ti_active))
		return;
	raw_spin_lock_irqsave(&ti_sched_lock, flags);
	t = ti_active ? ti_track_task(p) : NULL;
	if (t && t->state >= TI_IO)
		ti_transition(t, task_cpu(p), TI_RUNNABLE, t->wake | BIT(16));
	raw_spin_unlock_irqrestore(&ti_sched_lock, flags);
}

static void ti_sched_switch(struct task_struct *prev, struct task_struct *next,
			    unsigned int prev_state)
{
	struct ti_track *t;
	int state, cpu = raw_smp_processor_id();
	u32 wake = 0;

	raw_spin_lock(&ti_sched_lock); /* rq locked, IRQs off */
	if (!ti_active)
		goto out;
	t = ti_track_task(prev);
	if (t) {
		if (task_on_rq_queued(prev)) {
			state = TI_RUNNABLE;
			wake = BIT(17) | (next->pid <= U16_MAX ? next->pid : 0);
		} else if (prev_state & TASK_UNINTERRUPTIBLE) {
			state = prev->in_iowait ? TI_IO : TI_D;
		} else {
			state = TI_S;
		}
		if (t->state != TI_RUNNING)
			t->since = 0;
		ti_transition(t, cpu, state, wake);
	}
	t = ti_track_task(next);
	if (t) {
		if (t->state != TI_RUNNABLE)
			t->since = 0;
		ti_transition(t, cpu, TI_RUNNING, 0);
	}
out:
	raw_spin_unlock(&ti_sched_lock);
}

static u64 ti_wall_us(void)
{
	return div_u64(ktime_get_real_ns(), NSEC_PER_USEC);
}

static void ti_find_system(struct pid **ids)
{
	struct task_struct *p;
	char comm[TASK_COMM_LEN];

	rcu_read_lock();
	for_each_process(p) {
		if (!uid_eq(task_uid(p), TI_SYSTEM) || !pid_alive(p))
			continue;
		get_task_comm(comm, p);
		if (!ids[0] && !strcmp(comm, "system_server"))
			ids[0] = get_task_pid(p, PIDTYPE_TGID);
		if (!ids[1] && !strcmp(comm, "surfaceflinger"))
			ids[1] = get_task_pid(p, PIDTYPE_TGID);
		if (ids[0] && ids[1])
			break;
	}
	rcu_read_unlock();
}

/* All configuration writers and snapshot opens hold ti_control. */
static int ti_sched_enable(bool enable)
{
	struct pid *system[2] = {};
	struct ti_ring *ring = NULL;
	int i;

	if (enable == !!ti_active)
		return 0;
	if (enable) {
		ring = kvzalloc(sizeof(*ring), GFP_KERNEL);
		if (!ring)
			return -ENOMEM;
		ti_find_system(system);
	}
	raw_spin_lock_irq(&ti_sched_lock);
	if (enable) {
		memcpy(ti_pids, system, sizeof(system));
		ti_npid = ARRAY_SIZE(system);
	}
	swap(ti_active, ring);
	ti_generation++;
	raw_spin_unlock_irq(&ti_sched_lock);
	kvfree(ring);
	if (!enable) {
		for (i = 0; i < ti_npid; i++)
			put_pid(ti_pids[i]);
		for (i = 0; i < ti_ntid; i++)
			put_pid(ti_tids[i]);
		memset(ti_pids, 0, sizeof(ti_pids));
		memset(ti_tids, 0, sizeof(ti_tids));
		ti_npid = ti_ntid = 0;
		ti_pid_us = ti_tid_us = 0;
	}
	return 0;
}

static int ti_set_targets(bool groups, u64 *values, int n)
{
	struct pid *ids[TI_TIDS] = {};
	struct pid **dest = groups ? ti_pids + 2 : ti_tids;
	int old = groups ? ti_npid - 2 : ti_ntid;
	int i, j, ret = 0;

	if (n > (groups ? TI_PIDS - 2 : TI_TIDS))
		return -E2BIG;
	if (n == 1 && !values[0])
		n = 0;
	for (i = 0; i < n; i++) {
		if (!values[i] || values[i] > (groups ? PID_MAX_LIMIT : U16_MAX)) {
			ret = -ERANGE;
			goto out;
		}
		ids[i] = find_get_pid(values[i]);
		rcu_read_lock();
		if (!pid_task(ids[i], groups ? PIDTYPE_TGID : PIDTYPE_PID))
			ret = -ESRCH;
		rcu_read_unlock();
		if (ret)
			goto out;
		for (j = 0; j < i; j++)
			if (ids[j] == ids[i]) {
				ret = -EINVAL;
				goto out;
			}
	}
	raw_spin_lock_irq(&ti_sched_lock);
	for (i = 0; i < max(n, old); i++)
		swap(dest[i], ids[i]);
	if (groups) {
		ti_npid = n + 2;
		ti_pid_us = ti_wall_us();
	} else {
		ti_ntid = n;
		ti_tid_us = ti_wall_us();
	}
	ti_generation++;
	raw_spin_unlock_irq(&ti_sched_lock);
out:
	for (i = 0; i < ARRAY_SIZE(ids); i++)
		put_pid(ids[i]);
	return ret;
}

/* task_load_info: use se.sum_exec_runtime at switch and tick boundaries, not
 * wall time spent by the reader. The three camera slots follow task_load.c.
 */
struct ti_load {
	u64 start, baseline, slice, runtime, normalized, camera[3], max_rt;
	pid_t rt_pid;
	char rt_comm[TASK_COMM_LEN];
};
struct ti_load_cpu {
	raw_spinlock_t lock;
	struct ti_load data;
};
static struct ti_load_cpu __percpu *ti_loads;
static u64 ti_load_start;
static int ti_camera = -1;

static int ti_camera_group(struct task_struct *p)
{
	char name[TASK_COMM_LEN];

	/* Never take task_lock under the rq lock. */
	data_race(memcpy(name, p->group_leader->comm, sizeof(name)));
	name[TASK_COMM_LEN - 1] = '\0';
	if (strstr(name, "om.oplus.camera") || !strcmp(name, "com.oplus.camer"))
		return 0;
	if (strstr(name, "cameraserver"))
		return 1;
	if (strstr(name, "vendor.qti.came") || strstr(name, "camerahalserver"))
		return 2;
	return -1;
}

static void ti_account(struct task_struct *p, struct task_struct *next, u64 start)
{
	struct ti_load_cpu *lc;
	struct ti_load *l;
	u64 runtime, delta, scale;
	unsigned long flags;
	int camera;

	if (unlikely(!ti_loads))
		return;
	lc = this_cpu_ptr(ti_loads);
	l = &lc->data;
	runtime = READ_ONCE(p->se.sum_exec_runtime);

	raw_spin_lock_irqsave(&lc->lock, flags);
	if (unlikely(start != READ_ONCE(ti_load_start))) {
		raw_spin_unlock_irqrestore(&lc->lock, flags);
		return;
	}
	if (l->start != start)
		*l = (struct ti_load) { .start = start, .baseline = runtime };
	if (p->pid && runtime > l->baseline) {
		delta = runtime - l->baseline;
		scale = READ_ONCE(this_cpu_ptr(&walt_rq)->task_exec_scale);
		l->runtime += delta;
		l->normalized += (delta * scale) >> SCHED_CAPACITY_SHIFT;
		camera = ti_camera_group(p);
		if (camera >= 0)
			l->camera[camera] += delta;
		l->slice += delta;
		if (rt_task(p) && l->slice > l->max_rt) {
			l->max_rt = l->slice;
			l->rt_pid = p->pid;
			data_race(memcpy(l->rt_comm, p->comm, TASK_COMM_LEN));
		}
	}
	if (next)
		l->slice = 0;
	l->baseline = next ? READ_ONCE(next->se.sum_exec_runtime) : runtime;
	raw_spin_unlock_irqrestore(&lc->lock, flags);
}

static void ti_switch(void *d, bool preempt, struct task_struct *prev,
		      struct task_struct *next, unsigned int prev_state)
{
	u64 start = READ_ONCE(ti_load_start);

	if (start)
		ti_account(prev, next, start);
	if (READ_ONCE(ti_active))
		ti_sched_switch(prev, next, prev_state);
}

static void ti_sum_load(struct ti_load *sum)
{
	int cpu, i;

	if (unlikely(!ti_loads))
		return;
	for_each_possible_cpu(cpu) {
		struct ti_load_cpu *lc = per_cpu_ptr(ti_loads, cpu);
		struct ti_load l;

		raw_spin_lock_irq(&lc->lock);
		l = lc->data;
		raw_spin_unlock_irq(&lc->lock);
		if (l.start != ti_load_start)
			continue;
		sum->runtime += l.runtime;
		sum->normalized += l.normalized;
		for (i = 0; i < ARRAY_SIZE(l.camera); i++)
			sum->camera[i] += l.camera[i];
		if (l.max_rt > sum->max_rt) {
			sum->max_rt = l.max_rt;
			sum->rt_pid = l.rt_pid;
			memcpy(sum->rt_comm, l.rt_comm, TASK_COMM_LEN);
		}
	}
}

/* task_cpustats: a bounded five-second, tick-sampled EM energy estimate.
 * Allocated only while enabled. Preserve distinct incarnations of a TID.
 */
#define TI_WINDOW (5 * HZ)
struct ti_sample {
	unsigned long stamp;
	u64 birth, energy;
	pid_t pid, tgid;
	char comm[TASK_COMM_LEN];
};
struct ti_snapshot {
	unsigned int count;
	struct ti_sample samples[];
};
static DEFINE_RAW_SPINLOCK(ti_sample_lock);
static struct ti_sample *ti_samples;
static DEFINE_PER_CPU(unsigned int, ti_cur_freq_khz);
static struct tracepoint *ti_tp_cpu_freq;
static bool ti_freq_hooked;

static void ti_on_cpu_freq(void *unused, unsigned int frequency,
			   unsigned int cpu_id)
{
	if (cpu_id < nr_cpu_ids)
		WRITE_ONCE(per_cpu(ti_cur_freq_khz, cpu_id), frequency);
}

static void ti_find_freq_tp(struct tracepoint *tp, void *priv)
{
	if (tp->name && strcmp(tp->name, "cpu_frequency") == 0)
		*(struct tracepoint **)priv = tp;
}

static int ti_cpustats_enable(bool enable)
{
	struct ti_sample *samples = NULL;

	if (enable) {
		int cpu;

		samples = kvcalloc(nr_cpu_ids * TI_WINDOW, sizeof(*samples), GFP_KERNEL);
		if (!samples)
			return -ENOMEM;
		if (!ti_freq_hooked && ti_tp_cpu_freq) {
			for_each_possible_cpu(cpu)
				WRITE_ONCE(per_cpu(ti_cur_freq_khz, cpu), 0);
			if (!tracepoint_probe_register(ti_tp_cpu_freq,
						       ti_on_cpu_freq, NULL)) {
				ti_freq_hooked = true;
				for_each_possible_cpu(cpu) {
					unsigned int freq = cpufreq_quick_get(cpu);

					if (freq)
						cmpxchg(&per_cpu(ti_cur_freq_khz, cpu), 0, freq);
				}
			}
		}
	}
	raw_spin_lock_irq(&ti_sample_lock);
	swap(ti_samples, samples);
	raw_spin_unlock_irq(&ti_sample_lock);
	kvfree(samples);
	if (!enable && ti_freq_hooked && ti_tp_cpu_freq) {
		tracepoint_probe_unregister(ti_tp_cpu_freq, ti_on_cpu_freq, NULL);
		tracepoint_synchronize_unregister();
		ti_freq_hooked = false;
	}
	return 0;
}

static void ti_tick(void *d, struct rq *rq)
{
	struct task_struct *p = rq->curr;
	u64 start = READ_ONCE(ti_load_start);
	struct em_perf_domain *pd;
	struct em_perf_state *states;
	struct ti_sample s = {};
	unsigned long flags;
	unsigned int freq;
	int cpu = cpu_of(rq), i;

	if (start)
		ti_account(p, NULL, start);
	if (!READ_ONCE(ti_samples) || !p->pid)
		return;
	pd = em_cpu_get(cpu);
	if (!pd || !pd->nr_perf_states)
		return;
	freq = READ_ONCE(per_cpu(ti_cur_freq_khz, cpu));
	if (!freq)
		return;
	rcu_read_lock();
	states = em_perf_state_from_pd(pd);
	for (i = 0; i < pd->nr_perf_states; i++) {
		s.energy = states[i].power * jiffies_to_msecs(1);
		if (states[i].frequency >= freq)
			break;
	}
	rcu_read_unlock();
	if (!s.energy)
		return;
	s.stamp = jiffies;
	s.pid = p->pid;
	s.tgid = p->tgid;
	s.birth = p->start_boottime;
	data_race(memcpy(s.comm, p->comm, TASK_COMM_LEN));
	raw_spin_lock_irqsave(&ti_sample_lock, flags);
	if (ti_samples)
		ti_samples[cpu * TI_WINDOW + s.stamp % TI_WINDOW] = s;
	raw_spin_unlock_irqrestore(&ti_sample_lock, flags);
}

static int ti_sample_cmp(const void *a, const void *b)
{
	const struct ti_sample *x = a, *y = b;

	if (x->pid != y->pid)
		return x->pid - y->pid;
	return (x->birth > y->birth) - (x->birth < y->birth);
}

static struct ti_snapshot *ti_energy_snapshot(void)
{
	struct ti_snapshot *snap;
	unsigned long now;
	unsigned int cpu, i, n = 0, count = 0;

	if (!ti_samples)
		return ERR_PTR(-EPERM);
	snap = kvmalloc(struct_size(snap, samples, nr_cpu_ids * TI_WINDOW), GFP_KERNEL);
	if (!snap)
		return ERR_PTR(-ENOMEM);
	now = jiffies;
	for_each_possible_cpu(cpu) {
		struct ti_sample *src = ti_samples + cpu * TI_WINDOW;

		/* Limit IRQ-off time even at HZ=1000. */
		for (i = 0; i < TI_WINDOW; i += 32) {
			unsigned int batch = min_t(unsigned int, TI_WINDOW - i, 32);

			raw_spin_lock_irq(&ti_sample_lock);
			memcpy(snap->samples + n, src + i, batch * sizeof(*src));
			raw_spin_unlock_irq(&ti_sample_lock);
			n += batch;
		}
	}
	for (i = 0; i < n; i++) {
		struct ti_sample *s = &snap->samples[i];

		if (s->energy && now - s->stamp < TI_WINDOW)
			snap->samples[count++] = *s;
	}
	sort(snap->samples, count, sizeof(*snap->samples), ti_sample_cmp, NULL);
	for (i = 0, n = 0; i < count; i++) {
		struct ti_sample *s = &snap->samples[i];

		if (n && !ti_sample_cmp(&snap->samples[n - 1], s))
			snap->samples[n - 1].energy += s->energy;
		else
			snap->samples[n++] = *s;
	}
	snap->count = n;
	return snap;
}

static void ti_show_freq(struct seq_file *m, bool energy)
{
	struct cpufreq_policy *policy;
	struct cpufreq_frequency_table *pos;
	struct em_perf_domain *pd;
	struct em_perf_state *states;
	int cpu, i;

	for_each_possible_cpu(cpu) {
		policy = cpufreq_cpu_get(cpu);
		if (!policy)
			continue;
		pd = em_cpu_get(cpu);
		down_read(&policy->rwsem);
		if (energy && pd) {
			seq_printf(m, "cpu %d\n", cpu);
			rcu_read_lock();
			states = em_perf_state_from_pd(pd);
			for (i = pd->nr_perf_states - 1; i >= 0; i--) {
				unsigned long f = states[i].frequency;

				if (f >= policy->cpuinfo.min_freq && f <= policy->cpuinfo.max_freq)
					seq_printf(m, "freq %lu pwr %lu\n", f, states[i].power);
			}
			rcu_read_unlock();
		} else if (!energy && policy->freq_table) {
			seq_printf(m, "cpu %d\n", cpu);
			cpufreq_for_each_valid_entry(pos, policy->freq_table)
				if (!(pos->flags & CPUFREQ_BOOST_FREQ))
					seq_printf(m, "%u\n", pos->frequency);
		}
		up_read(&policy->rwsem);
		cpufreq_cpu_put(policy);
	}
}

enum ti_node {
	TI_ENABLE, TI_PID_SET, TI_TID_SET, TI_THRESHOLD, TI_BUFFER, TI_VERSION,
	TI_MONITOR, TI_RUNTIME, TI_NORMAL, TI_REAL, TI_NORMAL_REAL, TI_MAX_RT,
	TI_TARGET, TI_CPU_ENABLE, TI_SGE, TI_FREQ, TI_ENERGY, TI_THREAD,
	TI_STATS, TI_SPINS, TI_MUTEX_STATS, TI_WRITE_STATS, TI_READ_STATS,
};

static void ti_lock_stats(struct seq_file *m, enum ti_node node)
{
	int g, type, cpu;

	if (node == TI_SPINS) {
		seq_puts(m, "lock attempts taken timeouts deferred\n");
		for (type = TI_MUTEX; type <= TI_WRITE; type++) {
			u64 attempts = 0, taken = 0, timeouts = 0, skipped = 0;

			if (likely(ti_spins)) {
				for_each_possible_cpu(cpu) {
					struct ti_spin *s = &per_cpu_ptr(ti_spins, cpu)->lock[type];

					attempts += READ_ONCE(s->attempts);
					taken += READ_ONCE(s->taken);
					timeouts += READ_ONCE(s->timeouts);
					skipped += READ_ONCE(s->skipped);
				}
			}
			seq_printf(m, "%s %llu %llu %llu %llu\n", ti_locks[type],
				   attempts, taken, timeouts, skipped);
		}
		return;
	}
	if (node != TI_STATS)
		seq_puts(m, "            low         high        fatal\n");
	for (g = 0; g < TI_GROUPS; g++) {
		if (node != TI_STATS) {
			atomic64_t *c = ti_levels[g][node - TI_MUTEX_STATS];

			seq_printf(m, "%-12s%-12lld%-12lld%-12lld\n", ti_groups[g],
				   atomic64_read(c), atomic64_read(c + 1), atomic64_read(c + 2));
			continue;
		}
		seq_printf(m, "%s-{", ti_groups[g]);
		for (type = 0; type < TI_LOCK_TYPES; type++) {
			atomic64_t *c = ti_levels[g][type];

			seq_printf(m, "%s%s:[%lld,%lld,%lld]", type ? "," : "", ti_locks[type],
				   atomic64_read(c), atomic64_read(c + 1), atomic64_read(c + 2));
		}
		seq_puts(m, "}\n");
	}
}

static int ti_show_control(struct seq_file *m, enum ti_node node)
{
	struct ti_load sum = {};
	int i;
	u64 elapsed = 0, capacity = 0;

	if (node <= TI_THRESHOLD && !ti_active)
		return -EFAULT;
	if (node >= TI_RUNTIME && node <= TI_TARGET) {
		if (!ti_load_start)
			return -EFAULT;
		elapsed = ktime_get_ns() - ti_load_start;
		ti_sum_load(&sum);
	}
	switch (node) {
	case TI_ENABLE:
		seq_printf(m, "%llu ", ti_wall_us());
		for_each_possible_cpu(i)
			seq_printf(m, "%llu ", cpu_clock(i));
		seq_putc(m, '\n');
		break;
	case TI_PID_SET:
	case TI_TID_SET: {
		bool groups = node == TI_PID_SET;
		struct pid **ids = groups ? ti_pids : ti_tids;
		int n = groups ? ti_npid : ti_ntid;

		seq_printf(m, "%llu ", groups ? ti_pid_us : ti_tid_us);
		for (i = 0; i < n; i++)
			seq_printf(m, "%d ", ids[i] ? pid_nr(ids[i]) : -1);
		seq_putc(m, '\n');
		break;
	}
	case TI_THRESHOLD:
		seq_printf(m, "running:%llu\trunnable:%llu\tblock/IO:%llu\tD:%llu\tS:%llu\n",
			   ti_threshold[0], ti_threshold[1], ti_threshold[2],
			   ti_threshold[3], ti_threshold[4]);
		break;
	case TI_VERSION:
		seq_puts(m, "3\n");
		break;
	case TI_MONITOR:
		seq_printf(m, "%d\n", !!ti_load_start);
		break;
	case TI_RUNTIME:
		seq_printf(m, "%llu\n", sum.runtime >> 20);
		break;
	case TI_NORMAL:
		seq_printf(m, "%llu\n", sum.normalized >> 20);
		break;
	case TI_REAL:
		seq_printf(m, "%llu\n", elapsed >> 20);
		break;
	case TI_NORMAL_REAL:
		for_each_possible_cpu(i)
			capacity += arch_scale_cpu_capacity(i);
		seq_printf(m, "%llu\n", mul_u64_u32_shr(elapsed, capacity, 30));
		break;
	case TI_MAX_RT:
		if (sum.max_rt)
			seq_printf(m, "%.*s, %d, %llu\n", TASK_COMM_LEN, sum.rt_comm,
				   sum.rt_pid, sum.max_rt);
		else
			seq_puts(m, "rt task duration is 0\n");
		break;
	case TI_TARGET:
		seq_printf(m, "%llu\n", ti_camera < 0 ? 0 : sum.camera[ti_camera] >> 20);
		break;
	case TI_CPU_ENABLE:
		seq_printf(m, "%d\n", !!ti_samples);
		break;
	case TI_THREAD:
		seq_printf(m, "%d\n", ti_thread_info);
		break;
	default:
		return -EINVAL;
	}
	return 0;
}

static enum ti_node ti_node_of(const struct file *f)
{
	return (unsigned long)pde_data(file_inode(f));
}

static int ti_show(struct seq_file *m, void *v)
{
	enum ti_node node = ti_node_of(m->file);
	unsigned int i;
	int ret = 0;

	if (node == TI_BUFFER) {
		struct ti_ring *r = m->private;
		unsigned int start = r->head + TI_EVENTS - r->count;

		for (i = 0; i < r->count; i++) {
			struct ti_event *e = &r->events[(start + i) % TI_EVENTS];

			seq_printf(m, "%llu %llu\n", e->first, e->second);
		}
	} else if (node == TI_ENERGY) {
		struct ti_snapshot *snap = m->private;

		for (i = 0; i < snap->count; i++) {
			struct ti_sample *s = &snap->samples[i];

			seq_printf(m, "%d\t%d\t%llu\t%.*s\n", s->pid, s->tgid,
				   s->energy, TASK_COMM_LEN, s->comm);
		}
	} else if (node == TI_SGE || node == TI_FREQ) {
		ti_show_freq(m, node == TI_SGE);
	} else if (node >= TI_STATS) {
		ti_lock_stats(m, node);
	} else {
		mutex_lock(&ti_control);
		ret = ti_show_control(m, node);
		mutex_unlock(&ti_control);
	}
	return ret;
}

static int ti_open(struct inode *inode, struct file *file)
{
	enum ti_node node = ti_node_of(file);
	struct seq_file *m;
	int ret;

	if (!smp_load_acquire(&ti_ready) || !ti_allowed())
		return -EACCES;
	ret = single_open(file, ti_show, NULL);
	if (ret || (node != TI_BUFFER && node != TI_ENERGY))
		return ret;
	m = file->private_data;
	mutex_lock(&ti_control);
	if (node == TI_BUFFER) {
		struct ti_ring *ring;

		if (!ti_active) {
			ret = -EFAULT;
			goto out;
		}
		ring = kvzalloc(sizeof(*ring), GFP_KERNEL);
		if (!ring) {
			ret = -ENOMEM;
			goto out;
		}
		/* Consume exactly once per open, not on seq_file retries. */
		raw_spin_lock_irq(&ti_sched_lock);
		swap(ti_active, ring);
		raw_spin_unlock_irq(&ti_sched_lock);
		m->private = ring;
	} else {
		struct ti_snapshot *snap = ti_energy_snapshot();

		if (IS_ERR(snap))
			ret = PTR_ERR(snap);
		else
			m->private = snap;
	}
out:
	mutex_unlock(&ti_control);
	if (ret)
		single_release(inode, file);
	return ret;
}

static int ti_release(struct inode *inode, struct file *file)
{
	struct seq_file *m = file->private_data;

	kvfree(m->private);
	return single_release(inode, file);
}

static ssize_t ti_read(struct file *file, char __user *buf, size_t n, loff_t *pos)
{
	if (!ti_allowed())
		return -EACCES;
	return seq_read(file, buf, n, pos);
}

static int ti_configure(enum ti_node node, u64 *v, int n)
{
	if (node == TI_PID_SET || node == TI_TID_SET || node == TI_THRESHOLD) {
		if (!ti_active)
			return -EFAULT;
		if (node != TI_THRESHOLD)
			return ti_set_targets(node == TI_PID_SET, v, n);
		if (n > TI_STATES)
			return -E2BIG;
		raw_spin_lock_irq(&ti_sched_lock);
		memcpy(ti_threshold, v, n * sizeof(*v));
		raw_spin_unlock_irq(&ti_sched_lock);
		return 0;
	}
	if (n != 1 || v[0] > (node == TI_TARGET ? 2 : 1))
		return -EINVAL;
	switch (node) {
	case TI_ENABLE:
		return ti_sched_enable(v[0]);
	case TI_MONITOR:
		WRITE_ONCE(ti_load_start, v[0] ? ktime_get_ns() : 0);
		return 0;
	case TI_TARGET:
		ti_camera = v[0];
		return 0;
	case TI_CPU_ENABLE:
		return ti_cpustats_enable(v[0]);
	case TI_THREAD:
		WRITE_ONCE(ti_thread_info, !!v[0]);
		return 0;
	default:
		return -EACCES;
	}
}

static ssize_t ti_write(struct file *file, const char __user *buf, size_t count, loff_t *pos)
{
	char text[256], *p = text, *token;
	u64 values[TI_TIDS];
	int n = 0, ret;

	if (!ti_allowed())
		return -EACCES;
	if (!count || count >= sizeof(text))
		return -EINVAL;
	if (copy_from_user(text, buf, count))
		return -EFAULT;
	if (memchr(text, '\0', count))
		return -EINVAL;
	text[count] = '\0';
	while ((token = strsep(&p, " \t\n\r"))) {
		if (!*token)
			continue;
		if (n == ARRAY_SIZE(values))
			return -E2BIG;
		ret = kstrtou64(token, 0, &values[n++]);
		if (ret)
			return ret;
	}
	if (!n)
		return -EINVAL;
	mutex_lock(&ti_control);
	ret = ti_configure(ti_node_of(file), values, n);
	mutex_unlock(&ti_control);
	if (ret)
		return ret;
	return count;
}

static const struct proc_ops ti_ops = {
	.proc_open = ti_open,
	.proc_read = ti_read,
	.proc_write = ti_write,
	.proc_lseek = seq_lseek,
	.proc_release = ti_release,
};

static struct proc_dir_entry *ti_dir(const char *name, struct proc_dir_entry *parent)
{
	struct proc_dir_entry *dir = proc_mkdir_mode(name, 0550, parent);

	if (dir)
		proc_set_user(dir, GLOBAL_ROOT_UID, KGIDT_INIT(1000));
	return dir;
}

static bool ti_file(struct proc_dir_entry *dir, const char *name, enum ti_node node, umode_t mode)
{
	struct proc_dir_entry *p;

	p = proc_create_data(name, mode, dir, &ti_ops, (void *)(unsigned long)node);
	if (!p)
		return false;
	proc_set_user(p, GLOBAL_ROOT_UID, KGIDT_INIT(1000));
	return true;
}

/* WALT is resident. On init failure roll back only our own proc subtrees
 * and callbacks, before any configuration writes can be accepted.
 */
#define TI_HOOKS(X) \
	X(android_vh_mutex_opt_spin_finish, ti_mutex_done) \
	X(android_vh_rwsem_opt_spin_finish, ti_rwsem_done) \
	X(android_vh_mutex_opt_spin_start, ti_mutex_spin) \
	X(android_vh_rwsem_opt_spin_start, ti_rwsem_spin) \
	X(android_vh_mutex_wait_finish, ti_mutex_finish) \
	X(android_vh_rwsem_read_wait_finish, ti_read_finish) \
	X(android_vh_rwsem_write_wait_finish, ti_write_finish) \
	X(android_vh_mutex_wait_start, ti_mutex_start) \
	X(android_vh_rwsem_read_wait_start, ti_read_start) \
	X(android_vh_rwsem_write_wait_start, ti_write_start) \
	X(android_vh_mutex_can_spin_on_owner, ti_mutex_can_spin) \
	X(android_vh_rwsem_can_spin_on_owner, ti_rwsem_can_spin) \
	X(android_vh_do_futex, ti_futex) \
	X(sched_waking, ti_waking) \
	X(sched_wakeup, ti_wakeup) \
	X(sched_switch, ti_switch) \
	X(android_vh_scheduler_tick, ti_tick)

int marble_task_info_init(void)
{
	struct proc_dir_entry *info = NULL, *locking = NULL, *dir;
	int i, registered = 0, ret = -ENOMEM;

	ti_spins = alloc_percpu(struct ti_spin_cpu);
	if (!ti_spins)
		return -ENOMEM;
	ti_loads = alloc_percpu(struct ti_load_cpu);
	if (!ti_loads) {
		free_percpu(ti_spins);
		ti_spins = NULL;
		return -ENOMEM;
	}

	for (i = 0; i < ARRAY_SIZE(ti_waits); i++)
		raw_spin_lock_init(&ti_waits[i].guard);
	for_each_possible_cpu(i)
		raw_spin_lock_init(&per_cpu_ptr(ti_loads, i)->lock);
	for_each_kernel_tracepoint(ti_find_freq_tp, &ti_tp_cpu_freq);
	info = ti_dir("task_info", NULL);
	if (!info)
		goto fail;
	dir = ti_dir("task_sched_info", info);
	if (!dir || !ti_file(dir, "task_sched_info_enable", TI_ENABLE, 0660) ||
	    !ti_file(dir, "pids_set", TI_PID_SET, 0660) ||
	    !ti_file(dir, "tids_set", TI_TID_SET, 0660) ||
	    !ti_file(dir, "sched_info_threshold", TI_THRESHOLD, 0660) ||
	    !ti_file(dir, "sched_buffer", TI_BUFFER, 0440) ||
	    !ti_file(dir, "version", TI_VERSION, 0440))
		goto fail;
	dir = ti_dir("task_load_info", info);
	if (!dir || !ti_file(dir, "monitor_status", TI_MONITOR, 0660) ||
	    !ti_file(dir, "running_time", TI_RUNTIME, 0440) ||
	    !ti_file(dir, "normalize_running_time", TI_NORMAL, 0440) ||
	    !ti_file(dir, "real_time", TI_REAL, 0440) ||
	    !ti_file(dir, "normalize_real_time", TI_NORMAL_REAL, 0440) ||
	    !ti_file(dir, "max_rt_runtime", TI_MAX_RT, 0440) ||
	    !ti_file(dir, "target_process", TI_TARGET, 0660))
		goto fail;
	dir = ti_dir("task_cpustats", info);
	if (!dir || !ti_file(dir, "task_cpustats_enable", TI_CPU_ENABLE, 0660) ||
	    !ti_file(dir, "sgeinfo", TI_SGE, 0440) ||
	    !ti_file(dir, "sgefreqinfo", TI_FREQ, 0440))
		goto fail;
	locking = ti_dir("oplus_locking", NULL);
	if (!locking || !ti_file(locking, "thread_info_ctrl", TI_THREAD, 0660))
		goto fail;
	dir = ti_dir("lock_stats", locking);
	if (!dir || !ti_file(dir, "kern_lock_stats", TI_STATS, 0440) ||
	    !ti_file(dir, "mutex", TI_MUTEX_STATS, 0440) ||
	    !ti_file(dir, "rwsem_read", TI_READ_STATS, 0440) ||
	    !ti_file(dir, "rwsem_write", TI_WRITE_STATS, 0440) ||
	    !ti_file(dir, "spin_stats", TI_SPINS, 0440))
		goto fail;
#define TI_REGISTER(hook, fn) \
	ret = register_trace_##hook(fn, NULL); \
	if (ret) \
		goto unwind; \
	registered++;
	TI_HOOKS(TI_REGISTER)
#undef TI_REGISTER
	/* The donor's energy report is at the proc root, not in its control dir. */
	if (!ti_file(NULL, "task_cpustats", TI_ENERGY, 0440)) {
		ret = -ENOMEM;
		goto unwind;
	}
	smp_store_release(&ti_ready, true);
	return 0;
unwind:
#define TI_UNREGISTER(hook, fn) \
	if (registered-- > 0) \
		unregister_trace_##hook(fn, NULL);
	TI_HOOKS(TI_UNREGISTER)
#undef TI_UNREGISTER
	tracepoint_synchronize_unregister();
fail:
	proc_remove(locking);
	proc_remove(info);
	free_percpu(ti_loads);
	ti_loads = NULL;
	free_percpu(ti_spins);
	ti_spins = NULL;
	return ret;
}
