// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPlus F2FS event log level controller ported to Marble Linux 6.6.165.
 * Uses exported native f2fs tracepoints (f2fs_sync_file_enter,
 * f2fs_write_checkpoint, f2fs_gc_begin) without kprobes or private headers.
 */
#include <linux/atomic.h>
#include <linux/cred.h>
#include <linux/errno.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/uidgid.h>

/* Minimal forward types required to parse include/trace/events/f2fs.h. */
typedef u32 block_t;
typedef u32 nid_t;
struct f2fs_sb_info;
struct f2fs_iostat_latency;
enum page_type {
	DATA = 0,
	NODE = 1,
	META,
	NR_PAGE_TYPE,
};
enum extent_type {
	EX_READ,
	EX_BLOCK_AGE,
	NR_EXTENT_CACHES,
};
enum f2fs_lock_name {
	LOCK_NAME_NONE,
	LOCK_NAME_CP_RWSEM,
	LOCK_NAME_NODE_CHANGE,
	LOCK_NAME_NODE_WRITE,
	LOCK_NAME_GC_LOCK,
	LOCK_NAME_CP_GLOBAL,
	LOCK_NAME_IO_RWSEM,
	LOCK_NAME_MAX,
};
#include <trace/events/f2fs.h>

#define F2FSLOG_MIN_LEVEL	0
#define F2FSLOG_MAX_LEVEL	7
#define F2FSLOG_DEFAULT_LEVEL	4

static atomic_t f2fslog_level = ATOMIC_INIT(F2FSLOG_DEFAULT_LEVEL);
static atomic64_t f2fs_sync_cnt = ATOMIC64_INIT(0);
static atomic64_t f2fs_ckpt_cnt = ATOMIC64_INIT(0);
static atomic64_t f2fs_gc_cnt = ATOMIC64_INIT(0);
static struct proc_dir_entry *f2fslog_dir;

static bool f2fslog_privileged(void)
{
	kuid_t uid = current_uid();

	return uid_eq(uid, GLOBAL_ROOT_UID) || uid_eq(uid, KUIDT_INIT(1000));
}

static void f2fslog_sync_file_cb(void *data, struct inode *inode)
{
	atomic64_inc(&f2fs_sync_cnt);
	if (atomic_read(&f2fslog_level) >= 6 && inode)
		pr_debug("[F2FS] sync_file ino=%lu\n", inode->i_ino);
}

static void f2fslog_ckpt_cb(void *data, struct super_block *sb, int reason,
			    const char *msg)
{
	atomic64_inc(&f2fs_ckpt_cnt);
	if (atomic_read(&f2fslog_level) >= 5 && sb)
		pr_debug("[F2FS][%s] checkpoint reason=%d msg=%s\n",
			 sb->s_id, reason, msg ? msg : "");
}

static void f2fslog_gc_cb(void *data, struct super_block *sb, int gc_type,
			  bool no_bg_gc, unsigned int nr_free_secs,
			  long long dirty_nodes, long long dirty_dents,
			  long long dirty_imeta, unsigned int free_sec,
			  unsigned int free_seg, int reserved_seg,
			  unsigned int prefree_seg)
{
	atomic64_inc(&f2fs_gc_cnt);
	if (atomic_read(&f2fslog_level) >= 5 && sb)
		pr_debug("[F2FS][%s] gc_begin type=%d free_sec=%u free_seg=%u\n",
			 sb->s_id, gc_type, free_sec, free_seg);
}

static int f2fslog_level_show(struct seq_file *m, void *unused)
{
	seq_printf(m, "f2fslog level: %d\n", atomic_read(&f2fslog_level));
	return 0;
}

static int f2fslog_level_open(struct inode *inode, struct file *file)
{
	return single_open(file, f2fslog_level_show, NULL);
}

