#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Compare the real RT packing and ordinary selectors, including deep fallback."""
import pathlib
import runpy
import subprocess
import tempfile

fixture = runpy.run_path(str(pathlib.Path(__file__).with_name("test-oplus-walt-rt-cluster-packing.py")))
extract = fixture["extract"]
repo, walt, header = (fixture[k] for k in ("repo", "walt", "header"))
rt, h = (fixture["src"][k] for k in (walt, header))
cpupri = fixture["cpupri"]
prelude = fixture["prelude"].split("/* Ordinary ranking itself")[0].replace(
    "struct walt_task_struct { struct cpumask reduce_mask; };",
    "struct walt_task_struct { struct cpumask reduce_mask; unsigned low_latency; };",
)
config = fixture["cases"].split("static int oracle")[0]

model = r"""
#define WALT_LOW_LATENCY_PROCFS_BIT BIT(0)
#define likely(x) (x)
#undef rcu_read_lock
#undef rcu_read_unlock
#define rcu_read_lock() (++rcu_depth)
#define rcu_read_unlock() do { if (--rcu_depth < 0) abort(); } while (0)
#define task_cpu(p) ((p)->cpu)
#define rt_boost_on_big() false
#define soc_feat(x) false
#define sched_cpu_high_irqload(cpu) (irq_mask & BIT(cpu))
#define __cpu_overutilized(cpu,tu) ((void)(tu), over_mask & BIT(cpu))
#define walt_low_latency_task(tsk) false
#define walt_nr_rtg_high_prio(cpu) false
#undef cpu_util
static unsigned modeled_cpu_util(int cpu) { return util[cpu]; }
#define cpu_util(cpu) modeled_cpu_util(cpu)
#define cpu_util_cum(cpu) (modeled_cpu_util(cpu) + (unsigned)(cpu))
#define available_idle_cpu(cpu) (idle_mask & BIT(cpu))
static int rcu_depth, idle_reads, halt_during_search = -1;
static int num_sched_clusters = 2;
static unsigned sysctl_marked_rt_idle_exit_us, idle_mask, irq_mask, over_mask;
static unsigned exit_latency[MAX_CPUS];
static struct cpumask cpu_array[2][2];

static unsigned int walt_get_idle_exit_latency(struct rq *rq)
{
    if (rcu_depth <= 0)
        abort();
    ++idle_reads;
    return exit_latency[rq - queue];
}

static void trace_sched_cpu_util(int cpu, struct cpumask *m)
{
    ++ordinary_calls;
    if (halt_during_search >= 0)
        halt.bits |= BIT(halt_during_search);
}
"""

