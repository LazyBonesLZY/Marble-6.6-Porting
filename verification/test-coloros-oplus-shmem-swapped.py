#!/usr/bin/env python3
"""Exercise the production shmem ledger update, accessor and meminfo format."""
import os
from pathlib import Path
import re
import subprocess
import sys
from tempfile import TemporaryDirectory

kernel = Path(sys.argv[1]).resolve()
shmem = (kernel / "mm/shmem.c").read_text()
proc = (kernel / "fs/proc/meminfo.c").read_text()

def function(source, name):
    match = re.search(r"^([^\n]+\b" + name + r"\([^;{}]*?\n\{.*?^\})",
                      source, re.M | re.S)
    if not match:
        raise RuntimeError(f"Production function not found: {name}")
    return match.group(1)

# Guard the audited set of nonzero native changes. Other recalc calls must
# remain allocation/compensation only. Poison entries hold no swap slot.
calls = re.findall(r"shmem_recalc_inode\(inode,\s*([^,]+),\s*([^()]+)\);", shmem)
assert [swapped.strip() for _, swapped in calls if swapped.strip() != "0"] == [
    "-nr_swaps_freed", "1", "-1", "-1"]
assert len(re.findall(r"info->swapped\s*(?:[-+]?=|\+\+|--)(?!=)", shmem)) == 1
assert "if (!non_swap_entry(swp)) {" in function(shmem, "shmem_free_swap")
assert 'proc_create_single("meminfo", 0, NULL, meminfo_proc_show)' in proc
counter = re.search(r"(?m)^static atomic_long_t shmem_swapped .*?;$", shmem)
field = re.search(r'(?m)^\s*show_val_kb\(m, "ShmemSwapped:   ", shmem_swapped_pages\(\)\);$', proc)
assert counter is not None and field is not None

