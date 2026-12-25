// SPDX-License-Identifier: GPL-2.0-only
/* Per-process task context isolation (priority/ioprio UID scoping &
 * /dev/__properties__ read/splice/mmap view overlays) for Redmi Note 12 Turbo
 * / POCO F5 (marble, SM7475) Android 15 GKI 6.6.165.
 *
 * Root-only ioctl channel multiplexed on /dev/__properties__/properties_serial
 * (zero /proc or /dev entries) matching TCTX_* wire ABI in kernel_task_ctx.cpp.
 */
#include <linux/atomic.h>
#include <linux/compat.h>
#include <linux/cred.h>
#include <linux/dcache.h>
#include <linux/errno.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/gfp.h>
#include <linux/hash.h>
#include <linux/hashtable.h>
#include <linux/highmem.h>
#include <linux/ioctl.h>
#include <linux/ioprio.h>
#include <linux/kprobes.h>
#include <linux/kref.h>
#include <linux/magic.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/pagemap.h>
#include <linux/rcupdate.h>
#include <linux/resource.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/seqlock.h>
#include <linux/shmem_fs.h>
#include <linux/slab.h>
#include <linux/sort.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/tracepoint.h>
#include <linux/uaccess.h>
#include <linux/uio.h>
#include <trace/events/task.h>
#include <trace/hooks/syscall_check.h>

#define TCTX_PROTO_VERSION       1U
#define TCTX_MAGIC_REQ           0x9e3779b97f4a7c15ULL
#define TCTX_MAGIC_ACK           0xc2b2ae3d27d4eb4fULL

#define TCTX_CAP_GETPRIORITY     (1ULL << 0)
#define TCTX_CAP_PROP_OVL        (1ULL << 1)
#define TCTX_CAP_PRIO_EXT        (1ULL << 2)

#define TCTX_ALL_CAPS            (TCTX_CAP_GETPRIORITY | TCTX_CAP_PROP_OVL | TCTX_CAP_PRIO_EXT)

#define TCTX_MAX_HIDDEN_UIDS     1024U
#define TCTX_MAX_PROP_AREAS      32U
#define TCTX_MAX_PROP_AREA_BYTES 262144U

#define TCTX_OP_PING             1U
#define TCTX_OP_RESET_TX         2U
#define TCTX_OP_SET_HIDDEN_UIDS  3U
#define TCTX_OP_ADD_PROP_AREA    4U
#define TCTX_OP_COMMIT           5U
#define TCTX_OP_CLEAR_STAGED     6U

#define TCTX_COMMIT_SELF         0U
#define TCTX_COMMIT_STAGE_CHILD  1U

struct tctx_cmd_hdr {
	u64 magic;
	u32 version;
	u32 op;
	u32 flags;
	u32 payload_len;
};

struct tctx_ack {
	u64 magic;
	u32 version;
	s32 status;
	u64 caps;
};

struct tctx_hidden_uids_req {
	u32 count;
};

struct tctx_add_prop_req {
	s32 prop_fd;
	u32 total_size;
	u32 valid_len;
	u32 reserved;
};

struct tctx_commit_req {
	u32 mode;
};

struct tctx_ioctl_req {
	struct tctx_cmd_hdr hdr;
	u64 payload_ptr;
	struct tctx_ack ack;
};

#define TCTX_IOCTL_TX            0xC038507AU
#define TCTX_IOCTL_TX_CHECK      _IOWR('P', 0x7A, struct tctx_ioctl_req)

struct tctx_prop_overlay {
	struct kref ref;
	struct hlist_node cache_node;
	unsigned long ino;
	u64 content_hash;
	u32 total_size;
	u32 total_pages;
	u32 valid_pages;
	struct file *shm_file;
	struct page **pages;
};

struct tctx_policy {
	struct kref ref;
	u32 nr_hidden;
	u32 *hidden_uids;
	u32 nr_props;
	struct tctx_prop_overlay *props[TCTX_MAX_PROP_AREAS];
};

struct tctx_sig_node {
	struct hlist_node hnode;
	struct rcu_head rcu;
	struct signal_struct *sig;
	struct tctx_policy *policy;
};

struct tctx_staged_node {
	struct hlist_node hnode;
	pid_t parent_tid;
	struct tctx_policy *policy;
	struct tctx_sig_node *prealloc;
};

struct tctx_ctrl_session {
	struct mutex lock;
	struct tctx_policy *building;
	struct tctx_ack last_ack;
};

static struct tracepoint *tctx_tp_process_exit;

static DEFINE_SPINLOCK(tctx_lock);
static DEFINE_SPINLOCK(ovl_cache_lock);
static DEFINE_HASHTABLE(sig_table, 8);
static DEFINE_HASHTABLE(staged_table, 5);
static DEFINE_HASHTABLE(ovl_cache, 7);

static atomic_t active_sig_count = ATOMIC_INIT(0);
static atomic_t active_apphide_count = ATOMIC_INIT(0);
static atomic_t active_prop_count = ATOMIC_INIT(0);
static atomic_t active_staged_count = ATOMIC_INIT(0);

static struct super_block *props_sb;
static unsigned long props_dir_ino;
static struct page *tctx_zero_page;

static inline u32 sig_hash_key(const struct signal_struct *sig)
{
	return hash_ptr(sig, 32);
}

static inline bool tctx_dentry_name_eq(const struct dentry *d, const char *s, u32 len)
{
	unsigned int seq;
	bool match;

	rcu_read_lock();
	do {
		const unsigned char *name;
		u32 dlen;

		seq = read_seqcount_begin(&d->d_seq);
		dlen = READ_ONCE(d->d_name.len);
		name = READ_ONCE(d->d_name.name);
		match = (dlen == len && name && memcmp(name, s, len) == 0);
	} while (read_seqcount_retry(&d->d_seq, seq));
	rcu_read_unlock();
	return match;
}

static inline bool tctx_is_props_dir_dentry(const struct dentry *parent)
{
	return tctx_dentry_name_eq(parent, "__properties__", 14);
}

static void tctx_prop_overlay_release(struct kref *kref)
{
	struct tctx_prop_overlay *ovl = container_of(kref, struct tctx_prop_overlay, ref);
	unsigned long flags;
	u32 i;

	spin_lock_irqsave(&ovl_cache_lock, flags);
	if (!hlist_unhashed(&ovl->cache_node))
		hlist_del_init(&ovl->cache_node);
	spin_unlock_irqrestore(&ovl_cache_lock, flags);

	if (ovl->pages) {
		for (i = 0; i < ovl->valid_pages; i++) {
			if (ovl->pages[i])
				put_page(ovl->pages[i]);
		}
		kfree(ovl->pages);
	}
	if (ovl->shm_file)
		fput(ovl->shm_file);
	kfree(ovl);
}

