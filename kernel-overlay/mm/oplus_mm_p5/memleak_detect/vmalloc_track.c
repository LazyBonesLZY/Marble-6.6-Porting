// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2018-2020 Oplus. All rights reserved.
 */
#define pr_fmt(fmt) "vmalloc_debug: " fmt

#ifndef _VMALLOC_DEBUG_
#define _VMALLOC_DEBUG_
#include <linux/sort.h>
#include <linux/stacktrace.h>
#include <linux/sched/clock.h>
#include <linux/timer.h>
#include <linux/timex.h>
#include <linux/rtc.h>
#include <linux/version.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <linux/mutex.h>
#include <linux/proc_fs.h>
#include <linux/xarray.h>
#include <trace/hooks/mm.h>
#include "memleak_debug_stackdepot.h"

/* save vmalloc stack. */
#define VMALLOC_STACK_DEPTH 12
#define VD_VALUE_LEN 32
#define KBUF_LEN 64

static DEFINE_MUTEX(vmalloc_debug_lock);
static int vmalloc_debug_enable = 0;
static bool vmalloc_hooks_registered;
static atomic64_t hash_cal_sum_us = ATOMIC64_INIT(0);
static atomic64_t hash_cal_times = ATOMIC64_INIT(0);
static unsigned long hash_cal_max_us;
static struct proc_dir_entry *spentry;
static struct proc_dir_entry *epentry;
static struct proc_dir_entry *tpentry;

extern struct proc_dir_entry *memleak_detect_dir;

#define VM_STACK_XA_MAX	16384U

static DEFINE_XARRAY_FLAGS(vm_stack_xa, XA_FLAGS_LOCK_IRQ);
static DEFINE_SPINLOCK(vm_stack_ring_lock);
static unsigned long *vm_stack_ring;
static unsigned int vm_stack_ring_head;

static inline void SET_VM_STACK_HASH(struct vm_struct *vm, u32 val)
{
	const gfp_t xa_gfp = __GFP_HIGH | __GFP_NOWARN;
	unsigned long key = (unsigned long)vm;
	unsigned long flags, xa_flags, evicted;
	void *old;

	if (!key)
		return;
	spin_lock_irqsave(&vm_stack_ring_lock, flags);
	if (!vm_stack_ring) {
		spin_unlock_irqrestore(&vm_stack_ring_lock, flags);
		return;
	}
	xa_lock_irqsave(&vm_stack_xa, xa_flags);
	if (xa_load(&vm_stack_xa, key)) {
		__xa_store(&vm_stack_xa, key, xa_mk_value(val), xa_gfp);
		xa_unlock_irqrestore(&vm_stack_xa, xa_flags);
		spin_unlock_irqrestore(&vm_stack_ring_lock, flags);
		return;
	}
	evicted = vm_stack_ring[vm_stack_ring_head];
	if (evicted)
		__xa_erase(&vm_stack_xa, evicted);
	old = __xa_store(&vm_stack_xa, key, xa_mk_value(val), xa_gfp);
	xa_unlock_irqrestore(&vm_stack_xa, xa_flags);
	if (!xa_is_err(old)) {
		vm_stack_ring[vm_stack_ring_head] = key;
		vm_stack_ring_head = (vm_stack_ring_head + 1) % VM_STACK_XA_MAX;
	} else if (evicted) {
		vm_stack_ring[vm_stack_ring_head] = 0;
	}
	spin_unlock_irqrestore(&vm_stack_ring_lock, flags);
}
static inline u32 GET_VM_STACK_HASH(struct vm_struct *vm)
{
	void *e;
	u32 hash = 0;

	rcu_read_lock();
	if (READ_ONCE(vmalloc_debug_enable)) {
		e = xa_load(&vm_stack_xa, (unsigned long)vm);
		hash = e ? (u32)xa_to_value(e) : 0;
	}
	rcu_read_unlock();
	return hash;
}

static void show_stack_hash(void *data, struct seq_file *m,
		struct vm_struct *v)
{
	if (READ_ONCE(vmalloc_debug_enable))
		seq_printf(m, " hash=%u", GET_VM_STACK_HASH(v));
}

static void save_vmalloc_stack(void *data, unsigned long flags,
		struct vm_struct *vm)
{
	unsigned long entries[VMALLOC_STACK_DEPTH];
#ifndef CONFIG_ARCH_STACKWALK
	struct stack_trace trace = {
		.nr_entries = 0,
		.entries = entries,
		.max_entries = VMALLOC_STACK_DEPTH,
#ifdef CONFIG_64BIT
		.skip = 5
#else
		.skip = 4
#endif
	};
#else
	uint n;
#endif
	ml_depot_stack_handle_t handle;
	unsigned long delay;
	unsigned long start;

