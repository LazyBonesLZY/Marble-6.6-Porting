// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPlus enhanced QCOM watchdog diagnostic helpers.
 * Merged from vendor dfr/qcom/qcom_watchdog and boot/qcom_watchdog for
 * Linux 6.6 using only exported kernel APIs (no irq/internals.h, no BUG_ON).
 */

#define pr_fmt(fmt) "[OPLUS_WD] " fmt

#include <linux/atomic.h>
#include <linux/cpumask.h>
#include <linux/irqnr.h>
#include <linux/kernel.h>
#include <linux/kernel_stat.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/rtc.h>
#include <linux/sched.h>
#include <linux/sched/debug.h>
#include <linux/spinlock.h>
#include <linux/timekeeping.h>

#include "qcom_wdog_internal.h"

#define IRQ_MAX_RECORD_NUM	10
#define MASK_SIZE		32
#define MIN_IRQ_SLOTS		1200U
#define MAX_IRQ_SLOTS		4096U

struct oplus_irq_counter {
	unsigned int all_irqs_last;
	unsigned int all_irqs_delta;
	unsigned int max_irqs;
	unsigned int *irqs_last;
	unsigned int *irqs_delta;
};

static DEFINE_RAW_SPINLOCK(wd_irq_lock);
static struct oplus_irq_counter o_irq_counter;
static int irqno_sort[IRQ_MAX_RECORD_NUM];

static atomic_t oplus_print_utc_cnt = ATOMIC_INIT(0);

static void update_irq_counter_locked(void)
{
	unsigned int all_count = 0;
	unsigned int limit;
	int n;

	if (!o_irq_counter.irqs_delta || !o_irq_counter.irqs_last)
		return;

	limit = min_t(unsigned int, nr_irqs, o_irq_counter.max_irqs);
	for (n = 0; n < (int)limit; n++) {
		unsigned int irq_count = kstat_irqs_usr(n);

		if (!irq_count) {
			o_irq_counter.irqs_delta[n] = 0;
			o_irq_counter.irqs_last[n] = 0;
			continue;
		}

		if (irq_count <= o_irq_counter.irqs_last[n])
			o_irq_counter.irqs_delta[n] = 0;
		else
			o_irq_counter.irqs_delta[n] = irq_count - o_irq_counter.irqs_last[n];

		o_irq_counter.irqs_last[n] = irq_count;
		all_count += irq_count;
	}

	o_irq_counter.all_irqs_delta = all_count - o_irq_counter.all_irqs_last;
	o_irq_counter.all_irqs_last = all_count;
}

static void insert_irqno(int no, int i, int size)
{
	int n;

	for (n = size - 1; n > i; n--)
		irqno_sort[n] = irqno_sort[n - 1];
	irqno_sort[i] = no;
}

static void sort_irqs_delta_locked(void)
{
	unsigned int limit;
	int irq;
	int i;

	for (i = 0; i < IRQ_MAX_RECORD_NUM; i++)
		irqno_sort[i] = -1;

	if (!o_irq_counter.irqs_delta)
		return;

	limit = min_t(unsigned int, nr_irqs, o_irq_counter.max_irqs);
	for (irq = 0; irq < (int)limit; irq++) {
		unsigned int delta = o_irq_counter.irqs_delta[irq];

		if (!delta)
			continue;

		for (i = 0; i < IRQ_MAX_RECORD_NUM; i++) {
			if (irqno_sort[i] == -1 ||
			    delta > o_irq_counter.irqs_delta[irqno_sort[i]]) {
				insert_irqno(irq, i, IRQ_MAX_RECORD_NUM);
				break;
			}
		}
	}
}

static unsigned int delta_at(int idx)
{
	int irq = irqno_sort[idx];

	if (irq < 0 || (unsigned int)irq >= o_irq_counter.max_irqs ||
	    !o_irq_counter.irqs_delta)
		return 0;

	return o_irq_counter.irqs_delta[irq];
}

static void snapshot_top10_irqs_locked(int out_irq[IRQ_MAX_RECORD_NUM],
				       unsigned int out_delta[IRQ_MAX_RECORD_NUM],
				       unsigned int *out_total)
{
	int i;

	sort_irqs_delta_locked();
	for (i = 0; i < IRQ_MAX_RECORD_NUM; i++) {
		out_irq[i] = irqno_sort[i];
		out_delta[i] = delta_at(i);
	}
	*out_total = o_irq_counter.all_irqs_delta;
}

void oplus_dump_cpu_online_smp_call(void)
{
	char alive_mask_buf[MASK_SIZE];

	scnprintf(alive_mask_buf, sizeof(alive_mask_buf), "%*pb1",
		  cpumask_pr_args(cpu_online_mask));
	pr_info("cpu avail mask %s\n", alive_mask_buf);
	pr_info("last smp_call_function_{any,many}: unavailable (no 6.6 hook)\n");
}
EXPORT_SYMBOL(oplus_dump_cpu_online_smp_call);

