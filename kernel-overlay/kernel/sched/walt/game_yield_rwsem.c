// SPDX-License-Identifier: GPL-2.0-only
/*
 * Marble P1 game_opt yield_opt (via unload-safe walt_yield_ops) and
 * stock-6.6-correct rwsem_opt direct reader lock stealing.
 *
 * Donor bugs eliminated:
 * - yield_opt uses a single spinlock-protected state (no racy per-CPU state
 *   across sleep migration) and returns sleep_us so WALT sleeps outside RCU.
 * - rwsem_opt sets *ret = 1 directly when cntp != NULL and no writer/handoff/
 *   overflow bit is set (never corrupts *cntp with donor's broken bitshift),
 *   and never allocates GFP_KERNEL under spinlock.
 */
#include <linux/marble_sa.h>
#include <linux/pid.h>
#include <linux/proc_fs.h>
#include <linux/rwsem.h>
#include <linux/sched/signal.h>
#include <linux/sched/task.h>
#include <linux/seq_file.h>
#include <linux/spinlock.h>
#include <linux/uaccess.h>
#include <trace/hooks/rwsem.h>
#include "game_opt_internal.h"

/* ---------------- yield_opt ---------------- */
#define MIN_YIELD_SLEEP_US	200U
#define MAX_YIELD_SLEEP_US	2000U
#define YIELD_STEP_US		5U
#define YIELD_SLEEP_TH		10U

static DEFINE_RAW_SPINLOCK(yield_lock);
static u32 yield_mode;		/* 0=off, 1=adaptive, 2=simple */
static u32 yield_fps = 120;
static u32 yield_headroom = 10;
static pid_t yield_target_pid;
static u64 yield_frame_end_ns;
static u64 yield_last_ns;
static u32 yield_cur_sleep_us = MIN_YIELD_SLEEP_US;
static u32 yield_burst_cnt;

static unsigned int marble_game_before_yield(long *skip)
{
	unsigned long flags;
	u32 mode, sleep_us = 0;
	u64 now;

	mode = READ_ONCE(yield_mode);
	if (!mode || current->pid != READ_ONCE(yield_target_pid))
		return 0;
	if (mode == 2) {
		*skip = 1;
		return MIN_YIELD_SLEEP_US;
	}
	now = ktime_get_ns();
	raw_spin_lock_irqsave(&yield_lock, flags);
	if (yield_frame_end_ns && now >= yield_frame_end_ns) {
		yield_cur_sleep_us = MIN_YIELD_SLEEP_US;
		yield_burst_cnt = 0;
		goto out;
	}
	if (yield_last_ns && now - yield_last_ns < 500ULL * NSEC_PER_USEC) {
		if (++yield_burst_cnt >= YIELD_SLEEP_TH)
			yield_cur_sleep_us = min(yield_cur_sleep_us + yield_headroom * YIELD_STEP_US,
						 MAX_YIELD_SLEEP_US);
	} else {
		yield_burst_cnt = 0;
		if (yield_cur_sleep_us > MIN_YIELD_SLEEP_US + YIELD_STEP_US)
			yield_cur_sleep_us -= YIELD_STEP_US;
		else
			yield_cur_sleep_us = MIN_YIELD_SLEEP_US;
	}
	yield_last_ns = now;
	sleep_us = yield_cur_sleep_us;
	if (yield_frame_end_ns && now + (u64)sleep_us * NSEC_PER_USEC > yield_frame_end_ns) {
		u64 rem = div64_u64(yield_frame_end_ns - now, NSEC_PER_USEC);

		sleep_us = rem >= MIN_YIELD_SLEEP_US ? (u32)rem : 0;
	}
	if (sleep_us)
		*skip = 1;
out:
	raw_spin_unlock_irqrestore(&yield_lock, flags);
	return sleep_us;
}

static const struct marble_yield_ops game_yield_ops = {
	.before_yield = marble_game_before_yield,
};

void game_yield_on_frame(u64 period_ns)
{
	unsigned long flags;
	u64 now = ktime_get_ns();

	if (!READ_ONCE(yield_mode))
		return;
	raw_spin_lock_irqsave(&yield_lock, flags);
	yield_frame_end_ns = now + (period_ns ?: div64_u64(NSEC_PER_SEC, max(yield_fps, 30U)));
	yield_burst_cnt = 0;
	raw_spin_unlock_irqrestore(&yield_lock, flags);
}