static bool tctx_prop_overlay_pages_equal(const struct tctx_prop_overlay *a,
					  const struct tctx_prop_overlay *b)
{
	u32 i;

	if (a->valid_pages != b->valid_pages)
		return false;
	for (i = 0; i < a->valid_pages; i++) {
		void *ka = kmap_local_page(a->pages[i]);
		void *kb = kmap_local_page(b->pages[i]);
		int diff = memcmp(ka, kb, PAGE_SIZE);

		kunmap_local(kb);
		kunmap_local(ka);
		if (diff != 0)
			return false;
	}
	return true;
}

static struct tctx_prop_overlay *tctx_prop_overlay_intern(struct tctx_prop_overlay *fresh)
{
	u32 key = hash_64(fresh->content_hash ^ (u64)fresh->ino, 32);
	struct tctx_prop_overlay *cand;
	struct tctx_prop_overlay *matched = NULL;
	unsigned long flags;

	spin_lock_irqsave(&ovl_cache_lock, flags);
	hlist_for_each_entry(cand, &ovl_cache[hash_min(key, HASH_BITS(ovl_cache))], cache_node) {
		if (cand->ino == fresh->ino &&
		    cand->total_size == fresh->total_size &&
		    cand->valid_pages == fresh->valid_pages &&
		    cand->content_hash == fresh->content_hash) {
			if (kref_get_unless_zero(&cand->ref)) {
				matched = cand;
				break;
			}
		}
	}
	if (!matched) {
		hash_add(ovl_cache, &fresh->cache_node, key);
		spin_unlock_irqrestore(&ovl_cache_lock, flags);
		return fresh;
	}
	spin_unlock_irqrestore(&ovl_cache_lock, flags);

	if (tctx_prop_overlay_pages_equal(matched, fresh)) {
		kref_put(&fresh->ref, tctx_prop_overlay_release);
		return matched;
	}

	kref_put(&matched->ref, tctx_prop_overlay_release);
	spin_lock_irqsave(&ovl_cache_lock, flags);
	hash_add(ovl_cache, &fresh->cache_node, key);
	spin_unlock_irqrestore(&ovl_cache_lock, flags);
	return fresh;
}

static void tctx_policy_release(struct kref *kref)
{
	struct tctx_policy *pol = container_of(kref, struct tctx_policy, ref);
	u32 i;

	for (i = 0; i < pol->nr_props; i++) {
		if (pol->props[i])
			kref_put(&pol->props[i]->ref, tctx_prop_overlay_release);
	}
	kfree(pol->hidden_uids);
	kfree(pol);
}

static void tctx_sig_node_rcu_free(struct rcu_head *rcu)
{
	struct tctx_sig_node *node = container_of(rcu, struct tctx_sig_node, rcu);

	if (node->policy)
		kref_put(&node->policy->ref, tctx_policy_release);
	kfree(node);
}

static struct tctx_sig_node *lookup_sig_locked(struct signal_struct *sig)
{
	struct tctx_sig_node *node;
	u32 key = sig_hash_key(sig);

	hlist_for_each_entry(node, &sig_table[hash_min(key, HASH_BITS(sig_table))], hnode) {
		if (node->sig == sig)
			return node;
	}
	return NULL;
}

static struct tctx_sig_node *lookup_sig_rcu(struct signal_struct *sig)
{
	struct tctx_sig_node *node;
	u32 key = sig_hash_key(sig);

	hlist_for_each_entry_rcu(node, &sig_table[hash_min(key, HASH_BITS(sig_table))], hnode) {
		if (node->sig == sig)
			return node;
	}
	return NULL;
}

static void account_node_add_locked(const struct tctx_sig_node *node)
{
	atomic_inc(&active_sig_count);
	if (node->policy->nr_hidden > 0)
		atomic_inc(&active_apphide_count);
	if (node->policy->nr_props > 0)
		atomic_inc(&active_prop_count);
}

static void account_node_del_locked(const struct tctx_sig_node *node)
{
	atomic_dec(&active_sig_count);
	if (node->policy->nr_hidden > 0)
		atomic_dec(&active_apphide_count);
	if (node->policy->nr_props > 0)
		atomic_dec(&active_prop_count);
}

static bool uid_in_sorted_list(const u32 *uids, u32 count, u32 target)
{
	u32 lo = 0;
	u32 hi = count;

	while (lo < hi) {
		u32 mid = lo + ((hi - lo) >> 1);
		u32 v = uids[mid];

		if (v == target)
			return true;
		if (v < target)
			lo = mid + 1;
		else
			hi = mid;
	}
	return false;
}

static bool tctx_is_uid_hidden(struct signal_struct *sig, u32 target_uid)
{
	struct tctx_sig_node *node;
	bool hidden = false;

	if (unlikely(!sig))
		return false;

	rcu_read_lock();
	node = lookup_sig_rcu(sig);
	if (node && node->policy && node->policy->nr_hidden > 0)
		hidden = uid_in_sorted_list(node->policy->hidden_uids,
					    node->policy->nr_hidden, target_uid);
	rcu_read_unlock();
	return hidden;
}

static struct tctx_prop_overlay *tctx_get_prop_overlay(struct signal_struct *sig,
						       unsigned long ino)
{
	struct tctx_sig_node *node;
	struct tctx_prop_overlay *res = NULL;

	if (unlikely(!sig))
		return NULL;

	rcu_read_lock();
	node = lookup_sig_rcu(sig);
	if (node && node->policy && node->policy->nr_props > 0) {
		u32 i;

		for (i = 0; i < node->policy->nr_props; i++) {
			struct tctx_prop_overlay *cand = node->policy->props[i];

			if (cand->ino == ino) {
				if (kref_get_unless_zero(&cand->ref))
					res = cand;
				break;
			}
		}
	}
	rcu_read_unlock();
	return res;
}

/* ── /dev/__properties__/<ctx> read/splice/mmap overlay fops & vm_ops ── */

static void tctx_prop_vma_open(struct vm_area_struct *vma)
{
	struct tctx_prop_overlay *ovl = vma->vm_private_data;

	if (ovl) {
		/* Parent VMA holds a module ref, so __module_get is always safe. */
		__module_get(THIS_MODULE);
		kref_get(&ovl->ref);
	}
}

static void tctx_prop_vma_close(struct vm_area_struct *vma)
{
	struct tctx_prop_overlay *ovl = vma->vm_private_data;

	if (ovl) {
		vma->vm_private_data = NULL;
		kref_put(&ovl->ref, tctx_prop_overlay_release);
		module_put(THIS_MODULE);
	}
}

