#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check the native zone/node vmstat loops against byte-wide CAS. No device needed."""
import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("before", type=Path, help="Original Linux mm/vmstat.c")
parser.add_argument("after", type=Path, help="Patched Linux mm/vmstat.c")
parser.add_argument("percpu", type=Path, help="Target include/asm-generic/percpu.h")
args = parser.parse_args()


def extract_loop(source, name, tag):
    start = source.index(f"static inline void {name}(")
    end = source.index("\n}", start) + 2
    return source[start:end].replace(name + "(", f"{name}_{tag}(", 1)


fallback = re.search(
    r"(?m)^#define __cpu_fallback_try_cmpxchg\([^\n]+\n(?:[^\n]*\\\n)*^\}\)$",
    args.percpu.read_text(),
)
assert fallback and "*(ovalp) = __val;" in fallback.group(0)
before, after = map(Path.read_text, (args.before, args.after))

harness = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <limits.h>

#define __percpu
#define PAGE_SIZE (1 << PAGE_SHIFT)
#define abs(n) __builtin_labs(n)
#define VM_WARN_ON_ONCE(x) assert(!(x))
typedef int8_t s8;
enum zone_stat_item { ZONE };
enum node_stat_item { NODE_PAGE, NODE_BYTE };
struct per_cpu_zonestat { s8 vm_stat_diff[1], stat_threshold; };
struct per_cpu_nodestat { s8 vm_node_stat_diff[2], stat_threshold; };
struct zone { struct per_cpu_zonestat *per_cpu_zonestats; };
struct pglist_data { struct per_cpu_nodestat *per_cpu_nodestats; };
static struct per_cpu_zonestat pcz;
static struct per_cpu_nodestat pcn;
static struct zone zone = { &pcz };
static struct pglist_data node = { &pcn };

struct state {
    unsigned cpu, operations, attempts, threshold_reads, counter_reads;
    unsigned change_steps, migrate;
    uint32_t seed;
    s8 thresholds[4], counters[4];
    long global, other_writer;
};
static struct state st;
static unsigned long exercises, stable_cpu, migrating, retry_cases, reduced;

static bool vmstat_item_in_bytes(enum node_stat_item item)
{
    return item == NODE_BYTE;
}

/* A migration may occur between local operations, never inside one CAS. */
static void between_local_ops(void)
{
    unsigned step = st.operations++;
    if (st.migrate && step < 13 && ((st.seed >> step) & 1))
        st.cpu = (st.cpu + 1 + ((st.seed >> (step + 13)) & 1)) % 4;
}

static s8 pc_read(s8 *field)
{
    between_local_ops();
    if (field == &pcn.stat_threshold || field == &pcz.stat_threshold) {
        st.threshold_reads++;
        return st.thresholds[st.cpu];
    }
    st.counter_reads++;
    return st.counters[st.cpu];
}

static s8 local_cas(s8 old, long next)
{
    between_local_ops();
    assert(++st.attempts < 32);
    if (st.attempts <= st.change_steps) {
        /* A separate normal update before the atomically performed CAS. */
        int val = (int)((st.seed ^ (st.attempts * 911U)) & 255) - 128;
        if (val == old)
            val = val == 127 ? -128 : val + 1;
        st.other_writer += val - st.counters[st.cpu];
        st.counters[st.cpu] = (s8)val;
    }
    s8 current = st.counters[st.cpu];
    if (current == old) {
        assert(next >= -125 && next <= 125);
        st.counters[st.cpu] = (s8)next;
    }
    return current;
}

#define this_cpu_read(field) pc_read(&(field))
#define this_cpu_cmpxchg(field, old, next) local_cas((old), (next))
#define this_cpu_try_cmpxchg(field, old, next) \
    __cpu_fallback_try_cmpxchg(field, old, next, this_cpu_cmpxchg)

static void zone_page_state_add(long value, struct zone *unused, int item)
{
    st.global += value;
}

static void node_page_state_add(long value, struct pglist_data *unused, int item)
{
    st.global += value;
}
""" + fallback.group(0) + "\n"

for label, source in [("old", before), ("new", after)]:
    for name in ("mod_zone_state", "mod_node_state"):
        harness += extract_loop(source, name, label) + "\n"

harness += r"""
static long total(const struct state *s)
{
    return s->global + s->counters[0] + s->counters[1] +
        s->counters[2] + s->counters[3];
}

