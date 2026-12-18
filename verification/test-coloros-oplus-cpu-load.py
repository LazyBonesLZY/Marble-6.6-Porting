#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Test the real OPlus CPU-load accounting code on a modeled cpustat/hotplug host."""
from pathlib import Path
import re
import subprocess
import sys
import tempfile

root = Path(sys.argv[1])
src = (root / "kernel/sched/oplus_jank_load.c").read_text()
cputime = (root / "kernel/sched/cputime.c").read_text()
stats = (root / "drivers/cpufreq/cpufreq_stats.c").read_text()
assert cputime.count("sample_load:\n\toplus_jank_load_account();") == 2
assert "irqtime_account_process_tick(p, user_tick, ticks);\n\t\tgoto sample_load;" in cputime
assert "irqtime_account_idle_ticks(ticks);\n\t\tgoto sample_load;" in cputime
assert "oplus_jank_load_proc_init(jank)" in stats
assert "cpufreq_policy" not in src and "freq_qos" not in src
assert 'proc_mkdir("jank_info", NULL)' in stats and 'proc_mkdir("cpu_jank_info", root)' in stats
assert 'if (ret)\n\t\t\treturn ret;\n\n\t\ttotal += busy;' in src


def extract(name):
    d = re.search(r"(?m)^[^\n;{}]+?\b" + re.escape(name) + r"\([^;{}]*\)\n\{", src)
    return src[d.start():src.index("\n}", d.end()) + 2] + "\n"


prelude = r"""
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef uint64_t u64;
typedef int raw_spinlock_t;
static unsigned int remove_cpu_state, hotplug_fail, proc_fail, initialized_locks;
#define __init
#define NR 8
#define TICK_NSEC 4000000ULL
#define CPUHP_AP_ONLINE_DYN 41
#define READ_ONCE(x) (x)
#define WRITE_ONCE(x,y) ((x) = (y))
#define min(x,y) ((x) < (y) ? (x) : (y))
#define for_each_possible_cpu(i) for ((i) = 0; (i) < NR; (i)++)
#define per_cpu(x,i) ((x)[i])
#define raw_spin_lock_init(x) do { *(x) = 0; ++initialized_locks; } while (0)
static u64 epoch = 100;
static u64 ktime_get_ns(void) { return epoch; }
struct seq_file { int dummy; };
struct proc_dir_entry { int dummy; };
static int oplus_jank_load_show(struct seq_file *, void *) { return 0; }
static int oplus_jank_load_online(unsigned int cpu) { return 0; }
static int oplus_jank_load_offline(unsigned int cpu) { return 0; }
static int cpuhp_setup_state(int state, const char *name,
                            int (*online)(unsigned int), int (*offline)(unsigned int))
{
    assert(state == CPUHP_AP_ONLINE_DYN && online && offline);
    assert(!strcmp(name, "sched/oplus_jank:online") && initialized_locks == NR);
    return hotplug_fail ? -EINVAL : 55;
}
static void cpuhp_remove_state(int state) { assert(state == 55); ++remove_cpu_state; }
static struct proc_dir_entry *proc_create_single(const char *name, unsigned int mode,
                        struct proc_dir_entry *parent, int (*show)(struct seq_file *, void *))
{
    assert(parent && show && !strcmp(name, "cpu_load") && mode == 0444);
    return proc_fail ? NULL : parent;
}
static u64 div64_u64(u64 x,u64 y) { return x/y; }
enum { CPUTIME_USER, CPUTIME_NICE, CPUTIME_SYSTEM,
       CPUTIME_SOFTIRQ, CPUTIME_IRQ, CPUTIME_IDLE, CPUTIME_IOWAIT,
       CPUTIME_STEAL, CPUTIME_GUEST, CPUTIME_GUEST_NICE, CPUTIME_MAX };
struct kernel_cpustat { u64 cpustat[CPUTIME_MAX]; };
"""
declarations = src[src.index("#define OPLUS_JANK_WINDOW_NS"):
                   src.index("static DEFINE_PER_CPU")]
declarations += """
static struct oplus_jank_load_cpu oplus_jank_load_cpus[NR];
static u64 oplus_jank_load_epoch;
"""

