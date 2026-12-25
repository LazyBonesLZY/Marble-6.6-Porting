/** Copyright (C), 2019-2025, OPLUS Mobile Comm Corp., Ltd.
* Description: File Read Record
* Author: yuanshuai
* Create: 2025-11-15
* Notes: FRR base framework
*/
#ifndef CONFIG_OPLUS_MM_FRR_KUNIT
#define pr_fmt(fmt) "[FRR] " fmt
#endif
#include <linux/cred.h>
#include <linux/module.h>
#include <linux/jump_label.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/spinlock.h>
#include <linux/vmalloc.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/mm.h>
#include <linux/overflow.h>
#include <asm/unaligned.h>
#include <linux/sort.h>
#include <linux/types.h>
#include <linux/device.h>
#include <linux/uaccess.h>
#include <linux/version.h>
// #ifdef CONFIG_OPLUS_FEATURE_MM_OSVELTE
#include <linux/marble_mm_osvelte.h>
#define CONFIG_OPLUS_MM_FRR_DEBUG 1
static bool frr_enable = true;
module_param_named(enable, frr_enable, bool, 0644);
// #endif

#include <trace/hooks/fs.h>
#include <trace/hooks/mm.h>

#define FILEPATH_STR_MAX (256)
#define FRR_PROC_CMD_BUF_MAX (128)
#define IO_INFO_RANGE_STR_MAX (64)
#define IO_INFO_FORMAT_MAGIC (0x4D414749434E554D) // MAGICNUM
#define IO_INFO_RECORD_MAX (96 * 1024)
#define IO_MONITOR_FORMAT_BUF_MAX (2 * 1024 * 1024)

typedef enum {
	IO_MONITOR_STATUS_INIT,
	IO_MONITOR_STATUS_START,
	IO_MONITOR_STATUS_STOP,
	IO_MONITOR_STATUS_FINISH,
	IO_MONITOR_STATUS_FINISHED,
	IO_MONITOR_STATUS_RESET,
	IO_MONITOR_STATUS_UNKNOWN,
} io_monitor_status;

typedef enum {
	IO_MONITOR_TYPE_READ,
	IO_MONITOR_TYPE_WRITE,
	IO_MONITOR_TYPE_UNKNOWN,
} io_monitor_type;

typedef struct {
	struct file *file;
	struct inode *inode;
	pgoff_t offset;
	pgoff_t size;
	bool valid;
#ifdef CONFIG_OPLUS_MM_FRR_DEBUG
	/*
	 * when compact, io_info size maybe changed,
	 * so we need to record the original size.
	 */
	pgoff_t orgin_size;
#endif
} io_info;

typedef struct {
	io_info *r_buf;
	unsigned int cur;
	unsigned int max;
	bool should_fput;
} io_info_buffer;

typedef enum {
	IO_MONITOR_STATISTICS_LOST, // io_info lost
	IO_MONITOR_STATISTICS_RESULT_LOST, // io_info to result buffer lost
	IO_MONITOR_STATISTICS_MAX,
} io_monitor_statistics;

typedef struct {
	io_info_buffer *buf;
	spinlock_t m_lock;
	io_monitor_type type;
	io_monitor_status status;
	int tgid;
	char *format_buf;
	unsigned int format_buf_size;
	unsigned int format_buf_cur;
#ifdef CONFIG_OPLUS_MM_FRR_DEBUG
	char *debug_buf;
	unsigned int debug_buf_size;
	unsigned int debug_buf_cur;
	unsigned int statistics[IO_MONITOR_STATISTICS_MAX];
	unsigned int format_time_ns;
	unsigned int debug_time_ns;
#endif
} io_monitor;

static io_monitor *g_read_monitor = NULL;

/* io info functions */
#ifdef CONFIG_OPLUS_MM_FRR_DEBUG
#ifdef CONFIG_OPLUS_MM_FRR_DEBUG_LOCAL
static void io_info_show(io_info *info)
{
	if (!info)
		return;

	pr_info("inode %p, offset %lu, size %lu, orign size %lu, valid %s\n",
		info->inode, info->offset, info->size, info->orgin_size,
		info->valid ? "true" : "false");
}
#endif
#endif

static int _io_info_compare_by_inode(const void *a, const void *b)
{
	io_info *a_info = (io_info *)a;
	io_info *b_info = (io_info *)b;

	if ((uintptr_t)a_info->inode > (uintptr_t)b_info->inode) {
		return 1;
	} else if ((uintptr_t)a_info->inode < (uintptr_t)b_info->inode) {
		return -1;
	} else {
		if (a_info->offset > b_info->offset)
			return 1;
		else if (a_info->offset < b_info->offset)
			return -1;
		else
			return 0;
	}
}

static void _io_info_swap(void *a, void *b, int size)
{
	io_info tmp;
	io_info *info_a = (io_info *)a;
	io_info *info_b = (io_info *)b;

	memcpy(&tmp, info_a, sizeof(io_info));
	memcpy(info_a, info_b, sizeof(io_info));
	memcpy(info_b, &tmp, sizeof(io_info));
}