static uint32_t prng(uint32_t *v)
{
    *v ^= *v << 13;
    *v ^= *v >> 17;
    *v ^= *v << 5;
    return *v;
}

static void test(struct state start, int kind, int delta, int mode)
{
    long want = total(&start) + delta;
    struct state result[2];

    for (unsigned patched = 0; patched < 2; ++patched) {
        st = start;
        if (kind == 0) {
            if (patched)
                mod_zone_state_new(&zone, ZONE, delta, mode);
            else
                mod_zone_state_old(&zone, ZONE, delta, mode);
        } else {
            int value = kind == 1 ? delta : delta * PAGE_SIZE;
            enum node_stat_item item = kind == 1 ? NODE_PAGE : NODE_BYTE;

            if (patched)
                mod_node_state_new(&node, item, value, mode);
            else
                mod_node_state_old(&node, item, value, mode);
        }

        assert(total(&st) - st.other_writer == want);
        assert(st.threshold_reads == st.attempts);
        assert(st.counter_reads == (patched ? 1 : st.attempts));
        if (patched) {
            retry_cases += st.attempts > 1;
            reduced += st.attempts - 1;
        }
        result[patched] = st;
    }

    /* CPU-local distribution is deterministic without scheduling changes. */
    if (!start.migrate) {
        assert(!memcmp(result[0].counters, result[1].counters, sizeof(st.counters)));
        assert(result[0].global == result[1].global);
        assert(result[0].attempts == result[1].attempts);
        ++stable_cpu;
    } else {
        ++migrating;
    }
    ++exercises;
}

int main(void)
{
    static const int deltas[] = {-511, -255, -128, -64, -17, -1, 0, 1, 9, 127, 256, 511};
    uint32_t seed = 0x74a49d9U;
    for (int kind = 0; kind < 3; ++kind)
        for (int migr = 0; migr <= 1; ++migr)
            for (int mode = -1; mode <= 1; ++mode)
                for (unsigned d = 0; d < sizeof(deltas)/sizeof(deltas[0]); ++d)
                    for (unsigned clashes = 0; clashes <= 4; ++clashes)
                        for (int old = -128; old <= 127; ++old) {
                            struct state s = {.migrate = migr, .change_steps = clashes};
                            s.seed = prng(&seed);
                            s.global = (long)(s.seed % 3000) - 1500;
                            for (int cpu = 0; cpu < 4; ++cpu) {
                                s.thresholds[cpu] = prng(&seed) % 126;
                                s.counters[cpu] = (int)(prng(&seed) & 255)-128;
                            }
                            s.counters[0] = (s8)old;
                            test(s, kind, deltas[d], mode);
                        }

    /* Exhaust the full signed-byte preimage and real 0..125 thresholds. */
    for (int t = 0; t <= 125; ++t)
        for (int old = -128; old <= 127; ++old)
            for (int kind = 0; kind < 3; ++kind)
                for (int n = -1; n <= 1; ++n) {
                    struct state s = {0};
                    s.thresholds[0] = (s8)t;
                    s.counters[0] = (s8)old;
                    test(s, kind, n, n);
                }

    printf("page_size=%d comparisons=%lu fixed_cpu=%lu with_migration=%lu "
           "patched_cases_with_retry=%lu avoided_mock_operand_reads=%lu\n",
           PAGE_SIZE, exercises, stable_cpu, migrating, retry_cases, reduced);
    assert(exercises == 566784 && migrating == 138240 && retry_cases && reduced);
    return 0;
}
"""

with tempfile.TemporaryDirectory(prefix="marble-vmstat-cas-") as temp:
    unit = Path(temp) / "check.c"
    bin_path = Path(temp) / "check"
    unit.write_text(harness, encoding="utf-8")
    for shift in (12, 14, 16):
        subprocess.run(
            [os.environ.get("CC", "cc"), "-std=gnu11", "-O2", "-Wall", "-Wextra",
             "-Werror", "-Wno-unused-parameter", "-fstrict-aliasing",
             "-fsanitize=undefined", "-fno-sanitize-recover=all",
             f"-DPAGE_SHIFT={shift}", str(unit), "-o", str(bin_path)],
            check=True,
        )
        subprocess.run([str(bin_path)], check=True)
