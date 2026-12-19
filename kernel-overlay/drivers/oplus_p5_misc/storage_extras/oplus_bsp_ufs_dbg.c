// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPlus UFS debug and latency telemetry ported to Marble Linux 6.6.165.
 * Uses native android_vh_ufs_{send_command,compl_command,update_sdev} hooks.
 * Does not touch /proc/devinfo/ufs* or oplus_bsp_storage_io_metrics.
 */
#include <linux/atomic.h>
#include <linux/errno.h>
#include <linux/export.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/tracepoint.h>
#include <trace/hooks/ufshcd.h>
#include <ufs/ufshcd.h>

#define UFS_SIG_REC_MAX		32

struct ufs_signal_rec {
	u64 ts_ns;
	u32 code;
	u32 err_type;
};

static DEFINE_SPINLOCK(ufs_dbg_lock);
static struct ufs_signal_rec ufs_sig_recs[UFS_SIG_REC_MAX];
static unsigned int ufs_sig_head;
static unsigned int ufs_sig_count;
static atomic64_t ufs_send_cnt = ATOMIC64_INIT(0);
static atomic64_t ufs_compl_cnt = ATOMIC64_INIT(0);
static atomic64_t ufs_sdev_cnt = ATOMIC64_INIT(0);
static atomic64_t ufs_scsi_cnt = ATOMIC64_INIT(0);
static atomic64_t ufs_devcmd_cnt = ATOMIC64_INIT(0);
static atomic64_t ufs_total_lat_ns = ATOMIC64_INIT(0);
static atomic64_t ufs_max_lat_ns = ATOMIC64_INIT(0);
static u64 ufs_start_ns;
static u64 ufs_last_compl_ns;
static struct proc_dir_entry *ufs_sig_dir;
static struct proc_dir_entry *ufs_dbg_dir;
static struct proc_dir_entry *ufs_storage_stat;
static bool hooks_registered;

#if IS_ENABLED(CONFIG_OPLUS_FEATURE_STORAGE_IO_METRICS)
extern struct proc_dir_entry *oplus_storage_get_proc_dir(void);
#endif

void recordSignalerr(int type, int err_code);
u64 ufs_active_time_get(void);
u64 ufs_sleep_time_get(void);

void recordSignalerr(int type, int err_code)
{
	unsigned long flags;
	struct ufs_signal_rec *r;

	spin_lock_irqsave(&ufs_dbg_lock, flags);
	r = &ufs_sig_recs[ufs_sig_head];
	r->ts_ns = ktime_get_boottime_ns();
	r->err_type = (u32)type;
	r->code = (u32)err_code;
	ufs_sig_head = (ufs_sig_head + 1) % UFS_SIG_REC_MAX;
	if (ufs_sig_count < UFS_SIG_REC_MAX)
		ufs_sig_count++;
	spin_unlock_irqrestore(&ufs_dbg_lock, flags);
}
EXPORT_SYMBOL_GPL(recordSignalerr);

u64 ufs_active_time_get(void)
{
	return atomic64_read(&ufs_total_lat_ns);
}
EXPORT_SYMBOL_GPL(ufs_active_time_get);

u64 ufs_sleep_time_get(void)
{
	u64 elapsed = ktime_get_boottime_ns() - READ_ONCE(ufs_start_ns);
	u64 active = atomic64_read(&ufs_total_lat_ns);

	return elapsed > active ? elapsed - active : 0;
}
EXPORT_SYMBOL_GPL(ufs_sleep_time_get);

static void ufs_dbg_send_cb(void *data, struct ufs_hba *hba,
			    struct ufshcd_lrb *lrbp)
{
	atomic64_inc(&ufs_send_cnt);
}

static void ufs_dbg_compl_cb(void *data, struct ufs_hba *hba,
			     struct ufshcd_lrb *lrbp)
{
	u64 now, delta, prev_max;

	atomic64_inc(&ufs_compl_cnt);
	if (!lrbp)
		return;
	if (lrbp->cmd)
		atomic64_inc(&ufs_scsi_cnt);
	else
		atomic64_inc(&ufs_devcmd_cnt);

	now = ktime_get();
	if (ktime_after(now, lrbp->issue_time_stamp)) {
		delta = ktime_to_ns(ktime_sub(now, lrbp->issue_time_stamp));
		atomic64_add(delta, &ufs_total_lat_ns);
		prev_max = atomic64_read(&ufs_max_lat_ns);
		while (delta > prev_max &&
		       !atomic64_try_cmpxchg(&ufs_max_lat_ns, &prev_max, delta))
			;
	}
	WRITE_ONCE(ufs_last_compl_ns, ktime_get_boottime_ns());
}

static void ufs_dbg_update_sdev_cb(void *data, struct scsi_device *sdev)
{
	atomic64_inc(&ufs_sdev_cnt);
}

static int ufs_sig_record_show(struct seq_file *m, void *unused)
{
	unsigned long flags;
	unsigned int i, start, idx;

	spin_lock_irqsave(&ufs_dbg_lock, flags);
	seq_printf(m, "count=%u\n", ufs_sig_count);
	if (ufs_sig_count) {
		start = ufs_sig_count < UFS_SIG_REC_MAX ? 0 : ufs_sig_head;
		for (i = 0; i < ufs_sig_count; i++) {
			idx = (start + i) % UFS_SIG_REC_MAX;
			seq_printf(m, "ts=%llu type=%u code=0x%x\n",
				   ufs_sig_recs[idx].ts_ns,
				   ufs_sig_recs[idx].err_type,
				   ufs_sig_recs[idx].code);
		}
	}
	spin_unlock_irqrestore(&ufs_dbg_lock, flags);
	return 0;
}

