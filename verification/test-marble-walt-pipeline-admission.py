#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Run exact Marble WALT pipeline hint functions on ordinary CPU snapshots."""
from pathlib import Path
import os
import re
import subprocess
import sys
import tempfile


src = Path(sys.argv[1]).resolve()
name = "kernel/sched/walt/pipeline.c"
before = subprocess.check_output(["git", "-C", str(src), "show", "HEAD:" + name], text=True)
after = (src / name).read_text()
wake = (src / "kernel/sched/walt/walt_cfs.c").read_text()


def definition(code, fun):
    start = re.search(r"(?m)^(?:static (?:inline )?)?(?:bool |int |void |struct walt_task_struct \*\n)" + fun + r"\(", code)
    assert start, fun
    stop = code.index("\n}", start.start()) + 2
    return code[start.start():stop] + "\n"


def exact_both(fun):
    return definition(before, fun).replace(fun, "old_" + fun, 1) + definition(after, fun)


stub = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#define nr_cpu_ids 8
#define ALL ((1u<<nr_cpu_ids)-1)
#define BIT(i) (1u << (i))
#define READ_ONCE(x) (x)
#define MAX_NR_PIPELINE 3
#define SCHED_NORMAL 0
#define MAX_RT_PRIO 100
#define WALT_LOW_LATENCY_HEAVY_BIT BIT(2)
#define AUTO_PIPELINE 1
#define SOC_ENABLE_FORCE_SPECIAL_PIPELINE_PINNING 7
#define SOC_ENABLE_PIPELINE_SWAPPING_BIT 8
typedef unsigned int cpumask_t;
typedef unsigned long long u64;
struct cpumask { cpumask_t bits; };
struct task_struct { const cpumask_t *cpus_ptr; bool fits_lower; int policy, prio; };
struct walt_task_struct {
    struct task_struct p;
    int pipeline_cpu;
    unsigned long demand;
    unsigned int low_latency;
};
struct walt_sched_cluster { cpumask_t cpus; };

static struct walt_sched_cluster groups[] = {{0x0f}, {0x70}, {0x80}};
static struct walt_sched_cluster *sched_cluster[] = {&groups[0], &groups[1], &groups[2]};
static cpumask_t cpu_array[1][3] = {{0x0f, 0x70, 0x80}};
static int num_sched_clusters = 3;
static struct walt_task_struct *heavy_wts[MAX_NR_PIPELINE];
static cpumask_t online, active, halted, cpus_for_pipeline, last_available_big_cpus;
static const cpumask_t *cpu_online_mask = &online, *cpu_halt_mask = &halted;
static int have_heavy_list, pipeline_swap_util_th, pipeline_swap_traces;
static int total_util;
static bool pipeline_pinning, fixture_special, sysctl_single_thread_pipeline;
static bool fixture_pipeline_in_progress = true;
#define raw_spin_lock(lock) ((void)0)
#define raw_spin_unlock(lock) ((void)0)
#define raw_spin_lock_irqsave(lock,flags) ((void)((flags)=0))
#define raw_spin_unlock_irqrestore(lock,flags) ((void)(flags))
#define trace_sched_pipeline_tasks(...) ((void)0)
#define trace_sched_pipeline_swapped(...) (++pipeline_swap_traces)
#define for_each_cpu(cpu,mask) \
    for ((cpu)=0; (cpu)<nr_cpu_ids; ++(cpu)) if ((*(mask)) & BIT(cpu))

