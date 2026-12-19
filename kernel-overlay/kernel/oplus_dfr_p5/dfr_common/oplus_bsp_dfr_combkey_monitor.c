// SPDX-License-Identifier: GPL-2.0-only
/*
 * Read-only combination key (KEY_POWER + KEY_VOLUMEUP) long-press observer.
 * No raw partition writes, no forced panics/reboots.
 */
#define pr_fmt(fmt) "oplus_combkey_monitor: " fmt

#include <linux/atomic.h>
#include <linux/input.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/notifier.h>
#include <linux/workqueue.h>

#define CREATE_TRACE_POINTS
#include "combkey_trace.h"
#include "keyevent_handler.h"

#define CHECK_COMBKEY_LONG_PRESS_MS	6000
#define CHECK_PWRKEY_LONG_PRESS_MS	8000
#define SYSTEM_ID			20120
#define COMBKEY_DCS_TAG			"CriticalLog"
#define COMBKEY_DCS_EVENTID		"Theia"
#define PWRKEY_LONG_PRESS		"TheiaPwkLongPress"
#define COMBKEY_LONG_PRESS		"TheiaCombkeyLongPress"

static const unsigned int combkey_events[] = {
	KEY_POWER,
	KEY_VOLUMEUP,
};

static atomic_t pwrkey_down = ATOMIC_INIT(0);
static atomic_t volup_down = ATOMIC_INIT(0);
static atomic_t comb_pending = ATOMIC_INIT(0);
static atomic_t unloading = ATOMIC_INIT(0);
static atomic64_t pwrkey_press_count = ATOMIC64_INIT(0);
static atomic64_t volup_press_count = ATOMIC64_INIT(0);

static void combkey_long_press_fn(struct work_struct *work);
static void pwrkey_long_press_fn(struct work_struct *work);
static DECLARE_DELAYED_WORK(combkey_lp_work, combkey_long_press_fn);
static DECLARE_DELAYED_WORK(pwrkey_lp_work, pwrkey_long_press_fn);

static long combkey_now_ms(void)
{
	return ktime_to_ms(ktime_get_boottime());
}

static void combkey_long_press_fn(struct work_struct *work)
{
	if (atomic_read(&unloading))
		return;
	pr_info("KEY_POWER + KEY_VOLUMEUP long-press observed\n");
	trace_combkey_monitor(combkey_now_ms(), SYSTEM_ID, COMBKEY_DCS_TAG,
			      COMBKEY_DCS_EVENTID, COMBKEY_LONG_PRESS);
}

static void pwrkey_long_press_fn(struct work_struct *work)
{
	if (atomic_read(&unloading))
		return;
	pr_info("KEY_POWER long-press observed (count=%lld)\n",
		(long long)atomic64_read(&pwrkey_press_count));
	trace_combkey_monitor(combkey_now_ms(), SYSTEM_ID, COMBKEY_DCS_TAG,
			      COMBKEY_DCS_EVENTID, PWRKEY_LONG_PRESS);
}

static int combkey_nb_call(struct notifier_block *nb, unsigned long type, void *data)
{
	struct keyevent_notifier_param *param = data;
	bool pwk, vol;

	if (!param || atomic_read(&unloading))
		return NOTIFY_DONE;

	if (param->keycode == KEY_POWER) {
		if (param->down == 1) {
			atomic_set(&pwrkey_down, 1);
		} else if (param->down == 0) {
			atomic_set(&pwrkey_down, 0);
			atomic64_inc(&pwrkey_press_count);
		}
	} else if (param->keycode == KEY_VOLUMEUP) {
		if (param->down == 1) {
			atomic_set(&volup_down, 1);
		} else if (param->down == 0) {
			atomic_set(&volup_down, 0);
			atomic64_inc(&volup_press_count);
		}
	}

	pwk = !!atomic_read(&pwrkey_down);
	vol = !!atomic_read(&volup_down);

	if (pwk && vol) {
		if (atomic_cmpxchg(&comb_pending, 0, 1) == 0)
			schedule_delayed_work(&combkey_lp_work,
					      msecs_to_jiffies(CHECK_COMBKEY_LONG_PRESS_MS));
	} else if (atomic_cmpxchg(&comb_pending, 1, 0) == 1) {
		cancel_delayed_work(&combkey_lp_work);
	}

	if (pwk && !vol)
		mod_delayed_work(system_wq, &pwrkey_lp_work,
				 msecs_to_jiffies(CHECK_PWRKEY_LONG_PRESS_MS));
	else
		cancel_delayed_work(&pwrkey_lp_work);

	return NOTIFY_DONE;
}

static struct notifier_block combkey_nb = {
	.notifier_call = combkey_nb_call,
};

static int __init oplus_combkey_init(void)
{
	atomic_set(&unloading, 0);
	return keyevent_register_notifier(&combkey_nb, combkey_events,
					  ARRAY_SIZE(combkey_events));
}

static void __exit oplus_combkey_exit(void)
{
	atomic_set(&unloading, 1);
	keyevent_unregister_notifier(&combkey_nb, combkey_events,
				     ARRAY_SIZE(combkey_events));
	cancel_delayed_work_sync(&combkey_lp_work);
	cancel_delayed_work_sync(&pwrkey_lp_work);
}

module_init(oplus_combkey_init);
module_exit(oplus_combkey_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("OPlus read-only combkey long-press monitor (Marble 6.6)");
