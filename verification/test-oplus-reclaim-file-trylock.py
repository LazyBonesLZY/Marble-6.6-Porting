#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Verify the production reclaim branch and file rmap walk with a lock model."""
import pathlib
import re
import subprocess
import sys
import tempfile

kernel = pathlib.Path(sys.argv[1]).resolve()
patch = pathlib.Path(__file__).resolve().parents[1] / "patches/kernel/oplus-marble-reclaim-file-trylock.patch"
files = ("mm/vmscan.c", "mm/rmap.c", "include/linux/rmap.h")
new = {p: (kernel / p).read_text() for p in files}


def func(source, name, alias=None):
    start = re.search(r"(?m)^(?:static )?\w+ " + name + r"\([^;{}]*\)\n\{", source)
    if not start:
        raise ValueError(name)
    body = source[start.start():source.index("\n}", start.end()) + 2] + "\n"
    return body.replace(name + "(", alias + "(", 1) if alias else body


def reclaim_block(source, name):
    start = source.index("/*\n\t\t * The folio is mapped into the page tables")
    body = source[source.index("\t\tif (folio_mapped(folio))", start):source.index(
        "\n\t\t/*", source.index("\t\tif (folio_mapped(folio))", start))]
    return f"""
static int {name}(struct folio *folio, struct reclaim_stat *stat,
                     bool try_rmap, bool ignore_references)
{{
    bool dirty = folio->dirty, writeback = folio->writeback;
    (void)dirty; (void)writeback;
    unsigned nr_pages = folio->large ? 4 : 1;
{body}
    return CONTINUE;
activate_locked:
    return ACTIVATE;
""" + ("keep_locked:\n    return KEEP;\n" if "goto keep_locked;" in body else "") + "}\n"