/* io info buffer functions */
#ifdef CONFIG_OPLUS_MM_FRR_DEBUG
#ifdef CONFIG_OPLUS_MM_FRR_DEBUG_LOCAL
static void io_info_buffer_show(io_info_buffer *buffer)
{
	int i = 0;

	if (!buffer)
		return;

	for (i = 0; i < buffer->cur; i++) {
		io_info_show(&buffer->r_buf[i]);
	}
}
#endif
#endif

static void io_info_buffer_compact(io_info_buffer *buf)
{
	int i = 0;
	io_info *pre = NULL;

	if (!buf || !buf->r_buf || buf->cur == 0)
		return;

	sort(buf->r_buf, buf->cur, sizeof(io_info),
		&_io_info_compare_by_inode, &_io_info_swap);

	pre = &buf->r_buf[0];
	for (i = 1; i < buf->cur; i++) {
		if (buf->r_buf[i].inode == pre->inode) {
			u64 pre_end, cur_end;

			if (check_add_overflow(pre->offset, pre->size, &pre_end) ||
			    check_add_overflow(buf->r_buf[i].offset, buf->r_buf[i].size, &cur_end)) {
				pre = &buf->r_buf[i];
				continue;
			}
			if (pre_end < buf->r_buf[i].offset) {
				pre = &buf->r_buf[i];
			} else if (pre_end > buf->r_buf[i].offset) {
				if (pre_end < cur_end) {
#ifdef CONFIG_OPLUS_MM_FRR_DEBUG
					if (pre->orgin_size == 0)
						pre->orgin_size = pre->size;
#endif
					pre->size = cur_end - pre->offset;
				}
				buf->r_buf[i].valid = false;
			} else {
#ifdef CONFIG_OPLUS_MM_FRR_DEBUG
				if (pre->orgin_size == 0)
					pre->orgin_size = pre->size;
#endif
				pre->size = cur_end - pre->offset;
				buf->r_buf[i].valid = false;
			}
		} else {
			pre = &buf->r_buf[i];
		}
	}

#ifdef CONFIG_OPLUS_MM_FRR_DEBUG_LOCAL
	io_info_buffer_show(buf);
#endif
}

static inline void set_io_info_buffer_should_fput_flag(io_info_buffer *buf)
{
	buf->should_fput = true;
}

static inline void clear_io_info_buffer_should_fput_flag(io_info_buffer *buf)
{
	buf->should_fput = false;
}

static inline bool get_io_info_buffer_should_fput_flag(io_info_buffer *buf)
{
	return buf->should_fput;
}

static void io_info_buffer_put_file(io_info_buffer *buf)
{
	int i = 0;

	if (!get_io_info_buffer_should_fput_flag(buf))
		return;
	for (i = 0; i < buf->cur; i++) {
		if (buf->r_buf[i].file) {
			fput(buf->r_buf[i].file);
			buf->r_buf[i].file = NULL;
		}
	}
	clear_io_info_buffer_should_fput_flag(buf);
#ifdef CONFIG_OPLUS_MM_FRR_DEBUG
	pr_info("io_info_buffer_put_file done\n");
#endif
}

static inline void io_info_buffer_reset(io_info_buffer *buf)
{
	io_info_buffer_put_file(buf);
	buf->cur = 0;
}

static io_info_buffer *io_info_buffer_alloc(unsigned int max)
{
	io_info_buffer *io_info_buf = NULL;

	io_info_buf = kmalloc(sizeof(io_info_buffer), GFP_KERNEL);
	if (!io_info_buf) {
		pr_err("Failed to kmalloc io_info_buffer \n");
		return NULL;
	}

	io_info_buf->r_buf = vzalloc(max * sizeof(io_info));
	if (!io_info_buf->r_buf) {
		pr_err("Failed to vzalloc r_buf\n");
		kfree(io_info_buf);
		return NULL;
	}

	io_info_buf->max = max;
	io_info_buf->cur = 0;
	clear_io_info_buffer_should_fput_flag(io_info_buf);
	return io_info_buf;
}

static inline void io_info_buffer_free(io_info_buffer *buf)
{
	if (!buf)
		return;
	io_info_buffer_reset(buf);
	if (buf->r_buf)
		vfree(buf->r_buf);
	kfree(buf);
}

static inline bool io_info_buffer_check(io_info_buffer *buffer)
{
	if (buffer->cur == buffer->max)
		return false;

	return true;
}

static bool io_info_buffer_record(io_info_buffer *buffer,
	struct file *file, pgoff_t offset, unsigned long req_size)
{
	io_info *info = NULL;

	if (unlikely(!file) || !io_info_buffer_check(buffer))
		return false;

#ifndef CONFIG_OPLUS_MM_FRR_KUNIT
	get_file(file);
#endif
	info = buffer->r_buf + buffer->cur;
	info->file = file;
#ifndef CONFIG_OPLUS_MM_FRR_KUNIT
	info->inode = file_inode(file);
#else
	info->inode = NULL;
#endif
	info->offset = offset;
	info->size = req_size;
	info->valid = true;
#ifdef CONFIG_OPLUS_MM_FRR_DEBUG
	info->orgin_size = 0;
#endif
	buffer->cur++;
	return true;
}

struct backing_file_cp {
	struct file file;
	struct path user_path;
};

