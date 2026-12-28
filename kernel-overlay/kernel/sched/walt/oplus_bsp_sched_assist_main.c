// SPDX-License-Identifier: GPL-2.0-only
/*
 * Marble control plane for the OnePlus SM8850 sched_assist ABI.
 * Derived from the GPL-2.0-only OPlus sa_sysfs.c and sa_pipeline.c interfaces.
 * All scheduling is performed by sched-walt; never install a second picker.
 */
#include <linux/capability.h>
#include <linux/compat.h>
#include <linux/cred.h>
#include <linux/marble_sa.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pid.h>
#include <linux/proc_fs.h>
#include <linux/sched/signal.h>
#include <linux/sched/task.h>
#include <linux/tracepoint.h>
#include <linux/uaccess.h>
#include <trace/hooks/sched.h>
#include "marble_sa_abi.h"
#include "sa_internal.h"

#define CMD_UX_READ	_IOR(0x27, 0, int[2])
#define CMD_UX_WRITE	_IOW(0x27, 1, int[3])

enum msa_entry {
	ENABLE, SCENE, UX, UX_APP, IM, IM_APP, IMPORTANT, PIPELINE,
	UX_TIMELINE, UX_TIMELINE_ENABLE, IM_FLAG_STATS,
	AUDIO_ENABLE, AUDIO_STATUS, AUDIO_THRESHOLD,
};

static const char * const names[] = {
	[ENABLE] = "sched_assist_enabled", [SCENE] = "sched_assist_scene",
	[UX] = "ux_task", [UX_APP] = "ux_task_app", [IM] = "im_flag",
	[IM_APP] = "im_flag_app", [IMPORTANT] = "sched_impt_task",
	[PIPELINE] = "pipeline_pids_cpus",
	[UX_TIMELINE] = "ux_timeline",
	[UX_TIMELINE_ENABLE] = "ux_timeline_enable",
	[IM_FLAG_STATS] = "im_flag_stats",
	[AUDIO_ENABLE] = "enable",
	[AUDIO_STATUS] = "status", [AUDIO_THRESHOLD] = "threshold_util",
};

static DEFINE_MUTEX(msa_lock);
static bool msa_live;
static struct pid *selected[2];
static bool launcher;
struct msa_slot {
	struct pid *tid;
	int code;
	u32 word;
};
static struct msa_slot slots[MSA_SLOTS];

static enum msa_entry msa_entry(struct file *f)
{
	return (unsigned long)pde_data(file_inode(f));
}

bool msa_privileged(void)
{
	kuid_t uid = current_uid();

	return uid_eq(uid, GLOBAL_ROOT_UID) || uid_eq(uid, MSA_SYSTEM) || capable(CAP_SYS_NICE);
}

static int msa_permission(struct task_struct *p, bool app)
{
	if (!p || !pid_alive(p) || (READ_ONCE(p->flags) & (PF_KTHREAD | PF_EXITING)))
		return -ESRCH;
	if (!app)
		return msa_privileged() ? 0 : -EPERM;
	{
		bool ok;

		rcu_read_lock();
		ok = same_thread_group(p, current) && uid_eq(task_uid(p), current_uid());
		rcu_read_unlock();
		return ok ? 0 : -EPERM;
	}
}

static struct task_struct *msa_task(int tid)
{
	struct pid *id;
	struct task_struct *p;

	if (tid <= 0)
		return NULL;
	id = find_get_pid(tid);
	p = id ? get_pid_task(id, PIDTYPE_PID) : NULL;
	put_pid(id);
	return p;
}

static u32 msa_visible_ux(struct task_struct *p)
{
	struct walt_task_struct *wts = marble_sa_wts(p);
	u32 value = marble_sa_effective_ux(p);
	u32 app = marble_sa_current(wts) ? READ_ONCE(wts->sa_app_ux) : 0;

	if (!(value & (MSA_TYPES | MSA_SWIFT)))
		value = app;
	else
		value |= app & MSA_TYPES;
	return value & (MSA_TYPES | MSA_SWIFT) ? value : 0;
}

/* Tags belonging to a previous control module instance cannot revive on reload. */
static void msa_claim(struct walt_task_struct *wts)
{
	if (marble_sa_current(wts))
		return;
	WRITE_ONCE(wts->sa_ux, 0);
	WRITE_ONCE(wts->sa_app_ux, 0);
	WRITE_ONCE(wts->sa_im, 0);
	WRITE_ONCE(wts->sa_app_im, 0);
	WRITE_ONCE(wts->sa_pipe, 0);
	smp_store_release(&wts->sa_generation, marble_sa.generation);
}

