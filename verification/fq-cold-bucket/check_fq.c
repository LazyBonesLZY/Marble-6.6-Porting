// SPDX-License-Identifier: GPL-2.0-only
// Pure native C unit harness for exact extracted sch_fq functions. No sockets/devices.
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
typedef uint32_t u32;
typedef uint64_t u64;
struct rb_node { struct rb_node *parent, *rb_left, *rb_right; };
struct rb_root { struct rb_node *rb_node; };
#define rb_entry(p,t,m) ((t*)((char*)(p)-offsetof(t,m)))
static void rb_link_node(struct rb_node *n,struct rb_node *p,struct rb_node **slot)
{
    assert(!*slot);
    n->parent=p; n->rb_left=n->rb_right=NULL; *slot=n;
}
static void rb_insert_color(struct rb_node *n,struct rb_root *r) { (void)n; (void)r; }
static void transplant(struct rb_root *r,struct rb_node *x,struct rb_node *y)
{
    if (!x->parent) { assert(r->rb_node==x); r->rb_node=y; }
    else if (x->parent->rb_left==x) x->parent->rb_left=y;
    else { assert(x->parent->rb_right==x); x->parent->rb_right=y; }
    if (y) y->parent=x->parent;
}
static void rb_erase(struct rb_node *n,struct rb_root *r)
{
    if (!n->rb_left) transplant(r,n,n->rb_right);
    else if (!n->rb_right) transplant(r,n,n->rb_left);
    else {
        struct rb_node *y=n->rb_right;
        while (y->rb_left) y=y->rb_left;
        if (y->parent!=n) {
            transplant(r,y,y->rb_right);
            y->rb_right=n->rb_right; y->rb_right->parent=y;
        }
        transplant(r,n,y);
        y->rb_left=n->rb_left; y->rb_left->parent=y;
    }
    n->parent=n->rb_left=n->rb_right=NULL;
}
struct sock { u32 sk_hash; int sk_state; int sk_pacing_status; } sock[4097];
struct sk_buff { struct sock *sk; u32 priority; u32 hash; };
struct fq_flow {
    unsigned long age;
    struct rb_node fq_node;
    struct sock *sk;
    u32 socket_hash;
    int credit;
    struct fq_flow *next;
    u64 time_next_packet;
};
struct fq_sched_data {
    struct rb_root *fq_root;
    u32 flows,inactive_flows,orphan_mask,fq_trees_log,initial_quantum,rate_enable;
    u64 stat_gc_flows,stat_allocation_errors;
    struct fq_flow internal;
};
static struct fq_flow throttled;
static unsigned long jiffies;
static unsigned checks, bulk_calls, frees, slow_unthrottle;
static bool colliding, fail_alloc;
static void *fq_flow_cachep;
#define TC_PRIO_MAX 15
#define TC_PRIO_CONTROL 7
#define TCP_CLOSE 7
#define SK_PACING_FQ 2
#define HZ 250
#define FQ_GC_MAX 8
#define FQ_GC_AGE (3*HZ)
#define GFP_ATOMIC 0
#define __GFP_NOWARN 0
#define unlikely(x) (x)
#define time_after(a,b) (++checks, (long)((b)-(a))<0L)
#define smp_store_release(p,v) (*(p)=(v))
static u32 hash_ptr(const struct sock *p,u32 log)
{
    return colliding ? 0 : ((uintptr_t)p/sizeof(*p))&((1U<<log)-1U);
}
static int sk_listener(const struct sock *s) { return s->sk_state==10; }
static void skb_orphan(struct sk_buff *p) { p->sk=NULL; }
static u32 skb_get_hash(const struct sk_buff *p) { return p->hash; }
static void *kmem_cache_zalloc(void *m,int g) { (void)m; (void)g; return fail_alloc ? NULL : calloc(1,sizeof(struct fq_flow)); }
static void kmem_cache_free_bulk(void *p,int n,void **a)
{
    (void)p;
    assert(n>0 && n<=FQ_GC_MAX); bulk_calls++; frees+=(unsigned)n;
    for (int i=0;i<n;i++) free(a[i]);
}
static void fq_flow_unset_throttled(struct fq_sched_data *q,struct fq_flow *f)
{
    (void)q; assert(f->next==&throttled); f->next=NULL; slow_unthrottle++;
}
#if NEW
#include "actual_new.h"
#else
#include "actual_old.h"
#endif
static struct rb_root buckets[32];
static struct fq_sched_data newq(unsigned log)
{
    for (unsigned i=0;i<(1U<<log);i++) assert(!buckets[i].rb_node);
    return (struct fq_sched_data){.fq_root=buckets,.fq_trees_log=log,.initial_quantum=12000,.rate_enable=1,.orphan_mask=1023};
}
static struct fq_flow *findq(struct fq_sched_data *q,unsigned id)
{
    struct sock *sk=&sock[id];
    struct rb_node *n=q->fq_root[hash_ptr(sk,q->fq_trees_log)].rb_node;
    while(n) {
        struct fq_flow *f=rb_entry(n,struct fq_flow,fq_node);
        if (f->sk==sk) return f;
        n=f->sk>sk?n->rb_right:n->rb_left;
    }
    return NULL;
}
static struct fq_flow *seed(struct fq_sched_data *q,unsigned id,unsigned long age,bool detached)
{
    struct sock *sk=&sock[id];
    struct rb_root *rt=&q->fq_root[hash_ptr(sk,q->fq_trees_log)];
    struct rb_node **slot=&rt->rb_node,*parent=NULL;
    while (*slot) {
        parent=*slot;
        struct fq_flow *f=rb_entry(parent,struct fq_flow,fq_node);
        assert(f->sk!=sk);
        slot=f->sk>sk?&parent->rb_right:&parent->rb_left;
    }
    struct fq_flow *f=calloc(1,sizeof(*f));
    assert(f); f->sk=sk; f->socket_hash=sk->sk_hash;
    f->age=detached ? age|1UL : 0; f->credit=111;
    rb_link_node(&f->fq_node,parent,slot);
    q->flows++; q->inactive_flows+=detached;
    return f;
}
static struct fq_flow *getq(struct fq_sched_data *q,unsigned id)
{
    struct sk_buff p={.sk=&sock[id]};
    return fq_classify(&p,q);
}
static u32 checkedtree(struct rb_node *n,struct rb_node *parent, uintptr_t lower,uintptr_t upper)
{
    if (!n) return 0;
    struct fq_flow *f=rb_entry(n,struct fq_flow,fq_node);
    uintptr_t key=(uintptr_t)f->sk;
    assert(n->parent==parent && key>lower && key<upper);
    return 1+checkedtree(n->rb_left,n,key,upper)+checkedtree(n->rb_right,n,lower,key);
}
static void freeq(struct fq_sched_data *q)
{
    unsigned seen=0;
    for (unsigned j=0;j<(1U<<q->fq_trees_log);j++) {
        struct rb_root *r=&q->fq_root[j];
        seen+=checkedtree(r->rb_node,NULL,0,UINTPTR_MAX);
        while (r->rb_node) {
            struct rb_node *n=r->rb_node;
            rb_erase(n,r);
            free(rb_entry(n,struct fq_flow,fq_node));
        }
    }
    assert(seen==q->flows);
}
int main(void)
{
    for (unsigned i=0;i<4097;i++) {sock[i].sk_hash=10+i; sock[i].sk_state=1;}
    colliding=true; jiffies=1500;
    struct fq_sched_data q=newq(4);
    /* Cold miss along a path containing old detached, young detached, and throttled flows.
       Removing the root and subsequent nodes invalidates the original insertion slot. */
    (void)seed(&q,140,201,true);
    (void)seed(&q,80,201,true); /* not on the path to the new key */
    struct fq_flow *hot=seed(&q,150,jiffies-3*HZ+1,true);
    struct fq_flow *paced=seed(&q,160,0,false);
    paced->next=&throttled; paced->time_next_packet=333;
    (void)seed(&q,170,301,true);
    unsigned c=checks;
    assert(getq(&q,150)==hot && checks==c && q.stat_gc_flows==0);
    struct fq_flow *n=getq(&q,180);
    assert(n==findq(&q,180) && n->credit==12000 && n->socket_hash==sock[180].sk_hash);
    assert(q.stat_gc_flows==(NEW?2U:0U));
    assert((findq(&q,140)==NULL)==!!NEW && (findq(&q,170)==NULL)==!!NEW);
    assert(findq(&q,80) && findq(&q,150)==hot && findq(&q,160)==paced && paced->time_next_packet==333);
    assert(q.inactive_flows==(NEW?3U:5U) && q.flows==(NEW?4U:6U));
    assert(!slow_unthrottle);
    freeq(&q);

    q=newq(4);
    /* Limit still applies below the old occupancy floor, and no second batch. */
    for (unsigned i=0;i<14;i++) seed(&q,i+1,201,true);
    unsigned b=bulk_calls,f=frees;
    n=getq(&q,100);
    assert(n==findq(&q,100) && q.stat_gc_flows==(NEW?8U:0U));
    assert(bulk_calls-b==(NEW?1U:0U) && frees-f==(NEW?8U:0U));
    freeq(&q);

    q=newq(1);
    /* The existing above-threshold branch remains exactly one batch. */
    for (unsigned i=0;i<14;i++) seed(&q,i+1,201,true);
    b=bulk_calls; f=frees;
    n=getq(&q,100);
    assert(n==findq(&q,100) && q.stat_gc_flows==8 && bulk_calls==b+1 && frees==f+8);
    freeq(&q);

    q=newq(4);
    /* Strict age cutoff, including wrap. Control-priority and OOM fallbacks still work. */
    seed(&q,1,ULONG_MAX-1001,true);
    struct fq_flow *boundary=seed(&q,2,ULONG_MAX-249,true);
    jiffies=(ULONG_MAX-248)+3*HZ;
    struct sk_buff ctl={.sk=&sock[3],.priority=TC_PRIO_CONTROL};
    c=checks;
    assert(fq_classify(&ctl,&q)==&q.internal && checks==c);
    fail_alloc=true;
    assert(getq(&q,4)==&q.internal && q.stat_allocation_errors==1);
    fail_alloc=false;
    assert((findq(&q,1)==NULL)==!!NEW && findq(&q,2)==boundary && !findq(&q,4));
    freeq(&q);

    q=newq(4); colliding=false; jiffies=2000;
    unsigned sum=0;
    /* Distinct mock flow ownerships, half second between lookups. Never create real network traffic. */
    for (unsigned i=1;i<=4096;i++) {
        n=getq(&q,i);
        assert(n==findq(&q,i) && n->sk==&sock[i]);
        sum+=q.flows; jiffies+=HZ/2;
    }
    assert(q.stat_gc_flows>0);
    printf("%s | 5 production-C scenarios + 4096 synthetic cold misses | final flows %u, sum retained flows %u, releases %llu\n",
           NEW?"candidate":"baseline",q.flows,sum,(unsigned long long)q.stat_gc_flows);
    printf("bulk batches %u, age checks %u; pacing, priority, high-load GC and wrap preserved\n",bulk_calls,checks);
    freeq(&q);
}
