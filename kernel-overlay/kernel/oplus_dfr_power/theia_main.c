// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPlus Theia monitor for Marble 6.6.165:
 * - Black-screen / bright-screen / powerkey stage monitor
 * - Real input handler tracking KEY_POWER and input timestamps
 * - SurfaceFlinger freeze heartbeat watchdog
 * - Marble M16T drm_panel event notifier integration
 * - /proc/{blackSwitch,brightSwitch,pwkMonitorParam,theiaPwkReport}
 * - /proc/theia/{status,sf_freeze,input_monitor,powerkey_count}
 * - /dev/theia_screen_monitor
 */
#define pr_fmt(fmt) "oplus_theia: " fmt

#include <drm/drm_panel.h>
#include <linux/atomic.h>
#include <linux/input.h>
#include <linux/ktime.h>
#include <linux/marble_mm_osvelte.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/poll.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/soc/qcom/panel_event_notifier.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/timer.h>
#include <linux/uaccess.h>
#include <linux/uidgid.h>
#include <linux/vmalloc.h>
#include <linux/wait.h>
#include <linux/workqueue.h>

#define CREATE_TRACE_POINTS
#include "theia_trace.h"
#include "theia_internal.h"

#define SYSTEM_ID			20120
#define PWKKEY_DCS_TAG			"CriticalLog"
#define PWKKEY_DCS_EVENTID		"Theia"
#define PWKKEY_BLACK_DCS_LOGTYPE	"black_screen_monitor"
#define PWKKEY_BRIGHT_DCS_LOGTYPE	"bright_screen_monitor"

#define THEIA_STATUS_INIT		1
#define THEIA_STATUS_INIT_FAIL		2
#define THEIA_STATUS_CHECK_ENABLE	4
#define THEIA_STATUS_CHECK_DISABLE	5
#define THEIA_STATUS_CHECK_DEBUG	6

#define DEFAULT_SCREEN_TIMEOUT_MS	20000
#define DEFAULT_SF_TIMEOUT_MS		15000
#define RECOVERY_TIMEOUT_MS		200000
#define RATE_LIMIT_MS			300000ULL
#define MAX_ERROR_COUNT			50
#define PANEL_RETRY_DELAY_MS		5000
#define PANEL_RETRY_COUNT		3

#define FLOW_SIZE			16
#define STAGE_BRIEF_SIZE		64
#define STAGE_TOTAL_SIZE		(FLOW_SIZE * STAGE_BRIEF_SIZE)

/* /dev/theia_screen_monitor ioctls */
#define THEIA_IOC_MAGIC			'T'
#define THEIA_IOC_SF_HEARTBEAT		_IO(THEIA_IOC_MAGIC, 1)
#define THEIA_IOC_CANCEL_BLACK		_IO(THEIA_IOC_MAGIC, 2)
#define THEIA_IOC_CANCEL_BRIGHT		_IO(THEIA_IOC_MAGIC, 3)
#define THEIA_IOC_SET_SF_TIMEOUT	_IOW(THEIA_IOC_MAGIC, 4, __u32)
#define THEIA_IOC_GET_STATUS		_IOR(THEIA_IOC_MAGIC, 5, __u32)

struct theia_screen_state {
	int is_panic;
	int status;
	int blank;
	int get_log;
	unsigned int timeout_ms;
	unsigned int error_count;
	char error_id[64];
	spinlock_t err_lock;
	struct timer_list timer;
	struct work_struct err_work;
};

static struct theia_screen_state g_black = {
	.is_panic = 0,
	.status = THEIA_STATUS_CHECK_ENABLE,
	.blank = DRM_PANEL_EVENT_BLANK,
	.get_log = 1,
	.timeout_ms = DEFAULT_SCREEN_TIMEOUT_MS,
	.error_id = "null",
	.err_lock = __SPIN_LOCK_UNLOCKED(g_black.err_lock),
};

static struct theia_screen_state g_bright = {
	.is_panic = 0,
	.status = THEIA_STATUS_CHECK_ENABLE,
	.blank = DRM_PANEL_EVENT_UNBLANK,
	.get_log = 1,
	.timeout_ms = DEFAULT_SCREEN_TIMEOUT_MS,
	.error_id = "null",
	.err_lock = __SPIN_LOCK_UNLOCKED(g_bright.err_lock),
};

static struct timer_list g_recovery_timer;
static struct timer_list g_sf_timer;
static struct delayed_work g_panel_work;
static int g_panel_retries = PANEL_RETRY_COUNT;
static struct drm_panel *g_active_panel;
static void *g_panel_cookie;

static DEFINE_SPINLOCK(stage_lock);
static char *flow_buf;
static int flow_index;
static bool timer_started;
static bool pwk_irq_flag;
static bool boot_completed;
static int systemserver_pid = -1;
static atomic64_t g_last_event_ms = ATOMIC64_INIT(0);
static atomic64_t g_last_abs_jiffies = ATOMIC64_INIT(0);

