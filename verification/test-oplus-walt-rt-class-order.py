#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check real WALT RT ranking against independent tuple ordering of snapshots."""
from pathlib import Path
import subprocess
import sys
import tempfile

name = Path("kernel/sched/walt/walt_rt.c")
source = (Path(sys.argv[1]).resolve() / name).read_text()
patch = Path(__file__).resolve().parents[1] / "patches/kernel/oplus-walt-rt-latency-class-order.patch"

def extract(text, new_name):
    symbol = "walt_rt_energy_aware_wake_cpu"
    begin = text.index("static void " + symbol + "(")
    end = text.index("\n}", begin) + 2
    return text[begin:end].replace(symbol + "(", new_name + "(", 1) + "\n"

stub = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <limits.h>
#define NUM 4
#define BIT(c) (1U<<(c))
#define READ_ONCE(x) (x)
#define unlikely(x) (x)
#define WALT_LOW_LATENCY_PROCFS_BIT 1
#define for_each_cpu_and(i,a,b) for ((i)=0;(i)<NUM;(i)++) if ((a)->bits & (b)->bits & BIT(i))
struct cpumask { unsigned int bits; };
struct walt_task_struct { unsigned char low_latency; };
struct task_struct { struct walt_task_struct android_vendor_data1[1]; int prev; bool latency; };
struct rq { struct task_struct *curr; unsigned int exit_us; };
static struct rq queues[NUM];
static struct task_struct tasks[NUM];
static struct cpumask cpu_array[2][2]={{{3},{12}},{{12},{3}}};
static const int num_sched_clusters=2, walt_disabled=0;
static unsigned int active, paused, irq, over, idle, rtg, boost, depth, sysctl_marked_rt_idle_exit_us;
static unsigned int load_snapshot[NUM], window[NUM];

#define task_cpu(t) ((t)->prev)
#define task_util(t) ((void)(t),0UL)
#define rt_boost_on_big() (!!boost)
#define rcu_read_lock() (++depth)
#define rcu_read_unlock() (--depth)
#define soc_feat(x) (false)
#define trace_sched_cpu_util(c,m) ((void)(c),(void)(m))
#define cpu_active(c) (active & BIT(c))
#define cpu_halted(c) (paused & BIT(c))
#define sched_cpu_high_irqload(c) (irq & BIT(c))
#define __cpu_overutilized(c,u) ((void)(u),over & BIT(c))
#define available_idle_cpu(c) (idle & BIT(c))
#define walt_get_idle_exit_latency(q) ((q)->exit_us)
#define cpu_rq(c) (&queues[c])
#define cpu_util(c) (load_snapshot[c])
#define cpu_util_cum(c) (window[c])
#define walt_low_latency_task(t) ((t)->latency)
#define walt_nr_rtg_high_prio(c) ((rtg & BIT(c)) != 0)
"""
main = r"""
static int protected_cpu(int cpu)
{
    return tasks[cpu].latency || (rtg & BIT(cpu));
}

/* Within a cluster: protection, instantaneous load, residency, idle, history. */
static bool better(int x,int y,int previous_cpu)
{
    if (y<0)
        return true;
    unsigned a[]={protected_cpu(x),load_snapshot[x],x!=previous_cpu,
                  queues[x].exit_us,window[x]};
    unsigned b[]={protected_cpu(y),load_snapshot[y],y!=previous_cpu,
                  queues[y].exit_us,window[y]};
    for (unsigned i=0;i<sizeof(a)/sizeof(*a);i++)
        if (a[i]!=b[i])
            return a[i]<b[i];
    return x>y;
}

static int expected(unsigned eligible, unsigned budget, int previous_cpu)
{
    for (int cluster=0;cluster<num_sched_clusters;cluster++) {
        unsigned in_cluster=eligible & cpu_array[boost][cluster].bits;
        int target=-1;
        for (int cpu=0;cpu<NUM;cpu++)
            if ((in_cluster & BIT(cpu)) &&
                (!budget || !(idle & BIT(cpu)) || queues[cpu].exit_us <= budget) &&
                better(cpu,target,previous_cpu))
                target=cpu;
        if (target>=0)
            return target;
    }
    return -1;
}

