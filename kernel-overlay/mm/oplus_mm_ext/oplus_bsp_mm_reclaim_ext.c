// SPDX-License-Identifier: GPL-2.0-only
/*
 * Marble ColorOS P4 mm_reclaim_ext:
 *   - dynamic_readahead: UX/RT/foreground-aware readaround & readahead tuning
 *     honoring mm/oplus_reclaim.c fault_around and background_ra_pages.
 *   - process_reclaim: Linux 6.6 VMA-iterator extent scanner on
 *     /proc/oplus_mem/process_reclaim (+ /proc/process_reclaim symlink and
 *     /proc/oplus_mem/process_reclaim_enable) with compat ioctl support and
 *     foreground/UX/oom_score_adj cancellation.
 *   - sigkill_diagnosis: /proc/oplus_mem/sigkill_reason ring buffer using
 *     android_vh_do_send_sig_info and seq_file (zero large stack buffer).
 *   - zram_opt (6.6-compatible): swappiness + low-swap guard (si_swapinfo),
 *     direct-reclaim throttle bypass for UX/RT/camera, tunable extra_free_kbytes
 *     and ra_order_bypass, and /proc/oplus_mem/zram_opt_stat exposing stock
 *     zram.ko tracking/writeback/multi-comp capabilities without duplicating
 *     mm/oplus_reclaim.c nodes (swappiness_para / dynamic_swappiness).
 */
#define pr_fmt(fmt) "oplus_mm_reclaim_ext: " fmt

#include <linux/atomic.h>
#include <linux/compat.h>
#include <linux/cred.h>
#include <linux/hugetlb.h>
#include <linux/kernel.h>
#include <linux/marble_mm_osvelte.h>
#include <linux/marble_sa.h>
#include <linux/mm.h>
#include <linux/mmzone.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/oom.h>
#include <linux/overflow.h>
#include <linux/pagemap.h>
#include <linux/proc_fs.h>
#include <linux/rcupdate.h>
#include <linux/sched/deadline.h>
#include <linux/sched/mm.h>
#include <linux/sched/rt.h>
#include <linux/sched/signal.h>
#include <linux/sched/task.h>
#include <linux/seq_file.h>
#include <linux/seqlock.h>
#include <linux/signal.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/swap.h>
#include <linux/uaccess.h>
#include <linux/uio.h>
#include <linux/vmalloc.h>
#include <linux/vmstat.h>
#include <trace/hooks/mm.h>
#include <trace/hooks/signal.h>
#include <trace/hooks/vmscan.h>

#include "../internal.h"
#include "../oplus_reclaim.h"

MODULE_IMPORT_NS(MINIDUMP);

static bool ra_enable = true;
module_param(ra_enable, bool, 0644);
static unsigned int background_ra_pages;
module_param(background_ra_pages, uint, 0644);
static int process_reclaim_enable = 1;
module_param(process_reclaim_enable, int, 0644);
static unsigned int zram_min_free_pct = 5;
module_param(zram_min_free_pct, uint, 0644);
static unsigned int ra_order_bypass;
module_param(ra_order_bypass, uint, 0644);
static unsigned int extra_free_kbytes;
module_param(extra_free_kbytes, uint, 0644);

static bool ext_caller_allowed(void)
{
	return capable(CAP_SYS_ADMIN) ||
	       uid_eq(current_uid(), GLOBAL_ROOT_UID) ||
	       uid_eq(current_uid(), KUIDT_INIT(1000));
}

static bool task_is_im_sf(struct task_struct *tsk)
{
	struct walt_task_struct *wts;

	if (!tsk)
		return false;
	wts = marble_sa_wts(tsk);
	return marble_sa_current(wts) && (READ_ONCE(wts->sa_im) & MSA_IM_SF);
}

static bool task_is_fg_ux(struct task_struct *tsk)
{
	struct pid *top;
	bool is_top = false;

	if (!tsk)
		return false;
	if (marble_sa_task_ux(tsk) || rt_task(tsk) || dl_task(tsk))
		return true;
	rcu_read_lock();
	top = rcu_dereference(marble_sa.top);
	if (top && task_tgid(tsk) == top)
		is_top = true;
	rcu_read_unlock();
	return is_top;
}

/* ---------------- dynamic_readahead ---------------- */
static unsigned long ra_high_wm;
static atomic64_t ra_tuned_readaround = ATOMIC64_INIT(0);
static atomic64_t ra_tuned_readahead = ATOMIC64_INIT(0);

static unsigned long ra_live_high_wm(void)
{
	pg_data_t *pgdat = NODE_DATA(0);
	unsigned long wm = 0;
	int zid;

	if (!pgdat)
		return READ_ONCE(ra_high_wm);
	for (zid = 0; zid < MAX_NR_ZONES; zid++) {
		struct zone *z = &pgdat->node_zones[zid];

		if (populated_zone(z))
			wm += high_wmark_pages(z);
	}
	return wm ?: READ_ONCE(ra_high_wm);
}

