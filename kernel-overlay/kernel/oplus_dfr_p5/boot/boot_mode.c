// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2018-2020 Oplus. All rights reserved.
 * Boot mode reporting for Marble (Linux 6.6).
 */
#include <linux/kernel.h>
#include <linux/kobject.h>
#include <linux/module.h>
#include <linux/printk.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/string.h>
#include <linux/sysfs.h>

#include "boot_mode.h"
#include "oplus_project.h"

#define MAX_CMD_LENGTH	32

static struct kobject *systeminfo_kobj;
static struct proc_dir_entry *bootmode_proc;
static int ftm_mode = MSM_BOOT_MODE__NORMAL;
static char pwron_event[MAX_CMD_LENGTH + 1];
static char boot_mode_str[MAX_CMD_LENGTH + 1];
static char charger_reboot[MAX_CMD_LENGTH + 1];

int get_boot_mode(void)
{
	return ftm_mode;
}
EXPORT_SYMBOL_GPL(get_boot_mode);

bool qpnp_is_power_off_charging(void)
{
	return strcmp(boot_mode_str, "charger") == 0;
}
EXPORT_SYMBOL_GPL(qpnp_is_power_off_charging);

bool op_is_monitorable_boot(void)
{
	if (ftm_mode != MSM_BOOT_MODE__NORMAL)
		return false;

	return strcmp(boot_mode_str, "normal") == 0 ||
	       strcmp(boot_mode_str, "reboot") == 0 ||
	       strcmp(boot_mode_str, "kernel") == 0 ||
	       strcmp(boot_mode_str, "rtc") == 0;
}
EXPORT_SYMBOL_GPL(op_is_monitorable_boot);

bool qpnp_is_charger_reboot(void)
{
	return strcmp(charger_reboot, "1") == 0;
}
EXPORT_SYMBOL_GPL(qpnp_is_charger_reboot);

static ssize_t ftmmode_show(struct kobject *kobj, struct kobj_attribute *attr,
			    char *buf)
{
	return sysfs_emit(buf, "%d\n", ftm_mode);
}

static ssize_t sku_show(struct kobject *kobj, struct kobj_attribute *attr,
			char *buf)
{
	return sysfs_emit(buf, "%d\n", sku);
}

static struct kobj_attribute ftmmode_attr = __ATTR_RO(ftmmode);
static struct kobj_attribute sku_attr = __ATTR_RO(sku);

static struct attribute *systeminfo_attrs[] = {
	&ftmmode_attr.attr,
	&sku_attr.attr,
	NULL,
};

static const struct attribute_group systeminfo_attr_group = {
	.attrs = systeminfo_attrs,
};

static int oplus_bootmode_show(struct seq_file *m, void *v)
{
	seq_printf(m, "%s\n", boot_mode_str);
	return 0;
}

static int oplus_bootmode_open(struct inode *inode, struct file *file)
{
	return single_open(file, oplus_bootmode_show, NULL);
}

static const struct proc_ops oplus_bootmode_fops = {
	.proc_open	= oplus_bootmode_open,
	.proc_read	= seq_read,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static void parse_ftm_mode(void)
{
	if (strcmp(oplus_ftm_mode, "factory2") == 0)
		ftm_mode = MSM_BOOT_MODE__FACTORY;
	else if (strcmp(oplus_ftm_mode, "ftmwifi") == 0)
		ftm_mode = MSM_BOOT_MODE__WLAN;
	else if (strcmp(oplus_ftm_mode, "ftmmos") == 0)
		ftm_mode = MSM_BOOT_MODE__MOS;
	else if (strcmp(oplus_ftm_mode, "ftmrf") == 0)
		ftm_mode = MSM_BOOT_MODE__RF;
	else if (strcmp(oplus_ftm_mode, "ftmrecovery") == 0)
		ftm_mode = MSM_BOOT_MODE__RECOVERY;
	else if (strcmp(oplus_ftm_mode, "ftmsilence") == 0)
		ftm_mode = MSM_BOOT_MODE__SILENCE;
	else if (strcmp(oplus_ftm_mode, "ftmsau") == 0)
		ftm_mode = MSM_BOOT_MODE__SAU;
	else if (strcmp(oplus_ftm_mode, "ftmaging") == 0)
		ftm_mode = MSM_BOOT_MODE__AGING;
	else if (strcmp(oplus_ftm_mode, "ftmsafe") == 0)
		ftm_mode = MSM_BOOT_MODE__SAFE;
	else
		ftm_mode = MSM_BOOT_MODE__NORMAL;

	if (ftm_mode == MSM_BOOT_MODE__FACTORY ||
	    ftm_mode == MSM_BOOT_MODE__WLAN ||
	    ftm_mode == MSM_BOOT_MODE__RF) {
		pr_info("oplus_bootmode: FTM mode %d silences console\n",
			ftm_mode);
		console_printk[0] = CONSOLE_LOGLEVEL_SILENT;
	}
}

int oplus_boot_mode_init(void)
{
	int rc;

	strscpy(boot_mode_str, bootmode, sizeof(boot_mode_str));
	strscpy(pwron_event, startup_mode, sizeof(pwron_event));
	strscpy(charger_reboot, charger_present, sizeof(charger_reboot));
	parse_ftm_mode();

	pr_info("oplus_bootmode: mode=%s ftm=%d startup=%s sku=%d\n",
		boot_mode_str, ftm_mode, pwron_event, sku);

	bootmode_proc = proc_create("oplus_bootmode", 0444, NULL,
				    &oplus_bootmode_fops);
	if (!bootmode_proc)
		return -ENOMEM;

	systeminfo_kobj = kobject_create_and_add("systeminfo", NULL);
	if (systeminfo_kobj) {
		rc = sysfs_create_group(systeminfo_kobj,
					&systeminfo_attr_group);
		if (rc) {
			pr_warn("oplus_bootmode: sysfs_create_group failed: %d\n",
				rc);
			kobject_put(systeminfo_kobj);
			systeminfo_kobj = NULL;
		}
	}

	return 0;
}

void oplus_boot_mode_exit(void)
{
	proc_remove(bootmode_proc);
	bootmode_proc = NULL;

	if (systeminfo_kobj) {
		sysfs_remove_group(systeminfo_kobj, &systeminfo_attr_group);
		kobject_put(systeminfo_kobj);
		systeminfo_kobj = NULL;
	}
}
