#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Exercise ordinary fair, delayed Binder UX admission with exact WALT C.

Usage: python3 test-marble-walt-binder-late-sync-ux.py <prepared-kernel-tree>
Binder/RQ locks and refs are mocked. This is not a device or Binder benchmark.
"""
import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile

MOCK = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef unsigned int u32;
typedef uint64_t u64;
#define SCHED_NORMAL 0
#define SCHED_FIFO 1
#define MAX_RT_PRIO 100
#define PF_EXITING 1
#define TF_ONE_WAY 1
#define WALT_NOT_MVP (-1)
#define WALT_BINDER_MVP 1
#define WALT_LL_MVP_BASE 3
#define WALT_LL_MVP_MAX 13
#define WALT_LL_MVP WALT_LL_MVP_BASE
#define WALT_PIPELINE_MVP 14
#define WALT_DDL_MVP 15
#define WALT_MVP_SLICE 3000000
#define WALT_MVP_LIMIT 12000000
#define U64_MAX UINT64_MAX
#define max(a,b) ((a)>(b)?(a):(b))
#define likely(x) (x)
#define READ_ONCE(v) (v)
#define cmpxchg(p, old, new) __sync_val_compare_and_swap(p, old, new)
struct list_head { struct list_head *next; };
struct walt_task_struct {
	struct list_head mvp_list;
	int mvp_prio;
	u32 binder_sync_ux_id;
	u64 sum_exec_snapshot_for_total, sum_exec_snapshot_for_slice, total_exec;
};
struct task_struct {
	int policy, prio, flags, refs;
	bool scoped_tag, fair, queued, other_mvp;
	struct { u64 sum_exec_runtime; } se;
	struct walt_task_struct *w;
};
struct binder_thread { struct task_struct *task; };
struct binder_transaction {
	unsigned int flags, need_reply;
	int debug_id, lock;
	struct binder_thread *from;
};
struct rq { struct task_struct *curr; };
struct rq_flags { bool locked; };
struct walt_rq { int unused; };
static struct rq mock_rq;
static struct walt_rq mock_wrq;
#define per_cpu(name, cpu) (*((void)(cpu), &mock_wrq))
static int cpu_of(struct rq *rq) { (void)rq; return 0; }
static struct list_head already_on_list;
static struct task_struct *receiver_for_lock;
static unsigned int acquisitions, releases, rq_entries, enqueues;
static bool walt_disabled, binder_lock, rq_lock, inject_new_scope;

static bool task_on_rq_queued(struct task_struct *t) { return t->queued; }
static bool walt_fair_task(struct task_struct *t) { return t->fair; }

static void spin_lock(int *lock)
{
	assert(!*lock && !binder_lock && !rq_lock);
	*lock = binder_lock = true;
}
static void spin_unlock(int *lock)
{
	assert(*lock && binder_lock && !rq_lock);
	*lock = binder_lock = false;
}
static void get_task_struct(struct task_struct *t)
{
	assert(binder_lock && !rq_lock && t != receiver_for_lock);
	t->refs++;
	acquisitions++;
}
static void put_task_struct(struct task_struct *t)
{
	assert(!binder_lock && !rq_lock && t->refs == 1);
	t->refs--;
	releases++;
}
static struct rq *task_rq_lock(struct task_struct *t, struct rq_flags *rf)
{
	assert(!binder_lock && !rq_lock && acquisitions == releases && t == receiver_for_lock);
	rq_lock = rf->locked = true;
	rq_entries++;
	if (inject_new_scope)
		t->w->binder_sync_ux_id = 55;
	return &mock_rq;
}
static void task_rq_unlock(struct rq *rq, struct task_struct *t, struct rq_flags *rf)
{
	assert(rq == &mock_rq && rq_lock && rf->locked && t == receiver_for_lock);
	rq_lock = rf->locked = false;
}
static bool list_empty(const struct list_head *l) { return l->next == l; }
static int walt_get_mvp_task_prio(struct task_struct *t)
{
	if (t->scoped_tag)
		return WALT_LL_MVP;
	if (t->other_mvp)
		return WALT_PIPELINE_MVP;
	if (t->w->binder_sync_ux_id)
		return WALT_BINDER_MVP;
	return WALT_NOT_MVP;
}
static bool walt_cfs_mvp_admit(struct walt_task_struct *wts, int prio, u64 runtime);
static void walt_cfs_insert_mvp_task(struct walt_rq *wrq, struct walt_task_struct *wts,
				     bool at_front)
{
	assert(wrq == &mock_wrq && at_front && rq_lock && !binder_lock);
	assert(wts->mvp_prio == WALT_BINDER_MVP);
	enqueues++;
	wts->mvp_list.next = &already_on_list;
}
"""