static int ra_pressure_level(void)
{
	static unsigned long last_jiffies;
	static int last_level;
	unsigned long now = jiffies;
	unsigned long prev = smp_load_acquire(&last_jiffies);
	unsigned long wm, free_pg, total_pg, low_thresh, crit_thresh;
	long avail_pg;
	int level = 0;

	if (prev && time_before(now, prev + HZ / 10))
		return READ_ONCE(last_level);

	wm = ra_live_high_wm();
	if (wm) {
		free_pg = global_zone_page_state(NR_FREE_PAGES);
		if (free_pg < wm) {
			/*
			 * Gate readahead throttling on real si_mem_available(): NR_FREE_PAGES
			 * normally hovers near WMARK_HIGH while GiB of clean page cache remain
			 * available. Never crush cold-launch I/O when memory is plentiful.
			 */
			total_pg = totalram_pages();
			avail_pg = si_mem_available();
			low_thresh = min_t(unsigned long, total_pg / 8, SZ_1G >> PAGE_SHIFT);
			crit_thresh = min_t(unsigned long, total_pg / 16, SZ_512M >> PAGE_SHIFT);

			if (avail_pg < (long)crit_thresh && free_pg < (wm >> 1))
				level = 2;
			else if (avail_pg < (long)low_thresh)
				level = 1;
		}
	}

	WRITE_ONCE(last_level, level);
	smp_store_release(&last_jiffies, now ? now : 1UL);
	return level;
}

static bool is_lowmem(void)
{
	return ra_pressure_level() > 0;
}

static unsigned int effective_bg_ra_pages(void)
{
	unsigned int pages = READ_ONCE(background_ra_pages);

	if (pages)
		return pages;
	pages = READ_ONCE(oplus_background_ra_pages);
	if (pages && oplus_background_task(current, 900))
		return pages;
	return 0;
}

static void vh_tune_mmap_readaround(void *unused, unsigned int ra_pages,
				    pgoff_t offset, pgoff_t *start,
				    unsigned int *size,
				    unsigned int *async_size)
{
	unsigned int fa, bg_pages;

	if (!READ_ONCE(ra_enable))
		return;

	fa = READ_ONCE(oplus_fault_around);
	if (fa == 0) {
		*start = offset;
		*size = 1;
		*async_size = 0;
		return;
	}

	if (task_is_fg_ux(current) || marble_osvelte_test_scene(MM_SCENE_CAMERA))
		return;

	bg_pages = effective_bg_ra_pages();
	{
		int plevel = ra_pressure_level();

		if (plevel == 1 && !oplus_background_task(current, 250))
			plevel = 0;

		if (bg_pages || plevel > 0) {
			unsigned int win = bg_pages ? bg_pages : ra_pages;

			if (plevel >= 2)
				win = min_t(unsigned int, win, max(8U, win / 4));
			else if (plevel == 1)
				win = min_t(unsigned int, win, max(8U, win / 2));
			*start = offset - min_t(pgoff_t, offset, win / 2);
			*size = win;
			*async_size = win / 4;
			atomic64_inc(&ra_tuned_readaround);
		}
	}
}

static void vh_ra_tuning_max_page(void *unused,
				  struct readahead_control *ractl,
				  unsigned long *max_pages)
{
	unsigned int bg_pages;

	if (!READ_ONCE(ra_enable) || !ractl || !ractl->file)
		return;
	if (task_is_fg_ux(current) || marble_osvelte_test_scene(MM_SCENE_CAMERA))
		return;

	bg_pages = effective_bg_ra_pages();
	if (bg_pages) {
		*max_pages = min_t(unsigned long, *max_pages, bg_pages);
		atomic64_inc(&ra_tuned_readahead);
	}
	{
		int plevel = ra_pressure_level();

		if (plevel == 1 && !oplus_background_task(current, 250))
			plevel = 0;

		if (plevel >= 2) {
			unsigned long cap = max(8UL, ractl->file->f_ra.ra_pages / 4);

			*max_pages = min(*max_pages, cap);
			atomic64_inc(&ra_tuned_readahead);
		} else if (plevel == 1) {
			unsigned long half = max(8UL, ractl->file->f_ra.ra_pages / 2);

			*max_pages = min(*max_pages, half);
			atomic64_inc(&ra_tuned_readahead);
		}
	}
}

/* ---------------- process_reclaim ---------------- */
enum pr_reclaim_type {
	PR_RECLAIM_ANON = 0,
	PR_RECLAIM_FILE = 1,
	PR_RECLAIM_ALL = 2,
};

struct process_reclaim_cmd {
	union {
		struct iovec __user *vec;
		char __user *cmd;
	};
	unsigned int cnt;
	unsigned int max_cnt;
	int readahead;
	unsigned long last_addr;
};

#ifdef CONFIG_COMPAT
struct compat_process_reclaim_cmd {
	union {
		compat_uptr_t vec;
		compat_uptr_t cmd;
	};
	u32 cnt;
	u32 max_cnt;
	s32 readahead;
	compat_ulong_t last_addr;
};
#endif

#define PR_VECT_LEN_LIMIT	(512UL << 20)
#define PR_CMD_LEN		64

static DEFINE_MUTEX(pr_mutex);
static atomic64_t pr_scans = ATOMIC64_INIT(0);
static atomic64_t pr_extents = ATOMIC64_INIT(0);
static atomic64_t pr_canceled = ATOMIC64_INIT(0);
static atomic_t pr_last_pid = ATOMIC_INIT(0);

static bool pr_can_reclaim_vma(struct vm_area_struct *vma)
{
	return !(vma->vm_flags & (VM_LOCKED | VM_HUGETLB | VM_PFNMAP));
}

static bool pr_vma_matches(struct vm_area_struct *vma, enum pr_reclaim_type type)
{
	switch (type) {
	case PR_RECLAIM_ANON:
		return vma_is_anonymous(vma);
	case PR_RECLAIM_FILE:
		return !vma_is_anonymous(vma) && vma->vm_file != NULL;
	case PR_RECLAIM_ALL:
		return vma_is_anonymous(vma) || vma->vm_file != NULL;
	}
	return false;
}

