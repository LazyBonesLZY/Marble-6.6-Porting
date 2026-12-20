#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Run the exact Marble healthinfo CPU proc code with pure input fixtures."""

import os
from pathlib import Path
import subprocess
import sys
import tempfile

PATCH = (Path(__file__).resolve().parent.parent / "patches/kernel" /
         "marble-coloros-oplus-healthinfo-cpu-info.patch")
patch = (Path(sys.argv[1]) if len(sys.argv) == 2 else PATCH).read_text()
marker = "\n+++ b/drivers/cpufreq/oplus_healthinfo_cpu.c\n"
new = patch.split(marker, 1)[1].splitlines()
assert new[0].startswith("@@ -0,0")
assert all(x.startswith("+") for x in new[1:])
body = "\n".join(x[1:] for x in new[1:] if not x.startswith("+#include"))

PRE = r'''
#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint64_t u64;

#define NR 8
#define __init
#define late_initcall(fn)
#define DEFINE_SPINLOCK(name) int name
#define spin_lock_irqsave(p, flags) do { assert(!*(p)); ++*(p); (flags) = 0; } while (0)
#define spin_unlock_irqrestore(p, flags) do { assert(*(p) == 1 && (flags) == 0); --*(p); } while (0)
#define min_t(type, a, b) ((type)(a) < (type)(b) ? (type)(a) : (type)(b))

static u64 div64_u64(u64 dividend, u64 divisor)
{
	assert(divisor != 0);
	return dividend / divisor;
}

enum cpu_usage_stat {
	CPUTIME_USER,
	CPUTIME_NICE,
	CPUTIME_SYSTEM,
	CPUTIME_SOFTIRQ,
	CPUTIME_IRQ,
	CPUTIME_IDLE,
	CPUTIME_IOWAIT,
	CPUTIME_STEAL,
	NR_STATS,
};

struct kernel_cpustat {
	u64 cpustat[NR_STATS];
};

static struct kernel_cpustat mock_kcs[NR];
#define kcpustat_cpu(cpu) (mock_kcs[(cpu)])

struct seq_file { char text[NR * 16]; unsigned int pos; };
struct proc_dir_entry { const char *name; unsigned int mode; };
static struct proc_dir_entry dir, info_file, load_file;
static int (*file_show)(struct seq_file *, void *);
static int (*load_show)(struct seq_file *, void *);
static bool fail_dir, fail_file, fail_load_file, foreign_directory;
static unsigned int removes;

static struct proc_dir_entry *proc_mkdir(const char *name, struct proc_dir_entry *parent)
{
	assert(!parent && !strcmp(name, "oplus_healthinfo"));
	if (fail_dir || foreign_directory)
		return NULL;
	assert(!dir.name);
	dir.name = name;
	return &dir;
}

static struct proc_dir_entry *proc_create_single(const char *name, unsigned int mode,
	struct proc_dir_entry *parent, int (*show)(struct seq_file *, void *))
{
	assert(parent == &dir && parent->name && mode == 0444 && show);
	if (!strcmp(name, "cpu_info")) {
		assert(!info_file.name && !file_show);
		if (fail_file)
			return NULL;
		info_file.name = name;
		info_file.mode = mode;
		file_show = show;
		return &info_file;
	}
	assert(!strcmp(name, "cpu_loading") && info_file.name && !load_file.name && !load_show);
	if (fail_load_file)
		return NULL;
	load_file.name = name;
	load_file.mode = mode;
	load_show = show;
	return &load_file;
}

static void proc_remove(struct proc_dir_entry *parent)
{
	assert(!foreign_directory && parent == &dir && dir.name);
	dir = (struct proc_dir_entry){ 0 };
	info_file = (struct proc_dir_entry){ 0 };
	load_file = (struct proc_dir_entry){ 0 };
	file_show = NULL;
	load_show = NULL;
	++removes;
}

static unsigned int mask, online_mask;
static unsigned long caps[NR];
static unsigned int policy_max[NR];
static unsigned int getter_cpu[NR], getter_size;
static unsigned int next_cpu_in(unsigned int m, unsigned int i)
{
	while (i < NR && !(m & (1U << i)))
		i++;
	return i;
}

#define for_each_possible_cpu(cpu) for ((cpu) = next_cpu_in(mask, 0); \
			 (cpu) < NR; (cpu) = next_cpu_in(mask, (cpu) + 1))
#define for_each_online_cpu(cpu) for ((cpu) = next_cpu_in(online_mask, 0); \
			 (cpu) < NR; (cpu) = next_cpu_in(online_mask, (cpu) + 1))

static unsigned long arch_scale_cpu_capacity(unsigned int cpu)
{
	assert(cpu < NR && (mask & (1U << cpu)));
	return caps[cpu];
}

static unsigned int cpufreq_quick_get_max(unsigned int cpu)
{
	assert(cpu < NR && (mask & (1U << cpu)) && getter_size < NR);
	getter_cpu[getter_size++] = cpu;
	return policy_max[cpu];
}

static void seq_printf(struct seq_file *s, const char *fmt, ...)
{
	va_list args;
	va_start(args, fmt);
	int n = vsnprintf(s->text + s->pos, sizeof(s->text) - s->pos, fmt, args);
	va_end(args);
	assert(n > 0 && (unsigned int)n < sizeof(s->text) - s->pos);
	s->pos += n;
}
'''