static inline const struct path *get_real_path(struct file *f)
{
	if (f == NULL)
		return NULL;

#if (LINUX_VERSION_CODE < KERNEL_VERSION(6, 12, 0))
	return &f->f_path;
#else
	if (unlikely(f->f_mode & FMODE_BACKING))
		return &(container_of(f, struct backing_file_cp, file)->user_path);
	return &f->f_path;
#endif
}

/* io monitor function */
#ifdef CONFIG_OPLUS_MM_FRR_DEBUG
static void io_monitor_count(io_monitor *monitor, io_monitor_statistics type)
{
	if (monitor && type < IO_MONITOR_STATISTICS_MAX) {
		monitor->statistics[type]++;
	}
}

static bool __write_line_to_debug_buf(io_monitor *monitor, char *str, unsigned int len)
{
	if (len + 1 < monitor->debug_buf_size  - monitor->debug_buf_cur) {
		memcpy(monitor->debug_buf + monitor->debug_buf_cur, str, len);
		monitor->debug_buf_cur += len;
		monitor->debug_buf[monitor->debug_buf_cur] = '\n';
		monitor->debug_buf_cur++;
		return true;
	}
	return false;
}

/* This function call should be protected by monitor->m_lock */
static void io_monitor_fill_debug_buf(io_monitor *monitor)
{
	int i = 0;
	io_info *pre = NULL;
	char f_path_str[FILEPATH_STR_MAX] = {0};
	char *f_path = NULL;
	unsigned int tmp_len = 0;
	char range_str[IO_INFO_RANGE_STR_MAX] = {0};
	const struct path *real_path = NULL;
	io_info_buffer *buf = monitor->buf;
	ktime_t time_delta;
	ktime_t time_start = ktime_get();

	for (i = 0; i < buf->cur; i++) {
RETRY:
		if (buf->r_buf[i].valid) {
			if (pre == NULL) {
				real_path = get_real_path(buf->r_buf[i].file);
				if (real_path == NULL)
					continue;

				f_path = d_path(real_path, f_path_str, FILEPATH_STR_MAX);
				if (IS_ERR(f_path)) {
					pr_err("fail to get path, ignore this record\n");
					continue;
				}
				if (!__write_line_to_debug_buf(monitor, f_path, strlen(f_path)))
					break;
				tmp_len = scnprintf(range_str, IO_INFO_RANGE_STR_MAX, "[%lu,%lu]",
					buf->r_buf[i].offset, buf->r_buf[i].size);
				if (!__write_line_to_debug_buf(monitor, range_str, tmp_len))
					break;
				pre = &buf->r_buf[i];
			} else {
				if (pre->inode == buf->r_buf[i].inode) {
					tmp_len = scnprintf(range_str, IO_INFO_RANGE_STR_MAX, "[%lu,%lu]",
						buf->r_buf[i].offset, buf->r_buf[i].size);
					if (!__write_line_to_debug_buf(monitor, range_str, tmp_len))
						break;
				} else {
					pre = NULL;
					goto RETRY;
				}
			}
		}
	}
	time_delta = ktime_sub(ktime_get(), time_start);
	monitor->debug_time_ns = ktime_to_ns(time_delta);
}
#endif

static bool __write_to_format_buf(io_monitor *monitor, char *str, unsigned int len, u64 value)
{
	if (str == NULL) {
		if (sizeof(u64) + sizeof(u64) < monitor->format_buf_size - monitor->format_buf_cur) {
			put_unaligned(value, (u64 *)(monitor->format_buf + monitor->format_buf_cur));
			monitor->format_buf_cur += sizeof(u64);
			return true;
		}
	} else {
		if (len + sizeof(u64) < monitor->format_buf_size - monitor->format_buf_cur) {
			memcpy(monitor->format_buf + monitor->format_buf_cur, str, len);
			monitor->format_buf_cur += len;
			return true;
		}
	}
	return false;
}

static bool __write_magicnum_to_format_buf(io_monitor *monitor)
{
	if (sizeof(u64) < monitor->format_buf_size - monitor->format_buf_cur) {
		put_unaligned((u64)IO_INFO_FORMAT_MAGIC,
			      (u64 *)(monitor->format_buf + monitor->format_buf_cur));
		monitor->format_buf_cur += sizeof(u64);
		return true;
	}
	return false;
}

static bool __write_range_to_format_buf(io_monitor *monitor, u64 offset, u64 size)
{
	if (sizeof(u64) * 2 + sizeof(u64) < monitor->format_buf_size - monitor->format_buf_cur) {
		put_unaligned(offset, (u64 *)(monitor->format_buf + monitor->format_buf_cur));
		put_unaligned(size, (u64 *)(monitor->format_buf + monitor->format_buf_cur + sizeof(u64)));
		monitor->format_buf_cur += sizeof(u64) * 2;
		return true;
	}
	return false;
}

/*
 * This function call should be protected by monitor->m_lock
 * |-----u64----|--------------------|---u64--|--u64---|--u64---|--u64---|-----|-----u64-----|
 * | f_path len |       f_path       | offset |  size  | offset |  size  | ... |  end_magic  |
 * |-----------------------------------------------------------------------------------------|
 */
