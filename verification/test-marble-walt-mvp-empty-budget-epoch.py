#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Run the real WALT budget/wake/tick logic on benign host scheduling snapshots."""
import difflib
import os
import re
import shlex
import subprocess
import sys
from pathlib import Path
from tempfile import TemporaryDirectory

native, revised = map(Path, sys.argv[1:3])
walt = native / "kernel/sched/walt"
before = (walt / "walt_cfs.c").read_text()
after = revised.read_text()
header = (walt / "walt.h").read_text()
fair = (native / "kernel/sched/fair.c").read_text()
core = (walt / "walt.c").read_text()


def cfunc(src, name):
    start = re.search(rf"(?m)^[^\n]*\b{name}\([^;{{]*?\n\{{", src)
    if not start:
        raise ValueError(name)
    end = src.index("\n}", start.end()) + 2
    return src[start.start():end]


# The ordinary single-task path need not re-enter the fair picker or switch class.
assert "if (!sched_fair_runnable(rq))\n\t\tgoto idle;" in fair
assert "if (!walt_fair_task(next))\n\t\twrq->mvp_arrival_time = 0;" in core
prior = cfunc(before, "walt_cfs_account_mvp_runtime")
new = cfunc(after, "walt_cfs_account_mvp_runtime")
assert prior != new
assert before.replace(prior, new, 1) == after
# Only the last real budget exhaustion clears the arrival; transient queues and
# the 500ms protection/100ms cooldown implementation are literally unchanged.
assert re.search(r"walt_cfs_deactivate_mvp_task\(rq, curr\);\s*"
                 r"/\*.*?\*/\s*if \(!wrq->num_mvp_tasks\)\s*"
                 r"wrq->mvp_arrival_time = 0;", new, re.S)
additions="\n".join(line[2:] for line in difflib.ndiff(prior.splitlines(),new.splitlines()) if line.startswith("+ "))
assert "skip_mvp" not in additions and "mvp_throttle_time" not in additions
pick = cfunc(after, "walt_cfs_replace_next_task_fair")
assert pick == cfunc(before, "walt_cfs_replace_next_task_fair")
admit_clock = re.search(r"(?m)^\tif \(!wrq->mvp_arrival_time\) \{\n"
                        r"\t\tupdate_rq_clock\(rq\);\n"
                        r"\t\twrq->mvp_arrival_time = rq->clock;\n\t\}", pick).group()
constants = "\n".join(re.findall(
    r"(?m)^#define WALT_(?:[A-Z_]*MVP(?:_[A-Z]+)?)\b.*$", header)
    + re.findall(r"(?m)^#define (?:MAX_MVP_TIME_NS|MVP_THROTTLE_TIME_NS)\s+\d+ULL$", after))
assert "500000000ULL" in constants and "100000000ULL" in constants
functions = (
    "walt_cfs_mvp_prio_limit", "walt_cfs_mvp_task_limit", "walt_cfs_mvp_total_exec",
    "walt_cfs_mvp_update_exec", "walt_cfs_mvp_admit", "walt_cfs_insert_mvp_task",
    "walt_cfs_deactivate_mvp_task", "walt_cfs_update_mvp_throttle",
    "walt_cfs_account_mvp_runtime", "walt_cfs_enqueue_task", "walt_cfs_dequeue_task",
    "walt_cfs_tick", "walt_cfs_check_preempt_wakeup",
)
stubs = r"""
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

typedef uint64_t u64;
#define U64_MAX UINT64_MAX
#define RQCF_UPDATED 1
#define max(a,b) ((a)>(b)?(a):(b))
#define unlikely(x) (x)
#define container_of(ptr,type,member) ((type *)((char *)(ptr)-offsetof(type,member)))
struct list_head { struct list_head *next,*prev; };
struct walt_task_struct {
    struct list_head mvp_list;
    u64 sum_exec_snapshot_for_total, sum_exec_snapshot_for_slice, total_exec;
    int mvp_prio;
};
struct sched_entity { u64 sum_exec_runtime; };
struct task_struct {
    void *android_vendor_data1;
    struct sched_entity se;
    int kind;
};
struct walt_rq {
    struct list_head mvp_tasks;
    u64 mvp_arrival_time, mvp_throttle_time;
    unsigned num_mvp_tasks;
    bool skip_mvp;
};
struct rq {
    struct walt_rq wrq;
    u64 clock;
    int __lock,clock_update_flags,resched;
    struct task_struct *curr;
    struct { int h_nr_running; } cfs;
};
struct worker {
    struct task_struct task;
    struct walt_task_struct wts;
};
static bool walt_disabled;
#define per_cpu(v, cpu) ((cpu)->wrq)
#define cpu_of(rq) (rq)
#define walt_lockdep_assert_rq(rq, unused) assert((rq)->__lock == 1)
#define trace_walt_cfs_deactivate_mvp_task(...) do {} while(0)
#define trace_walt_cfs_mvp_wakeup_preempt(...) do {} while(0)
#define trace_walt_cfs_mvp_wakeup_nopreempt(...) do {} while(0)
#define list_for_each(pos,head) for (pos=(head)->next; pos!=(head); pos=pos->next)
static void init_list(struct list_head *h) { h->next = h->prev = h; }
static bool list_empty(const struct list_head *h) { return h->next==h; }
static void list_add(struct list_head *item, struct list_head *prev)
{
    struct list_head *next = prev->next;
    item->next=next; item->prev=prev; prev->next=item; next->prev=item;
}
static void list_del(struct list_head *item)
{
    item->prev->next=item->next; item->next->prev=item->prev;
}
static void list_del_init(struct list_head *item) { list_del(item); init_list(item); }
static int walt_get_mvp_task_prio(struct task_struct *p) { return p->kind; }
static bool task_on_cpu(struct rq *rq, struct task_struct *p) { return rq->curr==p; }
static void raw_spin_lock(int *p) { assert(!*p); *p=1; }
static void raw_spin_unlock(int *p) { assert(*p==1); *p=0; }
static void update_rq_clock(struct rq *rq) { walt_lockdep_assert_rq(rq, NULL); rq->clock_update_flags |= RQCF_UPDATED; }
static void resched_curr(struct rq *rq) { walt_lockdep_assert_rq(rq, NULL); ++rq->resched; }
"""
# Use the actual next-picker epoch assignment. The model does not simulate the
# CFS tree or hardware: queue order/selection is explicit in each snapshot.
pick_stub = ("static void mark_mvp_pick(struct rq *rq)\n{\n"
             "\tstruct walt_rq *wrq = &rq->wrq;\n"+admit_clock+"\n}\n")
