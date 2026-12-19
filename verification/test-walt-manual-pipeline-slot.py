#!/usr/bin/env python3
"""Exercise actual native manual WALT hint selection with ordinary synthetic CPU state."""
import os
import re
import shlex
import subprocess
import sys
import tempfile
from pathlib import Path

if len(sys.argv)!=3:
    raise SystemExit('usage: test-walt-manual-pipeline-slot.py old-source new-source')
A, B=(Path(x)/'kernel/sched/walt' for x in sys.argv[1:])
P, Q=(x/'pipeline.c' for x in (A,B))
P, Q=P.read_text(),Q.read_text()
C, D=((x/'walt_cfs.c').read_text() for x in (A,B))

def body(text,name):
    m=re.search(r'^(?:static (?:inline )?)?(?:void|int|bool) '+name+r'\([^{}]+?\n\{.*?^\}',text,re.S|re.M)
    assert m,name
    return m.group()
for name in ('add_pipeline','remove_pipeline','rearrange_heavy','pipeline_check','pipeline_rearrange',
             'pipeline_set_unisolation','swap_pipeline_with_prime_locked','pipeline_hint_cpu_eligible'):
    assert body(P,name)==body(Q,name),name
assert body(C,'walt_wake_cpu_eligible')==body(D,'walt_wake_cpu_eligible')
assert body(C,'walt_bulk_wake_eligible')==body(D,'walt_bulk_wake_eligible')
assert body(C,'walt_find_energy_efficient_cpu')==body(D,'walt_find_energy_efficient_cpu')
for s in (P,Q):
    f=body(s,'rearrange_pipeline_preferred_cpus')
    assert f.count('raw_spin_lock_irqsave(&pipeline_lock, flags);')==1
    assert f.count('raw_spin_unlock_irqrestore(&pipeline_lock, flags);')==1
assert 'cpumask_test_cpu(cpu, READ_ONCE(p->cpus_ptr))' in body(Q,'pipeline_hint_cpu_eligible')
for allsrc in (A,B):
    old=allsrc/'sysctl.c'
    if old.exists():
        assert re.search(r'\.procname\s*=\s*"sched_pipeline",.*?\.mode\s*=\s*0644,',old.read_text(),re.S)
def select(text,name,suffix):
    f=body(text,name).replace(name+'(',name+suffix+'(')
    f=f.replace('static int assign_cpu = -1;', '').replace('static bool last_set_unisolation;', '')
    f=re.sub(r'\b(assign_cpu|last_set_unisolation)\b',lambda m: m.group()+suffix,f)
    return f
shim=r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
typedef uint64_t u64;
typedef uint32_t u32;
typedef unsigned cpumask_t;
#define WALT_NR_CPUS 8
#define SCHED_NORMAL 0
#define MAX_RT_PRIO 100
#define MANUAL_PIPELINE 1
#define WALT_LOW_LATENCY_PIPELINE_BIT 4
#define READ_ONCE(x) (x)
#define nr_cpu_ids WALT_NR_CPUS
#define raw_spin_lock_irqsave(lock,flags) do { assert(!pipeline_lock);pipeline_lock=1;flags=0; } while (0)
#define raw_spin_unlock_irqrestore(lock,flags) do { assert(pipeline_lock);pipeline_lock=0;(void)flags; } while (0)
#define for_each_cpu_wrap(cpu,mask,first) for(int ix_=0;ix_<nr_cpu_ids;ix_++) \
	if ((cpu=((first)+ix_)%nr_cpu_ids), (*(mask)&(1u<<cpu)))
#define for_each_cpu(cpu,mask) for(cpu=0;cpu<nr_cpu_ids;cpu++) if (*(mask)&(1u<<cpu))
struct task_struct { unsigned policy, prio, cpus; cpumask_t *cpus_ptr;
                      bool migration, fits_lower; unsigned long android_vendor_data1; };
struct walt_task_struct { struct task_struct *task; int pipeline_cpu, demand; void *grp; unsigned low_latency; };
static struct walt_task_struct *pipeline_wts[WALT_NR_CPUS];
static struct sched_cluster_mock { cpumask_t cpus; } max_cluster = {128},*sched_cluster[3] =
        {&max_cluster,&max_cluster,&max_cluster};
