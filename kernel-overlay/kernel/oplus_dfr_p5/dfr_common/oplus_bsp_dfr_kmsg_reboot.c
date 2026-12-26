// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPlus in-memory kmsg writeback ring and reboot-speed profiler.
 * Never touches raw partitions (no oplusreserve5), never collides with
 * P4 /proc/bootprof, and never panics by default.
 */
#define pr_fmt(fmt) "oplus_kmsg_reboot: " fmt

#include <linux/kmsg_dump.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/mutex.h>
#include <linux/proc_fs.h>
#include <linux/reboot.h>
#include <linux/sched/clock.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/uidgid.h>
#include <linux/vmalloc.h>

#define KMSG_WB_BUF_SIZE	(64 * 1024)
#define REBOOT_LOG_MAX		128
#define REBOOT_LINE_LEN		128

struct reboot_log_item {
	u64 ts_ns;
	char msg[REBOOT_LINE_LEN];
};

static bool allow_panic;
module_param(allow_panic, bool, 0600);
MODULE_PARM_DESC(allow_panic, "Allow shutdown_force_panic() to panic (default 0)");

static DEFINE_MUTEX(kr_lock);
static DEFINE_RAW_SPINLOCK(kmsg_wb_lock);
static char *kmsg_wb_buf;
static char *kmsg_wb_snap;
static size_t kmsg_wb_len;
static struct reboot_log_item *reboot_log;
static int reboot_log_cnt;
static struct proc_dir_entry *p_kmsg_wb;
static struct proc_dir_entry *p_reboot_speed;
static bool kmsg_dump_registered;
static bool reboot_nb_registered;

void oplus_bootprof_log_boot(const char *str);
void bootprof_log_boot(const char *str);
void shutdown_force_panic(void);

static void append_reboot_log(const char *str)
{
	if (!str || !reboot_log)
		return;

	mutex_lock(&kr_lock);
	if (reboot_log_cnt < REBOOT_LOG_MAX) {
		reboot_log[reboot_log_cnt].ts_ns = sched_clock();
		strscpy(reboot_log[reboot_log_cnt].msg, str, REBOOT_LINE_LEN);
		reboot_log_cnt++;
	}
	mutex_unlock(&kr_lock);
}

void oplus_bootprof_log_boot(const char *str)
{
	append_reboot_log(str);
}
EXPORT_SYMBOL_GPL(oplus_bootprof_log_boot);

void bootprof_log_boot(const char *str)
{
	append_reboot_log(str);
}
EXPORT_SYMBOL_GPL(bootprof_log_boot);

void shutdown_force_panic(void)
{
	if (READ_ONCE(allow_panic))
		panic("oplus shutdown_force_panic requested");
	pr_warn("shutdown_force_panic suppressed (allow_panic=0)\n");
}
EXPORT_SYMBOL_GPL(shutdown_force_panic);

static void kr_kmsg_dump(struct kmsg_dumper *dumper, enum kmsg_dump_reason reason)
{
	struct kmsg_dump_iter iter;
	unsigned long flags;
	char line[256];
	size_t len;

	if (!raw_spin_trylock_irqsave(&kmsg_wb_lock, flags))
		return;
	if (!kmsg_wb_buf) {
		raw_spin_unlock_irqrestore(&kmsg_wb_lock, flags);
		return;
	}

	kmsg_dump_rewind(&iter);
	kmsg_wb_len = 0;
	while (kmsg_dump_get_line(&iter, true, line, sizeof(line) - 1, &len)) {
		if (len >= KMSG_WB_BUF_SIZE - kmsg_wb_len)
			break;
		memcpy(kmsg_wb_buf + kmsg_wb_len, line, len);
		kmsg_wb_len += len;
	}
	kmsg_wb_buf[kmsg_wb_len] = '\0';
	raw_spin_unlock_irqrestore(&kmsg_wb_lock, flags);
}

static struct kmsg_dumper kr_dumper = {
	.dump = kr_kmsg_dump,
};

static int kr_reboot_cb(struct notifier_block *nb, unsigned long action, void *cmd)
{
	char line[REBOOT_LINE_LEN];

	snprintf(line, sizeof(line), "REBOOT action=%lu cmd=%s",
		 action, (const char *)(cmd ? cmd : "none"));
	append_reboot_log(line);
	return NOTIFY_DONE;
}

static struct notifier_block kr_reboot_nb = {
	.notifier_call = kr_reboot_cb,
};

