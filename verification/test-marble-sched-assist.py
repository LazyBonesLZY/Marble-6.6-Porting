#!/usr/bin/env python3
"""Static ABI and safety checks for Marble's WALT-backed OPlus control plane."""
from pathlib import Path
import argparse
p=argparse.ArgumentParser();p.add_argument('source',type=Path);a=p.parse_args(); root=a.source
h=(root/'include/linux/marble_sa.h').read_text(); c=(root/'kernel/sched/walt/oplus_bsp_sched_assist.c').read_text(); w=(root/'kernel/sched/walt/walt_cfs.c').read_text()
for x in ('oplus_scheduler','sched_assist_enabled','ux_task','ux_task_app','im_flag','im_flag_app','pipeline_pids_cpus'):
    assert x in c,x
for x in ('oplus_frame_boost','oplus_game','oplus_hmbird','oplus_cfb','marble_walt_sa_refresh'):
    assert x in c or x in w,x
for x in ('cpumask_test_cpu(cpu, p->cpus_ptr)','cpu_online(cpu)','cpu_partial_halted(cpu)','available_idle_cpu(cpu)','task_fits_max(p, cpu)','walt_should_reject_fbt_cpu'):
    assert x in (root/'kernel/sched/walt/marble_sa_walt.h').read_text(),x
for x in ('CAP_SYS_NICE','PF_KTHREAD','PF_EXITING','same_thread_group','GLOBAL_ROOT_UID'):
    assert x in c or x in h,x
assert 'SCHED_CLASS_EXT' not in c
assert 'kprobe' not in c
print('PASS: sched_assist ABI, frame/game/HMBird/CFBT controls, permissions, and WALT candidate gates')
