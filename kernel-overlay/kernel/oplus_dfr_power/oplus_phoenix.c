// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPlus Phoenix boot-stage monitor (/proc/phoenix, /proc/opbootfrom, /proc/bootprof).
 */
#define pr_fmt(fmt) "oplus_phoenix: " fmt

#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/proc_fs.h>
#include <linux/rtc.h>
#include <linux/sched/clock.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/timekeeping.h>
#include <linux/uaccess.h>
#include <linux/uidgid.h>

#include "dfr_stability_internal.h"

#define BOOT_STR_SIZE		256
#define BOOT_LOG_NUM		192
#define BOOT_FROM_SIZE		16
#define CMD_STR_MAX_SIZE	256

#define ACTION_SET_BOOTSTAGE	"SET_BOOTSTAGE"
#define ACTION_SET_BOOTERROR	"SET_BOOTERROR"

struct boot_log_entry {
	char *comm_event;
	u64 timestamp;
};

static DEFINE_MUTEX(phx_lock);
static struct boot_log_entry phx_log[BOOT_LOG_NUM];
static int phx_log_count;
static bool phx_enabled = true;
static bool phx_bootprof_on = true;
static char phx_boot_from[BOOT_FROM_SIZE] = "normal";

static int is_ss_init_start;
static int is_sys_boot_done;
static int is_phx_boot_done;
static int is_fs_ready;
static struct phx_baseinfo *phx_curr_info;

static struct proc_dir_entry *p_phoenix;
static struct proc_dir_entry *p_opbootfrom;
static struct proc_dir_entry *p_bootprof;

static void phx_log_append_locked(const char *msg)
{
	char *copy;

	if (!phx_bootprof_on || phx_log_count >= BOOT_LOG_NUM || !msg)
		return;
	copy = kstrdup(msg, GFP_KERNEL);
	if (!copy)
		return;
	phx_log[phx_log_count].timestamp = sched_clock();
	phx_log[phx_log_count].comm_event = copy;
	phx_log_count++;
}

int is_phoenix_enable(void)
{
	return READ_ONCE(phx_enabled);
}
EXPORT_SYMBOL_GPL(is_phoenix_enable);

int phx_get_current_stage_len(void)
{
	int len = 0;

	mutex_lock(&phx_lock);
	if (phx_curr_info)
		len = strlen(phx_curr_info->stage);
	mutex_unlock(&phx_lock);
	return len;
}
EXPORT_SYMBOL_GPL(phx_get_current_stage_len);

void phx_get_base_info(struct phx_baseinfo **baseinfo)
{
	if (baseinfo)
		*baseinfo = phx_curr_info;
}
EXPORT_SYMBOL_GPL(phx_get_base_info);

int phx_is_system_server_init_start(void)
{
	return READ_ONCE(is_ss_init_start);
}
EXPORT_SYMBOL_GPL(phx_is_system_server_init_start);

int phx_is_system_boot_completed(void)
{
	return READ_ONCE(is_sys_boot_done);
}
EXPORT_SYMBOL_GPL(phx_is_system_boot_completed);

int phx_is_phoenix_boot_completed(void)
{
	return READ_ONCE(is_phx_boot_done);
}
EXPORT_SYMBOL_GPL(phx_is_phoenix_boot_completed);

int phx_is_filesystem_ready(void)
{
	return READ_ONCE(is_fs_ready);
}
EXPORT_SYMBOL_GPL(phx_is_filesystem_ready);