/* Caller owns a task reference and serializes updates under msa_lock. */
static int msa_update(struct task_struct *p, enum msa_entry entry, int val, bool ioctl)
{
	struct walt_task_struct *wts = marble_sa_wts(p);
	bool app = entry == UX_APP || entry == IM_APP;
	u32 *field, next;
	int ret;

	msa_claim(wts);
	if (entry == UX || entry == UX_APP) {
		field = app ? &wts->sa_app_ux : &wts->sa_ux;
		ret = msa_update_ux(READ_ONCE(*field), val, ioctl || app, &next);
	} else {
		field = app ? &wts->sa_app_im : &wts->sa_im;
		ret = msa_update_im(READ_ONCE(*field), val, app, &next);
	}
	if (ret)
		return ret;
	if (READ_ONCE(*field) != next) {
		WRITE_ONCE(*field, next);
		if (!app)
			marble_walt_sa_refresh(p);
	}
	return ioctl ? next : 0;
}

static long msa_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	enum msa_entry entry = msa_entry(f);
	struct task_struct *p;
	int args[3], ret;

	if ((entry != UX && entry != UX_APP) || (cmd != CMD_UX_READ && cmd != CMD_UX_WRITE))
		return -ENOTTY;
	if (entry == UX && !msa_privileged())
		return -EPERM;
	if (copy_from_user(args, (void __user *)arg, _IOC_SIZE(cmd)))
		return -EFAULT;
	if (!READ_ONCE(msa_live) || !marble_walt_sa_ready())
		return -EAGAIN;
	p = msa_task(args[1]);
	if (!p)
		return -ESRCH;
	mutex_lock(&msa_lock);
	ret = msa_permission(p, entry == UX_APP);
	if (!ret && (args[0] <= 0 || task_tgid_vnr(p) != args[0]))
		ret = -EINVAL;
	if (!ret)
		ret = cmd == CMD_UX_READ ? msa_visible_ux(p) :
			msa_update(p, entry, args[2], true);
	mutex_unlock(&msa_lock);
	put_task_struct(p);
	/* The donor returns the state as the syscall result, not via copy_to_user. */
	return ret;
}

#ifdef CONFIG_COMPAT
static long msa_compat_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	return msa_ioctl(f, cmd, (unsigned long)compat_ptr(arg));
}
#endif

static char *msa_token(char **str)
{
	char *word;

	do {
		word = strsep(str, " \t\n");
	} while (word && !*word);
	return word;
}

static int msa_number(char **str, int *value)
{
	char *word = msa_token(str);

	return word ? kstrtoint(word, 10, value) : -EINVAL;
}

static int msa_role(char *op, int nr)
{
	struct pid __rcu **slot;
	struct pid *old, *id = NULL;
	struct task_struct *p;

	if (!strcmp(op, "fg") || !strcmp(op, "fgLauncher"))
		slot = &marble_sa.top;
	else if (!strcmp(op, "au"))
		slot = &marble_sa.audio;
	else
		return -EINVAL;
	if (nr) {
		p = msa_task(nr);
		if (!p)
			return -ESRCH;
		if (!msa_permission(p, false) && thread_group_leader(p))
			id = get_task_pid(p, PIDTYPE_TGID);
		put_task_struct(p);
		if (!id)
			return -EINVAL;
	}
	if (slot == &marble_sa.top)
		launcher = nr && !strcmp(op, "fgLauncher");
	old = rcu_replace_pointer(*slot, id, lockdep_is_held(&msa_lock));
	if (old) {
		synchronize_rcu();
		put_pid(old);
	}
	return 0;
}

