#!/usr/bin/env python3
"""Exercise real release-loop and cold eligibility with inert folio/encoded-page fixtures."""
from pathlib import Path
import subprocess
import sys
import tempfile

text = (Path(sys.argv[1]) / "mm/swap_state.c").read_text()
def function(sig):
    start = text.index(sig)
    return text[start:text.index("\n}", start)+2]
# Model flags as reasons why an otherwise eligible 4 KiB cold page must be left alone.
pre = r"""
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#define unlikely(x) (x)
#define READ_ONCE(x) (x)
#define BIT(i) (1u<<(i))
static bool marble_mglru_cool_unmap, enabled;
static int drain, trace, free_swap, release, cool;
struct folio { unsigned exclude, id; };
struct page { struct folio *f; };
struct encoded_page { struct page *p; unsigned flags; };
#define ENCODED_PAGE_BIT_NR_PAGES_NEXT 2
#define lru_gen_enabled() (enabled)
#define folio_test_large(f) ((f)->exclude & BIT(0))
#define folio_test_anon(f) ((f)->exclude & BIT(1))
#define folio_is_file_lru(f) (!((f)->exclude & BIT(2)))
#define folio_test_lru(f) (!((f)->exclude & BIT(3)))
#define folio_lru_gen(f) (((f)->exclude & BIT(4)) ? -1 : 0)
#define folio_test_unevictable(f) ((f)->exclude & BIT(5))
#define folio_test_mlocked(f) ((f)->exclude & BIT(6))
#define folio_test_dirty(f) ((f)->exclude & BIT(7))
#define folio_test_writeback(f) ((f)->exclude & BIT(8))
#define folio_test_referenced(f) ((f)->exclude & BIT(9))
#define folio_lru_refs(f) ((f)->exclude & BIT(10))
#define folio_mapped(f) ((f)->exclude & BIT(11))
#define folio_mapping(f) (!((f)->exclude & BIT(12)))
#define lru_add_drain() (++drain)
#define encoded_page_ptr(e) ((e)->p)
#define encoded_page_flags(e) ((e)->flags)
#define page_folio(p) ((p)->f)
static unsigned int trace_ids, swap_ids, cooled_ids;
#define trace_android_vh_free_pages_and_swap_cache(f) (++trace,trace_ids|=BIT((f)->id))
#define free_swap_cache(p) (++free_swap,swap_ids|=BIT(page_folio(p)->id))
#define deactivate_file_folio(f) (++cool,cooled_ids|=BIT((f)->id))
#define release_pages(p,n) ((void)(p),release+=(n))
"""
main = r"""
int main(void) {
  unsigned cases=0;
  for (unsigned flags=0;flags<8192;++flags)
  for (unsigned policy=0;policy<4;++policy) {
    struct folio f[]={{flags,0},{BIT(0),1},{0,2}};
    struct page p[]={{f},{f+1},{f+2}};
    struct encoded_page e[]={{p,0},{p+1,2},{NULL,0},{p+2,0}};
    struct encoded_page *v[]={e,e+1,e+2,e+3}; /* e[2] encodes an extent, not a page */
    drain=trace=free_swap=release=cool=0; trace_ids=swap_ids=cooled_ids=0;
    marble_mglru_cool_unmap=policy&1; enabled=policy&2;
    free_pages_and_swap_cache(v,4);
    unsigned want=policy==3?(BIT(2)|(flags?0:BIT(0))):0;
    if (drain!=1 || trace!=3 || free_swap!=3 || release!=4 || trace_ids!=7 ||
        swap_ids!=7 || cooled_ids!=want || cool!=__builtin_popcount(want)) {
      fprintf(stderr,"flags=%u policy=%u cooled=%u expected=%u\n",flags,policy,cooled_ids,want);
      return 1;
    }
    ++cases;
  }
  printf("%u flag, configuration and encoded-batch cases passed\n",cases);
  return 0;
}
"""
with tempfile.TemporaryDirectory() as d:
    exe = Path(d) / "verify"
    source = pre + function("static inline bool marble_mglru_cooling_enabled(")
    source += function("static inline bool marble_mglru_cold_file(")
    source += function("void free_pages_and_swap_cache(") + main
    subprocess.run(["cc", "-std=c11", "-O2", "-Werror", "-Wall", "-Wextra", "-x", "c",
                    "-", "-o", str(exe)], text=True, input=source, check=True)
    subprocess.run([str(exe)], check=True)
