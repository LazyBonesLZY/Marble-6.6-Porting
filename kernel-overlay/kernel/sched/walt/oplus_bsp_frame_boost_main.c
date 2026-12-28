// SPDX-License-Identifier: GPL-2.0-only
/*
 * Marble frame events for WALT. ABI and stage timings derived from Oplus
 * cpu/uad/ua_ioctl and cpu/sched/frame_boost (Copyright 2020-2025 Oplus).
 * No private task extensions, cpufreq governor or second scheduler here.
 */
#include <linux/compat.h>
#include <linux/cred.h>
#include <linux/hrtimer.h>
#include <linux/marble_sa.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pid.h>
#include <linux/proc_fs.h>
#include <linux/sched/clock.h>
#include <linux/sched/cputime.h>
#include <linux/sched/signal.h>
#include <linux/sched/topology.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/topology.h>
#include <linux/uaccess.h>
#include <linux/workqueue.h>
#include "fbg_internal.h"

struct ua_info_data {
	int status;
	unsigned long frame_prev_util_scale, frame_curr_util_scale;
};

struct ofb_ctrl_data {
	pid_t pid, tid, hwtid1, hwtid2;
	int stage;
	__aligned_s64 vsyncNs;
	int capacity_need;
	union { int related_width, data; } m_rtg1;
	union { int related_depth, frame_buffer_count, group_id; } m_rtg;
};

#define MAX_KEY_THREAD_NUM	20
struct ofb_key_thread_info {
	pid_t tid[MAX_KEY_THREAD_NUM];
	unsigned int thread_num, add;
};

struct ofb_frame_util_info {
	unsigned long frame_scale;
	unsigned int frame_busy;
};

#define CPU_CTRL_SET_UA_STATUS	_IOWR('o', 1, struct ua_info_data)
#define CPU_CTRL_GET_UTIL_INFO	_IOR('o', 2, struct ua_info_data)
#define CMD_ID_SET_FPS		_IOWR(0xde, 1, struct ofb_ctrl_data)
#define CMD_ID_BOOST_HIT	_IOWR(0xde, 2, struct ofb_ctrl_data)
#define CMD_ID_END_FRAME	_IOWR(0xde, 3, struct ofb_ctrl_data)
#define CMD_ID_SF_FRAME_MISSED	_IOWR(0xde, 4, struct ofb_ctrl_data)
#define CMD_ID_SF_COMPOSE_HINT	_IOWR(0xde, 5, struct ofb_ctrl_data)
#define CMD_ID_IS_HWUI_RT	_IOWR(0xde, 6, struct ofb_ctrl_data)
#define CMD_ID_SET_TASK_TAGGING	_IOWR(0xde, 7, struct ofb_ctrl_data)
#define CMD_ID_SET_SF_MSG_TRANS	_IOWR(0xde, 8, struct ofb_ctrl_data)
#define CMD_ID_RELATED_SCHED_CONFIG _IOWR(0xde, 9, struct ofb_ctrl_data)
#define CMD_ID_BOOST_STUNE	_IOWR(0xde, 10, struct ofb_stune_data)
#define CMD_ID_BOOST_STUNE_GPU	_IOWR(0xde, 11, struct ofb_stune_data)
#define CMD_ID_SET_TASK_PREFERED_CLUSTER _IOWR(0xdf, 1, struct ofb_ctrl_cluster)
#define CMD_ID_ADD_TASK_TO_GROUP _IOWR(0xdf, 2, struct ofb_key_thread_info)
#define CMD_ID_NOTIFY_FRAME_START _IOWR(0xdf, 3, struct ofb_frame_util_info)
#define GPU_BOOST_HINT_START	100
#define GPU_BOOST_HINT_END	101
#ifdef CONFIG_COMPAT
#define CPU_CTRL_SET_UA_STATUS32 _IOWR('o', 1, u32[3])
#define CPU_CTRL_GET_UTIL_INFO32 _IOR('o', 2, u32[3])
#define CMD_ID_NOTIFY_FRAME_START32 _IOWR(0xdf, 3, u32[2])
#endif

enum ofb_stage {
	BOOST_FRAME_START = 200, BOOST_MOVE_FG, BOOST_MOVE_BG,
	BOOST_OBTAIN_VIEW, BOOST_FRAME_END,
	BOOST_INPUT_TIMEOUT = 206, BOOST_ANIMATION_TIMEOUT,
	BOOST_INSETS_ANIMATION_TIMEOUT, BOOST_TRAVERSAL_TIMEOUT,
	BOOST_COMMIT_TIMEOUT, FRAME_BOOST_END, BOOST_FRAME_TIMEOUT,
	BOOST_SET_RENDER_THREAD, BOOST_ADD_FRAME_TASK,
	BOOST_MSG_TRANS_START = 214, BOOST_CLIENT_COMPOSITION = 215,
	BOOST_SF_EXECUTE = 216, BOOST_RT_QBUF_END = 218,
	BOOST_TD_APP_NOTIFY = 219,
	BOOST_MOVE_FG_IMS = 400, BOOST_ADD_FRAME_TASK_IMS, BOOST_INPUT_START,
	BOOST_STAGE_VSYNC_TO_INPUT = 501, BOOST_STAGE_INPUT,
	BOOST_STAGE_ANIMATION, BOOST_STAGE_TRAVERSAL, BOOST_STAGE_DO_FRAME_END,
};

#define CFBT_MAX_THREAD_NUM	128
#define CFBT_MAX_GROUP_NUM	8
#define MAX_FRAME_STAGE_NUM	12
#define CFBT_MAGIC		0xf0
#define CFBT_VERSION		20241219
#define CAMERA_FRAME_INTERVAL	(80ULL * NSEC_PER_MSEC)

struct cfbt_struct {
	struct { int version, ts, ret, stat_bits; } header;
	int tag, scene, frame_id, uframeid, stage, timeout, enhance, fps;
	int tids[CFBT_MAX_THREAD_NUM];
	int tid_count;
};

enum cfbt_cmd_id {
	CFBT_START, CFBT_END, CFBT_REQUEST_FRAME_ID, CFBT_SET_STAGE,
	CFBT_ADD_STAGE_TID, CFBT_REMOVE_STAGE_TID, CFBT_FRAME_START,
	CFBT_FRAME_END, CFBT_ADD_TIDS, CFBT_REMOVE_TIDS,
	CFBT_NOTIFY_USER_RESCUE, CFBT_NOTIFY_STOP_USER_RESCUE, CFBT_NOTIFY_ERR,
};

static_assert(sizeof(struct ofb_ctrl_data) == 48);
static_assert(offsetof(struct ofb_ctrl_data, vsyncNs) == 24);
static_assert(sizeof(struct ofb_key_thread_info) == 88);
static_assert(sizeof(struct cfbt_struct) == 564);

/* One membership bitmap per pid. OFB groups are exclusive, camera pipeline
 * frames may overlap one another and OFB. The common pool votes on all live
 * camera frames. Never index a group or shift a bit before validating its ID.
 */
enum fb_id {
	CFBT_BASE = MAX_NUM_FBG_ID, CFBT_COMMON = CFBT_BASE + CFBT_MAX_GROUP_NUM,
	FB_NR,
};

#define OFB_MASK	GENMASK(MAX_NUM_FBG_ID - 1, SF_FRAME_GROUP_ID)
#define CFBT_MASK	GENMASK(CFBT_COMMON, CFBT_BASE)
#define DEFAULT_PERIOD	16666667ULL
#define MAX_HINT_NS	(50ULL * NSEC_PER_MSEC)

struct fb_vote {
	u64 until;
	bool rescue;
};

struct fb_task {
	struct list_head node;
	struct pid *pid;
	unsigned long groups;
	u64 runtime;
	struct fb_vote applied;
};

struct ofb_group {
	struct fb_task *ui, *render;
	u64 period, start, until, half_at, step_at;
	u64 exec, scale, prev_scale;
	u32 busy;
	int step;
	int related_depth, related_width;
	bool rescue, obtain_view;
};

struct cfbt_frame {
	u64 expires, start, normal_until, frame_at, stage_at, stage_start;
	u64 elapsed[MAX_FRAME_STAGE_NUM];
	int stage, uframeid;
	u64 user_at;
};

static struct {
	struct pid *owner;
	struct cfbt_frame frames[CFBT_MAX_GROUP_NUM];
	unsigned int cursor;
	bool enabled, suspended, debug;
	int rescue[3];
	int util_down;
	bool select_opt;
	bool cx_opt_enable;
	bool cx_voting_running;
	u32 cx_vote_starts, cx_vote_stops;
	u64 interval;
	u64 samples[8][MAX_FRAME_STAGE_NUM];
	unsigned int index, count, stages;
} cfbt = {
	.rescue = { 1, 512, 512 },
	.util_down = 1024,
	.stages = 4,
};

