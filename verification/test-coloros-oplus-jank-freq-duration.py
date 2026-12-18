#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Exercise the production OPlus residency recorder and reader on modeled CPUFreq."""
from pathlib import Path
import re
import subprocess
import sys
import tempfile

d = Path(sys.argv[1]).resolve() / "drivers/cpufreq"
stats_source = (d / "cpufreq_stats.c").read_text()
core = (d / "cpufreq.c").read_text()
assert core.count("oplus_jank_freq_policy_online(policy, true);") == 1
assert core.count("oplus_jank_freq_policy_online(policy, false);") == 2
assert "oplus_jank_freq_transition(stats, new_index);" in stats_source
assert 'proc_create_single("long_freq_duration", 0444, jank,' in stats_source


def extract(name):
    start = re.search(r"(?m)^[^\n;{}]+?\b" + re.escape(name) + r"\([^;{}]*\)\n\{",
                      stats_source)
    if not start:
        raise ValueError(name)
    return stats_source[start.start():stats_source.index("\n}", start.end()) + 2] + "\n"


preamble = r"""
#include <assert.h>
#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef unsigned long long u64;
#define NSEC_PER_USEC 1000L
#define GFP_KERNEL 0
#define __init
#define max(a,b) ((a) > (b) ? (a) : (b))
#define READ_ONCE(x) (x)
#define WRITE_ONCE(x, value) ((x) = (value))
#define raw_spin_lock_irqsave(lock, flags) do { assert(!*(lock)); *(lock) = 1; (flags) = 0; } while (0)
#define raw_spin_unlock_irqrestore(lock, flags) do { assert(*(lock) && (flags) == 0); *(lock) = 0; } while (0)
static unsigned long long clock_ns;
static u64 ktime_get_ns(void) { return clock_ns; }
static u64 div_u64(u64 ns, unsigned int base) { return ns / base; }
struct cpufreq_stats {
    unsigned int state_num;
    unsigned int *freq_table;
    struct {
        int lock;
        u64 *max_ns;
        u64 start_ns;
        int index;
        bool active;
    } oplus;
};
typedef unsigned int mask_t;
struct cpufreq_policy {
    int rwsem;
    unsigned int cur;
    mask_t cpus, related_cpus;
    struct cpufreq_stats *stats;
};
struct seq_file { char s[4096]; size_t len; };
static int freq_table_get_index(struct cpufreq_stats *s, unsigned int f)
{
    unsigned int i;
    for (i = 0; i < s->state_num; ++i)
        if (s->freq_table[i] == f) return i;
    return -1;
}
static unsigned int active_mask;
static unsigned int lock_cpus;
#define for_each_online_cpu(c) for ((c) = 0; (c) < 8; ++(c)) if (active_mask & (1U << (c)))
static void cpus_read_lock(void) { assert(!lock_cpus); ++lock_cpus; }
static void cpus_read_unlock(void) { assert(lock_cpus); --lock_cpus; }
static unsigned int cpumask_first(mask_t m) { assert(m); return __builtin_ctz(m); }
static struct cpufreq_policy *policies[8];
static unsigned int policy_refs;
static struct cpufreq_policy *cpufreq_cpu_get(unsigned int cpu)
{
    assert(lock_cpus && (active_mask & (1U << cpu)));
    if (policies[cpu]) ++policy_refs;
    return policies[cpu];
}
static void cpufreq_cpu_put(struct cpufreq_policy *policy)
{
    assert(policy_refs && !policy->rwsem);
    --policy_refs;
}
static void down_read(int *r) { assert(!*r); ++*r; }
static void up_read(int *r) { assert(*r); --*r; }
static bool fail_alloc;
static void *kmalloc_array(size_t n, size_t size, int flags)
{
    return fail_alloc ? NULL : calloc(n, size);
}
#define kfree free
static void seq_printf(struct seq_file *m, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int len = vsnprintf(m->s + m->len, sizeof(m->s) - m->len, fmt, ap);
    va_end(ap);
    assert(len >= 0 && (size_t)len < sizeof(m->s) - m->len);
    m->len += len;
}
static void seq_putc(struct seq_file *m, char c) { seq_printf(m, "%c", c); }
struct proc_dir_entry { int level; };
static struct proc_dir_entry entries[3];
static int fail_stage, proc_removed;
static struct proc_dir_entry *proc_mkdir(const char *name, struct proc_dir_entry *p)
{
    if (!p) {
        assert(!strcmp(name,"jank_info"));
        return fail_stage == 1 ? NULL : &entries[0];
    }
    assert(p == &entries[0] && !strcmp(name,"cpu_jank_info"));
    return fail_stage == 2 ? NULL : &entries[1];
}
static struct proc_dir_entry *proc_create_single(const char *name, int mode,
                   struct proc_dir_entry *p, int (*show)(struct seq_file *, void *))
{
    assert(p == &entries[1] && !strcmp(name,"long_freq_duration") && mode == 0444);
    assert(show);
    return fail_stage == 3 ? NULL : &entries[2];
}
static void proc_remove(struct proc_dir_entry *p) { assert(p == &entries[0]); ++proc_removed; }
static int load_init_status, load_init_calls, warn_calls;
static int oplus_jank_load_proc_init(struct proc_dir_entry *jank)
{
    assert(jank == &entries[1]);
    ++load_init_calls;
    return load_init_status;
}
#define pr_warn(...) (++warn_calls)
"""

