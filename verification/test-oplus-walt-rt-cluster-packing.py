#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Exercise the pinned cpupri and both WALT RT callers against fixed rq snapshots."""
import pathlib
import re
import subprocess
import sys
import tempfile

kernel = pathlib.Path(sys.argv[1]).resolve()
repo = pathlib.Path(__file__).resolve().parents[1]
header = "kernel/sched/walt/walt.h"
walt = "kernel/sched/walt/walt_rt.c"
src = {p: (kernel / p).read_text() for p in (header, walt)}
cpupri = (kernel / "kernel/sched/cpupri.c").read_text()


def extract(source, name, alias=None):
    m = re.search(r"(?m)^[\w *]+?\b" + name + r"\([^;{}]*\)\n\s*\{", source)
    if m is None:
        raise ValueError(f"missing function: {name}")
    fn = source[m.start():source.index("\n}", m.end()) + 2] + "\n"
    return fn.replace(name + "(", alias + "(", 1) if alias else fn


prelude = r"""
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#define BIT(n) (1U << (n))
#define WALT_NR_CPUS 8
#define MAX_RT_PRIO 100
#define CPUPRI_INVALID (-1)
#define CPUPRI_NORMAL 0
#define CPUPRI_HIGHER 100
#define CPUPRI_NR_PRIORITIES 101
#define MAX_CPUS 16
#define CPU_BITS_NONE 0
#define SD_BALANCE_WAKE 1
#define SD_BALANCE_FORK 2
#define WF_SYNC BIT(0)
#define READ_ONCE(x) (x)
#define unlikely(x) (x)
#define min(a,b) ((a)<(b)?(a):(b))
#define WARN_ON_ONCE(x) do { if (x) abort(); } while (0)
#define smp_rmb() ((void)0)
#define atomic_read(x) (*(x))
#define rcu_read_lock() ((void)0)
#define rcu_read_unlock() ((void)0)
#define UCLAMP_MIN 0
#define UCLAMP_MAX 1

struct cpumask { unsigned bits; };
typedef struct cpumask cpumask_t;
static unsigned nr_cpu_ids = WALT_NR_CPUS;
static unsigned span(void) { return BIT(nr_cpu_ids) - 1; }
static unsigned cpumask_first(const struct cpumask *m)
{
    unsigned bits = m->bits & span();
    return bits ? (unsigned)__builtin_ctz(bits) : nr_cpu_ids;
}
static unsigned cpumask_any_and(const struct cpumask *a, const struct cpumask *b)
{
    const struct cpumask m = {a->bits & b->bits};
    return cpumask_first(&m);
}
static bool cpumask_test_cpu(int c, const struct cpumask *m)
{
    return c >= 0 && (unsigned)c < nr_cpu_ids && (m->bits & BIT(c));
}
static int cpumask_and(struct cpumask *out, const struct cpumask *a,
                        const struct cpumask *b)
{
    return !!(out->bits = a->bits & b->bits);
}
#define cpumask_clear_cpu(c,m) ((void)((m)->bits &= ~BIT(c)))
#define cpumask_empty(m) (cpumask_first(m) >= nr_cpu_ids)
#define cpumask_andnot(out,a,b) ((void)((out)->bits = (a)->bits & ~(b)->bits))
#define for_each_cpu(c,m) \
    for ((c)=0; (unsigned)(c)<nr_cpu_ids; (c)++) if (cpumask_test_cpu((c),(m)))
#define for_each_cpu_and(c,a,b) \
    for_each_cpu(c,a) if (cpumask_test_cpu((c),(b)))

struct cpupri_vec { int count; struct cpumask *mask; };
struct cpupri { struct cpupri_vec pri_to_cpu[CPUPRI_NR_PRIORITIES]; };
struct root_domain {
    struct cpupri cpupri;
    struct cpumask ranks[CPUPRI_NR_PRIORITIES];
};
struct walt_sched_cluster { struct cpumask cpus; int id; unsigned percent; };
struct walt_rq { struct walt_sched_cluster *cluster; };
struct walt_task_struct { struct cpumask reduce_mask; };
struct task_struct {
    int prio, cpu;
    unsigned uclamp[2], util;
    bool compat;
    struct cpumask cpus_mask;
    const struct cpumask *cpus_ptr;
    unsigned long android_vendor_data1[1];
};
struct rq {
    int online;
    struct root_domain *rd;
    struct task_struct *curr;
    struct { unsigned rt_nr_running; struct { int curr, next; } highest_prio; } rt;
};
static struct root_domain roots[2];
static struct rq queue[MAX_CPUS];
static struct walt_rq walt_rq[MAX_CPUS];
static struct walt_sched_cluster cluster[2];
static unsigned cap[MAX_CPUS], util[MAX_CPUS], freq[MAX_CPUS];
static bool softirq[MAX_CPUS], walt_disabled;
static unsigned sysctl_sched_idle_enough_clust[2], sysctl_sched_cluster_util_thres_pct_clust[2];
static struct cpumask active, halt, compat_mask, local_cpu_mask;
static unsigned sysctl_sched_sync_hint_enable;
static int waker = 3;
static unsigned ordinary_calls;
static int traced_fast, traced_cpu;

static struct rq *cpu_rq(int cpu)
{
    if (cpu < 0 || (unsigned)cpu >= nr_cpu_ids)
        abort();
    return &queue[cpu];
}
#define task_rq(p) cpu_rq((p)->cpu)
#define per_cpu(var, i) ((var)[i])
#define task_thread_info(p) (p)
#define is_compat_thread(p) ((p)->compat)
#define system_32bit_el0_cpumask() (&compat_mask)
#define cpu_active_mask (&active)
#define cpu_halt_mask (&halt)
#define cpu_active(cpu) cpumask_test_cpu(cpu, &active)
#define cpu_halted(cpu) cpumask_test_cpu(cpu, &halt)
#define arch_scale_freq_capacity(cpu) freq[cpu]
#define cpu_util(cpu) util[cpu]
#define task_util(p) ((p)->util)
#define sched_get_cluster_util_pct(c) ((c)->percent)
#define task_reject_partialhalt_cpu(p,c) false /* The fixture contains only RT tasks. */
#define cpu_busy_with_softirqs(c) softirq[c]
#define uclamp_eff_value(p,c) ((p)->uclamp[c])
#define capacity_orig_of(c) cap[c]
#define raw_smp_processor_id() waker
#define this_cpu_cpumask_var_ptr(v) (&local_cpu_mask)
static void trace_sched_select_task_rt(struct task_struct *p, int fastpath,
                                       int cpu, const struct cpumask *m)
{
    traced_fast = fastpath;
    traced_cpu = cpu;
}
#define trace_sched_rt_find_lowest_rq trace_sched_select_task_rt

int cpupri_find_fitness(struct cpupri *, struct task_struct *, struct cpumask *,
                        bool (*fitness_fn)(struct task_struct *, int));

/* Ordinary ranking itself is exercised by its separate production tests.
 * Here only observe that a missed pack still reaches the original search,
 * with the original ret and subset mask, rather than losing capacity fallback.
 */
static void walt_rt_energy_aware_wake_cpu(struct task_struct *p,
                                         struct cpumask *m, int ret, int *best)
{
    ++ordinary_calls;
    if (!ret || *best != -1)
        return;
    int c;
    for_each_cpu(c, m) {
        if (cpu_active(c) && !cpu_halted(c)) {
            *best = c;
            return;
        }
    }
}
"""

