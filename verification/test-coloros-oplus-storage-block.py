#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Exercise the exact portable sections of the Marble block metrics module.

Usage: python3 oplus-storage-block-count-test.py <prepared-kernel-tree>
Mocked CPU/IRQ, trace registration, and procfs; no mounts or device I/O.
"""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile


MOCK = r"""
#include <assert.h>
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint32_t u32;
typedef unsigned long long u64;
typedef unsigned int blk_status_t;
typedef struct { pthread_mutex_t mutex; bool inited; } raw_spinlock_t;
struct request {
	unsigned int cmd_flags, bytes;
	u64 io_start_time_ns, start_time_ns;
};
struct seq_file { void *private; char output[256]; size_t pos; };
struct proc_dir_entry { const char *name; struct proc_dir_entry *parent; };

#define SZ_4K (4U * 1024)
#define SZ_32K (32U * 1024)
#define SZ_128K (128U * 1024)
#define SZ_512K (512U * 1024)
#define BLK_STS_OK 0
#define REQ_OP_READ 0
#define REQ_OP_WRITE 1
#define REQ_OP_FLUSH 2
#define REQ_OP_DISCARD 3
#define REQ_OP_ZONE_APPEND 13
#define REQ_OP_MASK 255
#define REQ_SYNC (1U << 12)
#define REQ_META (1U << 13)
#define NCPU 8
#define __percpu
static inline void *host_alloc_percpu(size_t sz, size_t align)
{
    size_t a = align < sizeof(void *) ? sizeof(void *) : align;
    size_t total = ((sz * NCPU + a - 1) / a) * a;
    void *p = aligned_alloc(a, total);
    if (p)
        memset(p, 0, total);
    return p;
}
#define alloc_percpu(type) ((type *)host_alloc_percpu(sizeof(type), _Alignof(type)))
#define free_percpu(p) free(p)
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define DEFINE_PER_CPU(type, var) type var[NCPU]
#define for_each_possible_cpu(cpu) for (cpu = 0; cpu < NCPU; cpu++)
#define per_cpu_ptr(var, cpu) (&(_Generic((var), struct oplus_block_cpu (*)[NCPU]: *(var), default: (var)))[cpu])
#define get_cpu_ptr(var) per_cpu_ptr(var, current_cpu)
#define put_cpu_ptr(var) ((void)0)
#define ____cacheline_aligned
#define __init
#define __exit
#define OPLUS_UFS_SLOTS 100
#define OPLUS_UFS_BANDS 8
#define TASK_COMM_LEN 16
typedef int atomic_t;
typedef pthread_mutex_t spinlock_t;
#define ATOMIC_INIT(v) (v)
#define atomic_read(p) (*(p))
#define atomic_set(p, v) (*(p) = (v))
#define DEFINE_SPINLOCK(name) spinlock_t name = PTHREAD_MUTEX_INITIALIZER
#define spin_lock_irqsave(p, f) do { (f) = 1; pthread_mutex_lock((p)); } while (0)
#define spin_unlock_irqrestore(p, f) do { (void)(f); pthread_mutex_unlock((p)); } while (0)
struct mutex { pthread_mutex_t lock; };
#define DEFINE_MUTEX(name) struct mutex name = { PTHREAD_MUTEX_INITIALIZER }
#define mutex_lock(m) pthread_mutex_lock(&(m)->lock)
#define mutex_unlock(m) pthread_mutex_unlock(&(m)->lock)
struct task_struct { char comm[TASK_COMM_LEN]; };
static struct task_struct mock_current = { "mock" };
#define current (&mock_current)
#define in_task() 1
#define task_tgid_nr(t) 1
#define strscpy(d, s, n) (snprintf((d), (n), "%s", (s)))
#define ktime_get_ns() 0ULL
#define register_trace_block_rq_issue(fn, arg) 0
#define unregister_trace_block_rq_issue(fn, arg) ((void)0)
#define copy_from_user(d, s, n) (memcpy((d), (s), (n)), 0)
#define simple_read_from_buffer(b, c, o, f, a) 0
#define scnprintf snprintf
#define strim(s) (s)
#define kstrtouint(s, b, v) ((*(v) = (unsigned int)strtoul((s), NULL, (b))), 0)
#define IS_ENABLED(x) 0
#define READ_ONCE(x) (x)
#define WRITE_ONCE(x, v) ((x) = (v))
#define likely(x) (x)
#define unlikely(x) (x)
#define min(a, b) ((a) < (b) ? (a) : (b))
#define clamp(v, lo, hi) ((v) < (lo) ? (lo) : ((v) > (hi) ? (hi) : (v)))
#define GFP_KERNEL 0
#define kcalloc(n, sz, gfp) calloc((n), (sz))
#define kfree(p) free(p)
typedef unsigned int kuid_t;
typedef unsigned int kgid_t;
#define KUIDT_INIT(v) ((kuid_t)(v))
#define KGIDT_INIT(v) ((kgid_t)(v))
#define GLOBAL_ROOT_UID ((kuid_t)0)
#define current_uid() ((kuid_t)0)
#define uid_eq(a, b) ((a) == (b))
#define kstrtobool(s, out) ((*(out) = (*(s) == '1' || *(s) == 'y' || *(s) == 'Y')), 0)
struct proc_ops { void *proc_open; void *proc_read; void *proc_write; void *proc_lseek; void *proc_release; };
static struct proc_dir_entry *io_mon_dir;
static inline unsigned int oplus_ufs_band(u64 ns) { (void)ns; return 0; }
struct file;
struct inode;
struct seq_file;
struct proc_dir_entry;
static inline int single_open(struct file *f, int (*show)(struct seq_file *, void *), void *d) { (void)f; (void)show; (void)d; return 0; }
static inline int single_release(struct inode *i, struct file *f) { (void)i; (void)f; return 0; }
static inline long seq_read(struct file *f, char *b, size_t c, long long *o) { (void)f; (void)b; (void)c; (void)o; return 0; }
static inline long long seq_lseek(struct file *f, long long o, int w) { (void)f; (void)o; (void)w; return 0; }
static inline void seq_puts(struct seq_file *m, const char *s) { (void)m; (void)s; }
static inline void sort(void *base, size_t num, size_t size, int (*cmp)(const void *, const void *), void (*swap)(void *, void *, int)) { (void)swap; qsort(base, num, size, cmp); }
static inline void proc_set_user(struct proc_dir_entry *e, kuid_t u, kgid_t g) { (void)e; (void)u; (void)g; }
static struct proc_dir_entry mock_iomon_entry;
static inline struct proc_dir_entry *proc_create(const char *n, int m, struct proc_dir_entry *p, const struct proc_ops *ops) { (void)n; (void)m; (void)p; (void)ops; return &mock_iomon_entry; }
static inline struct proc_dir_entry *proc_create_single(const char *n, int m, struct proc_dir_entry *p, int (*show)(struct seq_file *, void *)) { (void)n; (void)m; (void)p; (void)show; return &mock_iomon_entry; }
#define __user
struct file;
struct inode;
typedef long ssize_t;
typedef long long loff_t;

