// SPDX-License-Identifier: GPL-2.0-only
/*
 * Marble P2 OPlus mm_osvelte (Linux 6.6.165 native — ZERO kallsyms / ZERO kprobes).
 *
 * Implements:
 * - /dev/osvelte misc device:
 *     0xFA common ioctl (GET_VERSION, SET_SCENE, CLEAR_SCENE)
 *     0xFB proc-memstat ioctl (CMD_PROC_MS_PID, CMD_PROC_MS_SIZE, CMD_PROC_MS_SIZE_UID)
 *     0xAE 512 KiB circular logger ioctl + read/write/__poll_t poll
 * - /proc/osvelte/{info,lowmem_dbg,bg_kthread,kswapd_like_kthread,
 *                  dma_buf/{bufinfo,procinfo},gpu/procinfo}
 * - /sys/kernel/oplus_mm/osvelte/common/stats (vmscan direct reclaim, kswapd wakeup,
 *   lru_shrink_inactive counters)
 */
#include <linux/atomic.h>
#include <linux/compat.h>
#include <linux/cpumask.h>
#include <linux/cred.h>
#include <linux/dma-buf.h>
#include <linux/dma-resv.h>
#include <linux/fdtable.h>
#include <linux/fs.h>
#include <linux/hashtable.h>
#include <linux/kobject.h>
#include <linux/marble_mm_osvelte.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/oom.h>
#include <linux/pid.h>
#include <linux/poll.h>
#include <linux/proc_fs.h>
#include <linux/rcupdate.h>
#include <linux/sched/mm.h>
#include <linux/sched/signal.h>
#include <linux/sched/task.h>
#include <linux/seq_file.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/sort.h>
#include <linux/spinlock.h>
#include <linux/swap.h>
#include <linux/sysfs.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>
#include <linux/vmstat.h>
#include <linux/wait.h>
#include <uapi/linux/dma-buf.h>
#include <trace/events/vmscan.h>
#include "../slab.h"

MODULE_IMPORT_NS(MINIDUMP);
MODULE_IMPORT_NS(DMA_BUF);

/* Real C ashmem is CONFIG_ASHMEM=y in Marble 6.6 */
extern int is_ashmem_file(struct file *file);

struct marble_ashmem_area {
	char name[256 + 12]; /* ASHMEM_FULL_NAME_LEN */
	struct list_head unpinned_list;
	struct file *file;
	size_t size;
	unsigned long prot_mask;
};

/* Safe 6.6 PF hole (avoids 6.6 PF_NO_NOTIFY_SIGNAL = 0x00800000) */
#define MARBLE_PF_MEMALLOC_BOOST	PF__HOLE__20000000

#define OSVELTE_MAJOR		0
#define OSVELTE_MINOR		3
#define OSVELTE_PATCH_NUM	12
#define OSVELTE_VERSION		((OSVELTE_MAJOR << 16) | OSVELTE_MINOR)

/* 0xFA Common IOCTL */
#define __COMMONIO			0xFA
#define CMD_OSVELTE_GET_VERSION		_IO(__COMMONIO, 1)
#define CMD_OSVELTE_SET_SCENE		_IO(__COMMONIO, 2)
#define CMD_OSVELTE_CLEAR_SCENE		_IO(__COMMONIO, 3)

struct osvelte_common_header {
	u32 api_version;
	u64 private_data;
	u32 buffer_len;
	char data[];
};

/* 0xFB Proc-Memstat IOCTL (exact donor bit positions!) */
#define __PROC_MSIO			0xFB
#define CMD_PROC_MS_PID			_IO(__PROC_MSIO, 1)
#define CMD_PROC_MS_SIZE		_IO(__PROC_MSIO, 2)
#define CMD_PROC_MS_SIZE_UID		_IO(__PROC_MSIO, 3)

#define PROC_MS_UID			0x1
#define PROC_MS_PID			0x2
#define PROC_MS_PPID			0x4
#define PROC_MS_OOM_SCORE_ADJ		0x8
#define PROC_MS_32BIT			0x10
#define PROC_MS_COMM			0x20
#define PROC_MS_VSS			0x40
#define PROC_MS_ANON			0x80
#define PROC_MS_FILE			0x100
#define PROC_MS_SHMEM			0x200
#define PROC_MS_SWAP			0x400
#define PROC_MS_NR_FDS			0x800
#define PROC_MS_ASHMEM			0x1000
#define PROC_MS_DMABUF			0x2000
#define PROC_MS_PSS			0x4000
#define PROC_MS_NATIVEHEAP		0x8000
#define PROC_MS_JAVAHEAP		0x10000
#define PROC_MS_GPU			0x20000
#define PROC_MS_ITERATE_FD		(PROC_MS_NR_FDS | PROC_MS_ASHMEM | PROC_MS_DMABUF)
#define PROC_MS_ITERATE_VMA		(PROC_MS_PSS | PROC_MS_NATIVEHEAP | PROC_MS_JAVAHEAP)
#define PROC_MS_MAX_SIZE		400U

struct proc_ms {
	char comm[TASK_COMM_LEN];
	u8 is_32bit;
	short oom_score_adj;
	int nr_fds;
	uid_t uid;
	pid_t pid;
	pid_t ppid;
	u32 anon;
	u32 file;
	u32 shmem;
	u32 swap;
	u32 vss;
	u32 rss;
	u32 swap_rss;
	u32 javaheap;
	u32 nativeheap;
	u32 ashmem;
	u32 dmabuf;
	u32 gpu;
};

struct proc_size_ms {
	u32 flags;
	uid_t uid;
	u32 size;
	struct proc_ms arr_ms[];
};

struct proc_pid_ms {
	u32 flags;
	pid_t pid;
	struct proc_ms ms;
};

/* 0xAE Logger IOCTL */
#define __LOGGERIO			0xAE
#define LOGGER_GET_LOG_BUF_SIZE		_IO(__LOGGERIO, 1)
#define LOGGER_GET_LOG_LEN		_IO(__LOGGERIO, 2)
#define LOGGER_GET_NEXT_ENTRY_LEN	_IO(__LOGGERIO, 3)
#define LOGGER_FLUSH_LOG		_IO(__LOGGERIO, 4)
#define LOGGER_GET_VERSION		_IO(__LOGGERIO, 5)
#define LOGGER_SET_VERSION		_IO(__LOGGERIO, 6)

