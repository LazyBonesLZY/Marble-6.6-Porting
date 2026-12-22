#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Host tests of the actual prepared WALT MVP accounting and admission logic."""
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile


def c_function(source: str, name: str) -> str:
    match = re.search(rf"^[^\n]*\b{name}\([^\n]*\)\n\{{", source, re.M)
    if not match:
        raise ValueError(f"missing kernel function {name}")
    end = source.index("\n}", match.end()) + 2
    return source[match.start() : end]


def main(kernel: Path) -> None:
    walt = kernel / "kernel/sched/walt"
    cfs = (walt / "walt_cfs.c").read_text()
    core = (walt / "walt.c").read_text()
    header = (walt / "walt.h").read_text()
    reset = re.search(r"(?ms)^\tif \(\(flags & DEQUEUE_SLEEP\) &&"
                      r"\n\t    wts->sum_exec_snapshot_for_total != U64_MAX\) \{"
                      r".*?^\t\}", core)
    assert reset, "real sleep reset must be present"
    assert "sum_exec_snapshot_for_total = U64_MAX;" in core
    assert "total_exec" not in c_function(cfs, "walt_cfs_dequeue_task")
    assert "walt_cfs_mvp_admit(wts, mvp_prio, p->se.sum_exec_runtime)" in c_function(
        cfs, "walt_cfs_enqueue_task"
    )
    values = "\n".join(re.findall(r"^#define WALT_(?:[A-Z_]*MVP(?:_[A-Z]+)?)\b.*$", header, re.M))
    assert "WALT_MVP_SLICE" in values and "WALT_MVP_LIMIT" in values
    stub = r"""
#include <stdbool.h>
#include <stdint.h>
#include <inttypes.h>
#include <assert.h>
#include <stdio.h>
typedef uint64_t u64;
#define U64_MAX UINT64_MAX
#define max(a, b) ((a) > (b) ? (a) : (b))
#define RQCF_UPDATED 1
#define DEQUEUE_SLEEP 2
#define RUNTIME_BASE UINT64_C(420000000000)
struct walt_task_struct {
	u64 sum_exec_snapshot_for_total, sum_exec_snapshot_for_slice, total_exec;
	int mvp_prio, mvp_list;
};
struct task_struct {
	struct { u64 sum_exec_runtime; } se;
	void *android_vendor_data1;
};
struct walt_rq {
	u64 mvp_throttle_time, mvp_arrival_time;
	bool skip_mvp;
	unsigned int num_mvp_tasks;
};
struct rq {
	int clock_update_flags, deactivations, rotations;
	u64 clock;
	struct walt_rq t;
};
#define per_cpu(v, cpu) ((cpu)->t)
#define cpu_of(rq) (rq)
#define walt_lockdep_assert_rq(rq, ignored) ((void)(rq))
#define list_del(ignored) ((void)(ignored))
#define trace_walt_cfs_deactivate_mvp_task(t, wts, limit) ((void)(limit))
static inline void update_rq_clock(struct rq *rq) { rq->clock_update_flags |= RQCF_UPDATED; }
static void walt_cfs_deactivate_mvp_task(struct rq *rq, struct task_struct *p)
{
	struct walt_task_struct *wts = p->android_vendor_data1;
	wts->mvp_prio = WALT_NOT_MVP;
	rq->deactivations++;
}
static void walt_cfs_insert_mvp_task(struct walt_rq *wrq,
				    struct walt_task_struct *wts, bool front)
{
	(void)wts;
	(void)front;
	wrq->num_mvp_tasks++;
}
"""
    test = r"""
int main(void)
{
	const int classes[] = { WALT_RTG_MVP, WALT_BINDER_MVP, WALT_TASK_BOOST_MVP,
				WALT_LL_MVP, WALT_LL_MVP + 4, WALT_LL_MVP + 8, WALT_PIPELINE_MVP };
	const u64 times[] = { 0, 1, 100000, 1000000, 2999999, 3000000, 3000001,
			      5999999, 6000000, 6000001,
			      11999999, 12000000, 12000001,
			      17999999, 18000000, 18000001,
			      23999999, 24000000, 24000001 };
	const unsigned int limits[] = {12000000, 3000000, 12000000,
				       6000000, 12000000, 18000000, 24000000};
	const unsigned int n_classes = sizeof(classes) / sizeof(classes[0]);
	unsigned int checks = 0;
	for (unsigned int old = 0; old < n_classes; ++old)
		for (unsigned int c = 0; c < n_classes; ++c)
			for (unsigned int i = 0; i < sizeof(times)/sizeof(times[0]); ++i)
				for (unsigned int j = 0; j <= i; ++j) {
					const u64 t = times[i], accounted = times[j];
					struct walt_task_struct s = {
						.sum_exec_snapshot_for_total=U64_MAX,
						.mvp_prio=WALT_NOT_MVP,
					};
					assert(walt_cfs_mvp_admit(&s, classes[old], RUNTIME_BASE));
					walt_cfs_mvp_update_exec(&s, RUNTIME_BASE + accounted);
					s.mvp_prio = WALT_NOT_MVP; /* actual dequeue clears old class */
					reset_at_dequeue(&s, 0);
					assert(walt_cfs_mvp_admit(&s, classes[c], RUNTIME_BASE + t) ==
					       (t < limits[c]));
					assert(s.sum_exec_snapshot_for_total == RUNTIME_BASE);
					assert(s.sum_exec_snapshot_for_slice == RUNTIME_BASE);
					assert(s.total_exec == t);
					walt_cfs_mvp_update_exec(&s, RUNTIME_BASE + accounted);
					assert(s.total_exec == t);
					reset_at_dequeue(&s, DEQUEUE_SLEEP);
					assert(s.total_exec == 0 && s.sum_exec_snapshot_for_total == U64_MAX);
					assert(walt_cfs_mvp_admit(&s, classes[c], RUNTIME_BASE + t));
					assert(s.sum_exec_snapshot_for_total == RUNTIME_BASE + t);
					checks++;
				}
	for (unsigned int c = 0; c < n_classes; ++c)
		for (unsigned int i = 0; i < sizeof(times)/sizeof(times[0]); ++i) {
			const u64 t = times[i];
			struct walt_task_struct s = { .sum_exec_snapshot_for_total=RUNTIME_BASE,
				.sum_exec_snapshot_for_slice=RUNTIME_BASE + (t ? t-1 : 0),
				.mvp_prio=classes[c] };
			struct task_struct p = { .se={RUNTIME_BASE + t}, .android_vendor_data1=&s };
			struct rq rq = { .clock_update_flags=RQCF_UPDATED, .t={ .num_mvp_tasks=2 } };
			walt_cfs_account_mvp_runtime(&rq, &p);
			assert(rq.deactivations == (t >= limits[c]));
			assert(s.total_exec == t);
			checks++;
		}
	/* Zero is a valid CFS runtime at first enqueue. */
	struct walt_task_struct fresh = { .sum_exec_snapshot_for_total=U64_MAX };
	assert(walt_cfs_mvp_admit(&fresh, WALT_BINDER_MVP, 0));
	assert(walt_cfs_mvp_admit(&fresh, WALT_BINDER_MVP, 2999999));
	assert(!walt_cfs_mvp_admit(&fresh, WALT_BINDER_MVP, 3000000));
	printf("PASS: %u WALT class/migration/sleep/runtime cases and fresh zero runtime\n", checks);
	return 0;
}
"""
    source = "\n".join(
        [values, stub, c_function(header, "walt_mvp_is_sa_ux"), "#define MAX_MVP_TIME_NS 500000000ULL",
         "#define MVP_THROTTLE_TIME_NS 100000000ULL"]
        + [c_function(cfs, name) for name in (
            "walt_cfs_mvp_prio_limit", "walt_cfs_mvp_task_limit",
            "walt_cfs_mvp_total_exec", "walt_cfs_mvp_update_exec", "walt_cfs_mvp_admit",
            "walt_cfs_account_mvp_runtime",
        )]
        + ["static void reset_at_dequeue(struct walt_task_struct *wts, int flags) {\n"
           + reset[0] + "\n}", test]
    )
    with tempfile.TemporaryDirectory(prefix="marble-mvp-budget-") as temp:
        c = Path(temp) / "probe.c"
        exe = Path(temp) / "probe"
        c.write_text(source)
        subprocess.run([os.environ.get("CC", "cc"), "-std=c11", "-O2", "-Wall",
                        "-Wextra", "-Werror", "-fsanitize=undefined", str(c),
                        "-o", str(exe)], check=True)
        subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    main(Path(sys.argv[1]))