tests = r"""
int main(void)
{
    unsigned int f1[] = {300000, 787200, 1100000}, f2[] = {844800, 2419200};
    u64 max1[3] = {}, max2[2] = {};
    struct cpufreq_stats s1 = { .state_num = 3, .freq_table = f1, .oplus.max_ns = max1 };
    struct cpufreq_stats s2 = { .state_num = 2, .freq_table = f2, .oplus.max_ns = max2 };
    struct cpufreq_policy p1 = {.cur = 300000, .cpus = 0x6, .related_cpus = 0x7, .stats = &s1};
    struct cpufreq_policy p2 = {.cur = 844800, .cpus = 0x90, .related_cpus = 0xf0, .stats = &s2};

    clock_ns = 1000000;
    oplus_jank_freq_policy_online(&p1, true);
    assert(s1.oplus.index == 0 && s1.oplus.start_ns == clock_ns);
    clock_ns = 6000000;
    oplus_jank_freq_transition(&s1, 0);
    assert(s1.oplus.start_ns == 1000000 && max1[0] == 0);
    clock_ns = 7300000;
    oplus_jank_freq_transition(&s1, 1);
    assert(max1[0] == 6300000 && max1[1] == 0);
    clock_ns = 8000000;
    oplus_jank_freq_transition(&s1, -1);
    assert(max1[1] == 700000);
    clock_ns = 9000000;
    oplus_jank_freq_transition(&s1, 2);
    assert(max1[0] == 6300000 && max1[1] == 700000 && max1[2] == 0);
    clock_ns = 26000000;
    oplus_jank_freq_policy_online(&p1, false);
    oplus_jank_freq_transition(&s1, 1);
    assert(!s1.oplus.active && max1[2] == 0);
    clock_ns = 1000000000;
    p1.cur = 300000;
    oplus_jank_freq_policy_online(&p1, true);
    clock_ns += 1000000;
    oplus_jank_freq_transition(&s1, 1);
    assert(max1[0] == 6300000 && max1[2] == 0);
    clock_ns += 900000;
    oplus_jank_freq_transition(&s1, 0);
    assert(max1[1] == 900000);
    clock_ns += 20000000;
    oplus_jank_freq_transition(&s1, 2);
    assert(max1[0] == 20000000 && max1[2] == 0);
    assert(oplus_jank_freq_duration(1023999) == 0);
    assert(oplus_jank_freq_duration(1024000) == 1);
    assert(oplus_jank_freq_duration(1024000ULL * 1000000) == 1000000);

    for (fail_stage = 0; fail_stage < 4; fail_stage++) {
        proc_removed = 0;
        assert(oplus_jank_freq_init() == (fail_stage ? -ENOMEM : 0));
        assert(proc_removed == (fail_stage > 1));
    }
    assert(load_init_calls == 1 && !warn_calls);
    load_init_status = -ENOMEM;
    fail_stage = proc_removed = 0;
    assert(!oplus_jank_freq_init() && !proc_removed && warn_calls == 1 && load_init_calls == 2);
    policies[1] = policies[2] = &p1;
    policies[4] = policies[7] = &p2;
    active_mask = 0x96;
    struct seq_file m = {};
    assert(oplus_long_freq_show(&m, NULL) == 0);
    assert(!strcmp(m.s,
        "cpu(0),     opp,   duration\n"
        "     0,  300000,         19\n"
        "     1,  787200,          0\n"
        "     2, 1100000,          0\n\n"
        "cpu(4),     opp,   duration\n"
        "     0,  844800,          0\n"
        "     1, 2419200,          0\n\n"));
    assert(!lock_cpus && !policy_refs && max1[0] == 20000000);
    fail_alloc = true;
    assert(oplus_long_freq_show(&m, NULL) == -ENOMEM);
    assert(!lock_cpus && !policy_refs);
    fail_alloc = false;
    active_mask = 0;
    assert(oplus_long_freq_show(&m, NULL) == -ENODATA);
    assert(!lock_cpus && !policy_refs);
    puts("completed-vs-cumulative dwell, offline/rejoin, unknown rates, exact units/format, policy dedup and proc unwind passed");
}
"""

functions = "".join(extract(n) for n in [
    "oplus_jank_freq_record", "oplus_jank_freq_transition", "oplus_jank_freq_policy_online",
    "oplus_jank_freq_duration", "oplus_long_freq_show", "oplus_jank_freq_init"
])
with tempfile.TemporaryDirectory(prefix="coloros-jank-freq-") as td:
    p = Path(td) / "try.c"
    p.write_text(preamble + functions + tests)
    exe = p.with_suffix("")
    subprocess.run(["cc", "-std=gnu11", "-Wall", "-Wextra", "-Werror",
                    "-Wno-unused-parameter", "-fsanitize=undefined",
                    "-fno-sanitize-recover=all", str(p), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