#define OSV_LOG_BUF_SIZE		SZ_512K
#define OSV_LOG_MAX_ENTRY		4076U

struct osv_log_hdr {
	u32 len;
};

struct osv_reader {
	u64 r_seq;
	u32 version;
};

static DEFINE_MUTEX(osv_log_lock);
static u8 *osv_log_buf;
static u64 osv_seq_head;
static u64 osv_seq_tail;
static DECLARE_WAIT_QUEUE_HEAD(osv_log_wq);

/* Tracked kthreads (bg_kthread / kswapd_like_kthread) */
#define OSV_MAX_KTHREADS	32
static DEFINE_MUTEX(osv_kt_lock);
static pid_t osv_bg_kthreads[OSV_MAX_KTHREADS];
static unsigned int osv_bg_kt_nr;
static pid_t osv_ks_kthreads[OSV_MAX_KTHREADS];
static unsigned int osv_ks_kt_nr;

/* VMScan telemetry counters */
static atomic64_t cnt_direct_reclaim;
static atomic64_t cnt_kswapd_wakeup;
static atomic64_t cnt_lru_scanned;
static atomic64_t cnt_lru_reclaimed;

static bool osv_privileged(void)
{
	return uid_eq(current_uid(), GLOBAL_ROOT_UID) ||
	       uid_eq(current_uid(), KUIDT_INIT(1000)) ||
	       capable(CAP_SYS_ADMIN);
}

/* ---------------- Logger Ring Buffer ---------------- */
static inline size_t osv_used_bytes_locked(void)
{
	return (size_t)(osv_seq_tail - osv_seq_head);
}

static void osv_ring_write_at(u64 seq, const void *src, size_t len)
{
	size_t w_off = (size_t)(seq % OSV_LOG_BUF_SIZE);
	size_t first = min(len, OSV_LOG_BUF_SIZE - w_off);

	memcpy(osv_log_buf + w_off, src, first);
	if (len > first)
		memcpy(osv_log_buf, (const u8 *)src + first, len - first);
}

static void osv_ring_read(u64 seq, void *dst, size_t len)
{
	size_t pos = (size_t)(seq % OSV_LOG_BUF_SIZE);
	size_t first = min(len, OSV_LOG_BUF_SIZE - pos);

	memcpy(dst, osv_log_buf + pos, first);
	if (len > first)
		memcpy((u8 *)dst + first, osv_log_buf, len - first);
}

static void osv_drop_oldest_locked(void)
{
	struct osv_log_hdr hdr;
	size_t used = osv_used_bytes_locked();
	size_t total;

	if (used < sizeof(hdr)) {
		WRITE_ONCE(osv_seq_head, osv_seq_tail);
		return;
	}
	osv_ring_read(osv_seq_head, &hdr, sizeof(hdr));
	total = sizeof(hdr) + hdr.len;
	if (!hdr.len || hdr.len > OSV_LOG_MAX_ENTRY || total > used) {
		WRITE_ONCE(osv_seq_head, osv_seq_tail);
		return;
	}
	WRITE_ONCE(osv_seq_head, osv_seq_head + total);
}

static ssize_t osv_dev_write(struct file *file, const char __user *buf, size_t count, loff_t *ppos)
{
	struct osv_log_hdr hdr;
	u8 *tmp;
	size_t total;

	if (!count)
		return 0;
	count = min_t(size_t, count, OSV_LOG_MAX_ENTRY);
	tmp = kmalloc(count, GFP_KERNEL);
	if (!tmp)
		return -ENOMEM;
	if (copy_from_user(tmp, buf, count)) {
		kfree(tmp);
		return -EFAULT;
	}
	hdr.len = (u32)count;
	total = sizeof(hdr) + count;

	mutex_lock(&osv_log_lock);
	while (osv_used_bytes_locked() + total > OSV_LOG_BUF_SIZE)
		osv_drop_oldest_locked();
	osv_ring_write_at(osv_seq_tail, &hdr, sizeof(hdr));
	osv_ring_write_at(osv_seq_tail + sizeof(hdr), tmp, count);
	smp_store_release(&osv_seq_tail, osv_seq_tail + total);
	mutex_unlock(&osv_log_lock);

	kfree(tmp);
	wake_up_interruptible(&osv_log_wq);
	return count;
}

static ssize_t osv_dev_read(struct file *file, char __user *buf, size_t count, loff_t *ppos)
{
	struct osv_reader *rd = file->private_data;
	struct osv_log_hdr hdr;
	u8 *tmp;
	ssize_t ret;

	if (!rd)
		return -EINVAL;

	for (;;) {
		mutex_lock(&osv_log_lock);
		if (rd->r_seq < osv_seq_head || rd->r_seq > osv_seq_tail)
			WRITE_ONCE(rd->r_seq, osv_seq_head);
		if (osv_seq_tail - rd->r_seq >= sizeof(hdr)) {
			osv_ring_read(rd->r_seq, &hdr, sizeof(hdr));
			if (hdr.len && hdr.len <= OSV_LOG_MAX_ENTRY &&
			    osv_seq_tail - rd->r_seq >= sizeof(hdr) + hdr.len)
				break;
			/* Corrupted/incomplete entry: resync to tail and re-wait. */
			WRITE_ONCE(rd->r_seq, osv_seq_tail);
		}
		mutex_unlock(&osv_log_lock);

		if (file->f_flags & O_NONBLOCK)
			return -EAGAIN;
		ret = wait_event_interruptible(osv_log_wq,
					       smp_load_acquire(&osv_seq_tail) > READ_ONCE(osv_seq_head) &&
					       READ_ONCE(rd->r_seq) != smp_load_acquire(&osv_seq_tail));
		if (ret)
			return ret;
	}
	if (count < hdr.len) {
		mutex_unlock(&osv_log_lock);
		return -EINVAL;
	}
	tmp = kmalloc(hdr.len, GFP_KERNEL);
	if (!tmp) {
		mutex_unlock(&osv_log_lock);
		return -ENOMEM;
	}
	osv_ring_read(rd->r_seq + sizeof(hdr), tmp, hdr.len);
	WRITE_ONCE(rd->r_seq, rd->r_seq + sizeof(hdr) + hdr.len);
	mutex_unlock(&osv_log_lock);

	ret = copy_to_user(buf, tmp, hdr.len) ? -EFAULT : (ssize_t)hdr.len;
	kfree(tmp);
	return ret;
}

