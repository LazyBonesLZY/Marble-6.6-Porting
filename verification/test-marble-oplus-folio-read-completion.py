#!/usr/bin/env python3
"""Exercise the actual 6.6 and candidate completion functions without a kernel."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile


STUBS = r'''
#include <assert.h>
#include <limits.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <stdio.h>
#include <threads.h>
#define likely(x) __builtin_expect(!!(x), 1)
#define IS_ENABLED(x) (x)
#define BIT(x) (1UL << (x))
#define VM_BUG_ON_FOLIO(x, folio) assert(!(x) && (folio))
typedef _Atomic long atomic_long_t;
enum { PG_locked = 0, PG_uptodate = 3, PG_waiters = 7 };
#define INTERVENING BIT(24)
#define INITIAL_DATA 13
struct folio { atomic_long_t flags; unsigned int payload; };
static unsigned int cmpxchg_ops, legacy_mark, legacy_unlock, wakes;
static bool inject_intervening;
static unsigned long *folio_flags(struct folio *f, unsigned int page)
{
	assert(page == 0);
	return (unsigned long *)&f->flags;
}
static long atomic_long_read(atomic_long_t *v)
{
	return atomic_load_explicit(v, memory_order_acquire);
}
static bool atomic_long_try_cmpxchg_release(atomic_long_t *flags, long *old, long done)
{
	++cmpxchg_ops;
	if (inject_intervening)
		atomic_fetch_or_explicit(flags, INTERVENING, memory_order_relaxed);
	return atomic_compare_exchange_strong_explicit(flags, old, done, memory_order_release,
						       memory_order_relaxed);
}
static void folio_mark_uptodate(struct folio *f)
{
	++legacy_mark;
	atomic_thread_fence(memory_order_release);
	atomic_fetch_or_explicit(&f->flags, BIT(PG_uptodate), memory_order_relaxed);
}
static void folio_wake_bit(struct folio *f, int bit)
{
	assert(bit == PG_locked);
	assert(!(atomic_long_read(&f->flags) & BIT(PG_locked)));
	++wakes;
}
static void folio_unlock(struct folio *f)
{
	++legacy_unlock;
	long flags = atomic_fetch_and_explicit(&f->flags, ~BIT(PG_locked), memory_order_release);
	assert(flags & BIT(PG_locked));
	if (flags & BIT(PG_waiters))
		folio_wake_bit(f, PG_locked);
}
'''

CASES = r'''
static void reset(void)
{
	cmpxchg_ops = legacy_mark = legacy_unlock = wakes = 0;
	inject_intervening = false;
}

static void compare(unsigned long common, bool success, bool inject)
{
	struct folio a = { .flags = common };
	struct folio b = { .flags = common };
	reset();
	if (success && CONFIG_ARM64 && inject)
		atomic_fetch_or_explicit(&a.flags, INTERVENING, memory_order_relaxed);
	before_folio_end_read(&a, success);
	unsigned int expected_wakes = wakes;
	assert(legacy_mark == success && legacy_unlock == 1 && !cmpxchg_ops);
	reset();
	inject_intervening = inject;
	after_folio_end_read(&b, success);
	assert(atomic_long_read(&a.flags) == atomic_long_read(&b.flags));
	assert(wakes == expected_wakes);
	assert(cmpxchg_ops == (success && CONFIG_ARM64));
	bool fast = success && CONFIG_ARM64 && !inject;
	assert(legacy_mark == (success && !fast));
	assert(legacy_unlock == !fast);
}

struct stream {
	struct folio folio;
	void (*complete)(struct folio *, bool);
	atomic_uint ack;
};

static int reader(void *arg)
{
	struct stream *s = arg;
	for (unsigned int n = 1; n <= 2048; ++n) {
		long flags;
		do {
			flags = atomic_load_explicit(&s->folio.flags, memory_order_acquire);
			if (!(flags & BIT(PG_uptodate)) || (flags & BIT(PG_locked)))
				thrd_yield();
		} while (!(flags & BIT(PG_uptodate)) || (flags & BIT(PG_locked)));
		assert(s->folio.payload == INITIAL_DATA + n);
		atomic_store_explicit(&s->ack, n, memory_order_release);
		while (atomic_load_explicit(&s->folio.flags, memory_order_acquire)
		       & BIT(PG_uptodate))
			thrd_yield();
		atomic_store_explicit(&s->ack, n + (1 << 16), memory_order_release);
	}
	return 0;
}

static void publication(void (*fn)(struct folio *, bool))
{
	reset();
	struct stream s = { .complete = fn };
	thrd_t thread;
	assert(thrd_create(&thread, reader, &s) == thrd_success);
	for (unsigned int n = 1; n <= 2048; ++n) {
		atomic_store_explicit(&s.folio.flags, BIT(PG_locked), memory_order_relaxed);
		s.folio.payload = INITIAL_DATA + n;
		s.complete(&s.folio, true);
		while (atomic_load_explicit(&s.ack, memory_order_acquire) != n)
			thrd_yield();
		atomic_store_explicit(&s.folio.flags, 0, memory_order_release);
		while (atomic_load_explicit(&s.ack, memory_order_acquire) != n + (1 << 16))
			thrd_yield();
	}
	int result = -1;
	assert(thrd_join(thread, &result) == thrd_success && result == 0);
}

int main(void)
{
	unsigned int n = 0;
	for (unsigned long flags = 0; flags < 512; ++flags)
		for (unsigned int i = 0; i < 2; ++i)
			for (unsigned int j = 0; j < 2; ++j) {
				compare(flags | BIT(PG_locked) | (i ? LONG_MIN : 0), i, j);
				++n;
			}
	publication(before_folio_end_read);
	publication(after_folio_end_read);
	printf("ARM64=%d: %u state/operation comparisons; 4096 userspace publication handshakes\n",
	       CONFIG_ARM64, n);
	return 0;
}
'''


def extract(text):
    start = text.index('void folio_end_read(struct folio *folio, bool success)')
    return text[start:text.index('\n}', start)+2]


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('before_filemap', type=Path)
    p.add_argument('after_filemap', type=Path)
    a = p.parse_args()
    previous, current = a.before_filemap.read_text(), a.after_filemap.read_text()
    old, new = extract(previous), extract(current)
    assert previous.replace(old, '', 1) == current.replace(new, '', 1)
    assert old != new
    with tempfile.TemporaryDirectory(prefix='marble-folio-read-done-') as work:
        root = Path(work)
        source = root/'host.c'
        source.write_text('\n'.join((
            STUBS,
            old.replace('void folio_end_read(', 'static void before_folio_end_read(', 1),
            new.replace('void folio_end_read(', 'static void after_folio_end_read(', 1),
            CASES,
        )))
        for is_arm in (0, 1):
            binary = root/f'host-{is_arm}'
            subprocess.run([os.environ.get('CC', 'cc'), f'-DCONFIG_ARM64={is_arm}', '-O2',
                            '-std=gnu11', '-pthread', '-Wall', '-Wextra', '-Werror',
                            '-fsanitize=undefined', '-fno-sanitize-recover=all',
                            str(source), '-o', str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=25)


if __name__ == '__main__':
    main()
