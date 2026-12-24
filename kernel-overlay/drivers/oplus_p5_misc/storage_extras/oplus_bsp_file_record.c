// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPlus filemap I/O file recorder ported to Marble Linux 6.6.165.
 * Uses native mm_filemap_add_to_page_cache(struct folio *) tracepoint
 * without kprobes or private headers.
 */
#include <linux/cred.h>
#include <linux/dcache.h>
#include <linux/errno.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/jump_label.h>
#include <linux/kernel.h>
#include <linux/ktime.h>
#include <linux/mm_types.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pagemap.h>
#include <linux/proc_fs.h>
#include <linux/sched.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/tracepoint.h>
#include <linux/uaccess.h>
#include <linux/uidgid.h>
#include <trace/events/filemap.h>

#define MAX_PROCESS_ENTRIES	32
#define FILE_REC_RING_MAX	64
#define FILE_REC_PATH_LEN	96

struct file_rec_proc {
	char comm[TASK_COMM_LEN];
	unsigned long last_ino;
	unsigned long hits;
};

struct file_rec_event {
	u64 ts_ns;
	pid_t pid;
	unsigned long ino;
	char comm[TASK_COMM_LEN];
	char name[FILE_REC_PATH_LEN];
};

static DEFINE_SPINLOCK(rec_lock);
static DEFINE_MUTEX(rec_ctl_lock);
static DEFINE_STATIC_KEY_FALSE(rec_enabled_key);
static struct file_rec_proc rec_procs[MAX_PROCESS_ENTRIES];
static unsigned int rec_proc_count;
static struct file_rec_event *rec_ring;
static unsigned int rec_head;
static unsigned int rec_count;
static bool rec_enabled;
static bool rec_tp_registered;
static struct proc_dir_entry *rec_proc_storage;
static struct proc_dir_entry *rec_proc_legacy;
static struct proc_dir_entry *rec_proc_enable;

#if IS_ENABLED(CONFIG_OPLUS_FEATURE_STORAGE_IO_METRICS)
extern struct proc_dir_entry *oplus_storage_get_proc_dir(void);
#endif

static const char *const default_comms[] = {
	"com.tencent.mm",
	"droid.ugc.aweme",
	"om.oplus.camera",
	"ndroid.systemui",
	"oloros.launcher",
	"loros.gallery3d",
	"ros.filemanager",
	"m.heytap.market",
};

static bool rec_is_privileged(void)
{
	kuid_t uid = current_uid();

	return uid_eq(uid, GLOBAL_ROOT_UID) || uid_eq(uid, KUIDT_INIT(1000));
}

static struct file_rec_proc *rec_find_locked(const char *comm)
{
	unsigned int i;

	for (i = 0; i < rec_proc_count; i++) {
		if (!strcmp(rec_procs[i].comm, comm))
			return &rec_procs[i];
	}
	return NULL;
}

static int rec_add_locked(const char *comm)
{
	if (!comm || !*comm)
		return -EINVAL;
	if (rec_find_locked(comm))
		return 0;
	if (rec_proc_count >= MAX_PROCESS_ENTRIES)
		return -ENOSPC;
	strscpy(rec_procs[rec_proc_count].comm, comm,
		sizeof(rec_procs[rec_proc_count].comm));
	rec_procs[rec_proc_count].last_ino = 0;
	rec_procs[rec_proc_count].hits = 0;
	rec_proc_count++;
	return 0;
}

static void rec_del_locked(const char *comm)
{
	unsigned int i;

	for (i = 0; i < rec_proc_count; i++) {
		if (!strcmp(rec_procs[i].comm, comm)) {
			rec_proc_count--;
			if (i < rec_proc_count)
				rec_procs[i] = rec_procs[rec_proc_count];
			memset(&rec_procs[rec_proc_count], 0,
			       sizeof(rec_procs[rec_proc_count]));
			return;
		}
	}
}