static _Thread_local int current_cpu;
static bool ufs_registered, block_registered, fail_ufs, fail_block;
static unsigned int syncs, fail_at, attempts, created, removed, block_nodes;
static struct proc_dir_entry dirs[4], *storage_dir;
static struct { raw_spinlock_t lock; } slots[OPLUS_UFS_SLOTS];
static const int forever_files[6], window_files[4];

static unsigned int req_op(const struct request *r) { return r->cmd_flags & REQ_OP_MASK; }
static unsigned int blk_rq_bytes(const struct request *r) { return r->bytes; }
static u64 div64_u64(u64 a, u64 b) { return a / b; }

static void raw_spin_lock_init(raw_spinlock_t *lock)
{
	if (lock->inited)
		assert(!pthread_mutex_destroy(&lock->mutex));
	assert(!pthread_mutex_init(&lock->mutex, NULL));
	lock->inited = true;
}
#define raw_spin_lock_irqsave(lock, flags) \
	do { (flags) = 1; assert((lock)->inited); assert(!pthread_mutex_lock(&(lock)->mutex)); } while (0)
#define raw_spin_unlock_irqrestore(lock, flags) \
	do { assert((flags) == 1); assert(!pthread_mutex_unlock(&(lock)->mutex)); } while (0)

static void seq_printf(struct seq_file *seq, const char *fmt, ...)
{
	va_list args;
	va_start(args, fmt);
	int n = vsnprintf(seq->output + seq->pos, sizeof(seq->output) - seq->pos, fmt, args);
	va_end(args);
	assert(n >= 0 && (size_t)n < sizeof(seq->output) - seq->pos);
	seq->pos += n;
}
static void seq_putc(struct seq_file *seq, char c) { seq_printf(seq, "%c", c); }

