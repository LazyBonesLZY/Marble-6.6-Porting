#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Compare actual pre/post-patch readahead functions with modeled I/O."""
from pathlib import Path
import re
import subprocess
import sys
import tempfile

src = Path(sys.argv[1]).resolve()
patch = (Path(sys.argv[2]) if len(sys.argv) > 2 else
         Path(__file__).resolve().parents[1] / "patches/kernel/oplus-buffered-interleave-pressure.patch").resolve()
after = (src / "mm/readahead.c").read_text()
filemap = (src / "mm/filemap.c").read_text()
assert re.search(r"static int filemap_readahead\(.*?page_cache_async_ra_buffered\(", filemap, re.S)
assert "page_cache_async_ra(&ractl, folio, ra->ra_pages);" in filemap
assert after.count("EXPORT_SYMBOL_GPL(page_cache_async_ra);") == 1
assert "EXPORT_SYMBOL_GPL(page_cache_async_ra_buffered);" not in after
assert "vfs_fadvise(f.file, offset, count, POSIX_FADV_WILLNEED);" in after


def extract(source, name):
    match = re.search(r"(?m)^(?:static )?(?:unsigned long|void)\s+" +
                      re.escape(name) + r"\([^;{}]*\)\n\{", source)
    if not match:
        raise ValueError(f"cannot extract {name}")
    return source[match.start():source.index("\n}", match.end()) + 2] + "\n"


support = r"""
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#define min(a,b) ((a) < (b) ? (a) : (b))
#define max(a,b) ((a) > (b) ? (a) : (b))
#define READ_ONCE(x) (x)
#define PAGE_SHIFT 12
#define round_down(x,a) ((x) & ~((typeof(x))(a)-1))
#define FMODE_RANDOM 1U
#define PF_KTHREAD 1U
#define PF_MEMALLOC 2U
#define PF_MEMALLOC_NOIO 4U
#define PF_MEMALLOC_NOFS 8U
#define IOPRIO_CLASS_RT 1
#define IOPRIO_PRIO_CLASS(x) ((x) >> 13)
#define NR_FREE_PAGES 0
typedef unsigned long pgoff_t;

struct backing_dev_info { unsigned long io_pages; };
struct inode { unsigned i_mode; struct backing_dev_info *bdi; };
struct file { unsigned f_mode; struct inode *inode; };
struct address_space { struct inode *host; bool large; };
struct file_ra_state { unsigned long ra_pages, start, size, async_size; long long prev_pos; };
struct readahead_control {
    struct address_space *mapping;
    struct file *file;
    struct file_ra_state *ra;
    pgoff_t _index;
};
struct folio { unsigned int order; bool writeback, marker; };
struct sim_task { unsigned flags; bool rt, dl; int nice, io_class; };
static struct sim_task task;
#define current (&task)
#define rt_task(p) ((p)->rt)
#define dl_task(p) ((p)->dl)
#define task_nice(p) ((p)->nice)
#define get_current_ioprio() (task.io_class << 13)
#define global_zone_page_state(type) free_pages
#define inode_to_bdi(inode) ((inode)->bdi)
#define file_inode(file) ((file)->inode)
#define mapping_large_folio_support(mapping) ((mapping)->large)
#define readahead_index(ractl) ((ractl)->_index)
#define folio_order(folio) ((folio)->order)
#define folio_test_writeback(folio) ((folio)->writeback)
#define folio_clear_readahead(folio) ((folio)->marker = false)
#define blk_cgroup_congested() congested
#define rcu_read_lock() (obs.lock_count++)
#define rcu_read_unlock() (obs.unlock_count++)

static unsigned long totalreserve_pages = 64, free_pages;
static bool marble_pressure_buffered_readahead, congested, saw_vendor_trace;
enum scenario { INTERLEAVE, STEADY, FIRST, NO_HOLE, FAR_HOLE, CACHED_HISTORY };
enum context {
    REGULAR, RANDOM, LARGE_MAPPING, BIG_MARKER, NONREGULAR, NO_FILE,
    KTHREAD, RECLAIM, NOIO, NOFS, REALTIME, DEADLINE, NEGATIVE_NICE,
    REALTIME_IO, WRITEBACK, CONGESTED, DISABLED_RA
};
enum entry { BUFFERED, EXPORTED_ASYNC, SYNC };
enum vendor { NO_VENDOR, VENDOR_PRESENT, VENDOR_LEFT, VENDOR_JOINED, VENDOR_TUNED };
static enum scenario sc;
static enum vendor vendor;
static unsigned long hole_delta;
struct recorded {
    unsigned long start, size, async_size, index, marker;
    unsigned long trace_read, vendor_trace, vendor_input, vendor_output;
    unsigned long lock_count, unlock_count, lookups, search_start, search_max;
    unsigned long call_forced, call_direct, call_ra, submit_size, submit_async, order;
};
static struct recorded obs;

static unsigned long roundup_pow_of_two(unsigned long x)
{
    unsigned long n = 1;
    while (n < x)
        n <<= 1;
    return n;
}

static pgoff_t page_cache_next_miss(struct address_space *mapping, pgoff_t start,
                                  unsigned long max_pages)
{
    obs.lookups++; obs.search_start = start; obs.search_max = max_pages;
    if (sc == NO_HOLE)
        return 0;
    if (sc == FAR_HOLE)
        return start + max_pages;
    return start + hole_delta - 1;
}

static bool try_context_readahead(struct address_space *mapping,
                                  struct file_ra_state *ra, pgoff_t index,
                                  unsigned long req_size, unsigned long max_pages)
{
    if (sc != CACHED_HISTORY)
        return false;
    ra->start = index;
    ra->size = min(max_pages, req_size + 2);
    ra->async_size = min(2UL, ra->size);
    return true;
}

static bool trace_android_vh_ra_tuning_max_page_enabled(void)
{
    return vendor == VENDOR_PRESENT ||
           (vendor == VENDOR_LEFT && !saw_vendor_trace) ||
           (vendor == VENDOR_JOINED && saw_vendor_trace);
}

static void trace_android_vh_ra_tuning_max_page(struct readahead_control *ractl,
                                               unsigned long *max)
{
    obs.vendor_trace++; obs.vendor_input = *max;
    if (vendor == VENDOR_TUNED)
        *max = *max > 3 ? *max / 2 : *max + 1;
    obs.vendor_output = *max; saw_vendor_trace = true;
}

static void trace_android_vh_page_cache_read(struct inode *inode, pgoff_t i,
                                           unsigned long n)
{
    obs.trace_read++;
}

static void do_page_cache_ra(struct readahead_control *ractl, unsigned long n,
                            unsigned long async, bool force, const pgoff_t *idx)
{
    obs.call_direct++;
    obs.submit_size = n; obs.submit_async = async;
}

static void force_page_cache_ra(struct readahead_control *ractl, unsigned long n)
{
    obs.call_forced++;
    obs.submit_size = n;
}

static void page_cache_ra_order(struct readahead_control *ractl,
                                struct file_ra_state *ra, unsigned int order)
{
    obs.call_ra++; obs.order = order;
    obs.submit_size = ra->size; obs.submit_async = ra->async_size;
}
"""

