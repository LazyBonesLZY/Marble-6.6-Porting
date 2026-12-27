// SPDX-License-Identifier: GPL-2.0-only
/* Marble: game_opt frame_sync ABI (Oplus 2024) and expiring native WALT hints. */
#include <linux/compat.h>
#include <linux/marble_sa.h>
#include <linux/module.h>
#include <linux/sched/cputime.h>
#include <linux/sched/signal.h>
#include <linux/sched/task.h>
#include <linux/workqueue.h>
#include "marble_game_qos.h"
#include "game_opt_internal.h"

struct frame_event { int mode, buffer; long start, end; char reserved[128]; };
struct frame_event32 { int mode, buffer, start, end; char reserved[128]; };
enum { PRODUCE, CONSUME, PREDICT, SYNC, PID, RENDER, HTB, STRATEGY, FPS,
       ED, ED_FRAME, ED_ARGS, TRACK, WINDOW, LOAD, TASKS, ED_FPS };
static const char * const entries[] = {
	"produce", "consume", "tl_pred", "sync_ctrl", "game_pid", "rt_info",
	"htb_enable", "htb_strategy", "target_fps", "ed_enable", "frame_produce",
	"ed_args", "flt_enable", "std_window_size", "frame_load", "tracked_tasks", "target_fps",
};
static const int default_ed_args[12] = { 10, 0, 0, 2, 4, 0, 3000, 5000, 8000, 4000, 12000, 2 };
static int ed_args[12] = { 10, 0, 0, 2, 4, 0, 3000, 5000, 8000, 4000, 12000, 2 };
static DEFINE_MUTEX(game_lock);
static struct proc_dir_entry *root;
static struct pid *owner, *render;
static struct frame_event events[3];
static bool seen[3], active, ready;
static unsigned int settings[ARRAY_SIZE(entries)] = { [FPS] = 120, [ED_FPS] = 120 };
static u64 started, runtime, until, last, busy, util;
static int game_bind(int nr, bool thread);
static void game_expire(struct work_struct *work);
static void game_watch_owner(struct work_struct *work);
static DECLARE_DELAYED_WORK(expiry, game_expire);
static DECLARE_DEFERRABLE_WORK(owner_watch, game_watch_owner);

static bool game_owner_alive(void)
{
	struct task_struct *p;
	bool alive;

	if (!owner)
		return false;
	rcu_read_lock();
	p = pid_task(owner, PIDTYPE_TGID);
	alive = p && p->signal && atomic_read(&p->signal->live) > 0;
	rcu_read_unlock();
	return alive;
}

static struct task_struct *game_task(void)
{
	struct task_struct *p = render ? get_pid_task(render, PIDTYPE_PID) : NULL;

	if (p && (task_tgid(p) != owner || !marble_sa_normal(p))) {
		put_task_struct(p);
		return NULL;
	}
	return p;
}

static void game_stop(void)
{
	struct task_struct *p = game_task();

	cancel_delayed_work(&expiry);
	if (p) {
		marble_sa_game_hint(p, 0, false);
		put_task_struct(p);
	}
	game_rt_task_clear_hints();
	active = false;
	marble_game_qos_stop();
}

static void game_expire(struct work_struct *work)
{
	mutex_lock(&game_lock);
	if (ready && owner && !game_owner_alive())
		game_bind(0, false);
	else if (ready && active) {
		u64 now = ktime_get_ns();

		/* A tick-based wakeup or a concurrent renewal can precede the
		 * nanosecond deadline. Never leave an active frame without expiry.
		 */
		if (now >= until)
			game_stop();
		else
			mod_delayed_work(system_wq, &expiry,
					 nsecs_to_jiffies(until - now) + 1);
	}
	mutex_unlock(&game_lock);
}

static void game_watch_owner(struct work_struct *work)
{
	mutex_lock(&game_lock);
	if (ready && owner) {
		if (!game_owner_alive())
			game_bind(0, false);
		else
			mod_delayed_work(system_power_efficient_wq, &owner_watch, HZ);
	}
	mutex_unlock(&game_lock);
}