	if (!READ_ONCE(vmalloc_debug_enable))
		return;

	start = sched_clock();
	/*
	 * setup_vmalloc_vm_locked() invokes this hook while holding
	 * vmap_area_lock (spinlock) and passes VM_* flags (where
	 * VM_ALLOW_HUGE_VMAP == 0x400 collides with ___GFP_DIRECT_RECLAIM).
	 * Always pass GFP_NOWAIT | __GFP_NOWARN to avoid sleeping in atomic.
	 */
#ifndef CONFIG_ARCH_STACKWALK
	save_stack_trace(&trace);
	if (trace.nr_entries != 0 &&
			trace.entries[trace.nr_entries-1] == ULONG_MAX)
		trace.nr_entries--;
	handle = ml_depot_save_stack(trace.entries, trace.nr_entries,
				     GFP_NOWAIT | __GFP_NOWARN);
#else
	n = stack_trace_save(entries, ARRAY_SIZE(entries), 1);
	handle = ml_depot_save_stack(entries, n, GFP_NOWAIT | __GFP_NOWARN);
#endif
	if (handle) {
		delay = (sched_clock() - start) / 1000;
		{
			unsigned long cur_max = READ_ONCE(hash_cal_max_us);

			while (delay > cur_max &&
			       !try_cmpxchg(&hash_cal_max_us, &cur_max, delay))
				;
		}
		atomic64_add(delay, &hash_cal_sum_us);
		atomic64_inc(&hash_cal_times);
		SET_VM_STACK_HASH(vm, handle);
	}
}

int init_vmalloc_debug(void);

static ssize_t vmalloc_debug_enable_write(struct file *file,
		const char __user *buff, size_t len, loff_t *ppos)
{
	char kbuf[VD_VALUE_LEN] = {'0'};
	long val;
	int ret;

	if (!buff || len <= 0)
		return -EINVAL;

	if (len > (VD_VALUE_LEN - 1))
		len = VD_VALUE_LEN - 1;

	if (copy_from_user(&kbuf, buff, len))
		return -EFAULT;
	kbuf[len] = '\0';

	ret = kstrtol(kbuf, 10, &val);
	if (ret)
		return -EINVAL;

	mutex_lock(&vmalloc_debug_lock);
	if (val) {
		unsigned long *new_ring = NULL;

		if (!vm_stack_ring) {
			new_ring = kvcalloc(VM_STACK_XA_MAX,
					    sizeof(*new_ring), GFP_KERNEL);
			if (!new_ring) {
				mutex_unlock(&vmalloc_debug_lock);
				return -ENOMEM;
			}
		}
		if (!vmalloc_hooks_registered) {
			ret = init_vmalloc_debug();
			if (ret) {
				kvfree(new_ring);
				mutex_unlock(&vmalloc_debug_lock);
				return ret;
			}
			vmalloc_hooks_registered = true;
		}
		if (new_ring) {
			unsigned long flags;

			spin_lock_irqsave(&vm_stack_ring_lock, flags);
			vm_stack_ring = new_ring;
			vm_stack_ring_head = 0;
			spin_unlock_irqrestore(&vm_stack_ring_lock, flags);
		}
		WRITE_ONCE(vmalloc_debug_enable, 1);
	} else {
		unsigned long *ring;
		unsigned long flags;

		WRITE_ONCE(vmalloc_debug_enable, 0);
		synchronize_rcu();
		spin_lock_irqsave(&vm_stack_ring_lock, flags);
		xa_destroy(&vm_stack_xa);
		ring = vm_stack_ring;
		vm_stack_ring = NULL;
		vm_stack_ring_head = 0;
		spin_unlock_irqrestore(&vm_stack_ring_lock, flags);
		kvfree(ring);
	}
	mutex_unlock(&vmalloc_debug_lock);

	return len;
}

#define HASH_VAL_BUFF_LEN (4096 - sizeof(int))
#define HASH_VAL_HASH_LEN ((4096 - sizeof(int))/sizeof(unsigned int))

struct hash_val_info {
	union {
		char buff[HASH_VAL_BUFF_LEN];
		unsigned int hash[HASH_VAL_HASH_LEN];
	};

	int count;
};

static ssize_t vmalloc_debug_enable_read(struct file *file,
		char __user *buffer, size_t count, loff_t *off)
{
	char kbuf[VD_VALUE_LEN];
	int len;

	len = scnprintf(kbuf, sizeof(kbuf), "%d\n",
			READ_ONCE(vmalloc_debug_enable));
	return simple_read_from_buffer(buffer, count, off, kbuf, len);
}

