// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPlus fault injection proc framework (common core only, NO kprobes).
 * Strictly disabled by default (enable=0) with root-only (0600) controls.
 */

#define pr_fmt(fmt) "oplus_fault_inject: " fmt

#include <linux/capability.h>
#include <linux/err.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/list.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/proc_fs.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/uaccess.h>

#include "oplus_fault_inject.h"

enum proc_inject_type {
	PROC_INJECT_DIR,
	PROC_INJECT_FILE,
};

#define OPLUS_INJECT_NAME	"oplus_fault_inject"
#define MAX_INJECT_PATH		128
#define MAX_INJECT_NODE_NAME	32
#define MAX_INJECT_DEPTH	4
#define MAX_INJECT_NODES	32

static bool enable;
module_param(enable, bool, 0600);
MODULE_PARM_DESC(enable, "Enable fault injection proc framework (default: 0)");

static DEFINE_MUTEX(inject_tree_lock);
static struct proc_tree_node root_proc_node;
static struct proc_dir_entry *enable_proc_entry;
static struct proc_dir_entry *test_proc_entry;
static unsigned int dynamic_node_count;

static bool valid_path_name(const char *name)
{
	static const char invchars[] = { ':', ' ', '*', '?', '<', '>', '|', '\\' };
	size_t len;
	size_t i;

	if (!name || !name[0])
		return false;

	len = strnlen(name, MAX_INJECT_PATH + 1);
	if (!len || len > MAX_INJECT_PATH)
		return false;

	if (name[0] == '/' || name[len - 1] == '/')
		return false;

	for (i = 0; i < sizeof(invchars); i++) {
		if (strchr(name, invchars[i]))
			return false;
	}

	if (strstr(name, "..") || strstr(name, "//"))
		return false;

	if (!strcmp(name, "enable") || !strcmp(name, "test"))
		return false;

	return true;
}

static struct proc_tree_node *find_child_locked(struct proc_tree_node *parent,
						const char *name)
{
	struct proc_tree_node *pnode;

	list_for_each_entry(pnode, &parent->sublist, entry) {
		if (!strcmp(pnode->name, name))
			return pnode;
	}

	return NULL;
}

static struct proc_tree_node *create_child_locked(struct proc_tree_node *parent,
						  const char *name, int type,
						  const struct proc_ops *ops,
						  void *data)
{
	struct proc_tree_node *existing;
	struct proc_tree_node *pdir;
	size_t name_len;

	name_len = strlen(name);
	if (!name_len || name_len >= MAX_INJECT_NODE_NAME)
		return ERR_PTR(-EINVAL);

	existing = find_child_locked(parent, name);
	if (existing)
		return existing;

	if (dynamic_node_count >= MAX_INJECT_NODES)
		return ERR_PTR(-ENOSPC);

	pdir = kzalloc(sizeof(*pdir), GFP_KERNEL);
	if (!pdir)
		return ERR_PTR(-ENOMEM);

	pdir->name = kstrdup(name, GFP_KERNEL);
	if (!pdir->name) {
		kfree(pdir);
		return ERR_PTR(-ENOMEM);
	}

	pdir->parent = parent;
	pdir->type = type;
	INIT_LIST_HEAD(&pdir->entry);
	INIT_LIST_HEAD(&pdir->sublist);

	if (type == PROC_INJECT_DIR)
		pdir->proc_node = proc_mkdir(pdir->name, parent->proc_node);
	else
		pdir->proc_node = proc_create_data(pdir->name, 0600,
						   parent->proc_node, ops, data);

	if (!pdir->proc_node) {
		kfree(pdir->name);
		kfree(pdir);
		return ERR_PTR(-ENOMEM);
	}

	list_add_tail(&pdir->entry, &parent->sublist);
	dynamic_node_count++;
	return pdir;
}

static void detach_children_locked(struct proc_tree_node *node,
				   struct list_head *dead, bool test_only)
{
	struct proc_tree_node *pnode;
	struct proc_tree_node *safe;

	list_for_each_entry_safe(pnode, safe, &node->sublist, entry) {
		detach_children_locked(pnode, dead, test_only);
		if (test_only && (!pnode->is_test_node || !list_empty(&pnode->sublist)))
			continue;
		list_del_init(&pnode->entry);
		if (dynamic_node_count > 0)
			dynamic_node_count--;
		list_add_tail(&pnode->entry, dead);
	}
}

static void free_detached_nodes(struct list_head *dead)
{
	struct proc_tree_node *pnode;
	struct proc_tree_node *safe;

	list_for_each_entry_safe(pnode, safe, dead, entry) {
		list_del(&pnode->entry);
		if (pnode->proc_node) {
			proc_remove(pnode->proc_node);
			pnode->proc_node = NULL;
		}
		kfree(pnode->name);
		kfree(pnode);
	}
}