static int kmsg_wb_show(struct seq_file *m, void *v)
{
	unsigned long flags;
	size_t snap_len = 0;

	mutex_lock(&kr_lock);
	raw_spin_lock_irqsave(&kmsg_wb_lock, flags);
	if (kmsg_wb_buf && kmsg_wb_snap && kmsg_wb_len) {
		snap_len = min_t(size_t, kmsg_wb_len, KMSG_WB_BUF_SIZE);
		memcpy(kmsg_wb_snap, kmsg_wb_buf, snap_len);
	}
	raw_spin_unlock_irqrestore(&kmsg_wb_lock, flags);

	if (snap_len)
		seq_write(m, kmsg_wb_snap, snap_len);
	else
		seq_puts(m, "empty\n");
	mutex_unlock(&kr_lock);
	return 0;
}

static int reboot_speed_show(struct seq_file *m, void *v)
{
	int i;

	mutex_lock(&kr_lock);
	for (i = 0; i < reboot_log_cnt; i++) {
		u32 rem_ns = 0;
		u64 sec = div_u64_rem(reboot_log[i].ts_ns, NSEC_PER_SEC, &rem_ns);

		seq_printf(m, "%10llu.%06u : %s\n", sec,
			   rem_ns / (u32)NSEC_PER_USEC, reboot_log[i].msg);
	}
	mutex_unlock(&kr_lock);
	return 0;
}

static int reboot_speed_open(struct inode *inode, struct file *file)
{
	return single_open(file, reboot_speed_show, NULL);
}

static ssize_t reboot_speed_write(struct file *file, const char __user *ubuf,
				  size_t cnt, loff_t *off)
{
	char buf[REBOOT_LINE_LEN];
	size_t n = min_t(size_t, cnt, sizeof(buf) - 1);

	if (copy_from_user(buf, ubuf, n))
		return -EFAULT;
	buf[n] = '\0';
	append_reboot_log(strim(buf));
	return cnt;
}

static const struct proc_ops reboot_speed_fops = {
	.proc_open	= reboot_speed_open,
	.proc_read	= seq_read,
	.proc_write	= reboot_speed_write,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static int __init oplus_kmsg_reboot_init(void)
{
	kmsg_wb_buf = vzalloc(KMSG_WB_BUF_SIZE);
	kmsg_wb_snap = kvmalloc(KMSG_WB_BUF_SIZE, GFP_KERNEL);
	reboot_log = vzalloc(REBOOT_LOG_MAX * sizeof(*reboot_log));
	if (!kmsg_wb_buf || !kmsg_wb_snap || !reboot_log) {
		vfree(reboot_log);
		kvfree(kmsg_wb_snap);
		vfree(kmsg_wb_buf);
		reboot_log = NULL;
		kmsg_wb_snap = NULL;
		kmsg_wb_buf = NULL;
		return -ENOMEM;
	}

	p_kmsg_wb = proc_create_single("oplus_kmsg_wb", 0440, NULL, kmsg_wb_show);
	p_reboot_speed = proc_create("oplus_reboot_speed", 0660, NULL, &reboot_speed_fops);
	if (p_kmsg_wb)
		proc_set_user(p_kmsg_wb, GLOBAL_ROOT_UID, KGIDT_INIT(1000));
	if (p_reboot_speed)
		proc_set_user(p_reboot_speed, GLOBAL_ROOT_UID, KGIDT_INIT(1000));

	if (!kmsg_dump_register(&kr_dumper))
		kmsg_dump_registered = true;
	if (!register_reboot_notifier(&kr_reboot_nb))
		reboot_nb_registered = true;
	return 0;
}

static void __exit oplus_kmsg_reboot_exit(void)
{
	proc_remove(p_reboot_speed);
	proc_remove(p_kmsg_wb);
	p_reboot_speed = NULL;
	p_kmsg_wb = NULL;

	if (reboot_nb_registered) {
		unregister_reboot_notifier(&kr_reboot_nb);
		reboot_nb_registered = false;
	}
	if (kmsg_dump_registered) {
		kmsg_dump_unregister(&kr_dumper);
		kmsg_dump_registered = false;
	}
	{
		unsigned long flags;
		char *old_wb;

		raw_spin_lock_irqsave(&kmsg_wb_lock, flags);
		old_wb = kmsg_wb_buf;
		kmsg_wb_buf = NULL;
		kmsg_wb_len = 0;
		raw_spin_unlock_irqrestore(&kmsg_wb_lock, flags);
		vfree(old_wb);
	}
	kvfree(kmsg_wb_snap);
	kmsg_wb_snap = NULL;
	vfree(reboot_log);
	reboot_log = NULL;
}

module_init(oplus_kmsg_reboot_init);
module_exit(oplus_kmsg_reboot_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("OPlus in-memory kmsg writeback and reboot speed (Marble 6.6)");
