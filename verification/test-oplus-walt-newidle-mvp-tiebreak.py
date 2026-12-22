#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Exercise the actual same-group fair idle-pull tie-break without a device."""
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile


def function(source: str, name: str) -> str:
    start = re.search(rf"^[^ \t\n][^\n]*\b{name}\([^)]*\)\n\{{", source, re.M)
    if not start:
        raise ValueError(f"missing C function {name}")
    return source[start.start():source.index("\n}", start.end()) + 2]


def main(root: Path) -> None:
    path = root / "kernel/sched/walt"
    cfs, lb, header = ((path / n).read_text() for n in ("walt_cfs.c", "walt_lb.c", "walt.h"))
    limits = "\n".join(re.findall(r"^#define WALT_(?:[A-Z_]*MVP(?:_[A-Z]+)?)\b.*$", header, re.M))
    assert "#define WALT_MVP_SLICE" in limits
    pull = function(lb, "walt_lb_pull_tasks")
    loop = pull.split("list_for_each_entry_reverse")[:3]
    assert len(loop) == 3
    strict, forced = loop[1:]
    ordered = ["cpumask_test_cpu(dst_cpu, p->cpus_ptr)", "task_on_cpu(src_rq, p)",
               "_walt_can_migrate_task(p, dst_cpu, to_lower, to_higher,",
               "false))", "walt_lb_prefer_pull_task", "task_visited > 5", "walt_detach_task"]
    offsets = [strict.index(marker) for marker in ordered]
    assert offsets == sorted(offsets)
    assert "true))" in forced and "task_visited > 5" in forced and "walt_lb_prefer_pull_task" not in forced
    assert lb.count("walt_lb_pull_tasks(") == 2
    assert "EXPORT_SYMBOL(walt_cfs_mvp_has_pull_budget)" not in cfs
    assert "EXPORT_SYMBOL_GPL(walt_cfs_mvp_has_pull_budget)" not in cfs
    stub = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint64_t u64;
#define U64_MAX UINT64_MAX
#define READ_ONCE(x) (x)
#define max(a, b) ((a) > (b) ? (a) : (b))
#define IS_ENABLED(k) (cfg_bandwidth)
#define SCHED_NORMAL 0
#define is_mvp(wts) ((wts)->mvp_prio != WALT_NOT_MVP)
#define lockdep_assert_held(p) assert(*(p) == 1)

struct link { struct link *next; };
struct walt_task_struct {
	int mvp_prio;
	struct link mvp_list;
	u64 total_exec, sum_exec_snapshot_for_total, last_enqueued_ts;
};
struct task_struct {
	struct walt_task_struct *android_vendor_data1;
	struct { u64 sum_exec_runtime; } se;
	int policy, prio, group;
	unsigned long util;
	bool fair, queued, fits;
};
struct rq {
	int cpu, __lock, nr_running;
};
struct cpu_flags {
	bool active, halted, partial, reserved, high_irq, skip_mvp;
	int cluster;
};
static struct cpu_flags cpu_flags[2];
static bool cfg_bandwidth, walt_rotation_enabled, storage;
#define per_cpu(array, index) cpu_flags[(index)]
static bool list_empty(const struct link *p) { return p->next == p; }
static int cpu_of(struct rq *p) { return p->cpu; }
static bool cpu_active(int cpu) { return cpu_flags[cpu].active; }
static bool cpu_halted(int cpu) { return cpu_flags[cpu].halted; }
static bool cpu_partial_halted(int cpu) { return cpu_flags[cpu].partial; }
static bool is_reserved(int cpu) { return cpu_flags[cpu].reserved; }
static bool sched_cpu_high_irqload(int cpu) { return cpu_flags[cpu].high_irq; }
static int cpu_cluster(int cpu) { return cpu_flags[cpu].cluster; }
static bool is_storage_boost(void) { return storage; }
static bool walt_fair_task(struct task_struct *p) { return p->fair; }
static bool task_on_rq_queued(struct task_struct *p) { return p->queued; }
static int task_group(struct task_struct *p) { return p->group; }
static unsigned long task_util(struct task_struct *p) { return p->util; }
static int task_fits_max(struct task_struct *p, int cpu)
{	assert(cpu == 1); return p->fits; }
"""
    checks = r"""
struct fixture {
	struct rq src, dst;
	struct walt_task_struct cand, best;
	struct task_struct p, q;
};
static struct link linked;
static unsigned int new_choices, cases, gates;

