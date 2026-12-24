// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPlus UFS debug and latency telemetry ported to Marble Linux 6.6.165.
 * Uses native android_vh_ufs_{send_command,compl_command,update_sdev} hooks.
 * Does not touch /proc/devinfo/ufs* or oplus_bsp_storage_io_metrics.
 */
#include <linux/atomic.h>
#include <linux/blkdev.h>
#include <linux/device.h>
#include <linux/errno.h>
#include <linux/export.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/ktime.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/percpu.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/sysfs.h>
#include <linux/tracepoint.h>
#include <scsi/scsi_cmnd.h>
#include <scsi/scsi_proto.h>
#include <trace/hooks/ufshcd.h>
#include <ufs/ufshcd.h>

#define UFS_SIG_REC_MAX		32
#define UFS_SLOW_REC_MAX	16
#define UFS_SLOW_CMD_NS		(50ULL * NSEC_PER_MSEC)
#define UFS_LAT_BUCKETS		7

enum {
	UFS_SIG_TYPE_INT_ERR = 1,
	UFS_SIG_TYPE_UIC_ERR = 2,
};

struct ufs_signal_rec {
	u64 ts_ns;
	u32 code;
	u32 err_type;
};

struct ufs_slow_rec {
	u64 ts_ns;
	u64 lat_us;
	u32 sectors;
	u8 opcode;
	u8 gear_rx;
	u8 gear_tx;
};

struct ufs_dbg_pcpu {
	u64 send_cnt;
	u64 compl_cnt;
	u64 sdev_cnt;
	u64 scsi_cnt;
	u64 devcmd_cnt;
	u64 total_lat_ns;
	u64 read_cnt;
	u64 read_sectors;
	u64 read_lat_ns;
	u64 write_cnt;
	u64 write_sectors;
	u64 write_lat_ns;
	u64 other_cnt;
	u64 other_sectors;
	u64 other_lat_ns;
	u64 lat_hist[UFS_LAT_BUCKETS];
	u64 int_err_cnt;
	u64 tm_cmd_cnt;
	u64 uic_cmd_cnt;
};

static DEFINE_SPINLOCK(ufs_dbg_lock);
static struct ufs_signal_rec ufs_sig_recs[UFS_SIG_REC_MAX];
static unsigned int ufs_sig_head;
static unsigned int ufs_sig_count;
static struct ufs_slow_rec ufs_slow_recs[UFS_SLOW_REC_MAX];
static unsigned int ufs_slow_head;
static unsigned int ufs_slow_count;
static struct ufs_dbg_pcpu __percpu *ufs_dbg_stats;
static atomic64_t ufs_max_lat_ns = ATOMIC64_INIT(0);
static atomic64_t ufs_pa_err_cnt = ATOMIC64_INIT(0);
static atomic64_t ufs_dl_err_cnt = ATOMIC64_INIT(0);
static atomic64_t ufs_dme_err_cnt = ATOMIC64_INIT(0);
static u64 ufs_start_ns;
static u64 ufs_last_compl_ns;
static struct proc_dir_entry *ufs_sig_dir;
static struct proc_dir_entry *ufs_dbg_dir;
static struct proc_dir_entry *ufs_storage_stat;
static struct proc_dir_entry *ufs_storage_slow;
static struct class *mi_mem_class;
static struct device *mi_mem_dev;
static bool mi_mem_group_created;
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

static u64 ufs_sum_total_lat_ns(void)
{
	u64 total = 0;
	int cpu;

	if (!ufs_dbg_stats)
		return 0;

	for_each_possible_cpu(cpu)
		total += READ_ONCE(per_cpu_ptr(ufs_dbg_stats, cpu)->total_lat_ns);
	return total;
}

u64 ufs_active_time_get(void)
{
	return ufs_sum_total_lat_ns();
}
EXPORT_SYMBOL_GPL(ufs_active_time_get);

u64 ufs_sleep_time_get(void)
{
	u64 elapsed = ktime_get_ns() - READ_ONCE(ufs_start_ns);
	u64 active = ufs_sum_total_lat_ns();

	return elapsed > active ? elapsed - active : 0;
}
EXPORT_SYMBOL_GPL(ufs_sleep_time_get);

static unsigned int ufs_lat_bucket(u64 delta_ns)
{
	u64 ms = div_u64(delta_ns, NSEC_PER_MSEC);

	if (ms < 1)
		return 0;
	if (ms < 5)
		return 1;
	if (ms < 10)
		return 2;
	if (ms < 50)
		return 3;
	if (ms < 100)
		return 4;
	if (ms < 500)
		return 5;
	return 6;
}

