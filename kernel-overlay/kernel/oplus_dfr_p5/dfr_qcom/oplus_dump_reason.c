// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPlus dump reason recorder and /proc/minidump_rus interface.
 * Ported for Marble Linux 6.6 with safe SMEM size checks and fallback storage.
 */

#define pr_fmt(fmt) "oplus_dump_reason: " fmt

#include <linux/atomic.h>
#include <linux/capability.h>
#include <linux/err.h>
#include <linux/init.h>
#include <linux/kallsyms.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/notifier.h>
#include <linux/panic_notifier.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/soc/qcom/smem.h>
#include <linux/spinlock.h>
#include <linux/stacktrace.h>
#include <linux/string.h>
#include <linux/uaccess.h>

#include "dump_reason_internal.h"

#define MAX_STACK_DEPTH		13
#define MAX_SYMBOL_LEN		128
#define MAX_PIDBUFFER_LEN	64
#define IGNORE_STACK_DEPTH	2
#define NULL_STACK_SIZE		3

#define ADSP_MAGIC		0x70736461
#define CDSP_MAGIC		0x70736463
#define ADSP_CDSP_MAGIC		0x64736461
#define CLOSE_MAGIC		0x0

static DEFINE_RAW_SPINLOCK(caller_name_lock);
static char caller_function_name[KSYM_SYMBOL_LEN];

static atomic_t dump_reason_saved = ATOMIC_INIT(0);
static struct dump_info *cached_smem_dump_info;
static struct dump_info fallback_dump_info;
static unsigned long dump_stack_entries[MAX_STACK_DEPTH];
static char dump_stack_syms[MAX_STACK_DEPTH][MAX_SYMBOL_LEN];

static DEFINE_MUTEX(minidump_rus_lock);
static char minidump_rus_info[64];
static int minidump_rus_mask;

static struct proc_dir_entry *minidump_rus_entry;

static bool oplus_smem_ready(void)
{
#if IS_ENABLED(CONFIG_QCOM_SMEM)
	return qcom_smem_is_available();
#else
	return false;
#endif
}

static void *oplus_smem_get_checked(unsigned int item, size_t min_size,
				    size_t *out_size)
{
	size_t size = 0;
	void *ptr;

	if (!oplus_smem_ready())
		return NULL;

	ptr = qcom_smem_get(QCOM_SMEM_HOST_ANY, item, &size);
	if (IS_ERR_OR_NULL(ptr))
		return NULL;

	if (size < min_size) {
		pr_warn_once("SMEM item %u size %zu smaller than required %zu\n",
			     item, size, min_size);
		return NULL;
	}

	if (out_size)
		*out_size = size;

	return ptr;
}

static size_t append_bounded(char *dst, size_t dst_size, size_t pos,
			     const char *src)
{
	if (!dst || !src || pos >= dst_size)
		return pos;

	pos += scnprintf(dst + pos, dst_size - pos, "%s", src);
	return pos;
}

static void dump_save_stack_trace(struct dump_info *target)
{
	char pidbuffer[MAX_PIDBUFFER_LEN];
	size_t pos;
	unsigned int nr;
	unsigned int i;

	if (!target)
		return;

	target->dump_reason[DUMP_REASON_SIZE - 1] = '\0';
	pos = strnlen(target->dump_reason, DUMP_REASON_SIZE - 1);

	scnprintf(pidbuffer, sizeof(pidbuffer),
		  "PID: %d, Process Name: %.20s",
		  current->pid, current->comm);
	pos = append_bounded(target->dump_reason, DUMP_REASON_SIZE, pos, "\r\n");
	pos = append_bounded(target->dump_reason, DUMP_REASON_SIZE, pos, pidbuffer);
	pos = append_bounded(target->dump_reason, DUMP_REASON_SIZE, pos, "\r\nCall stack:");

	nr = stack_trace_save(dump_stack_entries, ARRAY_SIZE(dump_stack_entries), 1);
	if (nr == 0) {
		pr_warn("stack_trace_save returned 0 entries\n");
		return;
	}

	for (i = IGNORE_STACK_DEPTH; i < nr && i < MAX_STACK_DEPTH; i++) {
		scnprintf(dump_stack_syms[i], sizeof(dump_stack_syms[i]),
			  "%pS", (void *)dump_stack_entries[i]);
		if (strnlen(dump_stack_syms[i], sizeof(dump_stack_syms[i])) <= NULL_STACK_SIZE)
			continue;
		if (pos + 2 >= DUMP_REASON_SIZE - 1)
			break;
		pos = append_bounded(target->dump_reason, DUMP_REASON_SIZE, pos, "\r\n");
		pos = append_bounded(target->dump_reason, DUMP_REASON_SIZE, pos,
				     dump_stack_syms[i]);
	}
}