static ssize_t f2fslog_level_write(struct file *file, const char __user *buf,
				   size_t count, loff_t *pos)
{
	char kbuf[16];
	int val;

	if (!f2fslog_privileged())
		return -EPERM;
	if (!count || count >= sizeof(kbuf))
		return -EINVAL;
	if (copy_from_user(kbuf, buf, count))
		return -EFAULT;
	if (memchr(kbuf, '\0', count))
		return -EINVAL;
	kbuf[count] = '\0';
	if (kstrtoint(strim(kbuf), 10, &val) ||
	    val < F2FSLOG_MIN_LEVEL || val > F2FSLOG_MAX_LEVEL)
		return -EINVAL;
	atomic_set(&f2fslog_level, val);
	return (ssize_t)count;
}

static const struct proc_ops f2fslog_level_ops = {
	.proc_open = f2fslog_level_open,
	.proc_read = seq_read,
	.proc_write = f2fslog_level_write,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

static int f2fslog_stat_show(struct seq_file *m, void *unused)
{
	seq_printf(m, "level=%d\nsync_file=%lld\ncheckpoint=%lld\ngc_begin=%lld\n",
		   atomic_read(&f2fslog_level),
		   atomic64_read(&f2fs_sync_cnt),
		   atomic64_read(&f2fs_ckpt_cnt),
		   atomic64_read(&f2fs_gc_cnt));
	return 0;
}

static int f2fslog_stat_open(struct inode *inode, struct file *file)
{
	return single_open(file, f2fslog_stat_show, NULL);
}

static const struct proc_ops f2fslog_stat_ops = {
	.proc_open = f2fslog_stat_open,
	.proc_read = seq_read,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

static int __init oplus_f2fslog_init(void)
{
	struct proc_dir_entry *ent;
	int ret;

	ret = register_trace_f2fs_sync_file_enter(f2fslog_sync_file_cb, NULL);
	if (ret)
		return ret;
	ret = register_trace_f2fs_write_checkpoint(f2fslog_ckpt_cb, NULL);
	if (ret)
		goto err_sync;
	ret = register_trace_f2fs_gc_begin(f2fslog_gc_cb, NULL);
	if (ret)
		goto err_ckpt;

	f2fslog_dir = proc_mkdir("f2fslog_storage", NULL);
	if (!f2fslog_dir) {
		ret = -ENOMEM;
		goto err_gc;
	}
	ent = proc_create("f2fslog_level", 0660, f2fslog_dir,
			  &f2fslog_level_ops);
	if (!ent) {
		ret = -ENOMEM;
		goto err_proc;
	}
	proc_set_user(ent, GLOBAL_ROOT_UID, KGIDT_INIT(1000));
	if (!proc_create("f2fslog_stat", 0444, f2fslog_dir,
			 &f2fslog_stat_ops)) {
		ret = -ENOMEM;
		goto err_proc;
	}
	return 0;

err_proc:
	proc_remove(f2fslog_dir);
	f2fslog_dir = NULL;
err_gc:
	unregister_trace_f2fs_gc_begin(f2fslog_gc_cb, NULL);
err_ckpt:
	unregister_trace_f2fs_write_checkpoint(f2fslog_ckpt_cb, NULL);
err_sync:
	unregister_trace_f2fs_sync_file_enter(f2fslog_sync_file_cb, NULL);
	tracepoint_synchronize_unregister();
	return ret;
}
module_init(oplus_f2fslog_init);

static void __exit oplus_f2fslog_exit(void)
{
	proc_remove(f2fslog_dir);
	f2fslog_dir = NULL;
	unregister_trace_f2fs_gc_begin(f2fslog_gc_cb, NULL);
	unregister_trace_f2fs_write_checkpoint(f2fslog_ckpt_cb, NULL);
	unregister_trace_f2fs_sync_file_enter(f2fslog_sync_file_cb, NULL);
	tracepoint_synchronize_unregister();
}
module_exit(oplus_f2fslog_exit);

MODULE_DESCRIPTION("OPlus F2FS event log level controller (tracepoint-based)");
MODULE_LICENSE("GPL");