matrix = r"""
static struct recorded run(bool stock, bool enabled, enum entry path,
                           enum scenario scenario, enum context context,
                           unsigned long max_pages, unsigned long request,
                           unsigned pressure, enum vendor hook, unsigned delta)
{
    struct backing_dev_info bdi = {.io_pages = 512};
    struct inode inode = {.i_mode = context == NONREGULAR ? S_IFBLK : S_IFREG, .bdi = &bdi};
    struct file file = {.f_mode = context == RANDOM ? FMODE_RANDOM : 0, .inode = &inode};
    struct address_space mapping = {.host = &inode, .large = context == LARGE_MAPPING};
    struct file_ra_state ra = {
        .ra_pages = context == DISABLED_RA ? 0 : max_pages,
        .start = 9, .size = 12, .async_size = 5, .prev_pos = 2 << PAGE_SHIFT
    };
    struct folio folio = {
        .order = context == BIG_MARKER && path != SYNC ? 2 : 0,
        .writeback = context == WRITEBACK, .marker = true
    };
    struct readahead_control ractl = {
        .mapping = &mapping, .file = context == NO_FILE ? NULL : &file, .ra = &ra,
        ._index = scenario == FIRST ? 0 : scenario == STEADY ?
            round_down(ra.start + ra.size - ra.async_size, 1UL << folio.order) : 110
    };
    obs = (struct recorded){0};
    task = (struct sim_task){0};
    marble_pressure_buffered_readahead = enabled;
    congested = context == CONGESTED;
    free_pages = 63 + pressure;
    sc = scenario; vendor = hook; hole_delta = delta; saw_vendor_trace = false;
    if (context == KTHREAD) task.flags = PF_KTHREAD;
    if (context == RECLAIM) task.flags = PF_MEMALLOC;
    if (context == NOIO) task.flags = PF_MEMALLOC_NOIO;
    if (context == NOFS) task.flags = PF_MEMALLOC_NOFS;
    task.rt = context == REALTIME; task.dl = context == DEADLINE;
    task.nice = context == NEGATIVE_NICE ? -1 : 0;
    task.io_class = context == REALTIME_IO ? IOPRIO_CLASS_RT : 0;
    if (stock) {
        if (path == SYNC)
            stock_sync(&ractl, request);
        else
            stock_async(&ractl, &folio, request);
    } else {
        if (path == SYNC)
            page_cache_sync_ra(&ractl, request);
        else if (path == BUFFERED)
            page_cache_async_ra_buffered(&ractl, &folio, request);
        else
            page_cache_async_ra(&ractl, &folio, request);
    }
    obs.start = ra.start; obs.size = ra.size; obs.async_size = ra.async_size;
    obs.index = ractl._index; obs.marker = folio.marker;
    return obs;
}

int main(void)
{
    static const unsigned caps[] = {0, 1, 2, 8, 16, 64, 256};
    static const unsigned reqs[] = {1, 2, 3, 4, 7, 8, 16, 32, 64, 128, 192};
    static const unsigned deltas[] = {1, 4, 16, 45};
    unsigned long cases = 0, trims = 0;
    for (int a = BUFFERED; a <= SYNC; a++)
    for (int b = INTERLEAVE; b <= CACHED_HISTORY; b++)
    for (int c = REGULAR; c <= DISABLED_RA; c++)
    for (unsigned d = 0; d < sizeof(caps)/sizeof(caps[0]); d++)
    for (unsigned e = 0; e < sizeof(reqs)/sizeof(reqs[0]); e++)
    for (unsigned f = 0; f < 3; f++)
    for (int g = NO_VENDOR; g <= VENDOR_TUNED; g++)
    for (unsigned h = 0; h < sizeof(deltas)/sizeof(deltas[0]); h++) {
        struct recorded old = run(true, false, a, b, c, caps[d], reqs[e], f, g, deltas[h]);
        struct recorded off = run(false, false, a, b, c, caps[d], reqs[e], f, g, deltas[h]);
        struct recorded on = run(false, true, a, b, c, caps[d], reqs[e], f, g, deltas[h]);
        if (memcmp(&old, &off, sizeof(old))) {
            fprintf(stderr, "disabled differs: %d %d %d cap=%u req=%u p=%u vendor=%d gap=%u\n",
                    a, b, c, caps[d], reqs[e], f, g, deltas[h]);
            return 1;
        }
        if (a == BUFFERED && c == REGULAR && f == 0 && g == NO_VENDOR &&
            old.lookups == 1 && old.call_ra == 1 && old.size > reqs[e]) {
            unsigned long cap = max((unsigned long)reqs[e], old.vendor_output / 2);
            unsigned long trim = min(old.size, cap);
            assert(old.size == old.async_size && old.size == old.submit_size);
            assert(trim >= reqs[e]);
            if (trim < old.size)
                trims++;
            old.size = old.async_size = old.submit_size = old.submit_async = trim;
        }
        if (memcmp(&old, &on, sizeof(old))) {
            fprintf(stderr, "enabled differs beyond intended async extent: %d %d %d cap=%u req=%u p=%u vendor=%d gap=%u\n",
                    a, b, c, caps[d], reqs[e], f, g, deltas[h]);
            return 2;
        }
        cases++;
    }
    assert(trims);
    printf("%lu paired native/off/on cases, %lu speculative-window reductions only\n", cases, trims);
}
"""

