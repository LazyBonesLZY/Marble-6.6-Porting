// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPlus dynamic uprobe diagnostic module ported to Marble Linux 6.6.165.
 * Uses native uprobe_register/uprobe_unregister and filp_open/filp_close.
 * Zero kprobes and never triggers panic().
 */
#include <linux/atomic.h>
#include <linux/capability.h>
#include <linux/errno.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/list.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/timer.h>
#include <linux/uaccess.h>
#include <linux/uprobes.h>

#define OPLUS_UPROBE_MAX	16
#define OPLUS_UPROBE_PATH_MAX	128

struct oplus_uprobe_entry {
	struct list_head node;
	struct file *file;
	struct inode *inode;
	loff_t offset;
	char path[OPLUS_UPROBE_PATH_MAX];
	atomic64_t hit_count;
	atomic64_t ret_count;
	bool registered;
#ifdef CONFIG_UPROBES
	struct uprobe_consumer consumer;
#endif
};

static DEFINE_MUTEX(uprobe_lock);
static LIST_HEAD(uprobe_list);
static unsigned int uprobe_count;
static bool uprobe_enabled;
static struct proc_dir_entry *uprobe_dir;

#ifdef CONFIG_UPROBES
static int oplus_uprobe_handler(struct uprobe_consumer *self,
				struct pt_regs *regs)
{
	struct oplus_uprobe_entry *ent =
		container_of(self, struct oplus_uprobe_entry, consumer);

	if (READ_ONCE(uprobe_enabled))
		atomic64_inc(&ent->hit_count);
	return 0;
}

static int oplus_uprobe_ret_handler(struct uprobe_consumer *self,
				    unsigned long func, struct pt_regs *regs)
{
	struct oplus_uprobe_entry *ent =
		container_of(self, struct oplus_uprobe_entry, consumer);

	if (READ_ONCE(uprobe_enabled))
		atomic64_inc(&ent->ret_count);
	return 0;
}
#endif

static void oplus_uprobe_free_entry(struct oplus_uprobe_entry *ent)
{
#ifdef CONFIG_UPROBES
	if (ent->registered && ent->inode)
		uprobe_unregister(ent->inode, ent->offset, &ent->consumer);
#endif
	ent->registered = false;
	if (ent->file)
		filp_close(ent->file, NULL);
	kfree(ent);
}

static int oplus_uprobe_add(const char *path, loff_t offset)
{
	struct oplus_uprobe_entry *ent;
	struct file *filp;
	int ret = 0;

	if (!path || !*path || path[0] != '/' || offset < 0)
		return -EINVAL;
	if (strlen(path) >= OPLUS_UPROBE_PATH_MAX)
		return -ENAMETOOLONG;

	mutex_lock(&uprobe_lock);
	if (uprobe_count >= OPLUS_UPROBE_MAX) {
		mutex_unlock(&uprobe_lock);
		return -ENOSPC;
	}
	list_for_each_entry(ent, &uprobe_list, node) {
		if (!strcmp(ent->path, path) && ent->offset == offset) {
			mutex_unlock(&uprobe_lock);
			return -EEXIST;
		}
	}

	filp = filp_open(path, O_RDONLY, 0);
	if (IS_ERR(filp)) {
		mutex_unlock(&uprobe_lock);
		return PTR_ERR(filp);
	}
	if (!S_ISREG(file_inode(filp)->i_mode)) {
		filp_close(filp, NULL);
		mutex_unlock(&uprobe_lock);
		return -EINVAL;
	}

	ent = kzalloc(sizeof(*ent), GFP_KERNEL);
	if (!ent) {
		filp_close(filp, NULL);
		mutex_unlock(&uprobe_lock);
		return -ENOMEM;
	}
	ent->file = filp;
	ent->inode = file_inode(filp);
	ent->offset = offset;
	strscpy(ent->path, path, sizeof(ent->path));
#ifdef CONFIG_UPROBES
	ent->consumer.handler = oplus_uprobe_handler;
	ent->consumer.ret_handler = oplus_uprobe_ret_handler;
	ret = uprobe_register(ent->inode, ent->offset, &ent->consumer);
	if (ret) {
		filp_close(filp, NULL);
		kfree(ent);
		mutex_unlock(&uprobe_lock);
		return ret;
	}
	ent->registered = true;
#else
	filp_close(filp, NULL);
	kfree(ent);
	mutex_unlock(&uprobe_lock);
	return -EOPNOTSUPP;
#endif
	list_add_tail(&ent->node, &uprobe_list);
	uprobe_count++;
	mutex_unlock(&uprobe_lock);
	return ret;
}

