// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPlus runtime kprobe diagnostic patch manager for Marble 6.6.165.
 * Empty and disabled by default at module load; root-only control interface.
 */

#define pr_fmt(fmt) "oplus_patch: " fmt

#include <linux/atomic.h>
#include <linux/capability.h>
#include <linux/ctype.h>
#include <linux/errno.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/list.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/uaccess.h>

#include "oplus_patch.h"

#define LOG_BUF_SIZE		256U
#define MAX_HOOK_ENTRIES	32U

static struct proc_dir_entry *log_file;
static struct proc_dir_entry *ctl_file;
static struct log_entry *log_buffer;
static unsigned int log_index;
static atomic_t log_enabled = ATOMIC_INIT(0);
static bool allow_dynamic_kprobe;
module_param(allow_dynamic_kprobe, bool, 0444);
MODULE_PARM_DESC(allow_dynamic_kprobe, "Allow attaching arbitrary kprobes via /proc/kprobe_ctl (default 0)");
static LIST_HEAD(hook_list);
static DEFINE_MUTEX(hook_list_lock);
static DEFINE_SPINLOCK(log_lock);

static void log_add(const char *func_name)
{
	unsigned long flags;
	struct log_entry *entry;

	if (!func_name || !atomic_read(&log_enabled) || !log_buffer)
		return;

	spin_lock_irqsave(&log_lock, flags);
	entry = &log_buffer[log_index];
	strscpy(entry->comm, current->comm, sizeof(entry->comm));
	entry->pid = task_pid_nr(current);
	strscpy(entry->func, func_name, sizeof(entry->func));
	entry->duration_ns = 0;
	smp_wmb();
	log_index = (log_index + 1) % LOG_BUF_SIZE;
	spin_unlock_irqrestore(&log_lock, flags);
}

static int log_show(struct seq_file *m, void *v)
{
	struct log_entry *snapshot;
	unsigned long flags;
	unsigned int i, head, idx;

	snapshot = kmalloc_array(LOG_BUF_SIZE, sizeof(*snapshot), GFP_KERNEL);
	if (!snapshot)
		return -ENOMEM;

	spin_lock_irqsave(&log_lock, flags);
	head = log_index;
	if (log_buffer)
		memcpy(snapshot, log_buffer, LOG_BUF_SIZE * sizeof(*snapshot));
	else
		memset(snapshot, 0, LOG_BUF_SIZE * sizeof(*snapshot));
	spin_unlock_irqrestore(&log_lock, flags);

	seq_printf(m, "enabled=%d\n", atomic_read(&log_enabled));
	for (i = 0; i < LOG_BUF_SIZE; i++) {
		idx = (head + i) % LOG_BUF_SIZE;
		if (!snapshot[idx].func[0])
			continue;
		seq_printf(m, "[%4u] %16s (%5d): %s\n",
			   i, snapshot[idx].comm, snapshot[idx].pid,
			   snapshot[idx].func);
	}

	kfree(snapshot);
	return 0;
}

static int log_open(struct inode *inode, struct file *file)
{
	return single_open(file, log_show, NULL);
}