with tempfile.TemporaryDirectory(prefix="marble-ra-") as temp:
    t = Path(temp)
    (t / "mm").mkdir()
    (t / "mm/readahead.c").write_text(after)
    subprocess.run(["git", "apply", "--reverse", "--include=mm/readahead.c", str(patch)],
                   cwd=t, check=True)
    before = (t / "mm/readahead.c").read_text()
    helpers = ["get_init_ra_size", "get_next_ra_size"]
    assert all(extract(before, x) == extract(after, x) for x in helpers)
    stock = "".join(extract(before, n) for n in [
        "ondemand_readahead", "page_cache_sync_ra", "page_cache_async_ra"
    ])
    for old, new in [
        ("ondemand_readahead", "stock_ondemand"),
        ("page_cache_sync_ra", "stock_sync"),
        ("page_cache_async_ra", "stock_async"),
    ]:
        stock = re.sub(r"\b" + old + r"\b", new, stock)
    adapted = "".join(extract(after, n) for n in [
        "marble_interleaved_ra_size", "ondemand_readahead",
        "page_cache_sync_ra", "page_cache_async_ra_common",
        "page_cache_async_ra", "page_cache_async_ra_buffered"
    ])
    c = t / "check.c"
    c.write_text(support + "".join(extract(after, x) for x in helpers) +
                 stock + adapted + matrix)
    subprocess.run(["cc", "-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror",
                    "-Wno-unused-parameter", "-fsanitize=undefined",
                    "-fno-sanitize-recover=all", str(c), "-o", str(t / "check")], check=True)
    subprocess.run([str(t / "check")], check=True)