static vm_fault_t tctx_prop_vma_fault(struct vm_fault *vmf)
{
	struct tctx_prop_overlay *ovl = vmf->vma->vm_private_data;
	struct page *page;

#ifdef FAULT_FLAG_SPECULATIVE
	if (unlikely(vmf->flags & FAULT_FLAG_SPECULATIVE))
		return VM_FAULT_RETRY;
#endif

	if (unlikely(!ovl || !ovl->shm_file || vmf->pgoff >= ovl->total_pages))
		return VM_FAULT_SIGBUS;

	if (vmf->pgoff < ovl->valid_pages) {
		page = ovl->pages[vmf->pgoff];
		get_page(page);
	} else {
		page = shmem_read_mapping_page_gfp(ovl->shm_file->f_mapping,
						   vmf->pgoff, GFP_KERNEL);
		if (IS_ERR(page))
			return VM_FAULT_OOM;
		set_page_dirty(page);
	}
	lock_page(page);
	vmf->page = page;
	return VM_FAULT_LOCKED;
}

static const struct vm_operations_struct tctx_prop_vm_ops = {
	.open = tctx_prop_vma_open,
	.close = tctx_prop_vma_close,
	.fault = tctx_prop_vma_fault,
};

static int tctx_prop_open(struct inode *inode, struct file *file)
{
	struct tctx_prop_overlay *ovl;

	if (!(file->f_flags & O_LARGEFILE) && i_size_read(inode) > MAX_NON_LFS)
		return -EOVERFLOW;

	ovl = tctx_get_prop_overlay(READ_ONCE(current->signal), inode->i_ino);
	file->private_data = ovl;
	return 0;
}

static int tctx_prop_release(struct inode *inode, struct file *file)
{
	struct tctx_prop_overlay *ovl = file->private_data;

	if (ovl) {
		file->private_data = NULL;
		kref_put(&ovl->ref, tctx_prop_overlay_release);
	}
	return 0;
}

static ssize_t tctx_prop_read_iter(struct kiocb *iocb, struct iov_iter *to)
{
	struct file *file = iocb->ki_filp;
	struct tctx_prop_overlay *ovl = file->private_data;
	loff_t pos = iocb->ki_pos;
	size_t total = 0;

	if (unlikely(!ovl)) {
		const struct file_operations *orig = file_inode(file)->i_fop;

		if (orig && orig->read_iter)
			return orig->read_iter(iocb, to);
		return -EINVAL;
	}
	if (pos < 0)
		return -EINVAL;
	if (pos >= ovl->total_size || !iov_iter_count(to))
		return 0;

	while (iov_iter_count(to) && pos < ovl->total_size) {
		pgoff_t idx = (pgoff_t)(pos >> PAGE_SHIFT);
		size_t page_off = (size_t)(pos & (PAGE_SIZE - 1));
		size_t avail = min_t(size_t, PAGE_SIZE - page_off,
				     (size_t)(ovl->total_size - pos));
		struct page *page = (idx < ovl->valid_pages) ? ovl->pages[idx] : tctx_zero_page;
		size_t copied = copy_page_to_iter(page, page_off, avail, to);

		if (!copied) {
			if (!total)
				return -EFAULT;
			break;
		}
		pos += copied;
		total += copied;
		if (copied < avail)
			break;
	}
	iocb->ki_pos = pos;
	return total;
}

static int tctx_prop_mmap(struct file *file, struct vm_area_struct *vma)
{
	struct tctx_prop_overlay *ovl = file->private_data;

	if (unlikely(!ovl)) {
		const struct file_operations *orig = file_inode(file)->i_fop;

		if (orig && orig->mmap)
			return orig->mmap(file, vma);
		return -ENODEV;
	}
	if ((vma->vm_flags & VM_SHARED) && (vma->vm_flags & (VM_WRITE | VM_MAYWRITE)))
		return -EACCES;
	if (vma->vm_flags & VM_SHARED)
		vm_flags_clear(vma, VM_MAYWRITE);

	/* Pin THIS_MODULE for the lifetime of the VMA so rmmod cannot unmap
	 * tctx_prop_vm_ops while an app still holds a mapped prop_area after close(fd).
	 */
	if (!try_module_get(THIS_MODULE))
		return -ENODEV;

	kref_get(&ovl->ref);
	vma->vm_private_data = ovl;
	vma->vm_ops = &tctx_prop_vm_ops;
	return 0;
}

static const struct file_operations tctx_prop_fops = {
	.owner = THIS_MODULE,
	.open = tctx_prop_open,
	.release = tctx_prop_release,
	.llseek = generic_file_llseek,
	.read_iter = tctx_prop_read_iter,
	.splice_read = copy_splice_read,
	.mmap = tctx_prop_mmap,
};

static const struct file_operations tctx_ctl_fops;

/* ── Hooks: file open, getpriority/ioprio kretprobes, fork & exit ── */

static void tctx_on_file_open(void *unused, const struct file *cfile)
{
	struct file *f = (struct file *)cfile;
	struct inode *inode;
	struct super_block *sb;
	struct dentry *dentry;
	struct dentry *parent;
	struct inode *p_inode;
	bool want_prop;
	bool maybe_ctl;

	if (unlikely(!f || (f->f_mode & FMODE_WRITE) || (f->f_flags & O_ACCMODE) != O_RDONLY))
		return;

	want_prop = atomic_read(&active_prop_count) > 0;
	maybe_ctl = uid_eq(current_uid(), GLOBAL_ROOT_UID);
	if (likely(!want_prop && !maybe_ctl))
		return;

	inode = file_inode(f);
	if (unlikely(!inode || !S_ISREG(inode->i_mode) || !inode->i_sb))
		return;

	sb = smp_load_acquire(&props_sb);
	if (sb) {
		if (likely(inode->i_sb != sb))
			return;
	} else if (likely(!maybe_ctl || inode->i_sb->s_magic != TMPFS_MAGIC)) {
		return;
	}

	rcu_read_lock();
	dentry = f->f_path.dentry;
	parent = dentry ? READ_ONCE(dentry->d_parent) : NULL;
	p_inode = parent ? d_inode(parent) : NULL;
	if (unlikely(p_inode &&
		     (sb ? (p_inode->i_ino == smp_load_acquire(&props_dir_ino))
			 : tctx_is_props_dir_dentry(parent)))) {
		const struct file_operations *target_fop = NULL;

		if (maybe_ctl && tctx_dentry_name_eq(dentry, "properties_serial", 17)) {
			target_fop = &tctx_ctl_fops;
		} else if (want_prop) {
			struct signal_struct *sig = READ_ONCE(current->signal);
			struct tctx_sig_node *node = sig ? lookup_sig_rcu(sig) : NULL;

			if (node && node->policy && node->policy->nr_props > 0) {
				u32 i;

				for (i = 0; i < node->policy->nr_props; i++) {
					if (node->policy->props[i]->ino == inode->i_ino) {
						target_fop = &tctx_prop_fops;
						break;
					}
				}
			}
		}
		if (target_fop) {
			const struct file_operations *old_fop = f->f_op;
			const struct file_operations *new_fop = fops_get(target_fop);

			if (new_fop) {
				f->f_op = new_fop;
				fops_put(old_fop);
			}
		}
	}
	rcu_read_unlock();
}