static const struct proc_ops log_proc_ops = {
	.proc_open = log_open,
	.proc_read = seq_read,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

#ifdef CONFIG_KPROBES
static int oplus_patch_pre_handler(struct kprobe *p, struct pt_regs *regs)
{
	if (p && p->symbol_name)
		log_add(p->symbol_name);
	return 0;
}

static int oplus_patch_ret_handler(struct kretprobe_instance *ri,
				   struct pt_regs *regs)
{
	struct kretprobe *rp = ri ? get_kretprobe(ri) : NULL;

	if (rp && rp->kp.symbol_name)
		log_add(rp->kp.symbol_name);
	return 0;
}

static int hook_register_locked(struct hook_entry *entry)
{
	if (entry->type == KPROBE_TYPE_KPROBE) {
		memset(&entry->kp, 0, sizeof(entry->kp));
		entry->kp.symbol_name = entry->name;
		entry->kp.pre_handler = oplus_patch_pre_handler;
		return register_kprobe(&entry->kp);
	}
	if (entry->type == KPROBE_TYPE_KRETPROBE) {
		memset(&entry->rp, 0, sizeof(entry->rp));
		entry->rp.kp.symbol_name = entry->name;
		entry->rp.handler = oplus_patch_ret_handler;
		entry->rp.maxactive = 0;
		return register_kretprobe(&entry->rp);
	}
	return -EINVAL;
}

static int hook_enable(const char *name, int type)
{
	struct hook_entry *entry;
	int ret = -ENOENT;

	mutex_lock(&hook_list_lock);
	list_for_each_entry(entry, &hook_list, list) {
		if (strcmp(entry->name, name) != 0 || entry->type != type)
			continue;
		if (entry->enabled) {
			ret = 0;
			goto out;
		}
		ret = hook_register_locked(entry);
		if (!ret)
			entry->enabled = 1;
		goto out;
	}
out:
	mutex_unlock(&hook_list_lock);
	return ret;
}

static void hook_disable(const char *name, int type)
{
	struct hook_entry *entry;

	mutex_lock(&hook_list_lock);
	list_for_each_entry(entry, &hook_list, list) {
		if (strcmp(entry->name, name) != 0 || entry->type != type ||
		    !entry->enabled)
			continue;
		if (type == KPROBE_TYPE_KPROBE)
			unregister_kprobe(&entry->kp);
		else if (type == KPROBE_TYPE_KRETPROBE)
			unregister_kretprobe(&entry->rp);
		entry->enabled = 0;
		break;
	}
	mutex_unlock(&hook_list_lock);
}

static void hook_enable_all(void)
{
	struct hook_entry *entry;
	int ret;

	mutex_lock(&hook_list_lock);
	list_for_each_entry(entry, &hook_list, list) {
		if (entry->enabled)
			continue;
		ret = hook_register_locked(entry);
		if (!ret)
			entry->enabled = 1;
	}
	mutex_unlock(&hook_list_lock);
}

static void hook_disable_all(void)
{
	struct hook_entry *entry;

	mutex_lock(&hook_list_lock);
	list_for_each_entry(entry, &hook_list, list) {
		if (!entry->enabled)
			continue;
		if (entry->type == KPROBE_TYPE_KPROBE)
			unregister_kprobe(&entry->kp);
		else if (entry->type == KPROBE_TYPE_KRETPROBE)
			unregister_kretprobe(&entry->rp);
		entry->enabled = 0;
	}
	mutex_unlock(&hook_list_lock);
}

static unsigned int hook_count_locked(void)
{
	struct hook_entry *entry;
	unsigned int n = 0;

	list_for_each_entry(entry, &hook_list, list)
		n++;
	return n;
}

static int hook_add_and_enable(const char *name, int type)
{
	struct hook_entry *entry;
	int ret;

	mutex_lock(&hook_list_lock);
	list_for_each_entry(entry, &hook_list, list) {
		if (strcmp(entry->name, name) == 0 && entry->type == type) {
			if (entry->enabled) {
				mutex_unlock(&hook_list_lock);
				return 0;
			}
			ret = hook_register_locked(entry);
			if (!ret)
				entry->enabled = 1;
			mutex_unlock(&hook_list_lock);
			return ret;
		}
	}

	if (hook_count_locked() >= MAX_HOOK_ENTRIES) {
		mutex_unlock(&hook_list_lock);
		return -ENOSPC;
	}

	entry = kzalloc(sizeof(*entry), GFP_KERNEL);
	if (!entry) {
		mutex_unlock(&hook_list_lock);
		return -ENOMEM;
	}

	entry->type = type;
	strscpy(entry->name, name, sizeof(entry->name));
	ret = hook_register_locked(entry);
	if (ret) {
		kfree(entry);
		mutex_unlock(&hook_list_lock);
		return ret;
	}

	entry->enabled = 1;
	list_add_tail(&entry->list, &hook_list);
	mutex_unlock(&hook_list_lock);
	return 0;
}
#else
static int hook_enable(const char *name, int type) { return -EOPNOTSUPP; }
static void hook_disable(const char *name, int type) {}
static void hook_enable_all(void) {}
static void hook_disable_all(void) {}
static int hook_add_and_enable(const char *name, int type) { return -EOPNOTSUPP; }
#endif

static bool is_valid_symbol_name(const char *sym)
{
	size_t i;

	if (!sym || (!isalpha((unsigned char)sym[0]) && sym[0] != '_'))
		return false;

	for (i = 1; i < OPLUS_PATCH_SYM_MAX; i++) {
		unsigned char c = sym[i];

		if (c == '\0')
			return true;
		if (!isalnum(c) && c != '_')
			return false;
	}
	return false;
}

static ssize_t ctl_read(struct file *file, char __user *buf, size_t count,
			loff_t *ppos)
{
	struct hook_entry *entry;
	char *tmp;
	size_t off = 0;
	ssize_t ret;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;

	tmp = kmalloc(PAGE_SIZE, GFP_KERNEL);
	if (!tmp)
		return -ENOMEM;

	off += scnprintf(tmp + off, PAGE_SIZE - off, "log_enabled=%d\n",
			 atomic_read(&log_enabled));

	mutex_lock(&hook_list_lock);
	list_for_each_entry(entry, &hook_list, list) {
		if (off >= PAGE_SIZE - 1)
			break;
		off += scnprintf(tmp + off, PAGE_SIZE - off,
				 "%s [%s]: %s\n",
				 entry->name,
				 entry->type == KPROBE_TYPE_KPROBE ?
					"kprobe" : "kretprobe",
				 entry->enabled ? "enabled" : "disabled");
	}
	mutex_unlock(&hook_list_lock);

	ret = simple_read_from_buffer(buf, count, ppos, tmp, off);
	kfree(tmp);
	return ret;
}

static ssize_t ctl_write(struct file *file, const char __user *buf,
			 size_t count, loff_t *ppos)
{
	char cmd[128];
	const char *sym;
	int ret = 0;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;

	if (count == 0 || count >= sizeof(cmd))
		return -EINVAL;

	if (copy_from_user(cmd, buf, count))
		return -EFAULT;

	cmd[count] = '\0';
	cmd[strcspn(cmd, "\r\n")] = '\0';

	if (strcmp(cmd, "enable") == 0) {
		atomic_set(&log_enabled, 1);
	} else if (strcmp(cmd, "disable") == 0) {
		atomic_set(&log_enabled, 0);
	} else if (strcmp(cmd, "clear") == 0) {
		unsigned long flags;

		spin_lock_irqsave(&log_lock, flags);
		if (log_buffer)
			memset(log_buffer, 0, LOG_BUF_SIZE * sizeof(*log_buffer));
		log_index = 0;
		spin_unlock_irqrestore(&log_lock, flags);
	} else if (strcmp(cmd, "enable_all") == 0) {
		hook_enable_all();
	} else if (strcmp(cmd, "disable_all") == 0) {
		hook_disable_all();
	} else if (strncmp(cmd, "enable_kprobe:", 14) == 0) {
		if (!allow_dynamic_kprobe)
			return -EPERM;
		sym = cmd + 14;
		if (!is_valid_symbol_name(sym))
			return -EINVAL;
		ret = hook_enable(sym, KPROBE_TYPE_KPROBE);
		if (ret == -ENOENT)
			ret = hook_add_and_enable(sym, KPROBE_TYPE_KPROBE);
	} else if (strncmp(cmd, "disable_kprobe:", 15) == 0) {
		sym = cmd + 15;
		if (!is_valid_symbol_name(sym))
			return -EINVAL;
		hook_disable(sym, KPROBE_TYPE_KPROBE);
	} else if (strncmp(cmd, "enable_kretprobe:", 17) == 0) {
		if (!allow_dynamic_kprobe)
			return -EPERM;
		sym = cmd + 17;
		if (!is_valid_symbol_name(sym))
			return -EINVAL;
		ret = hook_enable(sym, KPROBE_TYPE_KRETPROBE);
		if (ret == -ENOENT)
			ret = hook_add_and_enable(sym, KPROBE_TYPE_KRETPROBE);
	} else if (strncmp(cmd, "disable_kretprobe:", 18) == 0) {
		sym = cmd + 18;
		if (!is_valid_symbol_name(sym))
			return -EINVAL;
		hook_disable(sym, KPROBE_TYPE_KRETPROBE);
	} else {
		return -EINVAL;
	}

	return ret < 0 ? ret : count;
}

static const struct proc_ops ctl_proc_ops = {
	.proc_read = ctl_read,
	.proc_write = ctl_write,
	.proc_lseek = noop_llseek,
};

static int __init oplus_patch_init(void)
{
	log_buffer = kcalloc(LOG_BUF_SIZE, sizeof(*log_buffer), GFP_KERNEL);
	if (!log_buffer)
		return -ENOMEM;

	log_file = proc_create("kprobe_log", 0444, NULL, &log_proc_ops);
	if (!log_file) {
		kfree(log_buffer);
		log_buffer = NULL;
		return -ENOMEM;
	}

	ctl_file = proc_create("kprobe_ctl", 0600, NULL, &ctl_proc_ops);
	if (!ctl_file) {
		proc_remove(log_file);
		log_file = NULL;
		kfree(log_buffer);
		log_buffer = NULL;
		return -ENOMEM;
	}

	pr_info("loaded (empty, disabled by default)\n");
	return 0;
}

static void __exit oplus_patch_exit(void)
{
	struct hook_entry *entry, *tmp;

	proc_remove(ctl_file);
	ctl_file = NULL;
	proc_remove(log_file);
	log_file = NULL;

	atomic_set(&log_enabled, 0);

	mutex_lock(&hook_list_lock);
	list_for_each_entry_safe(entry, tmp, &hook_list, list) {
#ifdef CONFIG_KPROBES
		if (entry->enabled) {
			if (entry->type == KPROBE_TYPE_KPROBE)
				unregister_kprobe(&entry->kp);
			else if (entry->type == KPROBE_TYPE_KRETPROBE)
				unregister_kretprobe(&entry->rp);
		}
#endif
		list_del(&entry->list);
		kfree(entry);
	}
	mutex_unlock(&hook_list_lock);

	kfree(log_buffer);
	log_buffer = NULL;
	mutex_destroy(&hook_list_lock);

	pr_info("unloaded\n");
}

module_init(oplus_patch_init);
module_exit(oplus_patch_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("OPlus runtime kprobe diagnostic patch manager");