static void io_monitor_fill_format_buf(io_monitor *monitor)
{
	int i = 0;
	io_info *pre = NULL;
	char f_path_str[FILEPATH_STR_MAX] = {0};
	char *f_path = NULL;
	u64 tmp_len = 0;
	const struct path *real_path = NULL;
	io_info_buffer *buf = monitor->buf;
#ifdef CONFIG_OPLUS_MM_FRR_DEBUG
	ktime_t time_start = ktime_get();
	ktime_t time_delta;
#endif

	for (i = 0; i < buf->cur; i++) {
RETRY:
		if (buf->r_buf[i].valid) {
			if (pre == NULL) {
				real_path = get_real_path(buf->r_buf[i].file);
				if (real_path == NULL)
					continue;

				f_path = d_path(real_path, f_path_str, FILEPATH_STR_MAX);
				if (IS_ERR(f_path)) {
					pr_err("fail to get path, ignore this record\n");
					continue;
				}
				{
					unsigned int saved_cur = monitor->format_buf_cur;

					tmp_len = strlen(f_path);
					if (!__write_to_format_buf(monitor, NULL, 0, tmp_len) ||
					    !__write_to_format_buf(monitor, f_path, tmp_len, 0) ||
					    !__write_range_to_format_buf(monitor,
						buf->r_buf[i].offset, buf->r_buf[i].size)) {
						monitor->format_buf_cur = saved_cur;
						break;
					}
				}
				pre = &buf->r_buf[i];
			} else {
				if (pre->inode == buf->r_buf[i].inode) {
					if (!__write_range_to_format_buf(monitor, buf->r_buf[i].offset,
						buf->r_buf[i].size))
						break;
				} else {
					pre = NULL;
					__write_magicnum_to_format_buf(monitor);
					goto RETRY;
				}
			}
		}
	}
	__write_magicnum_to_format_buf(monitor);
#ifdef CONFIG_OPLUS_MM_FRR_DEBUG
	time_delta = ktime_sub(ktime_get(), time_start);
	monitor->format_time_ns = ktime_to_ns(time_delta);
#endif
}

static io_monitor *io_monitor_alloc(io_monitor_type type, unsigned int max, unsigned int buf_size)
{
	io_monitor *monitor = kzalloc(sizeof(io_monitor), GFP_KERNEL);

	if (!monitor) {
		pr_err("io_monitor_alloc: failed to allocate memory for io_monitor\n");
		return NULL;
	}

	/* Lazily allocate the 8.5 MiB record/format/debug buffers on first INIT. */
	monitor->format_buf_size = buf_size;
	monitor->format_buf_cur = 0;
#ifdef CONFIG_OPLUS_MM_FRR_DEBUG
	monitor->debug_buf_size = buf_size;
	monitor->debug_buf_cur = 0;
#endif
	monitor->type = type;
	monitor->tgid = -1;
	monitor->status = IO_MONITOR_STATUS_UNKNOWN;
	spin_lock_init(&monitor->m_lock);
	return monitor;
}

static bool io_monitor_ensure_buffers(io_monitor *monitor)
{
	if (!monitor->buf) {
		monitor->buf = io_info_buffer_alloc(IO_INFO_RECORD_MAX);
		if (!monitor->buf)
			return false;
	}
	if (!monitor->format_buf) {
		monitor->format_buf = vzalloc(monitor->format_buf_size);
		if (!monitor->format_buf)
			return false;
	}
#ifdef CONFIG_OPLUS_MM_FRR_DEBUG
	if (!monitor->debug_buf) {
		monitor->debug_buf = vzalloc(monitor->debug_buf_size);
		if (!monitor->debug_buf)
			return false;
	}
#endif
	return true;
}

static void io_monitor_free(io_monitor *monitor)
{
	if (monitor == NULL)
		return;

	io_info_buffer_free(monitor->buf);
	monitor->buf = NULL;
	vfree(monitor->format_buf);
#ifdef CONFIG_OPLUS_MM_FRR_DEBUG
	vfree(monitor->debug_buf);
#endif
	kfree(monitor);
}

static void io_monitor_reset(io_monitor *monitor)
{
	if (monitor->buf)
		io_info_buffer_reset(monitor->buf);

	monitor->format_buf_cur = 0;
	if (monitor->format_buf)
		memset(monitor->format_buf, 0, monitor->format_buf_size);
#ifdef CONFIG_OPLUS_MM_FRR_DEBUG
	monitor->debug_buf_cur = 0;
	monitor->debug_time_ns = 0;
	monitor->format_time_ns = 0;
	if (monitor->debug_buf)
		memset(monitor->debug_buf, 0, monitor->debug_buf_size);
#endif
	monitor->tgid = -1;
	monitor->status = IO_MONITOR_STATUS_INIT;
}

static inline io_monitor *get_io_monitor(io_monitor_type type)
{
	return g_read_monitor;
}

/* This function call should be protected by monitor->m_lock */
static bool io_monitor_record_check(io_monitor *monitor, int target_tgid)
{
	return monitor &&
		   (monitor->tgid == target_tgid) &&
		   (monitor->status == IO_MONITOR_STATUS_START);
}