TEST = r'''
static unsigned int trials;

static void check_format(const char *ref)
{
	struct seq_file s = { 0 };
	getter_size = 0;
	assert(file_show(&s, NULL) == 0);
	assert(!strcmp(s.text, ref) && strchr(s.text, '\n') == NULL);
	++trials;
}

static void check_loading(int expected_load)
{
	struct seq_file s = { 0 };
	char ref[128];
	snprintf(ref, sizeof(ref),
		 "cur_cpuloading: %d\ncur_cpu_ctrl: true\ncur_cpu_logon: false\ncur_cpu_trig: false\n",
		 expected_load);
	assert(load_show(&s, NULL) == 0);
	assert(!strcmp(s.text, ref));
}

static void check_model(void)
{
	unsigned int pos = 0, used = 0, order[NR];
	unsigned long preceding = 0;
	char ref[NR * 16] = { 0 };
	for (unsigned int i = 0; i < NR; ++i) {
		if (!(mask & (1U << i)) || preceding == caps[i])
			continue;
		preceding = caps[i];
		order[used++] = i;
		int n = snprintf(ref + pos, sizeof(ref) - pos, "%u ", policy_max[i]);
		assert(n > 0 && (unsigned int)n < sizeof(ref) - pos);
		pos += n;
	}
	check_format(ref);
	assert(getter_size == used && !memcmp(getter_cpu, order, used * sizeof(*order)));
}

int main(void)
{
	fail_dir = true;
	assert(oplus_healthinfo_cpu_init() == -ENOMEM && !dir.name && !removes);
	fail_dir = false;
	foreign_directory = true;
	assert(oplus_healthinfo_cpu_init() == -ENOMEM && !dir.name && !removes);
	foreign_directory = false;
	fail_file = true;
	assert(oplus_healthinfo_cpu_init() == -ENOMEM && !dir.name && removes == 1);
	fail_file = false;
	fail_load_file = true;
	assert(oplus_healthinfo_cpu_init() == -ENOMEM && !dir.name && !file_show && removes == 2);
	fail_load_file = false;
	assert(oplus_healthinfo_cpu_init() == 0 && dir.name &&
	       info_file.mode == 0444 && load_file.mode == 0444 &&
	       file_show && load_show);

	online_mask = 0x03;
	mock_kcs[0].cpustat[CPUTIME_USER] = 100;
	mock_kcs[0].cpustat[CPUTIME_IDLE] = 100;
	mock_kcs[1].cpustat[CPUTIME_SYSTEM] = 100;
	mock_kcs[1].cpustat[CPUTIME_IDLE] = 100;
	check_loading(0);
	mock_kcs[0].cpustat[CPUTIME_USER] += 75;
	mock_kcs[0].cpustat[CPUTIME_IDLE] += 25;
	mock_kcs[1].cpustat[CPUTIME_SYSTEM] += 25;
	mock_kcs[1].cpustat[CPUTIME_IDLE] += 75;
	check_loading(50);
	mock_kcs[0].cpustat[CPUTIME_IDLE] += 50;
	mock_kcs[1].cpustat[CPUTIME_IOWAIT] += 50;
	check_loading(0);

	mask = 0xff;
	const unsigned long example_caps[NR] = { 384, 384, 384, 384, 800, 800, 800, 1024 };
	memcpy(caps, example_caps, sizeof(caps));
	for (unsigned int cpu = 0; cpu < NR; cpu++)
		policy_max[cpu] = 1234;
	policy_max[0] = 1808000;
	policy_max[4] = 2419200;
	policy_max[7] = 2918400;
	check_format("1808000 2419200 2918400 ");
	assert(getter_size == 3 && getter_cpu[0] == 0 && getter_cpu[1] == 4 && getter_cpu[2] == 7);
	policy_max[4] = 0;
	check_format("1808000 0 2918400 ");
	assert(getter_size == 3 && getter_cpu[1] == 4);
	policy_max[4] = 1728000;
	check_format("1808000 1728000 2918400 ");
	mask = 0xc4;
	caps[2] = caps[7] = 384;
	policy_max[2] = 200;
	policy_max[6] = 333;
	policy_max[7] = UINT_MAX;
	check_format("200 333 4294967295 ");
	mask = 0;
	check_format("");
	mask = 0xff;
	memset(caps, 0, sizeof(caps));
	check_format("");

	for (unsigned int shape = 0; shape < 256; ++shape) {
		for (unsigned int cpu = 0; cpu < NR; cpu++) {
			caps[cpu] = ((shape >> (cpu / 2)) & 3U) * 113UL;
			policy_max[cpu] = !(shape & (1U << cpu)) ? 0 : UINT_MAX - shape - cpu;
		}
		for (mask = 0; mask < 256; ++mask)
			check_model();
	}

	assert(trials == 65542);
	printf("%u exact-format CPU policy checks + cpu_loading delta/rollback checks passed\n", trials);
}
'''

with tempfile.TemporaryDirectory(prefix="marble-healthcpu-fixture-") as scratch:
    source = Path(scratch) / "fixture.c"
    executable = Path(scratch) / "fixture"
    source.write_text(PRE + "\n" + body + "\n" + TEST)
    subprocess.run([os.environ.get("CC", "cc"), "-std=gnu11", "-O1", "-Wall",
                    "-Wextra", "-Werror", "-Wno-unused-parameter",
                    "-fsanitize=undefined", "-fno-sanitize-recover=all",
                    str(source), "-o", str(executable)], check=True)
    subprocess.run([str(executable)], check=True)
