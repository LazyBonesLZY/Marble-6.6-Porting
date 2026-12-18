#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Host-check the exact Marble WALT idle RT source selection code.

Usage: python3 test-marble-walt-newidle-rt-source-retry.py <prepared-kernel-source>
Uses mock runqueues and lock state only; never schedules tasks on a kernel.
"""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

MOCK = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef uint64_t u64;
#define CPU_COUNT 8
#define for_each_possible_cpu(i) for ((i)=0; (i)<CPU_COUNT; (i)++)
#define max(a,b) ((a)>(b)?(a):(b))
#define READ_ONCE(x) (x)
struct root_domain { int index; };
struct walt_task_struct { u64 last_wake_ts; };
struct task_struct {
	struct walt_task_struct wts;
	struct walt_task_struct *android_vendor_data1;
	unsigned long cpus_mask, effective;
	unsigned long *cpus_ptr;
	bool migration_disabled;
	int cpu;
};
struct rt_rq { bool pushable_tasks; };
struct rq {
	int cpu, nr_running;
	bool local_rt, active, halted, reserved, high_irq;
	struct root_domain *rd;
	u64 clock;
	struct rt_rq rt;
	struct task_struct *pick;
};
static struct root_domain rd_a, rd_b;
static struct rq queues[CPU_COUNT];
static struct task_struct tasks[CPU_COUNT];
static bool rcu, target_locked, source_locked;
static int attempts, unlocks, moves, destination, pulled, current_source;
static int cancel_on_src, cancel_kind;
static int change_on_src, change_kind;

static struct rq *cpu_rq(int cpu) { return &queues[cpu]; }
static bool cpu_active(int cpu) { return queues[cpu].active; }
static bool cpu_halted(int cpu) { return queues[cpu].halted; }
static bool is_reserved(int cpu) { return queues[cpu].reserved; }
static bool sched_cpu_high_irqload(int cpu) { return queues[cpu].high_irq; }
static bool sched_rt_runnable(const struct rq *rq) { return rq->local_rt; }
static bool plist_head_empty(const bool *has) { return !*has; }
static bool is_migration_disabled(const struct task_struct *p) { return p->migration_disabled; }
static bool cpumask_test_cpu(int cpu, const unsigned long *mask) { return !!(*mask & (1UL << cpu)); }
static void rcu_read_lock(void)
{
	assert(target_locked && !source_locked && !rcu);
	rcu = true;
}
static void rcu_read_unlock(void)
{
	assert(target_locked && !source_locked && rcu);
	rcu = false;
}
enum cancel_state {
	CANCEL_NONE, CANCEL_FAIR, CANCEL_RT, CANCEL_INACTIVE, CANCEL_HALTED,
	CANCEL_RESERVED, CANCEL_IRQ, CANCEL_DOMAIN
};
enum transition_state {
	SWITCH_NONE, SWITCH_SOURCE_INACTIVE, SWITCH_SOURCE_DOMAIN, SWITCH_EMPTY
};
static void double_lock_balance(struct rq *to, struct rq *from)
{
	assert(rcu && target_locked && !source_locked && to->cpu == destination && from != to);
	source_locked = true;
	current_source = from->cpu;
	attempts++;
	if (from->cpu == cancel_on_src) {
		switch (cancel_kind) {
		case CANCEL_FAIR: to->nr_running++; break;
		case CANCEL_RT: to->local_rt=true; break;
		case CANCEL_INACTIVE: to->active=false; break;
		case CANCEL_HALTED: to->halted=true; break;
		case CANCEL_RESERVED: to->reserved=true; break;
		case CANCEL_IRQ: to->high_irq=true; break;
		case CANCEL_DOMAIN: to->rd=&rd_b; break;
		default: break;
		}
	}
	if (from->cpu == change_on_src) {
		switch (change_kind) {
		case SWITCH_SOURCE_INACTIVE: from->active=false; break;
		case SWITCH_SOURCE_DOMAIN: from->rd=&rd_b; break;
		case SWITCH_EMPTY: from->pick=NULL; break;
		default: break;
		}
	}
}
static void double_unlock_balance(struct rq *to, struct rq *from)
{
	assert(rcu && target_locked && source_locked && to->cpu == destination && from->cpu == current_source);
	source_locked = false;
	unlocks++;
}
static struct task_struct *pick_highest_pushable_task(struct rq *src, int d)
{
	assert(source_locked && src->cpu == current_source && d == destination);
	/* The native picker uses the task's non-effective cpus_mask. */
	if (src->pick && cpumask_test_cpu(d, &src->pick->cpus_mask))
		return src->pick;
	return NULL;
}
static void deactivate_task(struct rq *src, struct task_struct *p, int flags)
{
	assert(!flags && source_locked && src->cpu == p->cpu && src->cpu == current_source);
	assert(p == src->pick && !moves);
	src->pick = NULL;
	pulled = src->cpu;
}
static void set_task_cpu(struct task_struct *p, int cpu)
{
	assert(cpu == destination && source_locked && pulled == p->cpu);
	assert(cpumask_test_cpu(cpu, p->cpus_ptr) && !p->migration_disabled);
	p->cpu = cpu;
}
static void activate_task(struct rq *to, struct task_struct *p, int flags)
{
	assert(!flags && !moves && source_locked && to->cpu == p->cpu && to->cpu == destination);
	assert(to->rd == &rd_a && !to->nr_running && !to->local_rt);
	to->nr_running++;
	moves++;
}
"""

