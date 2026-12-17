#!/usr/bin/env python3
"""Compare real old/new RT selectors with fixed runqueue snapshots; no target execution."""
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

name = Path("kernel/sched/walt/walt_rt.c")
source = Path(sys.argv[1]).resolve() / name
patch = Path(__file__).resolve().parents[1] / "patches/kernel/oplus-walt-marked-rt-idle-exit.patch"

def selector(path, function):
    text = path.read_text()
    start = text.index("static void walt_rt_energy_aware_wake_cpu(")
    end = text.index("\n}", start) + 2
    return text[start:end].replace("walt_rt_energy_aware_wake_cpu(", function + "(", 1)

stub = r"""
#include <stdbool.h>
#include <stdio.h>
#include <limits.h>
#define N 4
#define BIT(c) (1u << (c))
#define READ_ONCE(x) (x)
#define unlikely(x) (x)
#define WALT_LOW_LATENCY_PROCFS_BIT 1U
#define for_each_cpu_and(i,a,b) for ((i)=0;(i)<N;(i)++) if ((a)->bits & (b)->bits & BIT(i))
struct cpumask {unsigned bits;};
struct walt_task_struct {unsigned char low_latency;};
struct task_struct {struct walt_task_struct android_vendor_data1[1]; int prev, lt;};
struct rq {struct task_struct *curr; unsigned int latency;};
static struct task_struct tasks[N];
static struct rq queues[N];
static struct cpumask cpu_array[2][3] = {{{3},{4},{8}},{{4},{8},{3}}};
static int num_sched_clusters=3, depth, boost, silver, walt_disabled;
static unsigned sysctl_marked_rt_idle_exit_us, active, halt, irq, over, idle, load_snapshot[N], cum[N];
#define task_cpu(t) ((t)->prev)
#define task_util(t) (0UL)
#define rt_boost_on_big() (boost)
#define rcu_read_lock() (++depth)
#define rcu_read_unlock() (--depth)
#define soc_feat(x) (silver)
#define trace_sched_cpu_util(c,m) ((void)0)
#define cpu_rq(c) (&queues[c])
#define cpu_active(c) (active & BIT(c))
#define cpu_halted(c) (halt & BIT(c))
#define sched_cpu_high_irqload(c) (irq & BIT(c))
#define __cpu_overutilized(c,u) ((void)(u),over & BIT(c))
#define cpu_util(c) (load_snapshot[c])
#define cpu_util_cum(c) (cum[c])
#define walt_low_latency_task(t) ((t)->lt)
#define walt_nr_rtg_high_prio(c) (0)
#define available_idle_cpu(c) (idle & BIT(c))
#define walt_get_idle_exit_latency(q) ((q)->latency)
"""
main = r"""
int main(void) {
  unsigned long cases=0, changes=0, rescues=0;
  struct task_struct waking={0};
  for (unsigned f=0;f<256;++f)
  for (unsigned mask=0;mask<16;++mask)
  for (unsigned scenario=0;scenario<16;++scenario)
  for (unsigned mark=0;mark<4;++mark)
  for (unsigned budget=0;budget<=60;budget+=60) {
    int ret=scenario!=10, seed=scenario==11?1:-1;
    unsigned deep=0; idle=0; active=scenario==2?5:15;
    halt=scenario==3?2:0; irq=scenario==4?4:0; over=scenario==5?1:0;
    walt_disabled=scenario==9; silver=scenario&1; boost=scenario&2;
    waking.prev=(int)(scenario%4); waking.android_vendor_data1[0].low_latency=mark;
    sysctl_marked_rt_idle_exit_us=budget;
    for (unsigned c=0;c<N;++c) {
      unsigned state=(f>>(2*c))&3; if (state) idle|=BIT(c);
      queues[c].latency=(unsigned[]){0,15,60,61}[state];
      queues[c].curr=&tasks[c]; tasks[c].lt=scenario==6 && c==1;
      load_snapshot[c]=scenario==7?0:((scenario+c)%3); cum[c]=(scenario^c)%3;
      if ((idle & BIT(c)) && queues[c].latency>budget) deep|=BIT(c);
    }
    struct cpumask allowed={mask}, filtered={mask & ~deep};
    int orig=seed, want=seed, got=seed;
    before(&waking,&allowed,ret,&orig);
    if (seed<0 && budget && (mark&1) && !walt_disabled && ret) {
      before(&waking,&filtered,ret,&want);
      if (want<0) { if (orig>=0) ++rescues; want=orig; }
    } else want=orig;
    after(&waking,&allowed,ret,&got);
    if (got!=want || allowed.bits!=mask || depth) {
      fprintf(stderr,"state=%u mask=%u scenario=%u mark=%u budget=%u: got %d expected %d\n",
              f,mask,scenario,mark,budget,got,want); return 1;
    }
    changes+=(got!=orig); ++cases;
  }
  printf("%lu comparisons, %lu different targets, %lu original-target fallbacks\n",
         cases,changes,rescues);
  return !changes || !rescues;
}
"""
with tempfile.TemporaryDirectory() as d:
    work = Path(d)
    old = work / name
    old.parent.mkdir(parents=True)
    shutil.copyfile(source, old)
    subprocess.run(["git", "apply", "--reverse", "--include=" + str(name), str(patch)],
                   cwd=work, check=True)
    exe = work / "compare"
    subprocess.run(["cc", "-x", "c", "-", "-std=c11", "-O2", "-Wall", "-Wextra",
                    "-Werror", "-o", str(exe)], text=True, check=True,
                   input=stub + selector(old, "before") + selector(source, "after") + main)
    subprocess.run([str(exe)], check=True)