static atomic64_t g_pwk_press_cnt = ATOMIC64_INIT(0);
static atomic64_t g_pwk_release_cnt = ATOMIC64_INIT(0);
static atomic64_t g_input_event_cnt = ATOMIC64_INIT(0);
static atomic64_t g_last_input_ms = ATOMIC64_INIT(0);
static atomic64_t g_sf_hb_cnt = ATOMIC64_INIT(0);
static atomic64_t g_sf_freeze_cnt = ATOMIC64_INIT(0);
static atomic_t g_sf_enabled = ATOMIC_INIT(0);
static unsigned int g_sf_timeout_ms = DEFAULT_SF_TIMEOUT_MS;
static atomic_t g_pending_event = ATOMIC_INIT(0);
static DECLARE_WAIT_QUEUE_HEAD(g_event_wq);

static struct proc_dir_entry *p_black_switch;
static struct proc_dir_entry *p_bright_switch;
static struct proc_dir_entry *p_pwk_param;
static struct proc_dir_entry *p_pwk_report;
static struct proc_dir_entry *p_theia_dir;

static long theia_now_ms(void)
{
	return ktime_to_ms(ktime_get_boottime());
}

static void theia_record_stage(const char *stage)
{
	unsigned long flags;
	char *slot;

	if (!stage || !flow_buf)
		return;

	spin_lock_irqsave(&stage_lock, flags);
	slot = flow_buf + (flow_index % FLOW_SIZE) * STAGE_BRIEF_SIZE;
	strscpy(slot, stage, STAGE_BRIEF_SIZE);
	flow_index = (flow_index + 1) % FLOW_SIZE;
	spin_unlock_irqrestore(&stage_lock, flags);
}

static void theia_get_stages(char *out, size_t out_len)
{
	unsigned long flags;
	size_t pos = 0;
	int i;

	if (!out || !out_len)
		return;
	out[0] = '\0';
	if (!flow_buf)
		return;

	spin_lock_irqsave(&stage_lock, flags);
	for (i = 0; i < FLOW_SIZE; i++) {
		int idx = (flow_index + i) % FLOW_SIZE;
		const char *slot = flow_buf + idx * STAGE_BRIEF_SIZE;

		if (!slot[0])
			continue;
		pos += scnprintf(out + pos, out_len - pos, "%s%s",
				 pos ? "->" : "", slot);
		if (pos >= out_len - 1)
			break;
	}
	spin_unlock_irqrestore(&stage_lock, flags);
}

static void theia_notify_waiters(int event_code)
{
	atomic_set(&g_pending_event, event_code);
	wake_up_interruptible(&g_event_wq);
}

static void theia_emit_screen_event(bool is_black, struct theia_screen_state *st,
				    const char *err_id, unsigned int err_cnt)
{
	u64 now = ktime_to_ms(ktime_get());
	u64 prev = (u64)atomic64_read(&g_last_event_ms);
	char *stages, *logmap;

	if (prev && (now - prev) < RATE_LIMIT_MS)
		return;
	if (atomic64_cmpxchg(&g_last_event_ms, (s64)prev, (s64)now) != (s64)prev)
		return;

	stages = kzalloc(512, GFP_KERNEL);
	logmap = kzalloc(512, GFP_KERNEL);
	if (!stages || !logmap) {
		kfree(stages);
		kfree(logmap);
		return;
	}

	theia_get_stages(stages, 512);
	snprintf(logmap, 512,
		 "logmap{logType:%s;error_id:%s;error_count:%u;systemserver_pid:%d;stages:%s}",
		 is_black ? PWKKEY_BLACK_DCS_LOGTYPE : PWKKEY_BRIGHT_DCS_LOGTYPE,
		 err_id, err_cnt, systemserver_pid, stages);

	if (is_black)
		trace_black_screen_monitor(theia_now_ms(), SYSTEM_ID,
					   PWKKEY_DCS_TAG, PWKKEY_DCS_EVENTID,
					   PWKKEY_BLACK_DCS_LOGTYPE, err_id,
					   err_cnt, systemserver_pid, stages);
	else
		trace_bright_screen_monitor(theia_now_ms(), SYSTEM_ID,
					    PWKKEY_DCS_TAG, PWKKEY_DCS_EVENTID,
					    PWKKEY_BRIGHT_DCS_LOGTYPE, err_id,
					    err_cnt, systemserver_pid, stages);

	theia_send_event(is_black ? THEIA_EVENT_BLACK_SCREEN : THEIA_EVENT_BRIGHT_SCREEN,
			 st->get_log, systemserver_pid, logmap);
	theia_notify_waiters(is_black ? THEIA_EVENT_BLACK_SCREEN : THEIA_EVENT_BRIGHT_SCREEN);

	kfree(stages);
	kfree(logmap);
}