static int msa_command(struct file *f, enum msa_entry entry, char *buf)
{
	struct task_struct *p;
	int tid, value, ret;
	char *op = msa_token(&buf);

	if (!op || msa_number(&buf, &tid) || tid < 0)
		return -EINVAL;
	if (entry == IMPORTANT)
		return msa_token(&buf) ? -EINVAL : msa_role(op, tid);
	p = msa_task(tid);
	if (!p)
		return -ESRCH;
	ret = msa_permission(p, entry == IM_APP);
	if (ret)
		goto out;
	if (!strcmp(op, "r") && !msa_token(&buf)) {
		struct pid *id = get_task_pid(p, PIDTYPE_PID);

		if (entry == IM_APP) {
			put_pid(f->private_data);
			f->private_data = id;
		} else {
			put_pid(selected[entry == IM]);
			selected[entry == IM] = id;
		}
	} else if (!strcmp(op, "p") && !msa_number(&buf, &value) && !msa_token(&buf)) {
		ret = msa_update(p, entry, value, false);
	} else {
		ret = -EINVAL;
	}
out:
	put_task_struct(p);
	return ret;
}

static struct proc_dir_entry *msa_root;

struct proc_dir_entry *marble_sa_proc_root(void)
{
	return READ_ONCE(msa_root);
}
EXPORT_SYMBOL_GPL(marble_sa_proc_root);

/* The control modules own distinct leases, never the static UX or pipeline tags. */
static void msa_lease(struct task_struct *p, u64 *field, u64 until, bool rescue)
{
	u64 now = ktime_get_ns();

	if (until <= now || !marble_sa_normal(p) || !READ_ONCE(marble_sa.enabled))
		until = 0;
	else
		until = (min_t(u64, until, now + 50 * NSEC_PER_MSEC) & ~1ULL) | rescue;
	if (xchg(field, until) != until)
		marble_walt_sa_refresh(p);
}

void marble_sa_frame_hint(struct task_struct *p, u64 until, bool rescue)
{
	msa_lease(p, &marble_sa_wts(p)->sa_frame_until, until, rescue);
}
EXPORT_SYMBOL_GPL(marble_sa_frame_hint);

void marble_sa_game_hint(struct task_struct *p, u64 until, bool rescue)
{
	msa_lease(p, &marble_sa_wts(p)->sa_game_until, until, rescue);
}
EXPORT_SYMBOL_GPL(marble_sa_game_hint);

static void msa_replace_slots(struct msa_slot *next)
{
	struct task_struct *p;
	int i;

	/* Identity is a pid reference, not a number that could have been recycled. */
	for (i = 0; i < MSA_SLOTS; i++) {
		if (!slots[i].tid)
			continue;
		p = get_pid_task(slots[i].tid, PIDTYPE_PID);
		if (p) {
			WRITE_ONCE(marble_sa_wts(p)->sa_pipe, 0);
			marble_walt_sa_refresh(p);
			put_task_struct(p);
		}
		put_pid(slots[i].tid);
	}
	memcpy(slots, next, sizeof(slots));
	for (i = 0; i < MSA_SLOTS; i++) {
		if (!slots[i].tid)
			continue;
		p = get_pid_task(slots[i].tid, PIDTYPE_PID);
		if (p) {
			msa_claim(marble_sa_wts(p));
			WRITE_ONCE(marble_sa_wts(p)->sa_pipe, slots[i].word);
			marble_walt_sa_refresh(p);
			put_task_struct(p);
		}
	}
}

static int msa_pipeline_command(char *s)
{
	struct msa_slot next[MSA_SLOTS] = {};
	int tid, code, i, j, err = -EINVAL;
	struct task_struct *p;
	char *word;

	/* Validate the complete replacement before disturbing any live task. */
	for (i = 0; i < MSA_SLOTS; i++) {
		word = msa_token(&s);
		if (!word)
			break;
		if (kstrtoint(word, 10, &tid))
			goto fail;
		if (i == 0 && tid == -1 && !s)
			break;
		if (msa_number(&s, &code))
			goto fail;
		if (tid == -1 && code == -1)
			continue;
		if (tid <= 0 || msa_pipe_word(code, nr_cpu_ids, &next[i].word))
			goto fail;
		p = msa_task(tid);
		if (!p) {
			err = -ESRCH;
			goto fail;
		}
		if (!msa_permission(p, false) && marble_sa_normal(p))
			next[i].tid = get_task_pid(p, PIDTYPE_PID);
		put_task_struct(p);
		if (!next[i].tid)
			goto fail;
		for (j = 0; j < i; j++)
			if (next[j].tid == next[i].tid)
				goto fail;
		next[i].code = code;
	}
	if (msa_token(&s))
		goto fail;
	msa_replace_slots(next);
	return 0;
fail:
	for (i = 0; i < MSA_SLOTS; i++)
		put_pid(next[i].tid);
	return err;
}

