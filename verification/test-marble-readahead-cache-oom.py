#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Exercise the actual readahead order-0 loop with a modeled folio/cache backend."""
import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile

p = argparse.ArgumentParser(description=__doc__)
p.add_argument("before", type=Path)
p.add_argument("after", type=Path)
p.add_argument("pagemap", type=Path, help="Target include/linux/pagemap.h")
args = p.parse_args()
old, new, pagemap = (f.read_text() for f in (args.before, args.after, args.pagemap))


def body(text, declaration):
    match = re.search(re.escape(declaration) + r"[^;{]*\n\{", text)
    assert match, declaration
    end = text.index("\n}", match.end()) + 2
    return text[match.start():end]


common = "\n".join(
    body(text, signature)
    for text, signature in (
        (pagemap, "static inline struct folio *__readahead_folio("),
        (pagemap, "static inline struct folio *readahead_folio("),
        (old, "static void read_pages("),
        (old, "static inline bool readaround_auxiliary("),
        (old, "static inline int readahead_add_folio("),
    )
)
for signature in ("static void read_pages(", "static inline bool readaround_auxiliary(",
                  "static inline int readahead_add_folio("):
    assert body(old, signature) == body(new, signature)

c = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <errno.h>

#define BUG_ON(x) assert(!(x))
#define VM_BUG_ON_FOLIO(x, folio) assert(!(x))
#define unlikely(x) (x)
#define CONFIG_ANDROID_VENDOR_OEM_DATA 1
#define N 40
#define BASE 5
typedef unsigned long gfp_t;
typedef unsigned long pgoff_t;
enum event { MISS, HIT, SHADOW, COLLISION, OTHER_ERR, ALLOC_OOM, INSERT_OOM };
struct folio { unsigned pos, ref; bool locked, workingset, mark; };
struct xarray { struct folio *slot[N]; };
struct readahead_control;
struct address_space_operations {
    void (*read_folio)(void*, struct folio*);
    void (*readahead)(struct readahead_control*);
};
struct address_space { struct xarray i_pages; const struct address_space_operations *a_ops; };
struct file_ra_state { unsigned long size, async_size; };
struct readahead_control {
    struct address_space *mapping;
    struct file_ra_state *ra;
    pgoff_t _index;
    unsigned long _nr_pages, _batch_count;
    bool _workingset;
    unsigned _pflags, android_oem_data1;
    void *file;
};
struct blk_plug { bool running; };
static struct folio slots[N], shadow;
static struct address_space mapping;
static enum event scenario[N];
static unsigned pending, limit, prior_nofs, locks;
struct result {
    uint64_t read_mask, inserted, attempted, dropped, marks, aux, demand_inserted;
    uint64_t alloc_ok, cache_attempts, oom_puts, insert_oom, plugged, psi, oem;
    uint64_t final_index, nr_left, batches_left, size, async_size;
};
static struct result res;

static struct folio *xa_load(const struct xarray *xa, pgoff_t i)
{
    assert(i < N);
    return xa->slot[i];
}

static bool xa_is_value(struct folio *f) { return f == &shadow; }
static bool folio_test_locked(struct folio *f) { return f->locked; }
static unsigned long folio_nr_pages(struct folio *f) { return 1; }
static bool folio_test_workingset(struct folio *f) { return f->workingset; }
static unsigned long readahead_index(struct readahead_control *rac) { return rac->_index; }
static unsigned long readahead_count(struct readahead_control *rac) { return rac->_nr_pages; }
static gfp_t readahead_gfp_mask(struct address_space *m) { return 77; }

static void folio_get(struct folio *f) { assert(f->ref); ++f->ref; }
static void folio_put(struct folio *f)
{
    assert(f->ref);
    --f->ref;
    if (scenario[f->pos] == INSERT_OOM) {
        assert(!f->ref && !f->locked && mapping.i_pages.slot[f->pos] == NULL);
        ++res.oom_puts;
    }
}
static void folio_unlock(struct folio *f) { assert(f->locked); f->locked = false; }
static void folio_set_readahead(struct folio *f) { f->mark = true; res.marks |= 1ULL << f->pos; }

static void filemap_remove_folio(struct folio *f)
{
    assert(f->locked && f->ref >= 2 && mapping.i_pages.slot[f->pos] == f);
    mapping.i_pages.slot[f->pos] = NULL;
    f->ref--;
    res.dropped |= 1ULL << f->pos;
}