static int game_bind(int nr, bool thread)
{
	struct pid *id = nr > 0 ? find_get_pid(nr) : NULL;
	struct task_struct *p = id ? get_pid_task(id, PIDTYPE_PID) : NULL;

	if (nr > 0 && (!p || !marble_sa_normal(p) ||
	    (thread ? task_tgid(p) != owner : !thread_group_leader(p)))) {
		if (p)
			put_task_struct(p);
		put_pid(id);
		return -EINVAL;
	}
	game_stop();
	put_pid(render);
	render = id;
	if (!thread) {
		put_pid(owner);
		owner = get_pid(id);
	}
	if (p)
		put_task_struct(p);
	memset(seen, 0, sizeof(seen));
	last = busy = util = 0;
	game_rt_task_on_bind(pid_nr(owner));
	game_cpu_load_on_bind(pid_nr(owner));
	game_yield_rwsem_on_bind(pid_nr(owner));
	game_frame_detect_on_bind(owner ? pid_vnr(owner) : 0, render ? pid_vnr(render) : 0);
	walt_cb_set_game_bypass(owner != NULL);
	if (ready && owner)
		mod_delayed_work(system_power_efficient_wq, &owner_watch, HZ);
	else
		cancel_delayed_work(&owner_watch);
	return 0;
}

bool game_opt_privileged(void)
{
	return mgq_privileged();
}

pid_t game_opt_current_tgid(void)
{
	return owner ? pid_vnr(owner) : 0;
}

unsigned int game_opt_target_fps(void)
{
	return settings[FPS];
}

/* Never derive a lease or a runtime from a userspace clock. */
static int game_frame(int type, struct frame_event *event, bool missed)
{
	struct task_struct *p = game_task();
	u64 now = ktime_get_ns(), period = NSEC_PER_SEC / settings[FPS];
	u64 delta, elapsed, run, window = settings[WINDOW] ?: period;
	bool late;

	if (!p)
		return -ESRCH;
	if (type == CONSUME && (!active || event->buffer != events[PRODUCE].buffer)) {
		put_task_struct(p);
		return -ESTALE;
	}
	run = task_sched_runtime(p);
	if (active && now > started && run >= runtime && settings[TRACK]) {
		elapsed = now - started;
		delta = min(run - runtime, elapsed);
		busy = div64_u64(delta * 100, elapsed);
		util = min_t(u64, 1024, div64_u64(delta * 1024, window));
	}
	seen[type] = true;
	events[type] = *event;
	if (type == CONSUME) {
		game_stop();
	} else {
		late = missed || (last && now > last + period && now - last < 4 * period);
		last = started = now;
		runtime = run;
		active = true;
		if (type == PREDICT)
			events[PRODUCE].buffer = event->buffer;
		until = now + period;
		if ((settings[HTB] && (!settings[STRATEGY] || late)) || (settings[ED] && late)) {
			game_rt_task_on_frame(p, until, late);
		} else {
			marble_sa_game_hint(p, 0, false);
			game_rt_task_clear_hints();
		}
		game_cpu_load_on_frame(period);
		game_yield_on_frame(period);
		game_frame_detect_on_frame(now, period, late);
		marble_game_qos_event(settings[ED] ? NSEC_PER_SEC / settings[ED_FPS] : period,
				      settings[ED] && late);
		mod_delayed_work(system_wq, &expiry, nsecs_to_jiffies(period) + 1);
	}
	put_task_struct(p);
	return 0;
}

void game_opt_on_external_frame(u64 ts_ns, int buffer, bool missed)
{
	struct frame_event e = { .mode = PRODUCE, .buffer = buffer, .start = (long)ts_ns };

	mutex_lock(&game_lock);
	if (ready && marble_walt_sa_ready() && owner)
		game_frame(PRODUCE, &e, missed);
	mutex_unlock(&game_lock);
}

static long game_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	struct frame_event event = {};
	unsigned int type = _IOC_NR(cmd);
	int ret;

	if (!mgq_privileged())
		return -EPERM;
	if (type > PREDICT)
		return -ENOTTY;
	if (cmd == _IOWR(0xdf, type, struct frame_event)) {
		if (copy_from_user(&event, (void __user *)arg, sizeof(event)))
			return -EFAULT;
	} else if (cmd == _IOWR(0xdf, type, struct frame_event32)) {
		struct frame_event32 c;

		if (copy_from_user(&c, (void __user *)arg, sizeof(c)))
			return -EFAULT;
		event.mode = c.mode;
		event.buffer = c.buffer;
		event.start = c.start;
		event.end = c.end;
	} else {
		return -ENOTTY;
	}
	if (type != PREDICT)
		event.mode = type;
	memset(event.reserved, 0, sizeof(event.reserved));
	mutex_lock(&game_lock);
	ret = ready && marble_walt_sa_ready() ? game_frame(type, &event, false) : -EAGAIN;
	mutex_unlock(&game_lock);
	return ret;
}