static bool allocate_proc(void) { return ++attempts != fail_at; }
static struct proc_dir_entry *proc_mkdir(const char *name, struct proc_dir_entry *parent)
{
	if (!allocate_proc())
		return NULL;
	assert(created < ARRAY_SIZE(dirs));
	dirs[created] = (struct proc_dir_entry){ name, parent };
	return &dirs[created++];
}

static void *proc_create_single_data(const char *name, unsigned int mode,
				    struct proc_dir_entry *dir,
				    int (*show)(struct seq_file *, void *), void *data)
{
	const char *names[] = {
		"bio_read_cnt", "bio_read_avg_size", "bio_read_size_dist",
		"bio_read_avg_time", "bio_read_max_time",
		"bio_read_4k_blk_avg_time", "bio_read_4k_blk_max_time", "bio_read_4k_blk_lat_dist",
		"bio_read_4k_drv_avg_time", "bio_read_4k_drv_max_time", "bio_read_4k_drv_lat_dist",
		"bio_read_512k_blk_avg_time", "bio_read_512k_blk_max_time", "bio_read_512k_blk_lat_dist",
		"bio_read_512k_drv_avg_time", "bio_read_512k_drv_max_time", "bio_read_512k_drv_lat_dist",
		"bio_write_cnt", "bio_write_avg_size", "bio_write_size_dist",
		"bio_write_avg_time", "bio_write_max_time",
		"bio_write_4k_blk_avg_time", "bio_write_4k_blk_max_time", "bio_write_4k_blk_lat_dist",
		"bio_write_4k_drv_avg_time", "bio_write_4k_drv_max_time", "bio_write_4k_drv_lat_dist",
		"bio_write_512k_blk_avg_time", "bio_write_512k_blk_max_time", "bio_write_512k_blk_lat_dist",
		"bio_write_512k_drv_avg_time", "bio_write_512k_drv_max_time", "bio_write_512k_drv_lat_dist"
	};
	assert(!strcmp(dir->name, "forever"));
	assert(!strcmp(dir->parent->name, "io_metrics"));
	assert(!strcmp(dir->parent->parent->name, "oplus_storage"));
	assert(mode == 0444 && show && data);
	assert(block_nodes < ARRAY_SIZE(names));
	assert(!strcmp(name, names[block_nodes]));
	if (!allocate_proc())
		return NULL;
	block_nodes++;
	return dir;
}
static void proc_remove(struct proc_dir_entry *dir)
{
	if (dir) {
		assert(dir == &dirs[0] || !strcmp(dir->name, "oplus_io_monitor"));
		if (dir == &dirs[0]) removed++;
	}
}
static int oplus_ufs_add_files(struct proc_dir_entry *d, const int *names, unsigned int n)
{
	assert(d && names && n);
	for (unsigned int i = 0; i < n; i++)
		if (!allocate_proc())
			return -ENOMEM;
	return 0;
}
static void oplus_ufs_complete(void) {}
static int register_trace_android_vh_ufs_compl_command(void (*f)(void), void *data)
{
	assert(f && !data && !ufs_registered && !block_registered);
	if (fail_ufs)
		return -EIO;
	ufs_registered = true;
	return 0;
}
static void unregister_trace_android_vh_ufs_compl_command(void (*f)(void), void *data)
{
	assert(f && !data && ufs_registered && !block_registered);
	ufs_registered = false;
}
static int register_trace_block_rq_complete(void (*f)(void *, struct request *, blk_status_t,
						       unsigned int), void *data)
{
	assert(f && !data && ufs_registered && !block_registered);
	if (fail_block)
		return -EBUSY;
	block_registered = true;
	return 0;
}
static void unregister_trace_block_rq_complete(void (*f)(void *, struct request *, blk_status_t,
							  unsigned int), void *data)
{
	assert(f && !data && ufs_registered && block_registered);
	block_registered = false;
}
static void tracepoint_synchronize_unregister(void)
{
	assert(!ufs_registered && !block_registered);
	syncs++;
}
"""

TEST = r"""
static void reset_trace_mock(void)
{
	assert(!ufs_registered && !block_registered);
	fail_ufs = fail_block = false;
	syncs = fail_at = attempts = created = removed = block_nodes = 0;
}

