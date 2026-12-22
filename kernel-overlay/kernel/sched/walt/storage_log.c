// SPDX-License-Identifier: GPL-2.0-only
/*
 * Marble P2 OPlus storage_log:
 * - 1 MiB vmalloc text ring buffer exposed at /proc/storage/buf_log (0660 root:system)
 * - Exported pr_storage() & storage_log() printf-style helpers for UFS/F2FS/block drivers
 * - Fixes donor bugs: stack-local line buffer (no racy globals), vscnprintf clamping,
 *   and per-read snapshot under spinlock (no shared mutable show_len).
 * - Logs block I/O errors and slow completions (>50ms), plus opt-in full sampling.
 */
#include <linux/blk-mq.h>
#include <linux/cred.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/proc_fs.h>
#include <linux/sched/clock.h>
#include <linux/seq_file.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>
#include <trace/events/block.h>

#define STORAGE_LOG_BUF_SIZE	SZ_1M
#define STORAGE_LOG_LINE_MAX	256
#define STORAGE_SLOW_IO_NS	(50ULL * NSEC_PER_MSEC)

static char *sbuf_mem;
static size_t sbuf_head;	/* oldest byte offset */
static size_t sbuf_tail;	/* next write offset */
static size_t sbuf_used;
static DEFINE_SPINLOCK(sbuf_lock);
static bool sample_all;
static struct proc_dir_entry *storage_dir;

static void sbuf_append_locked(const char *data, size_t len)
{
	size_t first;

	if (!sbuf_mem || !len)
		return;
	if (len >= STORAGE_LOG_BUF_SIZE) {
		data += len - STORAGE_LOG_BUF_SIZE;
		len = STORAGE_LOG_BUF_SIZE;
		sbuf_head = 0;
		sbuf_tail = 0;
		sbuf_used = 0;
	}
	if (sbuf_used + len > STORAGE_LOG_BUF_SIZE) {
		size_t drop = sbuf_used + len - STORAGE_LOG_BUF_SIZE;

		sbuf_head = (sbuf_head + drop) % STORAGE_LOG_BUF_SIZE;
		sbuf_used -= drop;
	}
	first = min(len, STORAGE_LOG_BUF_SIZE - sbuf_tail);
	memcpy(sbuf_mem + sbuf_tail, data, first);
	if (len > first)
		memcpy(sbuf_mem, data + first, len - first);
	sbuf_tail = (sbuf_tail + len) % STORAGE_LOG_BUF_SIZE;
	sbuf_used += len;
}

static void vpr_storage(const char *fmt, va_list args)
{
	char line[STORAGE_LOG_LINE_MAX];
	u64 ts = local_clock();
	unsigned long rem_ns = do_div(ts, NSEC_PER_SEC);
	unsigned long flags;
	int pos, n;

	pos = scnprintf(line, sizeof(line) - 1, "[%5llu.%06lu] ",
			(unsigned long long)ts, rem_ns / 1000UL);
	n = vscnprintf(line + pos, sizeof(line) - pos - 1, fmt, args);
	pos += n;
	if (!pos || line[pos - 1] != '\n')
		line[pos++] = '\n';

	spin_lock_irqsave(&sbuf_lock, flags);
	sbuf_append_locked(line, pos);
	spin_unlock_irqrestore(&sbuf_lock, flags);
}

void pr_storage(const char *fmt, ...)
{
	va_list args;

	va_start(args, fmt);
	vpr_storage(fmt, args);
	va_end(args);
}
EXPORT_SYMBOL_GPL(pr_storage);

void storage_log(const char *fmt, ...)
{
	va_list args;

	va_start(args, fmt);
	vpr_storage(fmt, args);
	va_end(args);
}
EXPORT_SYMBOL_GPL(storage_log);

static void record_io(void *unused, struct request *rq, blk_status_t status, unsigned int bytes)
{
	u64 now, lat_ns = 0;

	if (!bytes && status == BLK_STS_OK)
		return;
	if (rq->start_time_ns) {
		now = ktime_get_ns();
		if (now > rq->start_time_ns)
			lat_ns = now - rq->start_time_ns;
	}
	if (status != BLK_STS_OK) {
		pr_storage("io_err op=%u bytes=%u sts=%u lat_us=%llu",
			   req_op(rq), bytes, (unsigned int)status,
			   div_u64(lat_ns, NSEC_PER_USEC));
		return;
	}
	if (lat_ns >= STORAGE_SLOW_IO_NS || READ_ONCE(sample_all)) {
		pr_storage("io op=%u cpu=%u bytes=%u lat_us=%llu",
			   req_op(rq), raw_smp_processor_id(), bytes,
			   div_u64(lat_ns, NSEC_PER_USEC));
	}
}

struct sbuf_snap {
	char *data;
	size_t len;
};