static int pr_should_cancel(struct task_struct *task, struct mm_struct *mm)
{
	if (READ_ONCE(task->mm) != mm)
		return -EPERM;
	if (task_is_fg_ux(task))
		return -EAGAIN;
#ifdef CONFIG_ADVISE_SYSCALLS
	{
		unsigned int min_adj = READ_ONCE(oplus_process_reclaim_min_adj);

		if (min_adj && !oplus_background_task(task, min_adj))
			return -EAGAIN;
	}
#endif
	if (READ_ONCE(task->__state) == TASK_RUNNING)
		return -EBUSY;
	return 0;
}

static ssize_t pr_scan_task(struct task_struct *task, const char *type_str,
			    struct iovec *vec, unsigned int max_cnt,
			    unsigned long *last_addr, int readahead)
{
	enum pr_reclaim_type type;
	struct mm_struct *mm;
	struct vm_area_struct *vma;
	struct vma_iterator vmi;
	unsigned long start = 0, end = 0;
	unsigned int idx = 0;
	int ret = 0;

	if (task == current->group_leader)
		return -EINVAL;

	if (!strcmp(type_str, "file"))
		type = PR_RECLAIM_FILE;
	else if (!strcmp(type_str, "anon"))
		type = PR_RECLAIM_ANON;
	else if (!strcmp(type_str, "all"))
		type = PR_RECLAIM_ALL;
	else
		return -EINVAL;

	mm = get_task_mm(task);
	if (!mm)
		return -EINVAL;

	vma_iter_init(&vmi, mm, 0);
	mmap_read_lock(mm);
	for_each_vma(vmi, vma) {
		if (is_vm_hugetlb_page(vma))
			continue;
		if (!readahead) {
			if (vma->vm_end <= *last_addr)
				continue;
			if (!pr_can_reclaim_vma(vma))
				continue;
		}

		if (pr_vma_matches(vma, type)) {
			if (!start) {
				start = vma->vm_start;
				end = vma->vm_end;
			} else if (vma->vm_start == end &&
				   end - start < PR_VECT_LEN_LIMIT) {
				end = vma->vm_end;
			} else {
				if (idx >= max_cnt)
					break;
				vec[idx].iov_base = (void __user *)start;
				vec[idx].iov_len = (size_t)(end - start);
				*last_addr = end;
				idx++;
				start = vma->vm_start;
				end = vma->vm_end;
			}
		} else if (start) {
			if (idx >= max_cnt)
				break;
			vec[idx].iov_base = (void __user *)start;
			vec[idx].iov_len = (size_t)(end - start);
			*last_addr = end;
			idx++;
			start = 0;
			end = 0;
		}

		if (!readahead) {
			ret = pr_should_cancel(task, mm);
			if (ret) {
				atomic64_inc(&pr_canceled);
				break;
			}
		}
	}

	if (!ret && start && idx < max_cnt) {
		vec[idx].iov_base = (void __user *)start;
		vec[idx].iov_len = (size_t)(end - start);
		*last_addr = end;
		idx++;
	}

	mmap_read_unlock(mm);
	mmput(mm);

	if (ret)
		return ret;
	atomic64_inc(&pr_scans);
	atomic64_add(idx, &pr_extents);
	atomic_set(&pr_last_pid, task->tgid);
	return (ssize_t)idx;
}

static long pr_run_cmd(struct process_reclaim_cmd *cmd, bool is_compat,
		       unsigned long arg)
{
	char cmdline[PR_CMD_LEN];
	char type_buf[12] = { 0 };
	const char __user *ucmd_in;
	void __user *uvec_out;
	struct iovec *vec;
	struct task_struct *tsk;
	size_t vec_bytes;
	unsigned long last_addr;
	pid_t pid = 0;
	ssize_t ret;

	if (!capable(CAP_SYS_PTRACE) && !capable(CAP_SYS_ADMIN))
		return -EPERM;
	if (!READ_ONCE(process_reclaim_enable))
		return -EPERM;
	ucmd_in = cmd->cmd;
	uvec_out = cmd->vec;
	if (!cmd->cnt || !cmd->max_cnt || !ucmd_in ||
	    cmd->cnt >= PR_CMD_LEN || cmd->max_cnt > UIO_MAXIOV * 2)
		return -EINVAL;
	if (check_mul_overflow((size_t)cmd->max_cnt, sizeof(*vec), &vec_bytes))
		return -EOVERFLOW;

	memset(cmdline, 0, sizeof(cmdline));
	if (copy_from_user(cmdline, ucmd_in, cmd->cnt))
		return -EFAULT;
	cmdline[cmd->cnt] = '\0';
	if (sscanf(strim(cmdline), "%d %11s", &pid, type_buf) != 2 || pid <= 0)
		return -EINVAL;

	vec = kvcalloc(cmd->max_cnt, sizeof(*vec), GFP_KERNEL);
	if (!vec)
		return -ENOMEM;

	if (!mutex_trylock(&pr_mutex)) {
		kvfree(vec);
		return -EAGAIN;
	}

	rcu_read_lock();
	tsk = find_task_by_vpid(pid);
	if (!tsk) {
		rcu_read_unlock();
		mutex_unlock(&pr_mutex);
		kvfree(vec);
		return -ESRCH;
	}
	tsk = tsk->group_leader;
	get_task_struct(tsk);
	rcu_read_unlock();

	last_addr = cmd->last_addr;
	ret = pr_scan_task(tsk, type_buf, vec, cmd->max_cnt, &last_addr,
			   cmd->readahead);
	put_task_struct(tsk);
	mutex_unlock(&pr_mutex);

	if (ret > 0) {
		void __user *uvec = uvec_out;

#ifdef CONFIG_COMPAT
		if (is_compat) {
			struct compat_iovec *cvec;
			ssize_t i;

			cvec = kvcalloc(ret, sizeof(*cvec), GFP_KERNEL);
			if (!cvec) {
				kvfree(vec);
				return -ENOMEM;
			}
			for (i = 0; i < ret; i++) {
				cvec[i].iov_base = ptr_to_compat(vec[i].iov_base);
				cvec[i].iov_len = (compat_size_t)vec[i].iov_len;
			}
			if (copy_to_user(uvec, cvec, (size_t)ret * sizeof(*cvec))) {
				kvfree(cvec);
				kvfree(vec);
				return -EFAULT;
			}
			kvfree(cvec);
		} else
#endif
		{
			if (copy_to_user(uvec, vec, (size_t)ret * sizeof(*vec))) {
				kvfree(vec);
				return -EFAULT;
			}
		}

		cmd->last_addr = last_addr;
		cmd->cnt = (unsigned int)ret;
#ifdef CONFIG_COMPAT
		if (is_compat) {
			struct compat_process_reclaim_cmd ccmd = {
				.vec = ptr_to_compat(uvec_out),
				.cnt = cmd->cnt,
				.max_cnt = cmd->max_cnt,
				.readahead = cmd->readahead,
				.last_addr = (compat_ulong_t)cmd->last_addr,
			};

			if (copy_to_user((void __user *)arg, &ccmd, sizeof(ccmd))) {
				kvfree(vec);
				return -EFAULT;
			}
		} else
#endif
		{
			if (copy_to_user((void __user *)arg, cmd, sizeof(*cmd))) {
				kvfree(vec);
				return -EFAULT;
			}
		}
	}

	kvfree(vec);
	return ret;
}

