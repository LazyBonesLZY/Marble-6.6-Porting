#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Exercise production readahead and LRU dispatch with in-memory kernel stubs."""
import pathlib
import re
import subprocess
import sys
import tempfile

src = pathlib.Path(sys.argv[1]) / "mm"

def extract(file, name):
    text = (src / file).read_text()
    match = re.search(r"(?m)^(?:(?:static|inline) )*(?:int|bool|void) " + name + r"\([^;{}]+?\)\n\{", text)
    if not match:
        raise ValueError(f"Missing definition {file}:{name}")
    return text[match.start():text.index("\n}", match.end()) + 2] + "\n"

stubs = r"""
#include <stdbool.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <assert.h>
typedef unsigned long pgoff_t;
typedef long loff_t;
typedef unsigned gfp_t;
struct inode { unsigned long size; };
struct address_space { struct inode *host; int i_pages; bool large; };
struct folio {
    pgoff_t index;
    unsigned long nr;
    bool locked, active, unevictable, workingset, referenced;
};
struct file_ra_state { unsigned long size, async_size; };
struct readahead_control {
    struct address_space *mapping;
    struct file_ra_state *ra;
    pgoff_t _index;
    unsigned long _nr_pages;
    bool _workingset;
};
struct folio_batch { int unused; };
static struct { int lock; struct folio_batch lru_add; } cpu_fbatches;
static struct { unsigned flags; } test_task;
#define current (&test_task)
#define PF_MEMALLOC 1
#define __GFP_WRITE 2
#define CONFIG_64BIT 1
#define PG_oem_reserved_5 0
#define set_bit(bit,ptr) ((void)(bit), (void)(ptr))
#define folio_flags(f,n) ((void)(f), (void)(n), (unsigned long *)0)
#define IS_ERR(f) (!(f))
#define filemap_get_folio(m,i) ((void)(m), (void)(i), (struct folio *)0)
#define PAGE_SHIFT 12
#define MAX_PAGECACHE_ORDER 5
#define ENOMEM 12
#define unlikely(x) (x)
#define READ_ONCE(x) (x)
#define min(a,b) ((a) < (b) ? (a) : (b))
#define round_down(x,a) ((x) & ~((a)-1))
#define __ffs(x) __builtin_ctzl(x)
#define folio_nr_pages(f) ((f)->nr)
#define folio_test_active(f) ((f)->active)
#define folio_test_unevictable(f) ((f)->unevictable)
#define folio_test_referenced(f) ((f)->referenced)
#define folio_test_workingset(f) ((f)->workingset)
#define folio_test_lru(f) (false)
#define folio_set_active(f) ((f)->active = true)
#define folio_set_readahead(f) ((void)(f))
#define folio_get(f) ((void)(f))
#define folio_put(f) ((void)(f))
#define local_lock(p) ((void)(p))
#define local_unlock(p) ((void)(p))
#define this_cpu_ptr(p) (p)
#define VM_BUG_ON_FOLIO(c,f) assert(!(c))
#define WARN_ON_ONCE(c) assert(!(c))
#define __folio_set_locked(f) ((f)->locked = true)
#define __folio_clear_locked(f) ((f)->locked = false)
#define i_size_read(i) ((i)->size)
#define readahead_index(r) ((r)->_index)
#define mapping_large_folio_support(m) ((m)->large)
#define memalloc_nofs_save() (0U)
#define memalloc_nofs_restore(x) ((void)(x))
#define filemap_invalidate_lock_shared(m) ((void)(m))
#define filemap_invalidate_unlock_shared(m) ((void)(m))
#define trace_android_vh_io_statistics(...) ((void)0)
#define trace_android_vh_readahead_add_folio(...) ((void)0)
#define trace_android_vh_page_cache_ra_mark(...) ((void)0)
#define trace_android_vh_refault_filemap_add_folio(...) ((void)0)
#define trace_android_vh_filemap_adjust_folio_flags(...) ((void)0)
#define trace_android_vh_folio_add_lru(...) ((void)0)
#define trace_android_vh_page_cache_ra_order_bypass(r,ra,o,gfp,b) (*(b) = order_bypass)
#define trace_android_vh_folio_add_lru_folio_activate(f,b) (*(b) = vendor_bypass)
static struct folio storage[64];
static unsigned nalloc, mmap_mask, active_mask;
static bool marble_mglru_demand_readaround, mglru, recency, hot, referenced;
static bool vendor_bypass, order_bypass, forbid_large, locked_page, cached;
#define lru_gen_enabled() (mglru)
#define lru_gen_in_fault() (recency)
#define xa_is_value(x) (false)
static struct folio *xa_load(int *xa, pgoff_t i) {
    (void)xa;
    return cached && i == 18 ? storage : NULL;
}
static gfp_t readahead_gfp_mask(struct address_space *m) { (void)m; return 0; }
static struct folio *filemap_alloc_folio(gfp_t gfp, unsigned order) {
    (void)gfp;
    assert(nalloc < 64);
    storage[nalloc] = (struct folio){ .nr = 1UL << order,
        .referenced = referenced, .unevictable = locked_page };
    return &storage[nalloc++];
}
static int __filemap_add_folio(struct address_space *mapping,
        struct folio *folio, pgoff_t index, gfp_t gfp, void **shadow) {
    (void)mapping; (void)gfp;
    if (forbid_large && folio->nr > 1)
        return -17;
    folio->index = index;
    if (hot)
        *shadow = folio;
    return 0;
}
static void __filemap_remove_folio(struct folio *f, void *shadow) {
    (void)f; (void)shadow; abort();
}
static void workingset_refault(struct folio *f, void *shadow) {
    assert(shadow == f); f->workingset = true;
}
static void lru_add_fn(void) {}
static void folio_batch_add_and_move(struct folio_batch *b,
                struct folio *f, void (*fn)(void)) {
    (void)b; (void)fn;
    assert(f->index >= 16 && f->index + f->nr <= 24);
    unsigned int span = ((1U << f->nr) - 1) << (f->index - 16);
    mmap_mask |= span;
    if (f->active)
        active_mask |= span;
}
static void read_pages(struct readahead_control *r) {
    r->_index += r->_nr_pages;
    r->_nr_pages = 0;
    r->_workingset = false;
}
"""