static DEFINE_STATIC_KEY_FALSE(frr_recording_key);

static void io_monitor_record(struct file *file, pgoff_t offset,
	unsigned long req_size, io_monitor_type type)
{
	int target_tgid = -1;
	io_monitor *monitor;

	if (!static_branch_unlikely(&frr_recording_key))
		return;
	monitor = get_io_monitor(type);

	/* quick check */
	if (file == NULL || monitor == NULL ||
		READ_ONCE(monitor->status) != IO_MONITOR_STATUS_START)
		return;

	target_tgid = (int)task_tgid_nr(current);
	/* quick check */
	if (target_tgid != READ_ONCE(monitor->tgid))
		return;

	spin_lock(&monitor->m_lock);
	if (offset >= ULONG_MAX || req_size >= ULONG_MAX ||
		offset + req_size < offset)
		goto FAIL;

	/* repeat check: status/tgid can race STOP legitimately without flooding printk under m_lock */
	if (!io_monitor_record_check(monitor, target_tgid))
		goto FAIL;

	if (!io_info_buffer_record(monitor->buf, file, offset, req_size)) {
#ifdef CONFIG_OPLUS_MM_FRR_DEBUG
		io_monitor_count(monitor, IO_MONITOR_STATISTICS_LOST);
#endif
	}
FAIL:
	spin_unlock(&monitor->m_lock);
	return;
}

static void io_monitor_finish_handle(io_monitor *monitor)
{
	if (monitor == NULL)
		return;

	io_info_buffer_compact(monitor->buf);
	io_monitor_fill_format_buf(monitor);
#ifdef CONFIG_OPLUS_MM_FRR_DEBUG
	io_monitor_fill_debug_buf(monitor);
#endif
	io_info_buffer_put_file(monitor->buf);
	monitor->status = IO_MONITOR_STATUS_FINISHED;
}

static DEFINE_MUTEX(frr_ctrl_mutex);

static int io_monitor_hook_register(void);
static void io_monitor_hook_unregister(void);
static bool frr_hooks_registered;

static int frr_ensure_hooks_registered_locked(void)
{
	int ret;

	if (frr_hooks_registered)
		return 0;
	ret = io_monitor_hook_register();
	if (!ret)
		frr_hooks_registered = true;
	return ret;
}

static void frr_unregister_hooks_locked(void)
{
	if (!frr_hooks_registered)
		return;
	frr_hooks_registered = false;
	io_monitor_hook_unregister();
	tracepoint_synchronize_unregister();
}

static bool io_monitor_status_set(io_monitor_status status,
	io_monitor_type type, int tgid)
{
	io_monitor *monitor = NULL;
	bool ret = false;
	bool do_reset = false;
	bool do_finish = false;

	if ((status < IO_MONITOR_STATUS_INIT  || status > IO_MONITOR_STATUS_FINISH)
		&& status != IO_MONITOR_STATUS_RESET) {
		pr_err("input monitor status invaild\n");
		return false;
	}

	monitor = get_io_monitor(type);
	if (monitor == NULL)
		return false;

	mutex_lock(&frr_ctrl_mutex);
	if (status == IO_MONITOR_STATUS_INIT && !io_monitor_ensure_buffers(monitor)) {
		mutex_unlock(&frr_ctrl_mutex);
		return false;
	}
	if (!monitor->buf || !monitor->format_buf) {
		if (status == IO_MONITOR_STATUS_RESET) {
			static_branch_disable(&frr_recording_key);
			frr_unregister_hooks_locked();
			spin_lock(&monitor->m_lock);
			monitor->tgid = -1;
			monitor->status = IO_MONITOR_STATUS_INIT;
			spin_unlock(&monitor->m_lock);
			mutex_unlock(&frr_ctrl_mutex);
			return true;
		}
		mutex_unlock(&frr_ctrl_mutex);
		return false;
	}
	spin_lock(&monitor->m_lock);
#ifdef CONFIG_OPLUS_MM_FRR_DEBUG
	pr_info("tgid[%d, %d], monitor status will change, %d->%d, \n",
		monitor->tgid, tgid,
		monitor->status, status);
#endif
	switch (status) {
	case IO_MONITOR_STATUS_INIT:
		if (monitor->status == IO_MONITOR_STATUS_INIT ||
			monitor->status == IO_MONITOR_STATUS_FINISHED ||
			monitor->status == IO_MONITOR_STATUS_STOP ||
			monitor->status == IO_MONITOR_STATUS_UNKNOWN) {
			monitor->status = IO_MONITOR_STATUS_UNKNOWN;
			monitor->tgid = tgid;
			do_reset = true;
			ret = true;
		} else {
			pr_err("monitor can not change to INIT status\n");
		}
		break;
	case IO_MONITOR_STATUS_START:
		if (monitor->status == IO_MONITOR_STATUS_INIT) {
			if (monitor->tgid != tgid) {
				pr_err("monitor can not change to START status, tgid is not equal\n");
				break;
			}
			set_io_info_buffer_should_fput_flag(monitor->buf);
			monitor->status = status;
			ret = true;
		} else {
			pr_err("monitor can not change to START status\n");
		}
		break;
	case IO_MONITOR_STATUS_STOP:
		if (monitor->status == IO_MONITOR_STATUS_START ||
			monitor->status == IO_MONITOR_STATUS_STOP) {
			if (monitor->tgid != tgid) {
				pr_err("monitor can not change to STOP status, tgid is not equal\n");
				break;
			}
			monitor->status = status;
			ret = true;
		} else {
			pr_err("monitor can not change to STOP status\n");
		}
		break;
	case IO_MONITOR_STATUS_FINISH:
		if (monitor->status == IO_MONITOR_STATUS_STOP) {
			if (monitor->tgid != tgid) {
				pr_err("monitor can not change to FINISH status, tgid is not equal\n");
				break;
			}
			monitor->status = status;
			do_finish = true;
			ret = true;
		} else {
			pr_err("monitor can not change to FINISH status\n");
		}
		break;
	case IO_MONITOR_STATUS_RESET:
		pr_info("force monitor %d status switch to INIT\n", monitor->tgid);
		monitor->status = IO_MONITOR_STATUS_UNKNOWN;
		do_reset = true;
		ret = true;
		break;
	default:
		break;
	}
	spin_unlock(&monitor->m_lock);

	/* Run d_path() / fput() outside monitor->m_lock; frr_ctrl_mutex serializes control. */
	if (do_reset) {
		static_branch_disable(&frr_recording_key);
		frr_unregister_hooks_locked();
		io_monitor_reset(monitor);
		if (status == IO_MONITOR_STATUS_INIT) {
			spin_lock(&monitor->m_lock);
			monitor->tgid = tgid;
			monitor->status = IO_MONITOR_STATUS_INIT;
			spin_unlock(&monitor->m_lock);
		}
	} else if (do_finish) {
		static_branch_disable(&frr_recording_key);
		frr_unregister_hooks_locked();
		io_monitor_finish_handle(monitor);
	} else if (ret && status == IO_MONITOR_STATUS_START) {
		if (frr_ensure_hooks_registered_locked()) {
			spin_lock(&monitor->m_lock);
			monitor->status = IO_MONITOR_STATUS_INIT;
			spin_unlock(&monitor->m_lock);
			ret = false;
		} else {
			static_branch_enable(&frr_recording_key);
		}
	} else if (ret && status == IO_MONITOR_STATUS_STOP) {
		static_branch_disable(&frr_recording_key);
		frr_unregister_hooks_locked();
	}
	mutex_unlock(&frr_ctrl_mutex);
	return ret;
}