static bool tctx_prio_should_hide(const struct pt_regs *regs, int target_which)
{
	const struct pt_regs *uregs;
	int which;
	int who_raw;
	u32 who;

	if (likely(atomic_read(&active_apphide_count) == 0))
		return false;

	uregs = (const struct pt_regs *)regs->regs[0];
	if (unlikely(!uregs))
		return false;

	which = (int)uregs->regs[0];
	if (which != target_which)
		return false;

	who_raw = (int)uregs->regs[1];
	if (who_raw <= 0)
		return false;

	who = (u32)who_raw;
	if (uid_eq(make_kuid(current_cred()->user_ns, who), current_uid()))
		return false;

	return tctx_is_uid_hidden(READ_ONCE(current->signal), who);
}

static int tctx_prio_user_entry(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	/* Return non-zero to skip arming the return trampoline on the fast path. */
	return tctx_prio_should_hide(regs, PRIO_USER) ? 0 : 1;
}

static int tctx_setprio_user_entry(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	struct pt_regs *uregs;

	if (!tctx_prio_should_hide(regs, PRIO_USER))
		return 1;
	/* Force an immediate side-effect-free -EINVAL inside setpriority(); ret rewrites to -ESRCH. */
	uregs = (struct pt_regs *)regs->regs[0];
	uregs->regs[0] = (u64)(long)-1;
	return 0;
}

static int tctx_ioprio_user_entry(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	return tctx_prio_should_hide(regs, IOPRIO_WHO_USER) ? 0 : 1;
}

static int tctx_ioprio_set_user_entry(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	struct pt_regs *uregs;

	if (!tctx_prio_should_hide(regs, IOPRIO_WHO_USER))
		return 1;
	/* Force an immediate side-effect-free -EINVAL inside ioprio_set(); ret rewrites to -ESRCH. */
	uregs = (struct pt_regs *)regs->regs[0];
	uregs->regs[0] = (u64)(long)-1;
	return 0;
}

static int tctx_prio_ret(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	regs->regs[0] = (u64)(long)-ESRCH;
	return 0;
}

static struct kretprobe tctx_prio_krps[] = {
	{
		.kp.symbol_name = "__arm64_sys_getpriority",
		.entry_handler = tctx_prio_user_entry,
		.handler = tctx_prio_ret,
		.maxactive = 128,
	},
	{
		.kp.symbol_name = "__arm64_sys_setpriority",
		.entry_handler = tctx_setprio_user_entry,
		.handler = tctx_prio_ret,
		.maxactive = 128,
	},
	{
		.kp.symbol_name = "__arm64_sys_ioprio_get",
		.entry_handler = tctx_ioprio_user_entry,
		.handler = tctx_prio_ret,
		.maxactive = 128,
	},
	{
		.kp.symbol_name = "__arm64_sys_ioprio_set",
		.entry_handler = tctx_ioprio_set_user_entry,
		.handler = tctx_prio_ret,
		.maxactive = 128,
	},
};

static DEFINE_MUTEX(prio_krps_lock);
static bool prio_krps_registered;

static int tctx_register_prio_krps(void)
{
	size_t i;
	int ret;

	for (i = 0; i < ARRAY_SIZE(tctx_prio_krps); i++) {
		tctx_prio_krps[i].kp.addr = NULL;
		ret = register_kretprobe(&tctx_prio_krps[i]);
		if (ret) {
			tctx_prio_krps[i].kp.addr = NULL;
			while (i > 0) {
				i--;
				unregister_kretprobe(&tctx_prio_krps[i]);
				tctx_prio_krps[i].kp.addr = NULL;
			}
			return ret;
		}
	}
	return 0;
}

static int tctx_ensure_prio_krps_registered(void)
{
	int ret = 0;

	if (likely(smp_load_acquire(&prio_krps_registered)))
		return 0;

	mutex_lock(&prio_krps_lock);
	if (!prio_krps_registered) {
		ret = tctx_register_prio_krps();
		if (!ret)
			smp_store_release(&prio_krps_registered, true);
	}
	mutex_unlock(&prio_krps_lock);
	return ret;
}

static void tctx_unregister_prio_krps(void)
{
	size_t i;

	mutex_lock(&prio_krps_lock);
	if (prio_krps_registered) {
		for (i = ARRAY_SIZE(tctx_prio_krps); i > 0; i--) {
			unregister_kretprobe(&tctx_prio_krps[i - 1]);
			tctx_prio_krps[i - 1].kp.addr = NULL;
		}
		smp_store_release(&prio_krps_registered, false);
	}
	mutex_unlock(&prio_krps_lock);
}