void phx_set_boot_stage(const char *stage)
{
	char line[CMD_STR_MAX_SIZE];

	if (!stage || !READ_ONCE(phx_enabled))
		return;

	mutex_lock(&phx_lock);
	if (!is_phx_boot_done) {
		snprintf(line, sizeof(line), "STAGE_%s", stage);
		phx_log_append_locked(line);
		if (phx_curr_info)
			strscpy(phx_curr_info->stage, stage, sizeof(phx_curr_info->stage));
	}
	if (!strcmp(stage, "ANDROID_SYSTEMSERVER_INIT_START"))
		WRITE_ONCE(is_ss_init_start, 1);
	else if (!strcmp(stage, "ANDROID_BOOT_COMPLETED"))
		WRITE_ONCE(is_sys_boot_done, 1);
	else if (!strcmp(stage, "NATIVE_INIT_POST_FS"))
		WRITE_ONCE(is_fs_ready, 1);
	else if (!strcmp(stage, "PHOENIX_BOOT_COMPLETED"))
		WRITE_ONCE(is_phx_boot_done, 1);
	mutex_unlock(&phx_lock);
}
EXPORT_SYMBOL_GPL(phx_set_boot_stage);

void phx_set_boot_error(const char *err_name)
{
	struct timespec64 ts;
	struct rtc_time tm;
	char line[CMD_STR_MAX_SIZE];

	if (!err_name || !READ_ONCE(phx_enabled))
		return;

	ktime_get_real_ts64(&ts);
	rtc_time64_to_tm(ts.tv_sec, &tm);

	mutex_lock(&phx_lock);
	if (strcmp(err_name, "ERROR_KERNEL_PANIC")) {
		snprintf(line, sizeof(line), "ERROR_%s", err_name);
		phx_log_append_locked(line);
	}
	if (phx_curr_info) {
		strscpy(phx_curr_info->error, err_name, sizeof(phx_curr_info->error));
		snprintf(phx_curr_info->happen_time, sizeof(phx_curr_info->happen_time),
			 "%04d-%02d-%02d %02d:%02d:%02d",
			 tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
			 tm.tm_hour, tm.tm_min, tm.tm_sec);
	}
	mutex_unlock(&phx_lock);
}
EXPORT_SYMBOL_GPL(phx_set_boot_error);

void phx_monit(const char *monitoring_command)
{
	char cmd[CMD_STR_MAX_SIZE];
	char *trimmed, *sep;

	if (!monitoring_command || !READ_ONCE(phx_enabled))
		return;

	strscpy(cmd, monitoring_command, sizeof(cmd));
	trimmed = strim(cmd);
	sep = strchr(trimmed, '@');
	if (!sep)
		return;
	*sep++ = '\0';

	if (!strcmp(trimmed, ACTION_SET_BOOTSTAGE))
		phx_set_boot_stage(sep);
	else if (!strcmp(trimmed, ACTION_SET_BOOTERROR))
		phx_set_boot_error(sep);
}
EXPORT_SYMBOL_GPL(phx_monit);

static int phoenix_show(struct seq_file *m, void *v)
{
	int i;

	mutex_lock(&phx_lock);
	for (i = 0; i < phx_log_count; i++) {
		if (phx_log[i].comm_event)
			seq_printf(m, "%s\n", phx_log[i].comm_event);
	}
	mutex_unlock(&phx_lock);
	return 0;
}

static int phoenix_open(struct inode *inode, struct file *file)
{
	return single_open(file, phoenix_show, NULL);
}

static ssize_t phoenix_write(struct file *filp, const char __user *ubuf,
			     size_t cnt, loff_t *data)
{
	char buf[BOOT_STR_SIZE];
	size_t n = min_t(size_t, cnt, sizeof(buf) - 1);

	if (copy_from_user(buf, ubuf, n))
		return -EFAULT;
	buf[n] = '\0';

	if (n == 1 && (buf[0] == '0' || buf[0] == '1')) {
		mutex_lock(&phx_lock);
		phx_bootprof_on = (buf[0] == '1');
		mutex_unlock(&phx_lock);
		return cnt;
	}
	phx_monit(buf);
	return cnt;
}