static DEFINE_MUTEX(cfbt_cx_lock);
static int (*cfbt_cx_voter)(int enable, int period_ms);
static unsigned long fbg_ua_status_bits;

static void cfbt_cx_stop_locked(void)
{
	int ret;

	mutex_lock(&cfbt_cx_lock);
	if (cfbt.cx_voting_running) {
		ret = cfbt_cx_voter ? cfbt_cx_voter(0, 0) : 0;
		if (!ret) {
			cfbt.cx_voting_running = false;
			cfbt.cx_vote_stops++;
		}
	}
	mutex_unlock(&cfbt_cx_lock);
}

static void cfbt_cx_start_locked(int period_ms)
{
	int ret;

	if (!cfbt.cx_opt_enable)
		return;
	mutex_lock(&cfbt_cx_lock);
	if (!cfbt.cx_voting_running) {
		ret = cfbt_cx_voter ? cfbt_cx_voter(1, period_ms) : 0;
		if (!ret) {
			cfbt.cx_voting_running = true;
			cfbt.cx_vote_starts++;
		}
	}
	mutex_unlock(&cfbt_cx_lock);
}

int cfbt_register_cx_voter(int (*fn)(int enable, int period_ms))
{
	int ret = 0;

	if (!fn)
		return -EINVAL;
	mutex_lock(&cfbt_cx_lock);
	if (cfbt_cx_voter)
		ret = -EBUSY;
	else
		cfbt_cx_voter = fn;
	mutex_unlock(&cfbt_cx_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(cfbt_register_cx_voter);

void cfbt_unregister_cx_voter(int (*fn)(int enable, int period_ms))
{
	mutex_lock(&cfbt_cx_lock);
	if (cfbt_cx_voter == fn) {
		if (cfbt.cx_voting_running) {
			fn(0, 0);
			cfbt.cx_voting_running = false;
			cfbt.cx_vote_stops++;
		}
		cfbt_cx_voter = NULL;
	}
	mutex_unlock(&cfbt_cx_lock);
}
EXPORT_SYMBOL_GPL(cfbt_unregister_cx_voter);

static DEFINE_MUTEX(fb_lock);
static LIST_HEAD(fb_tasks);
static struct ofb_group groups[MAX_NUM_FBG_ID];
static struct fb_vote votes[FB_NR];
static struct hrtimer fb_timer;

static void cfbt_clear_select_opt(unsigned long mask)
{
	struct fb_task *t;

	list_for_each_entry(t, &fb_tasks, node) {
		if (t->groups & mask) {
			struct task_struct *p = get_pid_task(t->pid, PIDTYPE_PID);

			if (p) {
				marble_sa_set_pref_cluster(p, -1);
				put_task_struct(p);
			}
		}
	}
}
static bool publishing, rescan, stopping;
static int last_app;

bool fb_system(void)
{
	return uid_eq(current_uid(), GLOBAL_ROOT_UID) ||
	       uid_eq(current_uid(), KUIDT_INIT(1000));
}

static bool fb_alive(struct pid *id)
{
	struct task_struct *p;
	bool alive;

	rcu_read_lock();
	p = pid_task(id, PIDTYPE_PID);
	alive = p && !(READ_ONCE(p->flags) & PF_EXITING);
	rcu_read_unlock();
	return alive;
}

/* fb_lock protects membership and accounting. Records with no membership
 * are reaped by the sole publisher, after the final WALT withdrawal.
 */
static struct fb_task *fb_find(struct pid *pid)
{
	struct fb_task *t;

	list_for_each_entry(t, &fb_tasks, node)
		if (t->pid == pid)
			return t;
	return NULL;
}

static struct fb_task *fb_resolve(int tid, struct pid *tgid, bool leader)
{
	struct fb_task *t;
	struct task_struct *p;
	struct pid *pid;
	int ret = -ESRCH;

	if (tid <= 0)
		return ERR_PTR(-EINVAL);
	pid = find_get_pid(tid);
	p = get_pid_task(pid, PIDTYPE_PID);
	if (!p)
		goto out;
	if (!pid_alive(p) || (READ_ONCE(p->flags) & (PF_EXITING | PF_KTHREAD)))
		goto put;
	ret = -EPERM;
	{
		bool uid_ok = fb_system();

		if (!uid_ok) {
			rcu_read_lock();
			uid_ok = uid_eq(task_uid(p), current_uid());
			rcu_read_unlock();
		}
		if ((tgid && task_tgid(p) != tgid) || (leader && !thread_group_leader(p)) ||
		    !uid_ok)
			goto put;
	}
	put_task_struct(p);
	t = fb_find(pid);
	if (t) {
		put_pid(pid);
		return t;
	}
	t = kzalloc(sizeof(*t), GFP_KERNEL);
	if (!t) {
		ret = -ENOMEM;
		goto out;
	}
	t->pid = pid;
	list_add_tail(&t->node, &fb_tasks);
	return t;
put:
	put_task_struct(p);
out:
	put_pid(pid);
	return ERR_PTR(ret);
}

static void fb_detach(unsigned long mask)
{
	struct fb_task *t;

	list_for_each_entry(t, &fb_tasks, node)
		t->groups &= ~mask;
}

/* Sample real scheduler execution, not frame wall time. Scale each delta by
 * capacity and frequency at the sample point. No rq or task is pinned across
 * samples; a new member starts at its own current runtime.
 */
static void ofb_sample(struct ofb_group *g, struct fb_task *t, bool baseline)
{
	struct task_struct *p = get_pid_task(t->pid, PIDTYPE_PID);
	u64 runtime, delta, capacity;
	int cpu;

	if (!p)
		return;
	runtime = task_sched_runtime(p);
	cpu = task_cpu(p);
	put_task_struct(p);
	if (!baseline && runtime > t->runtime) {
		delta = runtime - t->runtime;
		capacity = arch_scale_cpu_capacity(cpu) * arch_scale_freq_capacity(cpu);
		g->exec += delta;
		g->scale += (delta * capacity) >> (2 * SCHED_CAPACITY_SHIFT);
	}
	t->runtime = runtime;
}

static void ofb_sample_group(int id, bool baseline)
{
	struct fb_task *t;

	list_for_each_entry(t, &fb_tasks, node)
		if (t->groups & BIT(id))
			ofb_sample(&groups[id], t, baseline);
}

static void ofb_finish(int id, u64 now)
{
	struct ofb_group *g = &groups[id];

	if (!g->start)
		return;
	ofb_sample_group(id, false);
	g->busy = min_t(u64, 100, div64_u64(g->exec * 100, max_t(u64, 1, now - g->start)));
	g->prev_scale = g->scale;
	g->exec = g->scale = g->start = g->until = 0;
	g->step_at = g->half_at = 0;
	g->step = 0;
	g->rescue = false;
	g->obtain_view = false;
}

static void ofb_start(int id, u64 now)
{
	struct ofb_group *g = &groups[id];

	if (g->start)
		ofb_finish(id, now);
	else
		ofb_sample_group(id, true);
	g->start = now;
	g->until = now + min(g->period, MAX_HINT_NS);
	if (id >= MULTI_FBG_ID)
		last_app = id;
}

static void ofb_release(int id)
{
	fb_detach(BIT(id));
	groups[id] = (struct ofb_group){ .period = DEFAULT_PERIOD };
	if (last_app == id)
		last_app = 0;
}

/* Validate the entire batch before mutating any membership. */
static int fb_members(int id, const int *tids, int count, bool add, struct pid *tgid)
{
	struct fb_task **batch, *t;
	int limit = id >= CFBT_BASE ? CFBT_MAX_THREAD_NUM : MAX_KEY_THREAD_NUM;
	int i, j, nr = 0, to_add = 0, ret = 0;

	if (count < 1 || count > limit)
		return -EINVAL;
	list_for_each_entry(t, &fb_tasks, node)
		if (t->groups & BIT(id))
			nr++;
	batch = kcalloc(count, sizeof(*batch), GFP_KERNEL);
	if (!batch)
		return -ENOMEM;
	for (i = 0; i < count; i++) {
		t = fb_resolve(tids[i], tgid, false);
		if (IS_ERR(t)) {
			ret = PTR_ERR(t);
			goto out;
		}
		if (add && id < CFBT_BASE && (t->groups & (OFB_MASK & ~BIT(id)))) {
			ret = -EEXIST;
			goto out;
		}
		if (!add && !(t->groups & BIT(id))) {
			ret = -ENOENT;
			goto out;
		}
		if (!add && id < CFBT_BASE && (groups[id].ui == t || groups[id].render == t)) {
			ret = -EBUSY;
			goto out;
		}
		for (j = 0; j < i; j++) {
			if (t == batch[j]) {
				ret = -EINVAL;
				goto out;
			}
		}
		if (add && !(t->groups & BIT(id)))
			to_add++;
		batch[i] = t;
	}
	if (add && nr + to_add > limit) {
		ret = -ENOSPC;
		goto out;
	}
	for (i = 0; i < count; i++) {
		t = batch[i];
		if (add && (t->groups & BIT(id)))
			continue;
		if (id < CFBT_BASE && groups[id].start)
			ofb_sample(&groups[id], t, add);
		if (add)
			t->groups |= BIT(id);
		else
			t->groups &= ~BIT(id);
	}
	if (id == GAME_FRAME_GROUP_ID && !add && nr == count)
		ofb_release(id);
out:
	kfree(batch);
	return ret;
}

static int ofb_render(int id, int tid)
{
	struct ofb_group *g = &groups[id];
	struct fb_task *t;

	if (!g->ui)
		return -ENOENT;
	t = fb_resolve(tid, g->ui->pid, false);
	if (IS_ERR(t))
		return PTR_ERR(t);
	if (t == g->ui || (t->groups & OFB_MASK & ~BIT(id)))
		return -EINVAL;
	if (g->render == t)
		return 0;
	if (g->render) {
		if (g->start)
			ofb_sample(g, g->render, false);
		g->render->groups &= ~BIT(id);
	}
	if (g->start && !(t->groups & BIT(id)))
		ofb_sample(g, t, true);
	g->render = t;
	t->groups |= BIT(id);
	return 0;
}

static int ofb_bind(int id, int pid, int tid)
{
	struct fb_task *ui, *render = NULL;
	struct ofb_group *g = &groups[id];

	ui = fb_resolve(pid, NULL, true);
	if (IS_ERR(ui))
		return PTR_ERR(ui);
	if (ui->groups & OFB_MASK & ~BIT(id))
		return -EBUSY;
	/* A foreground app can announce RenderThread later on ctrl. */
	if (tid && tid != pid) {
		render = fb_resolve(tid, ui->pid, false);
		if (IS_ERR(render))
			return PTR_ERR(render);
		if (render->groups & OFB_MASK & ~BIT(id))
			return -EBUSY;
	}
	ofb_release(id);
	g->ui = ui;
	ui->groups |= BIT(id);
	g->render = render;
	if (render)
		render->groups |= BIT(id);
	return id;
}

static int ofb_system(struct ofb_ctrl_data *d)
{
	int id = d->m_rtg.group_id;
	bool ims = d->stage == BOOST_MOVE_FG_IMS || d->stage == BOOST_ADD_FRAME_TASK_IMS;
	int ret;

	if (ims)
		id = INPUTMETHOD_FRAME_GROUP_ID;
	else if (!id)
		id = MULTI_FBG_ID + 1; /* single RTG */
	else if (id == -1 && d->stage == BOOST_MOVE_FG) {
		for (id = MULTI_FBG_ID; id < MAX_NUM_FBG_ID; id++)
			if (!groups[id].ui)
				break;
		if (id == MAX_NUM_FBG_ID)
			return -ENOSPC;
	} else if (id < MULTI_FBG_ID || id >= MAX_NUM_FBG_ID) {
		return -EINVAL;
	} else if (!groups[id].ui && !(d->stage == BOOST_MOVE_FG && d->pid != -1 && d->tid != -1)) {
		if ((d->stage == BOOST_ADD_FRAME_TASK || d->stage == BOOST_ADD_FRAME_TASK_IMS) &&
		    d->capacity_need == 0)
			return 0;
		return -ENOENT;
	}

	switch (d->stage) {
	case BOOST_MOVE_FG:
	case BOOST_MOVE_FG_IMS:
		if (d->pid != -1 && d->tid != -1)
			return ofb_bind(id, d->pid, d->tid);
		fallthrough;
	case BOOST_MOVE_BG:
		if (!groups[id].ui)
			return -ENOENT;
		if (d->pid > 0 && d->pid != pid_vnr(groups[id].ui->pid))
			return -ESTALE;
		ofb_release(id);
		return id;
	case BOOST_ADD_FRAME_TASK:
	case BOOST_ADD_FRAME_TASK_IMS:
		if (d->capacity_need != 0 && d->capacity_need != 1)
			return -EINVAL;
		if (!groups[id].ui || d->pid != pid_vnr(groups[id].ui->pid))
			return d->capacity_need == 0 ? 0 : -ESRCH;
		ret = fb_members(id, &d->tid, 1, d->capacity_need, groups[id].ui->pid);
		if (d->capacity_need == 0 && ret == -ENOENT)
			return 0;
		/*
		 * ColorOS libSchedAssistExtImpl::ofbCfgFrameTask checks
		 * ioctl() == 0 on success (any non-zero return logs stale TLS
		 * errno and returns false). Return 0 on success, not group id.
		 */
		return ret;
	default:
		return -EOPNOTSUPP;
	}
}

static int ofb_sf(struct ofb_ctrl_data *d, u64 now)
{
	struct ofb_group *g = &groups[SF_FRAME_GROUP_ID];
	int ret;

	if (!fb_system() && d->pid != task_tgid_vnr(current) &&
	    !(d->stage == BOOST_MSG_TRANS_START && g->ui && g->ui->pid == task_tgid(current)))
		return -EPERM;
	if (d->stage == BOOST_SF_EXECUTE) {
		if (d->pid == d->tid) {
			ret = ofb_bind(SF_FRAME_GROUP_ID, d->pid, 0);
			return ret < 0 ? ret : 0;
		}
		if (!g->ui || (d->pid && pid_vnr(g->ui->pid) != d->pid))
			return -ESRCH;
		return ofb_render(SF_FRAME_GROUP_ID, d->tid);
	}
	if (d->stage == BOOST_MSG_TRANS_START) {
		if (g->ui && (!d->pid || pid_vnr(g->ui->pid) == d->pid))
			ofb_start(SF_FRAME_GROUP_ID, now);
		return 0;
	}
	if (d->stage == BOOST_CLIENT_COMPOSITION) {
		int gpu_on = (d->capacity_need > 0 || d->m_rtg1.data > 0 ||
			      d->m_rtg.frame_buffer_count > 0) ? 1 : 0;

		fbg_freq_set_sf_gpu(gpu_on);
		if (gpu_on && g->ui && !g->start)
			ofb_start(SF_FRAME_GROUP_ID, now);
		return 0;
	}
	if (d->stage == BOOST_RT_QBUF_END && g->ui && g->start) {
		ofb_sample_group(SF_FRAME_GROUP_ID, false);
		return 0;
	}
	if (d->stage == BOOST_TD_APP_NOTIFY && g->ui && !g->start) {
		ofb_start(SF_FRAME_GROUP_ID, now);
		return 0;
	}
	return 0;
}

static int ofb_caller(void)
{
	struct fb_task *t = fb_find(task_tgid(current));
	unsigned long mask;

	if (!t)
		t = fb_find(task_pid(current));
	mask = t ? t->groups & OFB_MASK : 0;
	return mask ? __ffs(mask) : 0;
}

static int ofb_app(unsigned int cmd, struct ofb_ctrl_data *d, u64 now)
{
	struct ofb_group *g;
	int id = ofb_caller();
	int stage = cmd == CMD_ID_END_FRAME ? FRAME_BOOST_END : d->stage;

	/* Match OPlus frame_ioctl.c: touch-driven app notify succeeds pre-enrollment. */
	if (cmd == CMD_ID_BOOST_HIT && stage == BOOST_TD_APP_NOTIFY) {
		if (id >= MULTI_FBG_ID && id < MAX_NUM_FBG_ID && !groups[id].start)
			ofb_start(id, now);
		return 0;
	}
	/* Only sys_ctrl can enroll a process. A delegated VSYNC or FPS update
	 * from the system dispatcher may target an enrolled app; unenrolled
	 * self-calls to CMD_ID_SET_FPS return 0 to match donor frame_ioctl.c.
	 */
	if (cmd == CMD_ID_BOOST_HIT && stage == BOOST_STAGE_VSYNC_TO_INPUT &&
	    fb_system() && d->pid != task_tgid_vnr(current)) {
		for (id = MULTI_FBG_ID; id < MAX_NUM_FBG_ID; id++)
			if (groups[id].ui && pid_vnr(groups[id].ui->pid) == d->pid)
				break;
		if (id == MAX_NUM_FBG_ID)
			return -ESRCH;
	} else if (cmd == CMD_ID_SET_FPS && fb_system() && d->pid != task_tgid_vnr(current)) {
		if (d->vsyncNs < NSEC_PER_SEC / 144 || d->vsyncNs > NSEC_PER_SEC)
			return -ERANGE;
		for (id = MULTI_FBG_ID; id < MAX_NUM_FBG_ID; id++)
			if (groups[id].ui && pid_vnr(groups[id].ui->pid) == d->pid)
				break;
		if (id == MAX_NUM_FBG_ID)
			return 0;
		groups[id].period = d->vsyncNs;
		return 0;
	} else if (d->pid != task_tgid_vnr(current)) {
		return -EPERM;
	} else if (!id) {
		if (cmd == CMD_ID_SET_FPS) {
			if (d->vsyncNs < NSEC_PER_SEC / 144 || d->vsyncNs > NSEC_PER_SEC)
				return -ERANGE;
			return 0;
		}
		return -EPERM;
	} else if (cmd != CMD_ID_SET_FPS &&
		   d->pid != task_pid_vnr(current) && d->tid != task_pid_vnr(current)) {
		return -EPERM;
	}
	g = &groups[id];
	if (cmd == CMD_ID_SET_FPS) {
		if (d->vsyncNs < NSEC_PER_SEC / 144 || d->vsyncNs > NSEC_PER_SEC)
			return -ERANGE;
		g->period = d->vsyncNs;
		return 0;
	}
	if (id < MULTI_FBG_ID && !(id == INPUTMETHOD_FRAME_GROUP_ID &&
	    (stage == BOOST_INPUT_START || stage == FRAME_BOOST_END)))
		return -EPERM;
	switch (stage) {
	case BOOST_SET_RENDER_THREAD:
		return ofb_render(id, d->tid);
	case BOOST_FRAME_START:
	case BOOST_INPUT_START:
		ofb_start(id, now);
		g->rescue = stage == BOOST_INPUT_START;
		break;
	case FRAME_BOOST_END:
	case BOOST_FRAME_END:
		if (!g->start)
			return -ENOENT;
		ofb_finish(id, now);
		break;
	case BOOST_OBTAIN_VIEW:
		if (!g->start)
			ofb_start(id, now);
		g->obtain_view = true;
		g->rescue = true;
		break;
	case BOOST_STAGE_VSYNC_TO_INPUT:
		if (!g->start)
			ofb_start(id, now);
		g->half_at = now + g->period / 2;
		g->step = stage;
		break;
	case BOOST_STAGE_INPUT:
	case BOOST_STAGE_ANIMATION:
	case BOOST_STAGE_TRAVERSAL:
		if (!g->start)
			return -ENOENT;
		g->step = stage;
		g->step_at = now + (stage == BOOST_STAGE_INPUT ? 3 : 4) * NSEC_PER_MSEC;
		break;
	case BOOST_STAGE_DO_FRAME_END:
		if (!g->start)
			return -ENOENT;
		g->step_at = g->half_at = 0;
		g->step = stage;
		g->rescue = false;
		break;
	case BOOST_RT_QBUF_END:
		if (g->start)
			ofb_sample_group(id, false);
		break;
	case BOOST_INPUT_TIMEOUT ... BOOST_COMMIT_TIMEOUT:
	case BOOST_FRAME_TIMEOUT:
		if (!g->start)
			return -ENOENT;
		g->rescue = true;
		break;
	default:
		return -EOPNOTSUPP;
	}
	return 0;
}

static int ofb_game_start(struct ofb_frame_util_info *info, u64 now)
{
	struct ofb_group *g = &groups[GAME_FRAME_GROUP_ID];
	struct fb_task *t;

	list_for_each_entry(t, &fb_tasks, node) {
		if (!(t->groups & BIT(GAME_FRAME_GROUP_ID)))
			continue;
		ofb_start(GAME_FRAME_GROUP_ID, now);
		info->frame_scale = g->prev_scale;
		info->frame_busy = g->busy;
		return 0;
	}
	return -ENOENT;
}

static int ua_util(struct ua_info_data *data)
{
	int id = ofb_caller();
	struct ofb_group *g;

	if (!id && fb_system())
		id = last_app;
	if (!id)
		return -ENOENT;
	g = &groups[id];
	if (g->start)
		ofb_sample_group(id, false);
	data->frame_prev_util_scale = div64_u64(g->prev_scale << SCHED_CAPACITY_SHIFT, g->period);
	data->frame_curr_util_scale = div64_u64(g->scale << SCHED_CAPACITY_SHIFT, g->period);
	return 0;
}

static u64 cfbt_interval(void)
{
	return cfbt.interval ?: CAMERA_FRAME_INTERVAL;
}

/* Donor rescue uses the last eight complete frames within +/-20% of the
 * scene target. Initial stage budgets are in ms, scene periods are in ns.
 */
static u64 cfbt_stage_ms(int stage)
{
	static const u8 defaults[] = { 20, 16, 16, 33, 20 };
	u64 sum = 0;
	int i;

	if (cfbt.count < ARRAY_SIZE(cfbt.samples))
		return stage < ARRAY_SIZE(defaults) ? defaults[stage] : 20;
	for (i = 0; i < ARRAY_SIZE(cfbt.samples); i++)
		sum += cfbt.samples[i][stage];
	return DIV_ROUND_UP_ULL(sum, ARRAY_SIZE(cfbt.samples) * NSEC_PER_MSEC);
}

static void cfbt_account(struct cfbt_frame *f, u64 now)
{
	u64 target = cfbt_interval();
	int i;

	if (!f->start || now - f->start < target * 4 / 5 || now - f->start > target * 6 / 5)
		return;
	for (i = 0; i < cfbt.stages; i++)
		if (!f->elapsed[i] || f->elapsed[i] > target)
			return;
	memcpy(cfbt.samples[cfbt.index], f->elapsed, sizeof(f->elapsed));
	cfbt.index = (cfbt.index + 1) % ARRAY_SIZE(cfbt.samples);
	if (cfbt.count < ARRAY_SIZE(cfbt.samples))
		cfbt.count++;
}

static void cfbt_release(int id)
{
	if (cfbt.select_opt)
		cfbt_clear_select_opt(BIT(CFBT_BASE + id));
	fb_detach(BIT(CFBT_BASE + id));
	memset(&cfbt.frames[id], 0, sizeof(cfbt.frames[id]));
}

static void cfbt_end(void)
{
	cfbt_cx_stop_locked();
	if (cfbt.select_opt)
		cfbt_clear_select_opt(CFBT_MASK);
	fb_detach(CFBT_MASK);
	memset(cfbt.frames, 0, sizeof(cfbt.frames));
	put_pid(cfbt.owner);
	cfbt.owner = NULL;
	cfbt.stages = 4;
	cfbt.count = cfbt.index = 0;
}

static int cfbt_request(struct cfbt_struct *d, u64 now)
{
	int i, id;

	for (i = 0; i < CFBT_MAX_GROUP_NUM; i++) {
		id = (cfbt.cursor + i) % CFBT_MAX_GROUP_NUM;
		if (cfbt.frames[id].expires)
			continue;
		cfbt.cursor = (id + 1) % CFBT_MAX_GROUP_NUM;
		cfbt.frames[id].expires = now + 2 * cfbt_interval();
		cfbt.frames[id].stage = -1;
		d->frame_id = id;
		return 0;
	}
	return -ENOSPC;
}

static int cfbt_stage(struct cfbt_frame *f, struct cfbt_struct *d, u64 now)
{
	u64 timeout;

	if (!f->start || d->stage < 0 || d->stage >= MAX_FRAME_STAGE_NUM)
		return -EINVAL;
	if (d->tag == 1) {
		if (f->stage != d->stage)
			return -EINVAL;
		f->elapsed[f->stage] = now - f->stage_start;
		f->stage = -1;
		f->stage_at = 0;
		return 0;
	}
	if (d->tag || f->stage >= 0)
		return -EINVAL;
	if (d->stage >= cfbt.stages) {
		cfbt.stages = d->stage + 1;
		cfbt.count = cfbt.index = 0;
	}
	f->stage = d->stage;
	f->stage_start = now;
	timeout = cfbt_stage_ms(f->stage) * NSEC_PER_MSEC;
	if (f->stage == cfbt.stages - 1)
		timeout /= 2;
	f->stage_at = now + timeout;
	f->normal_until = min(now + MAX_HINT_NS, f->expires);
	return 0;
}

static int cfbt_event(unsigned int nr, struct cfbt_struct *d, u64 now)
{
	int id = d->frame_id;
	struct cfbt_frame *f;
	u64 target;

	if (!cfbt.enabled)
		return -EOPNOTSUPP;
	if (d->tid_count < 0 || d->tid_count > CFBT_MAX_THREAD_NUM)
		return -EINVAL;
	if (cfbt.owner && cfbt.owner != task_tgid(current))
		return -EPERM;
	if (cfbt.suspended && nr != CFBT_END && nr != CFBT_REMOVE_TIDS)
		return -EAGAIN;
	if (nr == CFBT_START) {
		/* Only CFBT_CAMERA_4K_60FPS has a donor scene mapping. */
		if (d->scene != 0 || (d->header.version && d->header.version != CFBT_VERSION))
			return -EINVAL;
		if (cfbt.owner)
			return -EBUSY;
		cfbt.owner = get_task_pid(current, PIDTYPE_TGID);
		return 0;
	}
	if (!cfbt.owner)
		return -ENOENT;
	switch (nr) {
	case CFBT_END:
		cfbt_end();
		return 0;
	case CFBT_REQUEST_FRAME_ID:
		return cfbt_request(d, now);
	case CFBT_ADD_TIDS:
	case CFBT_REMOVE_TIDS:
		if (nr == CFBT_REMOVE_TIDS && !d->tid_count) {
			fb_detach(BIT(CFBT_COMMON));
			return 0;
		}
		return fb_members(CFBT_COMMON, d->tids, d->tid_count, nr == CFBT_ADD_TIDS, NULL);
	}
	if (id < 0 || id >= CFBT_MAX_GROUP_NUM)
		return -EINVAL;
	f = &cfbt.frames[id];
	if (!f->expires)
		return -ENOENT;
	if (f->start && d->uframeid && f->uframeid && f->uframeid != d->uframeid)
		return -ESTALE;
	switch (nr) {
	case CFBT_ADD_STAGE_TID:
	case CFBT_REMOVE_STAGE_TID:
		return fb_members(CFBT_BASE + id, d->tids, d->tid_count,
				  nr == CFBT_ADD_STAGE_TID, NULL);
	case CFBT_FRAME_START:
		if (f->start)
			return -EALREADY;
		target = cfbt_interval();
		f->uframeid = d->uframeid;
		f->start = now;
		f->expires = now + target + min(target / 2, MAX_HINT_NS);
		f->normal_until = min(now + MAX_HINT_NS, f->expires);
		f->frame_at = now + ((target * 819) >> 10);
		cfbt_cx_start_locked((int)div_u64(target, NSEC_PER_MSEC));
		return 0;
	case CFBT_SET_STAGE:
		return cfbt_stage(f, d, now);
	case CFBT_FRAME_END:
		cfbt_account(f, now);
		fallthrough;
	case CFBT_NOTIFY_ERR:
		cfbt_release(id);
		return 0;
	case CFBT_NOTIFY_USER_RESCUE:
	case CFBT_NOTIFY_STOP_USER_RESCUE:
		if (!f->start || !cfbt.rescue[0] || !cfbt.rescue[2])
			return -EINVAL;
		if (!!f->user_at == (nr == CFBT_NOTIFY_USER_RESCUE))
			return -EALREADY;
		f->user_at = nr == CFBT_NOTIFY_USER_RESCUE ? now : 0;
		return 0;
	default:
		return -ENOTTY;
	}
}

static void fb_expire(u64 now)
{
	struct fb_task *t;
	int i;

	/* Check each pid once. Clear every role pointing into the dead set
	 * before the publisher can reap the now unreferenced records.
	 */
	list_for_each_entry(t, &fb_tasks, node)
		if (!fb_alive(t->pid))
			t->groups = 0;
	for (i = SF_FRAME_GROUP_ID; i < MAX_NUM_FBG_ID; i++) {
		struct ofb_group *g = &groups[i];

		if (g->ui && !g->ui->groups) {
			ofb_release(i);
			continue;
		}
		if (g->render && !g->render->groups)
			g->render = NULL;
		if (g->until && now >= g->until)
			ofb_finish(i, now);
	}
	if (cfbt.owner && !fb_alive(cfbt.owner))
		cfbt_end();
	for (i = 0; i < CFBT_MAX_GROUP_NUM; i++) {
		struct cfbt_frame *f = &cfbt.frames[i];

		if (f->expires && now >= f->expires)
			cfbt_release(i);
	}
}

/* One monotonic timer for all changes in effective priority. Recompute from
 * the current generation on every wakeup, never retain a timer's old group.
 */
static void fb_next(u64 *next, u64 at, u64 now)
{
	if (at > now && (!*next || at < *next))
		*next = at;
}

static void fb_merge(struct fb_vote *dst, const struct fb_vote *src)
{
	if (src->rescue != dst->rescue ? src->rescue : src->until > dst->until)
		*dst = *src;
}

/* Translate the donor enhancement (Q10) into time at WALT's rescue class.
 * A delayed callback cannot move the original window or renew an old hint.
 */
static void cfbt_rescue_vote(struct fb_vote *v, struct cfbt_frame *f, u64 at,
			     int enhance, u64 now, u64 *next)
{
	u64 end;
	int scaled = (enhance * cfbt.util_down) >> 10;

	if (!at || !scaled || at >= f->expires)
		return;
	end = min(f->expires, at + ((MAX_HINT_NS * scaled) >> 10));
	fb_next(next, at, now);
	fb_next(next, end, now);
	if (now >= at && now < end) {
		struct fb_vote rescue = { .until = end, .rescue = true };

		fb_merge(v, &rescue);
	}
}

static void fb_plan(u64 now)
{
	u64 next = 0;
	int i;

	memset(votes, 0, sizeof(votes));
	for (i = SF_FRAME_GROUP_ID; i < MAX_NUM_FBG_ID; i++) {
		struct ofb_group *g = &groups[i];
		bool half;

		if (!g->until)
			continue;
		half = g->step == BOOST_STAGE_INPUT || g->step == BOOST_STAGE_ANIMATION;
		fb_next(&next, g->until, now);
		fb_next(&next, g->step_at, now);
		if (half)
			fb_next(&next, g->half_at, now);
		votes[i].until = g->until;
		votes[i].rescue = g->rescue || (g->step_at && now >= g->step_at) ||
				  (half && g->half_at && now >= g->half_at);
	}
	for (i = 0; i < CFBT_MAX_GROUP_NUM; i++) {
		struct cfbt_frame *f = &cfbt.frames[i];
		struct fb_vote *v = &votes[CFBT_BASE + i];

		fb_next(&next, f->expires, now);
		if (!f->start)
			continue;
		if (now < f->normal_until) {
			v->until = f->normal_until;
			fb_next(&next, v->until, now);
		}
		if (cfbt.rescue[0]) {
			cfbt_rescue_vote(v, f, f->stage_at, cfbt.rescue[1], now, &next);
			cfbt_rescue_vote(v, f, f->frame_at, cfbt.rescue[2], now, &next);
			cfbt_rescue_vote(v, f, f->user_at, cfbt.rescue[2], now, &next);
		}
		fb_merge(&votes[CFBT_COMMON], v);
	}
	if (next && !stopping)
		hrtimer_start(&fb_timer, ns_to_ktime(next), HRTIMER_MODE_ABS);
	else
		hrtimer_try_to_cancel(&fb_timer);
}

static void fb_timeout_work(struct work_struct *work);
static DECLARE_WORK(fb_work, fb_timeout_work);

/* One publisher at a time, including calls racing timer work. Writers that
 * arrive during a sleeping WALT call update votes and request a fresh pass.
 * Only this loop frees records, so the cursor stays valid while unlocked.
 */
static void fb_publish(void)
{
	struct fb_task *t, *tmp;
	u32 group_cpus[MAX_NUM_FBG_ID] = {};
	u32 kick_mask = 0;
	int i, passes = 0;
	u64 now = ktime_get_ns();

	lockdep_assert_held(&fb_lock);
	fb_expire(now);
	fb_plan(now);
	if (publishing) {
		rescan = true;
		return;
	}
	publishing = true;
	do {
		rescan = false;
		memset(group_cpus, 0, sizeof(group_cpus));
		list_for_each_entry_safe(t, tmp, &fb_tasks, node) {
			struct fb_vote v = {};
			struct task_struct *p;
			unsigned int bit;
			u32 ofb_bits = (u32)(t->groups & OFB_MASK);

			for_each_set_bit(bit, &t->groups, FB_NR)
				fb_merge(&v, &votes[bit]);
			p = get_pid_task(t->pid, PIDTYPE_PID);
			if (p) {
				struct marble_p1_task_ext *ext = marble_p1_ext(p);
				int cpu = task_cpu(p);

				WRITE_ONCE(ext->fbg_state, ofb_bits);
				if (cfbt.select_opt && (t->groups & CFBT_MASK)) {
					/* Marble SM7475 4+3+1: prefer Gold (1) during CFBT rescue. */
					if (v.rescue && v.until > now)
						marble_sa_set_pref_cluster(p, 1);
					else if (!v.rescue)
						marble_sa_set_pref_cluster(p, -1);
				}
				if (v.until && !t->applied.until)
					WRITE_ONCE(ext->fbg_wake_ts, sched_clock());
				else if (!v.until)
					WRITE_ONCE(ext->fbg_wake_ts, 0);
				if (cpu >= 0 && cpu < 32) {
					for_each_set_bit(bit, &t->groups, MAX_NUM_FBG_ID)
						group_cpus[bit] |= BIT(cpu);
				}
			}
			{
				struct fb_vote eff = {};

				if (p && v.until && v.until > now && marble_sa_normal(p))
					eff = v;
				if (eff.until != t->applied.until || eff.rescue != t->applied.rescue) {
					bool cleared = false;

					t->applied = eff;
					if (p) {
						mutex_unlock(&fb_lock);
						if (!eff.until || eff.until <= ktime_get_ns() ||
						    !marble_sa_normal(p)) {
							marble_sa_frame_hint(p, 0, false);
							cleared = true;
						} else {
							marble_sa_frame_hint(p, eff.until, eff.rescue);
						}
						put_task_struct(p);
						mutex_lock(&fb_lock);
						p = NULL;
						if (cleared && t->applied.until == eff.until &&
						    t->applied.rescue == eff.rescue)
							t->applied = (struct fb_vote){};
					}
				}
			}
			if (p)
				put_task_struct(p);
			if (!t->groups && !t->applied.until) {
				list_del(&t->node);
				put_pid(t->pid);
				kfree(t);
			}
		}
	} while (rescan && ++passes < 2);
	for (i = SF_FRAME_GROUP_ID; i < MAX_NUM_FBG_ID; i++) {
		struct ofb_group *g = &groups[i];
		bool active = g->until > now && fbg_sysctl_enabled();

		fbg_freq_update_group(i, active, votes[i].rescue, g->obtain_view,
				      g->start, g->until, g->period,
				      g->scale, g->prev_scale, group_cpus[i]);
		if (active && (votes[i].rescue || g->obtain_view || i == SF_FRAME_GROUP_ID))
			kick_mask |= group_cpus[i];
	}
	publishing = false;
	if (rescan && !stopping)
		queue_work(system_highpri_wq, &fb_work);
	if (kick_mask && !stopping) {
		mutex_unlock(&fb_lock);
		fbg_freq_kick(kick_mask);
		mutex_lock(&fb_lock);
	}
}

static void fb_timeout_work(struct work_struct *work)
{
	mutex_lock(&fb_lock);
	if (!stopping)
		fb_publish();
	mutex_unlock(&fb_lock);
}

static enum hrtimer_restart fb_timeout(struct hrtimer *timer)
{
	queue_work(system_highpri_wq, &fb_work);
	return HRTIMER_NORESTART;
}

enum fb_node {
	CTRL, SYS_CTRL, INFO, CFBT_ENABLE, CFBT_SUSPEND,
	CFBT_DEBUG, CFBT_RESCUE, CFBT_SCENE,
	CFBT_UTIL_DOWN, CFBT_SELECT_OPT, CFBT_CX_OPT,
};

/* Exported integration API consumed by oplus_bsp_uad.ko (/proc/oplus_cpu/ua_ctrl). */
int fbg_ua_get_util_info(unsigned long *prev, unsigned long *curr)
{
	struct ua_info_data data = {};
	int ret;

	if (!prev || !curr)
		return -EINVAL;
	if (!marble_walt_sa_ready())
		return -EAGAIN;
	mutex_lock(&fb_lock);
	fb_expire(ktime_get_ns());
	ret = ua_util(&data);
	fb_publish();
	mutex_unlock(&fb_lock);
	if (!ret) {
		*prev = data.frame_prev_util_scale;
		*curr = data.frame_curr_util_scale;
	}
	return ret;
}
EXPORT_SYMBOL_GPL(fbg_ua_get_util_info);

int fbg_ua_notify_status(int status)
{
	/* Synchronize UAD audio status bits with sched_assist audio state. */
	if (status < 0 || status >= BITS_PER_LONG)
		return -EINVAL;
	mutex_lock(&fb_lock);
	if (status == 1) { /* UA_AUDIO_OFF */
		clear_bit(0, &fbg_ua_status_bits);
		clear_bit(2, &fbg_ua_status_bits);
		set_bit(1, &fbg_ua_status_bits);
		WRITE_ONCE(marble_sa.audio_status, 0);
	} else {
		clear_bit(1, &fbg_ua_status_bits);
		set_bit(status, &fbg_ua_status_bits);
		if (status == 0 || status == 2)
			WRITE_ONCE(marble_sa.audio_status, 1);
	}
	mutex_unlock(&fb_lock);
	return 0;
}
EXPORT_SYMBOL_GPL(fbg_ua_notify_status);

static long cfbt_ioctl(unsigned int cmd, void __user *arg)
{
	struct cfbt_struct data;
	unsigned int nr = _IOC_NR(cmd);
	u64 now;
	int ret;

	if (nr > CFBT_NOTIFY_ERR || cmd != _IOWR(CFBT_MAGIC, nr, struct cfbt_struct))
		return -ENOTTY;
	if (!fb_system() && !uid_eq(current_uid(), KUIDT_INIT(1047)) &&
	    !uid_eq(current_uid(), KUIDT_INIT(1006)))
		return -EPERM;
	if (copy_from_user(&data, arg, sizeof(data)))
		return -EFAULT;
	mutex_lock(&fb_lock);
	now = ktime_get_ns();
	fb_expire(now);
	ret = cfbt_event(nr, &data, now);
	data.header.ret = ret ? -1 : 0;
	if (cfbt.debug)
		pr_info_ratelimited("cfbt: cmd=%u id=%d stage=%d tag=%d ret=%d\n",
				    nr, data.frame_id, data.stage, data.tag, ret);
	fb_publish();
	mutex_unlock(&fb_lock);
	return copy_to_user(arg, &data, sizeof(data)) ? -EFAULT : ret;
}

static int ofb_set_pref_cluster(const struct ofb_ctrl_cluster *c)
{
	struct pid *id;
	struct task_struct *p;

	if (!fb_system())
		return -EPERM;
	if (c->tid <= 0 || (c->cluster_id != -1 && (c->cluster_id < 0 || c->cluster_id > 2)))
		return -EINVAL;
	id = find_get_pid(c->tid);
	p = id ? get_pid_task(id, PIDTYPE_PID) : NULL;
	put_pid(id);
	if (!p)
		return -ESRCH;
	marble_sa_set_pref_cluster(p, c->cluster_id);
	put_task_struct(p);
	return 0;
}

static long ofb_ioctl(enum fb_node node, unsigned int cmd, void __user *arg, bool compat)
{
	struct ofb_frame_util_info out;
	struct ofb_key_thread_info keys;
	struct ofb_ctrl_data data;
	struct ofb_stune_data stune;
	struct ofb_ctrl_cluster clus;
	int ret;
	u64 now;

	if (node == CTRL) {
		switch (cmd) {
		case CMD_ID_SET_FPS:
		case CMD_ID_BOOST_HIT:
		case CMD_ID_END_FRAME:
		case CMD_ID_SF_FRAME_MISSED:
		case CMD_ID_SF_COMPOSE_HINT:
		case CMD_ID_IS_HWUI_RT:
		case CMD_ID_SET_TASK_TAGGING:
		case CMD_ID_RELATED_SCHED_CONFIG:
			break;
		default:
			return -ENOTTY;
		}
	} else if (!fb_system() &&
		   !((cmd == CMD_ID_SET_SF_MSG_TRANS || cmd == CMD_ID_SF_FRAME_MISSED ||
		      cmd == CMD_ID_SF_COMPOSE_HINT || cmd == CMD_ID_BOOST_STUNE_GPU) &&
		     uid_eq(current_uid(), KUIDT_INIT(1003))) &&
		   !(cmd == CMD_ID_BOOST_STUNE &&
		     (uid_eq(current_uid(), KUIDT_INIT(1003)) ||
		      (__kuid_val(current_uid()) % 100000 >= 10000 &&
		       __kuid_val(current_uid()) % 100000 <= 19999)))) {
		/*
		 * SELinux allowx on proc_frame_boost_sys_ctrl restricts 0xde0a
		 * to system_server_32_0 and platform_app_32_0 (SystemUI/Launcher);
		 * untrusted_app/isolated_app are denied open/write/ioctl by policy,
		 * and fbg_freq_apply_stune() does not access tasks or PIDs.
		 */
		return -EPERM;
	}
	switch (cmd) {
	case CMD_ID_ADD_TASK_TO_GROUP:
		if (copy_from_user(&keys, arg, sizeof(keys)))
			return -EFAULT;
		if (!keys.thread_num || keys.thread_num > MAX_KEY_THREAD_NUM || keys.add > 1)
			return -EINVAL;
		break;
	case CMD_ID_NOTIFY_FRAME_START:
		memset(&out, 0, sizeof(out));
		break;
	case CMD_ID_BOOST_STUNE:
	case CMD_ID_BOOST_STUNE_GPU:
		if (node != SYS_CTRL)
			return -ENOTTY;
		if (copy_from_user(&stune, arg, sizeof(stune)))
			return -EFAULT;
		return cmd == CMD_ID_BOOST_STUNE ?
		       fbg_freq_apply_stune(&stune) :
		       fbg_freq_set_sf_gpu(stune.m_rtg.level);
	case CMD_ID_SET_TASK_PREFERED_CLUSTER:
		if (node != SYS_CTRL)
			return -ENOTTY;
		if (copy_from_user(&clus, arg, sizeof(clus)))
			return -EFAULT;
		return ofb_set_pref_cluster(&clus);
	case CMD_ID_BOOST_HIT:
	case CMD_ID_SET_SF_MSG_TRANS:
	case CMD_ID_END_FRAME:
	case CMD_ID_SET_FPS:
	case CMD_ID_SF_FRAME_MISSED:
	case CMD_ID_SF_COMPOSE_HINT:
	case CMD_ID_IS_HWUI_RT:
	case CMD_ID_SET_TASK_TAGGING:
	case CMD_ID_RELATED_SCHED_CONFIG:
		if (node == SYS_CTRL && (cmd == CMD_ID_SET_FPS || cmd == CMD_ID_END_FRAME))
			return -ENOTTY;
		if (copy_from_user(&data, arg, sizeof(data)))
			return -EFAULT;
		break;
	default:
		return -ENOTTY;
	}
	mutex_lock(&fb_lock);
	now = ktime_get_ns();
	fb_expire(now);
	if (cmd == CMD_ID_IS_HWUI_RT || cmd == CMD_ID_SET_TASK_TAGGING) {
		ret = 0;
	} else if (cmd == CMD_ID_SF_COMPOSE_HINT) {
		if (data.stage == GPU_BOOST_HINT_START) {
			ret = fbg_freq_set_sf_gpu(1);
			if (groups[SF_FRAME_GROUP_ID].ui && !groups[SF_FRAME_GROUP_ID].start)
				ofb_start(SF_FRAME_GROUP_ID, now);
		} else if (data.stage == GPU_BOOST_HINT_END) {
			ret = fbg_freq_set_sf_gpu(0);
		} else {
			ret = 0;
		}
	} else if (cmd == CMD_ID_SF_FRAME_MISSED) {
		if (groups[SF_FRAME_GROUP_ID].ui) {
			ofb_start(SF_FRAME_GROUP_ID, now);
			groups[SF_FRAME_GROUP_ID].rescue = true;
		}
		ret = 0;
	} else if (cmd == CMD_ID_RELATED_SCHED_CONFIG) {
		int id = ofb_caller() ?: (MULTI_FBG_ID + 1);

		if (id >= SF_FRAME_GROUP_ID && id < MAX_NUM_FBG_ID) {
			groups[id].related_depth = clamp(data.m_rtg.related_depth, 0, 8);
			groups[id].related_width = clamp(data.m_rtg1.related_width, 0, 16);
		}
		ret = 0;
	} else if (node == CTRL) {
		ret = ofb_app(cmd, &data, now);
	} else if (cmd == CMD_ID_SET_SF_MSG_TRANS) {
		ret = ofb_sf(&data, now);
	} else if (cmd == CMD_ID_ADD_TASK_TO_GROUP) {
		ret = fb_members(GAME_FRAME_GROUP_ID, keys.tid, keys.thread_num, keys.add, NULL);
	} else if (cmd == CMD_ID_NOTIFY_FRAME_START) {
		ret = ofb_game_start(&out, now);
	} else {
		ret = ofb_system(&data);
	}
	fb_publish();
	mutex_unlock(&fb_lock);
	if (ret || cmd != CMD_ID_NOTIFY_FRAME_START)
		return ret;
	if (compat) {
		u32 out32[] = { out.frame_scale, out.frame_busy };

		return copy_to_user(arg, out32, sizeof(out32)) ? -EFAULT : 0;
	}
	return copy_to_user(arg, &out, sizeof(out)) ? -EFAULT : 0;
}

static long fb_dispatch(struct file *file, unsigned int cmd, void __user *arg, bool compat)
{
	enum fb_node node = (unsigned long)pde_data(file_inode(file));

	if (!marble_walt_sa_ready())
		return -EAGAIN;
	if (!arg)
		return -EFAULT;
	if (node == SYS_CTRL && _IOC_TYPE(cmd) == CFBT_MAGIC)
		return cfbt_ioctl(cmd, arg);
	return ofb_ioctl(node, cmd, arg, compat);
}

static long fb_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	return fb_dispatch(file, cmd, (void __user *)arg, false);
}

#ifdef CONFIG_COMPAT
static long fb_compat_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	/* Only the two unsigned-long payloads differ between ARM and arm64. */
	switch (cmd) {
	case CMD_ID_NOTIFY_FRAME_START32:
		cmd = CMD_ID_NOTIFY_FRAME_START;
		break;
	case CMD_ID_NOTIFY_FRAME_START:
		return -ENOTTY;
	}
	return fb_dispatch(file, cmd, compat_ptr(arg), true);
}
#endif

