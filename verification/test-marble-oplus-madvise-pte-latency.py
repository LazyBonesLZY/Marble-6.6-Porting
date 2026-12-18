#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Host structural/behavior check for Marble's cold/pageout PTE walk.
Reads the changed source; compiles its real restart, observer and cleanup
blocks with fake PTE/swap/lock/scheduler endpoints (not an MM or phone test).
Usage: python3 test-marble-oplus-madvise-pte-latency.py path/to/patched/mm/madvise.c
"""
import os, pathlib, subprocess, sys, tempfile
src=pathlib.Path(sys.argv[1]).read_text()
f=src.split('static int madvise_cold_or_pageout_pte_range(',1)[1].split('static const struct mm_walk_ops cold_walk_ops',1)[0]
def cut(s,t): return f[f.index(s):f.index(t,f.index(s))]
start=cut('restart_pte:', '\tfor (; addr < end;')
batch=cut('\t\tif (++batch_count == SWAP_CLUSTER_MAX)', '\t\tnr = 1;')
observer=cut('\t\tif (!pte_present(ptent))', '\t\tfolio = vm_normal_folio')
finish=f[f.rindex('\tif (start_pte)'):].strip()
assert 'pte_t *start_pte, *pte, ptent;' in f and 'unsigned int batch_count = 0;' in f
assert 'for (; addr < end; pte += nr, addr += nr * PAGE_SIZE)' in f
assert f.index('goto restart_pte;') < f.index('ptent = ptep_get(pte);')
pre=r"""
#include <stdio.h>
#include <stdint.h>
#include <assert.h>
#include <stdbool.h>
#include <string.h>
#define PAGE_SIZE 1
#define SWAP_CLUSTER_MAX 32
typedef unsigned pte_t; typedef unsigned swp_entry_t;
struct private_t {void *private;}; struct vma_t {void *vm_mm;};
static unsigned ptes[512], visits[512], snap[512];
static unsigned endpos, mode, fail_map, mutation, subscribed, checkdep, pat;
static unsigned maps, laps, yield, checks, count, event, sample, event_sum;
static unsigned stop, drained, isolated, rewrites, failed, called, pos_at_yield;
static bool locked,lazy,pending;
static unsigned type(unsigned p) { return p & 7; }
static unsigned pte_to_swp_entry(unsigned v) { return v; }
static int non_swap_entry(unsigned e) { return type(e)!=2; }
static int pte_present(unsigned p) { return type(p) == 1 || type(p) == 3; }
static unsigned swp_swapcount(unsigned e) { assert(locked); count++; return (e * 17 + 23) % 65521; }
#define IS_ENABLED(opt) (checkdep)
static bool trace_android_vh_madvise_pageout_swap_entry_enabled(void) { return subscribed; }
static void trace_android_vh_madvise_pageout_swap_entry(unsigned e,unsigned n,void *unused) {
 assert(n == (e * 17 + 23) % 65521 && type(e)==2 && locked && !unused);
 if(subscribed) {event++; event_sum+=n;}
}
static pte_t *map(unsigned addr) {
 assert(!locked && !lazy && !pending);
 if (++maps == fail_map) { failed++; stop=addr; return NULL; }
 locked=true; return ptes+addr;
}
#define pte_offset_map_lock(mm,pmd,addr,ptl) map(addr)
#define arch_enter_lazy_mmu_mode() do {assert(locked&&!lazy);lazy=true;}while(0)
#define arch_leave_lazy_mmu_mode() do {assert(locked&&lazy);lazy=false;}while(0)
#define pte_unmap_unlock(p,l) do {assert(locked&&!lazy && (p) != NULL);locked=false;}while(0)
#define flush_tlb_batched_pending(mm) do {assert(locked&&!lazy);}while(0)
static bool schedule_needed(unsigned addr){
 assert(locked && lazy && !pending);
 ++checks; pending=mode==1 || (mode==2 && checks%3==1);
 if(pending) pos_at_yield=addr;
 return pending;
}
#define need_resched() schedule_needed(addr)
static void cond_resched(void){
 assert(!locked&&!lazy);
 if(pending){
  ++yield; pending=false;
  if(mutation){ unsigned p=pos_at_yield;
    ptes[p] = p*8+((type(ptes[p])==1)?2:1); rewrites++;
  }
 }
}
static void __reclaim_pages(unsigned *list,bool ignore,void *opaque) {
 assert(!locked&&!lazy&&ignore && opaque==(void *)(uintptr_t)81);
 drained+=*list; *list=0; called++;
}
static int run(bool pageout) {
 unsigned addr=0,end=endpos;
 pte_t *start_pte,*pte,ptent;
 struct private_t pc={.private=(void *)(uintptr_t)81},*private=&pc;
 unsigned folio_list=0;
 unsigned int batch_count=0;
 swp_entry_t entry;
"""
loop=r"""
 for(;addr<end;addr++,pte++) {
"""
mid=r"""
  assert(locked && lazy && !pending && pte==ptes+addr);
  ptent=*pte; visits[addr]++;snap[addr]=ptent;
  if(type(ptent)==0) continue;
"""
tail=r"""
 if(pageout && type(ptent)==1) {isolated++;folio_list++;}
 }
"""
checks=r"""
static unsigned init_pte(unsigned i) {
 if(pat==0) return i*8+1;
 if(pat==1) return i*8+2;
 return i*8+(i*11U+i/7+pat)%5;
}
int main(void){
 unsigned lengths[]={0,1,30,31,32,33,62,63,64,65,96,127,511,512},tests=0;
 unsigned long long total_yields=0,remaps=0,samples=0;
 for(unsigned l=0;l<sizeof(lengths)/sizeof(lengths[0]);l++)
 for(mode=0;mode<3;mode++) for(fail_map=0;fail_map<7;fail_map++)
 for(mutation=0;mutation<2;mutation++) for(subscribed=0;subscribed<2;subscribed++)
 for(checkdep=0;checkdep<2;checkdep++) for(pat=0;pat<5;pat++) for(unsigned pageout=0;pageout<2;pageout++) {
   endpos=lengths[l]; memset(visits,0,sizeof(visits));memset(snap,0,sizeof(snap));
   for(unsigned i=0;i<512;i++)ptes[i]=init_pte(i);
   maps=laps=yield=checks=count=event=sample=event_sum=drained=isolated=rewrites=failed=called=pos_at_yield=0;
   stop=endpos;locked=lazy=pending=false;assert(run(pageout)==0);assert(!locked&&!lazy&&!pending);
   unsigned nswap=0,nreal=0,total=0;
   for(unsigned i=0;i<512;i++){
      assert(visits[i] == (i<stop)); if(i>=stop) continue;
      assert(snap[i]==ptes[i]);
      if(type(snap[i])==2) {nswap++;total+=(snap[i]*17+23)%65521;}
      if(type(snap[i])==1) nreal++;
   }
   assert(drained==isolated && drained==(pageout?nreal:0));
   assert(failed==(fail_map && maps==fail_map));
   assert(count==(subscribed||checkdep ? nswap:0));
   assert(event==(subscribed?nswap:0)&&event_sum==(subscribed?total:0));
   assert(called==pageout);
   assert(maps==1+yield && rewrites==(mutation?yield:0));
   if(!mode) assert(!yield && (checks==stop/SWAP_CLUSTER_MAX));
   if(!fail_map || fail_map==1 || maps<fail_map) assert(stop==(fail_map==1?0:endpos));
   remaps+=!!(failed && maps>1 && drained>0); total_yields+=yield; samples+=event;tests++;
 }
 printf("%u host scan cases; %llu synthetic yields; %llu failed remap cases drained nonempty lists; %llu exact hook deliveries\n",tests,total_yields,remaps,samples);
 return 0;
}
"""
code=pre+start+loop+batch+mid+observer+tail+finish+checks
with tempfile.TemporaryDirectory() as d:
 c=pathlib.Path(d)/'test.c';c.write_text(code);b=c.with_suffix('')
 subprocess.run([os.environ.get('CC','cc'),'-std=c11','-O2','-fsanitize=undefined','-fno-sanitize-recover=all',str(c),'-o',str(b)],check=True)
 subprocess.run([str(b)],check=True)
