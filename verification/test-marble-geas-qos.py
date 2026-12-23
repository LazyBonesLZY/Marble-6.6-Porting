#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Run the prepared GEAS ioctl and FreqQoS write path with host 4+3+1 policies."""
from pathlib import Path
import subprocess
import sys
import tempfile

cpu = Path(sys.argv[1]).resolve() / 'kernel/sched/oplus_cpu'
arb = (cpu / 'freqqos_arbiter.c').read_text()
geas = (cpu / 'oplus_bsp_geas.c').read_text()
monitor = (cpu / 'oplus_bsp_freqqos_main.c').read_text()
assert monitor.index('freqqos_arbiter_remove_policy(p);') < monitor.index('raw_spin_lock_irqsave(&mfqm_lock')
assert 'kobject_create_and_add("qos_arbiter", kernel_kobj)' in arb
assert '.name = "parameters"' in arb
assert 'marble_game_create_geas(&geas_assist_ops)' in geas

shim = r'''
#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int32_t s32;
typedef int atomic64_t;
#define __aligned_u64 u64 __attribute__((aligned(8)))
#define BIT(n) (1UL << (n))
#define U32_MAX UINT32_MAX
#define S32_MAX INT32_MAX
#define U64_MAX UINT64_MAX
#define min(a,b) ((a) < (b) ? (a) : (b))
#define max(a,b) ((a) > (b) ? (a) : (b))
#define min_t(t,a,b) min((t)(a),(t)(b))
#define max_t(t,a,b) max((t)(a),(t)(b))
#define clamp_t(t,x,l,h) min_t(t,max_t(t,x,l),h)
#define div64_u64(n,d) ((n)/(d))
#define div_u64(n,d) ((n)/(d))
#define DIV_ROUND_UP(x,y) (((x)+(y)-1)/(y))
#define EXPORT_SYMBOL_GPL(x)
#define SCHED_CAPACITY_SCALE 1024
#define GEAS_CLUSTER_NR 3U
#define NR_CPUS 8
#define nr_cpu_ids NR_CPUS
#define cpu_present(c) ((c)<NR_CPUS)
#define num_possible_cpus() 8
#define cpumask_first(mask) __builtin_ctz(*(mask))
#define cpumask_test_cpu(c,m) ((*(m) & BIT(c)) != 0)
#define cpumask_set_cpu(c,m) (*(m) |= BIT(c))
#define cpumask_clear(m) (*(m) = 0)
#define cpumask_andnot(d,a,b) (*(d) = *(a) & ~*(b))
#define cpumask_intersects(a,b) (*(a) & *(b))
#define cpumask_empty(m) (!*(m))
#define for_each_cpu(c,m) for ((c)=0;(c)<8;(c)++) if (cpumask_test_cpu(c,m))
#define for_each_online_cpu(c) for_each_cpu(c,&online_mask)
#define DEFINE_MUTEX(n) int n
#define ATOMIC_NOTIFIER_HEAD(n) int n
#define atomic_notifier_call_chain(h,v,p) (*(h))
#define atomic64_inc(n) (++*(n))
#define mutex_lock(p) assert((*(p))++ == 0)
#define mutex_unlock(p) assert(--*(p) == 0)
#define down_read(p) mutex_lock(p)
#define up_read(p) mutex_unlock(p)
#define cpus_read_lock() mutex_lock(&hotplug)
#define cpus_read_unlock() mutex_unlock(&hotplug)
#define WARN_ON_ONCE(c) assert(!(c))
#define READ_ONCE(v) (v)
#define FREQ_QOS_MAX_DEFAULT_VALUE INT_MAX
#define FREQ_QOS_MIN_DEFAULT_VALUE 0
#define CPUFREQ_BOOST_FREQ 1
#define freq_qos_request_active(r) ((r)->qos != NULL)
#define cpufreq_for_each_valid_entry(o,t) for ((o)=(t);(o)->frequency;(o)++)
static int kstrtouint(char *s, int base, unsigned *v) {
    char *end;
    unsigned long n = strtoul(s, &end, base);
    if (!*s || *end || *s=='-' || n>UINT_MAX) return -EINVAL;
    *v = n; return 0;
}
typedef unsigned cpumask_t;
enum freq_qos_req_type { FREQ_QOS_MIN=1, FREQ_QOS_MAX };
struct freq_constraints { struct { s32 target_value; } max_freq; };
struct freq_qos_request { struct freq_constraints *qos; int type; struct { int prio; } pnode; };
struct cpufreq_frequency_table { unsigned frequency, flags; };
struct cpufreq_policy {
    unsigned min, max;
    struct { unsigned min_freq, max_freq; } cpuinfo;
    struct freq_constraints constraints;
    struct cpufreq_frequency_table *freq_table;
    cpumask_t *related_cpus;
    int refs, rwsem;
};
static struct cpufreq_policy policies[3];
static cpumask_t masks[3] = {15,112,128}, online_mask = 255, halted_mask;
static int hotplug, fail_after, ops;
static struct cpufreq_policy *cpufreq_cpu_get(int cpu) {
    assert(hotplug);
    for (int i=0;i<3;i++) if (masks[i] & online_mask & BIT(cpu)) {
        policies[i].refs++; return &policies[i];
    }
    return NULL;
}
static void cpufreq_cpu_put(struct cpufreq_policy *p) { assert(--p->refs >= 0); }
static int freq_qos_add_request(struct freq_constraints *q, struct freq_qos_request *r, int type, s32 n) {
    assert(!r->qos && n>=0);
    if (++ops == fail_after) return -ENOMEM;
    r->qos=q; r->type=type; r->pnode.prio=n; return 1;
}
static int freq_qos_update_request(struct freq_qos_request *r, s32 n) {
    assert(r->qos && n>=0);
    if (++ops == fail_after) return -ENOMEM;
    r->pnode.prio=n; return 0; /* aggregate unchanged is also success */
}
static int freq_qos_remove_request(struct freq_qos_request *r) {
    assert(r->qos); r->qos=NULL; ops++; return 1;
}
struct em_perf_state { unsigned long performance, frequency, power; };
'''