shim = r"""
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define CONFIG_OPLUS_SHMEM_SWAPPED_MEMINFO 1
#define __read_mostly
#define ATOMIC_LONG_INIT(v) ATOMIC_VAR_INIT(v)
#define atomic_long_read(p) atomic_load_explicit((p), memory_order_relaxed)
#define atomic_long_add(v, p) ((void)atomic_fetch_add_explicit((p), (v), memory_order_relaxed))
#define READ_ONCE(x) (x)
typedef atomic_long atomic_long_t;
struct address_space { unsigned long nrpages; };
struct shmem_inode_info { pthread_mutex_t lock; unsigned long alloced, swapped; };
struct inode {
    struct address_space *i_mapping;
    struct shmem_inode_info info;
    unsigned long freed;
};
#define SHMEM_I(inode) (&(inode)->info)
#define spin_lock(lock) assert(!pthread_mutex_lock(lock))
#define spin_unlock(lock) assert(!pthread_mutex_unlock(lock))
static void shmem_inode_unacct_blocks(struct inode *inode, long pages)
{
    assert(pages > 0);
    inode->freed += pages;
}
struct seq_file { char buf[64]; size_t len; };
static void seq_put_decimal_ull_width(struct seq_file *s, const char *name,
                                      unsigned long long val, unsigned int width)
{
    int n = snprintf(s->buf, sizeof(s->buf), "%s%*llu", name, (int)width, val);
    assert(n > 0 && (size_t)n < sizeof(s->buf));
    s->len = n;
}
static void seq_write(struct seq_file *s, const char *src, size_t n)
{
    assert(s->len + n < sizeof(s->buf));
    memcpy(s->buf + s->len, src, n);
    s->len += n;
    s->buf[s->len] = 0;
}
"""
main = r"""
static void verify(unsigned long pages)
{
    struct seq_file out = {0};
    char expected[sizeof(out.buf)];
    render(&out);
    snprintf(expected, sizeof(expected), "ShmemSwapped:   %8lu kB\n",
             pages << (PAGE_SHIFT - 10));
    assert(!strcmp(out.buf, expected));
    assert(shmem_swapped_pages() == pages);
}
static void allocate(struct inode *i, long n)
{
    i->i_mapping->nrpages += n;
    shmem_recalc_inode(i, n, 0);
}
static void swapout(struct inode *i, long n)
{
    /* shmem_writepage grows the swap ledger before the page-cache removal. */
    assert(i->i_mapping->nrpages >= (unsigned long)n);
    shmem_recalc_inode(i, 0, n);
    i->i_mapping->nrpages -= n;
}
static void swapin(struct inode *i, long n)
{
    assert(i->info.swapped >= (unsigned long)n);
    i->i_mapping->nrpages += n;
    shmem_recalc_inode(i, 0, -n);
}
static void free_swaps(struct inode *i, long n)
{
    assert(i->info.swapped >= (unsigned long)n);
    shmem_recalc_inode(i, 0, -n);
}
static void *independent_inode(void *unused)
{
    struct address_space mapping = {0};
    struct inode i = {.i_mapping = &mapping, .info.lock = PTHREAD_MUTEX_INITIALIZER};
    (void)unused;
    allocate(&i, 1);
    for (int pass = 0; pass < 8192; pass++) {
        swapout(&i, 1);
        swapin(&i, 1);
    }
    assert(i.info.alloced == 1 && i.info.swapped == 0 && i.freed == 0);
    assert(!pthread_mutex_destroy(&i.info.lock));
    return NULL;
}
int main(void)
{
    struct address_space maps[2] = {0};
    struct inode a = {.i_mapping = &maps[0], .info.lock = PTHREAD_MUTEX_INITIALIZER};
    struct inode b = {.i_mapping = &maps[1], .info.lock = PTHREAD_MUTEX_INITIALIZER};
    pthread_t threads[8];

    verify(0);
    allocate(&a, 10); allocate(&b, 9); verify(0);
    swapout(&a, 4); swapout(&b, 5); verify(9);
    swapin(&a, 3); verify(6);                 /* fault or swapoff */
    free_swaps(&b, 3); verify(3);             /* truncation/hole */
    free_swaps(&a, 1); verify(2);             /* I/O error frees the swap slot */
    free_swaps(&a, 0); verify(2);             /* remove marker, not another slot */
    swapin(&b, 2); verify(0);
    assert(a.info.alloced == 9 && b.info.alloced == 6);
    assert(a.freed == 1 && b.freed == 3);
    assert(a.i_mapping->nrpages == 9 && b.i_mapping->nrpages == 6);

    /* Make a lost concurrent update observable without relying on timings. */
    swapout(&b, 1);
    for (size_t j = 0; j < sizeof(threads) / sizeof(threads[0]); j++)
        assert(!pthread_create(&threads[j], NULL, independent_inode, NULL));
    for (size_t j = 0; j < sizeof(threads) / sizeof(threads[0]); j++)
        assert(!pthread_join(threads[j], NULL));
    verify(1);
    swapin(&b, 1);
    verify(0);
    puts("verified native ledger mirror, concurrent count and exact meminfo format");
    return 0;
}
"""

with TemporaryDirectory(prefix="marble-shmem-meminfo-") as temp:
    source = Path(temp) / "production-mirror.c"
    executable = Path(temp) / "model"
    source.write_text("\n".join((
        shim, counter.group(), function(shmem, "shmem_swapped_pages"),
        function(shmem, "shmem_recalc_inode"), function(proc, "show_val_kb"),
        "static void render(struct seq_file *m) {", field.group(), "}", main)))
    for page_shift in (12, 14, 16):
        subprocess.run([os.environ.get("CC", "cc"), "-std=c11", "-O2",
                        "-Wall", "-Wextra", "-Werror", "-pthread",
                        f"-DPAGE_SHIFT={page_shift}", "-o", executable, source],
                       check=True)
        subprocess.run([executable], check=True)
print("4/16/64 KiB model: 30 readbacks, 393216 concurrent swap increments/decrements")