checks = r"""
int main(void)
{
    const u64 W = OPLUS_JANK_WINDOW_NS;
    const u64 start = W * 5, step = OPLUS_JANK_SAMPLE_NS;
    u64 busy, now, raw;
    unsigned int i;
    struct oplus_jank_load_cpu state;
    struct kernel_cpustat stat = { .cpustat = {100,200,20,4,2,999,888,1,100,100} };

    assert(W == 134217728ULL && step * 64 == W);
    assert(oplus_jank_load_busy(&stat) == 327);
    assert(oplus_jank_load_delta(17, 19, 15) == 0);
    assert(oplus_jank_load_delta(17, 19, 39) == 17);

    for (unsigned int scenario = 0; scenario < 5; ++scenario) {
        /* Const-rate histories, including wrap plus exact sub-bin boundaries. */
        memset(&state, 0, sizeof(state));
        state.online = true;
        raw = 0;
        now = start;
        oplus_jank_load_push(&state, now, raw, false);
        for (i = 0; i < 500; ++i) {
            now += step;
            raw += (step * scenario) / 4;
            oplus_jank_load_push(&state, now, raw, true);
            if (i >= 64) {
                for (unsigned int frac = 0; frac < 4; ++frac) {
                    u64 within = step * frac / 4;
                    assert(!oplus_jank_load_window(&state, now + within,
                                                  raw + within * scenario / 4,
                                                  &busy));
                    assert(busy == W * scenario / 4);
                    assert(oplus_jank_load_percent(busy, 1) == scenario * 25);
                }
            }
        }
    }

    /* Long tickless-idle gap does not turn one recent millisecond into a busy window. */
    memset(&state,0,sizeof(state));
    state.online = true;
    oplus_jank_load_push(&state, start, 0, false);
    oplus_jank_load_push(&state, start + W/2, W/2, true);
    oplus_jank_load_push(&state, start + W*3, W/2 + 1000000, true);
    assert(!oplus_jank_load_window(&state, start+W*3, W/2+1000000,&busy));
    assert(busy == 1000000);
    assert(!oplus_jank_load_window(&state, start+W*4, W/2+1000000,&busy) && !busy);

    /* Offline, including recent real work, and rejoin with a fresh raw baseline. */
    memset(&state,0,sizeof(state));
    state.online = true;
    oplus_jank_load_push(&state, start, 1000, false);
    oplus_jank_load_push(&state, start + W/2, 1000 + W/2, true);
    state.online = false;
    assert(!oplus_jank_load_window(&state, start + W, W*100, &busy));
    assert(busy == W/2);
    assert(oplus_jank_load_percent(busy, 2) == 25);
    oplus_jank_load_push(&state, start + 2*W, W*200, false);
    state.online = true;
    assert(!oplus_jank_load_window(&state, start + 2*W, W*200, &busy) && !busy);
    assert(!oplus_jank_load_window(&state, start + 2*W + W/4, W*200 + W/4, &busy));
    assert(busy == W/4 && oplus_jank_load_percent(busy, 2) == 12);

    memset(&state,0,sizeof(state));
    assert(!oplus_jank_load_window(&state, start, 500, &busy) && !busy);
    assert(oplus_jank_load_percent(W + W/4, 4) == 31);
    // Excessively dense history does not invent samples outside the retained range.
    state.online = true;
    for (i = 0; i < OPLUS_JANK_HISTORY + 1; ++i)
        oplus_jank_load_push(&state,start+i*1000,i*1000,true);
    assert(oplus_jank_load_window(&state,start+OPLUS_JANK_HISTORY*1000,
                                  OPLUS_JANK_HISTORY*1000,&busy) == -EAGAIN);

    struct proc_dir_entry parent = {};
    hotplug_fail = 1;
    assert(oplus_jank_load_proc_init(&parent) == -EINVAL);
    assert(!oplus_jank_load_epoch && !remove_cpu_state);
    hotplug_fail = 0; proc_fail = 1; initialized_locks = 0;
    assert(oplus_jank_load_proc_init(&parent) == -ENOMEM);
    assert(!oplus_jank_load_epoch && remove_cpu_state == 1);
    proc_fail = 0; initialized_locks = 0;
    assert(!oplus_jank_load_proc_init(&parent) && oplus_jank_load_epoch == epoch);
    puts("CPU load: 8,720 rolling history checks; wrap, tickless idle, hotplug, units, native accounting, exact proc/permissions and rollback passed");
}
"""
functions = "".join(extract(n) for n in [
    "oplus_jank_load_busy", "oplus_jank_load_delta", "oplus_jank_load_push",
    "oplus_jank_load_cut", "oplus_jank_load_window", "oplus_jank_load_percent",
    "oplus_jank_load_proc_init",
])
with tempfile.TemporaryDirectory(prefix="oplus-cpu-load-") as td:
    p = Path(td) / "host.c"
    p.write_text(prelude + declarations + functions + checks)
    exe = p.with_suffix("")
    subprocess.run(["cc", "-std=gnu11", "-Wall", "-Wextra", "-Werror",
                    "-Wno-unused-parameter", "-fsanitize=undefined",
                    "-fno-sanitize-recover=all", str(p), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