static struct proc_tree_node *create_proc_path_locked(const char *name,
						      const struct proc_ops *ops,
						      void *data,
						      bool is_test)
{
	char path[MAX_INJECT_PATH + 1];
	char *ptr;
	char *token;
	struct proc_tree_node *created[MAX_INJECT_DEPTH];
	struct proc_tree_node *parent = &root_proc_node;
	struct proc_tree_node *node = NULL;
	int created_cnt = 0;
	int depth = 0;
	int err = -EINVAL;

	if (!root_proc_node.proc_node || !ops)
		return ERR_PTR(-EINVAL);

	strscpy(path, name, sizeof(path));
	ptr = path;

	while ((token = strsep(&ptr, "/")) != NULL) {
		bool existed;
		int want_type = (ptr && *ptr) ? PROC_INJECT_DIR : PROC_INJECT_FILE;

		if (!token[0] || ++depth > MAX_INJECT_DEPTH) {
			err = -EINVAL;
			goto err_unwind;
		}
		existed = find_child_locked(parent, token) != NULL;
		node = create_child_locked(parent, token, want_type,
					   want_type == PROC_INJECT_FILE ? ops : NULL,
					   want_type == PROC_INJECT_FILE ? data : NULL);
		if (IS_ERR(node)) {
			err = PTR_ERR(node);
			goto err_unwind;
		}
		if (node->type != want_type) {
			err = (want_type == PROC_INJECT_DIR) ? -ENOTDIR : -EISDIR;
			goto err_unwind;
		}
		if (!existed) {
			node->is_test_node = is_test;
			created[created_cnt++] = node;
		} else if (!is_test) {
			node->is_test_node = false;
		}
		parent = node;
	}

	if (!node)
		goto err_unwind;
	return node;

err_unwind:
	while (created_cnt > 0) {
		struct proc_tree_node *victim = created[--created_cnt];

		if (list_empty(&victim->sublist)) {
			list_del_init(&victim->entry);
			if (dynamic_node_count > 0)
				dynamic_node_count--;
			if (victim->proc_node)
				proc_remove(victim->proc_node);
			kfree(victim->name);
			kfree(victim);
		}
	}
	return ERR_PTR(err);
}

struct proc_tree_node *oplus_proc_inject_init(const char *name,
					      const struct proc_ops *ops,
					      void *data)
{
	struct proc_tree_node *node;

	if (!valid_path_name(name) || !ops) {
		pr_err("invalid inject path or ops\n");
		return NULL;
	}

	mutex_lock(&inject_tree_lock);
	if (!enable) {
		mutex_unlock(&inject_tree_lock);
		pr_debug("framework disabled (enable=0); refusing node %s\n", name);
		return NULL;
	}

	node = create_proc_path_locked(name, ops, data, false);
	mutex_unlock(&inject_tree_lock);

	if (IS_ERR(node)) {
		pr_err("failed to create inject path %s: %ld\n",
		       name, PTR_ERR(node));
		return NULL;
	}

	return node;
}
EXPORT_SYMBOL(oplus_proc_inject_init);

void oplus_proc_inject_exit(struct proc_tree_node *node)
{
	LIST_HEAD(dead);

	if (!node)
		return;

	mutex_lock(&inject_tree_lock);
	detach_children_locked(node, &dead, false);
	if (node != &root_proc_node) {
		list_del_init(&node->entry);
		if (dynamic_node_count > 0)
			dynamic_node_count--;
		list_add_tail(&node->entry, &dead);
	}
	mutex_unlock(&inject_tree_lock);

	free_detached_nodes(&dead);
}
EXPORT_SYMBOL(oplus_proc_inject_exit);

static ssize_t oplus_fault_enable_read(struct file *file, char __user *buf,
				       size_t count, loff_t *off)
{
	char out[8];
	int len;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;

	mutex_lock(&inject_tree_lock);
	len = scnprintf(out, sizeof(out), "%d\n", enable ? 1 : 0);
	mutex_unlock(&inject_tree_lock);

	return simple_read_from_buffer(buf, count, off, out, len);
}

static ssize_t oplus_fault_enable_write(struct file *file,
					const char __user *buf,
					size_t count, loff_t *off)
{
	char kbuf[16];
	char *trimmed;
	size_t len;
	bool new_val;
	int ret;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;

	if (!count)
		return 0;

	len = min(count, sizeof(kbuf) - 1);
	if (copy_from_user(kbuf, buf, len))
		return -EFAULT;
	kbuf[len] = '\0';
	trimmed = strim(kbuf);

	ret = kstrtobool(trimmed, &new_val);
	if (ret)
		return ret;

	mutex_lock(&inject_tree_lock);
	if (!root_proc_node.proc_node) {
		mutex_unlock(&inject_tree_lock);
		return -ENODEV;
	}
	enable = new_val;
	pr_info("fault inject enable=%d\n", enable ? 1 : 0);
	mutex_unlock(&inject_tree_lock);

	return count;
}

static const struct proc_ops oplus_fault_enable_ops = {
	.proc_open = simple_open,
	.proc_read = oplus_fault_enable_read,
	.proc_write = oplus_fault_enable_write,
	.proc_lseek = default_llseek,
};

static ssize_t oplus_fault_test_node_read(struct file *file, char __user *buf,
					  size_t count, loff_t *off)
{
	static const char msg[] = "hello test case\n";

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;

	return simple_read_from_buffer(buf, count, off, msg, sizeof(msg) - 1);
}