static void ufs_record_slow_cmd(struct ufs_hba *hba, struct ufshcd_lrb *lrbp,
				u64 delta_ns)
{
	struct ufs_slow_rec *r;
	unsigned long flags;
	u32 sectors = 0;
	u8 opcode = 0;

	if (lrbp->cmd) {
		struct request *rq = scsi_cmd_to_rq(lrbp->cmd);

		if (rq)
			sectors = blk_rq_sectors(rq);
		opcode = lrbp->cmd->cmnd[0];
	}

	spin_lock_irqsave(&ufs_dbg_lock, flags);
	r = &ufs_slow_recs[ufs_slow_head];
	r->ts_ns = ktime_get_boottime_ns();
	r->lat_us = div_u64(delta_ns, NSEC_PER_USEC);
	r->sectors = sectors;
	r->opcode = opcode;
	r->gear_rx = hba ? (u8)hba->pwr_info.gear_rx : 0;
	r->gear_tx = hba ? (u8)hba->pwr_info.gear_tx : 0;
	ufs_slow_head = (ufs_slow_head + 1) % UFS_SLOW_REC_MAX;
	if (ufs_slow_count < UFS_SLOW_REC_MAX)
		ufs_slow_count++;
	spin_unlock_irqrestore(&ufs_dbg_lock, flags);
}

static void ufs_dbg_send_cb(void *data, struct ufs_hba *hba,
			    struct ufshcd_lrb *lrbp)
{
	this_cpu_inc(ufs_dbg_stats->send_cnt);
}

static void ufs_dbg_compl_cb(void *data, struct ufs_hba *hba,
			     struct ufshcd_lrb *lrbp)
{
	struct ufs_dbg_pcpu *p;
	unsigned long flags;
	ktime_t now;
	u64 delta = 0, prev_max;
	bool is_slow = false;

	local_irq_save(flags);
	p = this_cpu_ptr(ufs_dbg_stats);
	p->compl_cnt++;
	if (!lrbp) {
		local_irq_restore(flags);
		return;
	}
	if (lrbp->cmd)
		p->scsi_cnt++;
	else
		p->devcmd_cnt++;

	now = lrbp->compl_time_stamp > 0 ? lrbp->compl_time_stamp : ktime_get();
	if (lrbp->issue_time_stamp > 0 && ktime_after(now, lrbp->issue_time_stamp)) {
		delta = ktime_to_ns(ktime_sub(now, lrbp->issue_time_stamp));
		p->total_lat_ns += delta;
		p->lat_hist[ufs_lat_bucket(delta)]++;

		if (lrbp->cmd) {
			struct request *rq = scsi_cmd_to_rq(lrbp->cmd);
			u32 sectors = rq ? blk_rq_sectors(rq) : 0;
			u8 op = lrbp->cmd->cmnd[0];

			if (op == READ_10 || op == READ_16 || op == READ_6) {
				p->read_cnt++;
				p->read_sectors += sectors;
				p->read_lat_ns += delta;
			} else if (op == WRITE_10 || op == WRITE_16 || op == WRITE_6) {
				p->write_cnt++;
				p->write_sectors += sectors;
				p->write_lat_ns += delta;
			} else {
				p->other_cnt++;
				p->other_sectors += sectors;
				p->other_lat_ns += delta;
			}
		}

		is_slow = delta >= UFS_SLOW_CMD_NS;
	}
	local_irq_restore(flags);

	if (delta) {
		prev_max = (u64)atomic64_read(&ufs_max_lat_ns);
		while (delta > prev_max &&
		       !atomic64_try_cmpxchg(&ufs_max_lat_ns, (s64 *)&prev_max, (s64)delta))
			;
		if (is_slow)
			ufs_record_slow_cmd(hba, lrbp, delta);
	}
	WRITE_ONCE(ufs_last_compl_ns, ktime_to_ns(now));
}

static void ufs_dbg_update_sdev_cb(void *data, struct scsi_device *sdev)
{
	this_cpu_inc(ufs_dbg_stats->sdev_cnt);
}

