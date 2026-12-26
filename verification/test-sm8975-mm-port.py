#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Host-side static & C unit verification for SM8975 -> Marble 6.6 Slice 3 (MM/ZRAM/kcompressd/uxmem)."""
from __future__ import annotations

import os
from pathlib import Path
import re
import subprocess
import tempfile

REPO = Path(__file__).resolve().parents[1]
OSVELTE_C = REPO / "kernel-overlay/mm/oplus_mm/oplus_bsp_mm_osvelte.c"
UXMEM_C = REPO / "kernel-overlay/mm/oplus_mm/oplus_bsp_uxmem_opt.c"
RECLAIM_EXT_C = REPO / "kernel-overlay/mm/oplus_mm_ext/oplus_bsp_mm_reclaim_ext.c"
KCOMP_C = REPO / "kernel-overlay/drivers/block/zram/hybridswap/kcompressd.c"
SWAP_PATCH = REPO / "patches/kernel/marble-sm8975-mm-swappiness.patch"
SOURCES_SH = REPO / "ci/marble-sources.sh"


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
    osv = OSVELTE_C.read_text()
    uxm = UXMEM_C.read_text()
    rec = RECLAIM_EXT_C.read_text()
    kcmp = KCOMP_C.read_text()
    patch = SWAP_PATCH.read_text()
    src_sh = SOURCES_SH.read_text()

    # Zero static percpu in all 4 C files + patch
    for name, txt in (
        ("oplus_bsp_mm_osvelte.c", osv),
        ("oplus_bsp_uxmem_opt.c", uxm),
        ("oplus_bsp_mm_reclaim_ext.c", rec),
        ("kcompressd.c", kcmp),
        ("marble-sm8975-mm-swappiness.patch", patch),
    ):
        assert "DEFINE_PER_CPU" not in txt, f"Forbidden static DEFINE_PER_CPU in {name}"
        assert "DECLARE_PER_CPU" not in txt, f"Forbidden static DECLARE_PER_CPU in {name}"

    # D2-A: mm_osvelte v0.3.12 + dynamic osv_kt_show + atomic-safe DMA-BUF dedup
    assert "#define OSVELTE_MAJOR\t\t0" in osv
    assert "#define OSVELTE_MINOR\t\t3" in osv
    assert "#define OSVELTE_PATCH_NUM\t12" in osv
    assert "marble_osvelte_notify_scene(" in osv
    assert "if (hdr.private_data == MM_SCENE_CAMERA_PREOPEN)\n\t\t\treturn 0;" not in osv
    assert "ShmemSwapped:" not in osv
    assert "android_vh_meminfo_proc_show" not in osv
    assert 'seq_printf(m, "%-16s\\t%-8s\\t%-8s\\n", "comm", "pid", "cpus");' in osv
    assert "if (!(p->flags & PF_KTHREAD))" in osv
    for prefix in (
        '"bp_prefill"',
        '"bp_camera"',
        '"hybridswapd"',
        '"ux_page_pool_"',
        '"oom_reaper"',
        '"kswapd"',
        '"kcompactd"',
        '"kshrink_slabd"',
        '"kshrink_lruvecd"',
        '"kcompressd"',
    ):
        assert prefix in osv, f"Missing kthread prefix {prefix} in oplus_bsp_mm_osvelte.c"
    # Atomic safety: never allocate inside osv_fd_cb / osv_dmabuf_seen or while holding task_lock()
    for fn_sig in ("static bool osv_dmabuf_seen(", "static int osv_fd_cb("):
        body = extract_func(osv, fn_sig)
        for alloc_fn in ("kmalloc", "kzalloc", "kcalloc", "kvcalloc", "kvmalloc", "vmalloc"):
            assert alloc_fn not in body, f"Forbidden allocation {alloc_fn} inside atomic {fn_sig}"
    for lock_block in re.findall(r"task_lock\([^)]*\);.*?task_unlock\([^)]*\);", osv, re.S):
        for alloc_fn in ("kmalloc", "kzalloc", "kcalloc", "kvcalloc", "kvmalloc", "vmalloc"):
            assert alloc_fn not in lock_block, f"Forbidden allocation {alloc_fn} under task_lock()"
    assert 'proc_create_data("bg_kthread", 0660, osv_proc_root, &osv_kt_ops, (void *)0UL)' in osv
    assert 'proc_create_data("kswapd_like_kthread", 0660, osv_proc_root, &osv_kt_ops, (void *)1UL)' in osv

    # D2-B: marble-sm8975-mm-swappiness.patch + oplus_bsp_mm_reclaim_ext.c
    touched_files = re.findall(r"^diff --git a/(\S+) b/(\S+)$", patch, re.M)
    assert touched_files == [
        ("mm/oplus_reclaim.c", "mm/oplus_reclaim.c"),
        ("mm/oplus_reclaim.h", "mm/oplus_reclaim.h"),
    ], f"Unexpected files in patch: {touched_files}"
    assert "+int oplus_swapd_swappiness __read_mostly = 200;" in patch
    assert "+EXPORT_SYMBOL_GPL(oplus_swapd_swappiness);" in patch
    assert "+extern int oplus_swapd_swappiness;" in patch
    assert "-\t\treturn -EOPNOTSUPP;" in patch
    assert "+\t\tWRITE_ONCE(oplus_swapd_swappiness, val);" in patch
    assert "swapd_swappiness: %d" in patch
    assert "kswapd_swappiness: %d" in patch
    assert "free_zram_is_ok" not in patch and "zram" not in patch.lower()

    # Exact wiring in ci/marble-sources.sh right after marble-optfix28-wifi-core.patch
    assert (
        'git -C src apply "$repo/patches/kernel/marble-optfix28-wifi-core.patch"\n'
        'git -C src apply "$repo/patches/kernel/marble-sm8975-mm-swappiness.patch"'
    ) in src_sh

    assert "marble_balance_anon_file_reclaim" not in rec
    assert "#if IS_ENABLED(CONFIG_OPLUS_HYBRIDSWAP)" in rec
    assert "extern bool free_zram_is_ok(void);" in rec
    assert 'MODULE_SOFTDEP("pre: oplus_bsp_sched_assist oplus_bsp_mm_osvelte zram");' in rec
    assert "if (!free_swap_is_ok() || !free_zram_is_ok())" in rec
    assert 'strncmp(current->comm, "hybridswapd:"' in rec
    assert "*swappiness = READ_ONCE(oplus_swapd_swappiness);" in rec
    assert "#ifdef CONFIG_PSI\n\t\t   current->in_memstall &&\n#endif" in rec
    assert "READ_ONCE(current->in_memstall)" not in rec
    assert "MSA_IM_SF" in rec
    assert 'proc_create("dynamic_direct_swappiness",\n\t\t\t\t\t\t    0660, oplus_mem_proc_dir,' in rec
    assert "proc_set_user(dyn_direct_swap_entry, GLOBAL_ROOT_UID,\n\t\t\t\t      KGIDT_INIT(1000));" in rec
    assert "proc_remove(dyn_direct_swap_entry);" in rec

    # D2-C: kcompressd fs_bio_set.bio_pool resize(1024) + kcompressd_debug alias
    assert "#define KCOMP_BIO_POOL_MIN_NR\t\t1024" in kcmp
    assert "mempool_resize(&fs_bio_set.bio_pool,\n\t\t\t\t\t\t  KCOMP_BIO_POOL_MIN_NR)" in kcmp
    assert "kcomp_saved_bio_pool_min_nr" in kcmp
    assert "mempool_resize(&fs_bio_set.bio_pool,\n\t\t\t\t       kcomp_saved_bio_pool_min_nr);" in kcmp
    assert 'proc_create_single("kcompressd_debug", 0444,' in kcmp
    assert "proc_remove(kcomp_debug_entry);" in kcmp
    # Preserve OptFix27 typed kfifo & PM quiesce invariants
    assert "DECLARE_KFIFO_PTR(fifo, struct kcomp_work);" in kcmp
    assert "static unsigned int nr_kcompressd = 4;" in kcmp
    assert "#define KCOMP_DEFAULT_QUEUE_SIZE\t2048U" in kcmp
    assert "register_pm_notifier(&kcomp_pm_nb)" in kcmp
    assert "set_freezable(" not in kcmp
    assert re.search(r"flags\s*\|=.*PF_KSWAPD", kcmp) is None

    # D2-D: uxmem_opt 3-int write compat + OptFix26/27 guards
    assert "UX_MT_MAX_HIGH_ORDER0" in uxm and "UX_MT_MAX_HIGH_ORDER1" in uxm
    assert 'sscanf(str, "%d %d %d %c", &mt, &h0, &h1, &trailing) == 3' in uxm
    assert "if (mt < 0 || mt >= POOL_MT_SIZE || h0 < 0 || h1 < 0)" in uxm
    assert 'proc_create("ux_page_pool", 0660, oplus_mem_proc_dir, &ux_proc_ops)' in uxm
    assert "proc_set_user(ux_proc_entry, GLOBAL_ROOT_UID, KGIDT_INIT(1000));" in uxm
    assert "ux_normal_zone_above_high()" in uxm
    assert "atomic_inc(&ux_shrinking);" in uxm
    assert "UX_SHRINK_BACKOFF_MS" in uxm
    assert "MM_SCENE_DISPLAY_OFF" in uxm
    assert "oplus_uxmem_pool_shrinker" in uxm