static void theia_screen_err_work(struct work_struct *work, bool is_black)
{
	struct theia_screen_state *st = container_of(work, struct theia_screen_state, err_work);
	struct timespec64 ts;
	char err_id[64];
	unsigned int err_cnt = 0;
	bool emit = false;
	unsigned long flags;

	ktime_get_real_ts64(&ts);
	spin_lock_irqsave(&st->err_lock, flags);
	if (st->error_count == 0) {
		snprintf(st->error_id, sizeof(st->error_id), "%d.%lld.%ld",
			 systemserver_pid, (long long)ts.tv_sec, ts.tv_nsec);
	}
	if (st->error_count < MAX_ERROR_COUNT) {
		st->error_count++;
		err_cnt = st->error_count;
		strscpy(err_id, st->error_id, sizeof(err_id));
		emit = true;
	}
	spin_unlock_irqrestore(&st->err_lock, flags);

	if (emit)
		theia_emit_screen_event(is_black, st, err_id, err_cnt);
	if (st->is_panic)
		mod_timer(&g_recovery_timer, jiffies + msecs_to_jiffies(RECOVERY_TIMEOUT_MS));

	theia_record_stage(is_black ? "BL_SCREEN_ERROR_HAPPEN" : "BR_SCREEN_ERROR_HAPPEN");
	WRITE_ONCE(timer_started, false);
}

static void black_err_work_fn(struct work_struct *work)
{
	theia_screen_err_work(work, true);
}

static void bright_err_work_fn(struct work_struct *work)
{
	theia_screen_err_work(work, false);
}

static void black_timer_cb(struct timer_list *t)
{
	if (g_black.status == THEIA_STATUS_CHECK_ENABLE ||
	    g_black.status == THEIA_STATUS_CHECK_DEBUG)
		schedule_work(&g_black.err_work);
}

static void bright_timer_cb(struct timer_list *t)
{
	if (g_bright.status == THEIA_STATUS_CHECK_ENABLE ||
	    g_bright.status == THEIA_STATUS_CHECK_DEBUG)
		schedule_work(&g_bright.err_work);
}

static void recovery_timer_cb(struct timer_list *t)
{
	pr_warn("recovery timer expired (panic disabled for Marble safety)\n");
	theia_send_event_atomic(THEIA_RECOVER_EVENT_PWK_SYSTEM_MONITOR, 0,
				"recovery_timer_expired");
}

static void sf_timer_cb(struct timer_list *t)
{
	if (!atomic_read(&g_sf_enabled))
		return;
	atomic64_inc(&g_sf_freeze_cnt);
	pr_warn("SurfaceFlinger freeze detected (timeout=%u ms)\n",
		READ_ONCE(g_sf_timeout_ms));
	theia_send_event_atomic(THEIA_EVENT_SF_FREEZE, 0, "sf_heartbeat_timeout");
	theia_notify_waiters(THEIA_EVENT_SF_FREEZE);
}

int black_screen_timer_restart(void)
{
	if (g_black.status != THEIA_STATUS_CHECK_ENABLE &&
	    g_black.status != THEIA_STATUS_CHECK_DEBUG)
		return g_black.status;
	if (!READ_ONCE(boot_completed))
		return -1;
	if (READ_ONCE(g_black.blank) != DRM_PANEL_EVENT_BLANK)
		return g_black.blank;

	mod_timer(&g_black.timer, jiffies + msecs_to_jiffies(g_black.timeout_ms));
	WRITE_ONCE(timer_started, true);
	theia_record_stage("POWERKEY_START_BL");
	return 0;
}
EXPORT_SYMBOL_GPL(black_screen_timer_restart);

int bright_screen_timer_restart(void)
{
	if (g_bright.status != THEIA_STATUS_CHECK_ENABLE &&
	    g_bright.status != THEIA_STATUS_CHECK_DEBUG)
		return g_bright.status;
	if (!READ_ONCE(boot_completed))
		return -1;
	if (READ_ONCE(g_bright.blank) != DRM_PANEL_EVENT_UNBLANK)
		return g_bright.blank;

	mod_timer(&g_bright.timer, jiffies + msecs_to_jiffies(g_bright.timeout_ms));
	WRITE_ONCE(timer_started, true);
	theia_record_stage("POWERKEY_START_BR");
	return 0;
}
EXPORT_SYMBOL_GPL(bright_screen_timer_restart);

void set_pwk_flag(bool enable)
{
	WRITE_ONCE(pwk_irq_flag, enable);
}
EXPORT_SYMBOL_GPL(set_pwk_flag);

static void cancel_screen_timer(struct theia_screen_state *st, const char *reason)
{
	unsigned long flags;

	timer_delete(&g_black.timer);
	timer_delete(&g_bright.timer);
	spin_lock_irqsave(&st->err_lock, flags);
	if (st->error_count) {
		st->error_count = 0;
		strscpy(st->error_id, "null", sizeof(st->error_id));
	}
	spin_unlock_irqrestore(&st->err_lock, flags);
	if (READ_ONCE(timer_started)) {
		theia_record_stage(reason);
		WRITE_ONCE(timer_started, false);
	}
}

