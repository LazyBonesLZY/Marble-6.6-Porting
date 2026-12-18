#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Run the actual #50 and candidate WALT pipeline functions on test snapshots."""
from pathlib import Path
import os
import re
import subprocess
import sys
import tempfile

old, new = (Path(p).read_text() for p in sys.argv[1:3])
names = ("pipeline_hint_cpu_eligible", "pipeline_find_available_cpu",
         "swap_pipeline_with_prime_locked", "find_prime_and_max_tasks",
         "is_prime_worthy", "rearrange_heavy")
new_names = ("pipeline_exchange_cpus_eligible", "pipeline_auto_retry_fit",
             "pipeline_find_auto_exchange_retry")
name_rx = r"\b(" + "|".join(names + new_names) + r")\b"

def extract(code, fun):
    head = (r"(?m)^(?:static (?:inline )?)?"
            r"(?:bool |int |void |struct walt_task_struct \*\n)" + fun + r"\(")
    m = re.search(head, code)
    assert m, fun
    return code[m.start():code.index("\n}",m.end()) + 2] + "\n"

assert all(extract(old, n) == extract(new, n) for n in
           ("pipeline_hint_cpu_eligible", "pipeline_find_available_cpu",
            "find_prime_and_max_tasks", "is_prime_worthy"))
for n in ("rearrange_pipeline_preferred_cpus", "assign_heaviest_topapp",
          "find_heaviest_topapp", "pipeline_check", "pipeline_rearrange"):
    assert extract(old, n) == extract(new, n), n

def defs(code, funcs, prefix):
    return "".join(re.sub(name_rx, lambda m: prefix + m[0], extract(code, n))
                   for n in funcs)

stub = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef uint64_t u64;
typedef unsigned int cpumask_t;
#define nr_cpu_ids 8
#define BIT(c) (1U << (c))
#define MAX_NR_PIPELINE 3
#define WALT_LOW_LATENCY_HEAVY_BIT BIT(3)
#define MAX_RT_PRIO 100
#define SCHED_NORMAL 0
#define AUTO_PIPELINE 0
#define SOC_ENABLE_PIPELINE_SWAPPING_BIT 0
#define SOC_ENABLE_FORCE_SPECIAL_PIPELINE_PINNING 1
#define READ_ONCE(x) (x)

struct task_struct {
    const cpumask_t *cpus_ptr;
    int policy, prio;
    bool migration_disabled, fits_lower, fits_partial;
};
struct walt_task_struct {
    struct task_struct p;
    int pipeline_cpu;
    int demand;
    unsigned int low_latency;
};
struct cluster { cpumask_t cpus; };
static struct cluster clusters[]={{0xf},{0x70},{0x80}};
static struct cluster *sched_cluster[]={&clusters[0],&clusters[1],&clusters[2]};
static cpumask_t cpu_array[1][3]={{0xf,0x70,0x80}};
static struct walt_task_struct *heavy_wts[MAX_NR_PIPELINE];
static int heavy_lock, num_sched_clusters, have_heavy_list, traces, thermal_checks;
static unsigned int pipeline_swap_util_th, features, thermal_flip_at;
static bool pipeline_pinning, sysctl_single_thread_pipeline, enabled, delay;
static cpumask_t cpus_for_pipeline, last_available_big_cpus, active, halted, partial;

#define raw_spin_lock_irqsave(lock, f) do { assert(!*(lock)); *(lock)=1; (f)=0; } while(0)
#define raw_spin_unlock_irqrestore(lock, f) do { assert(*(lock)==1 && !(f)); *(lock)=0; } while(0)
#define trace_sched_pipeline_swapped(...) (++traces)
#define for_each_cpu(c, m) \
  for ((c)=0; (c)<nr_cpu_ids; ++(c)) if (*(m) & BIT(c))
static struct task_struct *wts_to_ts(struct walt_task_struct *w) { return &w->p; }
static int pipeline_demand(struct walt_task_struct *w) { return w->demand; }
static bool cpumask_test_cpu(int c, const cpumask_t *p)
{ assert(c >= 0 && c < nr_cpu_ids); return !!(*p & BIT(c)); }
static void cpumask_clear_cpu(int c, cpumask_t *p)
{ assert(c >= 0 && c < nr_cpu_ids); *p &= ~BIT(c); }
static int cpumask_weight(const cpumask_t *p) { return __builtin_popcount(*p); }
static int cpumask_last(const cpumask_t *p) { return *p ? 31-__builtin_clz(*p) : nr_cpu_ids; }
static bool is_max_possible_cluster_cpu(int c)
{ return c >= 0 && c < nr_cpu_ids && !!(clusters[2].cpus & BIT(c)); }
static bool cpu_active(int c) { return cpumask_test_cpu(c,&active); }
static bool cpu_halted(int c) { return cpumask_test_cpu(c,&halted); }
static bool is_migration_disabled(struct task_struct *p) { return p->migration_disabled; }
static bool task_reject_partialhalt_cpu(struct task_struct *p,int c)
{
    unsigned int current=(unsigned int)++thermal_checks;
    if (thermal_flip_at && current >= thermal_flip_at)
        return true; /* admission snapshot changed after shortlist creation */
    return cpumask_test_cpu(c,&partial) && !p->fits_partial;
}
static bool task_fits_max(struct task_struct *p,int c)
{ assert(c >= 0 && c < nr_cpu_ids); return p->fits_lower; }
static bool task_fits_capacity(struct task_struct *p,int c)
{ return task_fits_max(p,c); }
static bool pipeline_in_progress(void) { return enabled; }
static bool delay_rearrange(u64 t, int kind, bool force)
{ (void)t; assert(kind==AUTO_PIPELINE); return !force && delay; }
static bool soc_feat(int b) { return !!(features & BIT(b)); }
"""
old_order = names
new_order = (names[:2] + new_names[:1] + names[2:5] + new_names[1:] + names[-1:])
main = r"""
struct input {
    int cpu[3], demand[3], policy[3], prio[3], order[3];
    cpumask_t allowed[3], awake, sleep, therm, prime, pool, provisioned;
    unsigned int th, heavy_bits, migrate_disable, fits, nr, flip;
    bool delay, force, feature, active, single, pin;
};
struct result { int cpu[3], traces; cpumask_t pool; };