static const char *render(unsigned int index, struct seq_file *file)
{
	*file = (struct seq_file){ .private = (void *)&block_files[index] };
	assert(!oplus_block_show(file, NULL));
	return file->output;
}

static void check_totals(const u64 counts[2][5], const u64 totals[2])
{
	struct seq_file s;
	char expected[128];
	for (unsigned int dir = 0; dir < 2; dir++) {
		u64 count = 0;
		for (unsigned int i = 0; i < 5; i++)
			count += counts[dir][i];
		snprintf(expected, sizeof(expected), "%llu\n", count);
		assert(!strcmp(render(dir * 17, &s), expected));
		snprintf(expected, sizeof(expected), "%llu\n", count ? totals[dir] / count : 0);
		assert(!strcmp(render(dir * 17 + 1, &s), expected));
		snprintf(expected, sizeof(expected), "%llu,%llu,%llu,%llu,%llu,\n",
			 counts[dir][0], counts[dir][1], counts[dir][2],
			 counts[dir][3], counts[dir][4]);
		assert(!strcmp(render(dir * 17 + 2, &s), expected));
	}
}

static void *writer(void *arg)
{
	current_cpu = (int)(intptr_t)arg;
	struct request req = { REQ_OP_READ, SZ_32K, 10, 2 };
	for (unsigned int j = 0; j < 12000; j++)
		oplus_block_complete(NULL, &req, BLK_STS_OK, 512);
	return NULL;
}

