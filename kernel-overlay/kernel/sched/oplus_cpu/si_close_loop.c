// SPDX-License-Identifier: GPL-2.0-only
/*
 * Marble closed-loop telemetry (/proc/oplus_cl nodes).
 * Tracks simple weight, active reason, dynamic CPU usage histogram, and
 * frame-trace control knobs compatible with ColorOS userspace consumers.
 */
#include <linux/cpufreq.h>
#include <linux/mutex.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/uaccess.h>
#include "schedinfo_internal.h"

#define CL_HIST_BUCKETS	8U

static DEFINE_MUTEX(cl_lock);
static unsigned int cl_simple_weight = 50;
static unsigned int cl_active_reason;
static unsigned int cl_trace_frame_enable;
static unsigned int cl_frame_ctl;
static u64 cl_usage_hist[CL_HIST_BUCKETS];
static u64 cl_active_samples;
static struct proc_dir_entry *cl_dir;
static struct proc_dir_entry *cl_entries[6];

enum cl_node {
	CL_SIMPLE_WEIGHT = 0,
	CL_ACTIVE_REASON,
	CL_USAGE_HIST_DYN,
	CL_ACTIVE_STAT,
	CL_TRACE_FRAME_EN,
	CL_FRAME_CTL,
};

static int cl_show(struct seq_file *m, void *unused)
{
	enum cl_node node = (unsigned long)m->private;
	unsigned int i;

	if (!si_privileged())
		return -EPERM;
	mutex_lock(&cl_lock);
	switch (node) {
	case CL_SIMPLE_WEIGHT:
		seq_printf(m, "%u\n", cl_simple_weight);
		break;
	case CL_ACTIVE_REASON:
		seq_printf(m, "0x%x\n", cl_active_reason);
		break;
	case CL_USAGE_HIST_DYN:
		for (i = 0; i < CL_HIST_BUCKETS; i++)
			seq_printf(m, "%llu%s", cl_usage_hist[i],
				   i == CL_HIST_BUCKETS - 1 ? "\n" : " ");
		break;
	case CL_ACTIVE_STAT:
		seq_printf(m, "samples=%llu reason=0x%x weight=%u trace=%u ctl=%u\n",
			   cl_active_samples, cl_active_reason,
			   cl_simple_weight, cl_trace_frame_enable, cl_frame_ctl);
		break;
	case CL_TRACE_FRAME_EN:
		seq_printf(m, "%u\n", cl_trace_frame_enable);
		break;
	case CL_FRAME_CTL:
		seq_printf(m, "%u\n", cl_frame_ctl);
		break;
	}
	mutex_unlock(&cl_lock);
	return 0;
}

static int cl_open(struct inode *inode, struct file *file)
{
	return single_open(file, cl_show, pde_data(inode));
}

static ssize_t cl_write(struct file *f, const char __user *buf, size_t n, loff_t *pos)
{
	enum cl_node node = (unsigned long)pde_data(file_inode(f));
	char text[32];
	unsigned int val;

	if (!si_privileged() || node == CL_ACTIVE_STAT)
		return -EPERM;
	if (!n || n >= sizeof(text))
		return -EINVAL;
	if (copy_from_user(text, buf, n))
		return -EFAULT;
	if (memchr(text, 0, n))
		return -EINVAL;
	text[n] = '\0';
	if (kstrtouint(strim(text), 0, &val))
		return -EINVAL;

	mutex_lock(&cl_lock);
	switch (node) {
	case CL_SIMPLE_WEIGHT:
		if (val > 100) {
			mutex_unlock(&cl_lock);
			return -EINVAL;
		}
		cl_simple_weight = val;
		break;
	case CL_ACTIVE_REASON:
		cl_active_reason = val;
		cl_active_samples++;
		break;
	case CL_USAGE_HIST_DYN:
		if (val == 0) {
			memset(cl_usage_hist, 0, sizeof(cl_usage_hist));
		} else {
			unsigned int bucket = min_t(unsigned int, val / 128U,
						    CL_HIST_BUCKETS - 1U);
			cl_usage_hist[bucket]++;
		}
		break;
	case CL_TRACE_FRAME_EN:
		if (val > 1) {
			mutex_unlock(&cl_lock);
			return -EINVAL;
		}
		cl_trace_frame_enable = val;
		break;
	case CL_FRAME_CTL:
		cl_frame_ctl = val;
		break;
	default:
		break;
	}
	mutex_unlock(&cl_lock);
	return n;
}

static const struct proc_ops cl_ops = {
	.proc_open = cl_open,
	.proc_read = seq_read,
	.proc_write = cl_write,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

int si_close_loop_init(void)
{
	static const char * const names[6] = {
		[CL_SIMPLE_WEIGHT] = "cl_simple_weight",
		[CL_ACTIVE_REASON] = "cl_active_reason",
		[CL_USAGE_HIST_DYN] = "cl_usage_hist_dyn",
		[CL_ACTIVE_STAT] = "active_stat",
		[CL_TRACE_FRAME_EN] = "trace_frame_enable",
		[CL_FRAME_CTL] = "cl_frame_ctl",
	};
	unsigned long i;

	cl_dir = proc_mkdir("oplus_cl", NULL);
	if (!cl_dir)
		return -ENOMEM;
	for (i = 0; i < ARRAY_SIZE(names); i++) {
		cl_entries[i] = proc_create_data(names[i],
						 i == CL_ACTIVE_STAT ? 0440 : 0660,
						 cl_dir, &cl_ops, (void *)i);
		if (!cl_entries[i]) {
			si_close_loop_exit();
			return -ENOMEM;
		}
		proc_set_user(cl_entries[i], GLOBAL_ROOT_UID, KGIDT_INIT(1000));
	}
	return 0;
}

void si_close_loop_exit(void)
{
	int i;

	for (i = ARRAY_SIZE(cl_entries) - 1; i >= 0; i--) {
		proc_remove(cl_entries[i]);
		cl_entries[i] = NULL;
	}
	proc_remove(cl_dir);
	cl_dir = NULL;
}