static void filemap_add_cb(void *data, struct folio *folio)
{
	struct address_space *mapping;
	struct inode *inode;
	struct file_rec_proc *ent;
	struct file_rec_event *ev;
	struct dentry *dentry;
	unsigned long flags;

	if (!static_branch_unlikely(&rec_enabled_key) || !folio || !folio->mapping)
		return;
	mapping = folio->mapping;
	if (folio_test_anon(folio))
		return;
	inode = mapping->host;
	if (!inode || !inode->i_ino)
		return;

	spin_lock_irqsave(&rec_lock, flags);
	ent = rec_find_locked(current->comm);
	if (!ent || ent->last_ino == inode->i_ino) {
		spin_unlock_irqrestore(&rec_lock, flags);
		return;
	}
	ent->last_ino = inode->i_ino;
	ent->hits++;
	if (rec_ring) {
		ev = &rec_ring[rec_head];
		ev->ts_ns = ktime_get_boottime_ns();
		ev->pid = current->pid;
		ev->ino = inode->i_ino;
		strscpy(ev->comm, current->comm, sizeof(ev->comm));
		ev->name[0] = '\0';
		rcu_read_lock();
		if (spin_trylock(&inode->i_lock)) {
			dentry = hlist_entry_safe(
				READ_ONCE(inode->i_dentry.first),
				struct dentry, d_u.d_alias);
			if (dentry && spin_trylock(&dentry->d_lock)) {
				size_t dlen = min_t(size_t, dentry->d_name.len,
						    sizeof(ev->name) - 1);

				memcpy(ev->name, dentry->d_name.name, dlen);
				ev->name[dlen] = '\0';
				spin_unlock(&dentry->d_lock);
			}
			spin_unlock(&inode->i_lock);
		}
		rcu_read_unlock();
		rec_head = (rec_head + 1) % FILE_REC_RING_MAX;
		if (rec_count < FILE_REC_RING_MAX)
			rec_count++;
	}
	spin_unlock_irqrestore(&rec_lock, flags);
}

static int file_rec_show(struct seq_file *m, void *unused)
{
	unsigned long flags;
	unsigned int i, start, idx;

	spin_lock_irqsave(&rec_lock, flags);
	seq_printf(m, "enabled=%d procs=%u events=%u\n",
		   rec_enabled ? 1 : 0, rec_proc_count, rec_count);
	for (i = 0; i < rec_proc_count; i++) {
		seq_printf(m, "proc: %s hits=%lu last_ino=%lu\n",
			   rec_procs[i].comm, rec_procs[i].hits,
			   rec_procs[i].last_ino);
	}
	if (rec_ring && rec_count) {
		start = rec_count < FILE_REC_RING_MAX ? 0 : rec_head;
		for (i = 0; i < rec_count; i++) {
			idx = (start + i) % FILE_REC_RING_MAX;
			seq_printf(m, "ev: %llu pid=%d %s ino=%lu name=%s\n",
				   rec_ring[idx].ts_ns, rec_ring[idx].pid,
				   rec_ring[idx].comm, rec_ring[idx].ino,
				   rec_ring[idx].name);
		}
	}
	spin_unlock_irqrestore(&rec_lock, flags);
	return 0;
}

static int file_rec_open(struct inode *inode, struct file *file)
{
	return single_open(file, file_rec_show, NULL);
}

