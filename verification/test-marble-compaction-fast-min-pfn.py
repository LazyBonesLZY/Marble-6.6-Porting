#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Differential test of the real fast-compaction fallback and Marble predicate."""
from pathlib import Path
import os
import re
import subprocess
import sys
import tempfile

if len(sys.argv) != 3:
    raise SystemExit("usage: test-marble-compaction-fast-min-pfn.py NATIVE_PREIMAGE PATCH")
source = Path(sys.argv[1]).read_text()
patch = Path(sys.argv[2]).read_text()

def function(text, name):
    match = re.search(r"(?m)^static [a-z]+ " + name + r"\([^;{}]+?\)\n\{[\s\S]+?\n\}", text)
    assert match, name
    return match.group()

def tail(text):
    fast = function(text, "fast_isolate_freepages")
    start = fast.index("\n\tif (!page) {", fast.index("trace_mm_compaction_fast_isolate_freepages"))
    return fast[start+1:]

PRE = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define min(a,b) ((a) < (b) ? (a) : (b))
enum { MIGRATE_UNMOVABLE, MIGRATE_MOVABLE, MIGRATE_CMA, MIGRATE_ISOLATE };
enum { pageblock_order = 5, pageblock_nr_pages = 1 << pageblock_order };
struct zone { unsigned long end; unsigned long compact_cached_free_pfn; };
struct compact_control {
    struct zone *zone;
    bool direct_compaction;
    bool ignore_block_suitable;
    unsigned long free_pfn;
    unsigned int fast_search_fail;
    unsigned long total_free_scanned;
};
struct compact_control_ext { struct compact_control *cc; unsigned long nr_migrate_file_pages; };
struct page { unsigned long pfn; bool buddy; unsigned int order; int type; bool vendor_veto; };
static struct page fallback, highest_page, preset;
static bool known_pfn, in_same_zone;
static unsigned int zones_looked_up, called_around, called_hook;
static unsigned long selected_pfn, last_end;
static bool pfn_valid(unsigned long pfn) { assert(pfn == fallback.pfn); return known_pfn; }
static unsigned long pageblock_end_pfn(unsigned long pfn)
{
    return (pfn & ~(pageblock_nr_pages - 1UL)) + pageblock_nr_pages;
}
static unsigned long zone_end_pfn(struct zone *zone) { return zone->end; }
static struct page *pfn_to_page(unsigned long pfn)
{
    assert(pfn == highest_page.pfn); return &highest_page;
}
static struct page *pageblock_pfn_to_page(unsigned long start,unsigned long end,struct zone *zone)
{
    assert(known_pfn && start == fallback.pfn);
    assert(start < end && end == min(pageblock_end_pfn(start), zone->end));
    ++zones_looked_up; last_end=end;
    return in_same_zone ? &fallback : NULL;
}
static bool PageBuddy(struct page *p) { return p->buddy; }
static unsigned int buddy_order_unsafe(struct page *p) { return p->order; }
static void trace_android_vh_migration_target_bypass(struct page *p,bool *b)
{
    assert(p == &fallback); ++called_hook; *b=p->vendor_veto;
}
static int get_pageblock_migratetype(struct page *p) { return p->type; }
static bool is_migrate_movable(int type) { return type==MIGRATE_MOVABLE || type==MIGRATE_CMA; }
static unsigned long page_to_pfn(struct page *p) { return p->pfn; }
static void fast_isolate_around(struct compact_control *cc, unsigned long pfn)
{
    assert(cc->zone);
    ++called_around; selected_pfn=pfn;
}