static __poll_t osv_dev_poll(struct file *file, poll_table *wait)
{
	struct osv_reader *rd = file->private_data;
	__poll_t mask = EPOLLOUT | EPOLLWRNORM;

	poll_wait(file, &osv_log_wq, wait);
	mutex_lock(&osv_log_lock);
	if (rd) {
		if (rd->r_seq < osv_seq_head || rd->r_seq > osv_seq_tail)
			rd->r_seq = osv_seq_head;
		if (rd->r_seq < osv_seq_tail)
			mask |= EPOLLIN | EPOLLRDNORM;
	}
	mutex_unlock(&osv_log_lock);
	return mask;
}

static int osv_dev_open(struct inode *inode, struct file *file)
{
	struct osv_reader *rd = kzalloc(sizeof(*rd), GFP_KERNEL);

	if (!rd)
		return -ENOMEM;
	mutex_lock(&osv_log_lock);
	rd->r_seq = osv_seq_head;
	rd->version = 1;
	mutex_unlock(&osv_log_lock);
	file->private_data = rd;
	return 0;
}

static int osv_dev_release(struct inode *inode, struct file *file)
{
	kfree(file->private_data);
	file->private_data = NULL;
	return 0;
}

/* ---------------- Proc Memstat (0xFB) ---------------- */
#define OSV_DMABUF_DEDUP_MAX	256U

struct osv_fd_ctx {
	u32 flags;
	int nr_fds;
	u64 ashmem_bytes;
	u64 dmabuf_bytes;
	const struct dma_buf **seen_dmabufs;
	unsigned int seen_nr;
	unsigned int seen_cap;
};

static bool osv_dmabuf_seen(struct osv_fd_ctx *ctx, const struct dma_buf *db)
{
	unsigned int i;

	if (!ctx->seen_dmabufs || !ctx->seen_cap)
		return false;
	for (i = 0; i < ctx->seen_nr; i++)
		if (ctx->seen_dmabufs[i] == db)
			return true;
	if (ctx->seen_nr < ctx->seen_cap)
		ctx->seen_dmabufs[ctx->seen_nr++] = db;
	return false;
}

static int osv_fd_cb(const void *data, struct file *file, unsigned int fd)
{
	struct osv_fd_ctx *ctx = (struct osv_fd_ctx *)data;

	ctx->nr_fds++;
	if ((ctx->flags & PROC_MS_DMABUF) && is_dma_buf_file(file)) {
		struct dma_buf *db = file->private_data;

		if (db && !osv_dmabuf_seen(ctx, db))
			ctx->dmabuf_bytes += db->size;
	} else if ((ctx->flags & PROC_MS_ASHMEM) && is_ashmem_file(file)) {
		struct marble_ashmem_area *asma = file->private_data;

		if (asma)
			ctx->ashmem_bytes += asma->size;
	}
	return 0;
}

static void osv_fill_proc_ms(struct task_struct *p, u32 flags, struct proc_ms *ms,
			     const struct dma_buf **dedup_buf,
			     unsigned int dedup_cap)
{
	struct mm_struct *mm;

	memset(ms, 0, sizeof(*ms));
	if (flags & PROC_MS_COMM)
		get_task_comm(ms->comm, p);
	if (flags & PROC_MS_UID) {
		rcu_read_lock();
		ms->uid = __kuid_val(task_uid(p));
		rcu_read_unlock();
	}
	if (flags & PROC_MS_PID)
		ms->pid = task_tgid_vnr(p);
	if (flags & PROC_MS_PPID) {
		rcu_read_lock();
		ms->ppid = p->real_parent ? task_tgid_vnr(p->real_parent) : 0;
		rcu_read_unlock();
	}
	if ((flags & PROC_MS_OOM_SCORE_ADJ) && p->signal)
		ms->oom_score_adj = READ_ONCE(p->signal->oom_score_adj);
	if (flags & PROC_MS_32BIT)
		ms->is_32bit = is_compat_thread(task_thread_info(p)) ? 1 : 0;

	mm = get_task_mm(p);
	if (mm) {
		unsigned long anon = get_mm_counter(mm, MM_ANONPAGES);
		unsigned long file = get_mm_counter(mm, MM_FILEPAGES);
		unsigned long shmem = get_mm_counter(mm, MM_SHMEMPAGES);
		unsigned long swap = get_mm_counter(mm, MM_SWAPENTS);

		if (flags & PROC_MS_ANON)
			ms->anon = (u32)anon;
		if (flags & PROC_MS_FILE)
			ms->file = (u32)file;
		if (flags & PROC_MS_SHMEM)
			ms->shmem = (u32)shmem;
		if (flags & PROC_MS_SWAP)
			ms->swap = (u32)swap;
		if (flags & PROC_MS_VSS)
			ms->vss = (u32)mm->total_vm;
		if (flags & PROC_MS_PSS)
			ms->rss = (u32)(anon + file + shmem);
		mmput(mm);
	}

	if (flags & PROC_MS_ITERATE_FD) {
		const struct dma_buf **local_dedup = NULL;
		struct osv_fd_ctx fctx = { .flags = flags };

		if (flags & PROC_MS_DMABUF) {
			if (dedup_buf && dedup_cap) {
				fctx.seen_dmabufs = dedup_buf;
				fctx.seen_cap = dedup_cap;
			} else {
				/*
				 * iterate_fd() holds files->file_lock (atomic):
				 * allocate bounded dedup array before task_lock().
				 */
				local_dedup = kcalloc(OSV_DMABUF_DEDUP_MAX,
						      sizeof(*local_dedup),
						      GFP_KERNEL);
				if (local_dedup) {
					fctx.seen_dmabufs = local_dedup;
					fctx.seen_cap = OSV_DMABUF_DEDUP_MAX;
				}
			}
		}

		task_lock(p);
		if (p->files)
			iterate_fd(p->files, 0, osv_fd_cb, &fctx);
		task_unlock(p);
		kfree(local_dedup);
		ms->nr_fds = fctx.nr_fds;
		ms->ashmem = (u32)(fctx.ashmem_bytes >> PAGE_SHIFT);
		ms->dmabuf = (u32)(fctx.dmabuf_bytes >> PAGE_SHIFT);
	}

	if (flags & PROC_MS_GPU)
		ms->gpu = (u32)(marble_osvelte_gpu_pid_bytes(task_tgid_nr(p)) >> PAGE_SHIFT);
}

