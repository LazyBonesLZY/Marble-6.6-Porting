#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Compare real old/new WALT candidate selection on bounded CPU snapshots."""
from pathlib import Path
import subprocess
import sys
import tempfile

name = Path("kernel/sched/walt/walt_cfs.c")
text = (Path(sys.argv[1]).resolve() / name).read_text()
patch = Path(__file__).resolve().parents[1] / "patches/kernel/oplus-walt-pipeline-candidate-eligibility.patch"

def definition(code, start):
    i = code.index(start)
    return code[i:code.index("\n}", i) + 2] + "\n"

stub = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#define nr_cpu_ids 4
#define BITS (1U << nr_cpu_ids)
#define BIT(c) (1U << (c))
#define READ_ONCE(x) (x)
typedef unsigned int cpumask_t;
struct task_struct { const cpumask_t *cpus_ptr; bool pipeline_active; };
struct rq { struct task_struct *curr; };
static struct task_struct tasks[nr_cpu_ids];
static struct rq rqs[nr_cpu_ids];
static unsigned int cpus_for_pipeline, active_mask, halt_mask;
static bool pipeline_in_progress(void) { return true; }
static bool walt_pipeline_low_latency_task(struct task_struct *p) { return p->pipeline_active; }
static struct rq *cpu_rq(int cpu)
{
    assert(cpu >= 0 && cpu < nr_cpu_ids);
    return &rqs[cpu];
}
static bool cpumask_test_cpu(int cpu, const cpumask_t *mask)
{
    assert(cpu >= 0 && cpu < nr_cpu_ids);
    return *mask & BIT(cpu);
}
#define cpu_active(c) cpumask_test_cpu((c), &active_mask)
#define cpu_halted(c) cpumask_test_cpu((c), &halt_mask)
#define for_each_cpu(i,m) for ((i)=0; (i)<nr_cpu_ids; ++(i)) if (cpumask_test_cpu(i,m))
"""
main = r"""
int main(void)
{
    unsigned long cases=0, repaired=0, valid_same=0;
    for (unsigned cpu=0;cpu<nr_cpu_ids;++cpu)
        rqs[cpu].curr=&tasks[cpu];
    for (unsigned allowed=0;allowed<BITS;++allowed)
    for (active_mask=0;active_mask<BITS;++active_mask)
    for (halt_mask=0;halt_mask<BITS;++halt_mask)
    for (cpus_for_pipeline=0;cpus_for_pipeline<BITS;++cpus_for_pipeline)
    for (unsigned busy=0;busy<BITS;++busy) {
        struct task_struct p = { &allowed, true };
        unsigned eligible=allowed & active_mask & ~halt_mask;
        unsigned free_cp=eligible & cpus_for_pipeline & ~busy;
        for (unsigned cpu=0;cpu<nr_cpu_ids;++cpu)
            tasks[cpu].pipeline_active=!!(busy & BIT(cpu));
        for (int assigned=-1;assigned<=nr_cpu_ids;++assigned)
        for (int prev=-1;prev<=nr_cpu_ids;++prev) {
            int expected=-1;
            if (assigned >= 0 && assigned < nr_cpu_ids && (eligible & BIT(assigned))) {
                expected=assigned;
                if (busy & BIT(assigned)) {
                    if (prev >= 0 && prev < nr_cpu_ids && (free_cp & BIT(prev)))
                        expected=prev;
                    else if (free_cp)
                        expected=__builtin_ctz(free_cp);
                }
            }
            int got=walt_choose_pipeline_cpu(&p,prev,assigned);
            if (got != expected) {
                fprintf(stderr,"allowed=%x active=%x halted=%x pipe=%x busy=%x assigned=%d prev=%d got=%d expected=%d\n",
                        allowed,active_mask,halt_mask,cpus_for_pipeline,busy,assigned,prev,got,expected);
                return 1;
            }
            if (assigned >= 0 && assigned < nr_cpu_ids && prev >= 0 && prev < nr_cpu_ids) {
                int old=before(&p,prev,assigned);
                if (old >= 0 && !(eligible & BIT(old))) {
                    if (got == old)
                        return 2;
                    repaired++;
                } else {
                    if (got != old)
                        return 3;
                    valid_same++;
                }
            }
            ++cases;
        }
    }
    printf("%lu cases; %lu invalid old selections filtered; %lu valid old results preserved\n",
           cases,repaired,valid_same);
    return !repaired || !valid_same;
}
"""
with tempfile.TemporaryDirectory() as d:
    work = Path(d)
    p = work / name
    p.parent.mkdir(parents=True)
    p.write_text(text)
    # Reconstruct the historical step; manual placement has its own full test.
    if "walt_pipeline_wake_eligible(" in text:
        subprocess.run(["git", "apply", "--reverse", "--include=" + str(name),
                        patch.with_name("marble-walt-manual-pipeline-eligible-slot.patch")],
                       cwd=work, check=True)
        text = p.read_text()
    later = patch.with_name("oplus-walt-bulk-wakeup-eligibility.patch")
    for replay in (later, patch):
        subprocess.run(["git", "apply", "--reverse", str(replay)], cwd=work, check=True)
    previous = p.read_text()
    begin = previous.index("\tif (pipeline_in_progress() &&",
                           previous.index("int walt_find_energy_efficient_cpu("))
    end = previous.index("\n\t\tbest_energy_cpu = pipeline_cpu;", begin)
    old = ("static int before(struct task_struct *p, int prev_cpu, int pipeline_cpu)\n{\n"
           + previous[begin:end] + "\n\t\treturn pipeline_cpu;\n\t}\n\treturn -1;\n}\n")
    code = (stub + definition(text, "static bool walt_wake_cpu_eligible(") +
            definition(text, "static int walt_choose_pipeline_cpu(") + old + main)
    exe = work / "matrix"
    subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2",
                    "-x", "c", "-", "-o", str(exe)],
                   input=code, text=True, check=True)
    subprocess.run([str(exe)], check=True)