/* ---------------- rwsem_opt (lock_stealing) ---------------- */
/* Exact Linux 6.6.165 kernel/locking/rwsem.c count bit masks */
#define MARBLE_RWSEM_WRITER_LOCKED	(1UL << 0)
#define MARBLE_RWSEM_FLAG_HANDOFF	(1UL << 2)
#define MARBLE_RWSEM_FLAG_READFAIL	(1UL << (BITS_PER_LONG - 1))
#define MARBLE_RSTEAL_BLOCK_MASK	(MARBLE_RWSEM_WRITER_LOCKED | \
					 MARBLE_RWSEM_FLAG_HANDOFF | \
					 MARBLE_RWSEM_FLAG_READFAIL)

#define MAX_STEAL_PIDS	32
static DEFINE_RAW_SPINLOCK(steal_lock);
static pid_t steal_pids[MAX_STEAL_PIDS];
static unsigned int steal_nr;
static pid_t steal_game_tgid;

static void game_rwsem_read_trylock_failed(void *unused, struct rw_semaphore *sem,
					   long *cntp, int *ret)
{
	if (!cntp || !ret || !READ_ONCE(steal_nr))
		return;
	if (likely(current->tgid != READ_ONCE(steal_game_tgid)))
		return;
	if (!(READ_ONCE(marble_p1_ext(current)->rwsem_flags) & MSA_RWSEM_DIRECT_RSTEAL))
		return;
	if (!(*cntp & MARBLE_RSTEAL_BLOCK_MASK))
		*ret = 1;
}

static void steal_clear_all(void)
{
	pid_t copy[MAX_STEAL_PIDS];
	unsigned long flags;
	unsigned int i, n;

	raw_spin_lock_irqsave(&steal_lock, flags);
	n = steal_nr;
	memcpy(copy, steal_pids, n * sizeof(pid_t));
	steal_nr = 0;
	memset(steal_pids, 0, sizeof(steal_pids));
	raw_spin_unlock_irqrestore(&steal_lock, flags);

	for (i = 0; i < n; i++) {
		struct pid *id = find_get_pid(copy[i]);
		struct task_struct *p = id ? get_pid_task(id, PIDTYPE_PID) : NULL;

		put_pid(id);
		if (p) {
			raw_spin_lock_irqsave(&steal_lock, flags);
			WRITE_ONCE(marble_p1_ext(p)->rwsem_flags, 0);
			raw_spin_unlock_irqrestore(&steal_lock, flags);
			put_task_struct(p);
		}
	}
}

void game_yield_rwsem_on_bind(pid_t game_tgid)
{
	WRITE_ONCE(steal_game_tgid, game_tgid);
	if (!game_tgid) {
		WRITE_ONCE(yield_target_pid, 0);
		steal_clear_all();
	}
}

enum gyr_node { GYR_YIELD_OPT, GYR_YIELD_PID, GYR_LOCK_STEAL };

static int gyr_show(struct seq_file *m, void *unused)
{
	enum gyr_node node = (unsigned long)m->private;
	unsigned long flags;
	unsigned int i;

	if (!game_opt_privileged())
		return -EPERM;
	if (node == GYR_YIELD_OPT) {
		raw_spin_lock_irqsave(&yield_lock, flags);
		seq_printf(m, "enable=%u fps=%u headroom=%u\n",
			   yield_mode, yield_fps, yield_headroom);
		raw_spin_unlock_irqrestore(&yield_lock, flags);
	} else if (node == GYR_YIELD_PID) {
		seq_printf(m, "%d\n", READ_ONCE(yield_target_pid));
	} else {
		pid_t copy[MAX_STEAL_PIDS];
		unsigned int n;

		raw_spin_lock_irqsave(&steal_lock, flags);
		n = steal_nr;
		memcpy(copy, steal_pids, n * sizeof(pid_t));
		raw_spin_unlock_irqrestore(&steal_lock, flags);
		for (i = 0; i < n; i++) {
			struct pid *id = find_get_pid(copy[i]);
			struct task_struct *p = id ? get_pid_task(id, PIDTYPE_PID) : NULL;
			char comm[TASK_COMM_LEN] = "";

			put_pid(id);
			if (p) {
				get_task_comm(comm, p);
				put_task_struct(p);
			}
			seq_printf(m, "%d %s\n", copy[i], comm);
		}
	}
	return 0;
}

static int gyr_open(struct inode *inode, struct file *file)
{
	return single_open(file, gyr_show, pde_data(inode));
}

