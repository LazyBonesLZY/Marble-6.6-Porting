#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Host checks of actual sch_fq enqueue and dequeue bookkeeping; no traffic."""
import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile

parser=argparse.ArgumentParser(description=__doc__)
parser.add_argument("before", type=Path)
parser.add_argument("after", type=Path)
args=parser.parse_args()
old,new=(p.read_text() for p in (args.before,args.after))


def fn(content, name):
    stop=re.search(r"(?m)^static[^\n]*\b"+name+r"\(",content)
    assert stop, name
    end=content.index("\n}",stop.end())+2
    return content[stop.start():end]


for name in ("fq_classify","fq_gc","fq_dequeue","fq_reset","fq_rehash","fq_dump_stats",
             "flow_queue_add","fq_packet_beyond_horizon","fq_erase_head"):
    assert fn(old,name)==fn(new,name),name

c=r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#define N 6
#define EVENTS 96
#define NET_XMIT_SUCCESS 0
#define NET_XMIT_DROP 1
#define unlikely(x) (x)
#define time_after(a,b) ((long)((b)-(a)) < 0)
#define max_t(type,x,y) ((type)(x)>(type)(y)?(type)(x):(type)(y))
typedef uint32_t u32;
typedef uint64_t u64;
typedef int64_t s64;
struct rb_node { int unused; };
struct rb_root { int unused; };
struct fq_skb_cb { u64 time_to_send; };
struct sk_buff {
    struct sk_buff *next;
    struct rb_node rbnode;
    void *dev;
    u64 tstamp;
    unsigned id, size, lane;
    int internal_reason;
    bool attached;
    struct fq_skb_cb cb;
};
struct fq_flow {
    struct sk_buff *head,*tail;
    struct rb_root t_root;
    unsigned long age;
    unsigned qlen, credit;
    bool detached;
};
struct fq_flow_head { struct fq_flow *first; };
struct fq_sched_data {
    unsigned inactive_flows;
    u64 ktime_cache,horizon;
    unsigned horizon_drop,stat_horizon_drops,stat_horizon_caps;
    unsigned stat_flows_plimit,stat_internal_packets,flow_plimit,quantum,flow_refill_delay;
    struct fq_flow_head new_flows;
    struct fq_flow internal, flows[N];
};
struct Qdisc {
    struct fq_sched_data qdata;
    struct { unsigned qlen; } q;
    unsigned limit,backlog,drops;
};
static unsigned long jiffies;
static u64 now;
static unsigned routed[3];