static long osv_proc_ms_ioctl(unsigned int cmd, unsigned long arg)
{
	if (!osv_privileged())
		return -EPERM;

	if (cmd == CMD_PROC_MS_PID) {
		struct proc_pid_ms req;
		struct pid *id;
		struct task_struct *p;

		if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
			return -EFAULT;
		id = find_get_pid(req.pid);
		p = id ? get_pid_task(id, PIDTYPE_TGID) : NULL;
		put_pid(id);
		if (!p)
			return -ESRCH;
		osv_fill_proc_ms(p, req.flags, &req.ms, NULL, 0);
		put_task_struct(p);
		return copy_to_user((void __user *)arg, &req, sizeof(req)) ? -EFAULT : 0;
	}

	if (cmd == CMD_PROC_MS_SIZE || cmd == CMD_PROC_MS_SIZE_UID) {
		struct proc_size_ms hdr;
		struct proc_ms *arr;
		struct task_struct **tasks;
		const struct dma_buf **dedup = NULL;
		struct task_struct *p;
		u32 cap, n = 0, i;
		int ret = 0;

		if (copy_from_user(&hdr, (void __user *)arg, sizeof(hdr)))
			return -EFAULT;
		cap = min_t(u32, hdr.size, PROC_MS_MAX_SIZE);
		if (!cap)
			return -EINVAL;
		tasks = kcalloc(cap, sizeof(*tasks), GFP_KERNEL);
		arr = kvcalloc(cap, sizeof(*arr), GFP_KERNEL);
		if (hdr.flags & PROC_MS_DMABUF)
			dedup = kcalloc(OSV_DMABUF_DEDUP_MAX, sizeof(*dedup), GFP_KERNEL);
		if (!tasks || !arr || ((hdr.flags & PROC_MS_DMABUF) && !dedup)) {
			kfree(dedup);
			kfree(tasks);
			kvfree(arr);
			return -ENOMEM;
		}
		rcu_read_lock();
		for_each_process(p) {
			if (n >= cap)
				break;
			if (p->flags & PF_KTHREAD)
				continue;
			if (cmd == CMD_PROC_MS_SIZE_UID && __kuid_val(task_uid(p)) != hdr.uid)
				continue;
			get_task_struct(p);
			tasks[n++] = p;
		}
		rcu_read_unlock();

		for (i = 0; i < n; i++) {
			osv_fill_proc_ms(tasks[i], hdr.flags, &arr[i],
					 dedup, dedup ? OSV_DMABUF_DEDUP_MAX : 0);
			put_task_struct(tasks[i]);
		}
		hdr.size = n;
		if (copy_to_user((void __user *)arg, &hdr, sizeof(hdr)) ||
		    (n && copy_to_user((u8 __user *)arg + sizeof(hdr), arr, n * sizeof(*arr))))
			ret = -EFAULT;
		kfree(dedup);
		kfree(tasks);
		kvfree(arr);
		return ret;
	}
	return -ENOTTY;
}

static long osv_dev_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct osv_reader *rd = file->private_data;
	unsigned int type = _IOC_TYPE(cmd);

	if (type == __COMMONIO) {
		struct osvelte_common_header hdr;

		if (cmd == CMD_OSVELTE_GET_VERSION)
			return OSVELTE_VERSION;
		if (cmd != CMD_OSVELTE_SET_SCENE && cmd != CMD_OSVELTE_CLEAR_SCENE)
			return -ENOTTY;
		if (!osv_privileged())
			return -EPERM;
		if (copy_from_user(&hdr, (void __user *)arg, sizeof(hdr)))
			return -EFAULT;
		if (hdr.private_data >= NR_MM_SCENE_BIT)
			return -EINVAL;
		if (cmd == CMD_OSVELTE_SET_SCENE) {
			set_bit((unsigned long)hdr.private_data, &marble_osvelte_scene_mask);
			marble_osvelte_notify_scene((enum oplus_mm_scene_bit)hdr.private_data,
						    true);
		} else {
			clear_bit((unsigned long)hdr.private_data, &marble_osvelte_scene_mask);
			marble_osvelte_notify_scene((enum oplus_mm_scene_bit)hdr.private_data,
						    false);
		}
		return 0;
	}

	if (type == __PROC_MSIO)
		return osv_proc_ms_ioctl(cmd, arg);

	if (type == __LOGGERIO) {
		long ret = 0;

		mutex_lock(&osv_log_lock);
		switch (cmd) {
		case LOGGER_GET_LOG_BUF_SIZE:
			ret = OSV_LOG_BUF_SIZE;
			break;
		case LOGGER_GET_LOG_LEN:
			ret = (long)osv_used_bytes_locked();
			break;
		case LOGGER_GET_NEXT_ENTRY_LEN:
			if (!rd) {
				ret = 0;
			} else {
				if (rd->r_seq < osv_seq_head || rd->r_seq > osv_seq_tail)
					rd->r_seq = osv_seq_head;
				if (osv_seq_tail - rd->r_seq < sizeof(struct osv_log_hdr)) {
					ret = 0;
				} else {
					struct osv_log_hdr h;

					osv_ring_read(rd->r_seq, &h, sizeof(h));
					if (h.len && h.len <= OSV_LOG_MAX_ENTRY &&
					    osv_seq_tail - rd->r_seq >= sizeof(h) + h.len) {
						ret = h.len;
					} else {
						WRITE_ONCE(rd->r_seq, osv_seq_tail);
						ret = 0;
					}
				}
			}
			break;
		case LOGGER_FLUSH_LOG:
			if (!osv_privileged()) {
				ret = -EPERM;
				break;
			}
			WRITE_ONCE(osv_seq_head, osv_seq_tail);
			if (rd)
				rd->r_seq = osv_seq_tail;
			break;
		case LOGGER_GET_VERSION:
			ret = rd ? rd->version : 1;
			break;
		case LOGGER_SET_VERSION:
			if (rd && (arg == 1 || arg == 2))
				rd->version = (u32)arg;
			else
				ret = -EINVAL;
			break;
		default:
			ret = -ENOTTY;
		}
		mutex_unlock(&osv_log_lock);
		return ret;
	}
	return -ENOTTY;
}

#ifdef CONFIG_COMPAT
static long osv_dev_compat_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	return osv_dev_ioctl(file, cmd, (unsigned long)compat_ptr(arg));
}
#endif