static const struct proc_ops oplus_fault_test_node_ops = {
	.proc_open = simple_open,
	.proc_read = oplus_fault_test_node_read,
	.proc_lseek = default_llseek,
};

static ssize_t oplus_fault_test_read(struct file *file, char __user *buf,
				     size_t count, loff_t *off)
{
	char out[64];
	int len;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;

	mutex_lock(&inject_tree_lock);
	len = scnprintf(out, sizeof(out), "enable=%d dynamic_nodes=%u\n",
			enable ? 1 : 0, dynamic_node_count);
	mutex_unlock(&inject_tree_lock);

	return simple_read_from_buffer(buf, count, off, out, len);
}

static ssize_t oplus_fault_test_write(struct file *file, const char __user *buf,
				      size_t count, loff_t *off)
{
	char kbuf[MAX_INJECT_PATH + 1];
	char *trimmed;
	size_t len;
	struct proc_tree_node *node;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;

	if (!count)
		return 0;

	len = min(count, sizeof(kbuf) - 1);
	if (copy_from_user(kbuf, buf, len))
		return -EFAULT;
	kbuf[len] = '\0';
	trimmed = strim(kbuf);

	if (!strcmp(trimmed, "cleanall")) {
		LIST_HEAD(dead);

		mutex_lock(&inject_tree_lock);
		if (!root_proc_node.proc_node) {
			mutex_unlock(&inject_tree_lock);
			return -ENODEV;
		}
		detach_children_locked(&root_proc_node, &dead, true);
		mutex_unlock(&inject_tree_lock);
		free_detached_nodes(&dead);
		return count;
	}

	if (!valid_path_name(trimmed))
		return -EINVAL;

	mutex_lock(&inject_tree_lock);
	if (!root_proc_node.proc_node) {
		mutex_unlock(&inject_tree_lock);
		return -ENODEV;
	}
	if (!enable) {
		mutex_unlock(&inject_tree_lock);
		return -EPERM;
	}
	node = create_proc_path_locked(trimmed, &oplus_fault_test_node_ops, NULL, true);
	mutex_unlock(&inject_tree_lock);

	if (IS_ERR(node))
		return PTR_ERR(node);

	return count;
}

static const struct proc_ops oplus_fault_test_ops = {
	.proc_open = simple_open,
	.proc_read = oplus_fault_test_read,
	.proc_write = oplus_fault_test_write,
	.proc_lseek = default_llseek,
};

static int __init oplus_inject_proc_init(void)
{
	int ret;

	INIT_LIST_HEAD(&root_proc_node.entry);
	INIT_LIST_HEAD(&root_proc_node.sublist);
	root_proc_node.name = OPLUS_INJECT_NAME;
	root_proc_node.type = PROC_INJECT_DIR;
	root_proc_node.proc_node = proc_mkdir(OPLUS_INJECT_NAME, NULL);
	if (!root_proc_node.proc_node) {
		pr_err("failed to create /proc/%s\n", OPLUS_INJECT_NAME);
		return -ENOMEM;
	}

	enable_proc_entry = proc_create("enable", 0600,
					root_proc_node.proc_node,
					&oplus_fault_enable_ops);
	if (!enable_proc_entry) {
		ret = -ENOMEM;
		goto err_root;
	}

	test_proc_entry = proc_create("test", 0600,
				      root_proc_node.proc_node,
				      &oplus_fault_test_ops);
	if (!test_proc_entry) {
		ret = -ENOMEM;
		goto err_enable;
	}

	pr_info("initialized /proc/%s (enable=%d, no kprobes)\n",
		OPLUS_INJECT_NAME, enable ? 1 : 0);
	return 0;

err_enable:
	remove_proc_entry("enable", root_proc_node.proc_node);
	enable_proc_entry = NULL;
err_root:
	proc_remove(root_proc_node.proc_node);
	root_proc_node.proc_node = NULL;
	return ret;
}

static void __exit oplus_inject_proc_exit(void)
{
	struct proc_dir_entry *test_ent, *enable_ent, *root_ent;

	mutex_lock(&inject_tree_lock);
	enable = false;
	test_ent = test_proc_entry;
	test_proc_entry = NULL;
	enable_ent = enable_proc_entry;
	enable_proc_entry = NULL;
	root_ent = root_proc_node.proc_node;
	root_proc_node.proc_node = NULL;
	mutex_unlock(&inject_tree_lock);

	/* Remove test/enable outside inject_tree_lock to avoid AB-BA with proc handlers. */
	proc_remove(test_ent);
	proc_remove(enable_ent);

	{
		LIST_HEAD(dead);

		mutex_lock(&inject_tree_lock);
		detach_children_locked(&root_proc_node, &dead, false);
		mutex_unlock(&inject_tree_lock);
		free_detached_nodes(&dead);
	}

	proc_remove(root_ent);
}

module_init(oplus_inject_proc_init);
module_exit(oplus_inject_proc_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("OPlus fault injection proc framework (no kprobes)");