#ifdef CONFIG_COMPAT
static long game_compat(struct file *f, unsigned int cmd, unsigned long arg)
{
	return game_ioctl(f, cmd, (unsigned long)compat_ptr(arg));
}
#endif

static int game_show(struct seq_file *m, void *unused)
{
	unsigned long node = (unsigned long)m->private;
	struct task_struct *p;
	char comm[TASK_COMM_LEN];

	if (!mgq_privileged())
		return -EPERM;
	mutex_lock(&game_lock);
	if (owner && !game_owner_alive())
		game_bind(0, false);
	p = game_task();
	if (node <= PREDICT) {
		struct frame_event *e = &events[node];

		if (seen[node] && node == PREDICT)
			seq_printf(m, "%ld:%ld:%d:%d\n", e->start, e->end, e->buffer, e->mode);
		else if (seen[node])
			seq_printf(m, "%d;%ld\n", e->buffer, e->start);
	} else if (node == PID) {
		seq_printf(m, "game_pid=%d\n", owner ? pid_vnr(owner) : -1);
	} else if (node == RENDER || node == TASKS) {
		if (p)
			seq_printf(m, "comm=%-16s  pid=%-6d\n", get_task_comm(comm, p), task_pid_vnr(p));
	} else if (node == LOAD) {
		if (settings[TRACK] && p)
			seq_printf(m, "%llu %llu\n", busy, util);
	} else if (node == ED_ARGS) {
		int i;

		for (i = 0; i < ARRAY_SIZE(ed_args); i++)
			seq_printf(m, "%d%s", ed_args[i],
				   i == ARRAY_SIZE(ed_args) - 1 ? "\n" : " ");
	} else {
		seq_printf(m, "%u\n", settings[node] ?: (node == WINDOW ? 1000000000U / settings[FPS] : 0));
	}
	if (p)
		put_task_struct(p);
	mutex_unlock(&game_lock);
	return 0;
}

static int game_open(struct inode *inode, struct file *file)
{
	return single_open(file, game_show, pde_data(inode));
}

static ssize_t game_write(struct file *f, const char __user *buf, size_t n, loff_t *pos)
{
	unsigned long node = (unsigned long)pde_data(file_inode(f));
	char data[96], tail;
	int v, ret = 0;

	if (!mgq_privileged())
		return -EPERM;
	if (!n || n >= sizeof(data))
		return -EINVAL;
	if (copy_from_user(data, buf, n))
		return -EFAULT;
	data[n] = 0;
	if (memchr(data, 0, n))
		return -EINVAL;
	mutex_lock(&game_lock);
	if (!ready || !marble_walt_sa_ready()) {
		ret = -EAGAIN;
	} else if (node == ED_FRAME) {
		struct frame_event e = {};
		int fps, threshold;

		if (sscanf(data, "%ld %d %d %d %c", &e.start, &e.buffer, &fps, &threshold, &tail) != 4 ||
		    fps < 0 || fps > 480 || threshold < 0 || threshold > 240)
			ret = -EINVAL;
		else if (settings[ED])
			ret = game_frame(PRODUCE, &e, fps + threshold < settings[ED_FPS]);
		else
			ret = -EAGAIN;
	} else if (node == ED_ARGS) {
		int parsed[12];
		char *s = strim(data);

		if (!strcmp(s, "-1")) {
			memcpy(ed_args, default_ed_args, sizeof(ed_args));
		} else if (sscanf(s, "%d %d %d %d %d %d %d %d %d %d %d %d",
				  &parsed[0], &parsed[1], &parsed[2], &parsed[3],
				  &parsed[4], &parsed[5], &parsed[6], &parsed[7],
				  &parsed[8], &parsed[9], &parsed[10], &parsed[11]) == 12) {
			memcpy(ed_args, parsed, sizeof(ed_args));
		} else {
			ret = -EINVAL;
		}
	} else if (kstrtoint(strim(data), 10, &v)) {
		ret = -EINVAL;
	} else if (node == PID || node == RENDER) {
		ret = game_bind(v, node == RENDER);
	} else if (node <= SYNC || node == LOAD || node == TASKS) {
		ret = -EPERM;
	} else if ((node == WINDOW && (!v || (v >= 1000000 && v <= 100000000))) ||
		   ((node == FPS || node == ED_FPS) && v >= 30 && v <= 240) ||
		   ((node == HTB || node == STRATEGY || node == ED || node == TRACK) && (v == 0 || v == 1))) {
		game_stop();
		settings[node] = v;
		last = busy = util = 0;
	} else {
		ret = -EINVAL;
	}
	mutex_unlock(&game_lock);
	return ret ? ret : n;
}