static ssize_t file_rec_write(struct file *file, const char __user *buf,
			      size_t count, loff_t *pos)
{
	char kbuf[40], *cmd;
	unsigned long flags;
	int toggle = -1;
	int ret = 0;

	if (!rec_is_privileged())
		return -EPERM;
	if (!count || count >= sizeof(kbuf))
		return -EINVAL;
	if (copy_from_user(kbuf, buf, count))
		return -EFAULT;
	if (memchr(kbuf, '\0', count))
		return -EINVAL;
	kbuf[count] = '\0';
	cmd = strim(kbuf);

	mutex_lock(&rec_ctl_lock);
	spin_lock_irqsave(&rec_lock, flags);
	if (!strcmp(cmd, "1") || !strcmp(cmd, "on")) {
		rec_enabled = true;
		toggle = 1;
	} else if (!strcmp(cmd, "0") || !strcmp(cmd, "off")) {
		rec_enabled = false;
		toggle = 0;
	} else if (!strncmp(cmd, "add:", 4)) {
		ret = rec_add_locked(cmd + 4);
	} else if (!strncmp(cmd, "del:", 4)) {
		rec_del_locked(cmd + 4);
	} else if (!strcmp(cmd, "clear")) {
		rec_head = 0;
		rec_count = 0;
	} else {
		ret = -EINVAL;
	}
	spin_unlock_irqrestore(&rec_lock, flags);

	if (toggle == 1) {
		if (!rec_tp_registered) {
			ret = register_trace_mm_filemap_add_to_page_cache(
				filemap_add_cb, NULL);
			if (ret) {
				spin_lock_irqsave(&rec_lock, flags);
				rec_enabled = false;
				spin_unlock_irqrestore(&rec_lock, flags);
			} else {
				rec_tp_registered = true;
			}
		}
		if (!ret)
			static_branch_enable(&rec_enabled_key);
	} else if (toggle == 0) {
		static_branch_disable(&rec_enabled_key);
		if (rec_tp_registered) {
			unregister_trace_mm_filemap_add_to_page_cache(
				filemap_add_cb, NULL);
			tracepoint_synchronize_unregister();
			rec_tp_registered = false;
		}
	}
	mutex_unlock(&rec_ctl_lock);

	return ret ? ret : (ssize_t)count;
}

static const struct proc_ops file_rec_ops = {
	.proc_open = file_rec_open,
	.proc_read = seq_read,
	.proc_write = file_rec_write,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

static int __init oplus_file_record_init(void)
{
	unsigned long flags;
	size_t i;

	rec_ring = kcalloc(FILE_REC_RING_MAX, sizeof(*rec_ring), GFP_KERNEL);
	if (!rec_ring)
		return -ENOMEM;

	spin_lock_irqsave(&rec_lock, flags);
	for (i = 0; i < ARRAY_SIZE(default_comms); i++)
		rec_add_locked(default_comms[i]);
	spin_unlock_irqrestore(&rec_lock, flags);

	rec_proc_legacy = proc_create("io_file_record", 0660, NULL,
				      &file_rec_ops);
	if (rec_proc_legacy)
		proc_set_user(rec_proc_legacy, GLOBAL_ROOT_UID,
			      KGIDT_INIT(1000));

#if IS_ENABLED(CONFIG_OPLUS_FEATURE_STORAGE_IO_METRICS)
	{
		struct proc_dir_entry *storage_dir = oplus_storage_get_proc_dir();

		if (storage_dir) {
			rec_proc_storage = proc_create("file_record", 0660,
						       storage_dir,
						       &file_rec_ops);
			if (rec_proc_storage)
				proc_set_user(rec_proc_storage, GLOBAL_ROOT_UID,
					      KGIDT_INIT(1000));

			rec_proc_enable = proc_create("file_record_enable", 0660,
						      storage_dir,
						      &file_rec_ops);
			if (rec_proc_enable)
				proc_set_user(rec_proc_enable, GLOBAL_ROOT_UID,
					      KGIDT_INIT(1000));
		}
	}
#endif

	return 0;
}
module_init(oplus_file_record_init);

static void __exit oplus_file_record_exit(void)
{
	proc_remove(rec_proc_enable);
	proc_remove(rec_proc_storage);
	proc_remove(rec_proc_legacy);
	rec_proc_enable = NULL;
	rec_proc_storage = NULL;
	rec_proc_legacy = NULL;
	mutex_lock(&rec_ctl_lock);
	WRITE_ONCE(rec_enabled, false);
	static_branch_disable(&rec_enabled_key);
	if (rec_tp_registered) {
		unregister_trace_mm_filemap_add_to_page_cache(filemap_add_cb,
							      NULL);
		tracepoint_synchronize_unregister();
		rec_tp_registered = false;
	}
	mutex_unlock(&rec_ctl_lock);
	kfree(rec_ring);
	rec_ring = NULL;
}
module_exit(oplus_file_record_exit);

MODULE_DESCRIPTION("OPlus filemap I/O file path recorder");
MODULE_LICENSE("GPL");
MODULE_SOFTDEP("pre: oplus_bsp_storage_io_metrics");