static const struct proc_ops fb_ioctl_ops = {
	.proc_ioctl = fb_ioctl,
#ifdef CONFIG_COMPAT
	.proc_compat_ioctl = fb_compat_ioctl,
#endif
	.proc_lseek = default_llseek,
};

static void ofb_info(struct seq_file *m, int id, const char *name)
{
	struct fb_task *t;

	if (name)
		seq_printf(m, "\n---- %s ----\n", name);
	else
		seq_printf(m, "\n---- MULTI FRAME GROUP[%d]----\n", id);
	list_for_each_entry(t, &fb_tasks, node) {
		struct task_struct *p;
		char comm[TASK_COMM_LEN];

		if (!(t->groups & BIT(id)))
			continue;
		p = get_pid_task(t->pid, PIDTYPE_PID);
		if (!p)
			continue;
		get_task_comm(comm, p);
		seq_printf(m, "comm=%-16s  pid=%-6d  tgid=%-6d  state=0x%x  depth=0\n",
			   comm, task_pid_vnr(p), task_tgid_vnr(p), 1U | (1U << (id + 1)));
		put_task_struct(p);
	}
}

static int fb_show(struct seq_file *m, void *unused)
{
	enum fb_node node = (unsigned long)m->private;
	int i;

	if (node == INFO && !fb_system())
		return -EPERM;
	mutex_lock(&fb_lock);
	switch (node) {
	case INFO:
		for (i = MULTI_FBG_ID; i < MAX_NUM_FBG_ID; i++)
			ofb_info(m, i, NULL);
		ofb_info(m, SF_FRAME_GROUP_ID, "SF COMPOSITION GROUP");
		ofb_info(m, GAME_FRAME_GROUP_ID, "GAME FRAME GROUP");
		ofb_info(m, INPUTMETHOD_FRAME_GROUP_ID, "INPUTMETHOD FRAME GROUP");
		break;
	case CFBT_ENABLE:
		seq_printf(m, "%d\n", cfbt.enabled);
		break;
	case CFBT_SUSPEND:
		seq_printf(m, "%d\n", cfbt.suspended);
		break;
	case CFBT_DEBUG:
		seq_printf(m, "%d\n", cfbt.debug);
		break;
	case CFBT_SCENE:
		seq_printf(m, "Scene:0 | stage_count:4 | frame_interval:%llu | "
			   "dynamic_stage_count:%u | dynamic_interval:%llu\n",
			   CAMERA_FRAME_INTERVAL, cfbt.stages > 4 ? cfbt.stages : 0, cfbt.interval);
		break;
	case CFBT_RESCUE:
		seq_printf(m, "state:%d %d %d 7 0 0, avg:stage avg time:%llu, %llu, %llu, %llu, %llu, rescue request idx:%u\n",
			   cfbt.rescue[0], cfbt.rescue[1], cfbt.rescue[2], cfbt_stage_ms(0),
			   cfbt_stage_ms(1), cfbt_stage_ms(2), cfbt_stage_ms(3),
			   cfbt_stage_ms(4), cfbt.index);
		break;
	case CFBT_UTIL_DOWN:
		seq_printf(m, "%d\n", cfbt.util_down);
		break;
	case CFBT_SELECT_OPT:
		seq_printf(m, "cfbt_select_opt_enable=%d\n", cfbt.select_opt);
		break;
	case CFBT_CX_OPT:
		mutex_lock(&cfbt_cx_lock);
		seq_printf(m, "cfbt_cx_opt_enable=%d running=%d starts=%u stops=%u\n",
			   cfbt.cx_opt_enable, cfbt.cx_voting_running,
			   cfbt.cx_vote_starts, cfbt.cx_vote_stops);
		mutex_unlock(&cfbt_cx_lock);
		break;
	default:
		break;
	}
	mutex_unlock(&fb_lock);
	return 0;
}