static const struct proc_ops sync_ops = {
	.proc_ioctl = game_ioctl,
#ifdef CONFIG_COMPAT
	.proc_compat_ioctl = game_compat,
#endif
};
static const struct proc_ops game_ops = {
	.proc_open = game_open, .proc_read = seq_read, .proc_write = game_write,
	.proc_lseek = seq_lseek, .proc_release = single_release,
};

/* GEAS depends on game_opt, not vice versa. Its module reference pins
 * the parent until geas_cleanup has removed and drained this child.
 */
struct proc_dir_entry *marble_game_create_geas(const struct proc_ops *ops)
{
	struct proc_dir_entry *entry;

	if (!root)
		return NULL;
	entry = proc_create("geas_assist", 0660, root, ops);
	if (entry)
		proc_set_user(entry, GLOBAL_ROOT_UID, KGIDT_INIT(1000));
	return entry;
}
EXPORT_SYMBOL_GPL(marble_game_create_geas);

static void game_remove_root(void)
{
	if (root) {
		proc_remove(root);
		root = NULL;
	}
}

static void game_cleanup(void)
{
	mutex_lock(&game_lock);
	ready = false;
	mutex_unlock(&game_lock);
	game_remove_root();
	cancel_delayed_work_sync(&expiry);
	cancel_delayed_work_sync(&owner_watch);
	mutex_lock(&game_lock);
	game_bind(0, false);
	mutex_unlock(&game_lock);
	cancel_delayed_work_sync(&expiry);
	game_frame_detect_exit();
	game_yield_rwsem_exit();
	game_cpu_load_exit();
	game_rt_task_exit();
	marble_game_qos_exit();
}

static int __init game_init(void)
{
	struct proc_dir_entry *frame, *boost, *early, *load, *dir, *node;
	int i, ret = -ENOMEM;

	root = proc_mkdir("game_opt", NULL);
	if (!root)
		return ret;
	frame = proc_mkdir("frame_sync", root);
	boost = proc_mkdir("task_boost", root);
	early = proc_mkdir("early_detect", root);
	load = proc_mkdir("frame_load_track", root);
	if (!frame || !boost || !early || !load)
		goto fail;
	for (i = 0; i < ARRAY_SIZE(entries); i++) {
		dir = i <= SYNC ? frame : i <= RENDER ? root : i <= FPS ? boost :
			i <= ED_ARGS || i == ED_FPS ? early : load;
		node = proc_create_data(entries[i], i < SYNC || i == LOAD || i == TASKS ? 0440 : 0660,
					dir, i == SYNC ? &sync_ops : &game_ops, (void *)(unsigned long)i);
		if (!node)
			goto fail;
		proc_set_user(node, GLOBAL_ROOT_UID, KGIDT_INIT(1000));
	}
	ret = marble_game_qos_init(root, early);
	if (ret)
		goto fail;
	ret = game_rt_task_init(root);
	if (ret)
		goto fail_qos;
	ret = game_cpu_load_init(root, boost);
	if (ret)
		goto fail_rt;
	ret = game_yield_rwsem_init(root);
	if (ret)
		goto fail_cl;
	ret = game_frame_detect_init(root);
	if (ret)
		goto fail_yr;
	mutex_lock(&game_lock);
	ready = true;
	mutex_unlock(&game_lock);
	return 0;
fail_yr:
	game_remove_root();
	game_yield_rwsem_exit();
fail_cl:
	game_remove_root();
	game_cpu_load_exit();
fail_rt:
	game_remove_root();
	game_rt_task_exit();
fail_qos:
	game_remove_root();
	marble_game_qos_exit();
fail:
	game_remove_root();
	return ret;
}
module_init(game_init);
module_exit(game_cleanup);
MODULE_SOFTDEP("pre: sched-walt oplus_bsp_sched_assist oplus_bsp_frame_boost");
MODULE_LICENSE("GPL");
