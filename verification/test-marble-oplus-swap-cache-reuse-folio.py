#!/usr/bin/env python3
"""Run the exact old/new swap function on synthetic, non-kernel swap events."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

FIXTURE = r'''
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
typedef unsigned long swp_entry_t;
typedef unsigned int gfp_t;
#define GFP_RECLAIM_MASK 3
struct swap_info_struct { int test; };
struct vm_area_struct { int test; };
struct folio;
struct page { struct folio *folio; bool cached_tail; };
struct folio {
	struct page page, tail;
	unsigned int refs;
	bool locked, swapbacked, charged, inserted;
};
enum exit_mode { FRESH, PUBLISHED, EMPTY, GONE, CHARGE_FAIL, CACHE_FAIL };
struct scenario {
	unsigned int collisions, wait_mode;
	enum exit_mode mode;
	bool device, slot_cache, shadow, oom;
};
struct semantic {
	unsigned int lookups, guards, prepares, hooks, waits, pin_gets, pin_puts;
	unsigned int charge, cancel, add, uncharge, refault, lru, release, unlock;
	unsigned int kind; /* 0 error; 1 existing tail page; 2 new head page */
	unsigned int allocated;
};
struct stats {
	struct semantic path;
	unsigned int attempts, available, dropped, held_in_wait, max_live;
};
typedef struct page *(*read_fn)(swp_entry_t, gfp_t, struct vm_area_struct *,
				unsigned long, bool *);
static struct scenario plan;
static struct stats stat;
static struct swap_info_struct si;
static struct vm_area_struct area;
static struct folio temp[24], cached, error;
static unsigned int pin, reserved, live;
static bool swap_slot_cache_enabled;
#define IS_ERR(folio) ((folio) == &error)
#define SLOT 19
#define GFP 7
#define ADDR 32768
static struct swap_info_struct *get_swap_device(swp_entry_t entry)
{
	assert(entry == SLOT && !pin);
	++stat.path.pin_gets;
	if (!plan.device)
		return NULL;
	++pin;
	return &si;
}
static void put_swap_device(struct swap_info_struct *dev)
{
	assert(dev == &si && pin == 1);
	--pin;
	++stat.path.pin_puts;
}
static void *swap_address_space(swp_entry_t entry)
{
	assert(entry == SLOT && pin == 1);
	return &si;
}
static unsigned int swp_offset(swp_entry_t entry)
{
	assert(entry == SLOT);
	return 91;
}
static struct folio *filemap_get_folio(void *mapping, unsigned int idx)
{
	assert(mapping == &si && idx == 91 && pin == 1 && !reserved);
	++stat.path.lookups;
	if (plan.mode == PUBLISHED && stat.path.lookups > plan.collisions) {
		++cached.refs;
		return &cached;
	}
	return &error;
}
static struct page *folio_file_page(struct folio *f, unsigned int idx)
{
	assert(f == &cached && idx == 91 && f->refs == 2);
	return &f->tail;
}
static unsigned int swap_swapcount(struct swap_info_struct *dev, swp_entry_t entry)
{
	assert(dev == &si && entry == SLOT && pin == 1);
	++stat.path.guards;
	return !(plan.mode == EMPTY && stat.path.lookups > plan.collisions);
}
static struct folio *vma_alloc_folio(gfp_t mask, int order,
				    struct vm_area_struct *vma, unsigned long addr, bool huge)
{
	assert(mask == GFP && order == 0 && vma == &area && addr == ADDR && !huge && pin == 1);
	assert(!live);
	unsigned int i = stat.attempts++;
	assert(i < sizeof(temp) / sizeof(temp[0]));
	if (plan.oom)
		return NULL;
	struct folio *f = &temp[i];
	f->refs = 1;
	f->page.folio = f;
	++stat.available;
	if (++live > stat.max_live)
		stat.max_live = live;
	return f;
}
static int swapcache_prepare(swp_entry_t entry, int nr)
{
	assert(entry == SLOT && nr == 1 && pin == 1 && !reserved && live == 1);
	if (stat.path.prepares++ < plan.collisions)
		return -EEXIST;
	if (plan.mode == GONE)
		return -ENOENT;
	++reserved;
	return 0;
}
static void trace_android_rvh_read_swap_cache_async_timeout(size_t *count, bool *skip)
{
	assert(pin == 1 && !reserved && *count == stat.path.hooks && !*skip);
	++*count;
	++stat.path.hooks;
	*skip = plan.wait_mode == 1 || (plan.wait_mode == 2 && *count % 2);
}
static void schedule_timeout_uninterruptible(int n)
{
	assert(n == 1 && pin == 1 && !reserved);
	++stat.path.waits;
	stat.held_in_wait += live;
}
static void __folio_set_locked(struct folio *f)
{
	assert(!f->locked && f->refs == 1 && !f->charged && reserved && live == 1);
	f->locked = true;
}
static void __folio_set_swapbacked(struct folio *f)
{
	assert(f->locked && !f->swapbacked);
	f->swapbacked = true;
}
static int mem_cgroup_swapin_charge_folio(struct folio *f, void *mm, gfp_t mask,
					  swp_entry_t entry)
{
	assert(f->locked && f->swapbacked && !mm && mask == GFP && entry == SLOT && reserved);
	++stat.path.charge;
	if (plan.mode == CHARGE_FAIL)
		return -ENOMEM;
	f->charged = true;
	return 0;
}
static int add_to_swap_cache(struct folio *f, swp_entry_t entry, gfp_t mask, void **shadow)
{
	assert(entry == SLOT && mask == GFP_RECLAIM_MASK && f->locked && f->charged && !*shadow);
	++stat.path.add;
	if (plan.mode == CACHE_FAIL)
		return -ENOMEM;
	f->inserted = true;
	if (plan.shadow)
		*shadow = &si;
	return 0;
}
static void mem_cgroup_swapin_uncharge_swap(swp_entry_t entry, int nr)
{
	assert(entry == SLOT && nr == 1 && reserved && stat.path.add == 1);
	++stat.path.uncharge;
}
static void workingset_refault(struct folio *f, void *shadow)
{
	assert(f->inserted && shadow == &si && stat.path.uncharge == 1);
	++stat.path.refault;
}
static void folio_add_lru(struct folio *f)
{
	assert(f->inserted && f->locked);
	++stat.path.lru;
}
static void put_swap_folio(struct folio *f, swp_entry_t entry)
{
	assert(f->locked && !f->inserted && entry == SLOT && reserved == 1);
	--reserved;
	++stat.path.release;
}
static void folio_unlock(struct folio *f)
{
	assert(f->locked && !reserved);
	f->locked = false;
	++stat.path.unlock;
}
static void folio_put(struct folio *f)
{
	assert(f->refs == 1 && !f->locked && !f->inserted && live == 1 && pin == 1);
	if (f->charged)
		++stat.path.cancel;
	--f->refs;
	--live;
	++stat.dropped;
}
'''

CASES = r'''
static struct stats check_path(read_fn fn, struct scenario run)
{
	plan = run;
	stat = (struct stats){};
	pin = reserved = live = 0;
	memset(temp, 0, sizeof(temp));
	cached = (struct folio){ .refs = 1, .tail = { &cached, true } };
	swap_slot_cache_enabled = plan.slot_cache;
	bool isnew = true; /* Verify every exit sets the result marker. */
	struct page *p = fn(SLOT, GFP, &area, ADDR, &isnew);
	assert(!pin && stat.max_live <= 1);
	stat.path.allocated = isnew;
	if (!p) {
		assert(!isnew && !live && !reserved && cached.refs == 1);
		assert(stat.dropped == stat.available);
	} else if (p->cached_tail) {
		assert(p == &cached.tail && !isnew && !live && !reserved && cached.refs == 2);
		assert(stat.dropped == stat.available);
		stat.path.kind = 1;
	} else {
		assert(p->folio->refs == 1 && isnew && live == 1 && reserved == 1);
		assert(p->folio->locked && p->folio->inserted && cached.refs == 1);
		assert(stat.dropped + 1 == stat.available);
		stat.path.kind = 2;
	}
	return stat;
}

int main(void)
{
	unsigned int scenarios = 0, improvements = 0, saved = 0, waits_with_one_held = 0;
	for (unsigned int j = 0; j <= 16; ++j)
	for (int kind = FRESH; kind <= CACHE_FAIL; ++kind)
	for (unsigned int skip = 0; skip < 3; ++skip)
	for (unsigned int flags = 0; flags < 16; ++flags) {
		struct scenario v = { .collisions = j, .wait_mode = skip, .mode = kind,
			.device = !!(flags & 1), .slot_cache = !!(flags & 2),
			.shadow = !!(flags & 4), .oom = !!(flags & 8) };
		struct stats before = check_path(before_read, v);
		struct stats after = check_path(after_read, v);
		assert(!memcmp(&before.path, &after.path, sizeof(before.path)));
		assert(after.attempts <= 1 && after.available <= before.available);
		assert(before.held_in_wait == 0 && after.held_in_wait <= after.path.waits);
		if (after.available < before.available) {
			assert(v.device && !v.oom && j);
			++improvements;
			saved += before.available - after.available;
		}
		waits_with_one_held += after.held_in_wait;
		++scenarios;
	}
	assert(improvements && saved);
	struct scenario one = { .collisions = 4, .mode = FRESH, .device = true, .slot_cache = true };
	struct stats b = check_path(before_read, one), a = check_path(after_read, one);
	assert(b.attempts == 5 && a.attempts == 1 && a.path.kind == 2);
	printf("%u old/new paths; %u with fewer allocations, %u fewer allocations across fixtures; "
	       "%u waits retained one reusable folio; four collisions then success 5 -> 1\n",
	       scenarios, improvements, saved, waits_with_one_held);
	return 0;
}
'''


def extract(src):
    token = 'struct page *__read_swap_cache_async('
    start = src.index(token)
    return src[start:src.index('\n}', start)+2]


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('before_swap_state', type=Path)
    p.add_argument('after_swap_state', type=Path)
    a = p.parse_args()
    old, new = a.before_swap_state.read_text(), a.after_swap_state.read_text()
    baseline, candidate = extract(old), extract(new)
    assert old.replace(baseline, '', 1) == new.replace(candidate, '', 1)
    assert baseline != candidate
    with tempfile.TemporaryDirectory(prefix='marble-swap-retry-') as work:
        root = Path(work)
        source = root/'exercise.c'
        source.write_text('\n'.join((
            FIXTURE,
            baseline.replace('__read_swap_cache_async(', 'before_read(', 1),
            candidate.replace('__read_swap_cache_async(', 'after_read(', 1),
            CASES)))
        binary = root/'exercise'
        subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu11', '-O2', '-Wall', '-Wextra',
                        '-Werror', '-fsanitize=undefined', '-fno-sanitize-recover=all',
                        str(source), '-o', str(binary)], check=True)
        subprocess.run([str(binary)], check=True)


if __name__ == '__main__':
    main()