static struct { struct task_struct *curr; } rqs[WALT_NR_CPUS];
#define cpu_rq(cpu) (&rqs[(cpu)])
static unsigned active,online,halted,partial;
static cpumask_t cpus_for_pipeline;
static const cpumask_t *cpu_online_mask=&online;
static bool denied;
static int visits, pipeline_lock, changes, moves;
static int pipeline_nr, sched_boost_type, sysctl_sched_heavy_nr, sysctl_sched_pipeline_util_thres, num_sched_clusters;
static int assign_cpu_old, assign_cpu_new;
static bool last_set_unisolation_old, last_set_unisolation_new;
static bool is_max_possible_cluster_cpu(int c) { return cpumask_test_cpu(c,&max_cluster.cpus); }
static struct task_struct *wts_to_ts(struct walt_task_struct *w) { return w->task; }
static bool is_migration_disabled(struct task_struct *p) { return p->migration; }
static bool cpu_active(int c) { return active&(1u<<c); }
static bool cpu_online(int c) { return online&(1u<<c); }
static bool cpu_halted(int c) { return halted&(1u<<c); }
static unsigned cpumask_last(const cpumask_t *m) {
	for (int c=nr_cpu_ids-1;c>=0;c--) if (*m&(1u<<c)) return c;
	return nr_cpu_ids;
}
static bool cpumask_test_cpu(int c, const cpumask_t *m) {
	assert(c>=0 && c<nr_cpu_ids);return *m&(1u<<c);
}
static int cpumask_next_and(int prev,const cpumask_t *a,const cpumask_t *b) {
	for(int c=prev+1;c<nr_cpu_ids;c++) if ((*a&*b)&(1u<<c)) return c;
	return nr_cpu_ids;
}
static bool task_reject_partialhalt_cpu(struct task_struct *p,int c) {
	return (partial&(1u<<c)) && !p->fits_lower;
}
static bool is_prime_worthy(struct walt_task_struct *w) { return w && !w->task->fits_lower; }
static int pipeline_demand(struct walt_task_struct *w) { assert(w);return w->demand; }
static bool delay_rearrange(u64 t, int mode, bool force) { assert(mode==MANUAL_PIPELINE&&!force);visits++;return denied; }
static bool trace_sched_pipeline_tasks_enabled(void) { return false; }
#define trace_sched_pipeline_tasks(...) ((void)0)
static void trace_sched_pipeline_swapped(struct walt_task_struct *a,struct walt_task_struct *b) { assert(pipeline_lock);moves++; }
static void pipeline_set_unisolation(bool set, int mode) { assert(!pipeline_lock && mode==MANUAL_PIPELINE);changes++; }
static bool walt_pipeline_low_latency_task(struct task_struct *p) { return p && p->android_vendor_data1; }
'''
shim=shim.replace('static bool is_max_possible_cluster_cpu','static bool cpumask_test_cpu(int c, const cpumask_t *m);\nstatic bool is_max_possible_cluster_cpu')
tests=r'''
static struct task_struct ts[3];
static struct walt_task_struct wt[3];
static void init(unsigned n,int cursor)
{
	assert(n<=3);
	visits=changes=moves=pipeline_lock=0; denied=false; pipeline_nr=n; num_sched_clusters=3;
	sched_boost_type=sysctl_sched_heavy_nr=sysctl_sched_pipeline_util_thres=0;
	assign_cpu_old=assign_cpu_new=cursor;
	last_set_unisolation_old=last_set_unisolation_new=false;
	max_cluster.cpus=128u; cpus_for_pipeline=112;
	active=online=255u;halted=partial=0;
	for(unsigned k=0;k<WALT_NR_CPUS;k++) {
		rqs[k].curr=NULL;
		pipeline_wts[k]=k<n?&wt[k]:NULL;
	}
	for(unsigned k=0;k<3;k++) {
		ts[k]=(struct task_struct){.policy=0,.prio=120,.cpus=255,.cpus_ptr=&ts[k].cpus,
			.fits_lower=true,.android_vendor_data1=(unsigned long)&wt[k]};
		wt[k]=(struct walt_task_struct){.task=&ts[k],.pipeline_cpu=-1,.grp=&wt[k],.low_latency=4};
	}
}
static bool ordinary_legal(int cpu,struct task_struct *t) {
	return 0<=cpu && cpu<8 && !!((online&active&t->cpus&~halted&(t->fits_lower?255u:~partial))&(1u<<cpu));
}
int main(void)
{
	unsigned cases=0, recovered=0, lifecycle=0;
	for(int cursor=-1;cursor<=8;cursor++)
	for(unsigned configured=0;configured<16;configured++)
	for(unsigned allowed=0;allowed<256;allowed+=5)
	for(unsigned mode=0;mode<8;mode++) {
		init(1,cursor);
		cpus_for_pipeline=configured<<4;
		ts[0].cpus=allowed;
		online=(mode&1)?223:255;
		active=(mode&2)?191:online;
		halted=(mode&4)?64:0;
		partial=(mode&4)?128:0;
		ts[0].fits_lower=false;
		unsigned good=cpus_for_pipeline&online&active&allowed&~halted&~partial;
		int first=cursor>=7?0:cursor+1;
		int expected=8;
		for(int i=0;i<8;i++) {
			int x=(first+i)%8;
			if(good&(1u<<x)){ expected=x;break; }
		}
		assert(pipeline_manual_next_cpu(&wt[0],cursor,true)==expected);
		int narrow=cpumask_next_and(cursor,&cpus_for_pipeline,&online);
		if(narrow>=8)narrow=cpumask_next_and(-1,&cpus_for_pipeline,&online);
		assert(pipeline_manual_next_cpu(&wt[0],cursor,false)==narrow);
		cases++;
	}
	/*
	 * Exact whole manual assignment: spare slots rotate, valid old hints
	 * survive, and normal reconfiguration doesn't change task affinity.
	 */
	for(int prior=-1;prior<=6;prior++)
	for(unsigned allowed=0;allowed<8;allowed++)
	for(unsigned online_bits=0;online_bits<8;online_bits++)
	for(unsigned effects=0;effects<16;effects++) {
		if(prior>=0 && prior<4)continue;
		int x[2], v[2], u[2];
		for(int pass=0;pass<2;pass++) {
			init(1,-1);
			ts[0].cpus=(allowed<<4)|1u;
			wt[0].pipeline_cpu=prior;
			wt[0].grp=(effects&1)?NULL:&wt[0];
			if(effects&2) ts[0].policy=1;
			if(effects&4) ts[0].migration=true;
			if(effects&8) { active=191;halted=16;partial=32;ts[0].fits_lower=false; }
			online=online_bits<<4;
			if(pass)rearrange_pipeline_preferred_cpus_new(1);
			else rearrange_pipeline_preferred_cpus_old(1);
			assert(pipeline_lock==0 && ts[0].cpus==((allowed<<4)|1u));
			x[pass]=wt[0].pipeline_cpu;v[pass]=visits;u[pass]=changes;
		}
		assert(v[0]==v[1] && u[0]==u[1]);
		if(effects&6) { assert(x[0]==x[1]); }
		else {
			bool oldok=ordinary_legal(x[0],&ts[0]);
			assert(x[1]==-1 || ordinary_legal(x[1],&ts[0]));
			if(oldok)assert(x[0]==x[1]);
			if(!oldok && x[1]>=0)recovered++;
			if(x[1]<0)assert(walt_choose_pipeline_cpu_new(&ts[0],0,x[1])==-1);
		}
		lifecycle++;
	}
	/* Existing least-loaded order and prime demotion stay inside valid masks. */
	init(3,5);
	wt[0].pipeline_cpu=7; wt[0].demand=10;
	wt[1].pipeline_cpu=4; wt[1].demand=60;
	wt[2].pipeline_cpu=5; wt[2].demand=20;
	rearrange_pipeline_preferred_cpus_new(1);
	assert(wt[0].pipeline_cpu==4 && wt[1].pipeline_cpu==7 && moves==1);
	init(3,5);
	wt[0].pipeline_cpu=7; wt[0].demand=10;
	wt[1].pipeline_cpu=4; wt[1].demand=60; ts[1].fits_lower=false;
	wt[2].pipeline_cpu=5; wt[2].demand=20;
	partial=128;
	rearrange_pipeline_preferred_cpus_new(1);
	assert(wt[0].pipeline_cpu==7 && wt[1].pipeline_cpu==4 && moves==0);
	init(2,3);
	wt[0].pipeline_cpu=7; wt[0].demand=10; ts[0].cpus=(1u<<7)|(1u<<6);
	wt[1].pipeline_cpu=4; wt[1].demand=40;
	rearrange_pipeline_preferred_cpus_new(1);
	assert(wt[0].pipeline_cpu==6 && wt[1].pipeline_cpu==4);
	/* Re-evaluate a real affinity transition and keep the original basic CFS fallback. */
	init(1,-1);
	rearrange_pipeline_preferred_cpus_new(1);
	assert(wt[0].pipeline_cpu==4);
	ts[0].cpus=(1u<<6);
	rearrange_pipeline_preferred_cpus_new(2);
	assert(wt[0].pipeline_cpu==6);
	active=127u&~(1u<<6);
	rearrange_pipeline_preferred_cpus_new(3);
	assert(wt[0].pipeline_cpu==-1 && walt_choose_pipeline_cpu_new(&ts[0],6,-1)==-1);
	/* No boost for a denied prime promotion; voting resumes on a real move. */
	init(1,-1); ts[0].fits_lower=false; ts[0].cpus=1u<<4; wt[0].demand=600;
	rearrange_pipeline_preferred_cpus_new(1);
	assert(wt[0].pipeline_cpu==4 && !moves && !last_set_unisolation_new);
	ts[0].cpus |= 1u<<7;
	rearrange_pipeline_preferred_cpus_new(2);
	assert(wt[0].pipeline_cpu==7 && moves==1 && last_set_unisolation_new);
	/* Previous and alternate wake CPUs cannot bypass a transient partial halt. */
	init(3,5);
	wt[0].pipeline_cpu=4; ts[0].fits_lower=false; partial=32;
	rqs[4].curr=&ts[1];
	assert(walt_choose_pipeline_cpu_old(&ts[0],5,4)==5);
	assert(walt_choose_pipeline_cpu_new(&ts[0],5,4)==6);
	ts[0].cpus=48;
	assert(walt_choose_pipeline_cpu_new(&ts[0],5,4)==4);
	partial=16;
	assert(walt_choose_pipeline_cpu_new(&ts[0],5,4)==-1);
	sysctl_sched_heavy_nr=1;
	assert(walt_choose_pipeline_cpu_new(&ts[0],5,4)==walt_choose_pipeline_cpu_old(&ts[0],5,4));
	ts[0].migration=true;sysctl_sched_heavy_nr=0;
	assert(walt_choose_pipeline_cpu_new(&ts[0],5,4)==walt_choose_pipeline_cpu_old(&ts[0],5,4));
	/* Automatic mode and rate-limited windows still leave manual state alone. */
	init(1,-1);wt[0].pipeline_cpu=4;denied=true;online=0;
	rearrange_pipeline_preferred_cpus_new(1);
	assert(wt[0].pipeline_cpu==4 && visits==1);
	init(1,-1);wt[0].pipeline_cpu=4;sysctl_sched_pipeline_util_thres=1;online=0;
	rearrange_pipeline_preferred_cpus_new(1);
	assert(wt[0].pipeline_cpu==4 && visits==0);
	printf("%u round-robin checks, %u whole assignment pairs, %u re-hints recovered; 8 prime/thermal/lifecycle scenarios\n",
			cases,lifecycle,recovered);
}
'''
parts=[shim,*[body(P,n) for n in ('pipeline_hint_cpu_eligible','pipeline_exchange_cpus_eligible',
                                    'swap_pipeline_with_prime_locked')],
       *[body(Q,n) for n in ('pipeline_manual_rehint','pipeline_manual_cpu_available',
                              'pipeline_manual_next_cpu','pipeline_manual_swap_available')],
       body(C,'walt_wake_cpu_eligible'),body(D,'walt_pipeline_wake_eligible'),
       select(P,'rearrange_pipeline_preferred_cpus','_old'),select(Q,'rearrange_pipeline_preferred_cpus','_new'),
       select(C,'walt_choose_pipeline_cpu','_old'),select(D,'walt_choose_pipeline_cpu','_new'),tests]
with tempfile.TemporaryDirectory() as tmp:
    f=Path(tmp)/'check.c'
    f.write_text('\n'.join(parts)+'\n')
    ex=f.with_suffix('')
    subprocess.run(shlex.split(os.environ.get('CC','cc'))+['-std=gnu11','-O2',
                   '-Werror=implicit-function-declaration','-fsanitize=undefined',
                   '-fno-sanitize-recover=all',f,'-o',ex],check=True)
    subprocess.run([ex],check=True)
