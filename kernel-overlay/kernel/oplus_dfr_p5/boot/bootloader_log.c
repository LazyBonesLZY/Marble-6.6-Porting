// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2018-2020 Oplus. All rights reserved.
 * Read-only /proc/bootloader_log backed by DT reserved-memory (Linux 6.6).
 */
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_reserved_mem.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/sizes.h>
#include <linux/string.h>

#define BL_LOG_MAX_SIZE	SZ_16M

struct bootloader_log_state {
	phys_addr_t paddr;
	size_t size;
	const char *vaddr;
	struct proc_dir_entry *proc_entry;
};

static struct bootloader_log_state bl_state;

static const char *const bl_compat_list[] = {
	"bootloader_log",
	"oplus,bootloader-log",
};

static const char *const bl_rmem_prefixes[] = {
	"bootloader_log",
	"boot_log",
	"xbl_log",
};

static int bootloader_log_show(struct seq_file *m, void *v)
{
	size_t len;

	if (!bl_state.vaddr || bl_state.size == 0) {
		seq_puts(m, "bootloader_log: unavailable\n");
		return 0;
	}

	len = strnlen(bl_state.vaddr, bl_state.size);
	if (len == 0) {
		seq_puts(m, "bootloader_log: empty\n");
		return 0;
	}

	seq_write(m, bl_state.vaddr, len);
	if (bl_state.vaddr[len - 1] != '\n')
		seq_putc(m, '\n');

	return 0;
}

static int bootloader_log_open(struct inode *inode, struct file *file)
{
	return single_open(file, bootloader_log_show, NULL);
}

static const struct proc_ops bootloader_log_fops = {
	.proc_open	= bootloader_log_open,
	.proc_read	= seq_read,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static struct device_node *find_bl_memory_node(void)
{
	struct device_node *np = NULL;
	struct device_node *rmem_parent;
	struct device_node *child;
	size_t i;

	for (i = 0; i < ARRAY_SIZE(bl_compat_list); i++) {
		np = of_find_compatible_node(NULL, NULL, bl_compat_list[i]);
		if (np) {
			struct device_node *mem_node;

			mem_node = of_parse_phandle(np, "memory-region", 0);
			if (!mem_node)
				mem_node = of_parse_phandle(
					np, "linux,contiguous-region", 0);
			if (mem_node) {
				of_node_put(np);
				return mem_node;
			}
			return np;
		}
	}

	rmem_parent = of_find_node_by_path("/reserved-memory");
	if (!rmem_parent)
		return NULL;

	for_each_child_of_node(rmem_parent, child) {
		for (i = 0; i < ARRAY_SIZE(bl_rmem_prefixes); i++) {
			if (of_node_name_prefix(child, bl_rmem_prefixes[i])) {
				of_node_put(rmem_parent);
				return child;
			}
		}
	}

	of_node_put(rmem_parent);
	return NULL;
}

static void map_bootloader_log(void)
{
	struct device_node *mem_node;
	struct reserved_mem *rmem;
	struct resource res;
	phys_addr_t paddr = 0;
	size_t size = 0;
	void *vaddr;

	mem_node = find_bl_memory_node();
	if (!mem_node) {
		pr_info("bootloader_log: no DT reserved-memory region found\n");
		return;
	}

	rmem = of_reserved_mem_lookup(mem_node);
	if (rmem && rmem->base && rmem->size) {
		paddr = rmem->base;
		size = rmem->size;
	} else if (of_address_to_resource(mem_node, 0, &res) == 0 &&
		   res.start && resource_size(&res)) {
		paddr = res.start;
		size = (size_t)resource_size(&res);
	}

	of_node_put(mem_node);

	if (!paddr || !size) {
		pr_info("bootloader_log: reserved-memory region has zero range\n");
		return;
	}

	if (size > BL_LOG_MAX_SIZE) {
		pr_warn("bootloader_log: clamping region size %zu to %d\n",
			size, BL_LOG_MAX_SIZE);
		size = BL_LOG_MAX_SIZE;
	}

	vaddr = memremap(paddr, size, MEMREMAP_WC);
	if (!vaddr) {
		pr_warn("bootloader_log: memremap(%pa, %zu) failed\n",
			&paddr, size);
		return;
	}

	bl_state.paddr = paddr;
	bl_state.size = size;
	bl_state.vaddr = vaddr;
	pr_info("bootloader_log: mapped %zu bytes at %pa\n", size, &paddr);
}

static int __init bootloader_log_init(void)
{
	map_bootloader_log();

	bl_state.proc_entry = proc_create("bootloader_log", 0444, NULL,
					  &bootloader_log_fops);
	if (!bl_state.proc_entry) {
		if (bl_state.vaddr) {
			memunmap((void *)bl_state.vaddr);
			bl_state.vaddr = NULL;
			bl_state.size = 0;
			bl_state.paddr = 0;
		}
		return -ENOMEM;
	}

	return 0;
}

static void __exit bootloader_log_exit(void)
{
	proc_remove(bl_state.proc_entry);
	bl_state.proc_entry = NULL;

	if (bl_state.vaddr) {
		memunmap((void *)bl_state.vaddr);
		bl_state.vaddr = NULL;
		bl_state.size = 0;
		bl_state.paddr = 0;
	}
}

module_init(bootloader_log_init);
module_exit(bootloader_log_exit);

MODULE_DESCRIPTION("OPlus bootloader log proc interface");
MODULE_AUTHOR("OPlus / Marble Linux 6.6 port");
MODULE_LICENSE("GPL");