static void parse_function_name_to_buf(unsigned long function_address,
				       char *buf, size_t len)
{
	char *plus;

	if (!buf || !len)
		return;
	if (!function_address) {
		buf[0] = '\0';
		return;
	}
	sprint_symbol(buf, function_address);
	buf[len - 1] = '\0';
	plus = strchr(buf, '+');
	if (plus)
		*plus = '\0';
}

char *parse_function_builtin_return_address(unsigned long function_address)
{
	unsigned long flags;

	if (!function_address)
		return NULL;

	raw_spin_lock_irqsave(&caller_name_lock, flags);
	parse_function_name_to_buf(function_address, caller_function_name,
				   sizeof(caller_function_name));
	raw_spin_unlock_irqrestore(&caller_name_lock, flags);

	return caller_function_name;
}
EXPORT_SYMBOL(parse_function_builtin_return_address);

void save_dump_reason_to_smem(char *info, char *function_name)
{
	struct dump_info *dp_info;
	size_t pos;

	/* Prevent recursive/nested panic invocations from overwriting data. */
	if (atomic_cmpxchg(&dump_reason_saved, 0, 1) != 0)
		return;

	dp_info = READ_ONCE(cached_smem_dump_info);
	if (!dp_info) {
		dp_info = &fallback_dump_info;
		pr_debug("SMEM item %u unavailable; recording to in-memory fallback\n",
			 SMEM_DUMP_INFO);
	}

	dp_info->dump_reason[DUMP_REASON_SIZE - 1] = '\0';
	pos = strnlen(dp_info->dump_reason, DUMP_REASON_SIZE - 1);

	if (info && info[0] != '\0')
		pos = append_bounded(dp_info->dump_reason, DUMP_REASON_SIZE, pos, info);

	if (function_name && function_name[0] != '\0') {
		pos = append_bounded(dp_info->dump_reason, DUMP_REASON_SIZE, pos, "\r\n");
		pos = append_bounded(dp_info->dump_reason, DUMP_REASON_SIZE, pos,
				     function_name);
	}

	dump_save_stack_trace(dp_info);
	save_dump_reason_to_device_info(dp_info->dump_reason);
}
EXPORT_SYMBOL(save_dump_reason_to_smem);

static int panic_save_dump_reason(struct notifier_block *this,
				  unsigned long event, void *buf)
{
	unsigned long entries[2] = { 0 };
	char func_name[sizeof(caller_function_name)];
	char *func_ptr = NULL;

	if (stack_trace_save(entries, ARRAY_SIZE(entries), 1) > 0 && entries[0]) {
		parse_function_name_to_buf(entries[0], func_name,
					   sizeof(func_name));
		func_ptr = func_name;
	}

	save_dump_reason_to_smem((char *)buf, func_ptr);
	return NOTIFY_DONE;
}

static struct notifier_block panic_block = {
	.notifier_call = panic_save_dump_reason,
	.priority = INT_MAX - 1,
};

static bool set_minidump_smem(int smem_value)
{
	struct minidump_status *status;

	status = oplus_smem_get_checked(SMEM_MINIDUMP_INFO,
					sizeof(*status), NULL);
	if (!status) {
		pr_debug("SMEM item %u unavailable; cached mask=0x%x\n",
			 SMEM_MINIDUMP_INFO, smem_value);
		return false;
	}

	status->minidump_mask = smem_value;
	return true;
}