static int fb_open(struct inode *inode, struct file *file)
{
	return single_open(file, fb_show, pde_data(inode));
}

static int cfbt_config_rescue(char *str)
{
	int config[] = { cfbt.rescue[0], cfbt.rescue[1], cfbt.rescue[2], 7, 0, 0 };
	char *word;
	int n = 0;

	while ((word = strsep(&str, " \t"))) {
		if (!*word)
			continue;
		if (n >= ARRAY_SIZE(config) || kstrtoint(word, 10, &config[n]))
			return -EINVAL;
		n++;
	}
	if (!n || config[0] < 0 || config[0] > 1 || config[1] < 0 || config[1] > 1024 ||
	    config[2] < 0 || config[2] > 1024)
		return -ERANGE;
	/* No governor-side CPU skipping or extensions on this backend. */
	if (config[3] != 7 || config[4] || config[5])
		return -EOPNOTSUPP;
	memcpy(cfbt.rescue, config, sizeof(cfbt.rescue));
	return 0;
}

static int cfbt_config(enum fb_node node, char *str)
{
	u64 interval;
	int i, value;

	if (node == CFBT_RESCUE)
		return cfbt_config_rescue(str);
	if (node == CFBT_SCENE) {
		if (strncmp(str, "0:", 2) || kstrtou64(str + 2, 10, &interval))
			return -EINVAL;
		if (interval < NSEC_PER_MSEC || interval > NSEC_PER_SEC)
			return -ERANGE;
		for (i = 0; i < CFBT_MAX_GROUP_NUM; i++)
			if (cfbt.frames[i].expires)
				return -EBUSY;
		cfbt.interval = interval;
		cfbt.count = cfbt.index = 0;
		return 0;
	}
	if (node == CFBT_UTIL_DOWN) {
		if (kstrtoint(str, 10, &value))
			return -EINVAL;
		if (value < 256 || value > 1024)
			return -ERANGE;
		cfbt.util_down = value;
		fbg_freq_set_cfbt_util_down((unsigned int)value);
		return 0;
	}
	if (kstrtoint(str, 10, &value) || (value != 0 && value != 1))
		return -EINVAL;
	switch (node) {
	case CFBT_ENABLE:
		cfbt.enabled = value;
		if (!value)
			cfbt_end();
		break;
	case CFBT_SUSPEND:
		cfbt.suspended = value;
		if (value)
			for (i = 0; i < CFBT_MAX_GROUP_NUM; i++)
				cfbt_release(i);
		break;
	case CFBT_DEBUG:
		cfbt.debug = value;
		break;
	case CFBT_SELECT_OPT:
		if (!value && cfbt.select_opt)
			cfbt_clear_select_opt(CFBT_MASK);
		cfbt.select_opt = value;
		break;
	case CFBT_CX_OPT:
		cfbt.cx_opt_enable = value;
		if (!value)
			cfbt_cx_stop_locked();
		break;
	default:
		return -EINVAL;
	}
	return 0;
}