static void tctx_on_newtask(void *unused, struct task_struct *p, unsigned long clone_flags)
{
	struct signal_struct *cur_sig;
	struct signal_struct *new_sig;
	unsigned long flags;

	if (likely(atomic_read(&active_staged_count) == 0 &&
		   atomic_read(&active_sig_count) == 0))
		return;

	new_sig = READ_ONCE(p->signal);

	/* Fast path 1: Zygote staged one-shot child policy on fork(). */
	if (unlikely(atomic_read(&active_staged_count) > 0 && !(clone_flags & CLONE_THREAD))) {
		struct tctx_staged_node *st;
		struct tctx_staged_node *found = NULL;
		pid_t parent_tid = current->pid;

		spin_lock_irqsave(&tctx_lock, flags);
		hash_for_each_possible(staged_table, st, hnode, parent_tid) {
			if (st->parent_tid == parent_tid) {
				hash_del(&st->hnode);
				atomic_dec(&active_staged_count);
				found = st;
				break;
			}
		}
		if (found && new_sig) {
			struct tctx_sig_node *old = lookup_sig_locked(new_sig);
			struct tctx_sig_node *node = found->prealloc;

			if (old) {
				hash_del_rcu(&old->hnode);
				account_node_del_locked(old);
				call_rcu(&old->rcu, tctx_sig_node_rcu_free);
			}
			node->sig = new_sig;
			node->policy = found->policy;
			hash_add_rcu(sig_table, &node->hnode, sig_hash_key(new_sig));
			account_node_add_locked(node);
			spin_unlock_irqrestore(&tctx_lock, flags);
			kfree(found);
			return;
		}
		spin_unlock_irqrestore(&tctx_lock, flags);
		if (found) {
			kfree(found->prealloc);
			kref_put(&found->policy->ref, tctx_policy_release);
			kfree(found);
			return;
		}
	}

	/* Fast path 2: child process inheritance on fork() for protected tasks. */
	if (clone_flags & CLONE_THREAD)
		return;
	cur_sig = READ_ONCE(current->signal);
	if (atomic_read(&active_sig_count) == 0 || !cur_sig)
		return;

	if (new_sig && new_sig != cur_sig) {
		struct tctx_sig_node *parent_node;
		struct tctx_policy *pol = NULL;
		struct tctx_sig_node *child_node;
		struct tctx_sig_node *old;

		rcu_read_lock();
		parent_node = lookup_sig_rcu(cur_sig);
		if (unlikely(parent_node && parent_node->policy &&
			     kref_get_unless_zero(&parent_node->policy->ref)))
			pol = parent_node->policy;
		rcu_read_unlock();
		if (likely(!pol))
			return;

		child_node = kzalloc(sizeof(*child_node), GFP_ATOMIC);
		if (!child_node) {
			kref_put(&pol->ref, tctx_policy_release);
			return;
		}
		child_node->sig = new_sig;
		child_node->policy = pol;

		spin_lock_irqsave(&tctx_lock, flags);
		old = lookup_sig_locked(new_sig);
		if (old) {
			hash_del_rcu(&old->hnode);
			account_node_del_locked(old);
			call_rcu(&old->rcu, tctx_sig_node_rcu_free);
		}
		hash_add_rcu(sig_table, &child_node->hnode, sig_hash_key(new_sig));
		account_node_add_locked(child_node);
		spin_unlock_irqrestore(&tctx_lock, flags);
	}
}

static void tctx_on_process_exit(void *unused, struct task_struct *task)
{
	struct signal_struct *sig;
	struct tctx_sig_node *node;
	unsigned long flags;
	bool hit = false;

	if (likely(atomic_read(&active_sig_count) == 0 &&
		   atomic_read(&active_staged_count) == 0))
		return;

	if (unlikely(atomic_read(&active_staged_count) > 0)) {
		struct tctx_staged_node *st;
		struct tctx_staged_node *found = NULL;
		pid_t tid = task->pid;

		spin_lock_irqsave(&tctx_lock, flags);
		hash_for_each_possible(staged_table, st, hnode, tid) {
			if (st->parent_tid == tid) {
				hash_del(&st->hnode);
				atomic_dec(&active_staged_count);
				found = st;
				break;
			}
		}
		spin_unlock_irqrestore(&tctx_lock, flags);
		if (found) {
			kfree(found->prealloc);
			kref_put(&found->policy->ref, tctx_policy_release);
			kfree(found);
		}
	}

	if (atomic_read(&active_sig_count) == 0)
		return;

	sig = READ_ONCE(task->signal);
	if (!sig || atomic_read(&sig->live) != 0)
		return;

	rcu_read_lock();
	hit = (lookup_sig_rcu(sig) != NULL);
	rcu_read_unlock();
	if (likely(!hit))
		return;

	/* sched_process_exit fires at kernel/exit.c:889 strictly after
	 * atomic_dec_and_test(&sig->live) and before free_signal_struct().
	 */
	spin_lock_irqsave(&tctx_lock, flags);
	node = lookup_sig_locked(sig);
	if (node && atomic_read(&sig->live) == 0) {
		hash_del_rcu(&node->hnode);
		account_node_del_locked(node);
		call_rcu(&node->rcu, tctx_sig_node_rcu_free);
	}
	spin_unlock_irqrestore(&tctx_lock, flags);
}

static void tctx_find_tp_cb(struct tracepoint *tp, void *priv)
{
	if (tp->name && strcmp(tp->name, "sched_process_exit") == 0)
		*(struct tracepoint **)priv = tp;
}

/* ── Root-only ioctl transaction interface multiplexed on properties_serial ── */

static int cmp_u32(const void *a, const void *b)
{
	u32 va = *(const u32 *)a;
	u32 vb = *(const u32 *)b;

	if (va < vb)
		return -1;
	if (va > vb)
		return 1;
	return 0;
}

static struct tctx_policy *ensure_building_policy(struct tctx_ctrl_session *sess)
{
	if (!sess->building) {
		struct tctx_policy *pol = kzalloc(sizeof(*pol), GFP_KERNEL);

		if (!pol)
			return NULL;
		kref_init(&pol->ref);
		sess->building = pol;
	}
	return sess->building;
}

static void drop_building_policy(struct tctx_ctrl_session *sess)
{
	if (sess->building) {
		kref_put(&sess->building->ref, tctx_policy_release);
		sess->building = NULL;
	}
}

static int handle_set_hidden_uids(struct tctx_ctrl_session *sess,
				  const char __user *payload, u32 payload_len)
{
	struct tctx_hidden_uids_req req;
	struct tctx_policy *pol;
	u32 *uids = NULL;
	u32 unique = 0;
	u32 i;

	if (payload_len < sizeof(req))
		return -EINVAL;
	if (copy_from_user(&req, payload, sizeof(req)))
		return -EFAULT;
	if (req.count > TCTX_MAX_HIDDEN_UIDS)
		return -EINVAL;
	if (payload_len != sizeof(req) + req.count * sizeof(u32))
		return -EINVAL;

	pol = ensure_building_policy(sess);
	if (!pol)
		return -ENOMEM;

	if (req.count > 0) {
		uids = kmalloc_array(req.count, sizeof(u32), GFP_KERNEL);
		if (!uids)
			return -ENOMEM;
		if (copy_from_user(uids, payload + sizeof(req), req.count * sizeof(u32))) {
			kfree(uids);
			return -EFAULT;
		}
		sort(uids, req.count, sizeof(u32), cmp_u32, NULL);
		for (i = 0; i < req.count; i++) {
			if (uids[i] == 0)
				continue;
			if (unique == 0 || uids[unique - 1] != uids[i])
				uids[unique++] = uids[i];
		}
		if (unique == 0) {
			kfree(uids);
			uids = NULL;
		}
	}

	kfree(pol->hidden_uids);
	pol->hidden_uids = uids;
	pol->nr_hidden = unique;
	return 0;
}

