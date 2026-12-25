#!/usr/bin/env python3
"""Exercise the actual UFS metrics code, with host stubs for Linux APIs."""
import os
from pathlib import Path
import re
import shlex
import subprocess
import sys
from tempfile import TemporaryDirectory


src = (Path(sys.argv[1]) / "drivers/ufs/core/oplus_bsp_storage_io_metrics.c").read_text()
src = re.sub(r"(?m)^#include .*\n", "", src)
pre = r"""
#include <arpa/inet.h>
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
typedef unsigned long long u64;
typedef unsigned int u32;
typedef long long ktime_t;
typedef _Atomic u64 atomic64_t;
typedef _Atomic unsigned int raw_spinlock_t;
typedef _Atomic int atomic_t;
typedef _Atomic unsigned int spinlock_t;
struct task_struct { char comm[16]; };
static struct task_struct mock_current = { "mock" };
#define current (&mock_current)
#define TASK_COMM_LEN 16
#define ATOMIC_INIT(v) (v)
#define atomic_read(p) atomic_load((p))
#define atomic_set(p, v) atomic_store((p), (v))
#define DEFINE_SPINLOCK(name) spinlock_t name = 0
#define spin_lock_irqsave(p, f) do { (f) = 0; while (atomic_exchange_explicit((p), 1, memory_order_acquire)) sched_yield(); } while (0)
#define spin_unlock_irqrestore(p, f) do { assert(!(f)); atomic_store_explicit((p), 0, memory_order_release); } while (0)
struct mutex { pthread_mutex_t lock; };
#define DEFINE_MUTEX(name) struct mutex name = { PTHREAD_MUTEX_INITIALIZER }
#define mutex_lock(m) pthread_mutex_lock(&(m)->lock)
#define mutex_unlock(m) pthread_mutex_unlock(&(m)->lock)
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
static struct proc_dir_entry *proc_create_single(const char *n, int m, struct proc_dir_entry *p, int (*show)(struct seq_file *, void *));
#define EXPORT_SYMBOL_GPL(sym)
#define in_task() 1
#define task_tgid_nr(t) 1
#define strscpy(d, s, n) (snprintf((d), (n), "%s", (s)))
static struct proc_dir_entry mock_iomon_entry;
#define proc_create(n, m, p, ops) (&mock_iomon_entry)
#define kstrtouint(s, b, v) ((*(v) = (unsigned int)strtoul((s), NULL, (b))), 0)
#define strim(s) (s)
#define copy_from_user(d, s, n) (memcpy((d), (s), (n)), 0)
#define simple_read_from_buffer(b, c, o, f, a) 0
#define scnprintf snprintf
struct proc_ops { void *proc_open; void *proc_read; void *proc_write; void *proc_lseek; void *proc_release; };
struct file;
struct inode;
#define register_trace_block_rq_issue(fn, arg) 0
#define unregister_trace_block_rq_issue(fn, arg) ((void)0)
#define req_start_time_ns(rq) 0ULL
#define REQ_OP_FLUSH 2
#define REQ_OP_DISCARD 3
#define REQ_OP_ZONE_APPEND 13
#define REQ_OP_MASK 255
#define REQ_SYNC (1U << 12)
#define REQ_META (1U << 13)
#define __user
#define READ_6 0x08
#define READ_10 0x28
#define READ_16 0x88
#define WRITE_6 0x0a
#define WRITE_10 0x2a
#define WRITE_16 0x8a
#define NSEC_PER_USEC 1000ULL
#define NSEC_PER_MSEC 1000000ULL
#define ARRAY_SIZE(x) (sizeof(x) / sizeof((x)[0]))
#define ____cacheline_aligned __attribute__((aligned(64)))
#define __init
#define __exit
#define module_init(fn)
#define module_exit(fn)
#define MODULE_DESCRIPTION(s)
#define MODULE_LICENSE(s)
#define raw_spin_lock_init(p) atomic_init((p), 0)
#define raw_spin_lock_irqsave(p, f) do { \
    (f) = 0; while (atomic_exchange_explicit((p), 1, memory_order_acquire)) sched_yield(); \
} while (0)
#define raw_spin_unlock_irqrestore(p, f) do { \
    assert(!(f)); atomic_store_explicit((p), 0, memory_order_release); \
} while (0)
#define atomic64_inc(p) atomic_fetch_add((p), 1)
#define atomic64_add(n, p) atomic_fetch_add((p), (n))
#define atomic64_read(p) atomic_load((p))
#define ktime_to_ns(t) (t)
#define ktime_sub(a, b) ((a) - (b))
#define be32_to_cpu(n) ntohl(n)
/* The final module registers both probes; exercise the combined lifecycle. */
typedef unsigned int blk_status_t;
struct request { unsigned int op, bytes, cmd_flags; u64 start_time_ns, io_start_time_ns; };
#define SZ_4K 4096U
#define SZ_32K 32768U
#define SZ_128K 131072U
#define SZ_512K 524288U
#define BLK_STS_OK 0
#define REQ_OP_READ 0
#define REQ_OP_WRITE 1
#define DEFINE_PER_CPU(type, name) type name[8]
#define __percpu
static inline void *host_alloc_percpu(size_t sz, size_t align)
{
    size_t a = align < sizeof(void *) ? sizeof(void *) : align;
    size_t total = ((sz * 8 + a - 1) / a) * a;
    void *p = aligned_alloc(a, total);
    if (p)
        memset(p, 0, total);
    return p;
}
#define alloc_percpu(type) ((type *)host_alloc_percpu(sizeof(type), _Alignof(type)))
#define free_percpu(p) free(p)
#define for_each_possible_cpu(cpu) for (cpu = 0; cpu < 8; cpu++)
#define per_cpu_ptr(p, cpu) (&(_Generic((p), struct oplus_block_cpu (*)[8]: *(p), default: (p)))[cpu])
#define get_cpu_ptr(p) per_cpu_ptr(p, 0)
#define put_cpu_ptr(p) ((void)0)
#define req_op(rq) ((rq)->op)
#define blk_rq_bytes(rq) ((rq)->bytes)
#define div64_u64(a, b) ((a) / (b))
static void (*block_probe)(void *, struct request *, blk_status_t, unsigned int);
#define register_trace_block_rq_complete(fn, arg) (assert(!block_probe), block_probe=(fn), 0)
#define unregister_trace_block_rq_complete(fn, arg) (assert(block_probe==(fn)), block_probe=NULL)
static u64 now;
static u64 ktime_get_ns(void) { return now; }
static u64 div_u64(u64 n, u32 d) { return n / d; }

struct ufs_hba;
struct scsi_cmnd { unsigned char cmnd[16]; };
struct req_upiu { struct { u32 exp_data_transfer_len; } sc; };
struct ufshcd_lrb {
    ktime_t issue_time_stamp, compl_time_stamp;
    struct scsi_cmnd *cmd;
    struct req_upiu *ucd_req_ptr;
};

struct seq_file { void *private; char out[1024]; unsigned int len; };
static void seq_printf(struct seq_file *seq, const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    unsigned int remain = sizeof(seq->out) - seq->len;
    int written = vsnprintf(seq->out + seq->len, remain, fmt, args);
    va_end(args);
    assert(written >= 0 && (unsigned int)written < remain);
    seq->len += written;
}
static void seq_putc(struct seq_file *seq, char c) { seq_printf(seq, "%c", c); }

typedef void (*probe_t)(void *, struct ufs_hba *, struct ufshcd_lrb *);
static probe_t observed_probe;
static int registrations, unregistrations, syncs, probe_failure;
static int register_trace_android_vh_ufs_compl_command(probe_t probe, void *data)
{
    if (probe_failure)
        return -EIO;
    assert(!observed_probe && !data);
    observed_probe = probe;
    registrations++;
    return 0;
}
static int unregister_trace_android_vh_ufs_compl_command(probe_t probe, void *data)
{
    assert(observed_probe == probe && !data);
    observed_probe = NULL;
    unregistrations++;
    return 0;
}
static void tracepoint_synchronize_unregister(void)
{
    assert(!block_probe && !observed_probe && unregistrations == syncs + 1);
    syncs++;
}
struct proc_dir_entry {
    const char *name;
    struct proc_dir_entry *parent;
    int mode, live;
    void *data;
    int (*show)(struct seq_file *, void *);
};
static struct proc_dir_entry nodes[48];
static unsigned int attempts, num_nodes;
static int fail_alloc = -1;
static struct proc_dir_entry *proc_mkdir(const char *name, struct proc_dir_entry *parent)
{
    assert(!parent || parent->live);
    if ((int)attempts++ == fail_alloc)
        return NULL;
    assert(num_nodes < ARRAY_SIZE(nodes));
    nodes[num_nodes] = (struct proc_dir_entry){ .name = name, .parent = parent, .live = 1 };
    return &nodes[num_nodes++];
}
static struct proc_dir_entry *proc_create_single(const char *n, int m, struct proc_dir_entry *p, int (*show)(struct seq_file *, void *)) { (void)n; (void)m; (void)p; (void)show; return &mock_iomon_entry; }
static struct proc_dir_entry *proc_create_single_data(const char *name, int mode,
    struct proc_dir_entry *parent, int (*show)(struct seq_file *, void *), void *data)
{
    struct proc_dir_entry *node = proc_mkdir(name, parent);
    if (node) {
        assert(mode == 0444 && parent && show && data);
        node->mode = mode;
        node->show = show;
        node->data = data;
    }
    return node;
}
static void proc_remove(struct proc_dir_entry *root)
{
    if (!root)
        return;
    if (!root || !root->live) return;
    assert(root == &nodes[0] || !strcmp(root->name, "oplus_io_monitor"));
    for (unsigned int i = 0; i < num_nodes; i++) {
        if (nodes[i].live && (&nodes[i] == root || nodes[i].parent == root || (root == &nodes[0] && strcmp(nodes[i].name, "oplus_io_monitor")))) {
            nodes[i].live = 0;
        }
    }
}
"""
main = r"""
#define MIB (1U << 20)
#define MS(x) ((x) * NSEC_PER_MSEC)

static void verify_line(const char *parent, const char *file, const char *want)
{
    for (unsigned int i = 3; i < num_nodes; i++) {
        struct proc_dir_entry *node = &nodes[i];
        if (!strcmp(node->name, "oplus_io_monitor")) continue;
        if (strcmp(node->name, file))
            continue;
        assert(node->mode == 0444 && node->live && !strcmp(node->parent->name, parent));
        struct seq_file file = { .private = node->data };
        assert(!node->show(&file, NULL) && !strcmp(file.out, want));
        return;
    }
    assert(0 && "missing proc file");
}
static void emit(unsigned char opcode, u32 bytes, u64 end, u64 elapsed)
{
    struct scsi_cmnd cmd = { .cmnd = { opcode } };
    struct req_upiu req = { .sc.exp_data_transfer_len = htonl(bytes) };
    struct ufshcd_lrb event = {
        .issue_time_stamp = end - elapsed,
        .compl_time_stamp = end,
        .cmd = &cmd,
        .ucd_req_ptr = &req,
    };
    observed_probe(NULL, NULL, &event);
}
static void *on_cpu(void *unused)
{
    for (unsigned int i = 0; i < 3000; i++)
        oplus_ufs_record(OPLUS_UFS_WRITE, 2048, MS(1), MS(100000));
    return NULL;
}
int main(void)
{
    const u64 bounds[] = { 100000, 200000, 500000, MS(2), MS(20), MS(100), MS(500) };
    assert(oplus_ufs_band(0) == 0 && oplus_ufs_band(~0ULL) == 7);
    for (unsigned int i = 0; i < ARRAY_SIZE(bounds); i++) {
        assert(oplus_ufs_band(bounds[i] - 1) == i);
        assert(oplus_ufs_band(bounds[i]) == i);
        assert(oplus_ufs_band(bounds[i] + 1) == i + 1);
    }
    probe_failure = 1;
    assert(oplus_ufs_init() == -EIO && !attempts && !registrations);
    probe_failure = 0;
    for (unsigned int i = 0; i < ARRAY_SIZE(nodes); i++) {
        fail_alloc = i;
        attempts = num_nodes = 0;
        assert(oplus_ufs_init() == -ENOMEM && !observed_probe);
        assert(attempts == i + 1 && registrations == unregistrations && syncs == registrations);
        for (unsigned int j = 0; j < num_nodes; j++)
            assert(!nodes[j].live);
    }
    fail_alloc = -1;
    attempts = num_nodes = 0;
    assert(!oplus_ufs_init() && observed_probe && num_nodes == ARRAY_SIZE(nodes));
    assert(!strcmp(nodes[0].name, "oplus_storage") && !nodes[0].parent);
    assert(!strcmp(nodes[1].name, "io_metrics") && nodes[1].parent == &nodes[0]);
    assert(!strcmp(nodes[2].name, "forever") && nodes[2].parent == &nodes[1]);

    now = MS(20050);
    emit(READ_6, 3 * MIB / 4, MS(20050), MS(1));
    emit(READ_10, 3 * MIB / 4, MS(20020), MS(3));
    emit(READ_16, 2 * MIB, MS(19560), MS(20));
    emit(WRITE_6, 4 * MIB, MS(18040), MS(100));
    emit(WRITE_10, 8 * MIB, MS(16050), MS(500));
    emit(WRITE_16, 0xf0000000U, MS(10150), MS(501));
    emit(0x42 /* UNMAP */, 128 * MIB, now, MS(1));
    emit(READ_10, 128 * MIB, now, now); /* Missing issue time. */
    struct scsi_cmnd cmd = { .cmnd = { READ_16 } };
    struct req_upiu req = { .sc.exp_data_transfer_len = htonl(128 * MIB) };
    struct ufshcd_lrb bad = { now - 1, now, NULL, &req };
    observed_probe(NULL, NULL, &bad);
    bad.cmd = &cmd;
    bad.ucd_req_ptr = NULL;
    observed_probe(NULL, NULL, &bad);
    bad.ucd_req_ptr = &req;
    bad.issue_time_stamp = now + 1;
    observed_probe(NULL, NULL, &bad);

    verify_line("forever", "ufs_total_read_size_mb", "3\n");
    verify_line("forever", "ufs_total_read_time_ms", "24\n");
    verify_line("forever", "ufs_total_write_size_mb", "3852\n");
    verify_line("forever", "ufs_total_write_time_ms", "1101\n");
    verify_line("forever", "ufs_read_lat_dist", "0,0,0,1,2,0,0,0,\n");
    verify_line("forever", "ufs_write_lat_dist", "0,0,0,0,0,1,1,1,\n");
    verify_line("io_metrics", "io_dist_stats_500ms", "1,1,0,0,0,0\n");
    verify_line("io_metrics", "io_dist_stats_2s", "1,2,0,0,0,2\n");
    verify_line("io_metrics", "io_dist_stats_5s", "1,2,0,0,0,2\n");
    verify_line("io_metrics", "ioLatencyStat",
        "1, 0\n2, 2\n0, 0\n0, 0\n0, 0\n0, 0\n0, 0\n1, 4\n1, 8\n1, 3840\n");

    /* An old producer may record a valid lifetime event but not steal a slot. */
    oplus_ufs_record(OPLUS_UFS_READ, 7, 1, MS(40000));
    oplus_ufs_record(OPLUS_UFS_READ, 9, 1, MS(30000));
    struct oplus_ufs_window snapshot[OPLUS_UFS_DIRS] = {};
    oplus_ufs_snapshot(snapshot, OPLUS_UFS_SLOTS, MS(40000));
    assert(snapshot[OPLUS_UFS_READ].count[0] == 1 && snapshot[OPLUS_UFS_READ].bytes[0] == 7);
    memset(snapshot, 0, sizeof(snapshot));
    oplus_ufs_snapshot(snapshot, OPLUS_UFS_SLOTS, MS(50000));
    assert(snapshot[OPLUS_UFS_READ].count[0] == 0);
    oplus_ufs_snapshot(snapshot, OPLUS_UFS_SLOTS, 0);
    assert(snapshot[OPLUS_UFS_READ].count[0] == 0);

    pthread_t workers[4];
    for (unsigned int i = 0; i < ARRAY_SIZE(workers); i++)
        assert(!pthread_create(&workers[i], NULL, on_cpu, NULL));
    for (unsigned int i = 0; i < ARRAY_SIZE(workers); i++)
        assert(!pthread_join(workers[i], NULL));
    memset(snapshot, 0, sizeof(snapshot));
    oplus_ufs_snapshot(snapshot, 5, MS(100000));
    assert(snapshot[OPLUS_UFS_WRITE].count[0] == 12000);
    assert(snapshot[OPLUS_UFS_WRITE].bytes[0] == (u64)12000 * 2048);

    oplus_ufs_exit();
    assert(!observed_probe && registrations == unregistrations && syncs == registrations);
    for (unsigned int j = 0; j < num_nodes; j++)
        assert(!nodes[j].live);
    puts("PASS: 23 boundaries, 10 exact proc payloads, 20 init failures, stale epochs and 12000 concurrent completions");
    return 0;
}
"""
with TemporaryDirectory(prefix="oplus-ufs-host-") as temp:
    cc = shlex.split(os.environ.get("CC", "cc"))
    source = Path(temp) / "ufs.c"
    output = Path(temp) / "ufs"
    source.write_text(pre + "\n" + src + "\n" + main)
    subprocess.run(cc + ["-std=gnu11", "-O2", "-g", "-Wall", "-Wextra", "-Werror",
                         "-Wno-unused-parameter", "-Wno-missing-field-initializers", "-Wno-unused-function", "-Wno-unused-const-variable", "-fsanitize=undefined",
                         "-fno-sanitize-recover=undefined", "-pthread", str(source),
                         "-o", str(output)], check=True)
    subprocess.run([str(output)], check=True)