static unsigned limit(int type)
{
	if (type == WALT_BINDER_MVP)
		return WALT_MVP_SLICE;
	if (type == WALT_PIPELINE_MVP)
		return 2 * WALT_MVP_LIMIT;
	if (type >= WALT_LL_MVP_BASE && type <= WALT_LL_MVP_MAX) {
		int up = type - WALT_LL_MVP_BASE;

		if (up >= 8)
			return 6 * WALT_MVP_SLICE;
		if (up >= 4)
			return 4 * WALT_MVP_SLICE;
		return 2 * WALT_MVP_SLICE;
	}
	return WALT_MVP_LIMIT;
}

static void good(struct fixture *f, int type, unsigned cap)
{
	memset(f, 0, sizeof(*f));
	memset(cpu_flags, 0, sizeof(cpu_flags));
	cfg_bandwidth = walt_rotation_enabled = storage = false;
	cpu_flags[0].active = cpu_flags[1].active = true;
	cpu_flags[0].cluster = cpu_flags[1].cluster = 1;
	f->src.__lock = 1;
	f->dst.cpu = 1;
	f->cand.mvp_prio = type;
	f->cand.mvp_list.next = &linked;
	f->cand.sum_exec_snapshot_for_total = 1000000000;
	f->cand.total_exec = cap / 3;
	f->cand.last_enqueued_ts = 20;
	f->best.mvp_prio = WALT_NOT_MVP;
	f->best.mvp_list.next = &f->best.mvp_list;
	f->best.last_enqueued_ts = 30;
	f->p = (struct task_struct){.android_vendor_data1 = &f->cand,
		.se.sum_exec_runtime = 1000000000 + cap - 1,
		.policy = SCHED_NORMAL, .prio = 120, .group = 7,
		.util = 100, .fair = true, .queued = true, .fits = true};
	f->q = (struct task_struct){.android_vendor_data1 = &f->best,
		.policy = SCHED_NORMAL, .prio = 120, .group = 7,
		.util = 100, .fair = true, .queued = true, .fits = true};
}

#define N_GATES 35
static void block(struct fixture *f, unsigned gate, unsigned cap)
{
	switch (gate) {
	case 0: cfg_bandwidth = true; break;
	case 1: walt_rotation_enabled = true; break;
	case 2: storage = true; break;
	case 3: f->cand.mvp_prio = WALT_NOT_MVP; break;
	case 4: f->best.mvp_prio = WALT_LL_MVP; break;
	case 5: f->cand.last_enqueued_ts = 0; break;
	case 6: f->best.last_enqueued_ts = 0; break;
	case 7: f->cand.last_enqueued_ts = 30; break;
	case 8: f->cand.last_enqueued_ts = 31; break;
	case 9: f->p.fair = false; break;
	case 10: f->q.fair = false; break;
	case 11: f->p.queued = false; break;
	case 12: f->q.queued = false; break;
	case 13: f->p.policy = 3; break;
	case 14: f->q.policy = 3; break;
	case 15: f->q.prio = 121; break;
	case 16: f->q.group = 8; break;
	case 17: cpu_flags[1].cluster = 2; break;
	case 18: cpu_flags[0].active = false; break;
	case 19: cpu_flags[1].active = false; break;
	case 20: cpu_flags[0].halted = true; break;
	case 21: cpu_flags[1].halted = true; break;
	case 22: cpu_flags[0].partial = true; break;
	case 23: cpu_flags[1].partial = true; break;
	case 24: cpu_flags[1].reserved = true; break;
	case 25: cpu_flags[1].high_irq = true; break;
	case 26: f->dst.nr_running = 1; break;
	case 27: f->p.fits = false; break;
	case 28: cpu_flags[0].skip_mvp = true; break;
	case 29: cpu_flags[1].skip_mvp = true; break;
	case 30: f->cand.mvp_list.next = &f->cand.mvp_list; break;
	case 31: f->cand.mvp_list.next = NULL; break;
	case 32: f->cand.sum_exec_snapshot_for_total = U64_MAX; break;
	case 33: f->p.se.sum_exec_runtime = f->cand.sum_exec_snapshot_for_total + cap; break;
	case 34: f->cand.total_exec = cap; break;
	default: assert(false);
	}
}