static int ufs_sig_record_open(struct inode *inode, struct file *file)
{
	return single_open(file, ufs_sig_record_show, NULL);
}

static const struct proc_ops ufs_sig_record_ops = {
	.proc_open = ufs_sig_record_open,
	.proc_read = seq_read,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

static int ufs_dbg_stat_show(struct seq_file *m, void *unused)
{
	seq_printf(m,
		   "send=%lld compl=%lld scsi=%lld devcmd=%lld sdev_updates=%lld total_lat_ns=%lld max_lat_ns=%lld last_compl_ns=%llu\n",
		   atomic64_read(&ufs_send_cnt),
		   atomic64_read(&ufs_compl_cnt),
		   atomic64_read(&ufs_scsi_cnt),
		   atomic64_read(&ufs_devcmd_cnt),
		   atomic64_read(&ufs_sdev_cnt),
		   atomic64_read(&ufs_total_lat_ns),
		   atomic64_read(&ufs_max_lat_ns),
		   READ_ONCE(ufs_last_compl_ns));
	return 0;
}

static int ufs_dbg_stat_open(struct inode *inode, struct file *file)
{
	return single_open(file, ufs_dbg_stat_show, NULL);
}

static const struct proc_ops ufs_dbg_stat_ops = {
	.proc_open = ufs_dbg_stat_open,
	.proc_read = seq_read,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

static int __init oplus_ufs_dbg_init(void)
{
	int ret;

	ufs_start_ns = ktime_get_boottime_ns();
	ret = register_trace_android_vh_ufs_send_command(ufs_dbg_send_cb, NULL);
	if (ret)
		return ret;
	ret = register_trace_android_vh_ufs_compl_command(ufs_dbg_compl_cb,
							  NULL);
	if (ret)
		goto err_send;
	ret = register_trace_android_vh_ufs_update_sdev(ufs_dbg_update_sdev_cb,
							NULL);
	if (ret)
		goto err_compl;
	hooks_registered = true;

	ufs_sig_dir = proc_mkdir("ufs_signalShow", NULL);
	if (!ufs_sig_dir) {
		ret = -ENOMEM;
		goto err_hooks;
	}
	if (!proc_create("record", 0444, ufs_sig_dir, &ufs_sig_record_ops) ||
	    !proc_create("record_upload", 0444, ufs_sig_dir,
			 &ufs_sig_record_ops)) {
		ret = -ENOMEM;
		goto err_sig;
	}

	ufs_dbg_dir = proc_mkdir("oplus_ufs_dbg", NULL);
	if (!ufs_dbg_dir) {
		ret = -ENOMEM;
		goto err_sig;
	}
	if (!proc_create("stats", 0444, ufs_dbg_dir, &ufs_dbg_stat_ops)) {
		ret = -ENOMEM;
		goto err_dbg;
	}

#if IS_ENABLED(CONFIG_OPLUS_FEATURE_STORAGE_IO_METRICS)
	{
		struct proc_dir_entry *storage_dir = oplus_storage_get_proc_dir();

		if (storage_dir)
			ufs_storage_stat = proc_create("ufs_dbg_stat", 0444,
						       storage_dir,
						       &ufs_dbg_stat_ops);
	}
#endif
	return 0;

err_dbg:
	proc_remove(ufs_dbg_dir);
	ufs_dbg_dir = NULL;
err_sig:
	proc_remove(ufs_sig_dir);
	ufs_sig_dir = NULL;
err_hooks:
	unregister_trace_android_vh_ufs_update_sdev(ufs_dbg_update_sdev_cb,
						    NULL);
err_compl:
	unregister_trace_android_vh_ufs_compl_command(ufs_dbg_compl_cb, NULL);
err_send:
	unregister_trace_android_vh_ufs_send_command(ufs_dbg_send_cb, NULL);
	tracepoint_synchronize_unregister();
	hooks_registered = false;
	return ret;
}
module_init(oplus_ufs_dbg_init);

static void __exit oplus_ufs_dbg_exit(void)
{
	proc_remove(ufs_storage_stat);
	proc_remove(ufs_dbg_dir);
	proc_remove(ufs_sig_dir);
	ufs_storage_stat = NULL;
	ufs_dbg_dir = NULL;
	ufs_sig_dir = NULL;
	if (hooks_registered) {
		unregister_trace_android_vh_ufs_update_sdev(
			ufs_dbg_update_sdev_cb, NULL);
		unregister_trace_android_vh_ufs_compl_command(
			ufs_dbg_compl_cb, NULL);
		unregister_trace_android_vh_ufs_send_command(
			ufs_dbg_send_cb, NULL);
		tracepoint_synchronize_unregister();
		hooks_registered = false;
	}
}
module_exit(oplus_ufs_dbg_exit);

MODULE_DESCRIPTION("OPlus UFS debug and latency telemetry module");
MODULE_LICENSE("GPL");
MODULE_SOFTDEP("pre: oplus_bsp_storage_io_metrics");