static ssize_t minidump_rus_write(struct file *file, const char __user *buf,
				  size_t count, loff_t *off)
{
	char kbuf[64];
	char *trimmed;
	size_t len;
	int write_num;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;

	if (!count)
		return 0;

	len = min(count, sizeof(kbuf) - 1);
	if (copy_from_user(kbuf, buf, len))
		return -EFAULT;
	kbuf[len] = '\0';
	trimmed = strim(kbuf);

	if (!strcmp(trimmed, "adsp"))
		write_num = ADSP_MAGIC;
	else if (!strcmp(trimmed, "cdsp"))
		write_num = CDSP_MAGIC;
	else if (!strcmp(trimmed, "adspcdsp"))
		write_num = ADSP_CDSP_MAGIC;
	else if (!strcmp(trimmed, "close_rus"))
		write_num = CLOSE_MAGIC;
	else
		return -EINVAL;

	mutex_lock(&minidump_rus_lock);
	strscpy(minidump_rus_info, trimmed, sizeof(minidump_rus_info));
	minidump_rus_mask = write_num;
	set_minidump_smem(write_num);
	mutex_unlock(&minidump_rus_lock);

	return count;
}

static ssize_t minidump_rus_read(struct file *file, char __user *buf,
				 size_t count, loff_t *off)
{
	char page[128];
	int len;

	mutex_lock(&minidump_rus_lock);
	len = scnprintf(page, sizeof(page),
			"=== minidump_rus_info: %s (mask=0x%x) ===\n",
			minidump_rus_info, minidump_rus_mask);
	mutex_unlock(&minidump_rus_lock);

	return simple_read_from_buffer(buf, count, off, page, len);
}

static const struct proc_ops minidump_rus_fops = {
	.proc_open = simple_open,
	.proc_read = minidump_rus_read,
	.proc_write = minidump_rus_write,
	.proc_lseek = default_llseek,
};

static int __init oplus_dfr_dump_reason_init(void)
{
	int ret;

	atomic_set(&dump_reason_saved, 0);
	memset(&fallback_dump_info, 0, sizeof(fallback_dump_info));
	WRITE_ONCE(cached_smem_dump_info,
		   oplus_smem_get_checked(SMEM_DUMP_INFO,
					  sizeof(struct dump_info), NULL));

	ret = oplus_dump_device_info_init();
	if (ret) {
		pr_err("dump_device_info init failed: %d\n", ret);
		return ret;
	}

	ret = oplus_ordump_init();
	if (ret) {
		pr_err("ordump init failed: %d\n", ret);
		goto err_device_info;
	}

	minidump_rus_entry = proc_create("minidump_rus", 0644, NULL,
					 &minidump_rus_fops);
	if (!minidump_rus_entry) {
		pr_err("failed to create /proc/minidump_rus\n");
		ret = -ENOMEM;
		goto err_ordump;
	}

	ret = atomic_notifier_chain_register(&panic_notifier_list, &panic_block);
	if (ret) {
		pr_err("failed to register panic notifier: %d\n", ret);
		goto err_proc;
	}

	pr_info("initialized (smem_available=%d)\n", oplus_smem_ready());
	return 0;

err_proc:
	remove_proc_entry("minidump_rus", NULL);
	minidump_rus_entry = NULL;
err_ordump:
	oplus_ordump_exit();
err_device_info:
	oplus_dump_device_info_exit();
	return ret;
}

static void __exit oplus_dfr_dump_reason_exit(void)
{
	atomic_notifier_chain_unregister(&panic_notifier_list, &panic_block);
	WRITE_ONCE(cached_smem_dump_info, NULL);
	if (minidump_rus_entry) {
		remove_proc_entry("minidump_rus", NULL);
		minidump_rus_entry = NULL;
	}
	oplus_ordump_exit();
	oplus_dump_device_info_exit();
}

module_init(oplus_dfr_dump_reason_init);
module_exit(oplus_dfr_dump_reason_exit);

MODULE_SOFTDEP("pre: smem");
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("OPlus DFR dump reason, device info and ordump module");