static void ufs_dbg_check_int_err_cb(void *data, struct ufs_hba *hba,
				     bool queue_eh_work)
{
	this_cpu_inc(ufs_dbg_stats->int_err_cnt);
	if (!hba)
		return;
	/*
	 * Hook fires before ufshcd copies hba->errors/uic_error into sticky
	 * saved_err/saved_uic_err, so read the live per-interrupt masks.
	 */
	if (hba->errors)
		recordSignalerr(UFS_SIG_TYPE_INT_ERR, (int)hba->errors);
	if (hba->uic_error)
		recordSignalerr(UFS_SIG_TYPE_UIC_ERR, (int)hba->uic_error);
	atomic64_set(&ufs_pa_err_cnt,
		     (s64)READ_ONCE(hba->ufs_stats.event[UFS_EVT_PA_ERR].cnt));
	atomic64_set(&ufs_dl_err_cnt,
		     (s64)READ_ONCE(hba->ufs_stats.event[UFS_EVT_DL_ERR].cnt));
	atomic64_set(&ufs_dme_err_cnt,
		     (s64)READ_ONCE(hba->ufs_stats.event[UFS_EVT_DME_ERR].cnt));
}

static void ufs_dbg_send_tm_cb(void *data, struct ufs_hba *hba, int tag,
			       int str_t)
{
	this_cpu_inc(ufs_dbg_stats->tm_cmd_cnt);
}