static ssize_t gyr_write(struct file *file, const char __user *buf, size_t count, loff_t *pos)
{
	enum gyr_node node = (unsigned long)pde_data(file_inode(file));
	char text[64];
	unsigned long flags;

	if (!game_opt_privileged())
		return -EPERM;
	if (!count || count >= sizeof(text))
		return -EINVAL;
	if (copy_from_user(text, buf, count))
		return -EFAULT;
	if (memchr(text, '\0', count))
		return -EINVAL;
	text[count] = '\0';

	if (node == GYR_YIELD_OPT) {
		u32 en, fps, hr;

		if (sscanf(strim(text), "%u %u %u", &en, &fps, &hr) != 3 ||
		    en > 2 || fps < 30 || fps > 240 || hr < 1 || hr > 20)
			return -EINVAL;
		raw_spin_lock_irqsave(&yield_lock, flags);
		yield_mode = en;
		yield_fps = fps;
		yield_headroom = hr;
		yield_cur_sleep_us = MIN_YIELD_SLEEP_US;
		yield_burst_cnt = 0;
		raw_spin_unlock_irqrestore(&yield_lock, flags);
	} else if (node == GYR_YIELD_PID) {
		int pid;

		if (kstrtoint(strim(text), 10, &pid) || pid < 0)
			return -EINVAL;
		WRITE_ONCE(yield_target_pid, pid);
	} else {
		int pid, enable;
		struct pid *id;
		struct task_struct *p;
		unsigned int i;

		if (sscanf(strim(text), "%d %d", &pid, &enable) != 2 || (enable != 0 && enable != 1))
			return -EINVAL;
		if (pid <= 0) {
			steal_clear_all();
			return count;
		}
		id = find_get_pid(pid);
		p = id ? get_pid_task(id, PIDTYPE_PID) : NULL;
		put_pid(id);
		if (!p)
			return -ESRCH;
		raw_spin_lock_irqsave(&steal_lock, flags);
		for (i = 0; i < steal_nr; i++)
			if (steal_pids[i] == pid)
				break;
		if (enable) {
			if (i == steal_nr && steal_nr < MAX_STEAL_PIDS)
				steal_pids[steal_nr++] = pid;
			if (i < steal_nr)
				WRITE_ONCE(marble_p1_ext(p)->rwsem_flags, MSA_RWSEM_DIRECT_RSTEAL);
		} else {
			WRITE_ONCE(marble_p1_ext(p)->rwsem_flags, 0);
			if (i < steal_nr) {
				steal_pids[i] = steal_pids[--steal_nr];
				steal_pids[steal_nr] = 0;
			}
		}
		raw_spin_unlock_irqrestore(&steal_lock, flags);
		put_task_struct(p);
	}
	return count;
}

static const struct proc_ops gyr_ops = {
	.proc_open = gyr_open,
	.proc_read = seq_read,
	.proc_write = gyr_write,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

static struct proc_dir_entry *yopt_e, *ypid_e, *steal_e;
static bool gyr_hooks_on;

int game_yield_rwsem_init(struct proc_dir_entry *root)
{
	int ret;

	yopt_e = proc_create_data("yield_opt", 0660, root, &gyr_ops, (void *)GYR_YIELD_OPT);
	if (!yopt_e)
		return -ENOMEM;
	proc_set_user(yopt_e, GLOBAL_ROOT_UID, KGIDT_INIT(1000));

	ypid_e = proc_create_data("yield_pid", 0660, root, &gyr_ops, (void *)GYR_YIELD_PID);
	if (!ypid_e)
		goto err_yopt;
	proc_set_user(ypid_e, GLOBAL_ROOT_UID, KGIDT_INIT(1000));

	steal_e = proc_create_data("lock_stealing", 0660, root, &gyr_ops, (void *)GYR_LOCK_STEAL);
	if (!steal_e)
		goto err_ypid;
	proc_set_user(steal_e, GLOBAL_ROOT_UID, KGIDT_INIT(1000));

	ret = walt_register_yield_ops(&game_yield_ops);
	if (ret)
		goto err_steal;
	ret = register_trace_android_vh_rwsem_read_trylock_failed(game_rwsem_read_trylock_failed, NULL);
	if (ret) {
		walt_unregister_yield_ops(&game_yield_ops);
		goto err_steal;
	}
	gyr_hooks_on = true;
	return 0;

err_steal:
	proc_remove(steal_e);
	steal_e = NULL;
err_ypid:
	proc_remove(ypid_e);
	ypid_e = NULL;
err_yopt:
	proc_remove(yopt_e);
	yopt_e = NULL;
	return -ENOMEM;
}

void game_yield_rwsem_exit(void)
{
	if (gyr_hooks_on) {
		unregister_trace_android_vh_rwsem_read_trylock_failed(game_rwsem_read_trylock_failed, NULL);
		tracepoint_synchronize_unregister();
		walt_unregister_yield_ops(&game_yield_ops);
		gyr_hooks_on = false;
	}
	steal_clear_all();
	steal_e = ypid_e = yopt_e = NULL;
}