/* Input handler for real KEY_POWER and input telemetry */
static void theia_input_event(struct input_handle *handle, unsigned int type,
			      unsigned int code, int value)
{
	unsigned long now_j = jiffies;
	unsigned long prev_j;

	atomic64_inc(&g_input_event_cnt);
	if (type == EV_KEY) {
		atomic64_set(&g_last_input_ms, theia_now_ms());
		if (code == KEY_POWER) {
			if (value == 1) {
				atomic64_inc(&g_pwk_press_cnt);
				theia_record_stage("KEY_POWER_DOWN");
				theia_notify_waiters(THEIA_EVENT_PWK_LIGHT_UP_MONITOR);
			} else if (value == 0) {
				atomic64_inc(&g_pwk_release_cnt);
				theia_record_stage("KEY_POWER_UP");
				if (READ_ONCE(g_black.blank) == DRM_PANEL_EVENT_BLANK)
					black_screen_timer_restart();
				else
					bright_screen_timer_restart();
			}
		}
		return;
	}

	/* Throttle boottime clock reads on high-rate EV_ABS touch streams. */
	prev_j = (unsigned long)atomic64_read(&g_last_abs_jiffies);
	if ((!prev_j || time_after(now_j, prev_j + HZ / 4)) &&
	    atomic64_cmpxchg(&g_last_abs_jiffies, (s64)prev_j, (s64)now_j) == (s64)prev_j)
		atomic64_set(&g_last_input_ms, theia_now_ms());
}

static int theia_input_connect(struct input_handler *handler,
			       struct input_dev *dev,
			       const struct input_device_id *id)
{
	struct input_handle *handle;
	int ret;

	handle = kzalloc(sizeof(*handle), GFP_KERNEL);
	if (!handle)
		return -ENOMEM;

	handle->dev = dev;
	handle->handler = handler;
	handle->name = "oplus_theia";

	ret = input_register_handle(handle);
	if (ret) {
		kfree(handle);
		return ret;
	}

	ret = input_open_device(handle);
	if (ret) {
		input_unregister_handle(handle);
		kfree(handle);
		return ret;
	}
	return 0;
}

static void theia_input_disconnect(struct input_handle *handle)
{
	input_close_device(handle);
	input_unregister_handle(handle);
	kfree(handle);
}

static const struct input_device_id theia_input_ids[] = {
	{
		.flags = INPUT_DEVICE_ID_MATCH_EVBIT | INPUT_DEVICE_ID_MATCH_KEYBIT,
		.evbit = { BIT_MASK(EV_KEY) },
		.keybit = { [BIT_WORD(KEY_POWER)] = BIT_MASK(KEY_POWER) },
	},
	{
		.flags = INPUT_DEVICE_ID_MATCH_EVBIT,
		.evbit = { BIT_MASK(EV_ABS) },
	},
	{ },
};

static struct input_handler theia_input_handler = {
	.event = theia_input_event,
	.connect = theia_input_connect,
	.disconnect = theia_input_disconnect,
	.name = "oplus_theia_input",
	.id_table = theia_input_ids,
};

/* Marble DRM panel lookup and notifier */
static void theia_panel_cb(enum panel_event_notifier_tag tag,
			   struct panel_event_notification *notif,
			   void *pvt_data)
{
	if (!notif)
		return;

	if (notif->notif_type == DRM_PANEL_EVENT_BLANK ||
	    notif->notif_type == DRM_PANEL_EVENT_BLANK_LP) {
		WRITE_ONCE(g_black.blank, DRM_PANEL_EVENT_BLANK);
		WRITE_ONCE(g_bright.blank, DRM_PANEL_EVENT_BLANK);
		cancel_screen_timer(&g_black, "PANEL_BLANK");
		if (!notif->notif_data.early_trigger)
			marble_osvelte_set_scene(MM_SCENE_DISPLAY_OFF, true);
	} else if (notif->notif_type == DRM_PANEL_EVENT_UNBLANK) {
		WRITE_ONCE(g_black.blank, DRM_PANEL_EVENT_UNBLANK);
		WRITE_ONCE(g_bright.blank, DRM_PANEL_EVENT_UNBLANK);
		cancel_screen_timer(&g_bright, "PANEL_UNBLANK");
		marble_osvelte_set_scene(MM_SCENE_DISPLAY_OFF, false);
	}
}

static struct drm_panel *find_panel_from_prop(struct device_node *np, const char *prop)
{
	struct device_node *pnode;
	struct drm_panel *panel;
	int i, count;

	count = of_count_phandle_with_args(np, prop, NULL);
	if (count <= 0)
		return NULL;

	for (i = 0; i < count; i++) {
		pnode = of_parse_phandle(np, prop, i);
		if (!pnode)
			continue;
		panel = of_drm_find_panel(pnode);
		of_node_put(pnode);
		if (!IS_ERR(panel))
			return panel;
	}
	return NULL;
}

static struct drm_panel *theia_find_active_panel(void)
{
	static const char *const panel_holders[] = {
		"thermal-screen",
		"charge-screen",
		"fingerprint-screen",
		"mi_thermal",
	};
	struct device_node *np;
	struct drm_panel *panel = NULL;
	size_t i;

	for (i = 0; i < ARRAY_SIZE(panel_holders); i++) {
		np = of_find_node_by_name(NULL, panel_holders[i]);
		if (!np)
			continue;
		panel = find_panel_from_prop(np, "panel");
		of_node_put(np);
		if (panel)
			return panel;
	}

	np = of_find_node_with_property(NULL, "qcom,display-panels");
	if (np) {
		panel = find_panel_from_prop(np, "qcom,display-panels");
		of_node_put(np);
		if (panel)
			return panel;
	}

