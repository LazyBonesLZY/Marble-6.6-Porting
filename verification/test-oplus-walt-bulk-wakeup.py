#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Test actual WALT early-return and later exclusion decisions with CPU snapshots."""
from pathlib import Path
import subprocess
import sys
import tempfile

name = Path("kernel/sched/walt/walt_cfs.c")
text = (Path(sys.argv[1]).resolve() / name).read_text()
patch = Path(__file__).resolve().parents[1] / "patches/kernel/oplus-walt-bulk-wakeup-eligibility.patch"

def definition(code, start):
    i = code.index(start)
    return code[i:code.index("\n}", i) + 2] + "\n"

def extract_decisions(code, amended):
    """Use the real fast-path statements, not a rewritten C decision."""
    entry = code.index("int walt_find_energy_efficient_cpu(")
    key = ("\tbulk_wakeup = walt_bulk_wake_eligible(" if amended
           else "\tif (walt_is_many_wakeup(sibling_count_hint)")
    begin = code.index(key, entry)
    end = code.index("\tif (unlikely(!cpu_array))", begin)
    skip = code.index("\tfbt_env.skip_cpu =", end)
    skip_end = code.index(";", skip) + 1
    assert code.index("walt_find_best_target(NULL, candidates", skip_end) > skip_end
    name = "after" if amended else "before"
    decl = "\tbool bulk_wakeup;\n" if amended else ""
    return (f"static int {name}(struct task_struct *p, int prev_cpu, int cpu, "
            + "int sibling_count_hint, int *skipped)\n{\n" + decl
            + code[begin:end] + code[skip:skip_end].replace("fbt_env.skip_cpu", "*skipped")
            + "\n\treturn -1;\n}\n")

stub = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#define nr_cpu_ids 4
#define MAXMASK (1U<<nr_cpu_ids)
#define BIT(c) (1U<<(c))
typedef unsigned int cpumask_t;
struct task_struct { const cpumask_t *cpus_ptr; };
static unsigned int active, halted, sysctl_sched_many_wakeup_threshold;
static bool cpumask_test_cpu(int cpu, const cpumask_t *mask)
{
    assert(cpu >= 0 && cpu < nr_cpu_ids);
    return *mask & BIT(cpu);
}
#define cpu_active(cpu) cpumask_test_cpu((cpu), &active)
#define cpu_halted(cpu) cpumask_test_cpu((cpu), &halted)
"""
main = r"""
int main(void)
{
    const unsigned int limits[] = {2, 8, 1000};
    const int counts[] = {0, 1, 2, 3, 7, 8, 9, 999, 1000, 1001};
    unsigned long cases=0, corrected_shortcuts=0, restored_waker=0, healthy=0;
    for (unsigned int mask=0;mask<MAXMASK;mask++)
    for (active=0;active<MAXMASK;active++)
    for (halted=0;halted<MAXMASK;halted++)
    for (int prev=-1;prev<=nr_cpu_ids;prev++)
    for (int cpu=0;cpu<nr_cpu_ids;cpu++)
    for (unsigned ti=0;ti<sizeof(limits)/sizeof(*limits);ti++)
    for (unsigned ni=0;ni<sizeof(counts)/sizeof(*counts);ni++) {
        const unsigned int eligible=mask & active & ~halted;
        const bool valid=prev>=0 && prev<nr_cpu_ids && (eligible & BIT(prev));
        const bool bulk=(unsigned)counts[ni] >= limits[ti];
        const bool fast=bulk && valid && prev!=cpu;
        const int want_fast=fast ? prev : -1;
        const int want_skip=fast ? -2 : (bulk && valid ? cpu : -1);
        struct task_struct p={&mask};
        int skip=-2;
        sysctl_sched_many_wakeup_threshold=limits[ti];
        int result=after(&p,prev,cpu,counts[ni],&skip);
        if (result!=want_fast || skip!=want_skip) {
            fprintf(stderr,"mask=%x active=%x paused=%x prev=%d current=%d threshold=%u count=%d result=%d skip=%d\n",
                    mask,active,halted,prev,cpu,limits[ti],counts[ni],result,skip);
            return 1;
        }
        if (prev>=0 && prev<nr_cpu_ids) {
            int previous_skip=-2;
            int previous=before(&p,prev,cpu,counts[ni],&previous_skip);
            // Ordinary wakeups and eligible previous CPUs must behave exactly as before.
            if (!bulk || valid) {
                if (previous!=result || previous_skip!=skip)
                    return 2;
                healthy++;
            } else {
                corrected_shortcuts+=previous>=0 && result<0;
                restored_waker+=previous<0 && previous_skip==cpu &&
                                skip==-1 && (eligible & BIT(cpu));
            }
        }
        cases++;
    }
    printf("%lu cases; %lu unusable fast returns rejected; %lu waker candidates restored; %lu unchanged eligible cases\n",
           cases,corrected_shortcuts,restored_waker,healthy);
    return !corrected_shortcuts || !restored_waker || !healthy;
}
"""
with tempfile.TemporaryDirectory() as d:
    work=Path(d)
    p=work / name
    p.parent.mkdir(parents=True)
    p.write_text(text)
    # Reconstruct the historical step; manual placement has its own full test.
    if "walt_pipeline_wake_eligible(" in text:
        subprocess.run(["git", "apply", "--reverse", "--include=" + str(name),
                        patch.with_name("marble-walt-manual-pipeline-eligible-slot.patch")],
                       cwd=work, check=True)
        text = p.read_text()
    subprocess.run(["git", "apply", "--reverse", str(patch)], cwd=work, check=True)
    old=p.read_text()
    code=(stub + definition(text, "static inline bool walt_is_many_wakeup(")
          + definition(text, "static bool walt_wake_cpu_eligible(")
          + definition(text, "static inline bool walt_bulk_wake_eligible(")
          + extract_decisions(old, False) + extract_decisions(text, True) + main)
    exe=work / "matrix"
    subprocess.run(["cc", "-Wall", "-Wextra", "-Wno-sign-compare", "-Werror",
                    "-O2", "-std=c11", "-x", "c", "-", "-o", str(exe)],
                   input=code, text=True, check=True)
    subprocess.run([str(exe)], check=True)