void oplus_get_cpu_ping_mask(cpumask_t *pmask, int *cpu_idle_pc_state)
{
	unsigned long flags;
	unsigned int total_delta;
	int cpu;

	if (!pmask)
		return;

	raw_spin_lock_irqsave(&wd_irq_lock, flags);
	update_irq_counter_locked();
	total_delta = o_irq_counter.all_irqs_delta;
	raw_spin_unlock_irqrestore(&wd_irq_lock, flags);

	cpumask_copy(pmask, cpu_online_mask);
	if (cpu_idle_pc_state) {
		for_each_cpu(cpu, cpu_online_mask) {
			if (cpu_idle_pc_state[cpu])
				cpumask_clear_cpu(cpu, pmask);
		}
	}

	pr_info("[wdog_util]cpu avail mask: 0x%lx; ping mask: 0x%lx; irqs since last: %u\n",
		*cpumask_bits(cpu_online_mask), *cpumask_bits(pmask), total_delta);
}
EXPORT_SYMBOL(oplus_get_cpu_ping_mask);

void oplus_dump_wdog_cpu(struct task_struct *w_task)
{
	int top_irq[IRQ_MAX_RECORD_NUM];
	unsigned int top_delta[IRQ_MAX_RECORD_NUM];
	unsigned int total_delta = 0;
	unsigned long flags;
	bool wdog_busy;
	int work_cpu;

	raw_spin_lock_irqsave(&wd_irq_lock, flags);
	update_irq_counter_locked();
	snapshot_top10_irqs_locked(top_irq, top_delta, &total_delta);
	raw_spin_unlock_irqrestore(&wd_irq_lock, flags);

	pr_info("Top10 irqs since last: %d:%u; %d:%u; %d:%u; %d:%u; %d:%u; %d:%u; %d:%u; %d:%u; %d:%u; %d:%u; Total: %u\n",
		top_irq[0], top_delta[0], top_irq[1], top_delta[1],
		top_irq[2], top_delta[2], top_irq[3], top_delta[3],
		top_irq[4], top_delta[4], top_irq[5], top_delta[5],
		top_irq[6], top_delta[6], top_irq[7], top_delta[7],
		top_irq[8], top_delta[8], top_irq[9], top_delta[9],
		total_delta);

	if (!w_task)
		return;

	work_cpu = task_cpu(w_task);
	wdog_busy = (READ_ONCE(w_task->__state) == TASK_RUNNING);
	pr_warn("Watchdog work is %s at CPU(%d)\n",
		wdog_busy ? "running" : "pending", work_cpu);
}
EXPORT_SYMBOL(oplus_dump_wdog_cpu);

/*
 * Log UTC timestamp periodically (every 4th invocation, matching vendor
 * watchdog pet cadence).
 */
void oplus_show_utc_time(void)
{
	struct timespec64 ts64;
	struct rtc_time tm;
	int cnt;

	cnt = atomic_inc_return(&oplus_print_utc_cnt);
	if (cnt < 4)
		return;
	atomic_set(&oplus_print_utc_cnt, 0);

	ktime_get_real_ts64(&ts64);
	rtc_time64_to_tm(ts64.tv_sec, &tm);

	pr_warn("!@WatchDog: %d-%02d-%02d %02d:%02d:%02d.%09lu UTC\n",
		tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
		tm.tm_hour, tm.tm_min, tm.tm_sec, (unsigned long)ts64.tv_nsec);
}
EXPORT_SYMBOL(oplus_show_utc_time);

int oplus_enhance_wdog_init(void)
{
	unsigned int slots;
	unsigned int *last;
	unsigned int *delta;
	unsigned long flags;

	slots = clamp_t(unsigned int, nr_irqs, MIN_IRQ_SLOTS, MAX_IRQ_SLOTS);
	last = kvcalloc(slots, sizeof(*last), GFP_KERNEL);
	if (!last)
		return -ENOMEM;

	delta = kvcalloc(slots, sizeof(*delta), GFP_KERNEL);
	if (!delta) {
		kvfree(last);
		return -ENOMEM;
	}

	raw_spin_lock_irqsave(&wd_irq_lock, flags);
	o_irq_counter.irqs_last = last;
	o_irq_counter.irqs_delta = delta;
	o_irq_counter.max_irqs = slots;
	o_irq_counter.all_irqs_last = 0;
	o_irq_counter.all_irqs_delta = 0;
	raw_spin_unlock_irqrestore(&wd_irq_lock, flags);

	pr_info("enhanced watchdog helpers initialized (irq_slots=%u)\n", slots);
	return 0;
}

void oplus_enhance_wdog_exit(void)
{
	unsigned long flags;
	unsigned int *last;
	unsigned int *delta;

	raw_spin_lock_irqsave(&wd_irq_lock, flags);
	last = o_irq_counter.irqs_last;
	delta = o_irq_counter.irqs_delta;
	o_irq_counter.irqs_last = NULL;
	o_irq_counter.irqs_delta = NULL;
	o_irq_counter.max_irqs = 0;
	raw_spin_unlock_irqrestore(&wd_irq_lock, flags);

	kvfree(last);
	kvfree(delta);
}
