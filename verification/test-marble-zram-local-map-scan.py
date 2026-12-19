#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Run the original and adapted ZRAM same-filled scan without a block device."""
import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile

p=argparse.ArgumentParser(description=__doc__)
p.add_argument("before",type=Path)
p.add_argument("after",type=Path)
args=p.parse_args()
old,new=(v.read_text() for v in (args.before,args.after))


def fn(source,name):
    start=re.search(r"(?m)^static[^\n]*\b"+name+r"\(",source)
    assert start,name
    return source[start.start():source.index("\n}",start.end())+2]


def segment(source):
    start=source.index("\n\tmem =",source.index("static int zram_write_page("))
    end=source.index("\ncompress_again:",start)
    return start,end,source[start:end]


a,b,old_stage=segment(old)
x,y,new_stage=segment(new)
assert old[:a]==new[:x] and old[b:]==new[y:]
assert old_stage.replace("kmap_atomic(page)","kmap_local_page(page)").replace(
    "kunmap_atomic(mem)","kunmap_local(mem)"
)==new_stage
assert fn(old,"page_same_filled")==fn(new,"page_same_filled")
assert "zcomp_stream_get" not in old_stage and "zram_slot_lock" not in old_stage

c=r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#define WORDS (PAGE_SIZE / sizeof(unsigned long))
enum zram_pageflags { ZRAM_SAME=5 };
struct page { unsigned long words[WORDS]; };
struct zram { struct { unsigned same_pages; } stats; };
static unsigned preempt, pagefault, live_maps, mapping_calls, release_calls;
static unsigned long checks, qualifying;
static bool is_local;
static struct page *current;
static void *kmap_atomic(struct page *p) {
    assert(!is_local);
    assert(!live_maps && p == current);
    ++live_maps; ++mapping_calls; ++preempt; ++pagefault;
    return p->words;
}
static void kunmap_atomic(void *mem) {
    assert(!is_local);
    assert(mem==current->words && live_maps==1 && preempt && pagefault);
    --live_maps; ++release_calls; --preempt; --pagefault;
}
static void *kmap_local_page(struct page *p) {
    assert(is_local);
    assert(!live_maps && p==current);
    ++live_maps; ++mapping_calls;
    return p->words;
}
static void kunmap_local(void *mem) {
    assert(is_local);
    assert(mem==current->words && live_maps==1);
    --live_maps; ++release_calls;
}
static void atomic64_inc(unsigned *cnt) { assert(!live_maps); ++*cnt; }
struct outcome { unsigned long element; enum zram_pageflags flags; };
""" + fn(old,"page_same_filled") + "\n"
for tag,stage in (("old",old_stage),("new",new_stage)):
    c+=f"static struct outcome run_{tag}(struct zram *zram, struct page *page)\n{{\n"
    c+="\tvoid *mem;\n\tunsigned long element=0;\n\tenum zram_pageflags flags=0;\n"
    c+=stage
    c+="\n\tassert(!flags && !live_maps);\nout:\n\treturn (struct outcome){element,flags};\n}\n"

c+=r"""
static unsigned long random_word(uint64_t *seed) {
    *seed ^= *seed<<13; *seed ^= *seed>>7; *seed ^= *seed<<17; return *seed;
}
static bool plain_oracle(struct page *p) {
    unsigned long first=p->words[0];
    for (unsigned i=1;i<WORDS;++i)
        if (p->words[i]!=first)
            return false;
    return true;
}
static void verify(struct page *p, unsigned initial) {
    bool equal=plain_oracle(p);
    struct outcome both[2];
    struct zram a={0}, b={0};
    current=p;
    mapping_calls=release_calls=live_maps=0;
    pagefault=preempt=initial;
    is_local=false;
    both[0]=run_old(&a,p);
    assert(!live_maps && mapping_calls==1 && release_calls==1);
    assert(preempt==initial && pagefault==initial);
    mapping_calls=release_calls=0;
    is_local=true;
    both[1]=run_new(&b,p);
    assert(!live_maps && mapping_calls==1 && release_calls==1);
    assert(preempt==initial && pagefault==initial);
    assert((both[0].flags==ZRAM_SAME)==equal);
    assert(both[0].flags==both[1].flags && both[0].element==both[1].element);
    assert(both[0].element==(equal?p->words[0]:0));
    assert(a.stats.same_pages==equal && b.stats.same_pages==equal);
    qualifying+=equal;
    ++checks;
}
int main(void) {
    struct page p;
    static const unsigned long fills[4]={0,~0UL,0x11223344UL,0x55aa55aaUL};
    uint64_t seed=0xf217e79a924ebcabULL;
    for (unsigned ambient=0;ambient<2;++ambient) {
        for (unsigned kind=0;kind<4;++kind) {
            for (unsigned i=0;i<WORDS;++i) p.words[i]=fills[kind];
            verify(&p,ambient);
            for (unsigned i=0;i<WORDS;++i) {
                p.words[i]^=1UL<<((i+kind)%(8*sizeof(unsigned long)));
                verify(&p,ambient);
                p.words[i]=fills[kind];
            }
        }
        for (unsigned r=0;r<64;++r) {
            for (unsigned i=0;i<WORDS;++i) p.words[i]=random_word(&seed);
            verify(&p,ambient);
        }
    }
    printf("page_size=%u comparisons=%lu same_pages=%lu paired_maps_balanced=1\n",
           (unsigned)PAGE_SIZE,checks,qualifying);
    assert(checks==8*(WORDS+1)+128 && qualifying==8);
}
"""
with tempfile.TemporaryDirectory(prefix="marble-zram-map-") as tmp:
    d=Path(tmp); unit=d/"check.c"; binary=d/"check"
    unit.write_text(c)
    for size in (4096,16384,65536):
        subprocess.run(
            [os.environ.get("CC","cc"),"-std=gnu11","-O2","-Wall","-Wextra","-Werror",
             "-fsanitize=undefined","-fno-sanitize-recover=all",f"-DPAGE_SIZE={size}",
             str(unit),"-o",str(binary)],check=True)
        subprocess.run([str(binary)],check=True)