static void ufs_dbg_send_uic_cb(void *data, struct ufs_hba *hba,
				const struct uic_command *ucmd, int str_t)
{
	this_cpu_inc(ufs_dbg_stats->uic_cmd_cnt);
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
	u64 send = 0, compl = 0, scsi = 0, devcmd = 0, sdev = 0, total_lat = 0;
	u64 r_cnt = 0, r_sec = 0, r_lat = 0;
	u64 w_cnt = 0, w_sec = 0, w_lat = 0;
	u64 o_cnt = 0, o_sec = 0, o_lat = 0;
	u64 hist[UFS_LAT_BUCKETS] = {};
	u64 int_err = 0, tm_cnt = 0, uic_cnt = 0;
	int cpu, i;

	if (ufs_dbg_stats) {
		for_each_possible_cpu(cpu) {
			struct ufs_dbg_pcpu *p = per_cpu_ptr(ufs_dbg_stats, cpu);

			send += READ_ONCE(p->send_cnt);
			compl += READ_ONCE(p->compl_cnt);
			scsi += READ_ONCE(p->scsi_cnt);
			devcmd += READ_ONCE(p->devcmd_cnt);
			sdev += READ_ONCE(p->sdev_cnt);
			total_lat += READ_ONCE(p->total_lat_ns);
			r_cnt += READ_ONCE(p->read_cnt);
			r_sec += READ_ONCE(p->read_sectors);
			r_lat += READ_ONCE(p->read_lat_ns);
			w_cnt += READ_ONCE(p->write_cnt);
			w_sec += READ_ONCE(p->write_sectors);
			w_lat += READ_ONCE(p->write_lat_ns);
			o_cnt += READ_ONCE(p->other_cnt);
			o_sec += READ_ONCE(p->other_sectors);
			o_lat += READ_ONCE(p->other_lat_ns);
			for (i = 0; i < UFS_LAT_BUCKETS; i++)
				hist[i] += READ_ONCE(p->lat_hist[i]);
			int_err += READ_ONCE(p->int_err_cnt);
			tm_cnt += READ_ONCE(p->tm_cmd_cnt);
			uic_cnt += READ_ONCE(p->uic_cmd_cnt);
		}
	}

	seq_printf(m,
		   "send=%llu compl=%llu scsi=%llu devcmd=%llu sdev_updates=%llu total_lat_ns=%llu max_lat_ns=%lld last_compl_ns=%llu\n",
		   send, compl, scsi, devcmd, sdev, total_lat,
		   atomic64_read(&ufs_max_lat_ns),
		   READ_ONCE(ufs_last_compl_ns));
	seq_printf(m,
		   "read_cnt=%llu read_sectors=%llu read_lat_us=%llu write_cnt=%llu write_sectors=%llu write_lat_us=%llu other_cnt=%llu other_sectors=%llu other_lat_us=%llu\n",
		   r_cnt, r_sec, div_u64(r_lat, NSEC_PER_USEC),
		   w_cnt, w_sec, div_u64(w_lat, NSEC_PER_USEC),
		   o_cnt, o_sec, div_u64(o_lat, NSEC_PER_USEC));
	seq_printf(m,
		   "hist_ms: <1=%llu 1-5=%llu 5-10=%llu 10-50=%llu 50-100=%llu 100-500=%llu >=500=%llu\n",
		   hist[0], hist[1], hist[2], hist[3], hist[4], hist[5], hist[6]);
	seq_printf(m, "int_err=%llu tm_events=%llu uic_events=%llu\n",
		   int_err, tm_cnt, uic_cnt);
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

static int ufs_slow_cmds_show(struct seq_file *m, void *unused)
{
	unsigned long flags;
	unsigned int i, start, idx;

	spin_lock_irqsave(&ufs_dbg_lock, flags);
	seq_printf(m, "threshold_ms=%llu count=%u\n",
		   div_u64(UFS_SLOW_CMD_NS, NSEC_PER_MSEC), ufs_slow_count);
	if (ufs_slow_count) {
		start = ufs_slow_count < UFS_SLOW_REC_MAX ? 0 : ufs_slow_head;
		for (i = 0; i < ufs_slow_count; i++) {
			idx = (start + i) % UFS_SLOW_REC_MAX;
			seq_printf(m,
				   "ts=%llu op=0x%02x lat_us=%llu sectors=%u gear_rx=%u gear_tx=%u\n",
				   ufs_slow_recs[idx].ts_ns,
				   ufs_slow_recs[idx].opcode,
				   ufs_slow_recs[idx].lat_us,
				   ufs_slow_recs[idx].sectors,
				   ufs_slow_recs[idx].gear_rx,
				   ufs_slow_recs[idx].gear_tx);
		}
	}
	spin_unlock_irqrestore(&ufs_dbg_lock, flags);
	return 0;
}

static int ufs_slow_cmds_open(struct inode *inode, struct file *file)
{
	return single_open(file, ufs_slow_cmds_show, NULL);
}

static const struct proc_ops ufs_slow_cmds_ops = {
	.proc_open = ufs_slow_cmds_open,
	.proc_read = seq_read,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

/*
 * Expose Xiaomi's /sys/class/mi_memory/mi_memory_device/ufshcd0/show_hba
 * backed by real 6.6 UFS error counters (matches vendor sepolicy genfscon
 * /devices/virtual/mi_memory/mi_memory_device/ufshcd0 -> sysfs_memory).
 * Prevents stock /vendor/bin/MI_RIC -r from SIGABRT crash-looping every 15s
 * on fgets(NULL) when show_hba is absent.
 */
static ssize_t show_hba_show(struct device *dev,
			     struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf,
			  "pa_err_cnt_total=%lld\n"
			  "dl_err_cnt_total=%lld\n"
			  "dme_err_cnt=%lld\n",
			  atomic64_read(&ufs_pa_err_cnt),
			  atomic64_read(&ufs_dl_err_cnt),
			  atomic64_read(&ufs_dme_err_cnt));
}
static DEVICE_ATTR_RO(show_hba);

static struct attribute *mi_ufshcd0_attrs[] = {
	&dev_attr_show_hba.attr,
	NULL,
};

static const struct attribute_group mi_ufshcd0_group = {
	.name = "ufshcd0",
	.attrs = mi_ufshcd0_attrs,
};

static void mi_memory_sysfs_init(void)
{
	struct class *cls;
	struct device *dev;

	cls = class_create("mi_memory");
	if (IS_ERR(cls))
		return;
	dev = device_create(cls, NULL, MKDEV(0, 0), NULL, "mi_memory_device");
	if (IS_ERR(dev)) {
		class_destroy(cls);
		return;
	}
	if (sysfs_create_group(&dev->kobj, &mi_ufshcd0_group)) {
		device_destroy(cls, MKDEV(0, 0));
		class_destroy(cls);
		return;
	}
	mi_mem_class = cls;
	mi_mem_dev = dev;
	mi_mem_group_created = true;
}

static void mi_memory_sysfs_exit(void)
{
	if (mi_mem_group_created && mi_mem_dev) {
		sysfs_remove_group(&mi_mem_dev->kobj, &mi_ufshcd0_group);
		mi_mem_group_created = false;
	}
	if (mi_mem_class && mi_mem_dev) {
		device_destroy(mi_mem_class, MKDEV(0, 0));
		mi_mem_dev = NULL;
	}
	if (mi_mem_class) {
		class_destroy(mi_mem_class);
		mi_mem_class = NULL;
	}
}

static int __init oplus_ufs_dbg_init(void)
{
	int ret;

	ufs_dbg_stats = alloc_percpu(struct ufs_dbg_pcpu);
	if (!ufs_dbg_stats)
		return -ENOMEM;

	ufs_start_ns = ktime_get_ns();
	ret = register_trace_android_vh_ufs_send_command(ufs_dbg_send_cb, NULL);
	if (ret)
		goto err_pcpu;
	ret = register_trace_android_vh_ufs_compl_command(ufs_dbg_compl_cb,
							  NULL);
	if (ret)
		goto err_send;
	ret = register_trace_android_vh_ufs_update_sdev(ufs_dbg_update_sdev_cb,
							NULL);
	if (ret)
		goto err_compl;
	ret = register_trace_android_vh_ufs_check_int_errors(
		ufs_dbg_check_int_err_cb, NULL);
	if (ret)
		goto err_sdev;
	ret = register_trace_android_vh_ufs_send_tm_command(
		ufs_dbg_send_tm_cb, NULL);
	if (ret)
		goto err_int_err;
	ret = register_trace_android_vh_ufs_send_uic_command(
		ufs_dbg_send_uic_cb, NULL);
	if (ret)
		goto err_tm;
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
	if (!proc_create("stats", 0444, ufs_dbg_dir, &ufs_dbg_stat_ops) ||
	    !proc_create("slow_cmds", 0444, ufs_dbg_dir, &ufs_slow_cmds_ops)) {
		ret = -ENOMEM;
		goto err_dbg;
	}

#if IS_ENABLED(CONFIG_OPLUS_FEATURE_STORAGE_IO_METRICS)
	{
		struct proc_dir_entry *storage_dir = oplus_storage_get_proc_dir();

		if (storage_dir) {
			ufs_storage_stat = proc_create("ufs_dbg_stat", 0444,
						       storage_dir,
						       &ufs_dbg_stat_ops);
			ufs_storage_slow = proc_create("ufs_slow_cmds", 0444,
						       storage_dir,
						       &ufs_slow_cmds_ops);
		}
	}
#endif
	mi_memory_sysfs_init();
	return 0;

err_dbg:
	proc_remove(ufs_dbg_dir);
	ufs_dbg_dir = NULL;
err_sig:
	proc_remove(ufs_sig_dir);
	ufs_sig_dir = NULL;
err_hooks:
	unregister_trace_android_vh_ufs_send_uic_command(ufs_dbg_send_uic_cb,
							 NULL);
err_tm:
	unregister_trace_android_vh_ufs_send_tm_command(ufs_dbg_send_tm_cb,
							NULL);
err_int_err:
	unregister_trace_android_vh_ufs_check_int_errors(
		ufs_dbg_check_int_err_cb, NULL);
err_sdev:
	unregister_trace_android_vh_ufs_update_sdev(ufs_dbg_update_sdev_cb,
						    NULL);
err_compl:
	unregister_trace_android_vh_ufs_compl_command(ufs_dbg_compl_cb, NULL);
err_send:
	unregister_trace_android_vh_ufs_send_command(ufs_dbg_send_cb, NULL);
	tracepoint_synchronize_unregister();
	hooks_registered = false;
err_pcpu:
	free_percpu(ufs_dbg_stats);
	ufs_dbg_stats = NULL;
	return ret;
}
module_init(oplus_ufs_dbg_init);

static void __exit oplus_ufs_dbg_exit(void)
{
	mi_memory_sysfs_exit();
	proc_remove(ufs_storage_slow);
	proc_remove(ufs_storage_stat);
	proc_remove(ufs_dbg_dir);
	proc_remove(ufs_sig_dir);
	ufs_storage_slow = NULL;
	ufs_storage_stat = NULL;
	ufs_dbg_dir = NULL;
	ufs_sig_dir = NULL;
	if (hooks_registered) {
		unregister_trace_android_vh_ufs_send_uic_command(
			ufs_dbg_send_uic_cb, NULL);
		unregister_trace_android_vh_ufs_send_tm_command(
			ufs_dbg_send_tm_cb, NULL);
		unregister_trace_android_vh_ufs_check_int_errors(
			ufs_dbg_check_int_err_cb, NULL);
		unregister_trace_android_vh_ufs_update_sdev(
			ufs_dbg_update_sdev_cb, NULL);
		unregister_trace_android_vh_ufs_compl_command(
			ufs_dbg_compl_cb, NULL);
		unregister_trace_android_vh_ufs_send_command(
			ufs_dbg_send_cb, NULL);
		tracepoint_synchronize_unregister();
		hooks_registered = false;
	}
	free_percpu(ufs_dbg_stats);
	ufs_dbg_stats = NULL;
}
module_exit(oplus_ufs_dbg_exit);

MODULE_DESCRIPTION("OPlus UFS debug and latency telemetry module");
MODULE_LICENSE("GPL");
MODULE_SOFTDEP("pre: oplus_bsp_storage_io_metrics");
