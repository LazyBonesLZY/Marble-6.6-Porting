#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Compare old/new reclaim weight selection using actual vmscan functions."""
import pathlib
import re
import subprocess
import sys
import tempfile

name = pathlib.Path("mm/vmscan.c")
source = (pathlib.Path(sys.argv[1]).resolve() / name).read_text()
patch = pathlib.Path(__file__).resolve().parents[1] / "patches/kernel/oplus-marble-kswapd-swappiness.patch"

def extract(text, name, optional_rename=None):
    rx = r"(?m)^static int " + name + r"\([^;{}]+?\)\n\{"
    match = re.search(rx, text)
    if not match:
        raise ValueError(f"No definition for {name}")
    func = text[match.start():text.index("\n}", match.end()) + 2] + "\n"
    return func.replace(name + "(", optional_rename + "(", 1) if optional_rename else func

pre = r"""
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#define READ_ONCE(x) (x)
#define likely(x) (x)
#define MIN_LRU_BATCH 64
#define SWAP_CLUSTER_MAX 32
#define __GFP_IO 1U
#define BIT(x) (1U << (x))
struct mem_cgroup { int swappiness; long swap; bool root; };
struct scan_control { bool may_swap, proactive, target; int priority, *proactive_swappiness; unsigned gfp_mask; };
struct pglist_data { int node_id; };
struct lruvec { struct mem_cgroup *memcg; struct pglist_data *pgdat; };
static int vm_swappiness, sysctl_marble_kswapd_swappiness;
static bool kswapd, disabled, v2, demote, tune, tune_change, use_vm, can_reclaim;
static long global_swap;
static unsigned hook_calls;
#define current_is_kswapd() (kswapd)
#define mem_cgroup_disabled() (disabled)
#define mem_cgroup_is_root(m) ((m)->root)
#define cgroup_subsys_on_dfl(c) (v2)
#define trace_android_vh_tune_swappiness_enabled() (tune)
#define trace_android_vh_use_vm_swappiness_enabled() (use_vm)
#define trace_android_vh_can_reclaim_anon_pages_enabled() (can_reclaim)
#define lruvec_pgdat(l) ((l)->pgdat)
#define lruvec_memcg(l) ((l)->memcg)
#define can_demote(n,s) ((void)(n),(void)(s),demote)
#define get_nr_swap_pages() (global_swap)
static void trace_android_vh_tune_swappiness(int *s)
{
    ++hook_calls;
    if (tune && tune_change)
        *s=110;
}
static long mem_cgroup_get_nr_swap_pages(struct mem_cgroup *m)
{
    return !m || disabled || m->root ? global_swap : m->swap;
}
static bool cgroup_reclaim(struct scan_control *s)
{
#ifdef CONFIG_MEMCG
    return s->target;
#else
    (void)s;
    return false;
#endif
}
#ifdef CONFIG_MEMCG
static int mem_cgroup_swappiness(struct mem_cgroup *m)
{
    return use_vm || !m || disabled || v2 || m->root ? vm_swappiness : m->swappiness;
}
#endif
"""
main = r"""
int main(void) {
    unsigned long comparisons=0, changed=0, permitted=0;
    long page_counts[]={-1,0,31,32,63,64,300};
    int knob[]={0,1,200};
    struct pglist_data pg={0};
    for (unsigned f=0;f<(1U<<15);f++)
    for (unsigned j=0;j<sizeof(page_counts)/sizeof(*page_counts);j++)
    for (unsigned k=0;k<sizeof(knob)/sizeof(*knob);k++)
    for (unsigned global_off=0;global_off<2;global_off++) {
        int explicit=42;
        kswapd=f&BIT(0); tune=f&BIT(1); tune_change=f&BIT(2);
        use_vm=f&BIT(3); can_reclaim=f&BIT(4);
        disabled=f&BIT(5); v2=f&BIT(6); demote=f&BIT(7);
        vm_swappiness=global_off?0:60;
        global_swap=page_counts[j];
        struct scan_control sc={
            .may_swap=f&BIT(8), .proactive=f&BIT(9), .target=f&BIT(10),
            .priority=f&BIT(11)?0:12, .gfp_mask=f&BIT(12)?0:__GFP_IO,
            .proactive_swappiness=&explicit,
        };
        /* Root can use global swap. Non-root can be capped below the global amount. */
        struct mem_cgroup mem={80,page_counts[j]-1,!!(f&BIT(13))};
        struct lruvec lr={f&BIT(14)?NULL:&mem,&pg};
#ifdef CONFIG_MEMCG
        bool v1_group=lr.memcg && !disabled && !mem.root && !v2;
#else
        bool v1_group=false;
#endif
        bool qualifies=knob[k] && kswapd && !tune && !use_vm && !can_reclaim &&
            !v1_group && sc.may_swap && !sc.proactive && !cgroup_reclaim(&sc) &&
            sc.priority>0 && (sc.gfp_mask & __GFP_IO);
        long budget=mem_cgroup_get_nr_swap_pages(lr.memcg);
        sysctl_marble_kswapd_swappiness=knob[k];
        hook_calls=0;
        int old=before_get_swappiness(&lr,&sc);
        unsigned calls=hook_calls; hook_calls=0;
        int got=get_swappiness(&lr,&sc);
        bool want_change=qualifies && old && budget>=MIN_LRU_BATCH;
        if (got!=(want_change ? knob[k] : old) || hook_calls!=calls) {
            fprintf(stderr,"MGLRU flags=%u swap=%ld knob=%d got=%d previous=%d\n",f,budget,knob[k],got,old);
            return 1;
        }
        permitted+=want_change;
        changed+=got!=old;
        ++comparisons;

        // Also check the production policy with the legacy walk's smaller batch.
        int base=sc_swappiness(&sc,lr.memcg);
        hook_calls=0;
        int legacy=tune_reclaim_swappiness(&sc,lr.memcg,base,SWAP_CLUSTER_MAX);
        int vendor=tune && tune_change ? 110 : base;
        if (legacy!=(qualifies && vendor && budget>=SWAP_CLUSTER_MAX ? knob[k] : vendor) ||
            hook_calls!=1)
            return 2;
    }
    printf("MEMCG=%d: %lu MGLRU/legacy precedence pairs, %lu eligible and %lu changed MGLRU choices\n",
#ifdef CONFIG_MEMCG
    1,
#else
    0,
#endif
    comparisons,permitted,changed);
    return !changed;
}
"""
legacy = source[source.index("static void get_scan_count("):]
check = "!sc->may_swap || !can_reclaim_anon_pages"
call = "tune_reclaim_swappiness(sc, memcg, swappiness, SWAP_CLUSTER_MAX)"
assert legacy.index(check) < legacy.index(call)