static long pr_ioctl(struct file *file, unsigned int unused_cmd,
		     unsigned long arg)
{
	struct process_reclaim_cmd cmd;

	if (copy_from_user(&cmd, (void __user *)arg, sizeof(cmd)))
		return -EFAULT;
	return pr_run_cmd(&cmd, false, arg);
}

#ifdef CONFIG_COMPAT
static long pr_compat_ioctl(struct file *file, unsigned int unused_cmd,
			    unsigned long arg)
{
	struct compat_process_reclaim_cmd ccmd;
	struct process_reclaim_cmd cmd = { 0 };
	compat_uptr_t uptr;
	u32 cnt, max_cnt;
	s32 readahead;
	compat_ulong_t last_addr;

	if (copy_from_user(&ccmd, (void __user *)arg, sizeof(ccmd)))
		return -EFAULT;
	uptr = ccmd.vec;
	cnt = ccmd.cnt;
	max_cnt = ccmd.max_cnt;
	readahead = ccmd.readahead;
	last_addr = ccmd.last_addr;

	cmd.vec = compat_ptr(uptr);
	cmd.cnt = cnt;
	cmd.max_cnt = max_cnt;
	cmd.readahead = readahead;
	cmd.last_addr = last_addr;
	return pr_run_cmd(&cmd, true, arg);
}
#endif

static int pr_status_show(struct seq_file *m, void *unused)
{
	seq_printf(m,
		   "enable: %d\n"
		   "scans: %lld\n"
		   "extents: %lld\n"
		   "canceled: %lld\n"
		   "last_pid: %d\n",
		   READ_ONCE(process_reclaim_enable),
		   atomic64_read(&pr_scans),
		   atomic64_read(&pr_extents),
		   atomic64_read(&pr_canceled),
		   atomic_read(&pr_last_pid));
	return 0;
}

static int pr_status_open(struct inode *inode, struct file *file)
{
	return single_open(file, pr_status_show, NULL);
}

