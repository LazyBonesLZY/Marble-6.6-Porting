// SPDX-License-Identifier: GPL-2.0-only
/* Opt-in block completion samples; no paths, task IDs or request changes. */
#include <linux/blk-mq.h>
#include <linux/module.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <trace/events/block.h>

struct completion_sample { u64 ns; u32 bytes; u16 cpu, op; };
static struct completion_sample samples[128];
static DEFINE_RAW_SPINLOCK(sample_lock);
static unsigned int head, used;
static bool recording;
static struct proc_dir_entry *storage;

static void record_io(void *d, struct request *rq, blk_status_t status, unsigned int bytes)
{
	unsigned long flags;
	u64 now;

	if (!READ_ONCE(recording) || status || !bytes)
		return;
	raw_spin_lock_irqsave(&sample_lock, flags);
	now = ktime_get_ns();
	if (recording && (!used || now - samples[(head - 1) % ARRAY_SIZE(samples)].ns >= NSEC_PER_MSEC)) {
		samples[head++ % ARRAY_SIZE(samples)] = (struct completion_sample){
			now, bytes, raw_smp_processor_id(), req_op(rq) };
		used = min_t(unsigned int, used + 1, ARRAY_SIZE(samples));
	}
	raw_spin_unlock_irqrestore(&sample_lock, flags);
}

static int log_show(struct seq_file *m, void *v)
{
	struct completion_sample *copy, *s;
	unsigned long flags;
	unsigned int first, n, i;

	copy = kmalloc(sizeof(samples), GFP_KERNEL);
	if (!copy)
		return -ENOMEM;
	raw_spin_lock_irqsave(&sample_lock, flags);
	memcpy(copy, samples, sizeof(samples));
	n = used;
	first = head - n;
	raw_spin_unlock_irqrestore(&sample_lock, flags);
	for (i = 0; i < n; i++) {
		s = &copy[(first + i) % ARRAY_SIZE(samples)];
		seq_printf(m, "%llu %u %u %u\n", s->ns, s->cpu, s->op, s->bytes);
	}
	kfree(copy);
	return 0;
}

static int log_open(struct inode *inode, struct file *file)
{
	return single_open(file, log_show, NULL);
}

static ssize_t log_write(struct file *file, const char __user *buf, size_t n, loff_t *pos)
{
	char text[12];
	unsigned long flags;
	bool clear, on = false;

	if (!n || n >= sizeof(text))
		return -EINVAL;
	if (copy_from_user(text, buf, n))
		return -EFAULT;
	text[n] = 0;
	clear = sysfs_streq(text, "clear");
	if (memchr(text, 0, n) || (!clear && kstrtobool(text, &on)))
		return -EINVAL;
	raw_spin_lock_irqsave(&sample_lock, flags);
	if (clear)
		used = head = 0;
	else
		WRITE_ONCE(recording, on);
	raw_spin_unlock_irqrestore(&sample_lock, flags);
	return n;
}

static const struct proc_ops log_ops = {
	.proc_read = seq_read, .proc_open = log_open, .proc_write = log_write,
	.proc_lseek = seq_lseek, .proc_release = single_release,
};

static int __init storage_init(void)
{
	struct proc_dir_entry *node;
	int ret = -ENOMEM;

	storage = proc_mkdir("storage", NULL);
	if (!storage)
		return ret;
	node = proc_create("buf_log", 0660, storage, &log_ops);
	if (node) {
		proc_set_user(node, GLOBAL_ROOT_UID, KGIDT_INIT(1000));
		ret = register_trace_block_rq_complete(record_io, NULL);
	}
	if (ret)
		proc_remove(storage);
	return ret;
}

static void __exit storage_exit(void)
{
	proc_remove(storage);
	unregister_trace_block_rq_complete(record_io, NULL);
	tracepoint_synchronize_unregister();
}
module_init(storage_init);
module_exit(storage_exit);
MODULE_LICENSE("GPL");
