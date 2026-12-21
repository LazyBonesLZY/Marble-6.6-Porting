#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check the actual allocator slab-tail predicate and dispatch on a host model."""
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile


def extract(src: str, name: str) -> str:
    start = re.search(rf"^(?![ \t]*(?:/|\*))[^\n]*\b{name}\(", src, re.M)
    if not start:
        raise ValueError(f"missing compiled source function {name}")
    opening = src.index("\n{", start.end())
    finish = src.index("\n}", opening + 2) + 2
    return src[start.start() : finish]


def main(root: Path) -> None:
    s = (root / "mm/vmscan.c").read_text()
    assert s.count(".direct_alloc = true") == 1
    assert ".direct_alloc = true" in extract(s, "try_to_free_pages")
    assert "shrink_slab_after_lru(sc, pgdat, memcg, reclaimed, true)" in extract(s, "shrink_one")
    legacy = extract(s, "shrink_node_memcgs")
    assert "shrink_slab_after_lru(sc, pgdat, memcg, reclaimed, partial != NULL)" in legacy
    assert "mem_cgroup_iter_break(target_memcg, memcg)" in legacy
    assert "shrink_root_memcg_slab" in extract(s, "lru_gen_shrink_node")
    constants = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
typedef unsigned int gfp_t;
#define __GFP_DIRECT_RECLAIM 1u
#define __GFP_FS 2u
#define __GFP_IO 4u
#define PF_KTHREAD 32u
#define PF_USER_WORKER 64u
#define PF_EXITING 128u
#define DEF_PRIORITY 12
#define max(a,b) ((a) > (b) ? (a) : (b))
struct scan_control {
	bool direct_alloc, proactive, hibernation_mode, memcg_full_walk;
	bool force_deactivate, memcg_low_reclaim, file_is_tiny, may_writepage;
	bool may_unmap, may_swap, scoped;
	signed char order, priority;
	gfp_t gfp_mask;
	unsigned long nr_reclaimed, nr_to_reclaim;
	struct { unsigned int dirty, writeback, congested; } nr;
};
struct mem_cgroup { bool root; };
typedef struct { int node_id; } pg_data_t;
static struct { unsigned int flags; bool policy_rt, priority_rt; } task;
#define current (&task)
static bool kswapd, memcg_off, hook_bypass, hook_count, hook_ex;
static unsigned int slabs, yields;
static gfp_t expected_mask;
static int expected_nid, expected_priority;
static struct mem_cgroup *expected_memcg;
static bool cgroup_reclaim(struct scan_control *sc) { return sc->scoped; }
static bool current_is_kswapd(void) { return kswapd; }
#define task_is_realtime(p) ((p)->policy_rt)
#define rt_task(p) ((p)->priority_rt)
static unsigned long compact_gap(unsigned int order) { return 2UL << order; }
static bool mem_cgroup_disabled(void) { return memcg_off; }
static bool mem_cgroup_is_root(struct mem_cgroup *memcg) { return memcg->root; }
static bool trace_android_vh_shrink_slab_bypass_enabled(void) { return hook_bypass; }
static bool trace_android_vh_do_shrink_slab_enabled(void) { return hook_count; }
static bool trace_android_vh_do_shrink_slab_ex_enabled(void) { return hook_ex; }
static void cond_resched(void) { yields++; }
static void shrink_slab(gfp_t f, int n, struct mem_cgroup *m, int priority)
{
	assert(f == expected_mask && n == expected_nid && m == expected_memcg);
	assert(priority == expected_priority);
	slabs++;
}
"""
    harness = r"""
