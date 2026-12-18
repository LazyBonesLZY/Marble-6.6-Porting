#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Verify the real kernel ABI/router with modeled file operations, not a device."""
from pathlib import Path
import re
import subprocess
import sys
import tempfile

src = Path(sys.argv[1]).resolve() / "drivers/dma-buf"
core = (src / "sw_sync.c").read_text()
driver = (src / "oplus_sync_fence.c").read_text()
kconfig = (src / "Kconfig").read_text()
assert re.search(r"config OPLUS_SYNC_FENCE\n\tbool .*\n\tdepends on ARM64 && SYNC_FILE\n\tselect DMA_FENCE_SW_TIMELINE", kconfig)
assert re.search(r'const struct file_operations oplus_sync_fops = \{.*?'
                 r'\.open\s*=\s*oplus_sync_open,.*?'
                 r'\.release\s*=\s*sw_sync_release,.*?'
                 r'\.unlocked_ioctl\s*=\s*sw_sync_ioctl,.*?'
                 r'\.compat_ioctl\s*=\s*compat_ptr_ioctl,', core, re.S)
assert "IS_ENABLED(CONFIG_SW_SYNC) && !obj->oplus" in core
assert "#ifdef CONFIG_SW_SYNC\nstatic int sw_sync_debugfs_open" in core
assert all(x not in driver for x in ["debugfs", "device_create_with_groups", ".devnode", "0666"])
assert "sync_file_create(&pt->base)" in core


def extract(text, name):
    m = re.search(r"(?m)^[^\n;{}]+?\b" + re.escape(name) + r"\([^;{}]*\)\n\{", text)
    if not m:
        raise ValueError(f"function not found: {name}")
    return text[m.start():text.index("\n}", m.end()) + 2] + "\n"


prelude = r"""
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/types.h>
#include <errno.h>
typedef uint32_t __u32;
typedef int32_t __s32;
#define TASK_COMM_LEN 16
#define __init
#define THIS_MODULE ((void *)1)
#define IS_ERR(p) ((p) == NULL)
#define PTR_ERR(p) (-EIO)
struct inode {};
struct sync_timeline { bool oplus; unsigned int value; unsigned int fences; };
struct dma_fence { struct sync_timeline *parent; };
struct file { struct sync_timeline *private_data; };
#define dma_fence_parent(f) ((f)->parent)
#define get_task_comm(out, task) strcpy(out, "display-client")
struct sync_timeline examples[2];
static unsigned int opened;
static struct sync_timeline *sync_timeline_create(const char *name, bool oplus)
{
    assert(strcmp(name, "display-client") == 0);
    assert(opened < 2);
    examples[opened].oplus = oplus;
    return &examples[opened++];
}
static long sw_sync_ioctl_create_fence(struct sync_timeline *obj, unsigned long arg)
{
    assert(arg == 37);
    obj->fences++;
    return 12;
}
static long sw_sync_ioctl_inc(struct sync_timeline *obj, unsigned long arg)
{
    obj->value += arg;
    return 0;
}

struct cdev { const void *owner; };
struct class { int used; };
struct device { int used; };
static struct class registered_class;
static struct device registered_device;
static char oplus_sync_fops;
static unsigned int fail, live_region, live_cdev, live_class, live_device;
static int alloc_chrdev_region(dev_t *dev, int first, int count, const char *name)
{
    assert(!first && count == 1 && strcmp(name, "oplus_sync") == 0);
    if (fail == 1) return -EIO;
    *dev = 40;
    live_region++;
    return 0;
}
static void unregister_chrdev_region(dev_t dev, int count)
{
    assert(dev == 40 && count == 1 && live_region-- == 1);
}
static void cdev_init(struct cdev *dev, const void *fops)
{
    assert(live_region && fops == &oplus_sync_fops);
}
static int cdev_add(struct cdev *cdev, dev_t dev, int count)
{
    assert(cdev->owner == THIS_MODULE && dev == 40 && count == 1);
    if (fail == 2) return -EIO;
    live_cdev++;
    return 0;
}
static void cdev_del(struct cdev *cdev)
{
    assert(live_cdev-- == 1);
}
static struct class *class_create(const char *name)
{
    assert(strcmp(name, "oplus_sync") == 0 && live_cdev);
    if (fail == 3) return NULL;
    live_class++;
    return &registered_class;
}
static void class_destroy(struct class *class)
{
    assert(class == &registered_class && live_class-- == 1);
}
static struct device *device_create(struct class *class, void *parent, dev_t dev,
                                    void *data, const char *fmt, const char *name)
{
    assert(class == &registered_class && !parent && !data && dev == 40);
    assert(strcmp(fmt, "%s") == 0 && strcmp(name, "oplus_sync") == 0);
    if (fail == 4) return NULL;
    live_device++;
    return &registered_device;
}
"""