static unsigned memalloc_nofs_save(void)
{
    assert(prior_nofs == 9);
    prior_nofs = 1;
    return 9;
}
static void memalloc_nofs_restore(unsigned old)
{
    assert(old == 9 && prior_nofs == 1 && !locks);
    prior_nofs = old;
}
static void filemap_invalidate_lock_shared(struct address_space *m) { assert(prior_nofs == 1 && !locks++); }
static void filemap_invalidate_unlock_shared(struct address_space *m) { assert(locks-- == 1); }

static void trace_android_vh_io_statistics(struct address_space *m, unsigned i, int count, bool ra, bool unused)
{
    assert(count == 1 && ra && !unused && locks == 1);
    pending = i;
    res.attempted |= 1ULL << i;
}
#define trace_android_vh_readahead_add_folio(f, m) ((void)0)
#define trace_android_vh_page_cache_ra_mark(f, pos, i) ((void)0)
#define trace_android_vh_page_cache_ra_unbounded(map, f, vendor) (++res.oem)

static struct folio *filemap_alloc_folio(gfp_t gfp, unsigned order)
{
    assert(gfp == 77 && !order && locks == 1);
    if (scenario[pending] == ALLOC_OOM)
        return NULL;
    struct folio *f = &slots[pending];
    assert(!f->ref && !f->locked);
    f->ref = 1;
    ++res.alloc_ok;
    return f;
}

static int add(struct address_space *m, struct folio *f, pgoff_t index, gfp_t gfp, bool auxiliary)
{
    assert(m == &mapping && gfp == 77 && f->pos == index && f->ref == 1 && !f->locked);
    ++res.cache_attempts;
    switch (scenario[index]) {
    case INSERT_OOM: ++res.insert_oom; return -ENOMEM;
    case COLLISION: return -EEXIST;
    case OTHER_ERR: return -EAGAIN;
    case MISS: case SHADOW: break;
    default: assert(false);
    }
    assert(m->i_pages.slot[index] == NULL || m->i_pages.slot[index] == &shadow);
    res.inserted |= 1ULL << index;
    if (auxiliary)
        res.aux |= 1ULL << index;
    else
        res.demand_inserted |= 1ULL << index;
    m->i_pages.slot[index] = f;
    f->locked = true;
    f->ref++;
    return 0;
}
static int filemap_add_folio(struct address_space *m, struct folio *f, pgoff_t i, gfp_t gfp) { return add(m,f,i,gfp,false); }
static int filemap_add_folio_readaround(struct address_space *m, struct folio *f, pgoff_t i, gfp_t gfp) { return add(m,f,i,gfp,true); }

static void psi_memstall_enter(unsigned *val) { assert(!*val); *val = 1; ++res.psi; }
static void psi_memstall_leave(unsigned *val) { assert(*val); *val = 0; }
static void blk_start_plug(struct blk_plug *p) { p->running = true; ++res.plugged; }
static void blk_finish_plug(struct blk_plug *p) { assert(p->running); p->running = false; }
""" + common + "\n"

signature = "static void page_cache_ra_unbounded_internal("
for tag, src in (("old", old), ("new", new)):
    function = body(src, signature).replace(signature, f"static void run_{tag}(", 1)
    c += function + "\n"

c += r"""
static void did_read(void *unused, struct folio *f)
{
    assert(!(res.read_mask & (1ULL << f->pos)));
    assert(mapping.i_pages.slot[f->pos] == f && f->ref == 1);
    res.read_mask |= 1ULL << f->pos;
    folio_unlock(f);
}

static void driver_readahead(struct readahead_control *rac)
{
    unsigned avail = limit;
    struct folio *f;
    while (avail && (f = readahead_folio(rac))) {
        did_read(NULL, f);
        --avail;
    }
}

static const struct address_space_operations aops_one = {.read_folio = did_read};
static const struct address_space_operations aops_many = {
    .read_folio = did_read, .readahead = driver_readahead
};