enum guard {
	NOT_ALLOC, HIGH_ORDER, URGENT, NO_TARGET, PROACTIVE, HIBERNATE,
	FULL_WALK, FORCE, MEMCG_LOW, TINY_FILE, DIRTY, WRITEBACK, CONGESTED,
	NO_WRITE, NO_UNMAP, NO_SWAP, CGROUP, DAEMON, KTHREAD, WORKER, EXITING,
	RT_POLICY, RT_INHERIT, MISSING_RECLAIM, NOFS, NOIO, DISABLED, ROOT,
	VENDOR_BYPASS, VENDOR_COUNT, VENDOR_EX, LAST_GUARD
};
static void set_guard(struct scan_control *s, struct mem_cgroup *m, unsigned int flag)
{
	switch (flag) {
	case NOT_ALLOC: s->direct_alloc = false; break;
	case HIGH_ORDER: s->order = 1; break;
	case URGENT: s->priority--; break;
	case NO_TARGET: s->nr_to_reclaim = 0; break;
	case PROACTIVE: s->proactive = true; break;
	case HIBERNATE: s->hibernation_mode = true; break;
	case FULL_WALK: s->memcg_full_walk = true; break;
	case FORCE: s->force_deactivate = true; break;
	case MEMCG_LOW: s->memcg_low_reclaim = true; break;
	case TINY_FILE: s->file_is_tiny = true; break;
	case DIRTY: s->nr.dirty = 1; break;
	case WRITEBACK: s->nr.writeback = 1; break;
	case CONGESTED: s->nr.congested = 1; break;
	case NO_WRITE: s->may_writepage = false; break;
	case NO_UNMAP: s->may_unmap = false; break;
	case NO_SWAP: s->may_swap = false; break;
	case CGROUP: s->scoped = true; break;
	case DAEMON: kswapd = true; break;
	case KTHREAD: task.flags |= PF_KTHREAD; break;
	case WORKER: task.flags |= PF_USER_WORKER; break;
	case EXITING: task.flags |= PF_EXITING; break;
	case RT_POLICY: task.policy_rt = true; break;
	case RT_INHERIT: task.priority_rt = true; break;
	case MISSING_RECLAIM: s->gfp_mask &= ~__GFP_DIRECT_RECLAIM; break;
	case NOFS: s->gfp_mask &= ~__GFP_FS; break;
	case NOIO: s->gfp_mask &= ~__GFP_IO; break;
	case DISABLED: memcg_off = true; break;
	case ROOT: m->root = true; break;
	case VENDOR_BYPASS: hook_bypass = true; break;
	case VENDOR_COUNT: hook_count = true; break;
	case VENDOR_EX: hook_ex = true; break;
	default: assert(0);
	}
}
int main(void)
{
	const unsigned long points[] = {0, 1, 2, 15, 31, 32, 33, 64, 1024};
	const unsigned long goals[] = {1, 2, 32, 64};
	unsigned int cases = 0, omitted = 0;
	pg_data_t pgdat = { .node_id = 2 };
	for (unsigned int a=0; a <= LAST_GUARD; a++)
	for (unsigned int b=a; b <= LAST_GUARD; b++)
	for (unsigned int x=0; x < sizeof(points)/sizeof(points[0]); x++)
	for (unsigned int y=x; y < sizeof(points)/sizeof(points[0]); y++)
	for (unsigned int g=0; g < sizeof(goals)/sizeof(goals[0]); g++)
	for (unsigned int end=0; end < 2; end++) {
		struct scan_control sc = {
			.direct_alloc = true,
			.may_writepage = true, .may_unmap = true, .may_swap = true,
			.priority = DEF_PRIORITY,
			.gfp_mask = __GFP_DIRECT_RECLAIM | __GFP_FS | __GFP_IO | 16u,
			.nr_reclaimed = points[y], .nr_to_reclaim = goals[g],
		};
		struct mem_cgroup m = {0};
		unsigned long native_goal = max(goals[g], 2u);
		kswapd = memcg_off = hook_bypass = hook_count = hook_ex = false;
		task.flags = 0;
		task.policy_rt = task.priority_rt = false;
		if (a != LAST_GUARD) set_guard(&sc, &m, a);
		if (b != LAST_GUARD) set_guard(&sc, &m, b);
		bool expected = a == LAST_GUARD && b == LAST_GUARD && end &&
				points[x] < native_goal && points[y] >= native_goal;
		expected_nid = pgdat.node_id;
		expected_mask = sc.gfp_mask;
		expected_memcg = &m;
		expected_priority = sc.priority;
		slabs = yields = 0;
		shrink_slab_after_lru(&sc, &pgdat, &m, points[x], end);
		assert(slabs == !expected && yields == expected);
		assert(sc.nr_reclaimed == points[y]);
		omitted += expected;
		cases++;
	}
	printf("PASS: %u production slab-tail cases, %u actual post-goal omissions\n", cases, omitted);
	return 0;
}
"""
    code = constants + "\n" + "\n".join(extract(s, n) for n in (
        "marble_direct_slab_goal_done", "shrink_slab_after_lru"
    )) + harness
    with tempfile.TemporaryDirectory(prefix="marble-slab-goal-") as tmp:
        c = Path(tmp) / "probe.c"
        exe = Path(tmp) / "probe"
        c.write_text(code)
        subprocess.run([os.environ.get("CC", "cc"), "-std=c11", "-O2", "-Wall",
                        "-Werror", "-Wextra", "-fsanitize=undefined",
                        str(c), "-o", str(exe)], check=True)
        subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    main(Path(sys.argv[1]))