static int handle_add_prop_area(struct tctx_ctrl_session *sess,
				const char __user *payload, u32 payload_len)
{
	struct tctx_add_prop_req req;
	struct tctx_policy *pol;
	struct file *pf;
	struct inode *inode;
	struct dentry *dentry;
	struct dentry *parent;
	struct inode *p_inode;
	struct tctx_prop_overlay *ovl;
	unsigned long ino;
	loff_t file_size;
	u32 total_pages;
	u32 valid_pages;
	u32 i;
	const char __user *udata;
	u32 remaining;
	int ret = 0;

	if (payload_len < sizeof(req))
		return -EINVAL;
	if (copy_from_user(&req, payload, sizeof(req)))
		return -EFAULT;
	if (req.prop_fd < 0 || req.total_size == 0 ||
	    req.total_size > TCTX_MAX_PROP_AREA_BYTES ||
	    req.valid_len > req.total_size ||
	    payload_len != sizeof(req) + req.valid_len)
		return -EINVAL;

	pf = fget(req.prop_fd);
	if (!pf)
		return -EBADF;

	inode = file_inode(pf);
	dentry = pf->f_path.dentry;
	rcu_read_lock();
	parent = dentry ? READ_ONCE(dentry->d_parent) : NULL;
	p_inode = parent ? d_inode(parent) : NULL;
	if (!inode || !S_ISREG(inode->i_mode) ||
	    !inode->i_sb || inode->i_sb->s_magic != TMPFS_MAGIC ||
	    !p_inode || !tctx_is_props_dir_dentry(parent)) {
		rcu_read_unlock();
		fput(pf);
		return -EINVAL;
	}
	ino = inode->i_ino;
	{
		unsigned long dir_ino = p_inode->i_ino;
		struct super_block *sb = inode->i_sb;

		rcu_read_unlock();
		file_size = i_size_read(inode);
		if (file_size <= 0 || file_size != req.total_size) {
			fput(pf);
			return -EINVAL;
		}
		if (smp_load_acquire(&props_sb) == NULL) {
			unsigned long flags;

			spin_lock_irqsave(&tctx_lock, flags);
			if (!smp_load_acquire(&props_sb)) {
				smp_store_release(&props_dir_ino, dir_ino);
				smp_store_release(&props_sb, sb);
			}
			spin_unlock_irqrestore(&tctx_lock, flags);
		} else if (smp_load_acquire(&props_sb) != sb ||
			   smp_load_acquire(&props_dir_ino) != dir_ino) {
			fput(pf);
			return -EINVAL;
		}
	}
	fput(pf);

	pol = ensure_building_policy(sess);
	if (!pol)
		return -ENOMEM;

	total_pages = DIV_ROUND_UP(req.total_size, PAGE_SIZE);
	valid_pages = DIV_ROUND_UP(req.valid_len, PAGE_SIZE);

	ovl = kzalloc(sizeof(*ovl), GFP_KERNEL);
	if (!ovl)
		return -ENOMEM;
	kref_init(&ovl->ref);
	INIT_HLIST_NODE(&ovl->cache_node);
	ovl->ino = ino;
	ovl->content_hash = 0xcbf29ce484222325ULL;
	ovl->total_size = req.total_size;
	ovl->total_pages = total_pages;
	ovl->valid_pages = valid_pages;

	ovl->shm_file = shmem_file_setup("properties_serial", req.total_size, VM_NORESERVE);
	if (IS_ERR(ovl->shm_file)) {
		ret = PTR_ERR(ovl->shm_file);
		ovl->shm_file = NULL;
		kref_put(&ovl->ref, tctx_prop_overlay_release);
		return ret;
	}
	mapping_set_unevictable(ovl->shm_file->f_mapping);

	if (valid_pages > 0) {
		ovl->pages = kcalloc(valid_pages, sizeof(struct page *), GFP_KERNEL);
		if (!ovl->pages) {
			kref_put(&ovl->ref, tctx_prop_overlay_release);
			return -ENOMEM;
		}
		udata = payload + sizeof(req);
		remaining = req.valid_len;
		for (i = 0; i < valid_pages; i++) {
			struct page *pg = shmem_read_mapping_page_gfp(
				ovl->shm_file->f_mapping, i, GFP_KERNEL);
			void *kaddr;
			u32 chunk;
			u32 off;

			if (IS_ERR(pg)) {
				ret = PTR_ERR(pg);
				break;
			}
			ovl->pages[i] = pg;
			chunk = min_t(u32, remaining, PAGE_SIZE);
			/* GFP_KERNEL pages are always linearly mapped on arm64 (no HIGHMEM). */
			kaddr = page_address(pg);
			if (chunk > 0) {
				if (copy_from_user(kaddr, udata, chunk)) {
					ret = -EFAULT;
					break;
				}
				udata += chunk;
				remaining -= chunk;
			}
			for (off = 0; off < PAGE_SIZE; off += sizeof(u64)) {
				u64 word;

				memcpy(&word, (const u8 *)kaddr + off, sizeof(word));
				ovl->content_hash ^= word;
				ovl->content_hash *= 0x100000001b3ULL;
			}
			/* Match stock tmpfs prop_area smaps accounting (Shared_Dirty, 0 Shared_Clean). */
			set_page_dirty(pg);
		}
		if (ret) {
			kref_put(&ovl->ref, tctx_prop_overlay_release);
			return ret;
		}
	}

	ovl = tctx_prop_overlay_intern(ovl);

	for (i = 0; i < pol->nr_props; i++) {
		if (pol->props[i]->ino == ino) {
			kref_put(&pol->props[i]->ref, tctx_prop_overlay_release);
			pol->props[i] = ovl;
			return 0;
		}
	}
	if (pol->nr_props >= TCTX_MAX_PROP_AREAS) {
		kref_put(&ovl->ref, tctx_prop_overlay_release);
		return -ENOSPC;
	}
	pol->props[pol->nr_props++] = ovl;
	return 0;
}