static struct result act(bool is_new, unsigned span, unsigned form, int special,
                         unsigned look, unsigned reader, int requested, bool alloc_instead)
{
    memset(&res,0,sizeof(res));
    memset(&mapping,0,sizeof(mapping));
    memset(&slots,0,sizeof(slots));
    locks = 0;
    prior_nofs = 9;
    limit = reader == 1 ? span : 1U;
    mapping.a_ops = reader ? &aops_many : &aops_one;
    for (unsigned j = 0; j < span; ++j) {
        unsigned i = BASE + j;
        unsigned type = (j * 39U + (j >> 1) * 13U + form) % 11;
        slots[i].pos = i;
        slots[i].workingset = type % 2 == 0;
        scenario[i] = type == 5 ? HIT : type == 7 ? SHADOW : type == 3 ?
            COLLISION : type == 8 ? OTHER_ERR : MISS;
        if (special >= 0 && j == (unsigned)special)
            scenario[i] = alloc_instead ? ALLOC_OOM : INSERT_OOM;
        if (form == 7 && ((special < 0 && j == span / 2) ||
                 (special > 0 && j + 1 == (unsigned)special)))
            scenario[i] = ALLOC_OOM;
        if (scenario[i] == HIT) {
            slots[i].ref = 1;
            mapping.i_pages.slot[i] = &slots[i];
        } else if (scenario[i] == SHADOW) {
            mapping.i_pages.slot[i] = &shadow;
        }
    }
    struct file_ra_state ra = { .size = span, .async_size = look };
    struct readahead_control rac = { .mapping = &mapping, .ra = &ra, ._index = BASE };
    pgoff_t demand = BASE + requested;
    if (is_new)
        run_new(&rac, span, look, requested < 0 ? NULL : &demand);
    else
        run_old(&rac, span, look, requested < 0 ? NULL : &demand);

    for (unsigned j = BASE; j < BASE + span; ++j) {
        assert(!slots[j].locked);
        assert(slots[j].ref == (mapping.i_pages.slot[j] == &slots[j]));
    }
    assert(!rac._nr_pages && !rac._batch_count && !rac._pflags && !locks && prior_nofs == 9);
    res.final_index = rac._index;
    res.nr_left = rac._nr_pages;
    res.batches_left = rac._batch_count;
    res.size = ra.size;
    res.async_size = ra.async_size;
    return res;
}

int main(void)
{
    unsigned exercises=0, reaches=0, cuts_suffix=0;
    for (unsigned span=1; span<=16; ++span)
        for (unsigned form=0; form<8; ++form)
            for (unsigned lm=0; lm<4; ++lm)
                for (unsigned reader=0; reader<3; ++reader)
                    for (unsigned dm=0; dm<4; ++dm)
                        for (int special=-1; special<(int) span; ++special) {
                            unsigned look = lm == 0 ? 0 : lm == 1 ? span/3 : lm == 2 ? span-1 : span;
                            int req = dm == 0 ? -1 : dm == 1 ? 0 : dm == 2 ? span/2 : span-1;
                            struct result before = act(false, span, form, special, look, reader, req, false);
                            struct result after = act(true, span, form, special, look, reader, req, false);
                            assert(after.insert_oom == before.insert_oom);
                            if (!before.insert_oom) {
                                assert(!memcmp(&before,&after,sizeof(before)));
                            } else {
                                uint64_t suffix = UINT64_MAX << (BASE + special + 1);
                                assert(after.oom_puts == 1 && !(after.attempted & suffix));
                                assert(!(after.read_mask & suffix));
                                cuts_suffix += !!(before.attempted & suffix);
                                struct result alloc_stop = act(false,span,form,special,look,reader,req,true);
                                assert(after.alloc_ok == alloc_stop.alloc_ok+1);
                                assert(after.cache_attempts == alloc_stop.cache_attempts+1);
                                --after.alloc_ok; --after.cache_attempts;
                                --after.oom_puts; --after.insert_oom;
                                /* Prefix submitted, driver cleanup and ownership identical to the native allocation stop. */
                                assert(!memcmp(&after,&alloc_stop,sizeof(after)));
                                ++reaches;
                            }
                            ++exercises;
                        }
    printf("comparisons=%u insert_oom_reached=%u optional_suffix_skipped=%u\n",exercises,reaches,cuts_suffix);
    assert(exercises == 58368 && reaches && cuts_suffix);
    return 0;
}
"""
with tempfile.TemporaryDirectory(prefix="marble-readahead-") as t:
    source, binary = Path(t) / "ra.c", Path(t) / "ra"
    source.write_text(c)
    subprocess.run(
        [os.environ.get("CC", "cc"), "-std=gnu11", "-O2", "-Wall", "-Wextra",
         "-Wno-unused-parameter", "-Wno-sign-compare", "-Werror", "-fsanitize=undefined",
         "-fno-sanitize-recover=all", str(source), "-o", str(binary)], check=True,
    )
    subprocess.run([str(binary)], check=True)
