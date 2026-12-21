/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _OPLUS_FAULT_INJECT_H
#define _OPLUS_FAULT_INJECT_H

#include <linux/list.h>
#include <linux/proc_fs.h>

struct proc_tree_node {
	struct list_head entry;
	struct list_head sublist;
	struct proc_tree_node *parent;
	int type;
	bool is_test_node;
	char *name;
	struct proc_dir_entry *proc_node;
};

struct proc_tree_node *oplus_proc_inject_init(const char *name,
					      const struct proc_ops *ops,
					      void *data);
void oplus_proc_inject_exit(struct proc_tree_node *node);

#endif /* _OPLUS_FAULT_INJECT_H */
