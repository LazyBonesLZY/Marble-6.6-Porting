/* SPDX-License-Identifier: GPL-2.0 */
struct snapshot {
    int ret;
    long nr, files, swaps;
    unsigned long refs, supplied_index, shadow, loads, updates;
    bool cache;
};
typedef int (*swap_add_fn)(struct folio *, swp_entry_t, gfp_t, void **);

static void *setup_shadow(unsigned pattern,unsigned long ordinal,unsigned long width)
{
    if (!pattern || (pattern==2 && ordinal%2) ||
        (pattern==3 && ordinal>0 && ordinal+1<width))
        return NULL;
    return xa_mk_value(1000+ordinal);
}

static struct snapshot run(swap_add_fn add, unsigned order, unsigned long first,
                           unsigned pattern, bool consumer, bool retained_init,
                           unsigned alloc_mode)
{
    unsigned long n=1UL<<order;
    unsigned long start=(first+n-1)&~(n-1);
    struct folio f={.order=order,.locked=true,.swapbacked=true,.refs=2};
    swp_entry_t entry={.val=start};
    gfp_t gfp=alloc_mode==1 ? GFP_KERNEL : GFP_NOWAIT;
    struct snapshot r={0};
    void *input_shadow=retained_init ? xa_mk_value(7666) : NULL;
    void *shadow=input_shadow, *last=input_shadow;
    void *outside=xa_mk_value(6363);
    xa_init_flags(&mapping.i_pages,XA_FLAGS_LOCK_IRQ);
    mapping.nrpages=0;
    file_pages=swap_pages=0;
    /* Put honest unrelated occupied slots next to the live range. */
    if (!(alloc_mode==2 && !pattern)) {
        if (start) assert(!xa_err(xa_store(&mapping.i_pages,start-1,outside,GFP_KERNEL)));
        assert(!xa_err(xa_store(&mapping.i_pages,start+n,outside,GFP_KERNEL)));
    }
    for (unsigned long i=0;i<n;++i) {
        void *v=setup_shadow(pattern,i,n);
        if (v) {
            assert(!xa_err(xa_store(&mapping.i_pages,start+i,v,GFP_KERNEL)));
            last=v;
        }
    }
    if (!(alloc_mode==2 && !pattern)) {
        if (start) assert(xa_load(&mapping.i_pages,start-1)==outside);
        assert(xa_load(&mapping.i_pages,start+n)==outside);
    }
    explicit_loads=0;
    xarray_updates=0;
    kmem_cache_set_non_kernel(radix_tree_node_cachep,alloc_mode==0?8192:0);
    r.ret=add(&f,entry,gfp,consumer ? &shadow : NULL);
    r.nr=mapping.nrpages; r.files=file_pages; r.swaps=swap_pages;
    r.refs=f.refs; r.supplied_index=f.swap.val; r.cache=f.swapcache;
    r.shadow=shadow?xa_to_value(shadow):0;
    r.loads=explicit_loads; r.updates=xarray_updates;
    assert(f.locked && f.swapbacked && f.order==order);
    if (!r.ret) {
        assert(r.nr==(long)n && r.files==(long)n && r.swaps==(long)n);
        assert(r.refs==2+n && r.cache && r.supplied_index==start);
        assert(shadow==(consumer?last:input_shadow));
    } else {
        assert(alloc_mode==2 && r.ret==-ENOMEM);
        assert(!r.nr && !r.files && !r.swaps && r.refs==2 && !r.cache);
        assert(shadow==input_shadow && r.loads==0);
    }
    for (unsigned long i=0;i<n;++i) {
        void *content=xa_load(&mapping.i_pages,start+i);
        assert(content==(!r.ret?(void *)&f:setup_shadow(pattern,i,n)));
    }
    if (!(alloc_mode==2 && !pattern)) {
        if (start) assert(xa_load(&mapping.i_pages,start-1)==outside);
        assert(xa_load(&mapping.i_pages,start+n)==outside);
    }
    xa_destroy(&mapping.i_pages);
    return r;
}

int main(void)
{
    static const unsigned long slots[]={0,1,2,7,8,62,63,64,65,127,128,
        511,512,4094,4095,4096,4097,261888,262143,1UL<<30};
    unsigned long cases=0,ins=0,failed=0,in_pages=0,out_pages=0,callbacks=0,recoverable=0;
    rcu_register_thread();
    radix_tree_init();
    for (unsigned int order=0;order<=9;++order)
      for (unsigned int j=0;j<sizeof(slots)/sizeof(slots[0]);++j)
       for (unsigned int pat=0;pat<4;++pat)
        for (unsigned int consumer=0;consumer<2;++consumer)
         for (unsigned int retained=0;retained<2;++retained)
          for (unsigned int mode=0;mode<=2;++mode) {
            struct snapshot a=run(fixture_before_add_to_swap_cache,order,slots[j],pat,consumer,retained,mode);
            struct snapshot b=run(fixture_after_add_to_swap_cache,order,slots[j],pat,consumer,retained,mode);
            assert(a.ret==b.ret && a.nr==b.nr && a.files==b.files && a.swaps==b.swaps &&
                   a.refs==b.refs && a.supplied_index==b.supplied_index &&
                   a.cache==b.cache && a.shadow==b.shadow && a.updates==b.updates);
            if (!a.ret) {
                ++ins;
                assert(a.loads==(1UL<<order));
                assert(b.loads==(consumer?a.loads:0));
                if (consumer) in_pages+=b.loads;
                else out_pages+=a.loads-b.loads;
                if (mode==1) ++recoverable;
            } else ++failed;
            callbacks+=b.updates;
            if ((++cases&127)==0)
                rcu_barrier();
          }
    assert(failed && recoverable && in_pages && out_pages && callbacks);
    radix_tree_cpu_dead(1);
    rcu_barrier();
    assert(nr_allocated==0);
    rcu_unregister_thread();
    printf("cases=%lu successful=%lu atomic_alloc_out_of_space=%lu reclaim_allowed_success=%lu "
           "swapin_shadow_reads_preserved=%lu redundant_swapout_loads_eliminated=%lu "
           "matching_xarray_update_callbacks=%lu\n",
           cases,ins,failed,recoverable,in_pages,out_pages,callbacks);
    return 0;
}