static const struct file_operations osv_fops = {
	.owner = THIS_MODULE,
	.open = osv_dev_open,
	.release = osv_dev_release,
	.read = osv_dev_read,
	.write = osv_dev_write,
	.poll = osv_dev_poll,
	.unlocked_ioctl = osv_dev_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl = osv_dev_compat_ioctl,
#endif
};

static struct miscdevice osv_misc = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "osvelte",
	.fops = &osv_fops,
	.mode = 0660,
};

/* ---------------- /proc/osvelte/ ---------------- */
static int osv_info_show(struct seq_file *m, void *unused)
{
	seq_printf(m, "version: %d.%d.%d\n", OSVELTE_MAJOR, OSVELTE_MINOR, OSVELTE_PATCH_NUM);
	seq_printf(m, "scene_mask: 0x%lx\n", READ_ONCE(marble_osvelte_scene_mask));
	seq_printf(m, "gpu_total_kb: %llu\n", marble_osvelte_gpu_pid_bytes(-1) >> 10);
	return 0;
}

struct osv_dmabuf_ctx {
	struct seq_file *m;
	u64 count;
	u64 size;
};

static int osv_dmabuf_each_cb(const struct dma_buf *db, void *priv)
{
	struct osv_dmabuf_ctx *ctx = priv;

	ctx->count++;
	ctx->size += db->size;
	if (ctx->m) {
		char name[DMA_BUF_NAME_LEN];

		spin_lock((spinlock_t *)&db->name_lock);
		strscpy(name, db->name ?: "", sizeof(name));
		spin_unlock((spinlock_t *)&db->name_lock);
		seq_printf(ctx->m, "%-16zu %-16s %s\n",
			   db->size >> 10,
			   db->exp_name ?: "unknown",
			   name);
	}
	return 0;
}

static int osv_dmabuf_bufinfo_show(struct seq_file *m, void *unused)
{
	struct osv_dmabuf_ctx ctx = { .m = m };

	seq_puts(m, "size_kb          exporter         name\n");
	dma_buf_get_each(osv_dmabuf_each_cb, &ctx);
	seq_printf(m, "Total %llu objects, %llu KiB\n", ctx.count, ctx.size >> 10);
	return 0;
}

static int osv_dmabuf_procinfo_show(struct seq_file *m, void *unused)
{
	struct task_struct *p;
	struct task_struct **tasks;
	const struct dma_buf **dedup;
	u32 n = 0, i;

	tasks = kcalloc(PROC_MS_MAX_SIZE, sizeof(*tasks), GFP_KERNEL);
	dedup = kcalloc(OSV_DMABUF_DEDUP_MAX, sizeof(*dedup), GFP_KERNEL);
	if (!tasks || !dedup) {
		kfree(dedup);
		kfree(tasks);
		return -ENOMEM;
	}

	rcu_read_lock();
	for_each_process(p) {
		if (n >= PROC_MS_MAX_SIZE)
			break;
		if (p->flags & PF_KTHREAD)
			continue;
		get_task_struct(p);
		tasks[n++] = p;
	}
	rcu_read_unlock();

	seq_puts(m, "pid    comm             dmabuf_kb\n");
	for (i = 0; i < n; i++) {
		struct osv_fd_ctx fctx = {
			.flags = PROC_MS_DMABUF,
			.seen_dmabufs = dedup,
			.seen_cap = OSV_DMABUF_DEDUP_MAX,
		};
		char comm[TASK_COMM_LEN];

		task_lock(tasks[i]);
		if (tasks[i]->files)
			iterate_fd(tasks[i]->files, 0, osv_fd_cb, &fctx);
		task_unlock(tasks[i]);
		if (fctx.dmabuf_bytes) {
			get_task_comm(comm, tasks[i]);
			seq_printf(m, "%-6d %-16s %llu\n",
				   task_tgid_vnr(tasks[i]), comm, fctx.dmabuf_bytes >> 10);
		}
		put_task_struct(tasks[i]);
	}
	kfree(dedup);
	kfree(tasks);
	return 0;
}

static int osv_gpu_procinfo_show(struct seq_file *m, void *unused)
{
	return marble_osvelte_gpu_show(m);
}

struct osv_slab_item {
	char name[32];
	u64 kb;
};

static int osv_slab_cmp(const void *a, const void *b)
{
	const struct osv_slab_item *x = a, *y = b;

	if (x->kb == y->kb)
		return 0;
	return x->kb < y->kb ? 1 : -1;
}

static int osv_lowmem_dbg_show(struct seq_file *m, void *unused)
{
	struct sysinfo si;
	struct kmem_cache *s;
	struct osv_slab_item *slabs;
	unsigned int sn = 0, i;
	struct task_struct *p;
	struct task_struct **tasks;
	u32 tn = 0;

	si_meminfo(&si);
	si_swapinfo(&si);
	seq_printf(m, "MemTotal: %lu kB MemFree: %lu kB SwapTotal: %lu kB SwapFree: %lu kB\n",
		   si.totalram << (PAGE_SHIFT - 10),
		   si.freeram << (PAGE_SHIFT - 10),
		   si.totalswap << (PAGE_SHIFT - 10),
		   si.freeswap << (PAGE_SHIFT - 10));
	seq_printf(m, "GPU_Total: %llu kB\n", marble_osvelte_gpu_pid_bytes(-1) >> 10);

	/* Top slabs using native MINIDUMP exports (zero kallsyms!) */
	slabs = kcalloc(128, sizeof(*slabs), GFP_KERNEL);
	if (slabs) {
		mutex_lock(&slab_mutex);
		list_for_each_entry(s, &slab_caches, list) {
			struct slabinfo sinfo;
			u64 bytes;

			if (sn >= 128)
				break;
			memset(&sinfo, 0, sizeof(sinfo));
			get_slabinfo(s, &sinfo);
			bytes = (u64)sinfo.num_slabs * ((u64)PAGE_SIZE << sinfo.cache_order);
			if (bytes < SZ_256K)
				continue;
			strscpy(slabs[sn].name, s->name ?: "slab", sizeof(slabs[sn].name));
			slabs[sn].kb = bytes >> 10;
			sn++;
		}
		mutex_unlock(&slab_mutex);
		sort(slabs, sn, sizeof(*slabs), osv_slab_cmp, NULL);
		seq_puts(m, "--- Top Slabs ---\n");
		for (i = 0; i < min(sn, 16U); i++)
			seq_printf(m, "%-28s %llu kB\n", slabs[i].name, slabs[i].kb);
		kfree(slabs);
	}

	/* Top processes */
	tasks = kcalloc(PROC_MS_MAX_SIZE, sizeof(*tasks), GFP_KERNEL);
	if (tasks) {
		rcu_read_lock();
		for_each_process(p) {
			if (tn >= PROC_MS_MAX_SIZE)
				break;
			if (p->flags & PF_KTHREAD)
				continue;
			get_task_struct(p);
			tasks[tn++] = p;
		}
		rcu_read_unlock();

		seq_puts(m, "--- Processes (kB) ---\n");
		seq_puts(m, "pid    adj   anon     file     swap     gpu      comm\n");
		for (i = 0; i < tn; i++) {
			struct proc_ms ms;

			osv_fill_proc_ms(tasks[i],
					 PROC_MS_PID | PROC_MS_COMM | PROC_MS_OOM_SCORE_ADJ |
					 PROC_MS_ANON | PROC_MS_FILE | PROC_MS_SWAP | PROC_MS_GPU,
					 &ms, NULL, 0);
			if (ms.anon + ms.file + ms.swap >= 1024)
				seq_printf(m, "%-6d %-5d %-8u %-8u %-8u %-8u %s\n",
					   ms.pid, ms.oom_score_adj,
					   ms.anon << (PAGE_SHIFT - 10),
					   ms.file << (PAGE_SHIFT - 10),
					   ms.swap << (PAGE_SHIFT - 10),
					   ms.gpu << (PAGE_SHIFT - 10),
					   ms.comm);
			put_task_struct(tasks[i]);
		}
		kfree(tasks);
	}
	return 0;
}