static int msa_show_task(struct file *file, enum msa_entry e, char *out, size_t size)
{
	struct pid *id = e == IM_APP ? file->private_data : selected[e == IM];
	struct task_struct *p = id ? get_pid_task(id, PIDTYPE_PID) : NULL;
	struct walt_task_struct *wts;
	char comm[TASK_COMM_LEN];
	u32 ux, im;
	int n;

	if (!p)
		return scnprintf(out, size, "Task not found\n");
	n = msa_permission(p, e == IM_APP);
	if (n)
		goto done;
	wts = marble_sa_wts(p);
	get_task_comm(comm, p);
	im = marble_sa_current(wts) ? READ_ONCE(wts->sa_im) | READ_ONCE(wts->sa_app_im) : 0;
	ux = msa_visible_ux(p);
	n = scnprintf(out, size, "comm=%s pid=%d tgid=%d ", comm, task_pid_vnr(p), task_tgid_vnr(p));
	if (e == UX)
		n += scnprintf(out + n, size - n,
			       "ux_state=0x%08x ux_prio=%d inherit=0x%llx binder_id=%u mvp=%d ",
			       ux, marble_sa_ux_prio(p),
			       (unsigned long long)(marble_sa_inherit_word(p) & MSA_INH_ANY_MASK),
			       READ_ONCE(wts->binder_sync_ux_id), READ_ONCE(wts->mvp_prio));
	n += scnprintf(out + n, size - n, "im_flag=0x%08x\n", im);
done:
	put_task_struct(p);
	return n;
}

static ssize_t msa_tl_read(enum msa_entry e, char __user *buf, size_t count, loff_t *pos)
{
	static const char * const cls_names[MSA_TL_MAX] = {
		"light", "heavy", "animator", "listpick", "swift", "ddl",
	};
	static const char * const im_names[MSA_IM_HIT_MAX] = {
		"camera", "input", "animation", "audio",
		"hwbinder", "camera_suppressed", "app_ux", "ss_lock_owner",
		"systemserver",
	};
	struct marble_ux_tl_snap snap;
	char *out;
	int i, len = 0;
	ssize_t ret;

	if (e == UX_TIMELINE_ENABLE) {
		char tmp[8];

		len = scnprintf(tmp, sizeof(tmp), "%u\n", marble_sa_ux_tl_enabled());
		return simple_read_from_buffer(buf, count, pos, tmp, len);
	}
	out = kmalloc(1024, GFP_KERNEL);
	if (!out)
		return -ENOMEM;
	marble_sa_read_ux_tl(&snap);
	if (e == UX_TIMELINE) {
		len += scnprintf(out + len, 1024 - len, "enabled=%u\n", snap.enabled);
		for (i = 0; i < MSA_TL_MAX; i++)
			len += scnprintf(out + len, 1024 - len,
					 "%-9s enq=%llu deq=%llu tick=%llu run_us=%llu vrun_credit_us=%llu\n",
					 cls_names[i], snap.enqueues[i], snap.dequeues[i],
					 snap.ticks[i], div_u64(snap.runtime_ns[i], 1000),
					 div_u64(snap.vruntime_credit_ns[i], 1000));
	} else {
		for (i = 0; i < MSA_IM_HIT_MAX; i++)
			len += scnprintf(out + len, 1024 - len, "%-18s %llu\n",
					 im_names[i], snap.im_hits[i]);
	}
	ret = simple_read_from_buffer(buf, count, pos, out, len);
	kfree(out);
	return ret;
}