static void trace_android_vh_filemap_read_hook(void *data, struct file *file, loff_t pos, size_t size)
{
	u64 end_pos;
	pgoff_t index, last_index;

	if (pos < 0 || !size)
		return;
	if (check_add_overflow((u64)pos, (u64)size, &end_pos) ||
	    check_add_overflow(end_pos, (u64)(PAGE_SIZE - 1), &end_pos))
		return;
	index = (pgoff_t)((u64)pos >> PAGE_SHIFT);
	last_index = (pgoff_t)(end_pos >> PAGE_SHIFT);
	if (last_index <= index)
		return;

	io_monitor_record(file, index, last_index - index, IO_MONITOR_TYPE_READ);
}

#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 12, 0)
static void trace_android_vh_filemap_map_pages_hook(void *data, struct file *file,
	pgoff_t orig_start_pgoff, pgoff_t last_pgoff, vm_fault_t ret)
{
	pgoff_t nr;

	if (last_pgoff < orig_start_pgoff ||
	    check_add_overflow(last_pgoff - orig_start_pgoff, (pgoff_t)1, &nr))
		return;
	io_monitor_record(file, orig_start_pgoff, nr, IO_MONITOR_TYPE_READ);
}
#else
static void trace_android_vh_filemap_map_pages_hook(void *data, struct file *file,
	pgoff_t orig_start_pgoff, pgoff_t first_pgoff, pgoff_t last_pgoff, vm_fault_t ret)
{
	pgoff_t nr;

	if (last_pgoff < orig_start_pgoff ||
	    check_add_overflow(last_pgoff - orig_start_pgoff, (pgoff_t)1, &nr))
		return;
	io_monitor_record(file, orig_start_pgoff, nr, IO_MONITOR_TYPE_READ);
}
#endif

static void trace_android_vh_do_read_fault_hook(void *data,
	struct vm_fault *vmf, unsigned long fault_around_bytes)
{
	if (!vmf || !vmf->vma)
		return;

	io_monitor_record(vmf->vma->vm_file, vmf->pgoff, 1, IO_MONITOR_TYPE_READ);
}

static int io_monitor_hook_register(void)
{
	int ret;

	ret = register_trace_android_vh_filemap_read(trace_android_vh_filemap_read_hook, NULL);
	if (ret)
		return ret;
	ret = register_trace_android_vh_filemap_map_pages(trace_android_vh_filemap_map_pages_hook, NULL);
	if (ret) {
		unregister_trace_android_vh_filemap_read(trace_android_vh_filemap_read_hook, NULL);
		tracepoint_synchronize_unregister();
		return ret;
	}
	ret = register_trace_android_vh_do_read_fault(trace_android_vh_do_read_fault_hook, NULL);
	if (ret) {
		unregister_trace_android_vh_filemap_map_pages(trace_android_vh_filemap_map_pages_hook, NULL);
		unregister_trace_android_vh_filemap_read(trace_android_vh_filemap_read_hook, NULL);
		tracepoint_synchronize_unregister();
		return ret;
	}
	return 0;
}