static int handle_commit(struct tctx_ctrl_session *sess,
			 const char __user *payload, u32 payload_len)
{
	struct tctx_commit_req req;
	struct tctx_policy *pol;
	unsigned long flags;

	if (payload_len != sizeof(req))
		return -EINVAL;
	if (copy_from_user(&req, payload, sizeof(req)))
		return -EFAULT;
	if (req.mode != TCTX_COMMIT_SELF && req.mode != TCTX_COMMIT_STAGE_CHILD)
		return -EINVAL;

	pol = sess->building;
	if (!pol || (pol->nr_hidden == 0 && pol->nr_props == 0)) {
		drop_building_policy(sess);
		return 0;
	}

	if (pol->nr_hidden > 0) {
		int ret = tctx_ensure_prio_krps_registered();

		if (ret)
			return ret;
	}

	if (req.mode == TCTX_COMMIT_SELF) {
		struct signal_struct *cur_sig = READ_ONCE(current->signal);
		struct tctx_sig_node *node;
		struct tctx_sig_node *old;

		if (!cur_sig)
			return -EINVAL;
		node = kzalloc(sizeof(*node), GFP_KERNEL);
		if (!node)
			return -ENOMEM;

		sess->building = NULL;
		node->sig = cur_sig;
		node->policy = pol;

		spin_lock_irqsave(&tctx_lock, flags);
		old = lookup_sig_locked(cur_sig);
		if (old) {
			hash_del_rcu(&old->hnode);
			account_node_del_locked(old);
			call_rcu(&old->rcu, tctx_sig_node_rcu_free);
		}
		hash_add_rcu(sig_table, &node->hnode, sig_hash_key(cur_sig));
		account_node_add_locked(node);
		spin_unlock_irqrestore(&tctx_lock, flags);
		return 0;
	}

	/* TCTX_COMMIT_STAGE_CHILD */
	{
		struct tctx_staged_node *st = kzalloc(sizeof(*st), GFP_KERNEL);
		struct tctx_sig_node *pre = kzalloc(sizeof(*pre), GFP_KERNEL);
		struct tctx_staged_node *old = NULL;
		struct tctx_staged_node *cur;
		pid_t tid = current->pid;

		if (!st || !pre) {
			kfree(st);
			kfree(pre);
			return -ENOMEM;
		}
		sess->building = NULL;
		st->parent_tid = tid;
		st->policy = pol;
		st->prealloc = pre;

		spin_lock_irqsave(&tctx_lock, flags);
		hash_for_each_possible(staged_table, cur, hnode, tid) {
			if (cur->parent_tid == tid) {
				hash_del(&cur->hnode);
				atomic_dec(&active_staged_count);
				old = cur;
				break;
			}
		}
		hash_add(staged_table, &st->hnode, tid);
		atomic_inc(&active_staged_count);
		spin_unlock_irqrestore(&tctx_lock, flags);

		if (old) {
			kfree(old->prealloc);
			kref_put(&old->policy->ref, tctx_policy_release);
			kfree(old);
		}
		return 0;
	}
}

static int handle_clear_staged(void)
{
	struct tctx_staged_node *cur;
	struct tctx_staged_node *found = NULL;
	unsigned long flags;
	pid_t tid = current->pid;

	if (atomic_read(&active_staged_count) == 0)
		return 0;

	spin_lock_irqsave(&tctx_lock, flags);
	hash_for_each_possible(staged_table, cur, hnode, tid) {
		if (cur->parent_tid == tid) {
			hash_del(&cur->hnode);
			atomic_dec(&active_staged_count);
			found = cur;
			break;
		}
	}
	spin_unlock_irqrestore(&tctx_lock, flags);

	if (found) {
		kfree(found->prealloc);
		kref_put(&found->policy->ref, tctx_policy_release);
		kfree(found);
	}
	return 0;
}

static int tctx_ctl_open(struct inode *inode, struct file *file)
{
	file->private_data = NULL;
	return 0;
}

static int tctx_ctl_release(struct inode *inode, struct file *file)
{
	struct tctx_ctrl_session *sess = file->private_data;

	if (sess) {
		drop_building_policy(sess);
		kfree(sess);
		file->private_data = NULL;
	}
	return 0;
}

static ssize_t tctx_ctl_read_iter(struct kiocb *iocb, struct iov_iter *to)
{
	const struct file_operations *orig = file_inode(iocb->ki_filp)->i_fop;

	if (orig && orig->read_iter)
		return orig->read_iter(iocb, to);
	return -EINVAL;
}

static int tctx_ctl_mmap(struct file *file, struct vm_area_struct *vma)
{
	const struct file_operations *orig = file_inode(file)->i_fop;

	if (orig && orig->mmap)
		return orig->mmap(file, vma);
	return -ENODEV;
}

static struct tctx_ctrl_session *tctx_ctl_get_session(struct file *file)
{
	struct tctx_ctrl_session *sess = smp_load_acquire(&file->private_data);
	struct tctx_ctrl_session *fresh;

	if (likely(sess))
		return sess;

	fresh = kzalloc(sizeof(*fresh), GFP_KERNEL);
	if (!fresh)
		return NULL;
	mutex_init(&fresh->lock);
	fresh->last_ack.magic = TCTX_MAGIC_ACK;
	fresh->last_ack.version = TCTX_PROTO_VERSION;
	fresh->last_ack.status = 0;
	fresh->last_ack.caps = TCTX_ALL_CAPS;
	if (cmpxchg_release(&file->private_data, NULL, fresh) != NULL) {
		kfree(fresh);
		return smp_load_acquire(&file->private_data);
	}
	return fresh;
}

static void tctx_latch_props_from_file(struct file *file)
{
	struct inode *inode;
	struct dentry *dentry;
	struct dentry *parent;
	struct inode *p_inode;
	struct super_block *sb;
	unsigned long dir_ino;
	unsigned long flags;

	if (likely(smp_load_acquire(&props_sb) != NULL))
		return;
	inode = file_inode(file);
	if (!inode || !inode->i_sb || inode->i_sb->s_magic != TMPFS_MAGIC)
		return;
	rcu_read_lock();
	dentry = file->f_path.dentry;
	parent = dentry ? READ_ONCE(dentry->d_parent) : NULL;
	p_inode = parent ? d_inode(parent) : NULL;
	if (!p_inode || !tctx_is_props_dir_dentry(parent)) {
		rcu_read_unlock();
		return;
	}
	dir_ino = p_inode->i_ino;
	sb = inode->i_sb;
	rcu_read_unlock();

	spin_lock_irqsave(&tctx_lock, flags);
	if (!smp_load_acquire(&props_sb)) {
		smp_store_release(&props_dir_ino, dir_ino);
		smp_store_release(&props_sb, sb);
	}
	spin_unlock_irqrestore(&tctx_lock, flags);
}

