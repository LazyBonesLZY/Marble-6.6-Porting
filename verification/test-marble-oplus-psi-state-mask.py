#!/usr/bin/env python3
"""Compare the real Marble PSI code before/after; mocks do not run a kernel."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile


def span(src, name):
    end = src.index('\n}', src.index(name)) + 2
    return src[src.rindex('\n', 0, src.index(name)) + 1:end]


MOCKS = r'''
struct psi_group_cpu {
	unsigned int seq;
	unsigned int tasks[NR_PSI_TASK_COUNTS];
	u32 state_mask, times[NR_PSI_STATES];
	u64 state_start;
};
struct delayed_work { bool pending; unsigned int kicks; };
struct psi_group {
	struct psi_group_cpu *pcpu;
	bool enabled;
	u32 rtpoll_states;
	unsigned int polls;
	struct delayed_work avgs_work;
};
struct task_struct { bool in_memstall; };
static struct task_struct running;
static u64 fixture_clock;
static unsigned int psi_bug, diagnostic;
#define cpu_rq(cpu) (cpu)
#define lockdep_assert_rq_held(rq) assert((rq) == 0)
#define per_cpu_ptr(ptr, cpu) (assert((cpu) == 0), (ptr))
#define cpu_curr(cpu) (assert((cpu) == 0), &running)
#define cpu_clock(cpu) (assert((cpu) == 0), fixture_clock)
#define KERN_ERR ""
#define printk_deferred(...) (++diagnostic)
#define PSI_FREQ 2
static void write_seqcount_begin(unsigned int *seq)
{
	assert(!(*seq % 2));
	++*seq;
}
static void write_seqcount_end(unsigned int *seq)
{
	assert(*seq % 2);
	++*seq;
}
static void psi_schedule_rtpoll_work(struct psi_group *group, int delay,
				    bool force)
{
	assert(delay == 1 && !force && !(group->pcpu->seq % 2));
	++group->polls;
}
static bool delayed_work_pending(struct delayed_work *work)
{
	return work->pending;
}
static void schedule_delayed_work(struct delayed_work *work, int delay)
{
	assert(delay == PSI_FREQ && !work->pending);
	work->pending = true;
	++work->kicks;
}
'''


CASES = r'''
static u32 old_mask(unsigned int *counts, u32 oncpu)
{
	enum psi_states s;
	u32 state_mask = oncpu;
	for (s = 0; s < NR_PSI_STATES; ++s)
		if (test_state(counts, s, state_mask & PSI_ONCPU))
			state_mask |= BIT(s);
	return state_mask;
}

struct fixture {
	unsigned int from[NR_PSI_TASK_COUNTS];
	unsigned int clear, set;
};
static const struct fixture known[] = {
	{{0, 0, 0, 0}, 0, 0},
	{{1, 0, 0, 0}, 0, TSK_ONCPU | TSK_RUNNING},
	{{1, 0, 2, 0}, TSK_IOWAIT, TSK_RUNNING},
	{{0, 0, 1, 0}, TSK_ONCPU | TSK_RUNNING, TSK_IOWAIT},
	{{0, 0, 0, 0}, 0, TSK_RUNNING},
	{{0, 0, 3, 0}, TSK_ONCPU, 0},
	{{0, 0, 1, 0}, 0, TSK_MEMSTALL | TSK_MEMSTALL_RUNNING},
	{{0, 1, 1, 1}, TSK_MEMSTALL | TSK_MEMSTALL_RUNNING, 0},
	{{0, 3, 4, 3}, TSK_RUNNING | TSK_MEMSTALL_RUNNING, 0},
	{{0, 1, 3, 1}, 0, TSK_ONCPU},
	{{2, 1, 1, 1}, TSK_ONCPU, TSK_MEMSTALL},
	{{2, 1, 1, 0}, TSK_RUNNING | TSK_ONCPU, 0},
};

static void compare(const struct fixture *p, unsigned int flags)
{
	struct psi_group_cpu old = { .seq = 72, .state_start = 11 };
	struct psi_group a = {
		.pcpu = &old,
		.enabled = !!(flags & BIT(0)),
		.rtpoll_states = (flags & BIT(1)) ? BIT(PSI_MEM_FULL) :
				 BIT(PSI_IO_SOME) | BIT(PSI_CPU_SOME),
		.avgs_work = { .pending = !!(flags & BIT(2)) },
	};
	memcpy(old.tasks, p->from, sizeof(old.tasks));
	old.state_mask = old_mask(old.tasks, (flags & BIT(3)) ? PSI_ONCPU : 0);
	/* Also retain the previous disabled/reenabled restart case. */
	if (flags & BIT(4))
		old.state_mask &= PSI_ONCPU;
	for (size_t i = 0; i < NR_PSI_STATES; ++i)
		old.times[i] = (unsigned int)i * (UINT_MAX / NR_PSI_STATES);
	struct psi_group_cpu new = old;
	struct psi_group b = a;
	b.pcpu = &new;
	running.in_memstall = !!(flags & BIT(5));
	bool wake_clock = !!(flags & BIT(6));
	fixture_clock = (flags & BIT(7)) ? (UINT64_C(1) << 32) + 249 : 94;
	old_group_change(&a, 0, p->clear, p->set, wake_clock);
	new_group_change(&b, 0, p->clear, p->set, wake_clock);
	assert(!psi_bug && !diagnostic);
	assert(old.seq == 74 && old.seq == new.seq);
	assert(!memcmp(old.tasks, new.tasks, sizeof(old.tasks)));
	assert(!memcmp(old.times, new.times, sizeof(old.times)));
	assert(old.state_mask == new.state_mask && old.state_start == new.state_start);
	assert(a.polls == b.polls && a.avgs_work.pending == b.avgs_work.pending &&
	       a.avgs_work.kicks == b.avgs_work.kicks);
}

int main(void)
{
	const unsigned int samples[] = {
		0, 1, 2, 3, 4, 5, 7, 63, 1024, INT_MAX,
		(unsigned int)INT_MAX + 1, UINT_MAX,
	};
	unsigned int n = sizeof(samples) / sizeof(samples[0]), mask_cases = 0;
	for (unsigned int i = 0; i < n; ++i)
	for (unsigned int j = 0; j < n; ++j)
	for (unsigned int l = 0; l < n; ++l)
	for (unsigned int r = 0; r < n; ++r)
	for (unsigned int on = 0; on < 2; ++on) {
		unsigned int counts[NR_PSI_TASK_COUNTS] = {
			samples[i], samples[j], samples[l], samples[r],
		};
		u32 oncpu = on ? PSI_ONCPU : 0;
		u32 got = test_states(counts, oncpu);
		assert(old_mask(counts, oncpu) == got);
		assert(!(got & PSI_STATE_RESCHEDULE));
#ifdef CONFIG_IRQ_TIME_ACCOUNTING
		assert(!(got & BIT(PSI_IRQ_FULL)));
#endif
		++mask_cases;
	}
	unsigned int transition_cases = 0;
	for (size_t i = 0; i < sizeof(known) / sizeof(known[0]); ++i)
	for (unsigned int flags = 0; flags < 256; ++flags) {
		compare(&known[i], flags);
		++transition_cases;
	}
	printf("exact PSI C: %u matching state masks and %u matching transitions\n",
	       mask_cases, transition_cases);
	return 0;
}
'''


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('before_psi', type=Path)
    p.add_argument('after_psi', type=Path)
    p.add_argument('kernel_psi_types', type=Path)
    a = p.parse_args()
    old, new, header = (x.read_text() for x in (a.before_psi, a.after_psi, a.kernel_psi_types))
    definitions = header[header.index('enum psi_task_count {'):header.index('enum psi_aggregators {')]
    for function in ('record_times(', 'get_recent_times(', 'psi_task_change(', 'psi_task_switch('):
        assert span(old, function) == span(new, function), function
    assert [x.strip() for x in old.splitlines() if 'trace_android_' in x] == [
        x.strip() for x in new.splitlines() if 'trace_android_' in x]
    with tempfile.TemporaryDirectory(prefix='marble-psi-native-') as folder:
        tmp = Path(folder)
        source = tmp/'psi.c'
        source.write_text('''
#include <assert.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef uint32_t u32;
typedef uint64_t u64;
#define unlikely(x) __builtin_expect(!!(x),0)
#define BIT(x) (1UL << (x))
'''+'\n'.join([
            definitions, MOCKS, span(old, 'record_times('), span(old, 'test_state('),
            span(new, 'test_states('),
            span(old, 'psi_group_change(').replace('psi_group_change(', 'old_group_change(', 1),
            span(new, 'psi_group_change(').replace('psi_group_change(', 'new_group_change(', 1),
            CASES,
        ]))
        for irq in (False, True):
            binary = tmp/('irq' if irq else 'noirq')
            command = [
                os.environ.get('CC', 'cc'), '-O2', '-std=gnu11', '-Wall', '-Wextra', '-Werror',
                '-fsanitize=undefined', '-fno-sanitize-recover=all',
                str(source), '-o', str(binary),
            ]
            if irq:
                command.insert(1, '-DCONFIG_IRQ_TIME_ACCOUNTING=1')
            subprocess.run(command, check=True)
            data = subprocess.check_output([str(binary)], text=True).strip()
            print(('IRQ accounting on: ' if irq else 'IRQ accounting off: ') + data)


if __name__ == '__main__':
    main()