static void rb_erase(struct rb_node *n,struct rb_root *r) { assert(!"unexpected non-FIFO path in fixture"); }
static void *qdisc_dev(struct Qdisc *q) { return q; }
static struct fq_sched_data *qdisc_priv(struct Qdisc *s) { return &s->qdata; }
static void skb_mark_not_on_list(struct sk_buff *skb) { assert(skb->attached); skb->attached=false; skb->next=NULL; }
static void qdisc_qstats_backlog_inc(struct Qdisc *s,struct sk_buff *skb) { s->backlog+=skb->size; }
static void qdisc_qstats_backlog_dec(struct Qdisc *s,struct sk_buff *skb) { assert(s->backlog>=skb->size);s->backlog-=skb->size; }
static int qdisc_drop(struct sk_buff *skb,struct Qdisc *s,struct sk_buff **to_free)
{
    assert(!skb->attached);
    *to_free=skb;
    s->drops++;
    return NET_XMIT_DROP;
}
static bool fq_flow_is_detached(struct fq_flow *f) { return f->detached; }
static void fq_flow_add_tail(struct fq_flow_head *head,struct fq_flow *f) { assert(f->detached); head->first=f; f->detached=false; }
static struct fq_skb_cb *fq_skb_cb(struct sk_buff *skb) { return &skb->cb; }
static u64 ktime_get_ns(void) { return ++now; }
static struct fq_flow *fq_classify(struct sk_buff *skb,struct fq_sched_data *q)
{
    ++routed[skb->internal_reason];
    if (skb->internal_reason)
        return &q->internal;
    return &q->flows[skb->lane];
}
static void flow_queue_add(struct fq_flow *flow,struct sk_buff *skb)
{
    assert(!skb->attached);
    skb->attached=true;
    if (flow->head) {
        assert(flow->tail->cb.time_to_send <= skb->cb.time_to_send);
        flow->tail->next=skb;
    } else {
        flow->head=skb;
    }
    flow->tail=skb;
    skb->next=NULL;
}
"""
c+=fn(old,"fq_erase_head")+"\n"+fn(old,"fq_packet_beyond_horizon")+"\n"
for tag,src in (("old",old),("new",new)):
    for name in ("fq_enqueue","fq_dequeue_skb"):
        c+=fn(src,name).replace(name+"(",f"{name}_{tag}(",1)+"\n"

c+=r"""
static uint32_t number(uint32_t *s) { *s^=*s<<13;*s^=*s>>17;*s^=*s<<5;return *s; }
static unsigned visits,observed_internal_count,flow_limited,whole_q_limited;
struct outcome { unsigned packets,backlog,drops; u64 signature; };
static struct outcome run(unsigned seed, bool candidate)
{
    struct Qdisc sch={0};
    struct sk_buff skbs[EVENTS]={0};
    struct fq_sched_data *q=&sch.qdata;
    uint32_t rnd=seed * 0x9e3779b9U;
    unsigned fifo_id=0;
    u64 signature=0;
    jiffies=0;
    now=0;
    sch.limit=5+seed%11;
    q->flow_plimit=1+seed%4;
    q->flow_refill_delay=3;
    q->horizon=1024;
    q->horizon_drop=1;
    q->quantum=1200;
    q->inactive_flows=N;
    for (unsigned f=0;f<N;++f)
        q->flows[f].detached=true;
    for (unsigned i=0;i<EVENTS;++i) {
        u32 x=number(&rnd);
        jiffies++;
        if ((x&7) < 5) {
            struct sk_buff *skb=&skbs[fifo_id];
            struct sk_buff *to_free=NULL;
            skb->id=++fifo_id;
            skb->size=51+((x>>19)&255);
            skb->lane=(x>>5)%N;
            if ((x&7)==0) skb->internal_reason=1;
            if ((x&7)==1) skb->internal_reason=2;
            if ((x&65535)==48) skb->tstamp=now+9120; /* normal horizon-drop policy, unchanged */
            int sent=candidate ? fq_enqueue_new(skb,&sch,&to_free) : fq_enqueue_old(skb,&sch,&to_free);
            assert((sent==NET_XMIT_DROP)==(to_free==skb));
            signature=signature*33 + skb->id + 1024 * sent;
        } else {
            struct fq_flow *flow=&q->internal;
            /* During an actual dequeue internal is served before normal flows. */
            if (!flow->head) {
                for (unsigned f=0;f<N;++f) {
                    struct fq_flow *maybe=&q->flows[(f+(x>>5))%N];
                    if (maybe->head) {flow=maybe;break;}
                }
            }
            if (flow->head) {
                struct sk_buff *first=flow->head;
                if (candidate)
                    fq_dequeue_skb_new(&sch,flow,first);
                else
                    fq_dequeue_skb_old(&sch,flow,first);
                signature=signature*65 + first->id;
                assert(!first->attached);
                if (flow != &q->internal && !flow->head)
                    flow->detached=true;
            }
        }

        unsigned qlen=0,backlog=0,inactive=0;
        for (unsigned f=0;f<=N;++f) {
            const struct fq_flow *flow=f==N?&q->internal:&q->flows[f];
            unsigned walked=0;
            for (struct sk_buff *skb=flow->head;skb;skb=skb->next) {
                assert(skb->attached && walked++ <= EVENTS);
                backlog+=skb->size;
            }
            assert(walked==flow->qlen);
            qlen+=walked;
            if (f<N)
                inactive+=!walked;
        }
        assert(sch.q.qlen==qlen && sch.backlog==backlog);
        if (candidate)
            assert(q->inactive_flows==inactive);
        else {
            /* The baseline includes the unrelated control/fallback queue. */
            assert(q->inactive_flows==inactive - (u32)!!q->internal.qlen);
            observed_internal_count+=!!q->internal.qlen;
        }
        ++visits;
    }
    flow_limited+=q->stat_flows_plimit;
    whole_q_limited+=sch.drops;
    return (struct outcome){sch.q.qlen,sch.backlog,sch.drops,signature};
}
int main(void)
{
    for (unsigned seed=1;seed<=1024;++seed) {
        struct outcome a=run(seed,false);
        struct outcome b=run(seed,true);
        assert(a.packets==b.packets && a.backlog==b.backlog && a.drops==b.drops && a.signature==b.signature);
    }
    assert(visits==196608 && routed[0] && routed[1] && routed[2] && flow_limited && whole_q_limited);
    printf("paired_queue_transitions=%u active_internal_transitions=%u ordinary_choices=%u control_choices=%u allocation_fallback_choices=%u normalized_forwarding_identical=1\n",
           visits/2,observed_internal_count,routed[0],routed[1],routed[2]);
}
"""

with tempfile.TemporaryDirectory(prefix="marble-fq-bookkeeping-") as t:
    path=Path(t)
    (path/"check.c").write_text(c)
    subprocess.run(
        [os.environ.get("CC","cc"),"-std=gnu11","-O2","-Wall","-Wextra","-Werror",
         "-Wno-unused-parameter","-fsanitize=undefined","-fno-sanitize-recover=all",
         str(path/"check.c"),"-o",str(path/"check")],check=True,
    )
    subprocess.run([str(path/"check")],check=True)