static bool cpumask_test_cpu(int cpu, const cpumask_t *m)
{
    assert(cpu >= 0 && cpu < nr_cpu_ids);
    return !!(*m & BIT(cpu));
}
static void cpumask_clear_cpu(int cpu, cpumask_t *m)
{
    assert(cpu >= 0 && cpu < nr_cpu_ids);
    *m &= ~BIT(cpu);
}
static void cpumask_and(cpumask_t *dst, const cpumask_t *a, const cpumask_t *b)
{
    *dst = *a & *b;
}
static void cpumask_andnot(cpumask_t *dst, const cpumask_t *a, const cpumask_t *b)
{
    *dst = *a & ~*b;
}
static int cpumask_first(const cpumask_t *m)
{
    return *m ? (int)__builtin_ctz(*m) : nr_cpu_ids;
}
static int cpumask_last(const cpumask_t *m)
{
    return *m ? 31 - (int)__builtin_clz(*m) : nr_cpu_ids;
}
static inline int cpumask_weight(const cpumask_t *m) { return __builtin_popcount(*m); }
static inline bool is_migration_disabled(struct task_struct *p) { (void)p; return false; }
static inline bool task_reject_partialhalt_cpu(struct task_struct *p, int c)
{ (void)p; (void)c; return false; }
static bool cpu_active(int c) { return cpumask_test_cpu(c, &active); }
static bool cpu_halted(int c) { return cpumask_test_cpu(c, &halted); }
static bool should_pipeline_pin_special(void) { return fixture_special; }
static bool trace_sched_pipeline_tasks_enabled(void) { return total_util != 0; }
static bool is_max_possible_cluster_cpu(int c)
{
    return c >= 0 && c < nr_cpu_ids && cpumask_test_cpu(c, &groups[2].cpus);
}
static bool pipeline_in_progress(void) { return fixture_pipeline_in_progress; }
static bool soc_feat(int flag) { return flag == SOC_ENABLE_PIPELINE_SWAPPING_BIT; }
static bool delay_rearrange(u64 window, int type, bool force)
{
    (void)window; (void)type; (void)force;
    return false;
}
static struct task_struct *wts_to_ts(struct walt_task_struct *w) { return &w->p; }
static int pipeline_demand(struct walt_task_struct *w) { return (int)w->demand; }
static bool task_fits_max(struct task_struct *p, int c) { (void)c; return p->fits_lower; }
static bool task_fits_capacity(struct task_struct *p, int c) { return task_fits_max(p,c); }

static bool oracle_allowed(cpumask_t eligible, int cpu)
{
    return cpu >= 0 && cpu < nr_cpu_ids && (eligible & BIT(cpu));
}
"""
new_shared = definition(wake, "walt_wake_cpu_eligible")
new_shared += definition(after, "pipeline_hint_cpu_eligible")
new_shared += definition(after, "pipeline_find_available_cpu")
new_shared += exact_both("assign_heaviest_topapp")
new_shared += definition(before, "swap_pipeline_with_prime_locked").replace(
    "swap_pipeline_with_prime_locked","old_swap_pipeline_with_prime_locked",1)
if "pipeline_exchange_cpus_eligible(" in after:
    new_shared += definition(after, "pipeline_exchange_cpus_eligible")
new_shared += definition(after, "swap_pipeline_with_prime_locked")
new_shared += definition(after, "find_prime_and_max_tasks")
new_shared += definition(after, "is_prime_worthy")
new_shared += definition(before, "rearrange_heavy").replace(
    "rearrange_heavy","old_rearrange_heavy",1).replace(
    "swap_pipeline_with_prime_locked","old_swap_pipeline_with_prime_locked")
if "pipeline_find_auto_exchange_retry(" in after:
    new_shared += definition(after, "pipeline_auto_retry_fit")
    new_shared += definition(after, "pipeline_find_auto_exchange_retry")
new_shared += definition(after, "rearrange_heavy")


main = r"""
struct result {
    int cpu[3], count;
    unsigned int flags[3], pool;
    bool present[3], pinned;
};

static struct result run_alloc(void (*assign)(bool), const cpumask_t allowed[3],
                               const int old_hints[3], bool found)
{
    struct walt_task_struct t[3];
    struct result out = {0};
    for (int i=0;i<3;++i) {
        t[i] = (struct walt_task_struct){
            .p={.cpus_ptr=&allowed[i],.fits_lower=true,.prio=120}, .pipeline_cpu=old_hints[i],
            .low_latency=WALT_LOW_LATENCY_HEAVY_BIT|BIT(1), .demand=(unsigned long)(16-i)};
        heavy_wts[i]=&t[i];
    }
    pipeline_pinning=false;
    have_heavy_list=0;
    last_available_big_cpus=0;
    assign(found);
    for (int i=0;i<3;++i) {
        out.cpu[i]=t[i].pipeline_cpu;
        out.flags[i]=t[i].low_latency;
        out.present[i]=heavy_wts[i]!=NULL;
    }
    out.pinned=pipeline_pinning;
    out.count=have_heavy_list;
    out.pool=last_available_big_cpus;
    return out;
}

