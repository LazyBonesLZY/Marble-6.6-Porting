#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Compare both real kvmalloc paths and their native GFP-to-allocator flag mapping."""
import pathlib
import re
import subprocess
import sys
import tempfile

root = pathlib.Path(sys.argv[1]).resolve()
repo = pathlib.Path(__file__).resolve().parents[1]
name = "mm/util.c"
util = (root / name).read_text()
allocator = (root / "mm/page_alloc.c").read_text()
gfp = (root / "include/linux/gfp.h").read_text()


def extract(source, name, alias=None):
    m = re.search(r"(?m)^[\w *]+?\n?\b" + name + r"\([^;{}]*\)\n\{", source)
    if m is None:
        raise ValueError(f"not found: {name}")
    body = source[m.start():source.index("\n}", m.end()) + 2] + "\n"
    return body.replace(name + "(", alias + "(", 1) if alias else body


prelude = r"""
#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
typedef unsigned int gfp_t;
#define BIT(n) (1U << (n))
#ifndef PAGE_SHIFT
#define PAGE_SHIFT 12
#endif
#define PAGE_SIZE (1UL << PAGE_SHIFT)
#define PAGE_ALLOC_COSTLY_ORDER 3
#define KMALLOC_MAX_CACHE_SIZE (2 * PAGE_SIZE)
#define KMALLOC_MAX_SIZE (PAGE_SIZE << 10)
#define __GFP_DIRECT_RECLAIM BIT(0)
#define __GFP_KSWAPD_RECLAIM BIT(1)
#define __GFP_FS BIT(2)
#define __GFP_IO BIT(3)
#define __GFP_ZERO BIT(4)
#define __GFP_ACCOUNT BIT(5)
#define __GFP_NOWARN BIT(6)
#define __GFP_NOFAIL BIT(7)
#define __GFP_RETRY_MAYFAIL BIT(8)
#define __GFP_NORETRY BIT(9)
#define __GFP_MEMALLOC BIT(10)
#define __GFP_HIGH BIT(11)
#define __GFP_MOVABLE BIT(12)
#define __GFP_DMA32 BIT(13)
#define __GFP_NOMEMALLOC BIT(14)
#define __GFP_COMP BIT(15)
#define __GFP_THISNODE BIT(16)
#define __GFP_HARDWALL BIT(17)
#define GFP_KERNEL (__GFP_DIRECT_RECLAIM | __GFP_KSWAPD_RECLAIM | __GFP_FS | __GFP_IO)
#define PF_MEMALLOC BIT(0)
#define PF_MEMALLOC_NOIO BIT(2)
#define PF_MEMALLOC_NOFS BIT(4)
#define PF_MEMALLOC_PIN BIT(6)
#define ALLOC_WMARK_MIN 0
#define ALLOC_CPUSET BIT(17)
#define ALLOC_KSWAPD __GFP_KSWAPD_RECLAIM
#define ALLOC_MIN_RESERVE __GFP_HIGH
#define ALLOC_NON_BLOCK BIT(18)
#define ALLOC_HIGHATOMIC BIT(19)
#define ALLOC_CMA BIT(20)
#define VMALLOC_START 1UL
#define VMALLOC_END 4096UL
#define PAGE_KERNEL 5UL
#define VM_ALLOW_HUGE_VMAP 7UL
#define WARN_ON_ONCE(c) ((void)(s.warnings += !!(c)))
#define BUILD_BUG_ON(c) _Static_assert(!(c), "GFP/allocator flag mismatch")
#define __force
#define READ_ONCE(x) (x)
#define likely(x) (x)
#define unlikely(x) (x)
#define IS_ENABLED(x) (x)
#define CONFIG_MMU mmu
#define in_task() task_context
#define preemptible() (task_context && !atomic_context && !irq_disabled)
#define rt_task(t) ((t)->rt)
#define gfp_to_alloc_flags_cma(g, a) ((a) | ((g) & __GFP_MOVABLE ? ALLOC_CMA : 0))
enum zone_type { ZONE_NORMAL, ZONE_MOVABLE, ZONE_NOSPLIT, ZONE_NOMERGE };
static int zone_nomerge_order = 6, zone_nosplit_order = 5;
static enum zone_type __gfp_zone(gfp_t flags)
{
    return flags & __GFP_MOVABLE ? ZONE_NOSPLIT : ZONE_NORMAL;
}

static int object_kmalloc, object_vmalloc;
static int sysctl_marble_kvmalloc_probe_nowake;
static bool task_context, mmu, force_vmalloc, vendor_use, vendor_adjust, vendor_gfp;
static bool atomic_context, irq_disabled;
static bool vendor_mutate, stale_adjust;
static unsigned path;
static struct sim_task { unsigned flags; bool rt; } obj_task;
#define current (&obj_task)
#define gfpflags_allow_blocking(f) ((f) & __GFP_DIRECT_RECLAIM)
#define trace_android_vh_kvmalloc_node_use_vmalloc_enabled() vendor_use
#define trace_android_vh_adjust_kvmalloc_flags_enabled() vendor_adjust
#define trace_android_vh_customize_alloc_gfp_enabled() vendor_gfp

static struct snapshot {
    gfp_t probe, mapping;
    unsigned page_flags;
    int calls, vmalloc_calls, kmalloc_calls, warnings;
    unsigned pass_mask;
    void *address;
} s;

static unsigned get_order(size_t size)
{
    if (!size)
        return sizeof(size_t) * CHAR_BIT - PAGE_SHIFT;
    size_t above = (size - 1) >> PAGE_SHIFT;
    unsigned order = 0;
    for (; above; above >>= 1)
        ++order;
    return order;
}

static void trace_android_vh_kvmalloc_node_use_vmalloc(size_t size, gfp_t *flags, bool *vm)
{
    ++s.calls;
    s.pass_mask |= 1;
    if (vendor_use && force_vmalloc)
        *vm = true;
    if (vendor_use && vendor_mutate)
        *flags |= __GFP_THISNODE;
}

static void trace_android_vh_adjust_kvmalloc_flags(unsigned order, gfp_t *flags)
{
    ++s.calls;
    s.pass_mask |= 2;
    if ((vendor_adjust && vendor_mutate) || stale_adjust)
        *flags |= __GFP_DMA32;
}

static unsigned int gfp_to_alloc_flags(gfp_t, unsigned int);

static void *kmalloc_node(size_t size, gfp_t flags, int node)
{
    ++s.kmalloc_calls;
    s.probe = flags;
    s.page_flags = gfp_to_alloc_flags(flags | __GFP_COMP, get_order(size));
    return path == 0 && size <= KMALLOC_MAX_SIZE ? &object_kmalloc : NULL;
}

static void *__vmalloc_node_range(size_t size, unsigned long align, unsigned long start,
                                  unsigned long end, gfp_t flags, unsigned long prot,
                                  unsigned long vm_flags, int node, void *caller)
{
    if (align != 1 || start != VMALLOC_START || end != VMALLOC_END ||
        prot != PAGE_KERNEL || vm_flags != VM_ALLOW_HUGE_VMAP || node != 0 || !caller)
        abort();
    ++s.vmalloc_calls;
    s.mapping = flags;
    return path != 2 ? &object_vmalloc : NULL;
}
"""