static long tctx_ctl_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct tctx_ioctl_req ureq;
	struct tctx_ctrl_session *sess;
	struct tctx_ack ack;
	const char __user *payload;
	int status = 0;

	if (cmd != TCTX_IOCTL_TX) {
		const struct file_operations *orig = file_inode(file)->i_fop;

		if (orig && orig->unlocked_ioctl)
			return orig->unlocked_ioctl(file, cmd, arg);
		return -ENOTTY;
	}
	if (!uid_eq(current_uid(), GLOBAL_ROOT_UID))
		return -EPERM;

	BUILD_BUG_ON(sizeof(struct tctx_ioctl_req) != 56);
	BUILD_BUG_ON(TCTX_IOCTL_TX != TCTX_IOCTL_TX_CHECK);

	if (copy_from_user(&ureq, (const void __user *)arg, sizeof(ureq)))
		return -EFAULT;
	if (ureq.hdr.magic != TCTX_MAGIC_REQ || ureq.hdr.version != TCTX_PROTO_VERSION)
		return -EINVAL;
	if (ureq.hdr.payload_len >
	    sizeof(struct tctx_add_prop_req) + TCTX_MAX_PROP_AREA_BYTES)
		return -EINVAL;
	if (ureq.hdr.payload_len > 0 && ureq.payload_ptr == 0)
		return -EINVAL;

	tctx_latch_props_from_file(file);
	sess = tctx_ctl_get_session(file);
	if (!sess)
		return -ENOMEM;

	payload = (const char __user *)(uintptr_t)ureq.payload_ptr;
	mutex_lock(&sess->lock);
	switch (ureq.hdr.op) {
	case TCTX_OP_PING:
		status = (ureq.hdr.payload_len == 0) ? 0 : -EINVAL;
		break;
	case TCTX_OP_RESET_TX:
		drop_building_policy(sess);
		status = 0;
		break;
	case TCTX_OP_SET_HIDDEN_UIDS:
		status = handle_set_hidden_uids(sess, payload, ureq.hdr.payload_len);
		break;
	case TCTX_OP_ADD_PROP_AREA:
		status = handle_add_prop_area(sess, payload, ureq.hdr.payload_len);
		break;
	case TCTX_OP_COMMIT:
		status = handle_commit(sess, payload, ureq.hdr.payload_len);
		break;
	case TCTX_OP_CLEAR_STAGED:
		status = handle_clear_staged();
		break;
	default:
		status = -EOPNOTSUPP;
		break;
	}
	ack.magic = TCTX_MAGIC_ACK;
	ack.version = TCTX_PROTO_VERSION;
	ack.status = status;
	ack.caps = TCTX_ALL_CAPS;
	sess->last_ack = ack;
	mutex_unlock(&sess->lock);

	if (copy_to_user(&((struct tctx_ioctl_req __user *)arg)->ack, &ack, sizeof(ack)))
		return -EFAULT;
	return 0;
}

#ifdef CONFIG_COMPAT
static long tctx_ctl_compat_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	if (cmd == TCTX_IOCTL_TX)
		return tctx_ctl_ioctl(file, cmd, (unsigned long)compat_ptr(arg));

	{
		const struct file_operations *orig = file_inode(file)->i_fop;

		if (orig && orig->compat_ioctl)
			return orig->compat_ioctl(file, cmd, arg);
	}
	return -ENOTTY;
}
#endif

static const struct file_operations tctx_ctl_fops = {
	.owner = THIS_MODULE,
	.open = tctx_ctl_open,
	.release = tctx_ctl_release,
	.llseek = generic_file_llseek,
	.read_iter = tctx_ctl_read_iter,
	.splice_read = copy_splice_read,
	.mmap = tctx_ctl_mmap,
	.unlocked_ioctl = tctx_ctl_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl = tctx_ctl_compat_ioctl,
#endif
};

static void tctx_clear_all_tables(void)
{
	HLIST_HEAD(staged_free);
	struct tctx_sig_node *snode;
	struct tctx_staged_node *st;
	struct hlist_node *tmp;
	unsigned long flags;
	int bkt;

	spin_lock_irqsave(&tctx_lock, flags);
	hash_for_each_safe(staged_table, bkt, tmp, st, hnode) {
		hash_del(&st->hnode);
		atomic_dec(&active_staged_count);
		hlist_add_head(&st->hnode, &staged_free);
	}
	hash_for_each_safe(sig_table, bkt, tmp, snode, hnode) {
		hash_del_rcu(&snode->hnode);
		account_node_del_locked(snode);
		call_rcu(&snode->rcu, tctx_sig_node_rcu_free);
	}
	spin_unlock_irqrestore(&tctx_lock, flags);

	hlist_for_each_entry_safe(st, tmp, &staged_free, hnode) {
		hlist_del(&st->hnode);
		kfree(st->prealloc);
		kref_put(&st->policy->ref, tctx_policy_release);
		kfree(st);
	}
	synchronize_rcu();
	/* call_rcu() callbacks may still be queued after the grace period. */
	rcu_barrier();
}

static int __init marble_task_ctx_init(void)
{
	int ret;

	tctx_zero_page = alloc_page(GFP_KERNEL | __GFP_ZERO);
	if (!tctx_zero_page)
		return -ENOMEM;

	ret = register_trace_android_vh_check_file_open(tctx_on_file_open, NULL);
	if (ret)
		goto err_zero;

	ret = register_trace_task_newtask(tctx_on_newtask, NULL);
	if (ret)
		goto err_open;

	for_each_kernel_tracepoint(tctx_find_tp_cb, &tctx_tp_process_exit);
	if (!tctx_tp_process_exit) {
		ret = -ENOENT;
		goto err_newtask;
	}
	ret = tracepoint_probe_register(tctx_tp_process_exit, tctx_on_process_exit, NULL);
	if (ret)
		goto err_newtask;

	return 0;

err_newtask:
	unregister_trace_task_newtask(tctx_on_newtask, NULL);
err_open:
	unregister_trace_android_vh_check_file_open(tctx_on_file_open, NULL);
	tracepoint_synchronize_unregister();
err_zero:
	__free_page(tctx_zero_page);
	tctx_zero_page = NULL;
	return ret;
}

static void __exit marble_task_ctx_exit(void)
{
	tctx_unregister_prio_krps();
	if (tctx_tp_process_exit)
		tracepoint_probe_unregister(tctx_tp_process_exit, tctx_on_process_exit, NULL);
	unregister_trace_task_newtask(tctx_on_newtask, NULL);
	unregister_trace_android_vh_check_file_open(tctx_on_file_open, NULL);
	tracepoint_synchronize_unregister();
	tctx_clear_all_tables();
	if (tctx_zero_page) {
		__free_page(tctx_zero_page);
		tctx_zero_page = NULL;
	}
}

module_init(marble_task_ctx_init);
module_exit(marble_task_ctx_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Per-process task context isolation and property view overlay for marble 6.6");
