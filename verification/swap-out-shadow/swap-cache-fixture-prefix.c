/* SPDX-License-Identifier: GPL-2.0 */
#include "test.h"
#include <linux/xarray.h>
#include <linux/gfp.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

struct address_space {
    struct xarray i_pages;
    long nrpages;
};
typedef struct { unsigned long val; } swp_entry_t;
typedef unsigned long pgoff_t;
struct folio {
    unsigned int order;
    bool locked, swapcache, swapbacked;
    unsigned long refs;
    swp_entry_t swap;
};

enum { NR_FILE_PAGES, NR_SWAPCACHE };
static struct address_space mapping;
static long file_pages, swap_pages;
static unsigned long explicit_loads, xarray_updates;
#define VM_BUG_ON_FOLIO(cond, f) do { (void)(f); assert(!(cond)); } while (0)
static void workingset_update_node(struct xa_node *node)
{
    assert(node);
    ++xarray_updates;
}
static struct address_space *swap_address_space(swp_entry_t e)
{
    (void)e; return &mapping;
}
static pgoff_t swp_offset(swp_entry_t e) { return e.val; }
static unsigned int folio_order(struct folio *f) { return f->order; }
static unsigned long folio_nr_pages(struct folio *f) { return 1UL << f->order; }
static bool folio_test_locked(struct folio *f) { return f->locked; }
static bool folio_test_swapcache(struct folio *f) { return f->swapcache; }
static bool folio_test_swapbacked(struct folio *f) { return f->swapbacked; }
static void folio_ref_add(struct folio *f, unsigned long n) { f->refs+=n; }
static void folio_ref_sub(struct folio *f, unsigned long n) { assert(f->refs>=n); f->refs-=n; }
static void folio_set_swapcache(struct folio *f) { f->swapcache=true; }
static void folio_clear_swapcache(struct folio *f) { f->swapcache=false; }
static void __node_stat_mod_folio(struct folio *f, int stat, long n)
{ (void)f; assert(stat==NR_FILE_PAGES); file_pages+=n; }
static void __lruvec_stat_mod_folio(struct folio *f, int stat, long n)
{ (void)f; assert(stat==NR_SWAPCACHE); swap_pages+=n; }
static void *fixture_observe_explicit_xas_load(struct xa_state *xas)
{
    ++explicit_loads;
    return xas_load(xas);
}
extern struct kmem_cache *radix_tree_node_cachep;
extern void kmem_cache_set_non_kernel(struct kmem_cache *,unsigned int);