struct capture {
    unsigned long selected, lookup_end, cursor, cached, scanned;
    unsigned int lookups, around, hook, failures;
};
static void clear_observation(void)
{
    selected_pfn=last_end=0; zones_looked_up=called_around=called_hook=0;
}
static struct capture capture(const struct compact_control *cc)
{
    struct capture result = {
        .selected=selected_pfn, .lookup_end=last_end, .cursor=cc->free_pfn,
        .cached=cc->zone->compact_cached_free_pfn, .scanned=cc->total_free_scanned,
        .lookups=zones_looked_up,.around=called_around,.hook=called_hook,.failures=cc->fast_search_fail,
    };
    return result;
}
'''

ARGS = r'''(struct compact_control_ext *cc_ext, struct page *page, bool scan_start,
			   unsigned long highest, unsigned long min_pfn, unsigned int nr_scanned)
{
	struct compact_control *cc=cc_ext->cc;
	unsigned long low_pfn;
'''

POST = r'''
static bool model_accept(bool ignore,unsigned long files)
{
    if (fallback.buddy && fallback.order >= pageblock_order)
        return false;
    if (fallback.vendor_veto)
        return false;
    if (ignore)
        return true;
    return fallback.type == MIGRATE_MOVABLE || (!files && fallback.type == MIGRATE_CMA);
}

int main(void)
{
    unsigned long tests=0, suppressed=0, native_hook_checks=0, native_null=0, clip=0;
    for (unsigned int mode=0;mode<256;mode++) {
        bool direct=mode&1, scan=mode&2, present=mode&4, high=mode&8;
        bool ignore=mode&16, veto=mode&32;
        known_pfn=mode&64;
        in_same_zone=mode&128;
        const unsigned long min_pfn=96, highest=high?96:64;
        highest_page.pfn=highest; preset.pfn=112;

        for (unsigned int buddy_kind=0;buddy_kind<3;buddy_kind++)
        for (int type=MIGRATE_UNMOVABLE;type<=MIGRATE_ISOLATE;type++)
        for (unsigned long files=0;files<2;files++)
        for (unsigned int clipped=0;clipped<2;clipped++) {
            fallback=(struct page){
                .pfn=min_pfn, .buddy=buddy_kind!=0,
                .order=buddy_kind==2?pageblock_order:pageblock_order-1,
                .type=type,.vendor_veto=veto,
            };
            struct zone original_zone={.end=clipped?123:160,.compact_cached_free_pfn=32};
            struct zone candidate_zone=original_zone;
            struct compact_control old_cc={
                .zone=&original_zone,.direct_compaction=direct,.ignore_block_suitable=ignore,
                .free_pfn=112,.fast_search_fail=17,.total_free_scanned=99,
            };
            struct compact_control new_cc=old_cc;
            new_cc.zone=&candidate_zone;
            struct compact_control_ext before={.cc=&old_cc,.nr_migrate_file_pages=files*32};
            struct compact_control_ext after={.cc=&new_cc,.nr_migrate_file_pages=files*32};
            struct page *selected=present?&preset:NULL;

            clear_observation();
            old_fallback(&before, selected, scan, highest, min_pfn, 27);
            struct capture a=capture(&old_cc);
            clear_observation();
            new_fallback(&after, selected, scan, highest, min_pfn, 27);
            struct capture b=capture(&new_cc);

            assert(a.cursor==b.cursor && a.cached==b.cached && a.scanned==b.scanned &&
                   a.failures==b.failures && a.lookups==b.lookups && a.lookup_end==b.lookup_end);
            bool examined=!present && scan && !high && direct && known_pfn;
            bool fail=examined && in_same_zone && !model_accept(ignore,files);
            assert(b.lookups==(unsigned int)examined && !a.hook);
            if (examined) {
                assert(a.cursor==min_pfn && b.cursor==min_pfn);
                assert(b.lookup_end==(clipped?123:128));
                clip+=clipped;
            }
            bool hook_should_run=examined && in_same_zone && buddy_kind!=2;
            assert(b.hook==(unsigned int)hook_should_run);
            if (fail) {
                assert(a.around==1 && a.selected==min_pfn);
                assert(!b.around && !b.selected);
                ++suppressed;
            } else
                assert(a.around==b.around && a.selected==b.selected);
            native_null+=examined && !in_same_zone;
            native_hook_checks+=b.hook;
            ++tests;
        }
    }
    assert(tests==12288 && suppressed && native_hook_checks && native_null && clip);
    printf("%lu exact fallback cases; %lu unsuitable fast probes suppressed; %lu native hook checks; %lu checked null pageblocks; %lu zone-end clips\n",
           tests,suppressed,native_hook_checks,native_null,clip);
}
'''
with tempfile.TemporaryDirectory(prefix="marble-compaction-fixture-") as td:
    root = Path(td)
    native = root / "mm/compaction.c"
    native.parent.mkdir()
    native.write_text(source)
    subprocess.run(["git","apply","--check","--whitespace=error","-"],
                   input=patch,text=True,cwd=root,check=True)
    subprocess.run(["git","apply","--whitespace=error","-"],
                   input=patch,text=True,cwd=root,check=True)
    proposed=native.read_text()
    f="suitable_migration_target"
    rule=function(source,f)
    assert rule==function(proposed,f)
    assert "fast_isolate_freepages(cc_ext);" in proposed
    assert "fast_isolate_freepages(cc);" in source
    template=PRE+"\n"+rule+"\n"
    template+="static void old_fallback"+ARGS+tail(source)+"\n"
    template+="static void new_fallback"+ARGS+tail(proposed)+"\n"+POST
    file,binary=root/"fixture.c",root/"fixture"
    file.write_text(template)
    subprocess.run([os.environ.get("CC","cc"),"-std=gnu11","-O1","-Wall","-Wextra",
                    "-Werror","-fsanitize=undefined","-fno-sanitize-recover=all",file,"-o",binary],
                   check=True)
    subprocess.run([binary],check=True)