pre = r"""
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#define READ_ONCE(x) (x)
#define IS_ENABLED(x) (x)
#define likely(x) (x)
#define unlikely(x) (x)
#define DEF_PRIORITY 12
#define __GFP_DIRECT_RECLAIM 1U
#define __GFP_FS 2U
#define PF_KTHREAD 4U
#define PF_USER_WORKER 8U
#define BIT(n) (1U << (n))
typedef unsigned gfp_t;
typedef unsigned long pgoff_t;

enum ttu_flags {
    TTU_SPLIT_HUGE_PMD = 4, TTU_SYNC = 16, TTU_BATCH_FLUSH = 64, TTU_RMAP_LOCKED = 128,
};
enum result { CONTINUE, KEEP, ACTIVATE };
enum outcome { OPEN, BUSY, MAPPED, CONCURRENT_UNMAP, VENDOR_SKIP, NUM_OUTCOMES };

struct scan_control {
    int order, priority;
    gfp_t gfp_mask;
    unsigned nr_to_reclaim;
    bool may_unmap, memcg_full_walk, force_deactivate, memcg_low_reclaim,
         hibernation_mode, proactive, target_mem_cgroup;
};
struct simulated_task { unsigned flags; } task;
#define current (&task)
static bool has_mmu, kswapd, vendor_lock, vendor_result, vendor_post;
#define CONFIG_MMU has_mmu
static int sysctl_marble_reclaim_file_trylock;
#define current_is_kswapd() kswapd
#define trace_android_vh_do_folio_trylock_enabled() vendor_lock
#define trace_android_vh_get_folio_trylock_result_enabled() vendor_result
#define trace_android_vh_handle_trylock_failed_folio_enabled() vendor_post

struct address_space { int i_mmap_rwsem, i_mmap; };
struct vm_area_struct { int unused; };
struct page { int unused; };
struct anon_vma { int unused; };
struct folio {
    bool mapped, swap, anon, large, pmd, dirty, writeback;
    struct address_space mapping;
    struct page page;
};
struct reclaim_stat { unsigned nr_unmap_fail, nr_lazyfree_fail; };
struct rmap_walk_control {
    void *arg;
    bool try_lock, contended;
    bool (*rmap_one)(struct folio *, struct vm_area_struct *, unsigned long, void *);
    int (*done)(struct folio *);
    struct anon_vma *(*anon_lock)(struct folio *, struct rmap_walk_control *);
    bool (*invalid_vma)(struct vm_area_struct *, void *);
};
struct signals {
    int try_reads, waits, unlocks, pte_walks, marks, flags;
    struct reclaim_stat reclaim;
    int action;
    bool mapped;
};
static struct signals s;
static struct vm_area_struct vma_one;
static struct folio *examined;
static int outcome;
static bool lock_held;
#define folio_mapped(f) ((f)->mapped)
#define folio_test_swapbacked(f) ((f)->swap)
#define folio_test_anon(f) ((f)->anon)
#define folio_test_large(f) ((f)->large)
#define folio_test_pmd_mappable(f) ((f)->pmd)
#define folio_test_locked(f) ((void)(f), true)
#define folio_pgoff(f) ((void)(f), 0)
#define folio_nr_pages(f) ((f)->large ? 4 : 1)
#define folio_mapping(f) (&(f)->mapping)
#define trace_android_vh_folio_trylock_set(f) ((void)(f), ++s.marks)
#define EFAULT 14UL
#define VM_BUG_ON_FOLIO(c, f) ((void)(c), (void)(f))
#define VM_BUG_ON_VMA(c, v) ((void)(c), (void)(v))
#define cond_resched() ((void)0)
#define vma_address(p, v) ((void)(p), (void)(v), 1)
#define vma_interval_tree_foreach(v, map, lo, hi) \
    for ((void)(map), (void)(lo), (void)(hi), v = &vma_one; v; v = NULL)

static void trace_android_vh_do_folio_trylock(struct folio *f, int *sem,
                                               bool *got, bool *skip)
{
    *got = false;
    *skip = outcome == VENDOR_SKIP && vendor_lock;
}
static bool i_mmap_trylock_read(struct address_space *mapping)
{
    ++s.try_reads;
    if (outcome == CONCURRENT_UNMAP)
        examined->mapped = false;
    return lock_held = outcome != BUSY && outcome != CONCURRENT_UNMAP;
}
static void i_mmap_lock_read(struct address_space *mapping)
{
    ++s.waits;
    lock_held = true;
}
static void i_mmap_unlock_read(struct address_space *mapping)
{
    if (!lock_held)
        abort();
    ++s.unlocks;
    lock_held = false;
}
static bool try_to_unmap_one(struct folio *f, struct vm_area_struct *vma,
                             unsigned long address, void *arg)
{
    if (!lock_held)
        abort();
    s.flags = (int)(unsigned long)arg;
    ++s.pte_walks;
    if (outcome != MAPPED)
        f->mapped = false;
    else if (f->anon)
        f->swap = true;
    return true;
}
static int folio_not_mapped(struct folio *f) { return !f->mapped; }
static struct anon_vma *folio_lock_anon_vma_read(struct folio *f,
                                                struct rmap_walk_control *rwc)
{
    abort();  /* The modeled rmap implementation is the existing file walker. */
}
"""
walk = r"""
static void rmap_walk(struct folio *f, struct rmap_walk_control *rwc)
{
    rmap_walk_file(f, rwc, false);
}
static void rmap_walk_locked(struct folio *f, struct rmap_walk_control *rwc)
{
    lock_held = true;
    rmap_walk_file(f, rwc, true);
    lock_held = false;
}
"""
main = r"""
static const unsigned non_cgroup_bits = BIT(12);
static unsigned contexts(void)
{
    unsigned enabled = 0;
    for (unsigned mask = 0; mask < BIT(20); ++mask) {
        has_mmu = !(mask & BIT(0));
        sysctl_marble_reclaim_file_trylock = !(mask & BIT(1));
        bool ignore = mask & BIT(2);
        struct scan_control sc = {
            .may_unmap = !(mask & BIT(3)), .order = !!(mask & BIT(4)),
            .priority = (mask & BIT(5)) ? DEF_PRIORITY - 1 : DEF_PRIORITY,
            .nr_to_reclaim = !(mask & BIT(6)) ? 32 : 0,
            .memcg_full_walk = mask & BIT(7), .force_deactivate = mask & BIT(8),
            .memcg_low_reclaim = mask & BIT(9), .hibernation_mode = mask & BIT(10),
            .proactive = mask & BIT(11), .target_mem_cgroup = mask & BIT(12),
            .gfp_mask = ((mask & BIT(16)) ? 0 : __GFP_DIRECT_RECLAIM) |
                        ((mask & BIT(17)) ? 0 : __GFP_FS),
        };
        kswapd = mask & BIT(13);
        task.flags = ((mask & BIT(14)) ? PF_KTHREAD : 0) |
                     ((mask & BIT(15)) ? PF_USER_WORKER : 0);
        vendor_lock = mask & BIT(18);
        vendor_result = mask & BIT(19);
        for (unsigned post = 0; post < 2; ++post) {
            vendor_post = post;
            unsigned relevant = TEST_MEMCG ? mask : mask & ~non_cgroup_bits;
            bool ok = marble_reclaim_trylock_rmap(&sc, ignore);
            if (ok != (!relevant && !post))
                abort();
            enabled += ok;
        }
    }
    return enabled;
}

static struct signals run(struct folio f, bool patch, bool try_rmap, bool ignore)
{
    s = (struct signals){0};
    examined = &f;
    lock_held = false;
    s.action = patch ? after(&f, &s.reclaim, try_rmap, ignore) :
                       before(&f, &s.reclaim, try_rmap, ignore);
    s.mapped = f.mapped;
    if (lock_held)
        abort();
    examined = NULL;
    return s;
}

static bool same(struct signals a, struct signals b)
{
    return a.try_reads == b.try_reads && a.waits == b.waits &&
           a.unlocks == b.unlocks && a.pte_walks == b.pte_walks &&
           a.marks == b.marks && a.flags == b.flags &&
           a.reclaim.nr_unmap_fail == b.reclaim.nr_unmap_fail &&
           a.reclaim.nr_lazyfree_fail == b.reclaim.nr_lazyfree_fail &&
           a.action == b.action && a.mapped == b.mapped;
}
int main(void)
{
    unsigned eligible = contexts(), n = 0, deferred = 0, raced = 0;
    for (unsigned bits = 0; bits < BIT(7); bits++)
    for (unsigned scope = 0; scope < 2; scope++)
    for (unsigned ignore = 0; ignore < 2; ignore++)
    for (outcome = 0; outcome < NUM_OUTCOMES; outcome++) {
        struct folio f = {
            .mapped = bits & BIT(0), .swap = bits & BIT(1), .anon = bits & BIT(2),
            .large = bits & BIT(3), .pmd = (bits & BIT(3)) && (bits & BIT(4)),
            .dirty = bits & BIT(5), .writeback = bits & BIT(6),
        };
        vendor_lock = outcome == VENDOR_SKIP;
        bool try_rmap = scope && !ignore && !vendor_lock;
        bool trylock = try_rmap && f.mapped && !(bits & (BIT(1) | BIT(2) | BIT(3) | BIT(5) | BIT(6)));
        struct signals old = run(f, false, false, ignore);
        struct signals now = run(f, true, try_rmap, ignore);
        if (trylock && (outcome == BUSY || outcome == CONCURRENT_UNMAP)) {
            bool still_mapped = outcome == BUSY;
            if (old.waits != 1 || old.pte_walks != 1 || old.unlocks != 1 ||
                now.try_reads != 1 || now.waits || now.unlocks || now.pte_walks ||
                now.marks != old.marks || now.reclaim.nr_lazyfree_fail ||
                now.reclaim.nr_unmap_fail != still_mapped ||
                now.mapped != still_mapped ||
                now.action != (still_mapped ? KEEP : CONTINUE))
                abort();
            deferred += still_mapped;
            raced += !still_mapped;
        } else if (!same(old, now)) {
            abort();
        }
        ++n;
    }

    struct folio lock_owned = {.mapped = true};
    s = (struct signals){0};
    outcome = OPEN;
    try_to_unmap(&lock_owned, TTU_RMAP_LOCKED | TTU_SYNC);
    if (s.try_reads || s.waits || s.unlocks || s.pte_walks != 1 ||
        s.flags != (TTU_RMAP_LOCKED | TTU_SYNC) || lock_owned.mapped)
        abort();
    printf("MEMCG=%d: %u reclaim contexts, %u permitted; %u file-rmap snapshots, "
           "%u deferred and %u concurrent unmaps\n",
           TEST_MEMCG, BIT(21), eligible, n, deferred, raced);
    return !(deferred && raced);
}
"""
# The stock caller still checks folio_mapped, and the batch flush is unchanged.
for anchor in ("folio_unlock(folio);\nkeep:", "try_to_unmap_flush();"):
    assert anchor in new["mm/vmscan.c"]