mocks = r'''
#define __user
#define access_ok(msg,n) ((msg)!=NULL)
#define task_thread_info(p) (p)
#define is_compat_thread(p) ((p)->compat)
#define system_32bit_el0_cpumask() (&compat_mask)
static cpumask_t compat_mask=0x7f;
#define get_user(v,p) ((v)=*(p),0)
#define copy_from_user(d,s,n) (memcpy((d),(s),(n)),0)
#define copy_to_user(d,s,n) (memcpy((d),(s),(n)),0)
#define PIDTYPE_PID 0
#define PF_KTHREAD 1
#define PF_EXITING 2
#define walt_get_halted_cpus() halted_mask
#define cpu_active(c) ((online_mask & BIT(c))!=0)
#define rcu_read_lock() mutex_lock(&rcu)
#define rcu_read_unlock() mutex_unlock(&rcu)
#define ktime_get_ns() 123
struct file;
struct pid { int refs; };
struct task_struct { int flags; cpumask_t cpus_mask; bool compat; };
static struct pid ids[4];
static struct task_struct tasks[4];
static struct pid *find_get_pid(int id) {
    if (id<1 || id>3) return NULL;
    ids[id].refs++; return &ids[id];
}
static void put_pid(struct pid *pid) { if (pid) assert(--pid->refs>=0); }
static struct task_struct *get_pid_task(struct pid *pid,int type) { return &tasks[pid-ids]; }
#define put_task_struct(p) ((void)(p))
static bool privileged=true;
#define geas_privileged() privileged
static int geas_lock, geas_cpu_enable=1, geas_nr_clusters=3, rcu;
static u64 geas_frame_cnt, geas_last_frame_ns, geas_recommendations, geas_fallbacks;
static struct geas_cluster_state { cpumask_t cpus; bool valid; unsigned first_cpu;
    u32 last_target_khz, last_dyn_power_uw, max_khz; } geas_clusters[3];
static u32 geas_targetload[]={100,100,100}, mock_pressure[8];
#define arch_scale_cpu_capacity(c) 1024UL
#define arch_scale_thermal_pressure(c) mock_pressure[c]
#define cpu_active_mask (&online_mask)
static unsigned cpumask_first_and(cpumask_t *a, cpumask_t *b) {
    return (*a & *b) ? __builtin_ctz(*a & *b) : NR_CPUS;
}
struct em_perf_table { struct em_perf_state *state; };
struct em_perf_domain { struct em_perf_table *em_table; int nr_perf_states, min_ps, max_ps; cpumask_t cpus; };
static struct em_perf_table tables[3];
static struct em_perf_domain domains[3];
#define em_cpu_get(c) (&domains[geas_cluster(c)])
#define em_span_cpus(pd) (&(pd)->cpus)
#define cpumask_equal(a,b) (*(a)==*(b))
#define rcu_dereference(p) (assert(rcu), (p))
static struct em_perf_state states[3][2] = {
    {{160,300,10},{320,900,25}}, {{400,600,60},{750,1800,200}}, {{550,700,140},{1024,2400,500}},
};
static void geas_probe_clusters_locked(void) { abort(); }
'''