cases = r"""
static struct task_struct task;
static struct cpumask allowed;
static struct walt_task_struct *const wts =
    (struct walt_task_struct *)task.android_vendor_data1;

static void configure(unsigned shape, unsigned switches)
{
    const unsigned shape_masks[] = {0x0f, 0x55, 0x29};
    task = (struct task_struct){.prio=50, .cpu=3, .util=10, .uclamp={30,1024}};
    allowed.bits = switches & BIT(13) ? 0xbd : span();
    task.cpus_ptr = &allowed;
    task.cpus_mask = allowed;
    task.compat = switches & BIT(0);
    task.uclamp[0] = switches & BIT(10) ? 550 : 30;
    wts->reduce_mask.bits = switches & BIT(1) ? 0x72 : span();
    active.bits = span() & ~(switches & BIT(2) ? BIT(0) : 0);
    halt.bits = switches & BIT(3) ? BIT(1) : 0;
    compat_mask.bits = task.compat ? 0x55 : span();
    cluster[0] = (struct walt_sched_cluster){{shape_masks[shape]}, 0, 7};
    cluster[1] = (struct walt_sched_cluster){{~shape_masks[shape] & span()}, 1, 10};

    for (unsigned c = 0; c < nr_cpu_ids; ++c) {
        walt_rq[c].cluster = cluster + !cpumask_test_cpu(c,&cluster[0].cpus);
        queue[c] = (struct rq){.online=cpu_active(c), .rd=roots,
                              .rt={.rt_nr_running=0, .highest_prio={.curr=99,.next=99}}};
        util[c] = 10;
        freq[c] = 100;
        cap[c] = c < 4 ? 400 : 800;
        softirq[c] = false;
    }
    if (switches & BIT(4))
        queue[2].online = 0;
    if (switches & BIT(5))
        queue[1].rd = roots + 1;
    if (switches & BIT(6)) {
        queue[0].rt.rt_nr_running = 1;
        queue[0].rt.highest_prio.curr = 70;
    }
    if (switches & BIT(7)) {
        queue[1].rt.rt_nr_running = 1;
        queue[1].rt.highest_prio.curr = task.prio;
    }
    if (switches & BIT(8))
        freq[2] = 451;
    if (switches & BIT(9))
        util[2] = 70;
    if (switches & BIT(11))
        for (unsigned c = 0; c < nr_cpu_ids; ++c) {
            queue[c].rt.rt_nr_running = 1;
            queue[c].rt.highest_prio.curr = 49;
        }
    if (switches & BIT(14))
        queue[0].rt.rt_nr_running = 2;
    sysctl_sched_idle_enough_clust[0] = switches & BIT(12) ? 0 : 70;
    sysctl_sched_idle_enough_clust[1] = 70;
    sysctl_sched_cluster_util_thres_pct_clust[0] = 60;
    sysctl_sched_cluster_util_thres_pct_clust[1] = 60;
    sysctl_sched_sync_hint_enable = 0;
    walt_disabled = false;
}

static void fill_cpupri(void)
{
    for (unsigned d = 0; d < 2; ++d)
        for (unsigned j = 0; j < CPUPRI_NR_PRIORITIES; ++j) {
            roots[d].ranks[j].bits = 0;
            roots[d].cpupri.pri_to_cpu[j] = (struct cpupri_vec){0, &roots[d].ranks[j]};
        }
    for (unsigned c = 0; c < nr_cpu_ids; ++c) {
        if (!queue[c].online)
            continue;
        int j = convert_prio(queue[c].rt.highest_prio.curr);
        queue[c].rd->ranks[j].bits |= BIT(c);
        ++queue[c].rd->cpupri.pri_to_cpu[j].count;
    }
}

static int oracle(int ret, unsigned limit)
{
    if (!ret)
        return -1;
    /* Use the unmodified anchor decision, then independently build the set
     * from the runqueue states. No cpupri-lowest bitmap expansion is made.
     */
    int anchor = before_anchor(0, &task);
    if (anchor < 0 || anchor >= WALT_NR_CPUS)
        return -1;
    const struct walt_sched_cluster *cl = walt_rq[anchor].cluster;
    struct cpumask eligible = { cl->cpus.bits & allowed.bits & active.bits &
                                ~halt.bits & wts->reduce_mask.bits };
    eligible.bits &= ~((1U << anchor) - 1);
    if (task.compat)
        eligible.bits &= compat_mask.bits;
    unsigned int min_cap = min(task.uclamp[UCLAMP_MIN], task.uclamp[UCLAMP_MAX]);
    for (unsigned i = 0; i < nr_cpu_ids; ++i) {
        if (i >= WALT_NR_CPUS || !queue[i].online || cap[i] < min_cap ||
            queue[i].rd != queue[task.cpu].rd || queue[i].rt.highest_prio.curr <= task.prio ||
            queue[i].rt.rt_nr_running > limit || util[i] >= sysctl_sched_idle_enough_clust[cl->id] ||
            freq[i] > 450)
            eligible.bits &= ~BIT(i);
    }
    unsigned pick = cpumask_first(&eligible);
    return pick < nr_cpu_ids ? (int)pick : -1;
}

struct answer { int path, cpu; unsigned fallback; };
static struct answer run(bool after, bool push, int ret, struct cpumask lowest, int wake_flags)
{
    ordinary_calls = 0;
    traced_cpu = traced_fast = -9;
    int p = -1;
    local_cpu_mask = (struct cpumask){~0U}; /* Deliberately stale storage. */
    if (push) {
        if (after)
            walt_rt_find_lowest_rq(NULL, &task, &lowest, ret, &p);
        else
            before_push(NULL, &task, &lowest, ret, &p);
    } else {
        if (after)
            walt_select_task_rq_rt(NULL, &task, task.cpu, SD_BALANCE_WAKE, wake_flags, &p);
        else
            before_wake(NULL, &task, task.cpu, SD_BALANCE_WAKE, wake_flags, &p);
    }
    if (p != traced_cpu)
        abort();
    return (struct answer){traced_fast, p, ordinary_calls};
}

int main(void)
{
    unsigned cases = 0, changed = 0, old_no_ret = 0, old_cross = 0,
             kept_packing = 0, kept_outside_lowest = 0, after_declined = 0;
    for (unsigned shape = 0; shape < 3; shape++)
    for (unsigned switches = 0; switches < BIT(15); switches++) {
        configure(shape, switches);
        fill_cpupri();
        struct cpumask lowest = {0};
        int ret = cpupri_find_fitness(&task_rq(&task)->rd->cpupri, &task, &lowest,
                                      walt_rt_task_fits_capacity);
        for (unsigned push = 0; push < 2; ++push) {
            struct answer before = run(false, push, ret, lowest, 0);
            struct answer after = run(true, push, ret, lowest, 0);
            int expected = oracle(ret, push ? 2 : 1);
            bool packed = after.path == CLUSTER_PACKING_FASTPATH;
            if (packed != (expected >= 0) || (packed && (after.cpu != expected || after.fallback)))
                abort();
            if (!packed && !after.fallback)
                abort();
            if (before.path == CLUSTER_PACKING_FASTPATH) {
                old_no_ret += !ret;
                old_cross += walt_rq[before.cpu].cluster != &cluster[0];
                after_declined += !packed;
            } else if (after.path != before.path || after.cpu != before.cpu ||
                       after.fallback != before.fallback) {
                abort(); /* Both passed through the same unchanged fallback. */
            }
            changed += (after.path != before.path || after.cpu != before.cpu);
            kept_packing += packed && before.cpu == after.cpu;
            kept_outside_lowest += packed && !cpumask_test_cpu(after.cpu, &lowest);
            ++cases;
        }
    }

    /* An RT task with no fitting CPU still keeps native priority-only fallback. */
    configure(0, 0);
    task.uclamp[0] = 900;
    fill_cpupri();
    struct cpumask lowest = {0};
    int ret = cpupri_find_fitness(&task_rq(&task)->rd->cpupri, &task, &lowest,
                                  walt_rt_task_fits_capacity);
    struct answer a = run(true, false, ret, lowest, 0), b = run(true, true, ret, lowest, 0);
    if (!ret || a.path == CLUSTER_PACKING_FASTPATH || b.path == CLUSTER_PACKING_FASTPATH ||
        a.cpu < 0 || b.cpu < 0 || !a.fallback || !b.fallback)
        abort();

    /* rq priority can reject an equal/higher-priority anchor without losing
     * same-cluster packing onto a strictly lower-priority task.
     */
    configure(0, 0);
    queue[0].rt.highest_prio.curr = task.prio;
    queue[0].rt.rt_nr_running = 1;
    queue[1].rt.highest_prio.curr = 70;
    queue[1].rt.rt_nr_running = 1;
    fill_cpupri();
    ret = cpupri_find_fitness(&task_rq(&task)->rd->cpupri, &task, &lowest,
                              walt_rt_task_fits_capacity);
    a = run(true, false, ret, lowest, 0);
    if (a.path != CLUSTER_PACKING_FASTPATH || a.cpu != 1 ||
        cpumask_test_cpu(1, &lowest))
        abort();

    /* Sync stays ahead of the optional packing branch. */
    sysctl_sched_sync_hint_enable = 1;
    a = run(true, false, ret, lowest, WF_SYNC);
    b = run(false, false, ret, lowest, WF_SYNC);
    if (a.path != SYNC_WAKEUP || b.path != SYNC_WAKEUP || a.cpu != waker ||
        b.cpu != waker || a.fallback || b.fallback)
        abort();

    printf("%u wake/push snapshots; %u changed choices; "
           "%u old cross-cluster and %u no-cpupri fast returns rejected; "
           "%u packing misses use fallback; %u kept old pack choices, "
           "%u legal packed choices outside the lowest priority class\n",
           cases, changed, old_cross, old_no_ret, after_declined, kept_packing,
           kept_outside_lowest);
    return !(changed && old_cross && old_no_ret && after_declined &&
             kept_packing && kept_outside_lowest);
}
"""