with tempfile.TemporaryDirectory() as directory:
    work = pathlib.Path(directory)
    for name, text in new.items():
        p = work / name
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(text)
    subprocess.run(["git", "apply", "-R", str(patch)], cwd=work, check=True)
    stock_vm = (work / "mm/vmscan.c").read_text()
    stock_rm = (work / "mm/rmap.c").read_text()
    vmscan, rmap = new["mm/vmscan.c"], new["mm/rmap.c"]
    assert func(rmap, "rmap_walk_file") == func(stock_rm, "rmap_walk_file")
    vm_gates = re.findall(r"static bool cgroup_reclaim\(struct scan_control \*sc\)\n\{.*?\n\}", vmscan, re.S)
    assert len(vm_gates) == 2
    code = (
        pre + "#if TEST_MEMCG\n" + vm_gates[0] + "\n#else\n" + vm_gates[1] + "\n#endif\n" +
        func(vmscan, "marble_reclaim_trylock_rmap") +
        func(rmap, "rmap_walk_file") + walk +
        func(stock_rm, "try_to_unmap", "stock_try_to_unmap") +
        func(rmap, "__try_to_unmap") + func(rmap, "try_to_unmap") +
        func(rmap, "try_to_unmap_rmap_trylock") +
        reclaim_block(stock_vm, "before").replace("try_to_unmap(folio, flags);",
                                                 "stock_try_to_unmap(folio, flags);") +
        reclaim_block(vmscan, "after") + main
    )
    for memcg in (0, 1):
        executable = work / "policy"
        subprocess.run(["cc", "-O2", "-Wall", "-Wextra", "-Werror",
                        "-Wno-unused-parameter", "-Wno-int-to-pointer-cast",
                        "-fsanitize=undefined", "-fno-sanitize-recover=all",
                        f"-DTEST_MEMCG={memcg}", "-x", "c", "-", "-o", str(executable)],
                       input=code, text=True, check=True)
        subprocess.run([str(executable)], check=True)