tests = r"""
#define T0 UINT64_C(1000000000)
static void make_worker(struct worker *w,int kind)
{
    init_list(&w->wts.mvp_list);
    w->task.android_vendor_data1=&w->wts;
    w->task.kind=kind;
    w->wts.mvp_prio=WALT_NOT_MVP;
    w->wts.sum_exec_snapshot_for_total=U64_MAX;
}
static void tick_at(struct rq *rq,u64 t)
{
    rq->clock=t;
    walt_cfs_tick(rq);
    assert(!rq->__lock);
}
static void add(struct rq *rq,struct worker *w)
{
    raw_spin_lock(&rq->__lock);
    walt_cfs_enqueue_task(rq,&w->task);
    raw_spin_unlock(&rq->__lock);
}
static void pick_first(struct rq *rq,struct worker *w)
{
    assert(rq->wrq.mvp_tasks.next==&w->wts.mvp_list);
    raw_spin_lock(&rq->__lock);
    rq->curr=&w->task;
    mark_mvp_pick(rq);
    raw_spin_unlock(&rq->__lock);
}
static bool wake(struct rq *rq, struct worker *w)
{
    bool preempt=false,nopreempt=false;
    add(rq,w);
    raw_spin_lock(&rq->__lock);
    walt_cfs_check_preempt_wakeup(NULL,rq,&w->task,&preempt,&nopreempt,0,NULL,NULL,0);
    raw_spin_unlock(&rq->__lock);
    return preempt;
}
static void start(struct rq *rq, struct worker *w,int kind)
{
    init_list(&rq->wrq.mvp_tasks);
    rq->clock=T0;
    rq->cfs.h_nr_running=1;
    make_worker(w,kind);
    add(rq,w);
    pick_first(rq,w);
}
int main(void)
{
    const int kinds[]={WALT_RTG_MVP,WALT_BINDER_MVP,WALT_TASK_BOOST_MVP,WALT_LL_MVP,WALT_PIPELINE_MVP};
    unsigned count=0, missed=0, expiry_single=0, normalized=0;
    for (unsigned c=0; c<sizeof(kinds)/sizeof(kinds[0]); c++) {
        unsigned lim=walt_cfs_mvp_prio_limit(kinds[c]);
        for (unsigned pending=0;pending<3;pending++)
            for (unsigned cooldown=0;cooldown<2;cooldown++)
                for (int edge=-1;edge<=1;edge++) {
                    struct rq rq={};
                    struct worker cur={}, postponed[2]={};
                    start(&rq,&cur,kinds[c]);
                    if (cooldown) {
                        rq.wrq.mvp_arrival_time=0;
                        rq.wrq.skip_mvp=true;
                        rq.wrq.mvp_throttle_time=T0-10;
                    }
                    for (unsigned j=0;j<pending;j++) {
                        make_worker(&postponed[j],WALT_RTG_MVP);
                        add(&rq,&postponed[j]);
                    }
                    rq.cfs.h_nr_running+=pending;
                    cur.task.se.sum_exec_runtime=(u64)(lim+edge);
                    tick_at(&rq,T0+lim+1);
                    assert(cur.wts.total_exec==(u64)(lim+edge));
                    assert(rq.wrq.num_mvp_tasks==pending+(edge==-1));
                    assert(rq.wrq.skip_mvp==(bool)cooldown);
                    assert(rq.wrq.mvp_throttle_time==(cooldown?T0-10:0));
                    assert(rq.wrq.mvp_arrival_time==
                          (cooldown||(EXPECT_FIXED&&!pending&&edge>=0)?0:T0));
                    if (!cooldown&&!pending&&edge>=0)
                        expiry_single++;
                    count++;
                }
        for (unsigned e=0;e<4;e++) {
            const u64 elapsed[]={MAX_MVP_TIME_NS-1,MAX_MVP_TIME_NS,
                                  MAX_MVP_TIME_NS+1,MAX_MVP_TIME_NS+(10*WALT_MVP_SLICE)};
            struct rq rq={};
            struct worker cur={},new={};
            start(&rq,&cur,kinds[c]);
            cur.task.se.sum_exec_runtime=lim;
            tick_at(&rq,T0+lim);
            assert(!rq.resched && !rq.wrq.num_mvp_tasks && list_empty(&rq.wrq.mvp_tasks));
            /* The exhausted task stays the only plain CFS runnable task. */
            tick_at(&rq,T0+elapsed[e]-1);
            rq.clock=T0+elapsed[e];
            make_worker(&new,WALT_BINDER_MVP);
            rq.cfs.h_nr_running=2;
            assert(wake(&rq,&new));
            pick_first(&rq,&new);
            tick_at(&rq,T0+elapsed[e]);
            assert(rq.wrq.skip_mvp==(!EXPECT_FIXED&&elapsed[e]>MAX_MVP_TIME_NS));
            assert(rq.wrq.num_mvp_tasks==1 && new.wts.total_exec==0);
            if (rq.wrq.skip_mvp) missed++;
            if (!rq.wrq.skip_mvp && elapsed[e]>MAX_MVP_TIME_NS)
                normalized++;
            count++;
        }
    }

    /* A remaining queued MVP keeps the continuous epoch and protection intact. */
    struct rq cont={};
    struct worker cur={},next={};
    start(&cont,&cur,WALT_BINDER_MVP);
    make_worker(&next,WALT_BINDER_MVP);
    add(&cont,&next);
    cont.cfs.h_nr_running=2;
    cur.task.se.sum_exec_runtime=WALT_MVP_SLICE;
    tick_at(&cont,T0+WALT_MVP_SLICE);
    assert(cont.wrq.mvp_arrival_time==T0 && cont.wrq.num_mvp_tasks==1);
    pick_first(&cont,&next);
    tick_at(&cont,T0+MAX_MVP_TIME_NS);
    assert(!cont.wrq.skip_mvp);
    tick_at(&cont,T0+MAX_MVP_TIME_NS+1);
    assert(cont.wrq.skip_mvp);
    u64 cool=cont.wrq.mvp_throttle_time;
    assert(cool==T0+MAX_MVP_TIME_NS+1);
    next.task.se.sum_exec_runtime=WALT_MVP_SLICE;
    tick_at(&cont,cool+1);
    assert(cont.wrq.skip_mvp && cont.wrq.mvp_throttle_time==cool && !cont.wrq.num_mvp_tasks);
    tick_at(&cont,cool+MVP_THROTTLE_TIME_NS);
    assert(cont.wrq.skip_mvp);
    tick_at(&cont,cool+MVP_THROTTLE_TIME_NS+1);
    assert(!cont.wrq.skip_mvp && !cont.wrq.mvp_throttle_time);
    count+=5;

    /* Temporary dequeue/restore is not a budget exhaustion. */
    struct rq requeue={};
    struct worker moved={};
    start(&requeue,&moved,WALT_BINDER_MVP);
    raw_spin_lock(&requeue.__lock);
    walt_cfs_dequeue_task(&requeue,&moved.task);
    assert(!requeue.wrq.num_mvp_tasks && requeue.wrq.mvp_arrival_time==T0);
    walt_cfs_enqueue_task(&requeue,&moved.task);
    assert(requeue.wrq.num_mvp_tasks==1 && requeue.wrq.mvp_arrival_time==T0);
    raw_spin_unlock(&requeue.__lock);
    count++;
    printf("scenarios=%u last_exhaustions_checked=%u prematurely_throttled_new_batches=%u recovered_new_batches=%u\n",
           count,expiry_single,missed,normalized);
    return 0;
}
"""
with TemporaryDirectory(prefix="marble-mvp-epoch-") as tmp:
    root = Path(tmp)
    for fixed, src in [(0,before),(1,after)]:
        source = root/f"probe-{fixed}.c"
        exe = root/f"probe-{fixed}"
        source.write_text("\n".join([constants,stubs,*[cfunc(src,name) for name in functions],pick_stub,tests]))
        cc=shlex.split(os.getenv("CC","cc"))
        subprocess.run(cc+["-std=gnu11","-O2","-Wall","-Wextra","-Werror","-Wno-unused-parameter",
                       "-fsanitize=undefined","-fno-sanitize-recover=all",f"-DEXPECT_FIXED={fixed}",
                       str(source),"-o",str(exe)],check=True)
        print(("candidate" if fixed else "previous")+":",flush=True)
        subprocess.run([str(exe)],check=True)
