#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Exercise real WALT Binder functions against simulated normal call/idle states.

Usage: python3 verification/test-oplus-walt-binder-idle-legacy-ux.py PATH_TO_PATCHED_ROOTLESS_SOURCE
The input must have the native Binder idle-hint recipe patch applied.
No Binder transaction is created or sent to any device.
"""
import pathlib
import re
import subprocess
import sys
import tempfile

root = pathlib.Path(sys.argv[1]).resolve()
paths = ("include/linux/sched/walt.h", "kernel/sched/walt/walt.h", "kernel/sched/walt/walt.c",
         "kernel/sched/walt/walt_cfs.c", "kernel/sched/walt/trace.h")
patch = (pathlib.Path(__file__).resolve().parents[1] / "patches/kernel" /
         "oplus-marble-walt-binder-idle-legacy-ux.patch")
names = ("walt_binder_sync_ux_policy", "walt_binder_sync_ux_active", "walt_task_low_latency_flags",
         "walt_low_latency_task", "walt_binder_low_latency_task", "walt_binder_sync_ux_begin",
         "walt_binder_sync_ux_end", "binder_set_priority_hook", "walt_binder_end_legacy_ux",
         "binder_restore_priority_hook")


def extract(root, prefix):
    source = (root / "kernel/sched/walt/walt.h").read_text() + "\n" + (
        root / "kernel/sched/walt/walt_cfs.c").read_text()
    functions = []
    for name in names:
        m = re.search(r"(?m)^static[^\n]*\b" + name + r"\(", source)
        if not m:
            assert prefix == "old_" and name in ("walt_task_low_latency_flags",
                                                  "walt_binder_end_legacy_ux")
            continue
        text = source[m.start():source.index("\n}", m.start()) + 2]
        for f in names:
            text = re.sub(r"\b" + f + r"\b", prefix + f, text)
        functions.append(text)
    return "\n\n".join(functions) + "\n"

STUB = r'''

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <assert.h>
typedef uint8_t u8;
typedef uint32_t u32;
#define WALT_LOW_LATENCY_PROCFS_BIT 1
#define WALT_LOW_LATENCY_BINDER_BIT 2
#define WALT_LOW_LATENCY_PIPELINE_BIT 4
#define WALT_LOW_LATENCY_HEAVY_BIT 8
#define WALT_LOW_LATENCY_BIT_MASK 12
#define MAX_RT_PRIO 100
#define SCHED_NORMAL 0
#define TF_ONE_WAY 1
#define TASK_BOOST_STRICT_MAX 3
#define WALT_LL_MVP 4
#define WALT_BINDER_MVP 5
#define unlikely(x) (x)
#define READ_ONCE(p) __atomic_load_n(&(p),__ATOMIC_RELAXED)
#define WRITE_ONCE(p,v) __atomic_store_n(&(p),(v),__ATOMIC_RELAXED)
#define cmpxchg(p,o,n) __sync_val_compare_and_swap((p),(o),(n))
static unsigned idle_exchanges;
#define xchg(p,n) (idle_exchanges++, __atomic_exchange_n((p),(n),__ATOMIC_ACQ_REL))
struct list_head { struct list_head *next; };
static bool list_empty(struct list_head *l) { return l->next==l; }
struct walt_task_struct {
 struct list_head mvp_list;
 u32 binder_sync_ux_id;
 u8 low_latency;
 bool binder_legacy_ux;
 int boost,mvp_prio;
};
struct task_struct {
 struct walt_task_struct *android_vendor_data1;
 struct task_struct *group_leader;
 int util,prio,policy;
 bool rtg,tagged;
 unsigned drop,resched;
};
struct binder_transaction { u32 debug_id,flags; bool need_reply; int android_vendor_data1; };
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
struct rq { struct { int h_nr_running; } cfs; struct task_struct *task; };
static struct walt_rq { unsigned num_mvp_tasks, mvp_arrival_time; } wrq_state;
#define per_cpu(name, cpu) wrq_state
struct rq_flags { int d; };
static struct task_struct *current;
static struct rq runqueue={.cfs={2}};
static bool walt_disabled;
static int sysctl_walt_low_latency_task_threshold=50;
static int task_util(struct task_struct *t) { return t->util; }
static bool task_in_related_thread_group(struct task_struct *t){ return t->rtg; }
static int walt_get_mvp_task_prio(struct task_struct *t){ return t->tagged?WALT_LL_MVP:0; }
static struct rq *task_rq_lock(struct task_struct *t,struct rq_flags *rf){runqueue.task=t;return &runqueue;}
static void task_rq_unlock(struct rq *rq,struct task_struct *t,struct rq_flags *rf){assert(rq->task==t);}
static void walt_cfs_deactivate_mvp_task(struct rq *r,struct task_struct *t){assert(t==r->task);t->drop++;}
static void resched_curr(struct rq *rq){rq->task->resched++;}
'''

MAIN = r'''
int main(void)
{
 unsigned checks=0, releases=0, no_difference=0;
 unsigned begin_checks=0;
 for (unsigned f=0; f<16; f++)
 for (unsigned g=0; g<8; g++)
 for (unsigned opts=0; opts<64; opts++)
 for (unsigned id=0; id<3; id++) {
  struct walt_task_struct old={.low_latency=f,.boost=(opts&16)?TASK_BOOST_STRICT_MAX:0,
       .binder_sync_ux_id=id,.mvp_prio=(opts&32)?WALT_BINDER_MVP:1};
  struct walt_task_struct now=old;
  now.low_latency=f&~WALT_LOW_LATENCY_BINDER_BIT;
  now.binder_legacy_ux=!!(f&WALT_LOW_LATENCY_BINDER_BIT);
  struct list_head fake_other={0};
  old.mvp_list.next=now.mvp_list.next=(g&4)?&fake_other:NULL;
  struct walt_task_struct src={.boost=(g&2)?TASK_BOOST_STRICT_MAX:0};
  struct task_struct sender={.android_vendor_data1=&src,.rtg=!!(g&1),.tagged=!!(g&2),.prio=(g&4)?80:105};
  sender.group_leader=&sender;
  struct task_struct po={.android_vendor_data1=&old,.rtg=!!(g&2),.prio=(opts&1)?80:120,
       .util=(opts&2)?90:30,.policy=(opts&4)?1:SCHED_NORMAL};
  po.group_leader=&po;
  struct task_struct pn=po;pn.android_vendor_data1=&now;pn.group_leader=&pn;
  struct binder_transaction ot={.flags=(opts&8)?TF_ONE_WAY:0,.debug_id=(g&1)?1:2,
       .need_reply=!(opts&8),.android_vendor_data1=9};
  struct binder_transaction nt=ot;
  walt_disabled=(opts&16)&&!(g&1);
  current=&sender;
  if (opts&32) {
   old_binder_set_priority_hook(NULL,&ot,&po);
   new_binder_set_priority_hook(NULL,&nt,&pn);
   assert(old.low_latency==new_walt_task_low_latency_flags(&now));
   assert(old.binder_sync_ux_id==now.binder_sync_ux_id);
   assert(ot.android_vendor_data1==nt.android_vendor_data1);
   assert(old.boost==now.boost);
   begin_checks++;
  }
  assert(old_walt_low_latency_task(&po)==new_walt_low_latency_task(&pn));
  assert(old_walt_binder_low_latency_task(&po)==new_walt_binder_low_latency_task(&pn));
  unsigned prior_flags=old.low_latency;
  bool idle=!(opts&8);
  bool local=!(opts&2)||!(g&1);
  bool remove=idle&&local&&!walt_disabled&&new_walt_binder_sync_ux_policy(&pn)&&
              (prior_flags&WALT_LOW_LATENCY_BINDER_BIT);
  current=local?&po:&sender;
  old_binder_restore_priority_hook(NULL,idle?NULL:&ot,&po);
  current=local?&pn:&sender;
  unsigned before=idle_exchanges;
  new_binder_restore_priority_hook(NULL,idle?NULL:&nt,&pn);
  assert(idle_exchanges==before+(unsigned)remove);

  unsigned expected=remove?prior_flags&~WALT_LOW_LATENCY_BINDER_BIT:prior_flags;
  assert(new_walt_task_low_latency_flags(&now)==expected);
  assert(old.low_latency==prior_flags);
  assert(now.binder_sync_ux_id==old.binder_sync_ux_id);
  assert(now.boost==old.boost);
  if (!remove) {
   assert(po.drop==pn.drop && po.resched==pn.resched);
   assert(old_walt_low_latency_task(&po)==new_walt_low_latency_task(&pn));
   no_difference++;
  } else {
   assert(!now.binder_legacy_ux && pn.drop<=1 && pn.resched==pn.drop);
   unsigned at_release=idle_exchanges;
   assert(!new_walt_binder_end_legacy_ux(&pn,&now,true));
   assert(at_release==idle_exchanges);
   releases++;
  }
  checks++;
 }
 assert(releases && no_difference && begin_checks);
 printf("PASS %u restore cases, %u unchanged, %u legacy idle releases; %u unchanged admission cases\n",
        checks,no_difference,releases,begin_checks);
 return 0;
}
'''

with tempfile.TemporaryDirectory(prefix="marble-binder-idle-model-") as tmp:
    tmp = pathlib.Path(tmp)
    for n in paths:
        target = tmp / n
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes((root / n).read_bytes())
    if "Restore is terminal" in (tmp / paths[3]).read_text():
        subprocess.run(["git", "apply", "--reverse", "--include=" + paths[3],
                        patch.with_name("marble-walt-binder-epoch-prime-vote.patch")],
                       cwd=tmp, check=True)
    # Remove the separately tested late-receive delta for the legacy preimage.
    late_patch = patch.with_name("marble-walt-binder-late-sync-ux.patch")
    if "static void walt_binder_admit_late_sync_ux(" in (tmp / paths[3]).read_text():
        subprocess.run(["git", "apply", "--reverse", str(late_patch)], cwd=tmp, check=True)
    subprocess.run(["git", "apply", "--reverse", str(patch)], cwd=tmp, check=True)
    program = tmp / "test.c"
    program.write_text(STUB + extract(tmp, "old_") + extract(root, "new_") + MAIN)
    binary = tmp / "test"
    subprocess.run(["cc", "-std=gnu11", "-Wall", "-Wextra", "-Werror",
                    "-Wno-unused-parameter", "-O2", "-fsanitize=undefined",
                    "-fno-sanitize-recover=all", program, "-o", binary], check=True)
    subprocess.run([binary], check=True)