int main(void)
{
    unsigned long pick=0, alloc=0, replay=0, repaired=0, swaps=0,
                  swap_kept=0, promotions=0, promotion_kept=0, demote=0, demote_kept=0;
    const cpumask_t masks[]={0,1,2,4,8,0x40,0x80,0x31,0x55,0xaa,0xc0,0xfe,0xff};
    const cpumask_t state[][4]={{0xff,0xff,0,0xff},{0xff,0xfb,0x40,0xef},
         {0xfe,0xfc,0x80,0xfe},{0x77,0x17,0x40,0x73},{0xff,0x90,0x80,0xff}};
    const int hints[][3]={{-1,-1,-1},{7,6,5},{6,7,6},{0,1,-1},{3,7,2},{-1,2,7}};
    const unsigned int cases=sizeof(state)/sizeof(state[0]);

    for (unsigned int s=0;s<cases;++s) {
        online=state[s][0]; active=state[s][1]; halted=state[s][2]; cpus_for_pipeline=state[s][3];
        for (cpumask_t allowed=0;allowed<=ALL;++allowed) {
            struct walt_task_struct w={.p={.cpus_ptr=&allowed,.fits_lower=true,.prio=120}};
            const unsigned int exact=allowed & active & ~halted;
            for (int cpu=-1;cpu<=nr_cpu_ids;++cpu)
                assert(walt_wake_cpu_eligible(&w.p,cpu)==pipeline_hint_cpu_eligible(&w,cpu)
                      && pipeline_hint_cpu_eligible(&w,cpu)==oracle_allowed(exact,cpu));
            for (last_available_big_cpus=0;last_available_big_cpus<=ALL;++last_available_big_cpus) {
                const unsigned int allow=last_available_big_cpus & exact;
                const int highest=allow ? 31-__builtin_clz(allow) : nr_cpu_ids;
                const int lowest=allow ? __builtin_ctz(allow) : nr_cpu_ids;
                assert(pipeline_find_available_cpu(&w,true)==highest);
                assert(pipeline_find_available_cpu(&w,false)==lowest);
                pick+=2;
            }
        }

        for (unsigned int a=0;a<sizeof(masks)/sizeof(masks[0]);++a)
        for (unsigned int b=0;b<sizeof(masks)/sizeof(masks[0]);++b)
        for (unsigned int c=0;c<sizeof(masks)/sizeof(masks[0]);++c)
        for (unsigned int h=0;h<sizeof(hints)/sizeof(hints[0]);++h)
        for (unsigned int mode=0;mode<4;++mode) {
            const cpumask_t allowed[]={masks[a],masks[b],masks[c]};
            const struct result zero={0};
            struct result expected=zero;
            sysctl_single_thread_pipeline=!!(mode&1);
            fixture_special=!!(mode&2);
            expected.pool=online & cpus_for_pipeline & ~halted;
            expected.pinned=fixture_special;
            for (int i=0;i<3;++i) {
                expected.cpu[i]=hints[h][i];
                expected.flags[i]=WALT_LOW_LATENCY_HEAVY_BIT|BIT(1);
                expected.present[i]=true;
                if (i==0 && fixture_special) {
                    expected.cpu[i]=7;
                    expected.pool &= ~BIT(7);
                } else if (expected.cpu[i]>=0) {
                    const unsigned int legal=expected.pool & allowed[i] & active & ~halted;
                    if (oracle_allowed(legal,expected.cpu[i]))
                        expected.pool &= ~BIT(expected.cpu[i]);
                    else
                        expected.cpu[i]=-1;
                }
            }
            for (int i=0;i<(sysctl_single_thread_pipeline?1:3);++i) {
                if (expected.cpu[i]<0) {
                    const unsigned int legal=expected.pool & allowed[i] & active & ~halted;
                    if (!legal) {
                        expected.flags[i]&=~WALT_LOW_LATENCY_HEAVY_BIT;
                        expected.present[i]=false;
                        continue;
                    }
                    expected.cpu[i]=31-__builtin_clz(legal);
                    expected.pool &= ~BIT(expected.cpu[i]);
                }
                ++expected.count;
            }
            const struct result old=run_alloc(old_assign_heaviest_topapp,allowed,hints[h],true);
            const struct result now=run_alloc(assign_heaviest_topapp,allowed,hints[h],true);
            assert(now.pool==expected.pool && now.count==expected.count && now.pinned==expected.pinned);
            bool old_bad=false;
            for (int i=0;i<3;++i) {
                assert(now.cpu[i]==expected.cpu[i] && now.flags[i]==expected.flags[i]
                       && now.present[i]==expected.present[i]);
                if (!(i==0 && fixture_special) && old.cpu[i]>=0 &&
                    !oracle_allowed(allowed[i]&active&~halted,old.cpu[i]))
                    old_bad=true;
            }
            if (old_bad) ++repaired;
            else {
                assert(now.pool==old.pool && now.count==old.count && now.pinned==old.pinned);
                for (int i=0;i<3;++i)
                    assert(now.cpu[i]==old.cpu[i] && now.flags[i]==old.flags[i]
                           && now.present[i]==old.present[i]);
                ++replay;
            }
            ++alloc;
        }
        fixture_special=false;
        sysctl_single_thread_pipeline=false;
        for (unsigned a=0;a<=ALL;++a)
        for (unsigned b=0;b<=ALL;++b)
        for (unsigned demand=0;demand<3;++demand) {
            const unsigned prime=7, other=6;
            struct walt_task_struct orig_a={.p={.cpus_ptr=&a,.fits_lower=true,.prio=120}, .pipeline_cpu=(int)prime, .demand=1};
            struct walt_task_struct orig_b={.p={.cpus_ptr=&b,.fits_lower=false,.prio=120}, .pipeline_cpu=(int)other, .demand=demand};
            struct walt_task_struct x=orig_a,y=orig_b;
            const bool ok=demand>1 && oracle_allowed(a&active&~halted,other)
                    && oracle_allowed(b&active&~halted,prime);
            pipeline_swap_traces=0;
            swap_pipeline_with_prime_locked(&x,&y);
            assert(pipeline_swap_traces==(int)ok);
            assert((unsigned)x.pipeline_cpu==(ok?other:prime));
            assert((unsigned)y.pipeline_cpu==(ok?prime:other));
            pipeline_swap_traces=0;
            old_swap_pipeline_with_prime_locked(&orig_a,&orig_b);
            if (pipeline_swap_traces && !ok) ++swap_kept;
            if (ok) assert(pipeline_swap_traces==1
                           && orig_a.pipeline_cpu==x.pipeline_cpu && orig_b.pipeline_cpu==y.pipeline_cpu);
            ++swaps;
        }
        for (unsigned allowed=0;allowed<=ALL;++allowed) {
            struct walt_task_struct t={.p={.cpus_ptr=&allowed,.fits_lower=false,.prio=120}, .pipeline_cpu=6};
            bool ok=oracle_allowed(allowed&active&~halted,7);
            pipeline_swap_traces=0;
            swap_pipeline_with_prime_locked(NULL,&t);
            assert(t.pipeline_cpu==(ok?7:6) && pipeline_swap_traces==(int)ok);
            if (!ok) ++promotion_kept;
            ++promotions;
            for (unsigned pool=0;pool<=ALL;++pool) {
                const unsigned low=pool & allowed & active & ~halted;
                struct walt_task_struct old={.p={.cpus_ptr=&allowed,.fits_lower=true,.prio=120},.pipeline_cpu=7};
                struct walt_task_struct now=old;
                cpus_for_pipeline=0x7e;
                have_heavy_list=1;
                pipeline_pinning=false;
                heavy_wts[0]=&old; heavy_wts[1]=heavy_wts[2]=NULL;
                last_available_big_cpus=pool;
                old_rearrange_heavy(0,false);
                heavy_wts[0]=&now;
                last_available_big_cpus=pool;
                rearrange_heavy(0,false);
                assert(now.pipeline_cpu==(low?__builtin_ctz(low):7));
                assert(last_available_big_cpus==(low?(pool&~BIT(now.pipeline_cpu)):pool));
                if (old.pipeline_cpu!=now.pipeline_cpu) ++demote_kept;
                ++demote;
            }
        }
    }

    /* No update window: the explicit special path and all old hints are untouched. */
    fixture_special=true;
    sysctl_single_thread_pipeline=false;
    const cpumask_t all[3]={ALL,ALL,ALL};
    const int prev[3]={7,-1,5};
    const struct result noevent=run_alloc(assign_heaviest_topapp,all,prev,false);
    assert(!noevent.pinned && noevent.count==0 && noevent.cpu[0]==7 && noevent.cpu[1]==-1
           && noevent.cpu[2]==5);
    assert(repaired && replay && swap_kept && promotion_kept && demote_kept);
    printf("pick_checks=%lu allocation_checks=%lu existing_eligible_retained=%lu unusable_allocations_corrected=%lu swaps=%lu invalid_swaps_skipped=%lu one_way_checks=%lu unavailable_one_way_skips=%lu demotions=%lu ineligible_old_demotions_corrected=%lu\n",
           pick,alloc,replay,repaired,swaps,swap_kept,promotions,promotion_kept,demote,demote_kept);
    return 0;
}
"""
with tempfile.TemporaryDirectory(prefix="walt-pipeline-admission-") as tmp:
    tmp = Path(tmp)
    unit = tmp / "choices.c"
    app = tmp / "choices"
    unit.write_text(stub + "\n" + new_shared + main)
    subprocess.run([os.environ.get("CC", "cc"), "-std=gnu11", "-O2", "-Wall", "-Wextra",
                    "-Werror", "-fsanitize=undefined", "-fno-sanitize-recover=all",
                    str(unit), "-o", str(app)], check=True)
    subprocess.run([str(app)], check=True)
