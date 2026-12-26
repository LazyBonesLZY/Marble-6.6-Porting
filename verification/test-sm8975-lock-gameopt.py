#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Host C unit tests + static ABI/stability checks for SM8975 Slice 2:
- D1-A: synchronize RWSEM RT/UX reader priority bypass & /proc/oplus_locking/rwsem_priority_stats
- D1-E: game_opt ColorOS 17 procfs aliases & hybrid_frame_sync (.poll, tmp.end, external frame)
"""
from __future__ import annotations

from pathlib import Path
import re
import shutil
import subprocess
import tempfile

REPO = Path(__file__).resolve().parents[1]
LOCK_H = REPO / "kernel-overlay/kernel/sched/oplus_cpu_p5/synchronize/locking_main.h"
LOCK_C = REPO / "kernel-overlay/kernel/sched/oplus_cpu_p5/synchronize/locking_main.c"
RWSEM_C = REPO / "kernel-overlay/kernel/sched/oplus_cpu_p5/synchronize/rwsem.c"
GO_INT_H = REPO / "kernel-overlay/kernel/sched/walt/game_opt_internal.h"
GO_MAIN_C = REPO / "kernel-overlay/kernel/sched/walt/oplus_bsp_game_opt_main.c"
GCL_C = REPO / "kernel-overlay/kernel/sched/walt/game_cpu_load.c"
GRT_C = REPO / "kernel-overlay/kernel/sched/walt/game_rt_task.c"


def extract_func(text: str, signature_prefix: str) -> str:
    idx = text.index(signature_prefix)
    brace = text.index("{", idx)
    depth = 0
    for pos in range(brace, len(text)):
        if text[pos] == "{":
            depth += 1
        elif text[pos] == "}":
            depth -= 1
            if depth == 0:
                return text[idx : pos + 1]
    raise AssertionError(f"Unclosed function: {signature_prefix}")


def check_static_invariants() -> None:
    lock_h = LOCK_H.read_text()
    lock_c = LOCK_C.read_text()
    rwsem_c = RWSEM_C.read_text()
    go_int_h = GO_INT_H.read_text()
    go_main_c = GO_MAIN_C.read_text()
    gcl_c = GCL_C.read_text()
    grt_c = GRT_C.read_text()

    # 1. D1-A: Bitmask non-collision & default-off invariants
    assert re.search(r"#define\s+LK_RWSEM_PRIORITY_ENABLE\s+BIT\(12\)", lock_h), (
        "LK_RWSEM_PRIORITY_ENABLE must be BIT(12) to avoid LK_MONITOR_LEVEL0 BIT(8) collision"
    )
    assert "LK_RWSEM_PRIORITY_ENABLE" in lock_h.split("#define LK_FEATURE_MASK")[1].split("\n\n")[0]
    assert "int rwsem_priority_create_procs(void);" in lock_h
    assert "void rwsem_priority_remove_procs(void);" in lock_h

    assert "unsigned int g_opt_enable;" in lock_c, "g_opt_enable must default to 0"
    assert "LK_RWSEM_PRIORITY_ENABLE" in lock_c
    assert "rwsem_priority_create_procs()" in lock_c
    assert lock_c.count("rwsem_priority_remove_procs()") >= 2, (
        "rwsem_priority_remove_procs() must run in both init error unwind and locking_opt_exit()"
    )
    exit_fn = extract_func(lock_c, "static void __exit locking_opt_exit(void)")
    assert exit_fn.index("rwsem_priority_remove_procs();") < exit_fn.index("lk_exiting = true;"), (
        "rwsem_priority_stats proc entry must be removed before hook unregister"
    )

    # 2. D1-A: rwsem.c safety, wrap-safe jiffies math, lock_stealing composition, 0440 procfs, no pr_info
    hook_fn = extract_func(rwsem_c, "static void lk_rwsem_read_trylock_failed(")
    first_stmt = hook_fn.split("{", 1)[1].lstrip()
    assert first_stmt.startswith("if (!ret || *ret)\n\t\treturn;"), (
        "lk_rwsem_read_trylock_failed must check `if (!ret || *ret) return;` first"
    )
    assert "#include <linux/preempt.h>" in rwsem_c
    assert "!in_task()" in hook_fn, (
        "lk_rwsem_read_trylock_failed must reject !in_task() NMI/IRQ callers"
    )
    assert "RWSEM_WRITER_MASK | RWSEM_FLAG_HANDOFF | RWSEM_FLAG_READFAIL" in rwsem_c
    assert "!(count & RWSEM_READER_MASK)" in rwsem_c
    assert "if (count < 0)" in rwsem_c
    assert "!(count & RWSEM_FLAG_WAITERS)" in rwsem_c
    assert "first_waiter->handoff_set" in rwsem_c
    assert "time_before(now, waiter_timeout - RWSEM_WAIT_TIMEOUT + threshold)" in rwsem_c
    assert "jiffies - first_waiter->timeout" not in rwsem_c, "SM8975 4ms underflow bug must not exist"
    assert "marble_sa_task_ux(" in rwsem_c and "test_set_inherit_ux" not in rwsem_c
    assert "pr_info(" not in rwsem_c and "printk(" not in rwsem_c, "No hot-path pr_info/printk allowed"
    assert '"oplus_locking/rwsem_priority_stats", 0440,' in rwsem_c
    assert "0444" not in rwsem_c, "rwsem_priority_stats must be 0440 root:system, not 0444"
    assert "lk_proc_allowed()" in rwsem_c

    # 3. D1-E: game_opt ColorOS 17 procfs & hybrid_frame_sync ABI invariants
    assert "int game_cpu_load_init(struct proc_dir_entry *root,\n\t\t       struct proc_dir_entry *task_boost);" in go_int_h
    assert "game_cpu_load_init(root, boost)" in go_main_c

    for node in ("ct_enable", "expire_time_percentage", "critical_task_name"):
        assert re.search(rf'proc_create_data\("{node}",\s*0660,\s*task_boost,', gcl_c), (
            f"Missing /proc/game_opt/task_boost/{node}"
        )
        assert re.search(rf'proc_create_data\("{node}",\s*0660,\s*chb_dir,', gcl_c), (
            f"Must retain compat alias /proc/game_opt/critical_heavy_boost/{node}"
        )

    for node in ("rt_ctrl", "task_ctrl", "multi_rt_ctrl", "multi_task_ctrl"):
        assert f'proc_create("{node}", 0660, multi_dir, &grt_ctrl_ops)' in grt_c, (
            f"Missing /proc/game_opt/multi_task/{node}"
        )

    assert "#define HYBRID_FRAME_COLORX_QUEUE\t8" in gcl_c
    assert "#define HYBRID_FRAME_INSERT_QUEUE\t13" in gcl_c
    assert "tmp.end = (hfs_head == hfs_tail);" in gcl_c
    sysctl_block = gcl_c.split("static struct ctl_table game_fs_ctl_table[]")[1].split("};")[0]
    assert sysctl_block.count(".poll = &hfs_poll_notify,") == 2, (
        "Both epoll_notify and hybrid_frame must attach .poll = &hfs_poll_notify"
    )

    # 4. Zero static percpu across all Slice-2 owned files
    for path in (LOCK_H, LOCK_C, RWSEM_C, GO_INT_H, GO_MAIN_C, GCL_C, GRT_C):
        txt = path.read_text()
        assert "DEFINE_PER_CPU" not in txt and "DECLARE_PER_CPU" not in txt, (
            f"Static percpu forbidden in {path.name}"
        )


def run_host_c_tests() -> None:
    lock_h = LOCK_H.read_text()
    rwsem_c = RWSEM_C.read_text()
    gcl_c = GCL_C.read_text()

    # Extract LK_* enable/monitor macro block directly from locking_main.h
    lk_macros = "#define LK_MUTEX_ENABLE" + lock_h.split("#define LK_MUTEX_ENABLE", 1)[1].split("#define LK_DEBUG_PRINTK", 1)[0]

    # Extract real RWSEM priority helper & hook functions directly from rwsem.c
    rwsem_funcs = "\n\n".join(
        [
            extract_func(rwsem_c, "static enum rwsem_process_type rwsem_get_process_type("),
            extract_func(rwsem_c, "static unsigned long rwsem_get_wait_threshold("),
            extract_func(rwsem_c, "static inline bool rwsem_priority_count_eligible("),
            extract_func(rwsem_c, "static inline bool rwsem_priority_wait_within_cap("),
            extract_func(rwsem_c, "static bool rwsem_priority_check_allowed("),
            extract_func(rwsem_c, "static void lk_rwsem_read_trylock_failed("),
        ]
    )

    # Extract real hfs_ioctl directly from game_cpu_load.c
    hfs_ioctl_fn = extract_func(gcl_c, "static long hfs_ioctl(")

    c_src = rf'''
#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>

typedef uint8_t u8;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int64_t s64;

#define BIT(n) (1UL << (n))
#define BITS_PER_LONG (sizeof(long) * 8)
#define DIV_ROUND_UP(n, d) (((n) + (d) - 1) / (d))
#define unlikely(x) (x)
#define likely(x) (x)
#define __user

/* ---- 1. Bitmask macros directly from locking_main.h ---- */
{lk_macros}

/* ---- 2. Minimal kernel shims for extracted rwsem.c functions ---- */
static unsigned long g_hz = 1000;
#define HZ g_hz
static unsigned long g_jiffies = 0;
#define jiffies g_jiffies

static unsigned long msecs_to_jiffies(unsigned int ms) {{
    return (unsigned long)DIV_ROUND_UP((unsigned long)ms * HZ, 1000UL);
}}

#define time_after(a, b) ((long)((b) - (a)) < 0)
#define time_before(a, b) time_after(b, a)

struct list_head {{
    struct list_head *next, *prev;
}};

static inline void INIT_LIST_HEAD(struct list_head *h) {{
    h->next = h;
    h->prev = h;
}}
static inline bool list_empty(const struct list_head *h) {{
    return h->next == h;
}}
static inline void list_add_tail(struct list_head *n, struct list_head *h) {{
    n->next = h;
    n->prev = h->prev;
    h->prev->next = n;
    h->prev = n;
}}
#define list_first_entry(ptr, type, member) \
    ((type *)((char *)((ptr)->next) - offsetof(type, member)))

typedef struct {{ long v; }} atomic_long_t;
typedef struct {{ s64 v; }} atomic64_t;
#define ATOMIC64_INIT(x) {{ (x) }}

static bool g_force_cmpxchg_fail = false;
static long atomic_long_read(const atomic_long_t *a) {{ return a->v; }}
static bool atomic_long_try_cmpxchg_acquire(atomic_long_t *a, long *old, long val) {{
    if (g_force_cmpxchg_fail || a->v != *old) {{
        *old = a->v;
        return false;
    }}
    a->v = val;
    return true;
}}
static void atomic64_inc(atomic64_t *a) {{ a->v++; }}
static s64 atomic64_read(const atomic64_t *a) {{ return a->v; }}

typedef struct {{ int held; }} raw_spinlock_t;
#define raw_spin_lock_irqsave(l, f) do {{ (void)(f); assert(!(l)->held); (l)->held = 1; }} while (0)
#define raw_spin_unlock_irqrestore(l, f) do {{ (void)(f); assert((l)->held); (l)->held = 0; }} while (0)

struct task_struct {{
    bool is_rt;
    bool is_ux;
}};
static struct task_struct *g_current;
#define current g_current
static bool rt_task(struct task_struct *t) {{ return t && t->is_rt; }}
static bool marble_sa_task_ux(struct task_struct *t) {{ return t && t->is_ux; }}

struct rw_semaphore {{
    atomic_long_t count;
    raw_spinlock_t wait_lock;
    struct list_head wait_list;
}};

struct lk_rwsem_trylock_cpu {{
    u64 ux_fail;
    u64 rt_fail;
    u64 ot_fail;
}};
static struct lk_rwsem_trylock_cpu g_trylock_cpu;
static struct lk_rwsem_trylock_cpu *rwsem_trylock_cpu = &g_trylock_cpu;
#define this_cpu_inc(x) ((x)++)

static unsigned int g_opt_enable = 0;
static bool g_opt_ready = true;
static bool g_in_task = true;
static bool in_task(void) {{ return g_in_task; }}
static bool locking_opt_ready(void) {{ return g_opt_ready; }}
static bool locking_opt_enable(unsigned int mask) {{ return (g_opt_enable & mask) != 0; }}

/* Exact constants & types from rwsem.c */
#define RWSEM_WRITER_LOCKED (1UL << 0)
#define RWSEM_FLAG_WAITERS  (1UL << 1)
#define RWSEM_FLAG_HANDOFF  (1UL << 2)
#define RWSEM_FLAG_READFAIL (1UL << (BITS_PER_LONG - 1))
#define RWSEM_READER_SHIFT  8
#define RWSEM_READER_BIAS   (1UL << RWSEM_READER_SHIFT)
#define RWSEM_READER_MASK   (~(RWSEM_READER_BIAS - 1))
#define RWSEM_WRITER_MASK   RWSEM_WRITER_LOCKED
#define RWSEM_WAIT_TIMEOUT  DIV_ROUND_UP(HZ, 250)
#define LK_RWSEM_PRIO_NORMAL_MS 64U
#define LK_RWSEM_PRIO_UX_MS     8U

enum rwsem_waiter_type {{
    RWSEM_WAITING_FOR_WRITE,
    RWSEM_WAITING_FOR_READ,
}};
struct rwsem_waiter {{
    struct list_head list;
    struct task_struct *task;
    enum rwsem_waiter_type type;
    unsigned long timeout;
    bool handoff_set;
}};
enum rwsem_process_type {{
    RWSEM_PROCESS_NORMAL = 0,
    RWSEM_PROCESS_UX = 1,
    RWSEM_PROCESS_RT = 2,
    RWSEM_PROCESS_MAX,
}};

static atomic64_t rwsem_priority_bypass_count = ATOMIC64_INIT(0);
static atomic64_t rwsem_priority_blocked_count = ATOMIC64_INIT(0);
static atomic64_t rwsem_priority_attempt_count = ATOMIC64_INIT(0);

{rwsem_funcs}

/* ---- 3. Minimal shims for extracted hfs_ioctl() from game_cpu_load.c ---- */
#define HYBRID_FRAME_SYNC_MAGIC     0xE1
#define HFS_RING_SIZE               16
#define HYBRID_FRAME_PRODUCE        1
#define HYBRID_FRAME_CONSUME        2
#define HYBRID_SCHED_FRAME          3
#define HYBRID_FRAME_VSYNC_APP      4
#define HYBRID_FRAME_COLORX_DEQUEUE 7
#define HYBRID_FRAME_COLORX_QUEUE   8
#define HYBRID_FRAME_INSERT_QUEUE   13

struct hybrid_frame_data {{
    int mode;
    int end;
    u8 payload[248];
}};
_Static_assert(sizeof(struct hybrid_frame_data) == 256, "hybrid_frame_data ABI must be 256B");

#define CMD_ID_FRAME_HYBRID_WR   _IOWR(HYBRID_FRAME_SYNC_MAGIC, 1, struct hybrid_frame_data)
#define CMD_ID_FRAME_HYBRID_RD   _IOWR(HYBRID_FRAME_SYNC_MAGIC, 2, struct hybrid_frame_data)
#define CMD_ID_FRAME_HYBRID_WAKE _IOWR(HYBRID_FRAME_SYNC_MAGIC, 3, struct hybrid_frame_data)

struct file {{ int dummy; }};
struct ctl_table_poll {{ int events; }};
static raw_spinlock_t hfs_lock = {{ 0 }};
static struct hybrid_frame_data hfs_ring[HFS_RING_SIZE];
static unsigned int hfs_head, hfs_tail;
static int sysctl_epoll_notify;
static int sysctl_hybrid_frame;
static struct ctl_table_poll hfs_poll_notify;
static bool g_game_opt_priv = true;
static int g_ext_frame_calls;
static int g_last_ext_buffer;

static bool game_opt_privileged(void) {{ return g_game_opt_priv; }}
static u64 ktime_get_ns(void) {{ return 123456789ULL; }}
static void proc_sys_poll_notify(struct ctl_table_poll *p) {{
    assert(!hfs_lock.held);
    p->events++;
}}
static void game_opt_on_external_frame(u64 ts_ns, int buffer, bool missed) {{
    (void)ts_ns;
    assert(!hfs_lock.held);
    assert(!missed);
    g_ext_frame_calls++;
    g_last_ext_buffer = buffer;
}}
static unsigned long copy_from_user(void *to, const void *from, unsigned long n) {{
    assert(!hfs_lock.held);
    memcpy(to, from, n);
    return 0;
}}
static unsigned long copy_to_user(void *to, const void *from, unsigned long n) {{
    assert(!hfs_lock.held);
    memcpy(to, from, n);
    return 0;
}}

{hfs_ioctl_fn}

static void reset_rwsem_stats(void) {{
    rwsem_priority_bypass_count.v = 0;
    rwsem_priority_blocked_count.v = 0;
    rwsem_priority_attempt_count.v = 0;
    memset(&g_trylock_cpu, 0, sizeof(g_trylock_cpu));
    g_force_cmpxchg_fail = false;
}}

static void test_bitmask_non_collision(void) {{
    unsigned long feats[] = {{
        LK_MUTEX_ENABLE, LK_RWSEM_ENABLE, LK_FUTEX_ENABLE, LK_OSQ_ENABLE,
        LK_PIFUTEX_ENABLE, LK_PROTECT_ENABLE, LK_MONITOR_ENABLE,
        LK_RWSEM_PRIORITY_ENABLE, LK_SCHED_ENABLE,
    }};
    size_t n = sizeof(feats) / sizeof(feats[0]);

    assert(LK_RWSEM_PRIORITY_ENABLE == BIT(12));
    assert((LK_RWSEM_PRIORITY_ENABLE & LK_MONITOR_MASK) == 0);
    assert((LK_RWSEM_PRIORITY_ENABLE & LK_MONITOR_LEVEL0) == 0);
    assert((LK_RWSEM_PRIORITY_ENABLE & LK_MONITOR_LEVEL1) == 0);
    assert((LK_RWSEM_PRIORITY_ENABLE & LK_MONITOR_LEVEL2) == 0);
    assert((LK_FEATURE_MASK & LK_MONITOR_MASK) == 0);
    assert((LK_FEATURE_MASK & LK_RWSEM_PRIORITY_ENABLE) == LK_RWSEM_PRIORITY_ENABLE);
    assert((LK_ENABLE_VALID_MASK & LK_RWSEM_PRIORITY_ENABLE) == LK_RWSEM_PRIORITY_ENABLE);

    for (size_t i = 0; i < n; i++) {{
        assert(feats[i] && (feats[i] & (feats[i] - 1)) == 0);
        for (size_t j = i + 1; j < n; j++)
            assert((feats[i] & feats[j]) == 0);
    }}
}}

static void test_jiffies_wrap_and_sub_4ms(void) {{
    unsigned long hz_cases[] = {{ 250UL, 1000UL }};

    for (size_t i = 0; i < sizeof(hz_cases) / sizeof(hz_cases[0]); i++) {{
        g_hz = hz_cases[i];
        unsigned long norm_th = rwsem_get_wait_threshold(RWSEM_PROCESS_NORMAL);
        unsigned long ux_th = rwsem_get_wait_threshold(RWSEM_PROCESS_UX);
        unsigned long rt_th = rwsem_get_wait_threshold(RWSEM_PROCESS_RT);
        assert(norm_th >= RWSEM_WAIT_TIMEOUT);
        assert(ux_th >= RWSEM_WAIT_TIMEOUT);
        assert(rt_th == 0);

        /* Case A: < 4ms wait (now < waiter.timeout) — SM8975 underflow bug fix */
        unsigned long enqueue = 1000UL;
        unsigned long timeout = enqueue + RWSEM_WAIT_TIMEOUT;
        assert(rwsem_priority_wait_within_cap(enqueue, timeout, norm_th));
        assert(rwsem_priority_wait_within_cap(enqueue, timeout, ux_th));
        if (RWSEM_WAIT_TIMEOUT > 1) {{
            assert(rwsem_priority_wait_within_cap(enqueue + 1, timeout, norm_th));
            assert(rwsem_priority_wait_within_cap(enqueue + RWSEM_WAIT_TIMEOUT - 1, timeout, ux_th));
        }}
        assert(rwsem_priority_wait_within_cap(timeout, timeout, norm_th));
        assert(rwsem_priority_wait_within_cap(enqueue + norm_th - 1, timeout, norm_th));
        assert(!rwsem_priority_wait_within_cap(enqueue + norm_th, timeout, norm_th));
        assert(!rwsem_priority_wait_within_cap(enqueue + norm_th + 10, timeout, norm_th));
        assert(rwsem_priority_wait_within_cap(enqueue + ux_th - 1, timeout, ux_th));
        assert(!rwsem_priority_wait_within_cap(enqueue + ux_th, timeout, ux_th));
        assert(!rwsem_priority_wait_within_cap(enqueue, timeout, rt_th));

        /* Case B: Wrap-around when timeout itself wraps past ULONG_MAX */
        enqueue = ULONG_MAX - 1UL;
        timeout = enqueue + RWSEM_WAIT_TIMEOUT;
        assert(rwsem_priority_wait_within_cap(enqueue, timeout, norm_th));
        assert(rwsem_priority_wait_within_cap(ULONG_MAX, timeout, norm_th));
        assert(rwsem_priority_wait_within_cap(0UL, timeout, norm_th));
        assert(rwsem_priority_wait_within_cap(enqueue + norm_th - 1, timeout, norm_th));
        assert(!rwsem_priority_wait_within_cap(enqueue + norm_th, timeout, norm_th));
        assert(!rwsem_priority_wait_within_cap(enqueue + norm_th + 5, timeout, norm_th));
        assert(!rwsem_priority_wait_within_cap(enqueue, timeout, rt_th));

        /* Case C: Wrap-around when timeout is before ULONG_MAX and deadline wraps past 0 */
        enqueue = ULONG_MAX - RWSEM_WAIT_TIMEOUT - 2UL;
        timeout = enqueue + RWSEM_WAIT_TIMEOUT;
        assert(rwsem_priority_wait_within_cap(enqueue, timeout, norm_th));
        assert(rwsem_priority_wait_within_cap(ULONG_MAX, timeout, norm_th));
        assert(rwsem_priority_wait_within_cap(0UL, timeout, norm_th));
        assert(rwsem_priority_wait_within_cap(enqueue + norm_th - 1, timeout, norm_th));
        assert(!rwsem_priority_wait_within_cap(enqueue + norm_th, timeout, norm_th));
    }}
}}

static void test_rwsem_priority_bypass(void) {{
    struct task_struct t_norm = {{ .is_rt = false, .is_ux = false }};
    struct task_struct t_ux   = {{ .is_rt = false, .is_ux = true  }};
    struct task_struct t_rt   = {{ .is_rt = true,  .is_ux = false }};
    struct rw_semaphore sem;
    struct rwsem_waiter waiter;
    long cnt;
    int ret;

    g_hz = 1000;
    /* 1. Count eligibility unit checks */
    assert(rwsem_priority_count_eligible((long)(RWSEM_READER_BIAS | RWSEM_FLAG_WAITERS)));
    assert(!rwsem_priority_count_eligible((long)(RWSEM_READER_BIAS | RWSEM_FLAG_WAITERS | RWSEM_WRITER_MASK)));
    assert(!rwsem_priority_count_eligible((long)(RWSEM_READER_BIAS | RWSEM_FLAG_WAITERS | RWSEM_FLAG_HANDOFF)));
    assert(!rwsem_priority_count_eligible((long)(RWSEM_READER_BIAS | RWSEM_FLAG_WAITERS | RWSEM_FLAG_READFAIL)));
    assert(!rwsem_priority_count_eligible(-1L));
    assert(!rwsem_priority_count_eligible((long)RWSEM_FLAG_WAITERS));
    assert(!rwsem_priority_count_eligible((long)RWSEM_READER_BIAS));

    /* Setup rwsem with 1 active reader + 1 queued normal writer */
    sem.wait_lock.held = 0;
    INIT_LIST_HEAD(&sem.wait_list);
    waiter.task = &t_norm;
    waiter.type = RWSEM_WAITING_FOR_WRITE;
    waiter.handoff_set = false;
    g_jiffies = 5000UL;
    waiter.timeout = g_jiffies + RWSEM_WAIT_TIMEOUT;
    list_add_tail(&waiter.list, &sem.wait_list);
    sem.count.v = (long)(RWSEM_READER_BIAS | RWSEM_FLAG_WAITERS);

    /* 2. Default disabled (g_opt_enable == 0) must not bypass */
    reset_rwsem_stats();
    g_opt_enable = 0;
    g_current = &t_rt;
    cnt = (long)(2 * RWSEM_READER_BIAS | RWSEM_FLAG_WAITERS);
    ret = 0;
    lk_rwsem_read_trylock_failed(NULL, &sem, &cnt, &ret);
    assert(ret == 0 && atomic64_read(&rwsem_priority_attempt_count) == 0);

    /* 3. Composes with game_yield_rwsem lock_stealing (*ret already 1) */
    reset_rwsem_stats();
    g_opt_enable = LK_RWSEM_PRIORITY_ENABLE | LK_MONITOR_ENABLE;
    ret = 1;
    lk_rwsem_read_trylock_failed(NULL, &sem, &cnt, &ret);
    assert(ret == 1);
    assert(atomic64_read(&rwsem_priority_attempt_count) == 0);
    assert(g_trylock_cpu.rt_fail == 0);

    /* 4. UX reader bypasses Normal writer at 0ms (< 4ms!) on cntp != NULL */
    reset_rwsem_stats();
    g_current = &t_ux;
    g_jiffies = 5000UL; /* 0ms elapsed, 4ms before waiter.timeout! */
    ret = 0;
    lk_rwsem_read_trylock_failed(NULL, &sem, &cnt, &ret);
    assert(ret == 1);
    assert(atomic64_read(&rwsem_priority_attempt_count) == 1);
    assert(atomic64_read(&rwsem_priority_bypass_count) == 1);
    assert(atomic64_read(&rwsem_priority_blocked_count) == 0);
    assert(g_trylock_cpu.ux_fail == 0);

    /* 5. UX reader blocked after 64ms fairness cap */
    reset_rwsem_stats();
    g_jiffies = 5064UL;
    ret = 0;
    lk_rwsem_read_trylock_failed(NULL, &sem, &cnt, &ret);
    assert(ret == 0);
    assert(atomic64_read(&rwsem_priority_attempt_count) == 1);
    assert(atomic64_read(&rwsem_priority_blocked_count) == 1);
    assert(g_trylock_cpu.ux_fail == 1);

    /* 6. HANDOFF / READFAIL / handoff_set reject */
    reset_rwsem_stats();
    g_jiffies = 5001UL;
    cnt = (long)(2 * RWSEM_READER_BIAS | RWSEM_FLAG_WAITERS | RWSEM_FLAG_HANDOFF);
    ret = 0;
    lk_rwsem_read_trylock_failed(NULL, &sem, &cnt, &ret);
    assert(ret == 0 && atomic64_read(&rwsem_priority_attempt_count) == 0);

    cnt = (long)(2 * RWSEM_READER_BIAS | RWSEM_FLAG_WAITERS | RWSEM_FLAG_READFAIL);
    ret = 0;
    lk_rwsem_read_trylock_failed(NULL, &sem, &cnt, &ret);
    assert(ret == 0 && atomic64_read(&rwsem_priority_attempt_count) == 0);

    cnt = (long)(2 * RWSEM_READER_BIAS | RWSEM_FLAG_WAITERS);
    waiter.handoff_set = true;
    ret = 0;
    lk_rwsem_read_trylock_failed(NULL, &sem, &cnt, &ret);
    assert(ret == 0 && atomic64_read(&rwsem_priority_blocked_count) == 1);
    waiter.handoff_set = false;

    /* 7. RT vs UX writer (8ms cap), UX vs UX (denied), RT vs RT (denied) */
    waiter.task = &t_ux;
    g_jiffies = 5002UL;
    g_current = &t_ux;
    ret = 0;
    lk_rwsem_read_trylock_failed(NULL, &sem, &cnt, &ret);
    assert(ret == 0);

    g_current = &t_rt;
    ret = 0;
    lk_rwsem_read_trylock_failed(NULL, &sem, &cnt, &ret);
    assert(ret == 1);

    g_jiffies = 5008UL;
    ret = 0;
    lk_rwsem_read_trylock_failed(NULL, &sem, &cnt, &ret);
    assert(ret == 0);

    waiter.task = &t_rt;
    g_jiffies = 5000UL;
    ret = 0;
    lk_rwsem_read_trylock_failed(NULL, &sem, &cnt, &ret);
    assert(ret == 0);

    /* 8. Queued reader waiter (not writer) is never bypassed */
    waiter.task = &t_norm;
    waiter.type = RWSEM_WAITING_FOR_READ;
    ret = 0;
    lk_rwsem_read_trylock_failed(NULL, &sem, &cnt, &ret);
    assert(ret == 0);
    waiter.type = RWSEM_WAITING_FOR_WRITE;

    /* 9. Normal reader never even attempts bypass */
    reset_rwsem_stats();
    g_current = &t_norm;
    ret = 0;
    lk_rwsem_read_trylock_failed(NULL, &sem, &cnt, &ret);
    assert(ret == 0 && atomic64_read(&rwsem_priority_attempt_count) == 0);
    assert(g_trylock_cpu.ot_fail == 1);

    /* 10. cntp == NULL (__down_read_trylock) path: try_cmpxchg success & failure */
    reset_rwsem_stats();
    g_current = &t_rt;
    sem.count.v = (long)(RWSEM_READER_BIAS | RWSEM_FLAG_WAITERS);
    ret = 0;
    lk_rwsem_read_trylock_failed(NULL, &sem, NULL, &ret);
    assert(ret == 1);
    assert(sem.count.v == (long)(2 * RWSEM_READER_BIAS | RWSEM_FLAG_WAITERS));
    assert(atomic64_read(&rwsem_priority_bypass_count) == 1);

    reset_rwsem_stats();
    g_force_cmpxchg_fail = true;
    sem.count.v = (long)(RWSEM_READER_BIAS | RWSEM_FLAG_WAITERS);
    ret = 0;
    lk_rwsem_read_trylock_failed(NULL, &sem, NULL, &ret);
    assert(ret == 0);
    assert(sem.count.v == (long)(RWSEM_READER_BIAS | RWSEM_FLAG_WAITERS));
    assert(atomic64_read(&rwsem_priority_blocked_count) == 1);

    /* 11. !in_task() (NMI / hardirq / softirq) must bail out without locking or stats */
    reset_rwsem_stats();
    g_opt_enable = LK_RWSEM_PRIORITY_ENABLE | LK_MONITOR_ENABLE | LK_RWSEM_ENABLE;
    g_current = &t_rt;
    g_jiffies = 5000UL;
    sem.count.v = (long)(RWSEM_READER_BIAS | RWSEM_FLAG_WAITERS);
    g_in_task = false;
    ret = 0;
    lk_rwsem_read_trylock_failed(NULL, &sem, &cnt, &ret);
    assert(ret == 0);
    assert(!sem.wait_lock.held);
    assert(atomic64_read(&rwsem_priority_attempt_count) == 0);
    assert(atomic64_read(&rwsem_priority_bypass_count) == 0);
    assert(g_trylock_cpu.rt_fail == 0 && g_trylock_cpu.ux_fail == 0 && g_trylock_cpu.ot_fail == 0);

    ret = 0;
    lk_rwsem_read_trylock_failed(NULL, &sem, NULL, &ret);
    assert(ret == 0);
    assert(sem.count.v == (long)(RWSEM_READER_BIAS | RWSEM_FLAG_WAITERS));
    assert(atomic64_read(&rwsem_priority_attempt_count) == 0);
    g_in_task = true;
}}

static void test_hybrid_frame_sync_ioctl(void) {{
    struct file f = {{ 0 }};
    struct hybrid_frame_data wr = {{ 0 }}, rd = {{ 0 }};
    int modes[] = {{
        HYBRID_FRAME_PRODUCE,
        HYBRID_FRAME_CONSUME,
        HYBRID_SCHED_FRAME,
        HYBRID_FRAME_VSYNC_APP,
        HYBRID_FRAME_COLORX_DEQUEUE,
        HYBRID_FRAME_COLORX_QUEUE,
        HYBRID_FRAME_INSERT_QUEUE,
    }};
    int expect_ext[] = {{ 1, 0, 1, 0, 0, 1, 1 }};
    int n = (int)(sizeof(modes) / sizeof(modes[0]));
    int total_ext = 0;

    hfs_head = hfs_tail = 0;
    sysctl_epoll_notify = sysctl_hybrid_frame = 0;
    hfs_poll_notify.events = 0;
    g_ext_frame_calls = 0;

    /* Empty read returns -EAGAIN */
    assert(hfs_ioctl(&f, CMD_ID_FRAME_HYBRID_RD, (unsigned long)&rd) == -EAGAIN);

    /* Write mixed modes; verify external frame trigger only on 1, 3, 8, 13 */
    for (int i = 0; i < n; i++) {{
        memset(&wr, 0, sizeof(wr));
        wr.mode = modes[i];
        wr.end = 100 + i;
        wr.payload[0] = (u8)(i + 1);
        assert(hfs_ioctl(&f, CMD_ID_FRAME_HYBRID_WR, (unsigned long)&wr) == 0);
        total_ext += expect_ext[i];
        assert(g_ext_frame_calls == total_ext);
        if (expect_ext[i])
            assert(g_last_ext_buffer == 100 + i);
    }}
    assert(hfs_poll_notify.events == n);
    assert(sysctl_epoll_notify == n && sysctl_hybrid_frame == n);

    /* Read back FIFO; tmp.end must be 0 until the final buffered entry (1) */
    for (int i = 0; i < n; i++) {{
        memset(&rd, 0xff, sizeof(rd));
        assert(hfs_ioctl(&f, CMD_ID_FRAME_HYBRID_RD, (unsigned long)&rd) == 0);
        assert(rd.mode == modes[i]);
        assert(rd.payload[0] == (u8)(i + 1));
        assert(rd.end == (i == n - 1 ? 1 : 0));
    }}
    assert(hfs_ioctl(&f, CMD_ID_FRAME_HYBRID_RD, (unsigned long)&rd) == -EAGAIN);

    /* Ring overflow (> HFS_RING_SIZE) keeps newest 16 and marks only 16th read end=1 */
    for (int i = 0; i < 20; i++) {{
        memset(&wr, 0, sizeof(wr));
        wr.mode = HYBRID_FRAME_COLORX_QUEUE;
        wr.payload[0] = (u8)i;
        assert(hfs_ioctl(&f, CMD_ID_FRAME_HYBRID_WR, (unsigned long)&wr) == 0);
    }}
    for (int i = 0; i < HFS_RING_SIZE; i++) {{
        assert(hfs_ioctl(&f, CMD_ID_FRAME_HYBRID_RD, (unsigned long)&rd) == 0);
        assert(rd.payload[0] == (u8)(i + 4));
        assert(rd.end == (i == HFS_RING_SIZE - 1 ? 1 : 0));
    }}
    assert(hfs_ioctl(&f, CMD_ID_FRAME_HYBRID_RD, (unsigned long)&rd) == -EAGAIN);

    /* CMD_ID_FRAME_HYBRID_WAKE notifies poll without adding to ring */
    int prev_events = hfs_poll_notify.events;
    assert(hfs_ioctl(&f, CMD_ID_FRAME_HYBRID_WAKE, 0) == 0);
    assert(hfs_poll_notify.events == prev_events + 1);
    assert(hfs_ioctl(&f, CMD_ID_FRAME_HYBRID_RD, (unsigned long)&rd) == -EAGAIN);
}}

int main(void) {{
    test_bitmask_non_collision();
    test_jiffies_wrap_and_sub_4ms();
    test_rwsem_priority_bypass();
    test_hybrid_frame_sync_ioctl();
    printf("PASS: test-sm8975-lock-gameopt host C unit suite (all assertions green)\n");
    return 0;
}}
'''

    cc = shutil.which("cc") or shutil.which("clang") or shutil.which("gcc")
    assert cc, "No host C compiler found"
    with tempfile.TemporaryDirectory(prefix="sm8975_lock_gameopt_") as tmp:
        src = Path(tmp) / "test.c"
        exe = Path(tmp) / "test"
        src.write_text(c_src)
        subprocess.run(
            [cc, "-O2", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
             "-o", str(exe), str(src)],
            check=True,
        )
        res = subprocess.run([str(exe)], check=True, capture_output=True, text=True)
        print(res.stdout.strip())


def main() -> None:
    check_static_invariants()
    print("PASS: test-sm8975-lock-gameopt static ABI & stability checks")
    run_host_c_tests()


if __name__ == "__main__":
    main()