	np = of_find_node_by_name(NULL, "oplus,dsi-display-dev");
	if (np) {
		panel = find_panel_from_prop(np, "oplus,dsi-panel-primary");
		of_node_put(np);
		if (panel)
			return panel;
	}

	/* Universal QCOM DSI panel fallback (only the probed panel is registered). */
	for_each_node_with_property(np, "qcom,mdss-dsi-panel-name") {
		panel = of_drm_find_panel(np);
		if (!IS_ERR(panel)) {
			of_node_put(np);
			return panel;
		}
	}
	return NULL;
}

static void panel_retry_work_fn(struct work_struct *work)
{
	void *cookie;

	g_active_panel = theia_find_active_panel();
	if (!g_active_panel) {
		if (g_panel_retries-- > 0)
			queue_delayed_work(system_power_efficient_wq, &g_panel_work,
					   msecs_to_jiffies(PANEL_RETRY_DELAY_MS));
		return;
	}

	cookie = panel_event_notifier_register(PANEL_EVENT_NOTIFICATION_PRIMARY,
					       PANEL_EVENT_NOTIFIER_CLIENT_OPLUS_THEIA,
					       g_active_panel,
					       theia_panel_cb, NULL);
	if (IS_ERR(cookie)) {
		pr_info("panel_event_notifier_register returned %ld (non-fatal)\n",
			PTR_ERR(cookie));
		g_active_panel = NULL;
		return;
	}
	g_panel_cookie = cookie;
	pr_info("attached to primary drm_panel notifier\n");
}

/* Procfs interfaces */
static ssize_t black_switch_write(struct file *file, const char __user *buf,
				  size_t count, loff_t *off)
{
	char kbuf[40], reason[64];
	size_t n = min_t(size_t, count, sizeof(kbuf) - 1);

	if (copy_from_user(kbuf, buf, n))
		return -EFAULT;
	kbuf[n] = '\0';
	snprintf(reason, sizeof(reason), "CANCELED_BL_%s", strim(kbuf));
	cancel_screen_timer(&g_black, reason);
	return count;
}

static int black_switch_show(struct seq_file *m, void *v)
{
	seq_printf(m, "status=%d error_count=%u\n", g_black.status, g_black.error_count);
	return 0;
}

static int black_switch_open(struct inode *i, struct file *f)
{
	return single_open(f, black_switch_show, NULL);
}

