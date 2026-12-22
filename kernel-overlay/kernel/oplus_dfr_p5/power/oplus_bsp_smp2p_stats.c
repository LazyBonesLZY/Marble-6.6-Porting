// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPlus SMP2P wakeup statistics (/proc/oplus_lpm_smp2p/{oplus_smp2p_stats,
 * oplus_smp2p_stats_switch}) and exported update_smp2p_stats_info().
 */
#define pr_fmt(fmt) "oplus_smp2p_stats: " fmt

#include <linux/module.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/uidgid.h>

#define SMP2P_STAT_ARRAY_SIZE	50

struct smp2p_stat_entry {
	unsigned int local_pid;
	unsigned int remote_pid;
	unsigned int cnt;
	u32 type;
};

static DEFINE_SPINLOCK(smp2p_lock);
static struct smp2p_stat_entry stats_arr[SMP2P_STAT_ARRAY_SIZE];
static unsigned int stats_count;
static bool stats_on = true;
static struct proc_dir_entry *smp2p_dir;

bool update_smp2p_stats_info(unsigned int local_pid, unsigned int remote_pid, u32 type);
bool update_smp2p_stats_info(unsigned int local_pid, unsigned int remote_pid, u32 type)
{
	unsigned long flags;
	unsigned int i;

	spin_lock_irqsave(&smp2p_lock, flags);
	if (!stats_on) {
		spin_unlock_irqrestore(&smp2p_lock, flags);
		return false;
	}
	for (i = 0; i < stats_count; i++) {
		if (stats_arr[i].local_pid == local_pid &&
		    stats_arr[i].remote_pid == remote_pid &&
		    stats_arr[i].type == type) {
			stats_arr[i].cnt++;
			spin_unlock_irqrestore(&smp2p_lock, flags);
			return true;
		}
	}
	if (stats_count >= SMP2P_STAT_ARRAY_SIZE) {
		spin_unlock_irqrestore(&smp2p_lock, flags);
		return false;
	}
	stats_arr[stats_count].local_pid = local_pid;
	stats_arr[stats_count].remote_pid = remote_pid;
	stats_arr[stats_count].type = type;
	stats_arr[stats_count].cnt = 1;
	stats_count++;
	spin_unlock_irqrestore(&smp2p_lock, flags);
	return true;
}
EXPORT_SYMBOL_GPL(update_smp2p_stats_info);

static int stats_show(struct seq_file *m, void *v)
{
	struct smp2p_stat_entry snap[SMP2P_STAT_ARRAY_SIZE];
	unsigned long flags;
	unsigned int count, i;
	bool enabled;

	spin_lock_irqsave(&smp2p_lock, flags);
	enabled = stats_on;
	count = stats_count;
	if (enabled && count)
		memcpy(snap, stats_arr, count * sizeof(snap[0]));
	spin_unlock_irqrestore(&smp2p_lock, flags);

	if (!enabled) {
		seq_puts(m, "<smp2p statistics disabled>\n");
		return 0;
	}
	seq_puts(m, "<smp2p statistics>\n");
	seq_puts(m, "<set 0 to clear history data>\n");
	seq_puts(m, "local_pid  remote_pid  type   cnt\n");
	for (i = 0; i < count; i++) {
		seq_printf(m, "%-10u %-10u  %-5x  %u\n",
			   snap[i].local_pid, snap[i].remote_pid,
			   snap[i].type, snap[i].cnt);
	}
	return 0;
}

static int stats_open(struct inode *inode, struct file *file)
{
	return single_open(file, stats_show, NULL);
}

static ssize_t stats_write(struct file *file, const char __user *buff,
			   size_t len, loff_t *data)
{
	char buf[16];
	unsigned long flags;
	unsigned int val;
	int ret;
	size_t n = min_t(size_t, len, sizeof(buf) - 1);

	if (copy_from_user(buf, buff, n))
		return -EFAULT;
	buf[n] = '\0';
	ret = kstrtouint(strim(buf), 10, &val);
	if (ret)
		return ret;
	if (!val) {
		spin_lock_irqsave(&smp2p_lock, flags);
		memset(stats_arr, 0, sizeof(stats_arr));
		stats_count = 0;
		spin_unlock_irqrestore(&smp2p_lock, flags);
	}
	return len;
}

static const struct proc_ops stats_fops = {
	.proc_open	= stats_open,
	.proc_read	= seq_read,
	.proc_write	= stats_write,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static int switch_show(struct seq_file *m, void *v)
{
	unsigned long flags;
	bool enabled;

	spin_lock_irqsave(&smp2p_lock, flags);
	enabled = stats_on;
	spin_unlock_irqrestore(&smp2p_lock, flags);
	seq_printf(m, "%d\n", enabled ? 1 : 0);
	return 0;
}

static int switch_open(struct inode *inode, struct file *file)
{
	return single_open(file, switch_show, NULL);
}

static ssize_t switch_write(struct file *file, const char __user *buff,
			    size_t len, loff_t *data)
{
	char buf[16];
	unsigned long flags;
	bool val;
	int ret;
	size_t n = min_t(size_t, len, sizeof(buf) - 1);

	if (copy_from_user(buf, buff, n))
		return -EFAULT;
	buf[n] = '\0';
	ret = kstrtobool(strim(buf), &val);
	if (ret)
		return ret;
	spin_lock_irqsave(&smp2p_lock, flags);
	stats_on = val;
	spin_unlock_irqrestore(&smp2p_lock, flags);
	return len;
}

static const struct proc_ops switch_fops = {
	.proc_open	= switch_open,
	.proc_read	= seq_read,
	.proc_write	= switch_write,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static int __init oplus_smp2p_stats_init(void)
{
	struct proc_dir_entry *e;

	smp2p_dir = proc_mkdir("oplus_lpm_smp2p", NULL);
	if (!smp2p_dir)
		return -ENOMEM;

	e = proc_create("oplus_smp2p_stats", 0660, smp2p_dir, &stats_fops);
	if (e)
		proc_set_user(e, GLOBAL_ROOT_UID, KGIDT_INIT(1000));
	e = proc_create("oplus_smp2p_stats_switch", 0660, smp2p_dir, &switch_fops);
	if (e)
		proc_set_user(e, GLOBAL_ROOT_UID, KGIDT_INIT(1000));
	return 0;
}

static void __exit oplus_smp2p_stats_exit(void)
{
	proc_remove(smp2p_dir);
	smp2p_dir = NULL;
}

module_init(oplus_smp2p_stats_init);
module_exit(oplus_smp2p_stats_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("OPlus SMP2P wakeup statistics (Marble 6.6)");