static void verify(struct fixture *f, bool prefer, bool to_lower, bool to_higher)
{
	struct fixture before;
	bool native, wanted, decision;

	memcpy(&before, f, sizeof(before));
	native = to_lower ? f->p.util < f->q.util : f->p.util > f->q.util;
	wanted = native || (!to_lower && !to_higher && f->p.util == f->q.util && prefer);
	decision = walt_lb_prefer_pull_task(&f->src, &f->dst, &f->p, &f->q, to_lower, to_higher);
	assert(decision == wanted);
	assert(memcmp(&before, f, sizeof(before)) == 0);
	++cases;
	if (decision && !native)
		++new_choices;
}

int main(void)
{
	const int types[] = {WALT_RTG_MVP, WALT_BINDER_MVP, WALT_TASK_BOOST_MVP,
			     WALT_LL_MVP, WALT_LL_MVP + 4, WALT_LL_MVP + 8, WALT_PIPELINE_MVP};
	struct fixture f;
	unsigned t, cap, i, j, a, u, candidate, mode;

	for (t = 0; t < sizeof(types) / sizeof(types[0]); ++t) {
		cap = limit(types[t]);
		good(&f, types[t], cap);
		assert(walt_lb_prefer_pull_task(&f.src, &f.dst, &f.p, NULL, false, false));
		assert(walt_lb_mvp_idle_tiebreak(&f.src, &f.dst, &f.p, &f.q));
		for (i = 0; i < N_GATES; ++i) {
			good(&f, types[t], cap);
			block(&f, i, cap);
			assert(!walt_lb_mvp_idle_tiebreak(&f.src, &f.dst, &f.p, &f.q));
			++gates;
			for (j = 0; j < N_GATES; ++j) {
				for (u = 99; u <= 101; ++u) {
					good(&f, types[t], cap);
					block(&f, i, cap);
					block(&f, j, cap);
					f.p.util = u;
					verify(&f, false, false, false);
					verify(&f, false, true, false);
					verify(&f, false, false, true);
				}
			}
		}

		/* Compare two local timestamps without interpreting either as CPU wait. */
		for (a = 0; a < 8; ++a)
			for (candidate = 0; candidate < 8; ++candidate)
				for (mode = 0; mode < 6; ++mode)
					for (u = 99; u <= 101; ++u) {
						bool within = mode == 0 || mode == 1 || mode == 5;
						bool expected = within && a && candidate && candidate < a;
						good(&f, types[t], cap);
						f.q.util = 100;
						f.p.util = u;
						f.best.last_enqueued_ts = a;
						f.cand.last_enqueued_ts = candidate;
						switch (mode) {
						case 0: f.p.se.sum_exec_runtime = f.cand.sum_exec_snapshot_for_total - 1; break;
						case 1: f.p.se.sum_exec_runtime = f.cand.sum_exec_snapshot_for_total + cap - 1; break;
						case 2: f.p.se.sum_exec_runtime = f.cand.sum_exec_snapshot_for_total + cap; break;
						case 3: f.cand.total_exec = cap; break;
						case 4: f.cand.sum_exec_snapshot_for_total = U64_MAX; break;
						case 5: f.cand.total_exec = cap - 1; break;
						}
						verify(&f, expected, false, false);
						verify(&f, expected, true, false);
						verify(&f, expected, false, true);
					}
	}
	assert(new_choices > 0);
	printf("PASS fair idle pull: %u comparisons, %u bounded UX ties; %u single eligibility gates\n",
	       cases, new_choices, gates);
	return 0;
}
"""
    body = "\n\n".join(function(cfs, name) for name in (
        "walt_cfs_mvp_prio_limit", "walt_cfs_mvp_total_exec", "walt_cfs_mvp_has_pull_budget"
    )) + "\n" + "\n\n".join(function(lb, name) for name in (
        "walt_lb_mvp_idle_tiebreak", "walt_lb_prefer_pull_task"
    ))
    with tempfile.TemporaryDirectory(prefix="marble-fair-idle-pull-") as temporary:
        path = Path(temporary) / "model.c"
        binary = Path(temporary) / "model"
        path.write_text(limits + "\n" + stub + function(header, "walt_mvp_is_sa_ux") + "\n" + body + checks)
        subprocess.run([os.environ.get("HOSTCC", "cc"), "-std=c11", "-Wall", "-Wextra",
                        "-Werror", "-O2", "-fsanitize=undefined", str(path), "-o", str(binary)],
                       check=True)
        subprocess.run([str(binary)], check=True)


if __name__ == "__main__":
    main(Path(sys.argv[1]))