static const struct proc_ops black_switch_fops = {
	.proc_open	= black_switch_open,
	.proc_read	= seq_read,
	.proc_write	= black_switch_write,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static ssize_t bright_switch_write(struct file *file, const char __user *buf,
				   size_t count, loff_t *off)
{
	char kbuf[40], reason[64];
	size_t n = min_t(size_t, count, sizeof(kbuf) - 1);

	if (copy_from_user(kbuf, buf, n))
		return -EFAULT;
	kbuf[n] = '\0';
	snprintf(reason, sizeof(reason), "CANCELED_BR_%s", strim(kbuf));
	cancel_screen_timer(&g_bright, reason);
	return count;
}

static int bright_switch_show(struct seq_file *m, void *v)
{
	seq_printf(m, "status=%d error_count=%u\n", g_bright.status, g_bright.error_count);
	return 0;
}

static int bright_switch_open(struct inode *i, struct file *f)
{
	return single_open(f, bright_switch_show, NULL);
}

static const struct proc_ops bright_switch_fops = {
	.proc_open	= bright_switch_open,
	.proc_read	= seq_read,
	.proc_write	= bright_switch_write,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static int pwk_param_show(struct seq_file *m, void *v)
{
	seq_printf(m,
		   "status=%d timeout_ms=%u is_panic=%d get_log=%d systemserver_pid=%d boot_completed=%d\n",
		   g_black.status, g_black.timeout_ms, g_black.is_panic,
		   g_black.get_log, systemserver_pid, READ_ONCE(boot_completed));
	return 0;
}

static int pwk_param_open(struct inode *i, struct file *f)
{
	return single_open(f, pwk_param_show, NULL);
}

static void apply_param_kv(const char *key, const char *val)
{
	int iv;

	if (kstrtoint(val, 10, &iv))
		return;

	if (!strcmp(key, "state")) {
		WRITE_ONCE(g_black.status, iv);
		WRITE_ONCE(g_bright.status, iv);
	} else if (!strcmp(key, "timeout") && iv >= 1000 && iv <= 600000) {
		WRITE_ONCE(g_black.timeout_ms, (unsigned int)iv);
		WRITE_ONCE(g_bright.timeout_ms, (unsigned int)iv);
	} else if (!strcmp(key, "log")) {
		WRITE_ONCE(g_black.get_log, !!iv);
		WRITE_ONCE(g_bright.get_log, !!iv);
	} else if (!strcmp(key, "panic")) {
		WRITE_ONCE(g_black.is_panic, !!iv);
		WRITE_ONCE(g_bright.is_panic, !!iv);
	} else if (!strcmp(key, "systemserver_pid")) {
		WRITE_ONCE(systemserver_pid, iv);
	} else if (!strcmp(key, "boot-completed")) {
		timer_delete(&g_bright.timer);
		timer_delete(&g_black.timer);
		timer_delete(&g_recovery_timer);
		WRITE_ONCE(boot_completed, !!iv);
	} else if (!strcmp(key, "sf_timeout") && iv >= 1000 && iv <= 600000) {
		WRITE_ONCE(g_sf_timeout_ms, (unsigned int)iv);
	}
}

static ssize_t pwk_param_write(struct file *file, const char __user *buf,
			       size_t count, loff_t *off)
{
	char kbuf[256];
	char *p, *tok;
	size_t n = min_t(size_t, count, sizeof(kbuf) - 1);

	if (copy_from_user(kbuf, buf, n))
		return -EFAULT;
	kbuf[n] = '\0';

	p = kbuf;
	while ((tok = strsep(&p, ";\n")) != NULL) {
		char *key, *val;

		tok = strim(tok);
		if (!tok[0])
			continue;
		key = strsep(&tok, " =");
		if (!key || !tok)
			continue;
		val = strim(tok);
		if (val[0])
			apply_param_kv(key, val);
	}
	return count;
}

static const struct proc_ops pwk_param_fops = {
	.proc_open	= pwk_param_open,
	.proc_read	= seq_read,
	.proc_write	= pwk_param_write,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static int pwk_report_show(struct seq_file *m, void *v)
{
	char *stages = kzalloc(STAGE_TOTAL_SIZE + 64, GFP_KERNEL);

	if (!stages)
		return -ENOMEM;
	theia_get_stages(stages, STAGE_TOTAL_SIZE + 64);
	seq_printf(m, "%s\n", stages);
	kfree(stages);
	return 0;
}

static int pwk_report_open(struct inode *i, struct file *f)
{
	return single_open(f, pwk_report_show, NULL);
}

static ssize_t pwk_report_write(struct file *file, const char __user *buf,
				size_t count, loff_t *off)
{
	char kbuf[STAGE_BRIEF_SIZE];
	size_t n = min_t(size_t, count, sizeof(kbuf) - 1);

	if (copy_from_user(kbuf, buf, n))
		return -EFAULT;
	kbuf[n] = '\0';
	theia_record_stage(strim(kbuf));
	return count;
}

static const struct proc_ops pwk_report_fops = {
	.proc_open	= pwk_report_open,
	.proc_read	= seq_read,
	.proc_write	= pwk_report_write,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static int theia_status_show(struct seq_file *m, void *v)
{
	seq_printf(m,
		   "black_status=%d bright_status=%d blank=%d boot_completed=%d "
		   "panel_attached=%d display_off=%d "
		   "sf_enabled=%d sf_timeout_ms=%u sf_hb=%lld sf_freeze=%lld "
		   "pwk_press=%lld pwk_release=%lld input_events=%lld last_input_ms=%lld\n",
		   g_black.status, g_bright.status, READ_ONCE(g_black.blank),
		   READ_ONCE(boot_completed), READ_ONCE(g_panel_cookie) ? 1 : 0,
		   marble_osvelte_test_scene(MM_SCENE_DISPLAY_OFF) ? 1 : 0,
		   atomic_read(&g_sf_enabled),
		   READ_ONCE(g_sf_timeout_ms), (long long)atomic64_read(&g_sf_hb_cnt),
		   (long long)atomic64_read(&g_sf_freeze_cnt),
		   (long long)atomic64_read(&g_pwk_press_cnt),
		   (long long)atomic64_read(&g_pwk_release_cnt),
		   (long long)atomic64_read(&g_input_event_cnt),
		   (long long)atomic64_read(&g_last_input_ms));
	return 0;
}

static int sf_freeze_show(struct seq_file *m, void *v)
{
	seq_printf(m, "enabled=%d timeout_ms=%u heartbeat=%lld freeze_cnt=%lld\n",
		   atomic_read(&g_sf_enabled), READ_ONCE(g_sf_timeout_ms),
		   (long long)atomic64_read(&g_sf_hb_cnt),
		   (long long)atomic64_read(&g_sf_freeze_cnt));
	return 0;
}

static int sf_freeze_open(struct inode *i, struct file *f)
{
	return single_open(f, sf_freeze_show, NULL);
}

static ssize_t sf_freeze_write(struct file *file, const char __user *buf,
			       size_t count, loff_t *off)
{
	char kbuf[32];
	unsigned int val;
	size_t n = min_t(size_t, count, sizeof(kbuf) - 1);

	if (copy_from_user(kbuf, buf, n))
		return -EFAULT;
	kbuf[n] = '\0';

	if (!strcmp(strim(kbuf), "hb") || !strcmp(strim(kbuf), "kick")) {
		atomic64_inc(&g_sf_hb_cnt);
		if (atomic_read(&g_sf_enabled))
			mod_timer(&g_sf_timer,
				  jiffies + msecs_to_jiffies(READ_ONCE(g_sf_timeout_ms)));
		return count;
	}
	if (!kstrtouint(strim(kbuf), 10, &val)) {
		if (val == 0) {
			atomic_set(&g_sf_enabled, 0);
			timer_delete(&g_sf_timer);
		} else {
			atomic_set(&g_sf_enabled, 1);
			if (val >= 1000)
				WRITE_ONCE(g_sf_timeout_ms, min_t(unsigned int, val, 600000));
			mod_timer(&g_sf_timer,
				  jiffies + msecs_to_jiffies(READ_ONCE(g_sf_timeout_ms)));
		}
		return count;
	}
	return -EINVAL;
}

static const struct proc_ops sf_freeze_fops = {
	.proc_open	= sf_freeze_open,
	.proc_read	= seq_read,
	.proc_write	= sf_freeze_write,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static int input_monitor_show(struct seq_file *m, void *v)
{
	seq_printf(m, "events=%lld last_input_ms=%lld\n",
		   (long long)atomic64_read(&g_input_event_cnt),
		   (long long)atomic64_read(&g_last_input_ms));
	return 0;
}

static int pwk_count_show(struct seq_file *m, void *v)
{
	seq_printf(m, "press=%lld release=%lld\n",
		   (long long)atomic64_read(&g_pwk_press_cnt),
		   (long long)atomic64_read(&g_pwk_release_cnt));
	return 0;
}

/* /dev/theia_screen_monitor miscdevice */
static ssize_t theia_dev_read(struct file *file, char __user *buf,
			      size_t count, loff_t *ppos)
{
	char out[128];
	int len, ev;

	ev = atomic_read(&g_pending_event);
	len = scnprintf(out, sizeof(out),
			"event=%d blank=%d sf_freeze=%lld pwk_press=%lld\n",
			ev, READ_ONCE(g_black.blank),
			(long long)atomic64_read(&g_sf_freeze_cnt),
			(long long)atomic64_read(&g_pwk_press_cnt));
	if (count < (size_t)len)
		return -EINVAL;
	if (ev) {
		ev = atomic_xchg(&g_pending_event, 0);
		len = scnprintf(out, sizeof(out),
				"event=%d blank=%d sf_freeze=%lld pwk_press=%lld\n",
				ev, READ_ONCE(g_black.blank),
				(long long)atomic64_read(&g_sf_freeze_cnt),
				(long long)atomic64_read(&g_pwk_press_cnt));
		if (count < (size_t)len) {
			atomic_cmpxchg(&g_pending_event, 0, ev);
			return -EINVAL;
		}
	}
	if (copy_to_user(buf, out, len)) {
		if (ev)
			atomic_cmpxchg(&g_pending_event, 0, ev);
		return -EFAULT;
	}
	return len;
}

static ssize_t theia_dev_write(struct file *file, const char __user *buf,
			       size_t count, loff_t *ppos)
{
	char kbuf[64], *s;
	size_t n = min_t(size_t, count, sizeof(kbuf) - 1);

	if (copy_from_user(kbuf, buf, n))
		return -EFAULT;
	kbuf[n] = '\0';
	s = strim(kbuf);

	if (!strcmp(s, "sf_hb")) {
		atomic64_inc(&g_sf_hb_cnt);
		if (atomic_read(&g_sf_enabled))
			mod_timer(&g_sf_timer,
				  jiffies + msecs_to_jiffies(READ_ONCE(g_sf_timeout_ms)));
	} else if (!strcmp(s, "cancel_bl")) {
		cancel_screen_timer(&g_black, "DEV_CANCEL_BL");
	} else if (!strcmp(s, "cancel_br")) {
		cancel_screen_timer(&g_bright, "DEV_CANCEL_BR");
	} else {
		theia_record_stage(s);
	}
	return count;
}

static __poll_t theia_dev_poll(struct file *file, poll_table *wait)
{
	poll_wait(file, &g_event_wq, wait);
	if (atomic_read(&g_pending_event))
		return EPOLLIN | EPOLLRDNORM;
	return 0;
}

static long theia_dev_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	__u32 val;

	switch (cmd) {
	case THEIA_IOC_SF_HEARTBEAT:
		atomic64_inc(&g_sf_hb_cnt);
		if (atomic_read(&g_sf_enabled))
			mod_timer(&g_sf_timer,
				  jiffies + msecs_to_jiffies(READ_ONCE(g_sf_timeout_ms)));
		return 0;
	case THEIA_IOC_CANCEL_BLACK:
		cancel_screen_timer(&g_black, "IOCTL_CANCEL_BL");
		return 0;
	case THEIA_IOC_CANCEL_BRIGHT:
		cancel_screen_timer(&g_bright, "IOCTL_CANCEL_BR");
		return 0;
	case THEIA_IOC_SET_SF_TIMEOUT:
		if (copy_from_user(&val, (void __user *)arg, sizeof(val)))
			return -EFAULT;
		if (val < 1000 || val > 600000)
			return -EINVAL;
		WRITE_ONCE(g_sf_timeout_ms, val);
		return 0;
	case THEIA_IOC_GET_STATUS:
		val = (u32)(READ_ONCE(g_black.status) & 0xff) |
		      ((u32)(READ_ONCE(g_black.blank) & 0xff) << 8) |
		      ((u32)(atomic_read(&g_sf_enabled) ? 1 : 0) << 16);
		if (copy_to_user((void __user *)arg, &val, sizeof(val)))
			return -EFAULT;
		return 0;
	default:
		return -ENOTTY;
	}
}

static const struct file_operations theia_dev_fops = {
	.owner		= THIS_MODULE,
	.read		= theia_dev_read,
	.write		= theia_dev_write,
	.poll		= theia_dev_poll,
	.unlocked_ioctl	= theia_dev_ioctl,
	.compat_ioctl	= compat_ptr_ioctl,
	.llseek		= no_llseek,
};

static struct miscdevice theia_miscdev = {
	.minor	= MISC_DYNAMIC_MINOR,
	.name	= "theia_screen_monitor",
	.fops	= &theia_dev_fops,
	.mode	= 0660,
};

static void set_system_owner(struct proc_dir_entry *e)
{
	if (e)
		proc_set_user(e, GLOBAL_ROOT_UID, KGIDT_INIT(1000));
}

static int __init oplus_theia_init(void)
{
	int ret;

	flow_buf = vzalloc(STAGE_TOTAL_SIZE);
	if (!flow_buf)
		return -ENOMEM;

	ret = theia_kevent_init();
	if (ret)
		goto err_flow;

	INIT_WORK(&g_black.err_work, black_err_work_fn);
	INIT_WORK(&g_bright.err_work, bright_err_work_fn);
	INIT_DEFERRABLE_WORK(&g_panel_work, panel_retry_work_fn);
	timer_setup(&g_black.timer, black_timer_cb, TIMER_DEFERRABLE);
	timer_setup(&g_bright.timer, bright_timer_cb, TIMER_DEFERRABLE);
	timer_setup(&g_recovery_timer, recovery_timer_cb, TIMER_DEFERRABLE);
	timer_setup(&g_sf_timer, sf_timer_cb, TIMER_DEFERRABLE);

	ret = input_register_handler(&theia_input_handler);
	if (ret)
		goto err_kevent;

	ret = misc_register(&theia_miscdev);
	if (ret)
		goto err_input;

	p_black_switch = proc_create("blackSwitch", 0660, NULL, &black_switch_fops);
	p_bright_switch = proc_create("brightSwitch", 0660, NULL, &bright_switch_fops);
	p_pwk_param = proc_create("pwkMonitorParam", 0660, NULL, &pwk_param_fops);
	p_pwk_report = proc_create("theiaPwkReport", 0660, NULL, &pwk_report_fops);
	set_system_owner(p_black_switch);
	set_system_owner(p_bright_switch);
	set_system_owner(p_pwk_param);
	set_system_owner(p_pwk_report);

	p_theia_dir = proc_mkdir("theia", NULL);
	if (p_theia_dir) {
		set_system_owner(proc_create_single("status", 0440, p_theia_dir,
						    theia_status_show));
		set_system_owner(proc_create("sf_freeze", 0660, p_theia_dir,
					     &sf_freeze_fops));
		set_system_owner(proc_create_single("input_monitor", 0440, p_theia_dir,
						    input_monitor_show));
		set_system_owner(proc_create_single("powerkey_count", 0440, p_theia_dir,
						    pwk_count_show));
	}

	queue_delayed_work(system_power_efficient_wq, &g_panel_work,
			   msecs_to_jiffies(PANEL_RETRY_DELAY_MS));
	pr_info("initialized (Marble 6.6 safe mode)\n");
	return 0;

err_input:
	input_unregister_handler(&theia_input_handler);
err_kevent:
	theia_kevent_exit();
err_flow:
	vfree(flow_buf);
	flow_buf = NULL;
	return ret;
}

static void __exit oplus_theia_exit(void)
{
	proc_remove(p_theia_dir);
	proc_remove(p_pwk_report);
	proc_remove(p_pwk_param);
	proc_remove(p_bright_switch);
	proc_remove(p_black_switch);
	p_theia_dir = NULL;
	p_pwk_report = NULL;
	p_pwk_param = NULL;
	p_bright_switch = NULL;
	p_black_switch = NULL;

	misc_deregister(&theia_miscdev);
	input_unregister_handler(&theia_input_handler);

	cancel_delayed_work_sync(&g_panel_work);
	if (g_panel_cookie) {
		panel_event_notifier_unregister_sync(g_panel_cookie);
		g_panel_cookie = NULL;
	}
	g_active_panel = NULL;
	marble_osvelte_set_scene(MM_SCENE_DISPLAY_OFF, false);

	timer_delete_sync(&g_sf_timer);
	timer_delete_sync(&g_bright.timer);
	timer_delete_sync(&g_black.timer);
	cancel_work_sync(&g_bright.err_work);
	cancel_work_sync(&g_black.err_work);
	timer_delete_sync(&g_recovery_timer);

	theia_kevent_exit();
	vfree(flow_buf);
	flow_buf = NULL;
	pr_info("exited\n");
}

module_init(oplus_theia_init);
module_exit(oplus_theia_exit);

MODULE_SOFTDEP("pre: panel_event_notifier oplus_bsp_mm_osvelte");
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("OPlus Theia screen, powerkey, input and SF freeze monitor");