static const char * const osv_bg_kt_prefixes[] = {
	"bp_prefill",
	"bp_camera",
	"hybridswapd",
	"ux_page_pool_",
};

static const char * const osv_ks_kt_prefixes[] = {
	"oom_reaper",
	"kswapd",
	"kcompactd",
	"kshrink_slabd",
	"kshrink_lruvecd",
	"kcompressd",
};

static bool osv_kt_comm_match(const char *comm, bool kswapd_like)
{
	const char * const *arr = kswapd_like ? osv_ks_kt_prefixes : osv_bg_kt_prefixes;
	size_t nr = kswapd_like ? ARRAY_SIZE(osv_ks_kt_prefixes) : ARRAY_SIZE(osv_bg_kt_prefixes);
	size_t i;

	for (i = 0; i < nr; i++) {
		if (!strncmp(comm, arr[i], strlen(arr[i])))
			return true;
	}
	return false;
}

static bool osv_pid_seen(const pid_t *seen, unsigned int seen_nr, pid_t pid)
{
	unsigned int i;

	for (i = 0; i < seen_nr; i++)
		if (seen[i] == pid)
			return true;
	return false;
}

static int osv_kt_show(struct seq_file *m, void *unused)
{
	bool kswapd_like = (bool)(unsigned long)m->private;
	pid_t *arr = kswapd_like ? osv_ks_kthreads : osv_bg_kthreads;
	unsigned int *nr = kswapd_like ? &osv_ks_kt_nr : &osv_bg_kt_nr;
	pid_t manual[OSV_MAX_KTHREADS];
	pid_t seen[OSV_MAX_KTHREADS * 2];
	unsigned int manual_nr, seen_nr = 0, i;
	struct task_struct *p;

	mutex_lock(&osv_kt_lock);
	manual_nr = min_t(unsigned int, *nr, OSV_MAX_KTHREADS);
	memcpy(manual, arr, manual_nr * sizeof(manual[0]));
	mutex_unlock(&osv_kt_lock);

	seq_printf(m, "%-16s\t%-8s\t%-8s\n", "comm", "pid", "cpus");

	rcu_read_lock();
	for_each_process(p) {
		char comm[TASK_COMM_LEN];
		pid_t pid;

		if (!(p->flags & PF_KTHREAD))
			continue;
		get_task_comm(comm, p);
		if (!osv_kt_comm_match(comm, kswapd_like))
			continue;
		pid = task_tgid_vnr(p);
		if (pid <= 0 || osv_pid_seen(seen, seen_nr, pid))
			continue;
		if (seen_nr < ARRAY_SIZE(seen))
			seen[seen_nr++] = pid;
		seq_printf(m, "%-16s\t%-8d\t%*pbl\n",
			   comm, pid, cpumask_pr_args(&p->cpus_mask));
	}

	for (i = 0; i < manual_nr; i++) {
		pid_t pid = manual[i];

		if (pid <= 0 || osv_pid_seen(seen, seen_nr, pid))
			continue;
		if (seen_nr < ARRAY_SIZE(seen))
			seen[seen_nr++] = pid;
		p = find_task_by_vpid(pid);
		if (p) {
			char comm[TASK_COMM_LEN];

			get_task_comm(comm, p);
			seq_printf(m, "%-16s\t%-8d\t%*pbl\n",
				   comm, pid, cpumask_pr_args(&p->cpus_mask));
		} else {
			seq_printf(m, "%-16s\t%-8d\t-\n", "manual", pid);
		}
	}
	rcu_read_unlock();
	return 0;
}

static int osv_kt_open(struct inode *inode, struct file *file)
{
	return single_open(file, osv_kt_show, pde_data(inode));
}

static ssize_t osv_kt_write(struct file *file, const char __user *buf, size_t count, loff_t *pos)
{
	bool kswapd_like = (bool)(unsigned long)pde_data(file_inode(file));
	pid_t *arr = kswapd_like ? osv_ks_kthreads : osv_bg_kthreads;
	unsigned int *nr = kswapd_like ? &osv_ks_kt_nr : &osv_bg_kt_nr;
	char text[32];
	int pid;
	unsigned int i;

	if (!osv_privileged())
		return -EPERM;
	if (!count || count >= sizeof(text))
		return -EINVAL;
	if (copy_from_user(text, buf, count))
		return -EFAULT;
	if (memchr(text, '\0', count))
		return -EINVAL;
	text[count] = '\0';
	if (kstrtoint(strim(text), 10, &pid))
		return -EINVAL;

	mutex_lock(&osv_kt_lock);
	if (pid <= 0) {
		*nr = 0;
	} else {
		for (i = 0; i < *nr; i++)
			if (arr[i] == pid)
				break;
		if (i == *nr && *nr < OSV_MAX_KTHREADS)
			arr[(*nr)++] = pid;
	}
	mutex_unlock(&osv_kt_lock);
	return count;
}

