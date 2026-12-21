#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check compiled production WALT cooldown, tick and wake decisions with host stubs."""
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile


def c_function(source: str, name: str) -> str:
    begin = re.search(rf"^[^\n]*\b{name}\(", source, re.M)
    if not begin:
        raise ValueError(name)
    opening = source.index("\n{", begin.end())
    end = source.index("\n}", opening + 2) + 2
    return source[begin.start() : end]


def main(kernel: Path) -> None:
    source = (kernel / "kernel/sched/walt/walt_cfs.c").read_text()
    constants = "\n".join(re.findall(
        r"^#define (?:MAX_MVP_TIME_NS|MVP_THROTTLE_TIME_NS)\s+\d+ULL$", source,
        re.M
    ))
    assert "500000000ULL" in constants and "100000000ULL" in constants
    pick = c_function(source, "walt_cfs_replace_next_task_fair")
    assert pick.index("walt_cfs_update_mvp_throttle(rq, false)") < pick.index("if (wrq->skip_mvp)")
    stubs = r"""
#include <stdbool.h>
#include <stdint.h>
#include <assert.h>
#include <stdio.h>
#define RQCF_UPDATED 1
#define WALT_NOT_MVP -1
#define unlikely(x) (x)
#define walt_lockdep_assert_rq(rq, unused) ((void)(rq))
#define raw_spin_lock(unused) ((void)(unused))
#define raw_spin_unlock(unused) ((void)(unused))
#define trace_walt_cfs_mvp_wakeup_preempt(a, b, c) ((void)(a), (void)(b))
#define trace_walt_cfs_mvp_wakeup_nopreempt(a, b, c) ((void)(a), (void)(b))
#define per_cpu(v, cpu) ((cpu)->wrq)
#define cpu_of(rq) (rq)
typedef uint64_t u64;
struct list_head { struct list_head *next; };
struct task_struct { void *android_vendor_data1; };
struct walt_task_struct { struct list_head mvp_list; int mvp_prio; struct task_struct *ts; };
#define wts_to_ts(wts) ((wts)->ts)
#define list_for_each_entry(pos, head, member) \
	for ((pos) = (struct walt_task_struct *)((head)->next); \
	     &(pos)->member != (head); \
	     (pos) = (struct walt_task_struct *)((pos)->member.next))
struct walt_rq {
	u64 mvp_arrival_time, mvp_throttle_time;
	bool skip_mvp;
	struct list_head mvp_tasks;
};
struct sched_entity { unsigned int ignored; };
struct rq {
	struct walt_rq wrq;
	u64 clock;
	int clock_update_flags, clock_calls, __lock, reschedules, runtime_updates;
	struct task_struct *curr;
	struct { int h_nr_running; } cfs;
};
static bool walt_disabled;
static bool list_empty(const struct list_head *head) { return head->next == head; }
static void update_rq_clock(struct rq *rq) { rq->clock_calls++; }
static void resched_curr(struct rq *rq) { rq->reschedules++; }
/* Runtime is independently validated by test-oplus-walt-mvp-runnable-budget.py. */
static void walt_cfs_account_mvp_runtime(struct rq *rq, struct task_struct *curr)
{
	assert(rq->curr == curr);
	rq->runtime_updates++;
}
"""
    harness = r"""
enum phase {
	NO_ARRIVAL, ACTIVE_LIMIT, ACTIVE_EXPIRED, COOL_LIMIT, COOL_EXPIRED,
	COOL_CLOCK_BEFORE, PHASES,
};
struct test_state {
	struct rq rq;
	struct task_struct current, waking, extra_ts;
	struct walt_task_struct curr, wake, extra_wts;
};
static void setup(struct test_state *s, int phase, bool c, bool w,
		  bool backlog, bool crowded, bool higher)
{
	s->rq.clock = 800000000;
	s->rq.curr = &s->current;
	s->current.android_vendor_data1 = &s->curr;
	s->waking.android_vendor_data1 = &s->wake;
	s->extra_ts.android_vendor_data1 = &s->extra_wts;
	s->curr.ts = &s->current;
	s->wake.ts = &s->waking;
	s->extra_wts.ts = &s->extra_ts;
	s->curr.mvp_list.next = c ? &s->rq.wrq.mvp_tasks : &s->curr.mvp_list;
	s->wake.mvp_list.next = w ? &s->rq.wrq.mvp_tasks : &s->wake.mvp_list;
	s->extra_wts.mvp_list.next = &s->rq.wrq.mvp_tasks;
	s->curr.mvp_prio = c ? 3 : WALT_NOT_MVP;
	s->wake.mvp_prio = w ? (higher ? 4 : 1) : WALT_NOT_MVP;
	s->extra_wts.mvp_prio = 2;
	s->rq.cfs.h_nr_running = crowded ? 3 : 1;
	s->rq.wrq.mvp_tasks.next = c ? &s->curr.mvp_list :
		w ? &s->wake.mvp_list : backlog ? &s->extra_wts.mvp_list : &s->rq.wrq.mvp_tasks;
	if (phase == ACTIVE_LIMIT || phase == ACTIVE_EXPIRED)
		s->rq.wrq.mvp_arrival_time = s->rq.clock - MAX_MVP_TIME_NS -
			(phase == ACTIVE_EXPIRED);
	if (phase == COOL_LIMIT || phase == COOL_EXPIRED || phase == COOL_CLOCK_BEFORE) {
		s->rq.wrq.skip_mvp = true;
		s->rq.wrq.mvp_throttle_time = phase == COOL_CLOCK_BEFORE ?
			s->rq.clock + 1 : s->rq.clock - MVP_THROTTLE_TIME_NS -
			(phase == COOL_EXPIRED);
	}
}
int main(void)
{
	unsigned int checks = 0;
	for (int p = 0; p < PHASES; ++p)
		for (unsigned int bits = 0; bits < 32; ++bits) {
			bool c = bits & 1, w = bits & 2, backlog = bits & 4,
			     crowded = bits & 8, higher = bits & 16;
			bool begin = p == ACTIVE_EXPIRED && c;
			bool end = p == COOL_EXPIRED;
			bool skip = p == COOL_LIMIT || p == COOL_CLOCK_BEFORE || begin;
			bool known_waiting = c || w || backlog;
			struct test_state a = {0}, b = {0};
			bool preempt = false, nopreempt = false;
			setup(&a, p, c, w, backlog, crowded, higher);
			walt_cfs_tick(&a.rq);
			assert(a.rq.wrq.skip_mvp == skip);
			assert(a.rq.runtime_updates == c);
			assert(a.rq.reschedules == (crowded && known_waiting && (begin || end)));
			if (p == NO_ARRIVAL || (!c && p == ACTIVE_LIMIT))
				assert(a.rq.clock_calls == 0);
			if (end)
				assert(a.rq.wrq.mvp_throttle_time == 0);
			if (begin)
				assert(a.rq.wrq.mvp_arrival_time == 0);
			setup(&b, p, c, w, backlog, crowded, higher);
			walt_cfs_check_preempt_wakeup(NULL, &b.rq, &b.waking,
				&preempt, &nopreempt, 0, NULL, NULL, 0);
			assert(b.rq.wrq.skip_mvp == skip);
			assert(b.rq.runtime_updates == c);
			assert(!(preempt && nopreempt));
			if (skip) {
				assert(!nopreempt);
				assert(preempt == begin);
			} else if (!c) {
				assert(!nopreempt);
				assert(preempt == (w || (backlog && end)));
			} else {
				assert(preempt == (end || (w && higher)));
				assert(nopreempt == !preempt);
			}
			checks += 2;
		}
	/* Disabled WALT is still a true no-op for the wake decision. */
	struct test_state off = {0};
	bool preempt = false, nopreempt = false;
	setup(&off, COOL_EXPIRED, true, true, false, true, true);
	walt_disabled = true;
	walt_cfs_tick(&off.rq);
	walt_cfs_check_preempt_wakeup(NULL, &off.rq, &off.waking,
		&preempt, &nopreempt, 0, NULL, NULL, 0);
	assert(off.rq.wrq.skip_mvp && !off.rq.clock_calls);
	assert(!preempt && !nopreempt && !off.rq.reschedules && !off.rq.runtime_updates);
	printf("PASS: %u native WALT tick/wake decisions and WALT-disabled control\n", checks);
	return 0;
}
"""
    functions = "\n".join(c_function(source, name) for name in (
        "walt_cfs_task_throttled", "walt_cfs_first_unthrottled_mvp",
        "walt_cfs_update_mvp_throttle", "walt_cfs_tick", "walt_cfs_check_preempt_wakeup"
    ))
    with tempfile.TemporaryDirectory(prefix="marble-walt-cooldown-") as temp:
        c = Path(temp) / "probe.c"
        exe = Path(temp) / "probe"
        c.write_text("\n".join([constants, stubs, functions, harness]))
        subprocess.run([os.environ.get("CC", "cc"), "-std=c11", "-O2", "-Wall",
                        "-Werror", "-Wextra", "-Wno-unused-parameter",
                        "-fsanitize=undefined", str(c), "-o", str(exe)], check=True)
        subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    main(Path(sys.argv[1]))