TEST = r"""
enum status {
	OK, NO_PUSH, NOMINAL_AFFINITY, EFFECTIVE_AFFINITY, PINNED, SOURCE_INACTIVE,
	FOREIGN_DOMAIN, RECENT, EXACT_THRESHOLD, SAME_CLOCK, REVERSED_CLOCK,
	SOURCE_LOST_ON_LOCK, DOMAIN_LOST_ON_LOCK, TASK_LOST_ON_LOCK, STATUS_MAX
};
static bool eligible(enum status status)
{
	return status == OK || status == EXACT_THRESHOLD ||
	       status == SAME_CLOCK || status == REVERSED_CLOCK;
}
static void reset(int dest)
{
	assert(!rcu && !source_locked);
	attempts = unlocks = moves = 0;
	cancel_on_src = change_on_src = -1;
	cancel_kind = CANCEL_NONE;
	change_kind = SWITCH_NONE;
	destination = dest;
	pulled = -1;
	target_locked = true;
	for (int cpu=0; cpu<CPU_COUNT; cpu++) {
		queues[cpu] = (struct rq){ .cpu=cpu, .clock=1000000, .rd=&rd_a, .active=true };
		tasks[cpu] = (struct task_struct){ .cpu=cpu,
		    .cpus_mask=(1UL<<CPU_COUNT)-1, .effective=(1UL<<CPU_COUNT)-1,
		    .wts={ .last_wake_ts=700000 } };
		tasks[cpu].android_vendor_data1 = &tasks[cpu].wts;
		tasks[cpu].cpus_ptr = &tasks[cpu].effective;
	}
}
static void set_status(int cpu, enum status s)
{
	struct rq *q = &queues[cpu];
	struct task_struct *p = &tasks[cpu];
	if (s == NO_PUSH)
		return;
	q->rt.pushable_tasks = true;
	q->pick = p;
	switch (s) {
	case NOMINAL_AFFINITY: p->cpus_mask &= ~(1UL<<destination); break;
	case EFFECTIVE_AFFINITY: p->effective &= ~(1UL<<destination); break;
	case PINNED: p->migration_disabled=true; break;
	case SOURCE_INACTIVE: q->active=false; break;
	case FOREIGN_DOMAIN: q->rd=&rd_b; break;
	case RECENT: p->wts.last_wake_ts=750001; break;
	case EXACT_THRESHOLD: p->wts.last_wake_ts=750000; break;
	case SAME_CLOCK: p->wts.last_wake_ts=1000000; break;
	case REVERSED_CLOCK: p->wts.last_wake_ts=1000001; break;
	case SOURCE_LOST_ON_LOCK: change_on_src=cpu; change_kind=SWITCH_SOURCE_INACTIVE; break;
	case DOMAIN_LOST_ON_LOCK: change_on_src=cpu; change_kind=SWITCH_SOURCE_DOMAIN; break;
	case TASK_LOST_ON_LOCK: change_on_src=cpu; change_kind=SWITCH_EMPTY; break;
	default: break;
	}
}
static void check(int expected)
{
	bool ret = walt_balance_rt(&queues[destination]);
	assert(ret == (expected >= 0));
	assert(pulled == expected && moves == (expected >= 0));
	assert(target_locked && !source_locked && !rcu && attempts == unlocks);
}
int main(void)
{
	unsigned int cases=0;
	for (int dest=0; dest<CPU_COUNT; dest++)
		for (int a=0; a<CPU_COUNT; a++) if (a != dest)
			for (int b=a+1; b<CPU_COUNT; b++) if (b != dest)
				for (enum status x=OK; x<STATUS_MAX; x++)
					for (enum status y=OK; y<STATUS_MAX; y++) {
						/* Only one simulated transition per lock pair. */
						if (x>=SOURCE_LOST_ON_LOCK && y>=SOURCE_LOST_ON_LOCK)
							continue;
						reset(dest);
						set_status(a,x);
						set_status(b,y);
						check(eligible(x)?a:eligible(y)?b:-1);
						if (eligible(x)) assert(attempts==1);
						cases++;
					}
	for (int kind=CANCEL_FAIR; kind<=CANCEL_DOMAIN; kind++)
		for (int where=1; where<=2; where++) {
			reset(0);
			set_status(1,where==1?OK:EFFECTIVE_AFFINITY);
			set_status(2,OK);
			set_status(4,OK);
			cancel_on_src=where;
			cancel_kind=kind;
			check(-1);
			assert(attempts==where);
			cases++;
		}
	/* No double locking for an already busy destination. */
	reset(0); set_status(1,OK); queues[0].nr_running=1; check(-1);
	assert(attempts==0); cases++;
	/* Even a larger source clock is used for the exact 250us threshold. */
	reset(0); set_status(1,EXACT_THRESHOLD); queues[0].clock=999998; check(1); cases++;
	printf("PASS %u scoped WALT RT source/order/affinity/250us and destination-lock cases\n",cases);
	return 0;
}
"""


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("source", type=Path)
    root = ap.parse_args().source
    source = (root / "kernel/sched/walt/walt_lb.c").read_text()
    body = source[source.index("static inline int has_pushable_tasks("):
                  source.index("\n__read_mostly unsigned int sysctl_sched_force_lb_enable")]
    assert "walt_newidle_cpu_eligible" in body and body.count("activate_task(this_rq, p, 0)") == 1
    with tempfile.TemporaryDirectory(prefix="marble-walt-rt-retry-") as temp:
        src = Path(temp) / "test.c"
        exe = src.with_name("test")
        src.write_text(MOCK + body + TEST)
        subprocess.run([os.environ.get("CC", "gcc"), "-std=c11", "-O2", "-Wall", "-Wextra",
                        "-Werror", "-fsanitize=undefined", "-fno-sanitize-recover=all",
                        str(src), "-o", str(exe)], check=True)
        subprocess.run([exe], check=True)


if __name__ == "__main__":
    main()