TEST = r"""
#define BIT(n) (1U << (n))
int main(void)
{
	unsigned int accepted = 0, marked_only = 0;
	for (unsigned int v = 0; v < BIT(20); v++) {
		struct walt_task_struct source = { .mvp_prio = WALT_NOT_MVP },
					target = { .mvp_prio = WALT_NOT_MVP };
		struct task_struct sender = {
			.policy = v & BIT(7) ? SCHED_FIFO : SCHED_NORMAL,
			.prio = v & BIT(7) ? 50 : 120,
			.flags = v & BIT(6) ? PF_EXITING : 0,
			.w = &source, .scoped_tag = !(v & BIT(8)),
		};
		struct task_struct receiver = {
			.policy = v & BIT(9) ? SCHED_FIFO : SCHED_NORMAL,
			.prio = v & BIT(9) ? 50 : 120,
			.queued = !(v & BIT(10)), .fair = !(v & BIT(13)),
			.other_mvp = !!(v & BIT(15)), .se = { BIT(24) },
			.w = &target,
		};
		struct binder_thread from = { .task = v & BIT(5) ? &receiver : &sender };
		struct binder_transaction t = {
			.flags = v & BIT(1) ? TF_ONE_WAY : 0,
			.need_reply = !(v & BIT(2)),
			.debug_id = v & BIT(3) ? 0 : (v & BIT(19) ? -7 : 99),
			.from = v & BIT(4) ? NULL : &from,
		};
		target.binder_sync_ux_id = v & BIT(12) ? 42 : 0;
		target.mvp_list.next = v & BIT(14) ? &already_on_list :
				       (v & BIT(17) ? NULL : &target.mvp_list);
		target.total_exec = v & BIT(16) ? WALT_MVP_SLICE : 0;
		target.sum_exec_snapshot_for_total = v & BIT(16) ?
			receiver.se.sum_exec_runtime - WALT_MVP_SLICE : U64_MAX;
		receiver_for_lock = &receiver;
		mock_rq.curr = v & BIT(11) ? &sender : &receiver;
		walt_disabled = !!(v & BIT(18));
		inject_new_scope = false;
		acquisitions = releases = rq_entries = enqueues = 0;

		/* Bits 14,15,16,17 affect admission but do not alter ownership. */
		bool use = !(v & ((BIT(14)-1) | BIT(18)));
		bool enqueue = use && !(v & (BIT(14)|BIT(15)|BIT(16)|BIT(17)));
		walt_binder_admit_late_sync_ux(v & BIT(0) ? NULL : &t, &receiver, &target);
		assert(!binder_lock && !rq_lock && !sender.refs && acquisitions == releases);
		assert(target.binder_sync_ux_id == (v & BIT(12) ? 42U : (use ? (u32)t.debug_id : 0)));
		assert(enqueues == (unsigned int)enqueue);
		if (!(v & BIT(12)) && use) {
			assert(!walt_binder_sync_ux_end(&target, 100));
			assert(walt_binder_sync_ux_end(&target, (u32)t.debug_id));
			assert(target.binder_sync_ux_id == 0);
			accepted++;
			marked_only += !enqueue;
		}
	}
	/* A different owner becoming active before the RQ recheck isn't replaced. */
	struct walt_task_struct a = { .mvp_prio = WALT_NOT_MVP },
				b = { .mvp_prio = WALT_NOT_MVP };
	struct task_struct sender = { SCHED_NORMAL, 120, 0, 0, true, true, true, false, { 0 }, &a };
	struct task_struct receiver = { SCHED_NORMAL, 120, 0, 0, false, true, true, false, { 0 }, &b };
	struct binder_thread thread = { &sender };
	struct binder_transaction tx = { 0, 1, 88, 0, &thread };
	b.mvp_list.next = &b.mvp_list;
	receiver_for_lock = &receiver;
	mock_rq.curr = &receiver;
	acquisitions = releases = rq_entries = enqueues = 0;
	inject_new_scope = true;
	walt_disabled = false;
	walt_binder_admit_late_sync_ux(&tx, &receiver, &b);
	assert(b.binder_sync_ux_id == 55 && !enqueues && acquisitions == 1 &&
	       releases == 1 && rq_entries == 1);
	assert(!walt_binder_sync_ux_end(&b, 88) && walt_binder_sync_ux_end(&b, 55));
	printf("PASS %u late Binder admission cases, %u scopes (%u without new MVP admission), "
	       "1 existing-owner race check, real bounded admission and transaction-ID retirement\n",
	       BIT(20), accepted, marked_only);
}
"""


def function(source, name):
    m = re.search(r"^static (?:inline )?[\w ]+ " + re.escape(name) + r"\([^;]*?\)\n\{", source, re.M)
    if m is None:
        raise ValueError(f"missing native function {name}")
    return source[m.start():source.index("\n}", m.end()) + 2]


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("source", type=Path)
    root = ap.parse_args().source
    native = (root / "kernel/sched/walt/walt_cfs.c").read_text()
    header = (root / "kernel/sched/walt/walt.h").read_text()
    names = (
        "walt_binder_sync_ux_begin", "walt_binder_sync_ux_end", "walt_binder_late_sender_tagged",
        "walt_binder_admit_late_sync_ux", "walt_cfs_mvp_prio_limit", "walt_cfs_mvp_total_exec",
        "walt_cfs_mvp_update_exec", "walt_cfs_mvp_admit",
    )
    body = function(header, "walt_mvp_is_sa_ux") + "\n" + function(header, "walt_binder_sync_ux_policy")
    body += "\n".join(function(native, n) for n in names)
    with tempfile.TemporaryDirectory(prefix="marble-binder-late-") as temp:
        src = Path(temp) / "test.c"
        exe = src.with_name("test")
        src.write_text(MOCK + body + TEST)
        subprocess.run([os.environ.get("CC", "gcc"), "-std=c11", "-O2", "-Wall", "-Wextra",
                        "-Werror", "-fsanitize=undefined", "-fno-sanitize-recover=all",
                        str(src), "-o", str(exe)], check=True)
        subprocess.run([exe], check=True)


if __name__ == "__main__":
    main()