static ssize_t msa_read(struct file *file, char __user *buf, size_t count, loff_t *pos)
{
	enum msa_entry e = msa_entry(file);
	char out[256];
	int i, len = 0;

	if (e != IM_APP && !msa_privileged())
		return -EPERM;
	mutex_lock(&msa_lock);
	switch (e) {
	case ENABLE:
		len = scnprintf(out, sizeof(out), "enabled=%u\n", marble_sa.enabled);
		break;
	case SCENE:
		len = scnprintf(out, sizeof(out), "scene=%u\n", marble_sa.scene);
		break;
	case AUDIO_ENABLE:
		len = scnprintf(out, sizeof(out), "enabled=%u\n", marble_sa.audio_enable);
		break;
	case AUDIO_STATUS:
		len = scnprintf(out, sizeof(out), "status=%u\n", marble_sa.audio_status);
		break;
	case AUDIO_THRESHOLD:
		len = scnprintf(out, sizeof(out), "threshold_util=%u\n", marble_sa.audio_threshold);
		break;
	case IM:
	case IM_APP:
	case UX:
		len = msa_show_task(file, e, out, sizeof(out));
		break;
	case IMPORTANT:
		len = scnprintf(out, sizeof(out), "top(%d %u) au(%d)\n",
			pid_vnr(rcu_dereference_protected(marble_sa.top, lockdep_is_held(&msa_lock))),
			launcher, pid_vnr(rcu_dereference_protected(marble_sa.audio, lockdep_is_held(&msa_lock))));
		break;
	case PIPELINE:
		for (i = 0; i < MSA_SLOTS; i++) {
			struct task_struct *p = slots[i].tid ? get_pid_task(slots[i].tid, PIDTYPE_PID) : NULL;

			len += scnprintf(out + len, sizeof(out) - len, "%d\t %d%s",
				p ? task_pid_vnr(p) : -1, p ? slots[i].code : -1,
				i == MSA_SLOTS - 1 ? "\n" : "\t ");
			if (p)
				put_task_struct(p);
		}
		break;
	case UX_TIMELINE:
	case UX_TIMELINE_ENABLE:
	case IM_FLAG_STATS:
		mutex_unlock(&msa_lock);
		return msa_tl_read(e, buf, count, pos);
	default:
		len = -EOPNOTSUPP;
	}
	mutex_unlock(&msa_lock);
	return len < 0 ? len : simple_read_from_buffer(buf, count, pos, out, len);
}

static ssize_t msa_write(struct file *file, const char __user *buf, size_t count, loff_t *pos)
{
	enum msa_entry e = msa_entry(file);
	char text[256], *s;
	u32 val;
	int sval, ret = 0;

	if (e == UX_TIMELINE || e == IM_FLAG_STATS)
		return -EPERM;
	if (e != IM_APP && !msa_privileged())
		return -EPERM;
	if (!READ_ONCE(msa_live) || !marble_walt_sa_ready())
		return -EAGAIN;
	if (!count || count >= sizeof(text))
		return -EINVAL;
	if (copy_from_user(text, buf, count))
		return -EFAULT;
	if (memchr(text, 0, count))
		return -EINVAL;
	text[count] = 0;
	s = strim(text);
	if (!*s)
		return -EINVAL;
	mutex_lock(&msa_lock);
	if (e == PIPELINE)
		ret = msa_pipeline_command(s);
	else if (e == UX || e == IM || e == IM_APP || e == IMPORTANT)
		ret = msa_command(file, e, s);
	else if (e == SCENE) {
		if (kstrtoint(s, 0, &sval))
			ret = -EINVAL;
		else
			WRITE_ONCE(marble_sa.scene,
				   msa_scene_change(marble_sa.scene, (u32)sval));
	} else if (kstrtou32(s, 10, &val) || val > (e == AUDIO_THRESHOLD ? 1024 : 1))
		ret = -EINVAL;
	else {
		switch (e) {
		case ENABLE:
			WRITE_ONCE(marble_sa.enabled, val);
			break;
		case AUDIO_ENABLE:
			WRITE_ONCE(marble_sa.audio_enable, val);
			break;
		case AUDIO_STATUS:
			WRITE_ONCE(marble_sa.audio_status, val);
			break;
		case AUDIO_THRESHOLD:
			WRITE_ONCE(marble_sa.audio_threshold, val);
			break;
		case UX_TIMELINE_ENABLE:
			marble_sa_set_ux_tl_enabled(val != 0);
			if (!val)
				marble_sa_reset_ux_tl();
			break;
		default:
			ret = -EOPNOTSUPP;
		}
	}
	mutex_unlock(&msa_lock);
	return ret ? ret : count;
}

static int msa_release(struct inode *inode, struct file *file)
{
	if (msa_entry(file) == IM_APP)
		put_pid(file->private_data);
	return 0;
}

static ssize_t msa_ux_app_read(struct file *file, char __user *buf,
			       size_t count, loff_t *pos)
{
	char out[32];
	int len;

	if (!READ_ONCE(msa_live) || !marble_walt_sa_ready())
		return -EAGAIN;
	mutex_lock(&msa_lock);
	len = scnprintf(out, sizeof(out), "%u\n", msa_visible_ux(current));
	mutex_unlock(&msa_lock);
	return simple_read_from_buffer(buf, count, pos, out, len);
}

