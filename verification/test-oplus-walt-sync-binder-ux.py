#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Run production WALT Binder UX lifecycle helpers on a small host model."""
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile


def c_function(src: str, name: str) -> str:
    match = re.search(rf"^[^\n]*\b{name}\(", src, re.M)
    if not match:
        raise ValueError(f"missing production function {name}")
    opening = src.index("\n{", match.end())
    end = src.index("\n}", opening + 2) + 2
    return src[match.start() : end]


def main(root: Path) -> None:
    d = root / "kernel/sched/walt"
    source = (d / "walt_cfs.c").read_text()
    walt = (d / "walt.h").read_text()
    core = (d / "walt.c").read_text()
    assert "wts->binder_sync_ux_id = 0;" in core
    assert "register_trace_android_vh_binder_wait_for_work" not in source
    assert "register_trace_android_vh_binder_restore_priority(binder_restore_priority_hook, NULL)" in source
    stub = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
typedef uint32_t u32;
typedef uint8_t u8;
#define SCHED_NORMAL 0
#define SCHED_FIFO 1
#define SCHED_BATCH 3
#define MAX_RT_PRIO 100
#define TF_ONE_WAY 1
#define WALT_LL_MVP_BASE 3
#define WALT_LL_MVP_MAX 13
#define WALT_LL_MVP WALT_LL_MVP_BASE
#define WALT_BINDER_MVP 1
#define WALT_NOT_MVP -1
#define TASK_BOOST_STRICT_MAX 1000
#define WALT_LOW_LATENCY_PROCFS_BIT 1
#define WALT_LOW_LATENCY_BINDER_BIT 2
#define WALT_LOW_LATENCY_BIT_MASK 12
#define unlikely(x) (x)
#define READ_ONCE(x) (x)
#define WRITE_ONCE(x, v) ((x) = (v))
#define xchg(p, v) __atomic_exchange_n((p), (v), __ATOMIC_ACQ_REL)
static u32 swap_if_equal(u32 *p, u32 expected, u32 next)
{
	u32 old = *p;
	if (old == expected)
		*p = next;
	return old;
}
#define cmpxchg(p, expected, next) swap_if_equal(p, expected, next)
struct list_head { struct list_head *next; };
struct walt_task_struct {
	u32 binder_sync_ux_id;
	int boost, mvp_prio;
	u8 low_latency;
	bool binder_legacy_ux;
	struct list_head mvp_list;
};
struct task_struct {
	void *android_vendor_data1;
	struct task_struct *group_leader;
	int policy, prio, util;
	bool tagged, related;
};
struct binder_transaction {
	u32 flags;
	bool need_reply;
	int debug_id;
	int android_vendor_data1;
};
/* These earlier fixtures have no original sender on receiver-side calls.
 * The separately tested native late helper rejects that case without admission.
 */
static void __attribute__((unused))
walt_binder_admit_late_sync_ux(struct binder_transaction *t, struct task_struct *p,
                             struct walt_task_struct *w)
{
 (void)t;
 (void)p;
 (void)w;
}
struct rq { struct { int h_nr_running; } cfs; bool locked; int calls, resched; };
static struct walt_rq { unsigned num_mvp_tasks, mvp_arrival_time; } wrq_state;
#define per_cpu(name, cpu) wrq_state
struct rq_flags { int unused; };
static struct task_struct *current;
static struct rq runqueue;
static bool walt_disabled;
static int sysctl_walt_low_latency_task_threshold = 128;
static bool task_in_related_thread_group(struct task_struct *p) { return p->related; }
static int walt_get_mvp_task_prio(struct task_struct *p) { return p->tagged ? WALT_LL_MVP : WALT_NOT_MVP; }
static int task_util(struct task_struct *p) { return p->util; }
static bool list_empty(struct list_head *p) { return p->next == p; }
static struct rq *task_rq_lock(struct task_struct *p, struct rq_flags *r)
{
	(void)r;
	assert(p == current && !runqueue.locked);
	runqueue.locked = true;
	return &runqueue;
}
static void task_rq_unlock(struct rq *q, struct task_struct *p, struct rq_flags *r)
{
	(void)r;
	assert(q->locked && p == current);
	q->locked = false;
}
static void walt_cfs_deactivate_mvp_task(struct rq *q, struct task_struct *p)
{
	struct walt_task_struct *wts = p->android_vendor_data1;
	assert(q->locked && p == current);
	wts->mvp_prio = WALT_NOT_MVP;
	wts->mvp_list.next = &wts->mvp_list;
	q->calls++;
}
static void resched_curr(struct rq *q) { assert(q->locked); q->resched++; }
"""
    harness = r"""