static int oplus_uprobe_del(const char *path, loff_t offset)
{
	struct oplus_uprobe_entry *ent, *tmp;

	mutex_lock(&uprobe_lock);
	list_for_each_entry_safe(ent, tmp, &uprobe_list, node) {
		if (!strcmp(ent->path, path) && ent->offset == offset) {
			list_del(&ent->node);
			uprobe_count--;
			oplus_uprobe_free_entry(ent);
			mutex_unlock(&uprobe_lock);
			return 0;
		}
	}
	mutex_unlock(&uprobe_lock);
	return -ENOENT;
}

static void oplus_uprobe_clear_all(void)
{
	struct oplus_uprobe_entry *ent, *tmp;

	mutex_lock(&uprobe_lock);
	list_for_each_entry_safe(ent, tmp, &uprobe_list, node) {
		list_del(&ent->node);
		uprobe_count--;
		oplus_uprobe_free_entry(ent);
	}
	mutex_unlock(&uprobe_lock);
}

static int uprobe_status_show(struct seq_file *m, void *unused)
{
	struct oplus_uprobe_entry *ent;

	mutex_lock(&uprobe_lock);
	seq_printf(m, "supported=%d enabled=%d count=%u\n",
		   IS_ENABLED(CONFIG_UPROBES) ? 1 : 0,
		   uprobe_enabled ? 1 : 0, uprobe_count);
	list_for_each_entry(ent, &uprobe_list, node) {
		seq_printf(m, "%s 0x%llx hits=%lld ret=%lld\n",
			   ent->path, (unsigned long long)ent->offset,
			   atomic64_read(&ent->hit_count),
			   atomic64_read(&ent->ret_count));
	}
	mutex_unlock(&uprobe_lock);
	return 0;
}

static int uprobe_status_open(struct inode *inode, struct file *file)
{
	return single_open(file, uprobe_status_show, NULL);
}

static const struct proc_ops uprobe_status_ops = {
	.proc_open = uprobe_status_open,
	.proc_read = seq_read,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

static ssize_t uprobe_ctl_write(struct file *file, const char __user *buf,
				size_t count, loff_t *pos)
{
	char kbuf[OPLUS_UPROBE_PATH_MAX + 32], *line, *sep;
	unsigned long long off;
	int ret;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;
	if (!count || count >= sizeof(kbuf))
		return -EINVAL;
	if (copy_from_user(kbuf, buf, count))
		return -EFAULT;
	if (memchr(kbuf, '\0', count))
		return -EINVAL;
	kbuf[count] = '\0';
	line = strim(kbuf);

	if (!strcmp(line, "enable")) {
		mutex_lock(&uprobe_lock);
		WRITE_ONCE(uprobe_enabled, true);
		mutex_unlock(&uprobe_lock);
		return (ssize_t)count;
	}
	if (!strcmp(line, "disable")) {
		mutex_lock(&uprobe_lock);
		WRITE_ONCE(uprobe_enabled, false);
		mutex_unlock(&uprobe_lock);
		return (ssize_t)count;
	}
	if (!strcmp(line, "clear")) {
		oplus_uprobe_clear_all();
		return (ssize_t)count;
	}
	if (!strncmp(line, "add ", 4) || !strncmp(line, "del ", 4)) {
		bool is_add = !strncmp(line, "add ", 4);
		char *arg = line + 4;

		sep = strrchr(arg, ' ');
		if (!sep)
			return -EINVAL;
		*sep = '\0';
		ret = kstrtoull(strim(sep + 1), 0, &off);
		if (ret || off > LLONG_MAX)
			return -EINVAL;
		ret = is_add ? oplus_uprobe_add(arg, (loff_t)off) :
			       oplus_uprobe_del(arg, (loff_t)off);
		return ret ? ret : (ssize_t)count;
	}
	return -EINVAL;
}

static const struct proc_ops uprobe_ctl_ops = {
	.proc_open = uprobe_status_open,
	.proc_read = seq_read,
	.proc_write = uprobe_ctl_write,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

static int __init oplus_uprobe_init(void)
{
	uprobe_dir = proc_mkdir("oplus_uprobe", NULL);
	if (!uprobe_dir)
		return -ENOMEM;
	if (!proc_create("status", 0444, uprobe_dir, &uprobe_status_ops) ||
	    !proc_create("ctl", 0600, uprobe_dir, &uprobe_ctl_ops)) {
		proc_remove(uprobe_dir);
		uprobe_dir = NULL;
		return -ENOMEM;
	}
	return 0;
}
module_init(oplus_uprobe_init);

static void __exit oplus_uprobe_exit(void)
{
	proc_remove(uprobe_dir);
	uprobe_dir = NULL;
	oplus_uprobe_clear_all();
}
module_exit(oplus_uprobe_exit);

MODULE_DESCRIPTION("OPlus dynamic uprobe diagnostic module (safe, no panic)");
MODULE_LICENSE("GPL");
#ifdef CONFIG_GKI_HACKS_TO_FIX
MODULE_IMPORT_NS(VFS_internal_I_am_really_a_filesystem_and_am_NOT_a_driver);
#endif