with tempfile.TemporaryDirectory() as d:
    out = pathlib.Path(d)
    p = out / name
    p.parent.mkdir()
    p.write_text(source)
    # The later file-rmap patch extends the same VM sysctl table.
    later_patch = patch.with_name("oplus-marble-reclaim-file-trylock.patch")
    if "sysctl_marble_reclaim_file_trylock" in source:
        subprocess.run(["git", "apply", "--reverse", "--include=mm/vmscan.c", str(later_patch)],
                       cwd=out, check=True)
    subprocess.run(["git", "apply", "--reverse", str(patch)], cwd=out, check=True)
    old = p.read_text()
    before = extract(old, "get_swappiness", "before_get_swappiness")
    first = source.index("static int sc_swappiness(")
    middle = source.index("#else", first)
    code = (pre + "#ifdef CONFIG_MEMCG\n" + extract(source[:middle], "sc_swappiness") +
            "#else\n" + extract(source[middle:], "sc_swappiness") + "#endif\n" +
            extract(source, "tune_reclaim_swappiness") +
            before + extract(source, "get_swappiness") + main)
    for option in ([], ["-DCONFIG_MEMCG"]):
        exe = out / "matrix"
        subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Wno-unused-parameter",
                        "-Werror", "-O2", *option, "-x", "c", "-", "-o", str(exe)],
                       input=code, text=True, check=True)
        subprocess.run([str(exe)], check=True)