def run_host_c_tests() -> None:
    osv = OSVELTE_C.read_text()
    uxm = UXMEM_C.read_text()
    rec = RECLAIM_EXT_C.read_text()

    # Extract exact production definitions & functions
    osv_ver_defs = "\n".join(
        re.findall(r"^#define OSVELTE_(?:MAJOR|MINOR|PATCH_NUM|VERSION)\s+.*$", osv, re.M)
    )
    proc_ms_struct = re.search(r"struct proc_ms \{.*?\};", osv, re.S).group(0)
    proc_pid_ms_struct = re.search(r"struct proc_pid_ms \{.*?\};", osv, re.S).group(0)
    osv_fd_ctx_struct = re.search(r"#define OSV_DMABUF_DEDUP_MAX\s+\d+U\n\nstruct osv_fd_ctx \{.*?\};", osv, re.S).group(0)
    osv_dmabuf_seen_fn = extract_func(osv, "static bool osv_dmabuf_seen(")
    osv_fd_cb_fn = extract_func(osv, "static int osv_fd_cb(")
    osv_bg_arr = re.search(r"static const char \* const osv_bg_kt_prefixes\[\] = \{.*?\};", osv, re.S).group(0)
    osv_ks_arr = re.search(r"static const char \* const osv_ks_kt_prefixes\[\] = \{.*?\};", osv, re.S).group(0)
    osv_kt_match_fn = extract_func(osv, "static bool osv_kt_comm_match(")
    osv_pid_seen_fn = extract_func(osv, "static bool osv_pid_seen(")

    ux_parse_fn = extract_func(uxm, "static int ux_parse_pool_write(")
    parse_dds_fn = extract_func(rec, "static int parse_dyn_direct_swap(")
    task_im_sf_fn = extract_func(rec, "static bool task_is_im_sf(")
    task_direct_prot_fn = extract_func(rec, "static bool task_is_direct_swap_protected(")
    vh_tune_swap_fn = extract_func(rec, "static void vh_tune_swappiness(")
    vh_throttle_fn = extract_func(rec, "static void vh_throttle_direct_reclaim_bypass(")

    c_code = f"""
#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint8_t u8;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int64_t s64;
typedef uint32_t uid_t;
typedef int32_t pid_t;

#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define TASK_COMM_LEN 16
#define PAGE_SHIFT 12
#define SZ_16M (16UL << 20)
#define SZ_32M (32UL << 20)
#define SZ_64M (64UL << 20)
#define SZ_128M (128UL << 20)
#define SZ_512M (512UL << 20)
#define MAX_SWAPPINESS 200
#define MAX_RT_PRIO 100
#define PF_MEMALLOC 0x00000800U
#define PF_KTHREAD 0x00200000U
#define PF_EXITING 0x00000004U
#define CONFIG_PSI 1
#define BIT(n) (1U << (n))
#define MSA_IM_SF BIT(1)
#define MM_SCENE_CAMERA 1
#define READ_ONCE(x) (x)
#define WRITE_ONCE(x, v) ((x) = (v))
#define clamp(val, lo, hi) ((val) < (lo) ? (lo) : ((val) > (hi) ? (hi) : (val)))

/* ---- 1. mm_osvelte ABI, kthread comm match, DMA-BUF FD dedup ---- */
{osv_ver_defs}
#define PROC_MS_NR_FDS 0x800
#define PROC_MS_ASHMEM 0x1000
#define PROC_MS_DMABUF 0x2000
{proc_ms_struct}
{proc_pid_ms_struct}

struct dma_buf {{ size_t size; }};
struct marble_ashmem_area {{ size_t size; }};
struct file {{ int kind; void *private_data; }};
static bool is_dma_buf_file(struct file *f) {{ return f->kind == 1; }}
static bool is_ashmem_file(struct file *f) {{ return f->kind == 2; }}

{osv_fd_ctx_struct}
{osv_dmabuf_seen_fn}
{osv_fd_cb_fn}
{osv_bg_arr}
{osv_ks_arr}
{osv_kt_match_fn}
{osv_pid_seen_fn}

/* ---- 2. uxmem_opt 3-int / 2-int parser ---- */
#define POOL_MT_SIZE 2
#define UX_MT_MAX_HIGH_ORDER0 (SZ_64M >> PAGE_SHIFT)
#define UX_MT_MAX_HIGH_ORDER1 ((SZ_16M >> PAGE_SHIFT) >> 1)
{ux_parse_fn}

/* ---- 3. zram_opt / oplus_bsp_mm_reclaim_ext ---- */
typedef struct {{ s64 counter; }} atomic64_t;
static inline void atomic64_inc(atomic64_t *v) {{ v->counter++; }}
static inline s64 atomic64_read(const atomic64_t *v) {{ return v->counter; }}

struct dynamic_direct_swap_cfg {{
    unsigned int swappiness;
    unsigned int threshold_mb;
}};

struct walt_task_struct {{
    u32 sa_generation;
    u32 sa_im;
}};
struct task_struct {{
    char comm[TASK_COMM_LEN];
    unsigned int flags;
    unsigned in_memstall:1;
    int prio;
    bool is_fg_ux;
    void *reclaim_state, *mm;
    struct walt_task_struct wts;
}};
static struct {{ u32 generation; }} marble_sa = {{ .generation = 7 }};
static struct task_struct *current_mock;
#define current current_mock
static inline struct walt_task_struct *marble_sa_wts(struct task_struct *p) {{ return &p->wts; }}
static inline bool marble_sa_current(const struct walt_task_struct *w) {{ return w->sa_generation == marble_sa.generation; }}
static bool task_is_fg_ux(struct task_struct *p) {{ return p && p->is_fg_ux; }}

enum {{ NR_ACTIVE_FILE = 0, NR_INACTIVE_FILE = 1 }};
static unsigned long mock_node_pages[2];
static unsigned long global_node_page_state(int idx) {{ return mock_node_pages[idx]; }}

static bool mock_free_swap_ok = true;
static bool mock_free_zram_ok = true;
static bool mock_is_kswapd = false;
static bool mock_cam_scene = false;
static int sysctl_marble_kswapd_swappiness = 160;
static int oplus_direct_swappiness = 40;
static int oplus_swapd_swappiness = 200;
static struct dynamic_direct_swap_cfg mock_dcfg;
static atomic64_t zram_swap_zeroed = {{ 0 }};
static atomic64_t zram_throttle_bypassed = {{ 0 }};

static bool free_swap_is_ok(void) {{ return mock_free_swap_ok; }}
static bool free_zram_is_ok(void) {{ return mock_free_zram_ok; }}
static bool current_is_kswapd(void) {{ return mock_is_kswapd; }}
static bool marble_osvelte_test_scene(int s) {{ (void)s; return mock_cam_scene; }}
static int oplus_kswapd_swappiness(int base) {{ return base + 10; }}
static struct dynamic_direct_swap_cfg read_dyn_direct_swap(void) {{ return mock_dcfg; }}

{parse_dds_fn}
{task_im_sf_fn}
{task_direct_prot_fn}
{vh_tune_swap_fn}
{vh_throttle_fn}

int main(void) {{
    /* 1. mm_osvelte version & exact userspace ioctl struct ABI */
    assert(OSVELTE_VERSION == 3);
    assert(OSVELTE_PATCH_NUM == 12);
    assert(sizeof(struct proc_ms) == 84);
    assert(sizeof(struct proc_pid_ms) == 92);

    /* 2. osv_kt_comm_match (including 15-char kernel-truncated comms) & dedup */
    const char *bg_yes[] = {{ "bp_prefill_came", "bp_prefill_camera", "bp_camera",
                              "hybridswapd:0", "ux_page_pool_fi", "ux_page_pool_fillthread" }};
    for (size_t i = 0; i < ARRAY_SIZE(bg_yes); i++) {{
        assert(osv_kt_comm_match(bg_yes[i], false));
        assert(!osv_kt_comm_match(bg_yes[i], true));
    }}
    const char *ks_yes[] = {{ "oom_reaper", "kswapd0", "kcompactd0", "kshrink_slabd",
                              "kshrink_lruvecd", "kcompressd:0", "kcompressd:3" }};
    for (size_t i = 0; i < ARRAY_SIZE(ks_yes); i++) {{
        assert(osv_kt_comm_match(ks_yes[i], true));
        assert(!osv_kt_comm_match(ks_yes[i], false));
    }}
    assert(!osv_kt_comm_match("kworker/0:1", false));
    assert(!osv_kt_comm_match("kworker/0:1", true));
    assert(!osv_kt_comm_match("my_kswapd0", true));
    assert(!osv_kt_comm_match("init", false));

    pid_t seen_pids[4] = {{ 11, 22, 33, 44 }};
    assert(osv_pid_seen(seen_pids, 4, 22));
    assert(!osv_pid_seen(seen_pids, 4, 55));

    /* 3. Atomic-safe DMA-BUF FD dedup */
    struct dma_buf db1 = {{ .size = 4UL << 20 }};
    struct dma_buf db2 = {{ .size = 8UL << 20 }};
    struct marble_ashmem_area asma = {{ .size = 2UL << 20 }};
    struct file files[] = {{
        {{ .kind = 1, .private_data = &db1 }},
        {{ .kind = 1, .private_data = &db1 }},
        {{ .kind = 1, .private_data = &db2 }},
        {{ .kind = 1, .private_data = &db1 }},
        {{ .kind = 1, .private_data = &db2 }},
        {{ .kind = 2, .private_data = &asma }},
        {{ .kind = 0, .private_data = NULL }},
    }};
    const struct dma_buf *dedup_buf[OSV_DMABUF_DEDUP_MAX] = {{ 0 }};
    struct osv_fd_ctx fctx = {{
        .flags = PROC_MS_NR_FDS | PROC_MS_ASHMEM | PROC_MS_DMABUF,
        .seen_dmabufs = dedup_buf,
        .seen_cap = OSV_DMABUF_DEDUP_MAX,
    }};
    for (unsigned i = 0; i < ARRAY_SIZE(files); i++)
        assert(osv_fd_cb(&fctx, &files[i], i) == 0);
    assert(fctx.nr_fds == 7);
    assert(fctx.dmabuf_bytes == (12UL << 20));
    assert(fctx.ashmem_bytes == (2UL << 20));
    assert(fctx.seen_nr == 2);

    /* Cap saturation safety: > OSV_DMABUF_DEDUP_MAX distinct dma_bufs never overflows */
    struct dma_buf many[OSV_DMABUF_DEDUP_MAX + 16];
    struct osv_fd_ctx cap_ctx = {{
        .flags = PROC_MS_DMABUF,
        .seen_dmabufs = dedup_buf,
        .seen_cap = OSV_DMABUF_DEDUP_MAX,
    }};
    for (unsigned i = 0; i < ARRAY_SIZE(many); i++) {{
        many[i].size = 4096;
        struct file f = {{ .kind = 1, .private_data = &many[i] }};
        assert(osv_fd_cb(&cap_ctx, &f, i) == 0);
    }}
    assert(cap_ctx.seen_nr == OSV_DMABUF_DEDUP_MAX);
    assert(cap_ctx.dmabuf_bytes == (u64)ARRAY_SIZE(many) * 4096ULL);
    /* Re-visiting first entry is still deduped */
    struct file dup0 = {{ .kind = 1, .private_data = &many[0] }};
    assert(osv_fd_cb(&cap_ctx, &dup0, 999) == 0);
    assert(cap_ctx.dmabuf_bytes == (u64)ARRAY_SIZE(many) * 4096ULL);

    /* Null dedup buffer degrades safely without crashing */
    struct osv_fd_ctx null_ctx = {{ .flags = PROC_MS_DMABUF }};
    assert(osv_fd_cb(&null_ctx, &files[0], 0) == 0);
    assert(null_ctx.dmabuf_bytes == (4UL << 20));

    /* 4. uxmem_opt 3-int vs 2-int write parsing */
    int mt = -9, h0 = -9, h1 = -9;
    assert(ux_parse_pool_write("1 16384 2048", &mt, &h0, &h1) == 3);
    assert(mt == 1 && h0 == 16384 && h1 == 2048);
    /* Clamping oversized SM8975 values to Marble safe caps */
    assert(ux_parse_pool_write("0 81920 16384", &mt, &h0, &h1) == 3);
    assert(mt == 0 && h0 == (int)UX_MT_MAX_HIGH_ORDER0 && h1 == (int)UX_MT_MAX_HIGH_ORDER1);
    /* Invalid migratetype must fail (NOT fall back to 2-int!) */
    assert(ux_parse_pool_write("-1 8192 1024", &mt, &h0, &h1) == -EINVAL);
    assert(ux_parse_pool_write("2 8192 1024", &mt, &h0, &h1) == -EINVAL);
    assert(ux_parse_pool_write("0 -1 1024", &mt, &h0, &h1) == -EINVAL);
    assert(ux_parse_pool_write("1 1024 -2", &mt, &h0, &h1) == -EINVAL);
    /* 2-int fallback */
    assert(ux_parse_pool_write("24576 4096", &mt, &h0, &h1) == 2);
    assert(mt == -1 && h0 == 24576 && h1 == 4096);
    assert(ux_parse_pool_write("999999 999999", &mt, &h0, &h1) == 2);
    assert(h0 == (int)(SZ_128M >> PAGE_SHIFT) && h1 == (int)(SZ_32M >> PAGE_SHIFT));
    /* Malformed / trailing tokens */
    assert(ux_parse_pool_write("1 2 3 4", &mt, &h0, &h1) == -EINVAL);
    assert(ux_parse_pool_write("1 2 foo", &mt, &h0, &h1) == -EINVAL);
    assert(ux_parse_pool_write("1", &mt, &h0, &h1) == -EINVAL);

    /* 5. dynamic_direct_swappiness parser & vh_tune_swappiness & MSA_IM_SF bypass */
    unsigned int ds = 999, dt = 999;
    assert(parse_dyn_direct_swap("0 256", &ds, &dt) == 0 && ds == 0 && dt == 256);
    assert(parse_dyn_direct_swap("200 512", &ds, &dt) == 0 && ds == 200 && dt == 512);
    assert(parse_dyn_direct_swap("-1 256", &ds, &dt) == -EINVAL);
    assert(parse_dyn_direct_swap("201 256", &ds, &dt) == -EINVAL);
    assert(parse_dyn_direct_swap("10 -1", &ds, &dt) == -EINVAL);
    assert(parse_dyn_direct_swap("10 256 junk", &ds, &dt) == -EINVAL);
    assert(parse_dyn_direct_swap("10", &ds, &dt) == -EINVAL);

    struct task_struct t_bg = {{ .comm = "bg_app", .prio = 120, .is_fg_ux = false, .wts = {{ .sa_generation = 7, .sa_im = 0 }} }};
    struct task_struct t_sf = {{ .comm = "surfaceflinger", .prio = 120, .is_fg_ux = false, .wts = {{ .sa_generation = 7, .sa_im = MSA_IM_SF }} }};
    struct task_struct t_sf_stale = {{ .comm = "stale_sf", .prio = 120, .is_fg_ux = false, .wts = {{ .sa_generation = 6, .sa_im = MSA_IM_SF }} }};
    struct task_struct t_ux = {{ .comm = "ui_thread", .prio = 120, .is_fg_ux = true, .wts = {{ .sa_generation = 7, .sa_im = 0 }} }};
    struct task_struct t_hyb = {{ .comm = "hybridswapd:0", .prio = 120, .is_fg_ux = false, .wts = {{ .sa_generation = 7, .sa_im = 0 }} }};
    struct task_struct t_memalloc = {{ .comm = "sf_memalloc", .flags = PF_MEMALLOC, .prio = 120, .is_fg_ux = true, .wts = {{ .sa_generation = 7, .sa_im = MSA_IM_SF }} }};

    /* 5a. free_zram_is_ok() == false forces swappiness=0 */
    int sw = 60;
    current_mock = &t_bg;
    mock_free_swap_ok = true;
    mock_free_zram_ok = false;
    vh_tune_swappiness(NULL, &sw);
    assert(sw == 0 && atomic64_read(&zram_swap_zeroed) == 1);
    mock_free_zram_ok = true;

    /* 5b. hybridswapd:0 receives oplus_swapd_swappiness */
    current_mock = &t_hyb;
    oplus_swapd_swappiness = 185;
    sw = 60;
    vh_tune_swappiness(NULL, &sw);
    assert(sw == 185);

    /* 5c. kswapd receives oplus_kswapd_swappiness(sysctl_marble_kswapd_swappiness) */
    mock_is_kswapd = true;
    sw = 60;
    vh_tune_swappiness(NULL, &sw);
    assert(sw == 170);
    mock_is_kswapd = false;

    /* 5d. dynamic_direct_swappiness protects UX & MSA_IM_SF when NR_INACTIVE_FILE >= threshold_mb << 8 */
    mock_dcfg.swappiness = 0;
    mock_dcfg.threshold_mb = 256;
    mock_node_pages[NR_ACTIVE_FILE] = 300UL << 8;
    mock_node_pages[NR_INACTIVE_FILE] = 256UL << 8;

    /* __perform_reclaim sets PF_MEMALLOC + psi_memstall_enter(), then try_to_free_pages installs sc. */
    struct task_struct *scanning[] = {{ &t_sf, &t_ux, &t_bg, &t_sf_stale }};
    for (size_t i = 0; i < ARRAY_SIZE(scanning); i++) {{
        scanning[i]->flags |= PF_MEMALLOC;
        scanning[i]->in_memstall = 1;
        scanning[i]->reclaim_state = scanning[i];
        scanning[i]->mm = scanning[i];
    }}
    current_mock = &t_sf;
    sw = 60;
    vh_tune_swappiness(NULL, &sw);
    assert(sw == 0);

    current_mock = &t_ux;
    sw = 60;
    vh_tune_swappiness(NULL, &sw);
    assert(sw == 0);

    /* Background task and stale-generation SF are NOT protected by dynamic_direct_swappiness */
    current_mock = &t_bg;
    sw = 60;
    vh_tune_swappiness(NULL, &sw);
    assert(sw == oplus_direct_swappiness);

    current_mock = &t_sf_stale;
    sw = 60;
    vh_tune_swappiness(NULL, &sw);
    assert(sw == oplus_direct_swappiness);

    /* Below inactive file threshold -> falls back to direct_swappiness when total file > 512 MiB */
    mock_node_pages[NR_ACTIVE_FILE] = 400UL << 8;
    mock_node_pages[NR_INACTIVE_FILE] = (256UL << 8) - 1;
    current_mock = &t_sf;
    sw = 60;
    vh_tune_swappiness(NULL, &sw);
    assert(sw == oplus_direct_swappiness);

    /* Proactive memory.reclaim / lru_gen (reclaim_state != NULL, in_memstall == 0)
     * must preserve explicit proactive swappiness (e.g. 200 or 1) unchanged.
     */
    mock_node_pages[NR_INACTIVE_FILE] = 512UL << 8;
    struct task_struct t_proactive_ux = {{
        .comm = "CachedAppOpt",
        .flags = PF_MEMALLOC,
        .in_memstall = 0,
        .prio = 120,
        .is_fg_ux = true,
        .wts = {{ .sa_generation = 7, .sa_im = 0 }},
    }};
    t_proactive_ux.reclaim_state = &t_proactive_ux;
    t_proactive_ux.mm = &t_proactive_ux;
    current_mock = &t_proactive_ux;
    sw = 200;
    vh_tune_swappiness(NULL, &sw);
    assert(sw == 200);

    struct task_struct t_proactive_bg = t_proactive_ux;
    t_proactive_bg.is_fg_ux = false;
    t_proactive_bg.flags = 0;
    current_mock = &t_proactive_bg;
    sw = 200;
    vh_tune_swappiness(NULL, &sw);
    assert(sw == 200);
    sw = 1;
    vh_tune_swappiness(NULL, &sw);
    assert(sw == 1);

    /* PF_MEMALLOC by itself is not a direct reclaim scan. */
    current_mock = &t_memalloc;
    t_memalloc.mm = &t_memalloc;
    t_memalloc.in_memstall = 1;
    sw = 60;
    vh_tune_swappiness(NULL, &sw);
    assert(sw == 60);
    t_memalloc.reclaim_state = &t_memalloc;
    t_memalloc.flags |= PF_KTHREAD;
    vh_tune_swappiness(NULL, &sw);
    assert(sw == 60);
    t_memalloc.flags = PF_MEMALLOC | PF_EXITING;
    vh_tune_swappiness(NULL, &sw);
    assert(sw == 60);

    /* 5e. vh_throttle_direct_reclaim_bypass honors MSA_IM_SF with live generation only */
    bool bypass = false;
    current_mock = &t_bg;
    vh_throttle_direct_reclaim_bypass(NULL, &bypass);
    assert(!bypass);
    current_mock = &t_sf_stale;
    vh_throttle_direct_reclaim_bypass(NULL, &bypass);
    assert(!bypass);
    current_mock = &t_sf;
    vh_throttle_direct_reclaim_bypass(NULL, &bypass);
    assert(bypass && atomic64_read(&zram_throttle_bypassed) == 1);

    /* 6. kcompressd mempool_resize(1024) save/restore invariant model */
    {{
        int bio_pool_min_nr = 2;
        int saved_min_nr = 0;
        const int target_min_nr = 1024;
        /* Normal grow: 2 -> 1024, saves 2, restores 2 on exit */
        if (bio_pool_min_nr > 0 && bio_pool_min_nr < target_min_nr) {{
            saved_min_nr = bio_pool_min_nr;
            bio_pool_min_nr = target_min_nr;
        }}
        assert(bio_pool_min_nr == 1024 && saved_min_nr == 2);
        if (saved_min_nr > 0 && bio_pool_min_nr == target_min_nr) {{
            bio_pool_min_nr = saved_min_nr;
            saved_min_nr = 0;
        }}
        assert(bio_pool_min_nr == 2 && saved_min_nr == 0);

        /* Third-party growth (1024 -> 2048): exit must NOT clobber 2048 back down to 2 */
        saved_min_nr = 2;
        bio_pool_min_nr = 2048;
        if (saved_min_nr > 0) {{
            if (bio_pool_min_nr == target_min_nr)
                bio_pool_min_nr = saved_min_nr;
            saved_min_nr = 0;
        }}
        assert(bio_pool_min_nr == 2048 && saved_min_nr == 0);
    }}

    puts("Slice 3 host C verification PASSED (osvelte v0.3 ABI/kthread/dedup, uxmem 3-int, zram_opt dynamic_direct+swapd+MSA_IM_SF, kcompressd bio_pool)");
    return 0;
}}
"""

    with tempfile.TemporaryDirectory(prefix="sm8975-mm-port-") as tmp:
        src = Path(tmp) / "test_mm.c"
        exe = Path(tmp) / "test_mm"
        src.write_text(c_code)
        subprocess.run(
            [
                os.environ.get("CC", "cc"),
                "-std=gnu11",
                "-O2",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-Wno-unused-parameter",
                "-o",
                str(exe),
                str(src),
            ],
            check=True,
        )
        subprocess.run([str(exe)], check=True)

        # Also verify Port's exact awk parser extracts PIDs from osv_kt_show format!
        sample = (
            f"{'comm':<16}\t{'pid':<8}\t{'cpus':<8}\n"
            f"{'bp_camera':<16}\t{142:<8}\t0-3\n"
            f"{'bp_prefill_came':<16}\t{143:<8}\t0-3\n"
            f"{'hybridswapd:0':<16}\t{198:<8}\t0-3\n"
            f"{'ux_page_pool_fi':<16}\t{205:<8}\t0-3\n"
        )
        sample_file = Path(tmp) / "bg_kthread"
        sample_file.write_text(sample)
        out = subprocess.check_output(
            ["awk", "NR>1 && $2 ~ /^[0-9]+$/ {print $2}", str(sample_file)],
            text=True,
        ).splitlines()
        assert out == ["142", "143", "198", "205"], f"Unexpected awk parse: {out}"


if __name__ == "__main__":
    check_static_invariants()
    run_host_c_tests()
    print("test-sm8975-mm-port.py: ALL PASS")