static const struct proc_ops osv_kt_ops = {
	.proc_open = osv_kt_open,
	.proc_read = seq_read,
	.proc_write = osv_kt_write,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

/* ---------------- VMScan tracepoints & /sys/kernel/oplus_mm/osvelte/common/stats ---------------- */
static void osv_tp_direct_reclaim(void *unused, int order, gfp_t gfp_flags)
{
	atomic64_inc(&cnt_direct_reclaim);
}

static void osv_tp_wakeup_kswapd(void *unused, int nid, int zid, int order, gfp_t gfp_flags)
{
	atomic64_inc(&cnt_kswapd_wakeup);
}

static void osv_tp_lru_shrink(void *unused, int nid, unsigned long nr_scanned,
			      unsigned long nr_reclaimed, struct reclaim_stat *stat,
			      int priority, int file)
{
	atomic64_add(nr_scanned, &cnt_lru_scanned);
	atomic64_add(nr_reclaimed, &cnt_lru_reclaimed);
}

static ssize_t stats_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "direct_reclaim %lld\nwakeup_kswapd %lld\nlru_scanned %lld\nlru_reclaimed %lld\n",
			  atomic64_read(&cnt_direct_reclaim),
			  atomic64_read(&cnt_kswapd_wakeup),
			  atomic64_read(&cnt_lru_scanned),
			  atomic64_read(&cnt_lru_reclaimed));
}
static struct kobj_attribute osv_stats_attr = __ATTR_RO(stats);

static int osv_ashmem_procinfo_show(struct seq_file *m, void *unused)
{
	struct task_struct *p;
	struct task_struct **tasks;
	u32 n = 0, i;

	tasks = kcalloc(PROC_MS_MAX_SIZE, sizeof(*tasks), GFP_KERNEL);
	if (!tasks)
		return -ENOMEM;

	rcu_read_lock();
	for_each_process(p) {
		if (n >= PROC_MS_MAX_SIZE)
			break;
		if (p->flags & PF_KTHREAD)
			continue;
		get_task_struct(p);
		tasks[n++] = p;
	}
	rcu_read_unlock();

	seq_puts(m, "pid    comm             ashmem_kb\n");
	for (i = 0; i < n; i++) {
		struct osv_fd_ctx fctx = { .flags = PROC_MS_ASHMEM };
		char comm[TASK_COMM_LEN];

		task_lock(tasks[i]);
		if (tasks[i]->files)
			iterate_fd(tasks[i]->files, 0, osv_fd_cb, &fctx);
		task_unlock(tasks[i]);
		if (fctx.ashmem_bytes) {
			get_task_comm(comm, tasks[i]);
			seq_printf(m, "%-6d %-16s %llu\n",
				   task_tgid_vnr(tasks[i]), comm, fctx.ashmem_bytes >> 10);
		}
		put_task_struct(tasks[i]);
	}
	kfree(tasks);
	return 0;
}

static int osv_config_show(struct seq_file *m, void *unused)
{
	seq_printf(m,
		   "[oplus_bsp_boost_pool]\n  enable: %d\n"
		   "[oplus_bsp_uxmem_opt]\n  enable: %d\n"
		   "[oplus_bsp_zram_opt]\n  enable: %d\n"
		   "[oplus_bsp_kcompressd]\n  enable: %d\n"
		   "[oplus_bsp_mglru_opt]\n  enable: %d\n"
		   "[oplus_bsp_file_read_record]\n  enable: %d\n"
		   "[oplus_bsp_async_reclaim]\n  enable: %d\n"
		   "[oplus_bsp_proactive_compact]\n  enable: %d\n"
		   "[oplus_bsp_gloom]\n  enable: %d\n"
		   "[oplus_bsp_aizerofs]\n  enable: %d\n"
		   "[oplus_bsp_kswapd_opt]\n  enable: %d\n"
		   "[oplus_bsp_memleak_detect]\n  enable: %d\n"
		   "[oplus_bsp_thp_zsmalloc]\n  enable: %d\n",
		   IS_ENABLED(CONFIG_OPLUS_FEATURE_BOOST_POOL),
		   IS_ENABLED(CONFIG_OPLUS_FEATURE_UXMEM_OPT),
		   IS_ENABLED(CONFIG_OPLUS_FEATURE_MM_RECLAIM_EXT),
		   IS_ENABLED(CONFIG_OPLUS_KCOMPRESSD),
		   IS_ENABLED(CONFIG_OPLUS_FEATURE_MEMLOAD_OPT) && IS_ENABLED(CONFIG_LRU_GEN),
		   IS_ENABLED(CONFIG_OPLUS_FEATURE_FILE_READ_RECORD),
		   IS_ENABLED(CONFIG_OPLUS_FEATURE_ASYNC_RECLAIM),
		   IS_ENABLED(CONFIG_OPLUS_FEATURE_PROACTIVE_COMPACT),
		   IS_ENABLED(CONFIG_OPLUS_FEATURE_GLOOM),
		   IS_ENABLED(CONFIG_OPLUS_FEATURE_AIZEROFS),
		   IS_ENABLED(CONFIG_OPLUS_FEATURE_KSWAPD_OPT),
		   IS_ENABLED(CONFIG_OPLUS_FEATURE_MEMLEAK_DETECT),
		   IS_ENABLED(CONFIG_OPLUS_THP_ZSMALLOC));
	return 0;
}

static DEFINE_RATELIMIT_STATE(osv_lowmem_log_rl, 10 * HZ, 1);

static ssize_t dump_lowmem_dbg_show(struct kobject *kobj,
				    struct kobj_attribute *attr, char *buf)
{
	if (__ratelimit(&osv_lowmem_log_rl)) {
		struct sysinfo si;

		si_meminfo(&si);
		si_swapinfo(&si);
		pr_info("osvelte lowmem_dbg: MemTotal=%lukB MemFree=%lukB SwapTotal=%lukB SwapFree=%lukB GPU=%llukB\n",
			si.totalram << (PAGE_SHIFT - 10),
			si.freeram << (PAGE_SHIFT - 10),
			si.totalswap << (PAGE_SHIFT - 10),
			si.freeswap << (PAGE_SHIFT - 10),
			marble_osvelte_gpu_pid_bytes(-1) >> 10);
	}
	return sysfs_emit(buf, "dump lowmem dbg info to kernel log\n");
}
static struct kobj_attribute dump_lowmem_dbg_attr = __ATTR_RO(dump_lowmem_dbg);