int main(void)
{
    unsigned long cases=0, corrected=0, corrected_prev=0, deep_fallback=0;
    struct task_struct incoming={0};
    for (unsigned mask=0;mask<16;mask++)
    for (unsigned protected=0;protected<16;protected++)
    for (unsigned profile=0;profile<16;profile++)
    for (unsigned state=0;state<12;state++)
    for (int prev=0;prev<NUM;prev++)
    for (boost=0;boost<2;boost++)
    for (unsigned knob=0;knob<3;knob++) {
        struct cpumask allowed={mask};
        active=profile&1 ? 13 : 15;
        paused=profile&2 ? 2 : 0;
        irq=profile&4 ? 4 : 0;
        over=profile&8 ? 8 : 0;
        unsigned eligible=mask & active & ~(paused|irq|over);
        /* In a real runqueue a low-latency runner/queued task is not idle. */
        rtg=protected & (state&1 ? 5 : 10);
        idle=(state | 5) & ~protected;
        for (int cpu=0;cpu<NUM;cpu++) {
            tasks[cpu].latency=(protected & ~rtg & BIT(cpu)) != 0;
            queues[cpu].curr=&tasks[cpu];
            queues[cpu].exit_us=(idle & BIT(cpu)) ? (cpu+state)%2 ? 80 : 15 : 0;
            load_snapshot[cpu]=(state<8 ? state + cpu/2 : state+cpu)%4;
            window[cpu]=(cpu+state+profile)%7;
        }
        incoming.prev=prev;
        incoming.android_vendor_data1[0].low_latency=knob==1;
        sysctl_marked_rt_idle_exit_us=knob ? 60 : 0;
        int want=expected(eligible,knob==1 ? 60 : 0,prev);
        if (want<0 && knob==1) {
            want=expected(eligible,0,prev);
            deep_fallback+=want>=0;
        }
        int old=-1,new=-1;
        before(&incoming,&allowed,1,&old);
        after(&incoming,&allowed,1,&new);
        if (new!=want || depth || allowed.bits!=mask) {
            fprintf(stderr,"mask=%x protected=%x profile=%u state=%u prev=%d boost=%u knob=%u: got=%d expect=%d\n",
                    mask,protected,profile,state,prev,boost,knob,new,want);
            return 1;
        }
        if (new!=old) {
            if (new<0 || old<0 || !protected_cpu(old) || protected_cpu(new) ||
                load_snapshot[old]!=load_snapshot[new])
                return 2;
            corrected++;
            corrected_prev+=old==prev;
        }
        ++cases;
    }
    printf("%lu cases; %lu cross-class ties corrected (%lu previous-CPU ties); %lu depth fallbacks kept\n",
           cases,corrected,corrected_prev,deep_fallback);
    // A four-CPU cluster can cause the old order to choose a busier
    // unprotected CPU later, after wrongly rejecting the less-loaded one.
    cpu_array[0][0].bits=15; cpu_array[0][1].bits=0;
    boost=idle=paused=rtg=irq=over=sysctl_marked_rt_idle_exit_us=0;
    active=15;
    incoming.prev=0;
    for (int cpu=0;cpu<NUM;cpu++) {
        tasks[cpu].latency=cpu==0;
        queues[cpu].exit_us=0;
        load_snapshot[cpu]=cpu==0 ? 2 : (unsigned)cpu+1;
        window[cpu]=0;
    }
    struct cpumask all={15};
    int previously=-1, now=-1;
    before(&incoming,&all,1,&previously);
    after(&incoming,&all,1,&now);
    if (previously!=2 || now!=1 || depth || all.bits!=15)
        return 3;
    puts("four-CPU cluster case: skipped suitable lower-load CPU is now chosen");
    return !corrected || !corrected_prev || !deep_fallback;
}
"""
with tempfile.TemporaryDirectory() as d:
    root=Path(d)
    p=root / name
    p.parent.mkdir(parents=True)
    p.write_text(source)
    subprocess.run(["git", "apply", "--reverse", str(patch)], cwd=root, check=True)
    exe=root / "matrix"
    code=stub+extract(p.read_text(),"before")+extract(source,"after")+main
    subprocess.run(["cc","-std=c11","-Wall","-Wextra","-Werror","-O2","-x","c","-","-o",str(exe)],
                   input=code,text=True,check=True)
    subprocess.run([str(exe)],check=True)