static const struct input defaults={
    .cpu={7,6,4}, .demand={200,450,350}, .prio={120,120,120},
    .order={0,1,2}, .allowed={0xff,0x7f,0xff}, .awake=0xff,
    .prime=BIT(7), .pool=BIT(5), .provisioned=BIT(4)|BIT(5)|BIT(6),
    .heavy_bits=7, .fits=7, .nr=3, .feature=true, .active=true,
};

typedef void (*program)(u64,bool);
static struct result run(program fn, const struct input *in)
{
    struct walt_task_struct t[3];
    struct result r={0};
    int i;
    for (i=0;i<3;++i) {
        struct task_struct p={.cpus_ptr=&in->allowed[i],
          .policy=in->policy[i], .prio=in->prio[i],
          .migration_disabled=!!(in->migrate_disable & BIT(i)),
          .fits_lower=!!(in->fits & BIT(i)), .fits_partial=!!(in->fits & BIT(i+3))};
        t[i]=(struct walt_task_struct){.p=p,.pipeline_cpu=in->cpu[i],
          .demand=in->demand[i],
          .low_latency=(in->heavy_bits & BIT(i)) ? WALT_LOW_LATENCY_HEAVY_BIT : 0};
    }
    for (i=0;i<3;++i)
        heavy_wts[i]=in->order[i]<0 ? NULL : &t[in->order[i]];
    assert(!heavy_lock);
    num_sched_clusters=3; clusters[2].cpus=in->prime;
    have_heavy_list=(int)in->nr; active=in->awake; halted=in->sleep;
    partial=in->therm; last_available_big_cpus=in->pool; cpus_for_pipeline=in->provisioned;
    pipeline_swap_util_th=in->th; features=in->feature ? BIT(SOC_ENABLE_PIPELINE_SWAPPING_BIT) : 0;
    sysctl_single_thread_pipeline=in->single; pipeline_pinning=in->pin; enabled=in->active; delay=in->delay;
    traces=0; thermal_checks=0; thermal_flip_at=in->flip;
    fn(20000,in->force);
    assert(!heavy_lock);
    for (i=0;i<3;++i) {
        r.cpu[i]=t[i].pipeline_cpu;
        assert(t[i].p.policy==in->policy[i] && t[i].p.prio==in->prio[i]);
        assert(t[i].p.cpus_ptr==&in->allowed[i]);
        assert(t[i].demand==in->demand[i]);
        assert(t[i].low_latency==((in->heavy_bits & BIT(i)) ? WALT_LOW_LATENCY_HEAVY_BIT : 0));
    }
    r.traces=traces; r.pool=last_available_big_cpus;
    return r;
}

static unsigned mask8(unsigned m)
{ return (m&1 ? BIT(4):0) | (m&2 ? BIT(6):0) | (m&4 ? BIT(7):0); }
static bool ordinary_pair_leg(const struct input *p, int person, int dest)
{
    const unsigned src = BIT(p->cpu[person]), target = BIT(dest);
    const unsigned available=p->allowed[person] & p->awake & ~p->sleep;
    return (available & src) && (available & target) &&
        (p->heavy_bits & BIT(person)) && !(p->migrate_disable & BIT(person)) &&
        !p->policy[person] && p->prio[person]>=MAX_RT_PRIO &&
        (!(p->therm & target) || (p->fits & BIT(person+3)));
}
static int oracle_extra_swap(const struct input *p)
{
    int first, alt;
    unsigned int floor;
    if (!p->active || p->single || p->pin || p->nr != 3 ||
        (p->delay && !p->force) || (!p->feature && !p->force) ||
        p->prime != BIT(7) || p->order[0]<0 || p->order[1]<0 || p->order[2]<0)
        return -1;
    /* Main property matrix uses three distinct native hints. */
    if (p->cpu[0]!=7 || p->cpu[1]!=6 || p->cpu[2]!=4)
        return -1;
    if (p->demand[1] > p->demand[2]) first=1;
    else if (p->demand[1] < p->demand[2]) first=2;
    else {
        int j=0;
        while (p->order[j] == 0) ++j;
        first=p->order[j];
    }
    alt=3-first;
    floor=(unsigned)p->demand[0]+p->th;
    if ((p->th && !(p->fits & 1)) || (unsigned)p->demand[alt]<=floor)
        return -1;
    const unsigned first_dest=BIT(p->cpu[first]), prime=BIT(p->cpu[0]);
    const unsigned available = p->awake & ~p->sleep;
    if ((p->allowed[0] & available & first_dest) &&
        (p->allowed[first] & available & prime))
        return -1;
    if (p->flip || !ordinary_pair_leg(p,0,p->cpu[alt]) ||
        !ordinary_pair_leg(p,alt,p->cpu[0]))
        return -1;
    return alt;
}