def main():
    with tempfile.TemporaryDirectory() as directory:
        work = pathlib.Path(directory)
        for path, source in src.items():
            p = work / path
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_text(source)
        # Isolate this change from the later optional budget in the same helpers.
        if "static int walt_rt_pack_or_find_cpu(" in src[walt]:
            subprocess.run(["git", "apply", "--reverse", str(
                repo / "patches/kernel/oplus-walt-rt-packing-idle-budget.patch")], cwd=work, check=True)
        rt, h = (work / walt).read_text(), (work / header).read_text()
        subprocess.run(["git", "apply", "--reverse", str(
            repo / "patches/kernel/oplus-walt-rt-cluster-packing.patch")], cwd=work, check=True)
        old_rt, old_h = (work / walt).read_text(), (work / header).read_text()
        assert extract(rt, "walt_rt_energy_aware_wake_cpu") == extract(old_rt, "walt_rt_energy_aware_wake_cpu")
        enums = rt[rt.index("enum rt_fastpaths"):rt.index("static void walt_select_task_rq_rt")]
        code = (
            prelude + "".join(extract(cpupri, name) for name in
                              ("convert_prio", "__cpupri_find", "cpupri_find", "cpupri_find_fitness")) +
            extract(h, "walt_cluster_packing_freq_ok") +
            extract(old_h, "walt_find_and_choose_cluster_packing_cpu", "before_anchor") +
            extract(h, "cpu_cluster") +
            extract(h, "walt_find_and_choose_cluster_packing_cpu") +
            extract(rt, "walt_rt_task_fits_capacity") +
            extract(rt, "walt_rt_cluster_packing_cpu") +
            extract(rt, "walt_should_honor_rt_sync") +
            enums +
            extract(rt, "walt_select_task_rq_rt") +
            extract(rt, "walt_rt_find_lowest_rq") +
            extract(old_rt, "walt_select_task_rq_rt", "before_wake").replace(
                "walt_find_and_choose_cluster_packing_cpu(0, task)", "before_anchor(0, task)") +
            extract(old_rt, "walt_rt_find_lowest_rq", "before_push").replace(
                "walt_find_and_choose_cluster_packing_cpu(0, task)", "before_anchor(0, task)") +
            cases
        )
        exe = work / "rtpack"
        subprocess.run(["cc", "-O2", "-Wall", "-Wextra", "-Werror", "-fno-strict-aliasing",
                        "-Wno-unused-parameter", "-Wno-unused-but-set-variable",
                        "-Wno-sign-compare", "-Wno-maybe-uninitialized",
                        "-fsanitize=undefined", "-fno-sanitize-recover=all",
                        "-x", "c", "-", "-o", str(exe)],
                       input=code, text=True, check=True)
        subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    main()