main = r"""
int main(void) {
    unsigned cases = 0, changed = 0;
    for (unsigned state=0; state < (1u << 9); state++)
    for (unsigned method=0; method < 4; method++)
    for (pgoff_t demand=15; demand<=24; demand++)
    for (unsigned wrapper=0; wrapper<3; wrapper++) {
        // 0=ordered (4-page folio), 1=folio sizes unsupported,
        // 2=large insertion failed, 3=vendor requests base-page fallback.
        struct inode inode = { 24UL << PAGE_SHIFT };
        struct address_space mapping = { &inode, 0, method != 1 };
        struct file_ra_state ra = { 8, 2 };
        struct readahead_control r = { .mapping = &mapping, .ra = &ra, ._index = 16 };
        forbid_large = method == 2;
        order_bypass = method == 3;
        marble_mglru_demand_readaround = state & 1;
        mglru = state & 2;
        recency = state & 4;
        hot = state & 8;
        referenced = state & 16;
        vendor_bypass = state & 32;
        locked_page = state & 64;
        test_task.flags = state & 128 ? PF_MEMALLOC : 0;
        // A hole already occupied in the base-page path.
        cached = (state & 256) && method;
        unsigned keep = cached ? 0xfbu : 0xffu;
        unsigned wanted = 0;
        bool opt = wrapper == 0 && marble_mglru_demand_readaround;
        mmap_mask=active_mask=nalloc=0;
        if (wrapper==0) page_cache_ra_mmap_readaround(&r, &ra, demand);
        if (wrapper==1) page_cache_ra_order(&r, &ra, 0);
        if (wrapper==2) { cached = state & 256; keep = cached ? 0xfbu : 0xffu;
                          page_cache_ra_unbounded(&r, 8, 2); }
        if (mglru && recency && !vendor_bypass && !locked_page && !test_task.flags) {
            if (!opt || hot || referenced)
                wanted = keep;
            else if (demand >= 16 && demand < 24) {
                bool big = !method && wrapper!=2;
                wanted = (big ? 15u << (demand < 20 ? 0 : 4) :
                                1u << (demand - 16)) & keep;
            }
        }
        if (mmap_mask!=keep || active_mask!=wanted || r._nr_pages) {
            fprintf(stderr,"state=%u mode=%u demand=%lu wrapper=%u: added=%x/%x active=%x/%x\n",
                    state,method,demand,wrapper,mmap_mask,keep,active_mask,wanted);
            return 1;
        }
        changed += opt && wanted != keep && mglru && recency &&
                   !vendor_bypass && !locked_page && !test_task.flags;
        cases++;
    }
    pgoff_t max=ULONG_MAX;
    assert(!readaround_auxiliary(max-3, 4, &max));
    assert(readaround_auxiliary(0, 4, &max));
    assert(!readaround_auxiliary(max, 1, NULL));
    printf("%u read-around path cases, %u intentional admission changes; bounds passed\n",
           cases, changed);
    return !changed;
}
"""

names = {
    "swap.c": ("folio_add_lru_context", "folio_add_lru", "folio_add_lru_readaround"),
    "filemap.c": ("filemap_add_folio_lru", "filemap_add_folio", "filemap_add_folio_readaround"),
    "readahead.c": ("readaround_auxiliary", "readahead_add_folio",
                    "page_cache_ra_unbounded_internal", "page_cache_ra_unbounded",
                    "do_page_cache_ra", "ra_alloc_folio", "page_cache_ra_order_internal",
                    "page_cache_ra_order", "page_cache_ra_mmap_readaround"),
}
with tempfile.TemporaryDirectory() as d:
    exe = pathlib.Path(d) / "test"
    code = stubs + "".join(extract(f, n) for f, funcs in names.items() for n in funcs) + main
    subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Wno-sign-compare", "-Werror", "-O2",
                    "-x", "c", "-", "-o", str(exe)], input=code, text=True, check=True)
    subprocess.run([str(exe)], check=True)

