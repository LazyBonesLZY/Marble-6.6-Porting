// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2017-2020 Oplus. All rights reserved.
 * Read-only in-memory /proc/oplus_custom/ fallback for Marble (Linux 6.6).
 * Never opens or writes any block device or partition.
 */
#include <linux/fs.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/string.h>

#include "oplus_custom.h"

struct oplus_custom_data {
	struct proc_dir_entry *proc_dir;
	struct proc_dir_entry *proc_compat_link;
	TOplusCustConfigInf config;
};

static struct oplus_custom_data *g_custom;

static int nplusbenum_show(struct seq_file *m, void *v)
{
	seq_printf(m, "%u\n", g_custom->config.nplusbenumenabled);
	return 0;
}

static int nusbautoswitch_show(struct seq_file *m, void *v)
{
	seq_printf(m, "%u\n", g_custom->config.nusbautoswitch);
	return 0;
}

static int rpmb_enable_show(struct seq_file *m, void *v)
{
	seq_printf(m, "%d\n",
		   g_custom->config.rpmb_enable == RPMB_ENABLE_MAGIC ? 1 : 0);
	return 0;
}

static int rpmb_key_provisioned_show(struct seq_file *m, void *v)
{
	seq_printf(m, "%d\n",
		   g_custom->config.rpmb_key_provisioned ==
		   RPMB_KEY_PROVISIONED ? 1 : 0);
	return 0;
}

static int project_show(struct seq_file *m, void *v)
{
	seq_printf(m, "%.*s\n", (int)sizeof(g_custom->config.project),
		   g_custom->config.project);
	return 0;
}

static int status_show(struct seq_file *m, void *v)
{
	seq_puts(m, "in-memory read-only fallback (no block partition accessed)\n");
	return 0;
}

DEFINE_PROC_SHOW_ATTRIBUTE(nplusbenum);
DEFINE_PROC_SHOW_ATTRIBUTE(nusbautoswitch);
DEFINE_PROC_SHOW_ATTRIBUTE(rpmb_enable);
DEFINE_PROC_SHOW_ATTRIBUTE(rpmb_key_provisioned);
DEFINE_PROC_SHOW_ATTRIBUTE(project);
DEFINE_PROC_SHOW_ATTRIBUTE(status);

static ssize_t sensor_read(struct file *file, char __user *buf,
			   size_t count, loff_t *ppos)
{
	if (!g_custom)
		return -ENODEV;
	return simple_read_from_buffer(buf, count, ppos,
				       g_custom->config.Sensor,
				       sizeof(g_custom->config.Sensor));
}

static const struct proc_ops sensor_proc_ops = {
	.proc_read	= sensor_read,
	.proc_lseek	= default_llseek,
};

static ssize_t download_time_read(struct file *file, char __user *buf,
				  size_t count, loff_t *ppos)
{
	if (!g_custom)
		return -ENODEV;
	return simple_read_from_buffer(buf, count, ppos,
				       g_custom->config.DownloadTime,
				       sizeof(g_custom->config.DownloadTime));
}

static const struct proc_ops download_time_proc_ops = {
	.proc_read	= download_time_read,
	.proc_lseek	= default_llseek,
};

struct oplus_custom_entry {
	const char *name;
	const struct proc_ops *ops;
};

static const struct oplus_custom_entry custom_entries[] = {
	{ "nPlUsbEnumEnabled",		&nplusbenum_proc_ops },
	{ "nUsbAutoSwitch",		&nusbautoswitch_proc_ops },
	{ "Sensor",			&sensor_proc_ops },
	{ "DownloadTime",		&download_time_proc_ops },
	{ "rpmb_enable",		&rpmb_enable_proc_ops },
	{ "rpmb_key_provisioned",	&rpmb_key_provisioned_proc_ops },
	{ "project",			&project_proc_ops },
	{ "status",			&status_proc_ops },
};

static int __init oplus_custom_init(void)
{
	struct oplus_custom_data *data;
	size_t i;
	int ret;

	data = kzalloc(sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;

	data->config.nmagicnum1 = D_OPLUS_CUST_PART_MAGIC_NUM;
	data->config.nmagicnum2 = D_OPLUS_CUST_PART_CONFIG_MAGIC_NUM;
	data->config.rpmb_key_provisioned = RPMB_KEY_NOT_PROVISIONED;
	strscpy(data->config.project, "marble", sizeof(data->config.project));

	g_custom = data;

	data->proc_dir = proc_mkdir("oplus_custom", NULL);
	if (!data->proc_dir) {
		ret = -ENOMEM;
		goto err_free;
	}

	for (i = 0; i < ARRAY_SIZE(custom_entries); i++) {
		if (!proc_create(custom_entries[i].name, 0444,
				 data->proc_dir, custom_entries[i].ops)) {
			ret = -ENOMEM;
			goto err_proc;
		}
	}

	data->proc_compat_link = proc_symlink("oplusCustom", NULL,
					      "oplus_custom");
	if (!data->proc_compat_link)
		pr_warn("oplus_custom: failed to create /proc/oplusCustom symlink\n");

	pr_info("oplus_custom: initialized read-only in-memory fallback\n");
	return 0;

err_proc:
	proc_remove(data->proc_dir);
	data->proc_dir = NULL;
err_free:
	g_custom = NULL;
	kfree(data);
	return ret;
}

static void __exit oplus_custom_exit(void)
{
	struct oplus_custom_data *data = g_custom;

	if (!data)
		return;

	proc_remove(data->proc_compat_link);
	data->proc_compat_link = NULL;
	proc_remove(data->proc_dir);
	data->proc_dir = NULL;

	g_custom = NULL;
	kfree(data);
}

module_init(oplus_custom_init);
module_exit(oplus_custom_exit);

MODULE_DESCRIPTION("OPlus custom read-only in-memory fallback");
MODULE_AUTHOR("OPlus / Marble Linux 6.6 port");
MODULE_LICENSE("GPL");