static const struct proc_ops pr_proc_ops = {
	.proc_open = pr_status_open,
	.proc_read = seq_read,
	.proc_ioctl = pr_ioctl,
#ifdef CONFIG_COMPAT
	.proc_compat_ioctl = pr_compat_ioctl,
#endif
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

static int pr_enable_show(struct seq_file *m, void *unused)
{
	seq_printf(m, "%d\n", READ_ONCE(process_reclaim_enable));
	return 0;
}

static int pr_enable_open(struct inode *inode, struct file *file)
{
	return single_open(file, pr_enable_show, NULL);
}

static ssize_t pr_enable_write(struct file *file, const char __user *buf,
			       size_t count, loff_t *ppos)
{
	char kbuf[16];
	unsigned int val;

	if (!ext_caller_allowed())
		return -EPERM;
	if (!count || count >= sizeof(kbuf))
		return -EINVAL;
	if (copy_from_user(kbuf, buf, count))
		return -EFAULT;
	if (memchr(kbuf, '\0', count))
		return -EINVAL;
	kbuf[count] = '\0';
	if (kstrtouint(strim(kbuf), 10, &val) || val > 1)
		return -EINVAL;
	WRITE_ONCE(process_reclaim_enable, (int)val);
	return count;
}

static const struct proc_ops pr_enable_ops = {
	.proc_open = pr_enable_open,
	.proc_read = seq_read,
	.proc_write = pr_enable_write,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

/* ---------------- sigkill_diagnosis ---------------- */
#define SIGKILL_RECORD_SIZE	20
#define SK_SYSTEM_UID		1000
#define SK_APP_UID		10000

struct sigkill_record {
	u32 caller_pid;
	u32 caller_uid;
	u32 killer_pid;
	u32 killer_uid;
};

struct sigkill_ring {
	struct sigkill_record items[SIGKILL_RECORD_SIZE];
	int idx;
	int cnt;
	spinlock_t lock;
};

static struct sigkill_ring *g_sigkills;

static void vh_do_send_sig_info(void *unused, int sig,
				struct task_struct *killer,
				struct task_struct *dst)
{
	struct sigkill_ring *ring = READ_ONCE(g_sigkills);
	const struct cred *kcred, *dcred;
	uid_t kuid, duid;
	u32 kpid, dpid;
	unsigned long flags;
	int pos;

	if (sig != SIGKILL || !ring || !killer || !dst)
		return;

	rcu_read_lock();
	kcred = __task_cred(killer);
	dcred = __task_cred(dst);
	if (!kcred || !dcred) {
		rcu_read_unlock();
		return;
	}
	kuid = __kuid_val(kcred->uid);
	duid = __kuid_val(dcred->uid);
	rcu_read_unlock();

	/* Self-kill filter matching ColorOS Athena contract. */
	kpid = killer->tgid;
	dpid = dst->tgid;
	if (duid < SK_SYSTEM_UID)
		return;
	if (duid < SK_APP_UID && dpid != kpid)
		return;
	if (duid >= SK_APP_UID && duid != kuid && dpid != kpid)
		return;

	spin_lock_irqsave(&ring->lock, flags);
	pos = ring->idx;
	ring->items[pos].caller_pid = kpid;
	ring->items[pos].caller_uid = kuid;
	ring->items[pos].killer_pid = dpid;
	ring->items[pos].killer_uid = duid;
	ring->idx = (pos + 1) % SIGKILL_RECORD_SIZE;
	if (ring->cnt < SIGKILL_RECORD_SIZE)
		ring->cnt++;
	spin_unlock_irqrestore(&ring->lock, flags);
}

static int sigkill_reason_show(struct seq_file *m, void *unused)
{
	struct sigkill_ring *ring = READ_ONCE(g_sigkills);
	struct sigkill_record snap[SIGKILL_RECORD_SIZE];
	unsigned long flags;
	int i, cnt, start;

	if (!ring)
		return 0;

	spin_lock_irqsave(&ring->lock, flags);
	cnt = ring->cnt;
	start = ring->idx - 1;
	for (i = 0; i < cnt; i++) {
		int j = start - i;

		if (j < 0)
			j += SIGKILL_RECORD_SIZE;
		snap[i] = ring->items[j];
	}
	spin_unlock_irqrestore(&ring->lock, flags);

	for (i = 0; i < cnt; i++) {
		seq_printf(m, "%u,%u,%u,%u\n",
			   snap[i].killer_pid, snap[i].killer_uid,
			   snap[i].caller_pid, snap[i].caller_uid);
	}
	return 0;
}

/* ---------------- zram_opt (6.6-compatible) ---------------- */
#if IS_ENABLED(CONFIG_OPLUS_HYBRIDSWAP)
extern bool free_zram_is_ok(void);
#else
static inline bool free_zram_is_ok(void)
{
	return true;
}
#endif

struct dynamic_direct_swap_cfg {
	unsigned int swappiness;
	unsigned int threshold_mb;
};

static DEFINE_SEQLOCK(dyn_direct_swap_lock);
static struct dynamic_direct_swap_cfg dyn_direct_swap __read_mostly;
static atomic64_t zram_swap_zeroed = ATOMIC64_INIT(0);
static atomic64_t zram_throttle_bypassed = ATOMIC64_INIT(0);
static atomic64_t zram_ra_order_bypassed = ATOMIC64_INIT(0);
static atomic64_t mglru_abort_bypassed = ATOMIC64_INIT(0);

static struct dynamic_direct_swap_cfg read_dyn_direct_swap(void)
{
	struct dynamic_direct_swap_cfg cfg;
	unsigned int seq;

	do {
		seq = read_seqbegin(&dyn_direct_swap_lock);
		cfg = dyn_direct_swap;
	} while (read_seqretry(&dyn_direct_swap_lock, seq));
	return cfg;
}

static bool task_is_direct_swap_protected(struct task_struct *tsk)
{
	if (!tsk)
		return false;
	return task_is_fg_ux(tsk) || tsk->prio == MAX_RT_PRIO ||
	       task_is_im_sf(tsk);
}

static bool free_swap_is_ok(void)
{
	static unsigned long last_jiffies;
	static bool last_ok = true;
	unsigned int min_pct = READ_ONCE(zram_min_free_pct);
	unsigned long now = jiffies;
	unsigned long prev;
	struct sysinfo si;
	bool ok;

	if (!min_pct)
		return true;
	prev = smp_load_acquire(&last_jiffies);
	if (prev && time_before(now, prev + HZ / 10))
		return READ_ONCE(last_ok);
	si_swapinfo(&si);
	if (!si.totalswap)
		ok = false;
	else
		ok = si.freeswap * 100ULL >= si.totalswap * (unsigned long long)min_pct;
	WRITE_ONCE(last_ok, ok);
	smp_store_release(&last_jiffies, now ? now : 1UL);
	return ok;
}

static void vh_tune_swappiness(void *unused, int *swappiness)
{
	(void)unused;
	if (!swappiness)
		return;
	if (!free_swap_is_ok() || !free_zram_is_ok()) {
		*swappiness = 0;
		atomic64_inc(&zram_swap_zeroed);
		return;
	}
	if (*swappiness == 0)
		return;
	if (current_is_kswapd()) {
		int base = READ_ONCE(sysctl_marble_kswapd_swappiness);

		if (base <= 0)
			base = *swappiness;
		if (base > 0)
			*swappiness = oplus_kswapd_swappiness(base);
	} else if (!strncmp(current->comm, "hybridswapd:",
			    sizeof("hybridswapd:") - 1)) {
		*swappiness = READ_ONCE(oplus_swapd_swappiness);
	} else if (
#ifdef CONFIG_PSI
		   current->in_memstall &&
#endif
		   current->reclaim_state && current->mm &&
		   !(current->flags & (PF_KTHREAD | PF_EXITING))) {
		/* __perform_reclaim() sets PF_MEMALLOC before try_to_free_pages().
		 * True direct-reclaim stalls enter psi_memstall_enter() (in_memstall=1),
		 * whereas proactive memory.reclaim / lru_gen scans leave in_memstall=0.
		 */
		struct dynamic_direct_swap_cfg dcfg = read_dyn_direct_swap();
		unsigned long nr_inactive_file =
			global_node_page_state(NR_INACTIVE_FILE);

		if (dcfg.threshold_mb &&
		    nr_inactive_file >= ((unsigned long)dcfg.threshold_mb << (20 - PAGE_SHIFT)) &&
		    task_is_direct_swap_protected(current)) {
			*swappiness = (int)dcfg.swappiness;
		} else {
			int direct = READ_ONCE(oplus_direct_swappiness);
			unsigned long nr_file =
				global_node_page_state(NR_ACTIVE_FILE) +
				nr_inactive_file;

			/* Match OPlus upstream zram_opt.c: preserve swappiness when file cache <= 512 MiB. */
			if (direct > 0 && nr_file > (SZ_512M >> PAGE_SHIFT))
				*swappiness = direct;
		}
	}
}

static void vh_throttle_direct_reclaim_bypass(void *unused, bool *bypass)
{
	if (*bypass)
		return;
	if (task_is_fg_ux(current) || current->prio == MAX_RT_PRIO ||
	    task_is_im_sf(current) ||
	    marble_osvelte_test_scene(MM_SCENE_CAMERA)) {
		*bypass = true;
		atomic64_inc(&zram_throttle_bypassed);
	}
}

static void vh_mglru_should_abort_scan_order(void *unused, unsigned int order,
					     bool *bypass)
{
	/* Abort excess MGLRU scanning for foreground/UX order-0 direct reclaim
	 * once eligible zones satisfy WMARK_HIGH + MIN_LRU_BATCH (vmscan.c).
	 */
	if (*bypass || order != 0 || current_is_kswapd())
		return;
	if (task_is_fg_ux(current) ||
	    marble_osvelte_test_scene(MM_SCENE_CAMERA)) {
		*bypass = true;
		atomic64_inc(&mglru_abort_bypassed);
	}
}

static void vh_page_cache_ra_order_bypass(void *unused,
					  struct readahead_control *ractl,
					  struct file_ra_state *ra,
					  int new_order, gfp_t *gfp,
					  bool *bypass)
{
	unsigned int mode = READ_ONCE(ra_order_bypass);

	if (*bypass || !mode)
		return;
	if (mode >= 2 || is_lowmem()) {
		*bypass = true;
		atomic64_inc(&zram_ra_order_bypassed);
	}
}

static void vh_init_adjust_zone_wmark(void *unused, struct zone *zone,
				      u64 interval)
{
	unsigned int efk = READ_ONCE(extra_free_kbytes);
	unsigned long lowmem_pages = 0;
	unsigned long delta;
	int zid;
	pg_data_t *pgdat = NODE_DATA(0);

	if (!efk || !zone || is_highmem(zone))
		return;
	for (zid = 0; zid < MAX_NR_ZONES; zid++) {
		struct zone *z = &pgdat->node_zones[zid];

		if (populated_zone(z) && !is_highmem(z))
			lowmem_pages += zone_managed_pages(z);
	}
	if (!lowmem_pages)
		return;
	delta = efk >> (PAGE_SHIFT - 10);
	delta = div64_ul(delta * zone_managed_pages(zone), lowmem_pages);
	{
		unsigned long cap = zone_managed_pages(zone) / 2;

		delta = min(delta, zone_managed_pages(zone) / 4);
		if (zone->_watermark[WMARK_PROMO] < cap)
			delta = min(delta, cap - zone->_watermark[WMARK_PROMO]);
		else
			delta = 0;
	}
	zone->_watermark[WMARK_LOW] += delta;
	zone->_watermark[WMARK_HIGH] += delta;
	zone->_watermark[WMARK_PROMO] += delta;
}

static int zram_opt_stat_show(struct seq_file *m, void *unused)
{
	struct sysinfo si;

	si_swapinfo(&si);
	seq_printf(m,
		   "zram_enabled: %d\n"
		   "zram_tracking: %d\n"
		   "zram_writeback: %d\n"
		   "zram_multi_comp: %d\n"
		   "zram_actime: %d\n"
		   "totalswap_pages: %lu\n"
		   "freeswap_pages: %lu\n"
		   "min_free_pct: %u\n"
		   "ra_order_bypass: %u\n"
		   "extra_free_kbytes: %u\n"
		   "swappiness_zeroed: %lld\n"
		   "throttle_bypassed: %lld\n"
		   "mglru_abort_bypassed: %lld\n"
		   "ra_order_bypassed: %lld\n"
		   "ra_tuned_readaround: %lld\n"
		   "ra_tuned_readahead: %lld\n",
		   IS_ENABLED(CONFIG_ZRAM) ? 1 : 0,
		   IS_ENABLED(CONFIG_ZRAM_MEMORY_TRACKING) ? 1 : 0,
		   IS_ENABLED(CONFIG_ZRAM_WRITEBACK) ? 1 : 0,
		   IS_ENABLED(CONFIG_ZRAM_MULTI_COMP) ? 1 : 0,
		   IS_ENABLED(CONFIG_ZRAM_TRACK_ENTRY_ACTIME) ? 1 : 0,
		   si.totalswap, si.freeswap,
		   READ_ONCE(zram_min_free_pct),
		   READ_ONCE(ra_order_bypass),
		   READ_ONCE(extra_free_kbytes),
		   atomic64_read(&zram_swap_zeroed),
		   atomic64_read(&zram_throttle_bypassed),
		   atomic64_read(&mglru_abort_bypassed),
		   atomic64_read(&zram_ra_order_bypassed),
		   atomic64_read(&ra_tuned_readaround),
		   atomic64_read(&ra_tuned_readahead));
	return 0;
}

static int zram_opt_stat_open(struct inode *inode, struct file *file)
{
	return single_open(file, zram_opt_stat_show, NULL);
}

static ssize_t zram_opt_stat_write(struct file *file, const char __user *buf,
				   size_t count, loff_t *ppos)
{
	char kbuf[64];
	char *val_str, *key;
	unsigned int val;

	if (!ext_caller_allowed())
		return -EPERM;
	if (!count || count >= sizeof(kbuf))
		return -EINVAL;
	if (copy_from_user(kbuf, buf, count))
		return -EFAULT;
	if (memchr(kbuf, '\0', count))
		return -EINVAL;
	kbuf[count] = '\0';

	val_str = strim(kbuf);
	key = strsep(&val_str, "=");
	if (!val_str || kstrtouint(val_str, 0, &val))
		return -EINVAL;

	if (!strcmp(key, "min_free_pct") && val <= 50)
		WRITE_ONCE(zram_min_free_pct, val);
	else if (!strcmp(key, "ra_order_bypass") && val <= 2)
		WRITE_ONCE(ra_order_bypass, val);
	else if (!strcmp(key, "extra_free_kbytes") && val <= (256U << 10))
		WRITE_ONCE(extra_free_kbytes, val);
	else
		return -EINVAL;
	return count;
}

static const struct proc_ops zram_opt_stat_ops = {
	.proc_open = zram_opt_stat_open,
	.proc_read = seq_read,
	.proc_write = zram_opt_stat_write,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

static int dyn_direct_swap_show(struct seq_file *m, void *unused)
{
	struct dynamic_direct_swap_cfg cfg = read_dyn_direct_swap();

	seq_printf(m, "%u %u\n", cfg.swappiness, cfg.threshold_mb);
	return 0;
}

static int dyn_direct_swap_open(struct inode *inode, struct file *file)
{
	return single_open(file, dyn_direct_swap_show, NULL);
}

static int parse_dyn_direct_swap(const char *str, unsigned int *swap_out,
				 unsigned int *thresh_out)
{
	int swappiness, threshold_mb;
	char trailing;

	if (sscanf(str, "%d %d %c", &swappiness, &threshold_mb, &trailing) != 2)
		return -EINVAL;
	if (swappiness < 0 || swappiness > MAX_SWAPPINESS ||
	    threshold_mb < 0 || threshold_mb > (INT_MAX >> (20 - PAGE_SHIFT)))
		return -EINVAL;
	*swap_out = (unsigned int)swappiness;
	*thresh_out = (unsigned int)threshold_mb;
	return 0;
}

static ssize_t dyn_direct_swap_write(struct file *file, const char __user *buf,
				     size_t count, loff_t *ppos)
{
	char kbuf[64];
	unsigned int swappiness, threshold_mb;

	if (!ext_caller_allowed())
		return -EPERM;
	if (!count || count >= sizeof(kbuf))
		return -EINVAL;
	if (copy_from_user(kbuf, buf, count))
		return -EFAULT;
	if (memchr(kbuf, '\0', count))
		return -EINVAL;
	kbuf[count] = '\0';

	if (parse_dyn_direct_swap(strim(kbuf), &swappiness, &threshold_mb))
		return -EINVAL;

	write_seqlock(&dyn_direct_swap_lock);
	dyn_direct_swap.swappiness = swappiness;
	dyn_direct_swap.threshold_mb = threshold_mb;
	write_sequnlock(&dyn_direct_swap_lock);
	return count;
}

static const struct proc_ops dyn_direct_swap_ops = {
	.proc_open = dyn_direct_swap_open,
	.proc_read = seq_read,
	.proc_write = dyn_direct_swap_write,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

static struct proc_dir_entry *pr_entry;
static struct proc_dir_entry *pr_enable_entry;
static struct proc_dir_entry *pr_root_link;
static struct proc_dir_entry *sigkill_entry;
static struct proc_dir_entry *zram_stat_entry;
static struct proc_dir_entry *dyn_direct_swap_entry;

static int __init oplus_mm_reclaim_ext_init(void)
{
	pg_data_t *pgdat = NODE_DATA(0);
	unsigned long wm = 0;
	int zid, ret;

	for (zid = 0; zid < MAX_NR_ZONES; zid++) {
		struct zone *z = &pgdat->node_zones[zid];

		if (populated_zone(z))
			wm += high_wmark_pages(z);
	}
	WRITE_ONCE(ra_high_wm, wm);

	g_sigkills = kzalloc(sizeof(*g_sigkills), GFP_KERNEL);
	if (!g_sigkills)
		return -ENOMEM;
	spin_lock_init(&g_sigkills->lock);

	ret = register_trace_android_vh_tune_mmap_readaround(
		vh_tune_mmap_readaround, NULL);
	if (ret)
		goto err_mem;
	ret = register_trace_android_vh_ra_tuning_max_page(
		vh_ra_tuning_max_page, NULL);
	if (ret)
		goto err_h1;
	ret = register_trace_android_vh_do_send_sig_info(
		vh_do_send_sig_info, NULL);
	if (ret)
		goto err_h2;
	ret = register_trace_android_vh_tune_swappiness(
		vh_tune_swappiness, NULL);
	if (ret)
		goto err_h3;
	ret = register_trace_android_vh_throttle_direct_reclaim_bypass(
		vh_throttle_direct_reclaim_bypass, NULL);
	if (ret)
		goto err_h4;
	ret = register_trace_android_vh_page_cache_ra_order_bypass(
		vh_page_cache_ra_order_bypass, NULL);
	if (ret)
		goto err_h5;
	ret = register_trace_android_vh_init_adjust_zone_wmark(
		vh_init_adjust_zone_wmark, NULL);
	if (ret)
		goto err_h6;
	ret = register_trace_android_vh_mglru_should_abort_scan_order(
		vh_mglru_should_abort_scan_order, NULL);
	if (ret)
		goto err_h7_mglru;

	if (oplus_mem_proc_dir) {
		pr_entry = proc_create("process_reclaim", 0660,
				       oplus_mem_proc_dir, &pr_proc_ops);
		pr_enable_entry = proc_create("process_reclaim_enable", 0660,
					      oplus_mem_proc_dir, &pr_enable_ops);
		sigkill_entry = proc_create_single("sigkill_reason", 0444,
						   oplus_mem_proc_dir,
						   sigkill_reason_show);
		zram_stat_entry = proc_create("zram_opt_stat", 0660,
					      oplus_mem_proc_dir,
					      &zram_opt_stat_ops);
		dyn_direct_swap_entry = proc_create("dynamic_direct_swappiness",
						    0660, oplus_mem_proc_dir,
						    &dyn_direct_swap_ops);
		if (pr_entry) {
			proc_set_user(pr_entry, GLOBAL_ROOT_UID, KGIDT_INIT(1000));
			pr_root_link = proc_symlink("process_reclaim", NULL,
						    "oplus_mem/process_reclaim");
		}
		if (pr_enable_entry)
			proc_set_user(pr_enable_entry, GLOBAL_ROOT_UID,
				      KGIDT_INIT(1000));
		if (zram_stat_entry)
			proc_set_user(zram_stat_entry, GLOBAL_ROOT_UID,
				      KGIDT_INIT(1000));
		if (dyn_direct_swap_entry)
			proc_set_user(dyn_direct_swap_entry, GLOBAL_ROOT_UID,
				      KGIDT_INIT(1000));
	}

	pr_info("initialized (high_wm=%lu ra=%d pr=%d zram_min_free=%u%%)\n",
		wm, ra_enable, process_reclaim_enable, zram_min_free_pct);
	return 0;

err_h7_mglru:
	unregister_trace_android_vh_init_adjust_zone_wmark(
		vh_init_adjust_zone_wmark, NULL);
err_h6:
	unregister_trace_android_vh_page_cache_ra_order_bypass(
		vh_page_cache_ra_order_bypass, NULL);
err_h5:
	unregister_trace_android_vh_throttle_direct_reclaim_bypass(
		vh_throttle_direct_reclaim_bypass, NULL);
err_h4:
	unregister_trace_android_vh_tune_swappiness(vh_tune_swappiness, NULL);
err_h3:
	unregister_trace_android_vh_do_send_sig_info(vh_do_send_sig_info, NULL);
err_h2:
	unregister_trace_android_vh_ra_tuning_max_page(
		vh_ra_tuning_max_page, NULL);
err_h1:
	unregister_trace_android_vh_tune_mmap_readaround(
		vh_tune_mmap_readaround, NULL);
	tracepoint_synchronize_unregister();
err_mem:
	kfree(g_sigkills);
	g_sigkills = NULL;
	return ret;
}

static void __exit oplus_mm_reclaim_ext_exit(void)
{
	proc_remove(pr_root_link);
	pr_root_link = NULL;
	proc_remove(dyn_direct_swap_entry);
	dyn_direct_swap_entry = NULL;
	proc_remove(zram_stat_entry);
	zram_stat_entry = NULL;
	proc_remove(sigkill_entry);
	sigkill_entry = NULL;
	proc_remove(pr_enable_entry);
	pr_enable_entry = NULL;
	proc_remove(pr_entry);
	pr_entry = NULL;

	unregister_trace_android_vh_mglru_should_abort_scan_order(
		vh_mglru_should_abort_scan_order, NULL);
	unregister_trace_android_vh_init_adjust_zone_wmark(
		vh_init_adjust_zone_wmark, NULL);
	unregister_trace_android_vh_page_cache_ra_order_bypass(
		vh_page_cache_ra_order_bypass, NULL);
	unregister_trace_android_vh_throttle_direct_reclaim_bypass(
		vh_throttle_direct_reclaim_bypass, NULL);
	unregister_trace_android_vh_tune_swappiness(vh_tune_swappiness, NULL);
	unregister_trace_android_vh_do_send_sig_info(vh_do_send_sig_info, NULL);
	unregister_trace_android_vh_ra_tuning_max_page(
		vh_ra_tuning_max_page, NULL);
	unregister_trace_android_vh_tune_mmap_readaround(
		vh_tune_mmap_readaround, NULL);
	tracepoint_synchronize_unregister();

	kfree(g_sigkills);
	g_sigkills = NULL;
	pr_info("exited cleanly\n");
}

module_init(oplus_mm_reclaim_ext_init);
module_exit(oplus_mm_reclaim_ext_exit);
MODULE_SOFTDEP("pre: oplus_bsp_sched_assist oplus_bsp_mm_osvelte zram");
MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("Marble ColorOS dynamic_readahead, process_reclaim, sigkill_diagnosis, zram_opt");