static void io_monitor_hook_unregister(void)
{
	unregister_trace_android_vh_filemap_read(trace_android_vh_filemap_read_hook, NULL);
	unregister_trace_android_vh_filemap_map_pages(trace_android_vh_filemap_map_pages_hook, NULL);
	unregister_trace_android_vh_do_read_fault(trace_android_vh_do_read_fault_hook, NULL);
}

typedef enum {
	FRR_OK = 0,
	FRR_EINVAL_PARA = EINVAL,
	FRR_EINVAL_TASK = EINVAL,
	FRR_EINVAL_USERBUF = EFAULT,
	FRR_ESTATUS = EIO,
	FRR_EMONITOR_NOT_INIT = ENODEV,
} frr_errno_t;

static ssize_t oplus_frr_write(struct file *file, const char __user *buf,
				size_t count, loff_t *off)
{
	char buffer[FRR_PROC_CMD_BUF_MAX] = {0};
	int status = 0;
	int rv;
	struct task_struct *task;
	bool ret;
	pid_t pid = -1;
	pid_t tgid = -1;
	char *tmp_buffer;
	char *tmp_strsep_buffer;

	if (!capable(CAP_SYS_ADMIN) && !uid_eq(current_uid(), KUIDT_INIT(1000)))
		return -EPERM;

	if (count > sizeof(buffer) - 1)
		return -FRR_EINVAL_PARA;

	if (copy_from_user(buffer, buf, count))
		return -FRR_EINVAL_USERBUF;

	tmp_buffer = buffer;
	tmp_strsep_buffer = strsep(&tmp_buffer, " ");
	if (!tmp_strsep_buffer) {
		pr_err("monitor type error, strsep fail\n");
		return -FRR_EINVAL_PARA;
	}
	rv = kstrtoint(tmp_strsep_buffer, 10, &status);
	if (rv < 0) {
		pr_err("monitor type error, kstrtoint fail\n");
		return -FRR_EINVAL_PARA;
	}

	tmp_strsep_buffer = strsep(&tmp_buffer, " ");
	if (!tmp_strsep_buffer) {
		if (status != IO_MONITOR_STATUS_RESET) {
			pr_err("monitor pid error, strsep fail, parse status:%d\n", status);
			return -FRR_EINVAL_PARA;
		}
	} else {
		rv = kstrtoint(tmp_strsep_buffer, 10, &pid);
		if (rv < 0) {
			pr_err("monitor pid error, kstrtoint fail, parse status:%d\n", status);
			return -FRR_EINVAL_PARA;
		}
	}

	if (status != IO_MONITOR_STATUS_RESET) {
		rcu_read_lock();
		task = find_task_by_vpid(pid);
		if (!task) {
			rcu_read_unlock();
			pr_err("monitor task is null by pid %d, status:%d\n", pid, status);
			return -FRR_EINVAL_TASK;
		}

		get_task_struct(task);
		rcu_read_unlock();
		tgid = task_tgid_nr(task);
	} else {
		tgid = pid;
	}
	ret = io_monitor_status_set((io_monitor_status)status,
							  IO_MONITOR_TYPE_READ,
							  tgid);
	if (status != IO_MONITOR_STATUS_RESET)
		put_task_struct(task);

	return ret ? count : -FRR_ESTATUS;
}

ssize_t oplus_frr_read(struct file *file, char __user *buf, size_t count, loff_t *ppos)
{
	io_monitor *monitor = NULL;
	ssize_t len = 0;

	monitor = get_io_monitor(IO_MONITOR_TYPE_READ);
	if (!monitor)
		return -FRR_EMONITOR_NOT_INIT;

	mutex_lock(&frr_ctrl_mutex);
	if (monitor->format_buf == NULL ||
		monitor->status != IO_MONITOR_STATUS_FINISHED) {
		mutex_unlock(&frr_ctrl_mutex);
		pr_err("io monitor failed, status not ready\n");
		return -FRR_EMONITOR_NOT_INIT;
	}

	if (*ppos < 0 || *ppos >= monitor->format_buf_cur) {
		mutex_unlock(&frr_ctrl_mutex);
		if (*ppos < 0) {
			pr_warn("io monitor failed, Invalid offset %lld\n", *ppos);
			return -FRR_EINVAL_PARA;
		}
		return 0;
	}

	len = min_t(ssize_t, count, monitor->format_buf_cur - *ppos);
	if (len <= 0) {
		mutex_unlock(&frr_ctrl_mutex);
		return 0;
	}

	if (!access_ok(buf, len)) {
		mutex_unlock(&frr_ctrl_mutex);
		pr_err("io monitor failed, Invalid user buffer\n");
		return -FRR_EINVAL_USERBUF;
	}

	if (copy_to_user(buf, monitor->format_buf + *ppos, len)) {
		mutex_unlock(&frr_ctrl_mutex);
		pr_err("io monitor failed, copy_to_user error\n");
		return -FRR_EINVAL_USERBUF;
	}

	*ppos += len;
	mutex_unlock(&frr_ctrl_mutex);
	return len;
}

