#!/usr/bin/env python3
"""Exercise the exact changed allocation/free functions under host stubs, not a real filesystem."""
from pathlib import Path
import subprocess
import sys
import tempfile

native = Path(sys.argv[1]).resolve()
source = native.read_text()
header = native.with_name("f2fs.h").read_text()
assert "bool inline_page_arrays;" in header

def part(first, past):
    start = source.index(first)
    return source[start:source.index(past, start)]

implementation = "".join((
    part("static struct kmem_cache *cic_entry_slab;", "static void *page_array_alloc("),
    part("struct decompress_io_ctx *f2fs_alloc_dic(struct compress_ctx *cc)",
         "static void f2fs_verify_cluster("),
    source[source.index("int __init f2fs_init_compress_cache(void)"): ],
))
preamble = r"""
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
typedef unsigned long pgoff_t;
struct f2fs_sb_info { bool low; void *wq; };
struct inode { struct f2fs_sb_info *sb; int i_compress_algorithm; bool verity; };
struct page { unsigned long index; };
struct compress_io_ctx { unsigned unused; };
struct compress_ctx { struct inode *inode; struct page **rpages;
   pgoff_t cluster_idx; unsigned int cluster_size, log_cluster_size, nr_cpages; };
struct work_struct { void (*run)(struct work_struct *); };
struct decompress_io_ctx {
   unsigned magic; struct inode *inode; struct f2fs_sb_info *sbi;
   pgoff_t cluster_idx; unsigned cluster_size,log_cluster_size;
   struct page **rpages, **cpages, **tpages;
   unsigned nr_rpages, nr_cpages;
   int remaining_pages, refcnt;
   bool failed,need_verity,inline_page_arrays;
   unsigned char compress_algorithm;
   struct work_struct free_work;
};
#define MIN_COMPRESS_LOG_SIZE 2
#define GFP_F2FS_ZERO 1
#define F2FS_COMPRESSED_PAGE_MAGIC 12
#ifndef CONFIG_F2FS_FAULT_INJECTION
#define CONFIG_F2FS_FAULT_INJECTION 0
#endif
#define IS_ENABLED(x) (x)
#define __init
#define F2FS_I_SB(i) ((i)->sb)
#define F2FS_I(i) (i)
#define ERR_PTR(x) ((void *)(intptr_t)(x))
#define container_of(p,t,m) ((t *)((char *)(p)-offsetof(t,m)))
#define INIT_WORK(p, fn) ((p)->run=(fn))
static inline void atomic_set(int *n,int val){*n=val;}
static inline void refcount_set(int *n,int val){*n=val;}
static inline bool refcount_dec_and_test(int *n){ assert(*n>0); return !--*n;}
static pgoff_t start_idx_of_cluster(struct compress_ctx *cc){return cc->cluster_idx<<cc->log_cluster_size;}
static bool f2fs_need_verity(struct inode *i,pgoff_t start){assert(start<=4096);return i->verity;}
static unsigned attempt, fail_at, arrays, context_live, pages_live, arrays_live, temp_prepared, temp_freed;
static unsigned cache_created, cache_destroyed;
static bool optional_cache_failed;
static struct work_struct *queued;
enum owner { CONTEXT=1, ARRAY=2, PAGE=3 };
struct block { enum owner kind; };
struct kmem_cache { size_t size; unsigned live; };
static void *owned_alloc(enum owner k,size_t size){
    struct block *b=calloc(1,sizeof(max_align_t)+size);
    assert(b); b->kind=k; return (char *)b+sizeof(max_align_t);
}
static void owned_free(enum owner k,void *p){
    struct block *b=(void *)((char *)p-sizeof(max_align_t));
    assert(b->kind==k); b->kind=0;free(b);
}
static struct kmem_cache *f2fs_kmem_cache_create(const char *name,size_t size){
    struct kmem_cache *k; (void)name;
    if (optional_cache_failed&&cache_created==2) return NULL;
    k=calloc(1,sizeof(*k));assert(k);k->size=size;cache_created++;return k;
}
static void kmem_cache_destroy(struct kmem_cache *k){
    assert(k&&!k->live);cache_destroyed++;free(k);
}
static void *f2fs_kmem_cache_alloc(struct kmem_cache *k,int gfp,bool nofail,struct f2fs_sb_info *s){
    assert(k&&gfp==GFP_F2FS_ZERO&&!nofail&&s);
    if (++attempt==fail_at)return NULL;
    k->live++;context_live++;return owned_alloc(CONTEXT,k->size);
}
static void kmem_cache_free(struct kmem_cache *k,void *dic){
    assert(k&&k->live&&context_live);k->live--;context_live--;owned_free(CONTEXT,dic);
}
static void *page_array_alloc(struct f2fs_sb_info *s,int n){
    assert(s&&n>0&&n<=256);arrays++;
    if (++attempt==fail_at)return NULL;
    arrays_live++;return owned_alloc(ARRAY,sizeof(struct page *)*(size_t)n);
}
static void page_array_free(struct f2fs_sb_info *s,void *p,int n){
    assert(s&&n>0&&n<=256);
    if(p){assert(arrays_live);arrays_live--;owned_free(ARRAY,p);}
}
static struct page *f2fs_compress_alloc_page(void){
    pages_live++;return owned_alloc(PAGE,sizeof(struct page));
}
static void f2fs_compress_free_page(struct page *p){
    assert(pages_live);pages_live--;owned_free(PAGE,p);
}
static void f2fs_set_compressed_page(struct page *p,struct inode *i,pgoff_t idx,void *dic){
    assert(i&&dic);p->index=idx;
}
static int f2fs_prepare_decomp_mem(struct decompress_io_ctx *dic,bool pre_alloc){
    // Only model allocation/ownership at the existing call sites, not vmap or decompression.
    if (!(pre_alloc^dic->sbi->low)) return 0;
    dic->tpages=page_array_alloc(dic->sbi,dic->cluster_size);
    if (!dic->tpages) return -ENOMEM;
    temp_prepared++;
    for(unsigned i=0;i<dic->cluster_size;i++)
      dic->tpages[i]=dic->rpages[i]?dic->rpages[i]:f2fs_compress_alloc_page();
    return 0;
}
static void f2fs_release_decomp_mem(struct decompress_io_ctx *dic,bool bypass,bool pre_alloc){
    (void)bypass; (void)pre_alloc;
    if (dic->tpages) temp_freed++;
}
static void queue_work(void *wq,struct work_struct *work){(void)wq;assert(!queued);queued=work;}
static void f2fs_free_dic(struct decompress_io_ctx *,bool);
"""
cases = r"""
int main(void) {
    unsigned long tests=0, reduced=0, enomem=0, larger=0, queuedcount=0;
    for (int absent=0;absent<=1;absent++) {
      optional_cache_failed=absent; cache_created=cache_destroyed=0;
      assert(f2fs_init_compress_cache()==0);
      assert(cache_created==(absent||CONFIG_F2FS_FAULT_INJECTION?2U:3U));
      for (unsigned log=2;log<=8;log++) {
        unsigned n=1U<<log;
        for (unsigned compressed=1; compressed<n;compressed++) {
          for (unsigned opts=0;opts<8;opts++) {
            struct f2fs_sb_info s={.low=opts&1};
            struct inode i={.sb=&s,.i_compress_algorithm=2,.verity=opts&2};
            struct page external[256]={};
            struct page *requested[256]={};
            for(unsigned page=0;page<n;page++) if(!(opts&2)||page%2)
              requested[page]=&external[page];
            for (unsigned failure=0;failure<=4;failure++) {
              struct compress_ctx cc={.inode=&i,.rpages=requested,.cluster_idx=1,
                .cluster_size=n,.log_cluster_size=log,.nr_cpages=compressed};
              bool inlined=!absent&&!CONFIG_F2FS_FAULT_INJECTION&&n==4;
              unsigned expected=inlined?2:4;
              attempt=arrays=temp_prepared=temp_freed=0;fail_at=failure;queued=NULL;
              assert(!context_live&&!arrays_live&&!pages_live);
              struct decompress_io_ctx *dic=f2fs_alloc_dic(&cc);
              if (dic==ERR_PTR(-ENOMEM)) {
                assert(failure&&failure<=expected);
                enomem++;
              } else {
                assert(dic&&dic->inline_page_arrays==inlined&&dic->cluster_size==n);
                assert(dic->nr_rpages==n&&dic->nr_cpages==compressed&&dic->need_verity==i.verity);
                for(unsigned j=0;j<n;j++) assert(dic->rpages[j]==requested[j]);
                for(unsigned j=0;j<compressed;j++) {
                  assert(dic->cpages[j]&&dic->cpages[j]->index==(1U<<log)+j+1);
                }
                int ret=f2fs_prepare_decomp_mem(dic,false);
                if (failure&&failure<=expected) {assert(ret==-ENOMEM);enomem++;}
                else {
                  assert(!ret&&attempt==expected&&arrays==(inlined?1:3)&&temp_prepared==1);
                  if(inlined)reduced++;
                }
                if(n>4) larger++;
                f2fs_put_dic(dic,!(opts&4));
                if(opts&4) {assert(queued);queued->run(queued);queued=NULL;queuedcount++;}
              }
              assert(!context_live&&!arrays_live&&!pages_live&&!queued);
              // Temp mappings are abstracted; page ownership itself was checked and balanced.
              assert(temp_prepared==temp_freed);
              tests++;
            }
          }
        }
      }
      f2fs_destroy_compress_cache();assert(cache_created==cache_destroyed);
    }
    printf("cases=%lu reduced=%lu regular_enomem=%lu larger_contexts=%lu deferred=%lu\n",
      tests,reduced,enomem,larger,queuedcount);
    assert(tests&&enomem&&larger&&queuedcount);
    assert(CONFIG_F2FS_FAULT_INJECTION? !reduced:reduced>0);
}
"""
with tempfile.TemporaryDirectory(prefix="f2fs-dic-") as p:
    for fault in (0, 1):
        exe = Path(p) / "allocation_test"
        subprocess.run(["gcc", "-x", "c", "-std=gnu11", "-O1", "-g", "-Wall", "-Wextra",
                        "-Werror", "-Wno-sign-compare", "-fno-sanitize-recover=all",
                        "-fsanitize=undefined", f"-DCONFIG_F2FS_FAULT_INJECTION={fault}",
                        "-o", str(exe), "-"],
                       input=preamble + implementation + cases, text=True, check=True)
        result = subprocess.run([str(exe)], check=True, capture_output=True, text=True)
        print(f"fault-injection={fault}: {result.stdout.strip()}")