static int msa_parse_ux_app(char *s, int cur_pid, int cur_tid,
			    int *pid, int *tid, int *val)
{
	char *a, *b, *c, *d;

	a = msa_token(&s);
	b = msa_token(&s);
	c = msa_token(&s);
	d = msa_token(&s);
	if (!a || msa_token(&s))
		return -EINVAL;
	if (!strcmp(a, "p")) {
		if (d) {
			/* ColorOS 17 ART ctrlAppThreadUx(): "p <pid> <tid> <val>" */
			if (kstrtoint(b, 10, pid) || kstrtoint(c, 10, tid) ||
			    kstrtoint(d, 10, val))
				return -EINVAL;
		} else if (b && c) {
			/* Shorthand matching ux_task/im_flag_app: "p <tid> <val>" */
			if (kstrtoint(b, 10, tid) || kstrtoint(c, 10, val))
				return -EINVAL;
			*pid = cur_pid;
		} else {
			return -EINVAL;
		}
		return 0;
	}
	if (d)
		return -EINVAL;
	if (!b) {
		if (kstrtoint(a, 10, val))
			return -EINVAL;
		*pid = cur_pid;
		*tid = cur_tid;
		return 0;
	}
	if (!c)
		return -EINVAL;
	if (kstrtoint(a, 10, pid) || kstrtoint(b, 10, tid) ||
	    kstrtoint(c, 10, val))
		return -EINVAL;
	return 0;
}

static ssize_t msa_ux_app_write(struct file *file, const char __user *buf,
				size_t count, loff_t *pos)
{
	char text[64], *s;
	int pid = 0, tid = 0, val = 0, ret;
	struct task_struct *p;

	if (!READ_ONCE(msa_live) || !marble_walt_sa_ready())
		return -EAGAIN;
	if (!count || count >= sizeof(text))
		return -EINVAL;
	if (copy_from_user(text, buf, count))
		return -EFAULT;
	if (memchr(text, 0, count))
		return -EINVAL;
	text[count] = '\0';
	s = strim(text);
	if (!*s)
		return -EINVAL;

	ret = msa_parse_ux_app(s, task_tgid_vnr(current), task_pid_vnr(current),
			       &pid, &tid, &val);
	if (ret)
		return ret;
	p = msa_task(tid);
	if (!p)
		return -ESRCH;
	mutex_lock(&msa_lock);
	ret = msa_permission(p, true);
	if (!ret && (pid <= 0 || task_tgid_vnr(p) != pid))
		ret = -EINVAL;
	if (!ret)
		ret = msa_update(p, UX_APP, val, false);
	mutex_unlock(&msa_lock);
	put_task_struct(p);
	return ret ? ret : count;
}

#define MSA_IOCTL_OPS .proc_ioctl = msa_ioctl,
#ifdef CONFIG_COMPAT
#define MSA_COMPAT_OPS .proc_compat_ioctl = msa_compat_ioctl,
#else
#define MSA_COMPAT_OPS
#endif
static const struct proc_ops ux_app_ops = {
	.proc_read = msa_ux_app_read,
	.proc_write = msa_ux_app_write,
	.proc_lseek = default_llseek,
	MSA_IOCTL_OPS MSA_COMPAT_OPS
};
static const struct proc_ops msa_ops = {
	.proc_read = msa_read,
	.proc_write = msa_write,
	.proc_lseek = default_llseek,
	.proc_release = msa_release,
	MSA_IOCTL_OPS MSA_COMPAT_OPS
};

/*
 * Match OPlus upstream sa_common.c: honor IM_FLAG_FORBID_SET_CPU_AFFINITY by
 * preventing unprivileged app threads from overriding ColorOS UIFirst/TPD CPU
 * placement, while allowing IM_FLAG_TPD_SET_CPU_AFFINITY and privileged callers.
 */
static void msa_vh_sched_setaffinity_early(void *unused, struct task_struct *p,
					   const struct cpumask *new_mask,
					   bool *skip)
{
	const struct walt_task_struct *wts;
	unsigned int uid;
	u32 im;

	(void)unused;
	(void)new_mask;
	if (!p || !skip || *skip || !READ_ONCE(msa_live) ||
	    !READ_ONCE(marble_sa.enabled))
		return;
	wts = marble_sa_wts(p);
	if (!marble_sa_current(wts))
		return;
	im = READ_ONCE(wts->sa_im);
	if (!(im & MSA_IM_FORBID_SET_CPU_AFFINITY) ||
	    (im & MSA_IM_TPD_SET_CPU_AFFINITY))
		return;
	uid = __kuid_val(current_uid()) % 100000U;
	if (uid >= 10000U && uid <= 19999U && !capable(CAP_SYS_NICE))
		*skip = true;
}