cases = r"""
struct answer { int path, cpu, reads; unsigned mask; };
static struct answer run(bool after, bool push, int ret, struct cpumask lowest,
                         int wake_flags, int seed)
{
    idle_reads = ordinary_calls = 0;
    traced_cpu = traced_fast = -9;
    local_cpu_mask.bits = ~0U;
    int pick = seed;
    if (push) {
        if (after)
            walt_rt_find_lowest_rq(NULL, &task, &lowest, ret, &pick);
        else
            before_push(NULL, &task, &lowest, ret, &pick);
    } else {
        if (after)
            walt_select_task_rq_rt(NULL, &task, task.cpu, SD_BALANCE_WAKE, wake_flags, &pick);
        else
            before_wake(NULL, &task, task.cpu, SD_BALANCE_WAKE, wake_flags, &pick);
    }
    if (rcu_depth || traced_cpu != pick || (pick >= 0 && !cpumask_test_cpu(pick, &allowed)))
        abort();
    return (struct answer){traced_fast, pick, idle_reads, lowest.bits};
}

static void setup(unsigned shape, unsigned flags, unsigned mark)
{
    configure(shape, ((flags & BIT(2)) ? BIT(0) : 0) |
                     ((flags & BIT(3)) ? BIT(2) : 0) |
                     ((flags & BIT(4)) ? BIT(3) : 0) |
                     ((flags & BIT(5)) ? BIT(11) : 0) |
                     ((flags & BIT(8)) ? BIT(10) : 0));
    if (flags & BIT(6))
        task.uclamp[0] = 900; /* cpupri's priority-only fallback. */
    sysctl_marked_rt_idle_exit_us = flags & BIT(0) ? 60 : 0;
    wts->low_latency = mark;
    if (flags & BIT(1))
        wts->reduce_mask.bits = 0x57;
    idle_mask = flags & BIT(9) ? span() : ((flags & BIT(10)) ? 0x55 : 0xff);
    irq_mask = flags & BIT(7) ? 0x06 : 0;
    over_mask = flags & BIT(7) ? 0xf8 : 0;
    softirq[task.cpu] = flags & BIT(11);
    sysctl_sched_sync_hint_enable = !!(flags & BIT(12));
    for (unsigned c = 0; c < nr_cpu_ids; ++c) {
        exit_latency[c] = flags & BIT(9) ? 200 :
                          (unsigned[]){61,60,0,61,15,61,60,200}[c];
        if (queue[c].rt.rt_nr_running || softirq[c])
            idle_mask &= ~BIT(c);
    }
    cpu_array[0][0] = cpu_array[1][1] = cluster[0].cpus;
    cpu_array[0][1] = cpu_array[1][0] = cluster[1].cpus;
    fill_cpupri();
}

static unsigned deep_cpus(void)
{
    unsigned deep = 0;
    for (unsigned c = 0; c < nr_cpu_ids; ++c)
        if ((idle_mask & BIT(c)) && exit_latency[c] > sysctl_marked_rt_idle_exit_us)
            deep |= BIT(c);
    return deep;
}

int main(void)
{
    unsigned n = 0, untouched = 0, shallower_pack = 0, shallower_search = 0, restored = 0;
    for (unsigned shape = 0; shape < 2; ++shape)
    for (unsigned flags = 0; flags < BIT(13); ++flags)
    for (unsigned mark = 0; mark < 3; ++mark) {
        setup(shape, flags, mark);
        struct cpumask lowest = {0};
        int ret = cpupri_find_fitness(&task_rq(&task)->rd->cpupri, &task, &lowest,
                                      walt_rt_task_fits_capacity);
        for (unsigned push = 0; push < 2; ++push) {
            unsigned old_reduce = wts->reduce_mask.bits;
            int wf = sysctl_sched_sync_hint_enable ? WF_SYNC : 0;
            struct answer old = run(false, push, ret, lowest, wf, -1);
            struct answer now = run(true, push, ret, lowest, wf, -1);
            bool enabled = sysctl_marked_rt_idle_exit_us &&
                           (mark & WALT_LOW_LATENCY_PROCFS_BIT);
            unsigned too_deep = deep_cpus();
            bool can_defer = enabled && old.path == CLUSTER_PACKING_FASTPATH &&
                             (too_deep & BIT(old.cpu));
            int want_path = old.path, want_cpu = old.cpu;
            if (can_defer) {
                /* Ask the old packing function for the first admissible
                 * candidate after removing only the deep members of the hint.
                 */
                wts->reduce_mask.bits &= ~too_deep;
                int in_budget = old_pack(&task, wts, ret, push ? 2 : 1);
                wts->reduce_mask.bits = old_reduce;
                if (in_budget >= 0) {
                    ++shallower_pack;
                    want_cpu = in_budget;
                } else {
                    struct cpumask reduced = {lowest.bits & old_reduce};
                    int ordinary = -1;
                    if (!cpumask_empty(&reduced))
                        walt_rt_energy_aware_wake_cpu(&task, &reduced, ret, &ordinary);
                    if (ordinary < 0)
                        walt_rt_energy_aware_wake_cpu(&task, &lowest, ret, &ordinary);
                    if (ordinary >= 0 && !(too_deep & BIT(ordinary)) &&
                        ((!push && softirq[task.cpu]) ||
                         task.prio < queue[ordinary].rt.highest_prio.curr)) {
                        ++shallower_search;
                        want_path = NONE;
                        want_cpu = ordinary;
                    } else {
                        ++restored;
                    }
                }
            } else {
                ++untouched;
            }
            if (now.path != want_path || now.cpu != want_cpu ||
                now.mask != old.mask || wts->reduce_mask.bits != old_reduce ||
                (!enabled && now.reads != old.reads) || rcu_depth) {
                fprintf(stderr, "shape=%u flags=%#x mark=%u push=%u ret=%d got=%d/%d want=%d/%d\n",
                        shape, flags, mark, push, ret, now.path, now.cpu, want_path, want_cpu);
                return 1;
            }
            ++n;
        }
    }

    /* Restore must recheck the packed CPU, rather than use a stale hint if
     * the ordinary scan sees it enter a WALT halt in the meantime.
     */
    setup(0, BIT(0) | BIT(9), WALT_LOW_LATENCY_PROCFS_BIT);
    wts->reduce_mask.bits = BIT(0);
    struct cpumask lowest = {0};
    int ret = cpupri_find_fitness(&task_rq(&task)->rd->cpupri, &task, &lowest,
                                  walt_rt_task_fits_capacity);
    struct answer stock = run(false, false, ret, lowest, 0, -1);
    if (stock.path != CLUSTER_PACKING_FASTPATH || stock.cpu != 0)
        abort();
    halt_during_search = 0;
    struct answer changed = run(true, false, ret, lowest, 0, -1);
    if (changed.path == CLUSTER_PACKING_FASTPATH || changed.cpu <= 0)
        abort();
    halt_during_search = -1;

    /* A caller-provided target must not turn on the optional budget. */
    setup(0, BIT(0) | BIT(9), WALT_LOW_LATENCY_PROCFS_BIT);
    ret = cpupri_find_fitness(&task_rq(&task)->rd->cpupri, &task, &lowest,
                              walt_rt_task_fits_capacity);
    stock = run(false, true, ret, lowest, 0, 7);
    changed = run(true, true, ret, lowest, 0, 7);
    if (changed.path != stock.path || changed.cpu != stock.cpu || changed.reads != stock.reads)
        abort();

    printf("%u actual wake/push snapshots: %u unchanged without a deep pack; "
           "%u in-budget pack replacements, %u in-budget ordinary targets, "
           "%u original deep pack fallbacks; RCU, halt during scan and preselected checks passed\n",
           n, untouched, shallower_pack, shallower_search, restored);
    return !(untouched && shallower_pack && shallower_search && restored);
}
"""