checks = r"""
static struct snapshot run(bool patched, size_t size, gfp_t flags)
{
    s = (struct snapshot){0};
    s.address = (patched ? kvmalloc_node(size, flags, 0) : stock(size, flags, 0));
    return s;
}

int main(void)
{
    const size_t boundary = PAGE_SIZE << PAGE_ALLOC_COSTLY_ORDER;
    const size_t sizes[] = {0, 1, PAGE_SIZE, PAGE_SIZE+1, KMALLOC_MAX_CACHE_SIZE,
                            boundary, boundary+1, 65536, 1048576, KMALLOC_MAX_SIZE,
                            KMALLOC_MAX_SIZE+1, INT_MAX, (size_t)INT_MAX+1, SIZE_MAX};
    unsigned long total = 0, changed = 0, actual_fallback = 0, kept_zero_account = 0;
    const gfp_t variants[] = {
        GFP_KERNEL, GFP_KERNEL | __GFP_ACCOUNT | __GFP_ZERO,
        GFP_KERNEL | __GFP_NOWARN, GFP_KERNEL | __GFP_NOFAIL,
        GFP_KERNEL | __GFP_RETRY_MAYFAIL, GFP_KERNEL | __GFP_NORETRY,
        GFP_KERNEL & ~__GFP_FS, GFP_KERNEL & ~(__GFP_FS | __GFP_IO),
        GFP_KERNEL & ~__GFP_DIRECT_RECLAIM, GFP_KERNEL & ~__GFP_KSWAPD_RECLAIM,
        GFP_KERNEL | __GFP_DMA32, GFP_KERNEL | __GFP_MOVABLE,
        GFP_KERNEL | __GFP_MEMALLOC, GFP_KERNEL | __GFP_HIGH,
        GFP_KERNEL | __GFP_NOMEMALLOC, GFP_KERNEL | __GFP_THISNODE,
        GFP_KERNEL | __GFP_HARDWALL, __GFP_KSWAPD_RECLAIM | __GFP_HIGH, 0,
    };
    /* Unknown/modified flags never get the hint, including when the modeled
     * callback changes during the snapshot of its enabled state.
     */
    for (unsigned options = 0; options < BIT(12); ++options)
    for (unsigned fi = 0; fi < sizeof(variants)/sizeof(*variants); ++fi)
    for (unsigned si = 0; si < sizeof(sizes)/sizeof(*sizes); ++si)
    for (path = 0; path < 3; ++path) {
        sysctl_marble_kvmalloc_probe_nowake = !!(options & BIT(0));
        mmu = !(options & BIT(1));
        bool not_sleepable = options & BIT(2);
        task_context = !not_sleepable || fi % 3 != 0;
        atomic_context = not_sleepable && fi % 3 == 1;
        irq_disabled = not_sleepable && fi % 3 == 2;
        obj_task.flags = ((options & BIT(3)) ? PF_MEMALLOC : 0) |
                         ((options & BIT(4)) ? PF_MEMALLOC_NOIO : 0) |
                         ((options & BIT(5)) ? PF_MEMALLOC_NOFS : 0) |
                         ((options & BIT(6)) ? PF_MEMALLOC_PIN : 0);
        obj_task.rt = !!(options & BIT(7));
        vendor_use = !!(options & BIT(8));
        vendor_adjust = !!(options & BIT(9));
        vendor_gfp = !!(options & BIT(10));
        force_vmalloc = vendor_mutate = !!(options & BIT(11));
        stale_adjust = force_vmalloc && !vendor_use && !vendor_adjust;

        size_t size = sizes[si];
        gfp_t flags = variants[fi];
        struct snapshot old = run(false, size, flags);
        struct snapshot new = run(true, size, flags);
        bool eligible = (options & ~BIT(7)) == BIT(0) && fi < 3 &&
                        size > boundary && size <= KMALLOC_MAX_SIZE && size <= INT_MAX;
        gfp_t flip = eligible ? __GFP_KSWAPD_RECLAIM : 0;
        unsigned flag_flip = eligible ? ALLOC_KSWAPD : 0;

        if ((new.probe ^ old.probe) != flip ||
            (new.page_flags ^ old.page_flags) != flag_flip ||
            new.mapping != old.mapping || new.address != old.address ||
            new.calls != old.calls || new.pass_mask != old.pass_mask ||
            new.kmalloc_calls != old.kmalloc_calls ||
            new.vmalloc_calls != old.vmalloc_calls || new.warnings != old.warnings ||
            (new.vmalloc_calls && new.mapping != flags) ||
            (eligible && ((new.page_flags & ALLOC_KSWAPD) ||
                          (new.probe & __GFP_DIRECT_RECLAIM)))) {
            fprintf(stderr, "page=%lu options=%#x variant=%u size=%zu path=%u\n",
                    PAGE_SIZE, options, fi, size, path);
            return 1;
        }
        changed += eligible;
        actual_fallback += eligible && new.vmalloc_calls && new.address == &object_vmalloc;
        kept_zero_account += eligible && (new.probe & __GFP_ZERO) && (new.probe & __GFP_ACCOUNT);
        ++total;
    }

    printf("page=%lu: %lu calls checked, %lu probe-only KSWAPD changes, "
           "%lu with successful original fallback, %lu keeping zero/account flags\n",
           PAGE_SIZE, total, changed, actual_fallback, kept_zero_account);
    return !(changed && actual_fallback && kept_zero_account);
}
"""

with tempfile.TemporaryDirectory() as directory:
    work = pathlib.Path(directory)
    p = work / name
    p.parent.mkdir()
    p.write_text(util)
    subprocess.run(["git", "apply", "--reverse", str(
        repo / "patches/kernel/oplus-marble-kvmalloc-probe-nowake.patch")], cwd=work, check=True)
    old = p.read_text()
    code = (
        "#include <stdint.h>\n" + prelude +
        extract(gfp, "gfp_order_zone") + extract(allocator, "gfp_to_alloc_flags") +
        extract(old, "kvmalloc_node", "stock") + extract(util, "marble_kvmalloc_skip_probe_wake") +
        extract(util, "kvmalloc_node") + checks
    )
    for shift in (12, 16):
        exe = work / "probe"
        subprocess.run(["cc", "-O2", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
                        "-fsanitize=undefined", "-fno-sanitize-recover=all",
                        f"-DPAGE_SHIFT={shift}", "-x", "c", "-", "-o", str(exe)],
                       input=code, text=True, check=True)
        subprocess.run([str(exe)], check=True)