static int __init msa_init(void)
{
	struct proc_dir_entry *dir, *audio;
	unsigned int i;
	int ret = -ENOMEM;

	msa_root = proc_mkdir("oplus_scheduler", NULL);
	if (!msa_root)
		return -ENOMEM;
	dir = proc_mkdir("sched_assist", msa_root);
	if (!dir)
		goto fail_proc;
	audio = proc_mkdir("audio", dir);
	if (!audio)
		goto fail_proc;
	for (i = 0; i < ARRAY_SIZE(names); i++) {
		struct proc_dir_entry *node;
		bool app = i == UX_APP || i == IM_APP;
		/*
		 * CAP_SYS_NICE daemons (e.g. mediaserver) have SELinux access
		 * on ux_task/im_flag but lack GID 1000 (system); msa_read,
		 * msa_write, and msa_ioctl enforce msa_privileged() on every op.
		 */
		bool open_dac = app || i == UX || i == IM;
		umode_t mode = open_dac ? 0666 :
			       ((i == UX_TIMELINE || i == IM_FLAG_STATS) ? 0440 : 0660);

		node = proc_create_data(names[i], mode, i >= AUDIO_ENABLE ? audio : dir,
					i == UX_APP ? &ux_app_ops : &msa_ops, (void *)(unsigned long)i);
		if (!node)
			goto fail_proc;
		if (!app)
			proc_set_user(node, GLOBAL_ROOT_UID, KGIDT_INIT(1000));
	}
	WRITE_ONCE(marble_sa.generation, marble_sa.generation + 1 ?: 1);
	WRITE_ONCE(marble_sa.audio_enable, 1);
	WRITE_ONCE(marble_sa.audio_threshold, 51);
	WRITE_ONCE(marble_sa.enabled, 1);

	ret = sa_ddl_init(dir);
	if (ret)
		goto fail_proc;
	ret = afs_config_init();
	if (ret)
		goto fail_ddl;
	ret = sa_binder_async_init();
	if (ret)
		goto fail_afs;
	ret = sa_locking_init();
	if (ret)
		goto fail_binder;
	ret = register_trace_android_vh_sched_setaffinity_early(
		msa_vh_sched_setaffinity_early, NULL);
	if (ret)
		goto fail_locking;

	WRITE_ONCE(msa_live, true);
	return 0;

fail_locking:
	sa_locking_exit();
fail_binder:
	sa_binder_async_exit();
	marble_sa_clear_all_inherit();
fail_afs:
	afs_config_exit();
fail_ddl:
	sa_ddl_exit();
fail_proc:
	WRITE_ONCE(marble_sa.enabled, 0);
	proc_remove(msa_root);
	msa_root = NULL;
	return ret ? ret : -ENOMEM;
}

static void __exit msa_exit(void)
{
	struct msa_slot empty[MSA_SLOTS] = {};

	WRITE_ONCE(msa_live, false);
	unregister_trace_android_vh_sched_setaffinity_early(
		msa_vh_sched_setaffinity_early, NULL);
	tracepoint_synchronize_unregister();
	sa_locking_exit();
	sa_binder_async_exit();
	afs_config_exit();
	sa_ddl_exit();
	marble_sa_clear_all_inherit();
	proc_remove(msa_root);
	msa_root = NULL;
	mutex_lock(&msa_lock);
	WRITE_ONCE(marble_sa.enabled, 0);
	WRITE_ONCE(marble_sa.audio_status, 0);
	WRITE_ONCE(marble_sa.scene, 0);
	msa_replace_slots(empty);
	msa_role("fg", 0);
	msa_role("au", 0);
	put_pid(selected[0]);
	put_pid(selected[1]);
	mutex_unlock(&msa_lock);
}
module_init(msa_init);
module_exit(msa_exit);
MODULE_SOFTDEP("pre: sched-walt");
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Marble ColorOS sched_assist, UX locking, async Binder UX, DDL and AFS for WALT");