static const struct proc_ops phoenix_fops = {
	.proc_open	= phoenix_open,
	.proc_read	= seq_read,
	.proc_write	= phoenix_write,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static int opbootfrom_show(struct seq_file *m, void *v)
{
	mutex_lock(&phx_lock);
	seq_printf(m, "%s\n", phx_boot_from);
	mutex_unlock(&phx_lock);
	return 0;
}

static int opbootfrom_open(struct inode *inode, struct file *file)
{
	return single_open(file, opbootfrom_show, NULL);
}

static ssize_t opbootfrom_write(struct file *filp, const char __user *ubuf,
				size_t cnt, loff_t *data)
{
	char buf[BOOT_FROM_SIZE];
	size_t n = min_t(size_t, cnt, sizeof(buf) - 1);

	if (copy_from_user(buf, ubuf, n))
		return -EFAULT;
	buf[n] = '\0';

	mutex_lock(&phx_lock);
	strscpy(phx_boot_from, strim(buf), sizeof(phx_boot_from));
	mutex_unlock(&phx_lock);
	return cnt;
}

static const struct proc_ops opbootfrom_fops = {
	.proc_open	= opbootfrom_open,
	.proc_read	= seq_read,
	.proc_write	= opbootfrom_write,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static int bootprof_show(struct seq_file *m, void *v)
{
	int i;

	mutex_lock(&phx_lock);
	for (i = 0; i < phx_log_count; i++) {
		u32 rem_ns = 0;
		u64 sec = div_u64_rem(phx_log[i].timestamp, NSEC_PER_SEC, &rem_ns);

		if (phx_log[i].comm_event)
			seq_printf(m, "%10llu.%06u : %s\n",
				   sec, rem_ns / (u32)NSEC_PER_USEC,
				   phx_log[i].comm_event);
	}
	mutex_unlock(&phx_lock);
	return 0;
}

static int bootprof_open(struct inode *inode, struct file *file)
{
	return single_open(file, bootprof_show, NULL);
}

static ssize_t bootprof_write(struct file *filp, const char __user *ubuf,
			      size_t cnt, loff_t *data)
{
	char buf[BOOT_STR_SIZE];
	size_t n = min_t(size_t, cnt, sizeof(buf) - 1);

	if (copy_from_user(buf, ubuf, n))
		return -EFAULT;
	buf[n] = '\0';
	mutex_lock(&phx_lock);
	phx_log_append_locked(strim(buf));
	mutex_unlock(&phx_lock);
	return cnt;
}

static const struct proc_ops bootprof_fops = {
	.proc_open	= bootprof_open,
	.proc_read	= seq_read,
	.proc_write	= bootprof_write,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

int dfr_phoenix_init(void)
{
	phx_curr_info = kzalloc(sizeof(*phx_curr_info), GFP_KERNEL);
	if (!phx_curr_info)
		return -ENOMEM;

	p_phoenix = proc_create("phoenix", 0660, NULL, &phoenix_fops);
	p_opbootfrom = proc_create("opbootfrom", 0660, NULL, &opbootfrom_fops);
	p_bootprof = proc_create("bootprof", 0660, NULL, &bootprof_fops);
	if (p_phoenix)
		proc_set_user(p_phoenix, GLOBAL_ROOT_UID, KGIDT_INIT(1000));
	if (p_opbootfrom)
		proc_set_user(p_opbootfrom, GLOBAL_ROOT_UID, KGIDT_INIT(1000));
	if (p_bootprof)
		proc_set_user(p_bootprof, GLOBAL_ROOT_UID, KGIDT_INIT(1000));
	return 0;
}

void dfr_phoenix_exit(void)
{
	int i;

	proc_remove(p_bootprof);
	proc_remove(p_opbootfrom);
	proc_remove(p_phoenix);
	p_bootprof = NULL;
	p_opbootfrom = NULL;
	p_phoenix = NULL;

	mutex_lock(&phx_lock);
	for (i = 0; i < phx_log_count; i++) {
		kfree(phx_log[i].comm_event);
		phx_log[i].comm_event = NULL;
	}
	phx_log_count = 0;
	kfree(phx_curr_info);
	phx_curr_info = NULL;
	mutex_unlock(&phx_lock);
}