static int log_open(struct inode *inode, struct file *file)
{
	struct sbuf_snap *snap;
	unsigned long flags;
	size_t used, head, first;

	snap = kzalloc(sizeof(*snap), GFP_KERNEL);
	if (!snap)
		return -ENOMEM;

	spin_lock_irqsave(&sbuf_lock, flags);
	used = sbuf_used;
	head = sbuf_head;
	spin_unlock_irqrestore(&sbuf_lock, flags);

	if (used) {
		snap->data = vmalloc(used);
		if (!snap->data) {
			kfree(snap);
			return -ENOMEM;
		}
		spin_lock_irqsave(&sbuf_lock, flags);
		if (sbuf_mem && sbuf_used) {
			used = min(used, sbuf_used);
			head = sbuf_head;
			first = min(used, STORAGE_LOG_BUF_SIZE - head);
			memcpy(snap->data, sbuf_mem + head, first);
			if (used > first)
				memcpy(snap->data + first, sbuf_mem, used - first);
			snap->len = used;
		}
		spin_unlock_irqrestore(&sbuf_lock, flags);
	}
	file->private_data = snap;
	return 0;
}

static ssize_t log_read(struct file *file, char __user *buf, size_t count, loff_t *pos)
{
	struct sbuf_snap *snap = file->private_data;

	if (!snap || !snap->data || !snap->len)
		return 0;
	return simple_read_from_buffer(buf, count, pos, snap->data, snap->len);
}

static int log_release(struct inode *inode, struct file *file)
{
	struct sbuf_snap *snap = file->private_data;

	if (snap) {
		vfree(snap->data);
		kfree(snap);
		file->private_data = NULL;
	}
	return 0;
}

static ssize_t log_write(struct file *file, const char __user *buf, size_t n, loff_t *pos)
{
	char text[64];
	char *s;
	unsigned long flags;
	bool on = false;

	if (!uid_eq(current_uid(), GLOBAL_ROOT_UID) && !uid_eq(current_uid(), KUIDT_INIT(1000)))
		return -EPERM;
	if (!n || n >= sizeof(text))
		return -EINVAL;
	if (copy_from_user(text, buf, n))
		return -EFAULT;
	if (memchr(text, '\0', n))
		return -EINVAL;
	text[n] = '\0';
	s = strim(text);

	if (strcmp(s, "clear") == 0 || strcmp(s, "clear storage log") == 0) {
		spin_lock_irqsave(&sbuf_lock, flags);
		sbuf_head = 0;
		sbuf_tail = 0;
		sbuf_used = 0;
		spin_unlock_irqrestore(&sbuf_lock, flags);
		return n;
	}
	if (!kstrtobool(s, &on)) {
		WRITE_ONCE(sample_all, on);
		return n;
	}
	/* Also allow writing diagnostic lines directly into the ring buffer. */
	pr_storage("%s", s);
	return n;
}

static const struct proc_ops log_ops = {
	.proc_open = log_open,
	.proc_read = log_read,
	.proc_write = log_write,
	.proc_lseek = default_llseek,
	.proc_release = log_release,
};

static int __init storage_init(void)
{
	struct proc_dir_entry *node;
	int ret;

	sbuf_mem = vmalloc(STORAGE_LOG_BUF_SIZE);
	if (!sbuf_mem)
		return -ENOMEM;

	storage_dir = proc_mkdir("storage", NULL);
	if (!storage_dir) {
		ret = -ENOMEM;
		goto err_mem;
	}
	node = proc_create("buf_log", 0660, storage_dir, &log_ops);
	if (!node) {
		ret = -ENOMEM;
		goto err_dir;
	}
	proc_set_user(node, GLOBAL_ROOT_UID, KGIDT_INIT(1000));

	ret = register_trace_block_rq_complete(record_io, NULL);
	if (ret)
		goto err_dir;

	pr_storage("storage_log initialized (ring=%u KiB)", STORAGE_LOG_BUF_SIZE >> 10);
	return 0;

err_dir:
	proc_remove(storage_dir);
err_mem:
	vfree(sbuf_mem);
	sbuf_mem = NULL;
	return ret;
}

static void __exit storage_exit(void)
{
	unsigned long flags;
	char *buf;

	unregister_trace_block_rq_complete(record_io, NULL);
	tracepoint_synchronize_unregister();
	proc_remove(storage_dir);
	spin_lock_irqsave(&sbuf_lock, flags);
	buf = sbuf_mem;
	sbuf_mem = NULL;
	sbuf_head = 0;
	sbuf_tail = 0;
	sbuf_used = 0;
	spin_unlock_irqrestore(&sbuf_lock, flags);
	vfree(buf);
}

module_init(storage_init);
module_exit(storage_exit);
MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("OPlus storage ring-buffer log and pr_storage exporter");