static struct proc_dir_entry *osv_proc_root;
static struct kobject *oplus_mm_kobj, *osv_kobj, *osv_common_kobj, *osv_lowmem_kobj;

static int __init marble_osvelte_init(void)
{
	struct proc_dir_entry *dmabuf_dir, *gpu_dir, *ashmem_dir, *e;
	int ret;

	osv_log_buf = vmalloc(OSV_LOG_BUF_SIZE);
	if (!osv_log_buf)
		return -ENOMEM;

	ret = misc_register(&osv_misc);
	if (ret)
		goto err_buf;

	osv_proc_root = proc_mkdir("osvelte", NULL);
	if (!osv_proc_root) {
		ret = -ENOMEM;
		goto err_misc;
	}
	dmabuf_dir = proc_mkdir("dma_buf", osv_proc_root);
	gpu_dir = proc_mkdir("gpu", osv_proc_root);
	ashmem_dir = proc_mkdir("ashmem", osv_proc_root);
	if (!dmabuf_dir || !gpu_dir || !ashmem_dir) {
		ret = -ENOMEM;
		goto err_proc;
	}
	if (!proc_create_single("info", 0444, osv_proc_root, osv_info_show) ||
	    !proc_create_single("config", 0444, osv_proc_root, osv_config_show) ||
	    !proc_create_single("lowmem_dbg", 0444, osv_proc_root, osv_lowmem_dbg_show) ||
	    !proc_create_single("bufinfo", 0444, dmabuf_dir, osv_dmabuf_bufinfo_show) ||
	    !proc_create_single("procinfo", 0444, dmabuf_dir, osv_dmabuf_procinfo_show) ||
	    !proc_create_single("procinfo", 0444, ashmem_dir, osv_ashmem_procinfo_show) ||
	    !proc_create_single("procinfo", 0444, gpu_dir, osv_gpu_procinfo_show)) {
		ret = -ENOMEM;
		goto err_proc;
	}
	e = proc_create_data("bg_kthread", 0660, osv_proc_root, &osv_kt_ops, (void *)0UL);
	if (!e) {
		ret = -ENOMEM;
		goto err_proc;
	}
	proc_set_user(e, GLOBAL_ROOT_UID, KGIDT_INIT(1000));

	e = proc_create_data("kswapd_like_kthread", 0660, osv_proc_root, &osv_kt_ops, (void *)1UL);
	if (!e) {
		ret = -ENOMEM;
		goto err_proc;
	}
	proc_set_user(e, GLOBAL_ROOT_UID, KGIDT_INIT(1000));

	oplus_mm_kobj = kobject_create_and_add("oplus_mm", kernel_kobj);
	osv_kobj = oplus_mm_kobj ? kobject_create_and_add("osvelte", oplus_mm_kobj) : NULL;
	osv_common_kobj = osv_kobj ? kobject_create_and_add("common", osv_kobj) : NULL;
	osv_lowmem_kobj = osv_kobj ? kobject_create_and_add("lowmem_dbg", osv_kobj) : NULL;
	if (!osv_common_kobj || sysfs_create_file(osv_common_kobj, &osv_stats_attr.attr) ||
	    !osv_lowmem_kobj || sysfs_create_file(osv_lowmem_kobj, &dump_lowmem_dbg_attr.attr)) {
		ret = -ENOMEM;
		goto err_sysfs;
	}

	ret = register_trace_mm_vmscan_direct_reclaim_begin(osv_tp_direct_reclaim, NULL);
	if (ret)
		goto err_sysfs;
	ret = register_trace_mm_vmscan_wakeup_kswapd(osv_tp_wakeup_kswapd, NULL);
	if (ret)
		goto err_dr;
	ret = register_trace_mm_vmscan_lru_shrink_inactive(osv_tp_lru_shrink, NULL);
	if (ret)
		goto err_wk;
	return 0;

err_wk:
	unregister_trace_mm_vmscan_wakeup_kswapd(osv_tp_wakeup_kswapd, NULL);
err_dr:
	unregister_trace_mm_vmscan_direct_reclaim_begin(osv_tp_direct_reclaim, NULL);
	tracepoint_synchronize_unregister();
err_sysfs:
	if (osv_lowmem_kobj) {
		sysfs_remove_file(osv_lowmem_kobj, &dump_lowmem_dbg_attr.attr);
		kobject_put(osv_lowmem_kobj);
		osv_lowmem_kobj = NULL;
	}
	if (osv_common_kobj) {
		sysfs_remove_file(osv_common_kobj, &osv_stats_attr.attr);
		kobject_put(osv_common_kobj);
		osv_common_kobj = NULL;
	}
	kobject_put(osv_kobj);
	kobject_put(oplus_mm_kobj);
err_proc:
	proc_remove(osv_proc_root);
err_misc:
	misc_deregister(&osv_misc);
err_buf:
	vfree(osv_log_buf);
	return ret;
}

static void __exit marble_osvelte_exit(void)
{
	unregister_trace_mm_vmscan_lru_shrink_inactive(osv_tp_lru_shrink, NULL);
	unregister_trace_mm_vmscan_wakeup_kswapd(osv_tp_wakeup_kswapd, NULL);
	unregister_trace_mm_vmscan_direct_reclaim_begin(osv_tp_direct_reclaim, NULL);
	tracepoint_synchronize_unregister();
	sysfs_remove_file(osv_lowmem_kobj, &dump_lowmem_dbg_attr.attr);
	kobject_put(osv_lowmem_kobj);
	sysfs_remove_file(osv_common_kobj, &osv_stats_attr.attr);
	kobject_put(osv_common_kobj);
	kobject_put(osv_kobj);
	kobject_put(oplus_mm_kobj);
	proc_remove(osv_proc_root);
	misc_deregister(&osv_misc);
	vfree(osv_log_buf);
}

module_init(marble_osvelte_init);
module_exit(marble_osvelte_exit);
MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("Marble ColorOS mm_osvelte memory diagnostics and scene bridge");