with tempfile.TemporaryDirectory() as directory:
    work = pathlib.Path(directory)
    p = work / walt
    p.parent.mkdir(parents=True)
    p.write_text(rt)
    subprocess.run(["git", "apply", "--reverse", str(
        repo / "patches/kernel/oplus-walt-rt-packing-idle-budget.patch")], cwd=work, check=True)
    old = p.read_text()
    assert extract(old, "walt_rt_energy_aware_wake_cpu") == extract(rt, "walt_rt_energy_aware_wake_cpu")
    enums = rt[rt.index("enum rt_fastpaths"):rt.index("static void walt_select_task_rq_rt")]
    code = (
        prelude + model +
        "".join(extract(cpupri, name) for name in
                ("convert_prio", "__cpupri_find", "cpupri_find", "cpupri_find_fitness")) +
        "".join(extract(h, name) for name in
                ("walt_cluster_packing_freq_ok", "cpu_cluster", "walt_find_and_choose_cluster_packing_cpu")) +
        "".join(extract(rt, name) for name in
                ("walt_rt_task_fits_capacity", "walt_rt_energy_aware_wake_cpu",
                 "walt_rt_packing_over_idle_budget", "walt_rt_cluster_packing_cpu",
                 "walt_rt_pack_or_find_cpu", "walt_should_honor_rt_sync")) +
        extract(old, "walt_rt_cluster_packing_cpu", "old_pack") + enums +
        extract(rt, "walt_select_task_rq_rt") +
        extract(rt, "walt_rt_find_lowest_rq") +
        extract(old, "walt_select_task_rq_rt", "before_wake").replace(
            "walt_rt_cluster_packing_cpu(", "old_pack(") +
        extract(old, "walt_rt_find_lowest_rq", "before_push").replace(
            "walt_rt_cluster_packing_cpu(", "old_pack(") +
        config + cases
    )
    exe = work / "rtbudget"
    subprocess.run(["cc", "-O2", "-Wall", "-Wextra", "-Werror", "-fno-strict-aliasing",
                    "-Wno-unused-parameter", "-Wno-unused-but-set-variable",
                    "-Wno-sign-compare", "-Wno-maybe-uninitialized",
                    "-fsanitize=undefined", "-fno-sanitize-recover=all",
                    "-x", "c", "-", "-o", str(exe)],
                   input=code, text=True, check=True)
    subprocess.run([str(exe)], check=True)