static const struct proc_ops oplus_frr_fops = {
	.proc_read    = oplus_frr_read,
	.proc_write   = oplus_frr_write,
};

#ifdef CONFIG_OPLUS_MM_FRR_DEBUG
static int oplus_frr_debug_show(struct seq_file *m, void *v)
{
	io_monitor *monitor = get_io_monitor(IO_MONITOR_TYPE_READ);
	char *s_pos, *e_pos;
	int line_len;

	if (!monitor)
		return -ENODEV;
	mutex_lock(&frr_ctrl_mutex);
	seq_printf(m, "===============================================\n");
	seq_printf(m, "monitor status: %d, tgid: %d\n", monitor->status, monitor->tgid);
	seq_printf(m, "io_info nr: %u, in_info max: %u\n",
		   monitor->buf ? monitor->buf->cur : 0U,
		   monitor->buf ? monitor->buf->max : IO_INFO_RECORD_MAX);
	seq_printf(m, "io_info lost: %u, io_info format lost: %u\n",
		monitor->statistics[IO_MONITOR_STATISTICS_LOST],
		monitor->statistics[IO_MONITOR_STATISTICS_RESULT_LOST]);
	seq_printf(m, "format buffer handle time: %u ns, debug buffer handle time: %u ns\n",
		monitor->format_time_ns, monitor->debug_time_ns);
	seq_printf(m, "===============================================\n");
	if (monitor->status != IO_MONITOR_STATUS_FINISHED || !monitor->debug_buf) {
		mutex_unlock(&frr_ctrl_mutex);
		return 0;
	}
	s_pos = monitor->debug_buf;
	while ((e_pos = strchr(s_pos, '\n')) != NULL) {
		line_len = e_pos - s_pos;
		seq_printf(m, "%.*s\n", line_len, s_pos);
		s_pos = e_pos + 1;
	}
	seq_printf(m, "===============================================\n");
	mutex_unlock(&frr_ctrl_mutex);
	return 0;
}

static int oplus_frr_debug_open(struct inode *inode, struct file *file)
{
	return single_open(file, oplus_frr_debug_show, NULL);
}

static const struct proc_ops oplus_frr_debug_fops = {
	.proc_open    = oplus_frr_debug_open,
	.proc_read    = seq_read,
	.proc_lseek   = seq_lseek,
	.proc_release = single_release,
};
#endif

static struct proc_dir_entry *frr_entry;
static struct proc_dir_entry *frr_debug_entry;

static bool oplus_frr_proc_create(void)
{
	if (!oplus_mem_proc_dir)
		return false;
	frr_entry = proc_create("oplus_frr", 0660, oplus_mem_proc_dir, &oplus_frr_fops);
	if (!frr_entry)
		return false;
	proc_set_user(frr_entry, GLOBAL_ROOT_UID, KGIDT_INIT(1000));
#ifdef CONFIG_OPLUS_MM_FRR_DEBUG
	frr_debug_entry = proc_create("oplus_frr_debug", 0440, oplus_mem_proc_dir,
				      &oplus_frr_debug_fops);
	if (!frr_debug_entry) {
		proc_remove(frr_entry);
		frr_entry = NULL;
		return false;
	}
	proc_set_user(frr_debug_entry, GLOBAL_ROOT_UID, KGIDT_INIT(1000));
#endif
	return true;
}

static void oplus_frr_proc_remove(void)
{
	proc_remove(frr_debug_entry);
	frr_debug_entry = NULL;
	proc_remove(frr_entry);
	frr_entry = NULL;
}

static bool io_monitor_init(void)
{
	/* file read record */
	g_read_monitor = io_monitor_alloc(IO_MONITOR_TYPE_READ,
		IO_INFO_RECORD_MAX, IO_MONITOR_FORMAT_BUF_MAX);
	if (g_read_monitor == NULL)
		return false;
	return true;
}

static bool frr_inited;

static int __init file_read_record_init(void)
{
	if (!frr_enable)
		return 0;
	if (!io_monitor_init())
		return -ENOMEM;
	if (!oplus_frr_proc_create()) {
		io_monitor_free(g_read_monitor);
		g_read_monitor = NULL;
		return -ENOMEM;
	}
	frr_inited = true;
	pr_info("File Read Record init ok\n");
	return 0;
}

static void __exit file_read_record_exit(void)
{
	if (!frr_inited)
		return;
	frr_inited = false;
	oplus_frr_proc_remove();
	mutex_lock(&frr_ctrl_mutex);
	static_branch_disable(&frr_recording_key);
	frr_unregister_hooks_locked();
	mutex_unlock(&frr_ctrl_mutex);
	io_monitor_free(g_read_monitor);
	g_read_monitor = NULL;
}

#ifndef CONFIG_OPLUS_MM_FRR_KUNIT
module_init(file_read_record_init);
module_exit(file_read_record_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("yuanshuai");
MODULE_DESCRIPTION("File Read Record");
#endif