test = r"""
_Static_assert(sizeof(struct sw_sync_create_fence_data) == 40, "fence layout");
_Static_assert(offsetof(struct sw_sync_create_fence_data, value) == 0, "value layout");
_Static_assert(offsetof(struct sw_sync_create_fence_data, name) == 4, "name layout");
_Static_assert(offsetof(struct sw_sync_create_fence_data, fence) == 36, "fd layout");
_Static_assert(SW_SYNC_IOC_CREATE_FENCE == 0xc0285700, "create ABI");
_Static_assert(SW_SYNC_IOC_INC == 0x40045701, "increment ABI");

int main(void)
{
    struct inode inode;
    struct file a = {0}, b = {0};
    for (fail = 1; fail <= 4; fail++) {
        assert(oplus_sync_fence_init() == -EIO);
        assert(!live_region && !live_cdev && !live_class && !live_device);
    }
    fail = 0;
    assert(oplus_sync_fence_init() == 0);
    assert(live_region == 1 && live_cdev == 1 && live_class == 1 && live_device == 1);

    assert(oplus_sync_open(&inode, &a) == 0);
    assert(oplus_sync_open(&inode, &b) == 0);
    assert(a.private_data != b.private_data);
    struct dma_fence f = {.parent = a.private_data};
    assert(strcmp(timeline_fence_get_driver_name(&f), "oplus_sync") == 0);
    assert(sw_sync_ioctl(&a, SW_SYNC_IOC_CREATE_FENCE, 37) == 12);
    assert(sw_sync_ioctl(&b, SW_SYNC_IOC_INC, 7) == 0);
    assert(a.private_data->fences == 1 && a.private_data->value == 0);
    assert(b.private_data->fences == 0 && b.private_data->value == 7);
    assert(sw_sync_ioctl(&a, 0, 0) == -ENOTTY);
    puts("ABI, independent ioctl routing, exact class/node, 4 registration failure unwinds passed");
}
"""

decl = core[core.index("struct sw_sync_create_fence_data {"):
            core.index("static const struct dma_fence_ops timeline_fence_ops;")]
properties = driver[driver.index("#define OPLUS_SYNC_NAME"):
                    driver.index("static int __init oplus_sync_fence_init")]
methods = "".join(extract(core, n) for n in [
    "timeline_fence_get_driver_name", "sw_sync_open", "oplus_sync_open", "sw_sync_ioctl"
]) + extract(driver, "oplus_sync_fence_init")
with tempfile.TemporaryDirectory(prefix="oplus-sync-abi-") as tmp:
    c = Path(tmp) / "test.c"
    c.write_text(prelude + decl + properties + methods + test)
    exe = Path(tmp) / "abi"
    subprocess.run(["cc", "-std=gnu11", "-Wall", "-Wextra", "-Werror",
                    "-Wno-unused-parameter", "-fsanitize=undefined",
                    "-fno-sanitize-recover=all", str(c), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