static ssize_t fb_write(struct file *file, const char __user *buf, size_t count, loff_t *pos)
{
	enum fb_node node = (unsigned long)pde_data(file_inode(file));
	char input[128];
	int ret;

	if (!fb_system())
		return -EPERM;
	if (!count || count >= sizeof(input))
		return -EINVAL;
	if (copy_from_user(input, buf, count))
		return -EFAULT;
	if (memchr(input, '\0', count))
		return -EINVAL;
	input[count] = '\0';
	mutex_lock(&fb_lock);
	fb_expire(ktime_get_ns());
	ret = cfbt_config(node, strim(input));
	fb_publish();
	mutex_unlock(&fb_lock);
	if (ret)
		return ret;
	return count;
}

static const struct proc_ops fb_config_ops = {
	.proc_open = fb_open,
	.proc_read = seq_read,
	.proc_write = fb_write,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

static struct proc_dir_entry *fb_dir;
static bool fbg_freq_ready;
static bool fbg_sysctl_ready;

static void fb_cleanup(void)
{
	mutex_lock(&fb_lock);
	stopping = true;
	mutex_unlock(&fb_lock);
	proc_remove(fb_dir);
	fb_dir = NULL;
	hrtimer_cancel(&fb_timer);
	cancel_work_sync(&fb_work);
	mutex_lock(&fb_lock);
	cfbt_end();
	fb_detach(OFB_MASK);
	memset(groups, 0, sizeof(groups));
	if (fbg_freq_ready)
		fb_publish();
	mutex_unlock(&fb_lock);
	cfbt_cx_stop_locked();
	marble_sa_clear_all_pref_cluster();
	if (fbg_sysctl_ready) {
		fbg_sysctl_exit();
		fbg_sysctl_ready = false;
	}
	if (fbg_freq_ready) {
		fbg_freq_exit();
		fbg_freq_ready = false;
	}
}

static int __init fb_init(void)
{
	static const char * const names[] = {
		[CTRL] = "ctrl", [SYS_CTRL] = "sys_ctrl",
		[INFO] = "info", [CFBT_ENABLE] = "cfbt_enable", [CFBT_SUSPEND] = "cfbt_suspend",
		[CFBT_DEBUG] = "cfbt_debug", [CFBT_RESCUE] = "cfbt_rescue", [CFBT_SCENE] = "cfbt_scene",
		[CFBT_UTIL_DOWN] = "cfbt_util_down",
		[CFBT_SELECT_OPT] = "cfbt_select_opt_enable",
		[CFBT_CX_OPT] = "cfbt_cx_opt_enable",
	};
	struct proc_dir_entry *entry;
	unsigned long i;
	int ret = -ENOMEM;

	stopping = false;
	for (i = 0; i < MAX_NUM_FBG_ID; i++)
		groups[i].period = DEFAULT_PERIOD;
	hrtimer_init(&fb_timer, CLOCK_MONOTONIC, HRTIMER_MODE_ABS);
	fb_timer.function = fb_timeout;
	fb_dir = proc_mkdir("oplus_frame_boost", NULL);
	if (!fb_dir)
		return -ENOMEM;
	for (i = 0; i < ARRAY_SIZE(names); i++) {
		if (i == INFO)
			entry = proc_create_single_data(names[i], 0440, fb_dir, fb_show, (void *)i);
		else if (i <= SYS_CTRL)
			entry = proc_create_data(names[i], 0666, fb_dir, &fb_ioctl_ops, (void *)i);
		else
			entry = proc_create_data(names[i], 0664, fb_dir, &fb_config_ops, (void *)i);
		if (!entry)
			goto fail;
		if (i == INFO)
			proc_set_user(entry, GLOBAL_ROOT_UID, KGIDT_INIT(1000));
		else if (i == SYS_CTRL || i > INFO)
			proc_set_user(entry, KUIDT_INIT(1000), KGIDT_INIT(1000));
	}
	ret = fbg_freq_init(fb_dir);
	if (ret)
		goto fail;
	fbg_freq_ready = true;
	ret = fbg_sysctl_init();
	if (ret)
		goto fail;
	fbg_sysctl_ready = true;
	return 0;
fail:
	fb_cleanup();
	return ret ? ret : -ENOMEM;
}

module_init(fb_init);
module_exit(fb_cleanup);
MODULE_SOFTDEP("pre: sched-walt oplus_bsp_sched_assist");
MODULE_DESCRIPTION("Marble ColorOS UAD, frame groups and camera frame boost for WALT");
MODULE_LICENSE("GPL v2");