static ssize_t hash_cal_time_read(struct file *file,
		char __user *buffer, size_t count, loff_t *off)
{
	char kbuf[128];
	int len;
	unsigned long sum_us = atomic64_read(&hash_cal_sum_us);
	unsigned long times = atomic64_read(&hash_cal_times);

	len = scnprintf(kbuf, sizeof(kbuf), "%lu %lu %lu %lu\n",
			sum_us, times, times ? (sum_us / times) : 0UL,
			READ_ONCE(hash_cal_max_us));
	return simple_read_from_buffer(buffer, count, off, kbuf, len);
}

int init_vmalloc_debug(void)
{
	int ret;

	ret = ml_depot_init(memleak_detect_dir);
	if (ret) {
		pr_err("init depot failed, oom.\n");
		return ret;
	}

	ret = register_trace_android_vh_save_vmalloc_stack(save_vmalloc_stack,
			NULL);
	if (ret) {
		ml_depot_destory();
		pr_err("register_trace_android_vh_save_vmalloc_stack failed\n");
		return ret;
	}

	ret = register_trace_android_vh_show_stack_hash(show_stack_hash, NULL);
	if (ret) {
		unregister_trace_android_vh_save_vmalloc_stack(save_vmalloc_stack,
					NULL);
		tracepoint_synchronize_unregister();
		ml_depot_destory();
		pr_err("register_trace_android_vh_show_stack_hash failed\n");
		return ret;
	}

	return 0;
}

void disable_vmalloc_debug(void)
{
	vmalloc_debug_enable = 0;
}

static const struct proc_ops hash_cal_time_ops = {
	.proc_read		= hash_cal_time_read,
	.proc_lseek		= default_llseek,
};

static const struct proc_ops proc_vmalloc_debug_enable_ops = {
	.proc_write		= vmalloc_debug_enable_write,
	.proc_read		= vmalloc_debug_enable_read,
	.proc_lseek		= default_llseek,
};

static ssize_t vmalloc_used_read(struct file *filp,
		char __user *buff, size_t count, loff_t *off)
{
	char kbuf[KBUF_LEN];
	int len;

	len = scnprintf(kbuf, sizeof(kbuf), "%ld\n", vmalloc_nr_pages() << (PAGE_SHIFT - 10));
	return simple_read_from_buffer(buff, count, off, kbuf, len);
}

static const struct proc_ops vmalloc_used_fops = {
	.proc_read = vmalloc_used_read,
	.proc_lseek = default_llseek,
};

int __init create_vmalloc_debug(struct proc_dir_entry *parent)
{
	spentry = proc_create("vmalloc_used", S_IRUGO, parent,
			&vmalloc_used_fops);
	if (!spentry) {
		pr_err("create vmalloc_used proc failed.\n");
		return -ENOMEM;
	}

	epentry = proc_create("vmalloc_debug_enable", 0660,
			parent, &proc_vmalloc_debug_enable_ops);
	if (!epentry) {
		pr_err("create vmalloc_debug_enable proc failed.\n");
		proc_remove(spentry);
		return -ENOMEM;
	}
	proc_set_user(epentry, GLOBAL_ROOT_UID, KGIDT_INIT(1000));

	tpentry = proc_create("vmalloc_hash_cal", S_IRUGO, parent,
			&hash_cal_time_ops);
	if (!tpentry) {
		pr_err("create vmalloc_hash_cal proc failed.\n");
		proc_remove(epentry);
		proc_remove(spentry);
		return -ENOMEM;
	}

	return 0;
}

void vmalloc_debug_exit(void)
{
	bool registered;

	proc_remove(tpentry);
	tpentry = NULL;
	proc_remove(epentry);
	epentry = NULL;
	proc_remove(spentry);
	spentry = NULL;

	mutex_lock(&vmalloc_debug_lock);
	WRITE_ONCE(vmalloc_debug_enable, 0);
	registered = vmalloc_hooks_registered;
	vmalloc_hooks_registered = false;
	mutex_unlock(&vmalloc_debug_lock);

	if (registered) {
		unregister_trace_android_vh_show_stack_hash(show_stack_hash, NULL);
		unregister_trace_android_vh_save_vmalloc_stack(save_vmalloc_stack, NULL);
		tracepoint_synchronize_unregister();
	}
	ml_depot_destory();
	{
		unsigned long *ring;
		unsigned long flags;

		spin_lock_irqsave(&vm_stack_ring_lock, flags);
		xa_destroy(&vm_stack_xa);
		ring = vm_stack_ring;
		vm_stack_ring = NULL;
		vm_stack_ring_head = 0;
		spin_unlock_irqrestore(&vm_stack_ring_lock, flags);
		kvfree(ring);
	}
}
#endif /* _VMALLOC_DEBUG_ */