static unsigned long matrix, extras, prevented, old_winners;
static void check(const struct input *in)
{
    struct result a=run(old_rearrange_heavy,in), b=run(new_rearrange_heavy,in);
    int extra=oracle_extra_swap(in), i;
    ++matrix;
    if (extra>=0) {
        assert(a.traces==0);
        assert(b.traces==1);
        assert(b.pool==a.pool);
        for(i=0;i<3;++i)
            assert(b.cpu[i]==(i==0?in->cpu[extra]:i==extra?in->cpu[0]:a.cpu[i]));
        ++extras;
    } else {
        assert(b.traces==a.traces && b.pool==a.pool);
        for(i=0;i<3;++i) assert(b.cpu[i]==a.cpu[i]);
        if (a.traces) ++old_winners; else ++prevented;
    }
}

int main(void)
{
    unsigned int a,b,c,d,h,m;
    for(a=0;a<8;++a) for(b=0;b<8;++b) for(c=0;c<8;++c)
    for(d=0;d<8;++d) for(h=0;h<8;++h) for(m=0;m<24;++m) {
        struct input p=defaults;
        static const int other[]={200,201,299,300,301,450};
        p.allowed[0]=mask8(a);p.allowed[1]=mask8(b);p.allowed[2]=mask8(c);
        p.awake=mask8(d);p.sleep=mask8(h);
        p.th=(m&1)?100:0;
        p.therm=(m&2)?BIT(4)|BIT(7):0;
        p.fits=(m&4)?0x3f:7;
        p.demand[2]=other[m/4];
        if (m&8) {p.order[1]=2;p.order[2]=1;}
        if (m&16) p.fits &= ~1U;
        check(&p);
    }
    assert(extras && old_winners && prevented);
    /* Each gate rejects (or preserves the prior ordinary rule) independently. */
    struct input p=defaults;
    check(&p);
    p.single=true;check(&p);p.single=false;
    p.active=false;check(&p);p.active=true;
    p.pin=true;check(&p);p.pin=false;
    p.delay=true;check(&p);p.force=true;check(&p);p.force=false;p.delay=false;
    p.feature=false;check(&p);p.force=true;check(&p);p.force=false;p.feature=true;
    p.prime|=BIT(5);check(&p);p.prime=BIT(7);
    p.nr=1;check(&p);p.nr=2;check(&p);p.nr=3;
    p.cpu[0]=-1;check(&p);p.cpu[0]=7;
    p.order[2]=-1;check(&p);p.order[2]=2;
    p.heavy_bits&=~BIT(2);check(&p);p.heavy_bits=7;
    p.migrate_disable=1;check(&p);p.migrate_disable=BIT(2);check(&p);p.migrate_disable=0;
    p.policy[2]=1;check(&p);p.policy[2]=6;check(&p);p.policy[2]=3;check(&p);p.policy[2]=0;
    p.prio[2]=99;check(&p);p.prio[2]=120;
    p.prio[0]=99;check(&p);p.prio[0]=120; /* PI into RT on ordinary policy */
    p.flip=3;check(&p);p.flip=4;check(&p);p.flip=0;
    /* Reverse leg: only exchanging with the smaller candidate is feasible. */
    p.allowed[0]&=~BIT(6);p.allowed[1]|=BIT(7);check(&p);
    p.allowed[0]|=BIT(6);check(&p); /* if the preferred route is ready, preserve it */
    assert(extras&&old_winners&&prevented);
    printf("snapshot_cases=%lu alternate_only=%lu old_results_preserved=%lu "
           "ordinary_old_winners=%lu no_exchange_or_unchanged=%lu\n",
           matrix,extras,matrix-extras,old_winners,prevented);
    return 0;
}
"""
unit = stub + defs(old, old_order, "old_") + defs(new, new_order, "new_") + main
with tempfile.TemporaryDirectory(prefix="pipeline-exchange-") as t:
    t=Path(t); (t/"choices.c").write_text(unit)
    subprocess.run([os.environ.get("CC","cc"),"-std=gnu11","-O2","-Wall","-Wextra",
        "-Werror","-fsanitize=undefined","-fno-sanitize-recover=all",
        str(t/"choices.c"),"-o",str(t/"choices")],check=True)
    subprocess.run([str(t/"choices")],check=True)
