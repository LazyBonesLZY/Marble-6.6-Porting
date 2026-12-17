#!/usr/bin/env python3
"""Host smoke test for the real WALT fair previous-CPU shortcut (not a scheduler simulation)."""
import pathlib
import subprocess
import sys
import tempfile

root = pathlib.Path(sys.argv[1])
src = (root / "kernel/sched/walt/walt_cfs.c").read_text()
start = src.index("bool select_prev_cpu_fastpath(")
end = src.index("\n}", start) + 2
pre = r"""
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#define READ_ONCE(x) (x)
#define unlikely(x) (x)
#define WALT_LOW_LATENCY_PROCFS_BIT 1U
#define per_cpu(a, i) (a[i])
struct cluster { int id; };
struct walt_rq { struct cluster *cluster; };
struct walt_task_struct { unsigned char low_latency; };
struct task_struct { struct walt_task_struct android_vendor_data1[1]; unsigned *cpus_ptr; };
static struct walt_rq walt_rq[2];
static unsigned int part_haltable_cpus, sysctl_marked_prev_idle_exit_us;
static unsigned int active, idle, halted, reserved, partial, latency, reads;
#define cpu_active(cpu) (active)
#define available_idle_cpu(cpu) (idle)
#define cpu_halted(cpu) (halted)
#define is_reserved(cpu) (reserved)
#define cpu_partial_halted(cpu) (partial)
#define cpumask_test_cpu(cpu, mask) ((*(mask) >> (cpu)) & 1)
#define cpu_rq(cpu) (&walt_rq[(cpu)])
static unsigned int walt_get_idle_exit_latency(struct walt_rq *rq)
{ (void)rq; ++reads; return latency; }
"""
main = r"""
int main(void)
{
    unsigned int allowed, n = 0, changed = 0, budgets[] = {0, 60, 120};
    unsigned int latencies[] = {0, 59, 60, 61, 120, 121};
    struct cluster prev = {0}, start;
    struct task_struct p = { .cpus_ptr = &allowed };
    walt_rq[0].cluster = &prev; walt_rq[1].cluster = &start;
    for (unsigned f = 0; f < 256; ++f)
    for (unsigned order = 0; order < 3; ++order)
    for (unsigned mark = 0; mark < 8; ++mark)
    for (unsigned b = 0; b < sizeof(budgets)/sizeof(*budgets); ++b)
    for (unsigned l = 0; l < sizeof(latencies)/sizeof(*latencies); ++l) {
        active=f&1; idle=f&2; allowed=!!(f&4); halted=f&8; reserved=f&16;
        partial=!!(f&32); part_haltable_cpus=!!(f&64); start.id=!!(f&128);
        bool original = active && idle && allowed && !halted && !reserved &&
            (!start.id || (part_haltable_cpus && ((order==0 && partial) ||
                                                    (order==1 && !partial))));
        p.android_vendor_data1[0].low_latency = mark;
        sysctl_marked_prev_idle_exit_us = budgets[b]; latency=latencies[l]; reads=0;
        bool consult = original && budgets[b] && (mark & 1);
        bool want = original && !(consult && latency > budgets[b]);
        bool got = select_prev_cpu_fastpath(0, 1, order, &p);
        if (got != want || reads != (unsigned)consult) {
            fprintf(stderr, "mask=%u order=%u mark=%u budget=%u latency=%u\n",
                    f, order, mark, budgets[b], latency);
            return 1;
        }
        changed += (got != original); ++n;
    }
    printf("%u combinations: %u intentional shortcut declines\n", n, changed);
    return changed == 0;
}
"""
with tempfile.TemporaryDirectory() as d:
    exe = pathlib.Path(d) / "check"
    subprocess.run(["cc", "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                    "-x", "c", "-", "-o", str(exe)],
                   input=pre + src[start:end] + main, text=True, check=True)
    subprocess.run([str(exe)], check=True)