struct state {
	struct task_struct src, dst;
	struct walt_task_struct from, to;
	struct binder_transaction outer, nested;
	struct list_head list;
};
static void setup(struct state *s)
{
	s->src.android_vendor_data1 = &s->from;
	s->src.group_leader = &s->src;
	s->src.policy = SCHED_NORMAL;
	s->src.prio = 120;
	s->dst.android_vendor_data1 = &s->to;
	s->dst.group_leader = &s->dst;
	s->dst.policy = SCHED_NORMAL;
	s->dst.prio = 120;
	s->dst.util = 40;
	s->to.mvp_prio = WALT_BINDER_MVP;
	s->to.mvp_list.next = &s->list;
	s->outer.debug_id = 14;
	s->outer.need_reply = true;
	s->nested.debug_id = 19;
	s->nested.need_reply = true;
	runqueue = (struct rq){ .cfs = { 2 } };
	current = &s->src;
}
int main(void)
{
	unsigned int checks = 0;
	for (unsigned int b = 0; b < 256; ++b) {
		struct state s = {0};
		setup(&s);
		bool tagged = b & 1, synchronous = b & 2, oneway = b & 4,
		     plain_fair = b & 8, valid_id = b & 16, target_is_current = b & 32,
		     tight_util = b & 64, unknown_group = b & 128;
		s.src.tagged = tagged;
		s.outer.need_reply = synchronous;
		s.outer.flags = oneway ? TF_ONE_WAY : 0;
		s.dst.policy = plain_fair ? SCHED_NORMAL : SCHED_BATCH;
		s.dst.util = tight_util ? 128 : 40;
		s.src.related = unknown_group;
		s.outer.debug_id = valid_id ? 14 : 0;
		if (target_is_current)
			current = &s.dst;
		binder_set_priority_hook(NULL, &s.outer, &s.dst);
		bool scoped = tagged && synchronous && !oneway && plain_fair &&
			      valid_id && !target_is_current;
		bool legacy = tagged && !scoped && !(synchronous && !oneway && !plain_fair) && !target_is_current;
		assert(s.to.binder_sync_ux_id == (scoped ? 14u : 0u));
		assert(s.to.binder_legacy_ux == legacy);
		assert(!(s.to.low_latency & WALT_LOW_LATENCY_BINDER_BIT));
		assert(walt_binder_low_latency_task(&s.dst) == ((legacy || scoped) && !tight_util));
		assert(walt_low_latency_task(&s.dst) == ((legacy || scoped) && !tight_util));
		assert(s.to.boost == 0 && s.src.prio == 120 && s.dst.prio == 120);
		checks++;
	}
	for (unsigned int b = 0; b < 32; ++b) {
		struct state s = {0};
		setup(&s);
		bool legacy = b & 1, matched = b & 2, idle = b & 4,
		     own_thread = b & 8, multiple = b & 16;
		s.src.tagged = true;
		binder_set_priority_hook(NULL, &s.outer, &s.dst);
		binder_set_priority_hook(NULL, &s.nested, &s.dst);
		assert(s.to.binder_sync_ux_id == 14);
		assert(!walt_binder_sync_ux_end(&s.to, 19));
		if (legacy)
			s.to.binder_legacy_ux = true;
		if (own_thread)
			current = &s.dst;
		runqueue.cfs.h_nr_running = multiple ? 2 : 1;
		wrq_state = (struct walt_rq){ .num_mvp_tasks = multiple, .mvp_arrival_time = 42 };
		binder_restore_priority_hook(NULL, idle ? NULL : matched ? &s.outer : &s.nested, &s.dst);
		bool release = own_thread && (idle || matched);
		assert(s.to.binder_sync_ux_id == (release ? 0u : 14u));
		assert(s.to.binder_legacy_ux == (legacy && !(own_thread && idle)));
		assert(runqueue.calls == (release && (idle || !legacy)));
		assert(runqueue.resched == (release && (idle || !legacy) && multiple));
		assert(wrq_state.mvp_arrival_time == (runqueue.calls && !multiple ? 0u : 42u));
		assert(!runqueue.locked);
		checks++;
	}
	/* A live transaction cannot give a native FIFO recipient a new UX scope. */
	struct state rt = {0};
	setup(&rt);
	rt.dst.policy = SCHED_FIFO;
	rt.dst.prio = 50;
	rt.src.tagged = true;
	binder_set_priority_hook(NULL, &rt.outer, &rt.dst);
	assert(rt.to.binder_sync_ux_id == 0 && !rt.to.binder_legacy_ux && rt.dst.prio == 50);
	printf("PASS: %u real WALT sync Binder UX cases plus unchanged FIFO route\n", checks);
	return 0;
}
"""
    functions = "\n".join(c_function(walt, name) for name in (
        "walt_mvp_is_sa_ux", "walt_binder_sync_ux_policy", "walt_binder_sync_ux_active",
        "walt_low_latency_task", "walt_binder_low_latency_task",
    ))
    functions += "\n" + "\n".join(c_function(source, name) for name in (
        "walt_binder_sync_ux_begin", "walt_binder_sync_ux_end",
        "binder_set_priority_hook", "walt_binder_end_legacy_ux", "binder_restore_priority_hook",
    ))
    with tempfile.TemporaryDirectory(prefix="marble-binder-ux-") as tmp:
        c = Path(tmp) / "probe.c"
        exe = Path(tmp) / "probe"
        c.write_text("\n".join([stub, functions, harness]))
        subprocess.run([os.environ.get("CC", "cc"), "-std=c11", "-O2", "-Wall",
                        "-Werror", "-Wextra", "-Wno-unused-parameter",
                        "-fsanitize=undefined", str(c), "-o", str(exe)], check=True)
        subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    main(Path(sys.argv[1]))