checks = r'''
#define SET(node,str,rc) do { char line[] = str; assert(arb_commit(node,line)==(rc)); \
    assert(!arb_lock && !hotplug); for(int k=0;k<3;k++) assert(!policies[k].refs && !policies[k].rwsem); } while (0)
#define FLOOR(c) arb_votes[c].floor
#define CAP(c) arb_votes[c].ceiling
#define IO(cmd) geas_assist_ioctl(NULL,cmd,(unsigned long)&msg)
int main(void) {
    struct cpufreq_frequency_table opps[] = {{2000,0},{500,0},{2500,1},{1000,0},{1500,0},{0,0}};
    for(int i=0;i<3;i++) {
        policies[i].related_cpus=&masks[i]; policies[i].freq_table=opps;
        policies[i].cpuinfo.min_freq=500; policies[i].cpuinfo.max_freq=2500;
        geas_clusters[i].cpus=masks[i]; tasks[i+1].cpus_mask=255;
        geas_clusters[i].first_cpu=cpumask_first(&masks[i]); geas_clusters[i].valid=true;
        tables[i].state=states[i];
        domains[i]=(struct em_perf_domain){&tables[i],2,0,1,masks[i]};
        policies[i].min=states[i][0].frequency; policies[i].max=states[i][1].frequency;
        policies[i].constraints.max_freq.target_value=INT_MAX;
    }
    for(int i=0;i<8;i++) arb_khz[ARB_MAX][i]=arb_khz[ARB_THERMAL_MAX][i]=INT_MAX;
    SET(ARB_MIN,"0:1100",-ENODEV);
    arb_ready=true;
    SET(ARB_MIN,"0:1100 1:1200 5:1900\n",0);
    assert(ops==2 && FLOOR(0).pnode.prio==1500 && FLOOR(4).pnode.prio==2000);
    SET(ARB_MIN,"0:1100 5:1900",0); assert(ops==2);
    SET(ARB_MIN,"0:2000 7:bad",-EINVAL);
    SET(ARB_MAX,"0:900 0:800",-EINVAL); SET(ARB_MAX,"8:1500",-EINVAL);
    SET(ARB_MIN," ", -EINVAL); SET(ARB_MIN,"4:4294967295",-ERANGE);
    assert(ops==2 && arb_khz[ARB_MIN][0]==1100);
    SET(ARB_MAX,"0:1900",0); assert(CAP(0).pnode.prio==1500);
    SET(ARB_THERMAL_MAX,"3:1199",0);
    assert(CAP(0).pnode.prio==1000 && FLOOR(0).pnode.prio==1000);
    SET(ARB_THERMAL_MAX,"3:0",0);
    assert(CAP(0).pnode.prio==1500 && FLOOR(0).pnode.prio==1500);
    SET(ARB_MAX,"0:-1",0); assert(!CAP(0).qos);
    online_mask=0xfe; SET(ARB_MAX,"0:1999",0); assert(CAP(0).qos==&policies[0].constraints);
    online_mask=0x7f; SET(ARB_MIN,"2:1900 7:990",-ENODEV); assert(!arb_khz[ARB_MIN][2]);
    online_mask=255; fail_after=ops+3;
    SET(ARB_MAX,"0:1800 4:1100 7:1900",-ENOMEM);
    assert(!CAP(4).qos && !CAP(7).qos && FLOOR(4).pnode.prio==2000 && arb_khz[ARB_MAX][0]==1999);
    freqqos_arbiter_remove_policy(&policies[0]);
    assert(!FLOOR(0).qos && !CAP(0).qos && arb_khz[ARB_MAX][0]==INT_MAX);
    assert(FLOOR(4).qos); SET(ARB_MIN,"5:0",0); assert(!FLOOR(4).qos);
    struct geas_msg msg={};
    assert(GEAS_SET_BASE==0xc0b8dd00 && GEAS_UPDATE_LOAD==0xc0b8dd01 && sizeof(msg)==19792);
    assert(IO(GEAS_UPDATE_LOAD)==0 && IO(GEAS_SET_BASE)==-EINVAL);
    privileged=false; assert(IO(GEAS_SET_BASE)==-EPERM); privileged=true;
    msg.base.threads=1; msg.base.tid[0]=1; msg.load.prev_cpu[0]=7;
    assert(IO(GEAS_SET_BASE)==0 && ids[1].refs==1);
    msg.load.util[0]=msg.load.load[7]=300;
    assert(IO(GEAS_UPDATE_LOAD)==1 && msg.load.out.cpu[0]==6 && msg.load.out.map==1);
    assert(msg.load.out.khz[1]==600 && !msg.load.out.khz[3]);
    msg.load.util[0]=msg.load.load[7]=900;
    assert(IO(GEAS_UPDATE_LOAD)==1 && msg.load.out.cpu[0]==7 && msg.load.out.khz[2]==2400);
    mock_pressure[7]=512; assert(IO(GEAS_UPDATE_LOAD)==1 && msg.load.out.khz[2]==700);
    mock_pressure[7]=0; policies[2].constraints.max_freq.target_value=1600;
    assert(IO(GEAS_UPDATE_LOAD)==1 && msg.load.out.khz[2]==700);
    policies[2].constraints.max_freq.target_value=INT_MAX;
    domains[2].max_ps=0; assert(IO(GEAS_UPDATE_LOAD)==1 && msg.load.out.khz[2]==700);
    domains[2].max_ps=1; domains[2].em_table=NULL; assert(IO(GEAS_UPDATE_LOAD)==0);
    domains[2].em_table=&tables[2];
    tasks[1].compat=true; assert(IO(GEAS_UPDATE_LOAD)==1 && msg.load.out.cpu[0]==6);
    tasks[1].compat=false;
    msg.load.soft_max[2]=2000;
    assert(IO(GEAS_UPDATE_LOAD)==1 && msg.load.out.cpu[0]==6 && msg.load.out.khz[2]==700);
    halted_mask=BIT(6); assert(IO(GEAS_UPDATE_LOAD)==1 && msg.load.out.cpu[0]==7);
    tasks[1].cpus_mask=BIT(6); assert(IO(GEAS_UPDATE_LOAD)==0);
    halted_mask=0; msg.load.soft_max[2]=0; msg.load.util[0]=1025; assert(IO(GEAS_UPDATE_LOAD)==0);
    msg.base.threads=2; msg.base.tid[1]=99; assert(IO(GEAS_SET_BASE)==-ESRCH && ids[1].refs==1);
    msg.base.tid[1]=2; msg.base.maps.count=11; assert(IO(GEAS_SET_BASE)==-EINVAL);
    msg.base.maps.count=1; msg.base.maps.cpu[0][0]=6; msg.base.maps.cpu[0][1]=7;
    msg.load.util[0]=120; msg.load.prev_cpu[1]=6; msg.load.util[1]=500;
    assert(IO(GEAS_SET_BASE)==0 && IO(GEAS_UPDATE_LOAD)==1 && msg.load.out.cpu[1]==7);
    tasks[2].flags=PF_EXITING; assert(IO(GEAS_UPDATE_LOAD)==0);
    assert(geas_recommendations==9 && geas_fallbacks==5);
    tasks[2].flags=0; msg.base.maps.cpu[0][1]=8;
    assert(IO(GEAS_SET_BASE)==0 && IO(GEAS_UPDATE_LOAD)==0);
    msg.base.maps.cpu[0][1]=6; assert(IO(GEAS_SET_BASE)==0 && IO(GEAS_UPDATE_LOAD)==0);
    msg.base.threads=3; msg.base.tid[2]=3; msg.base.maps.count=0; msg.base.map_mask=64;
    assert(IO(GEAS_SET_BASE)==0 && IO(GEAS_UPDATE_LOAD)==1);
    assert(msg.load.out.map==6 && msg.load.out.cpu[2]==4);
    msg.load.soft_min[0]=950; assert(IO(GEAS_UPDATE_LOAD)==0);
    assert(!hotplug && !rcu && !geas_lock);
    for(int i=0;i<3;i++) assert(!policies[i].refs && !policies[i].rwsem);
    geas_drop_pipeline(&geas_pipe); assert(!ids[1].refs && !ids[2].refs && !ids[3].refs && !rcu && !geas_lock);
    puts("PASS: GEAS 0xdd 4+3+1 CPU/OPP selection and fallback; FreqQoS shared votes, reset, rollback and teardown");
}
'''
code = '\n'.join((shim, arb[arb.index('enum arb_node {'):arb.index('static ssize_t arb_format(')],
                  (cpu / 'geas_assist.h').read_text(), mocks,
                  geas[geas.index('static bool geas_limits('):geas.index('unsigned int oplus_geas_get_target_freq(')],
                  geas[geas.index('static struct geas_pipeline geas_pipe;'):geas.index('#ifdef CONFIG_COMPAT')], checks))
with tempfile.TemporaryDirectory(prefix='marble-geas-test-') as tmp:
    exe = Path(tmp) / 'check'
    subprocess.run(['cc', '-std=gnu11', '-Wall', '-Werror', '-Wno-unused-variable', '-O2',
                    '-fsanitize=undefined', '-fno-sanitize-recover=all', '-x', 'c', '-', '-o', exe],
                   input=code, text=True, check=True)
    subprocess.run([exe], check=True)