int main(void)
{
	struct seq_file scratch;
	reset_trace_mock();
	fail_ufs = true;
	assert(oplus_ufs_init() == -EIO && !syncs && !attempts);
	reset_trace_mock();
	fail_block = true;
	assert(oplus_ufs_init() == -EBUSY && syncs == 1 && !attempts);
	for (unsigned int i = 1; i <= 19; i++) {
		reset_trace_mock();
		fail_at = i;
		assert(oplus_ufs_init() == -ENOMEM);
		assert(syncs == 1 && attempts == i && removed == (i != 1));
	}
	reset_trace_mock();
	assert(!oplus_ufs_init());
	assert(attempts == 48 && block_nodes == 34 && ufs_registered && block_registered);
	const struct { unsigned int size, bin; } matrix[] = {
		{ 1, 0 }, { 512, 0 }, { 4095, 0 }, { 4096, 0 },
		{ 4097, 1 }, { 32767, 1 }, { 32768, 1 },
		{ 32769, 2 }, { 131071, 2 }, { 131072, 2 },
		{ 131073, 3 }, { 524287, 3 }, { 524288, 4 },
		{ 524289, 4 }, { 16U * 1024 * 1024, 4 }, { UINT32_MAX, 4 },
	};
	const unsigned int ops[] = {
		REQ_OP_READ, REQ_OP_WRITE, REQ_OP_FLUSH, REQ_OP_DISCARD, REQ_OP_ZONE_APPEND
	};
	const unsigned int statuses[] = { BLK_STS_OK, 1, 10, 13 };
	u64 count[2][5] = {{0}}, total[2] = {0};
	unsigned int cases = 0;
	check_totals(count, total);
	for (unsigned int cpu = 0; cpu < NCPU; cpu++) {
		current_cpu = cpu;
		for (unsigned int i = 0; i < ARRAY_SIZE(matrix); i++)
			for (unsigned int j = 0; j < ARRAY_SIZE(ops); j++)
				for (unsigned int k = 0; k < ARRAY_SIZE(statuses); k++)
					for (unsigned int f = 0; f < 3; f++) {
						u32 steps[] = { 0, 1, matrix[i].size };
						struct request rq = { ops[j] | REQ_SYNC | REQ_META, matrix[i].size,
								      (u64)cases * 5 + 10, (u64)cases + 2 };
						struct request before = rq;
						oplus_block_complete(NULL, &rq, statuses[k], steps[f]);
						assert(rq.cmd_flags == before.cmd_flags && rq.bytes == before.bytes &&
						       rq.io_start_time_ns == before.io_start_time_ns &&
						       rq.start_time_ns == before.start_time_ns);
						if (k == 0 && j < 2 && f) {
							count[j][matrix[i].bin]++;
							total[j] += matrix[i].size;
						}
						cases++;
						check_totals(count, total);
					}
	}
	pthread_t threads[NCPU];
	for (int i = 0; i < NCPU; i++)
		assert(!pthread_create(&threads[i], NULL, writer, (void *)(intptr_t)i));
	u64 previous = strtoull(render(0, &scratch), NULL, 10);
	for (int i = 0; i < 4000; i++) {
		u64 cur_val = strtoull(render(0, &scratch), NULL, 10);
		assert(cur_val >= previous);
		previous = cur_val;
	}
	for (int i = 0; i < NCPU; i++)
		assert(!pthread_join(threads[i], NULL));
	count[0][1] += NCPU * 12000;
	total[0] += NCPU * 12000 * SZ_32K;
	check_totals(count, total);
	oplus_ufs_exit();
	assert(!ufs_registered && !block_registered && syncs == 1 && removed == 1);
	printf("PASS %u completion cases / six ABI outputs each; 21 failed-init unwind paths; "
	       "%u parallel completions and 4000 snapshots; no request timestamps changed\n",
	       cases, NCPU * 12000);
}
"""


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("kernel_tree", type=Path)
    args = parser.parse_args()
    src = args.kernel_tree / "drivers/ufs/core/oplus_bsp_storage_io_metrics.c"
    source = src.read_text()
    body = source[source.index("enum oplus_block_dir {") : source.index("module_init(")]
    assert body.count("register_trace_block_rq_complete(") == 3
    with tempfile.TemporaryDirectory(prefix="oplus-storage-tst-") as d:
        test = Path(d) / "test.c"
        exe = test.with_name("test")
        test.write_text(MOCK + body + TEST)
        subprocess.run(
            [
                os.environ.get("CC", "gcc"), "-std=c11", "-O2", "-Wall", "-Wextra",
                "-Werror", "-Wno-unused-parameter", "-Wno-missing-field-initializers", "-Wno-unused-function", "-Wno-unused-const-variable", "-fsanitize=address,undefined",
                "-fno-sanitize-recover=all", "-pthread", str(test), "-o", str(exe)
            ], check=True,
        )
        subprocess.run([exe], check=True)


if __name__ == "__main__":
    main()
