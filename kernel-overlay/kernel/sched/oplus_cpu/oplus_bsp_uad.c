// SPDX-License-Identifier: GPL-2.0-only
/*
 * Marble ColorOS UAD control plane (/proc/oplus_cpu/ua_ctrl).
 * Integrates with oplus_bsp_frame_boost.ko (fbg_ua_get_util_info /
 * fbg_ua_notify_status) and oplus_bsp_sched_assist (marble_sa audio state).
 * Reads real Marble SM7475 4+3+1 (0-3 / 4-6 / 7) OPPs and Energy Model
 * dynamically at runtime; zero hardcoded SM8850 tables.
 */
#include <linux/bitops.h>
#include <linux/capability.h>
#include <linux/compat.h>
#include <linux/cpu.h>
#include <linux/cpufreq.h>
#include <linux/cred.h>
#include <linux/energy_model.h>
#include <linux/input.h>
#include <linux/ioctl.h>
#include <linux/marble_sa.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pm_opp.h>
#include <linux/proc_fs.h>
#include <linux/sched/topology.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/uaccess.h>
#include <linux/units.h>

enum cpu_ioctrl_cmd {
	SET_UA_STATUS = 1,
	GET_UTIL_INFO,
	CPU_CTRL_CMD_MAX,
};

enum ua_status {
	UA_AUDIO_ON = 0,
	UA_AUDIO_OFF,
	UA_AUDIO_UREGNT,
	UA_MAX_STATUS,
};

struct ua_info_data {
	int status;
	unsigned long frame_prev_util_scale;
	unsigned long frame_curr_util_scale;
};

#define CPU_CTRL_MAGIC		'o'
#define CPU_CTRL_SET_UA_STATUS	_IOWR(CPU_CTRL_MAGIC, SET_UA_STATUS, struct ua_info_data)
#define CPU_CTRL_GET_UTIL_INFO	_IOR(CPU_CTRL_MAGIC, GET_UTIL_INFO, struct ua_info_data)
#ifdef CONFIG_COMPAT
#define CPU_CTRL_SET_UA_STATUS32 _IOWR(CPU_CTRL_MAGIC, SET_UA_STATUS, u32[3])
#define CPU_CTRL_GET_UTIL_INFO32 _IOR(CPU_CTRL_MAGIC, GET_UTIL_INFO, u32[3])
#endif

static DEFINE_MUTEX(uad_lock);
static unsigned long g_ua_status;
static unsigned long uad_last_prev_util;
static unsigned long uad_last_curr_util;
static u64 uad_set_cnt;
static u64 uad_get_cnt;

static DEFINE_SPINLOCK(uad_touch_lock);
static int uad_touch_state;
static u64 uad_touch_events;
static bool uad_input_registered;

static struct proc_dir_entry *uad_dir;
static struct proc_dir_entry *uad_ctrl_entry;
static struct proc_dir_entry *uad_status_entry;
static struct proc_dir_entry *uad_touch_entry;
static struct proc_dir_entry *uad_opp_entry;
static struct proc_dir_entry *uag_dir;
static struct proc_dir_entry *uag_cap_entry;
static struct proc_dir_entry *uag_game_entry;
static struct proc_dir_entry *uag_tl_entry;
static u32 uag_game_scene;

bool oplus_uad_is_game_scene(void);

bool oplus_uad_is_game_scene(void)
{
	return READ_ONCE(uag_game_scene) != 0;
}
EXPORT_SYMBOL_GPL(oplus_uad_is_game_scene);

static bool uad_set_privileged(void)
{
	kuid_t uid = current_uid();

	return uid_eq(uid, GLOBAL_ROOT_UID) ||
	       uid_eq(uid, KUIDT_INIT(1000)) ||
	       uid_eq(uid, KUIDT_INIT(1041)) ||
	       capable(CAP_SYS_NICE);
}

static long uad_set_status(void __user *uarg, bool compat)
{
	struct ua_info_data info = {};
	int ret;

	if (!uad_set_privileged())
		return -EPERM;
	if (compat) {
		u32 in32[3] = {};

		if (copy_from_user(in32, uarg, sizeof(in32)))
			return -EFAULT;
		info.status = (int)in32[0];
	} else if (copy_from_user(&info, uarg, sizeof(info))) {
		return -EFAULT;
	}
	if (info.status < 0 || info.status >= UA_MAX_STATUS)
		return -EINVAL;

	mutex_lock(&uad_lock);
	if (info.status == UA_AUDIO_OFF) {
		clear_bit(UA_AUDIO_ON, &g_ua_status);
		clear_bit(UA_AUDIO_UREGNT, &g_ua_status);
		set_bit(UA_AUDIO_OFF, &g_ua_status);
	} else {
		clear_bit(UA_AUDIO_OFF, &g_ua_status);
		set_bit(info.status, &g_ua_status);
	}
	uad_set_cnt++;
	mutex_unlock(&uad_lock);

	ret = fbg_ua_notify_status(info.status);
	if (ret)
		return ret;

	info.frame_prev_util_scale = READ_ONCE(uad_last_prev_util);
	info.frame_curr_util_scale = READ_ONCE(uad_last_curr_util);
	if (compat) {
		u32 out32[3] = {
			(u32)info.status,
			(u32)info.frame_prev_util_scale,
			(u32)info.frame_curr_util_scale,
		};

		return copy_to_user(uarg, out32, sizeof(out32)) ? -EFAULT : 0;
	}
	return copy_to_user(uarg, &info, sizeof(info)) ? -EFAULT : 0;
}

static long uad_get_util(void __user *uarg, bool compat)
{
	struct ua_info_data info = {};
	unsigned long prev = 0, curr = 0;
	int ret;

	if (!uad_set_privileged())
		return -EPERM;
	if (get_user(info.status, (int __user *)uarg))
		return -EFAULT;
	ret = fbg_ua_get_util_info(&prev, &curr);
	if (ret)
		return ret;

	mutex_lock(&uad_lock);
	uad_last_prev_util = prev;
	uad_last_curr_util = curr;
	uad_get_cnt++;
	mutex_unlock(&uad_lock);

	info.frame_prev_util_scale = prev;
	info.frame_curr_util_scale = curr;
	if (compat) {
		u32 out32[3] = { (u32)info.status, (u32)prev, (u32)curr };

		return copy_to_user(uarg, out32, sizeof(out32)) ? -EFAULT : 0;
	}
	return copy_to_user(uarg, &info, sizeof(info)) ? -EFAULT : 0;
}

static long uad_dispatch(unsigned int cmd, void __user *uarg, bool compat)
{
	if (!uarg)
		return -EFAULT;
	if (_IOC_TYPE(cmd) != CPU_CTRL_MAGIC || _IOC_NR(cmd) >= CPU_CTRL_CMD_MAX)
		return -ENOTTY;
	switch (cmd) {
	case CPU_CTRL_SET_UA_STATUS:
		return uad_set_status(uarg, compat);
	case CPU_CTRL_GET_UTIL_INFO:
		return uad_get_util(uarg, compat);
	default:
		return -ENOTTY;
	}
}

static long uad_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	return uad_dispatch(cmd, (void __user *)arg, false);
}

#ifdef CONFIG_COMPAT
static long uad_compat_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	switch (cmd) {
	case CPU_CTRL_SET_UA_STATUS32:
		cmd = CPU_CTRL_SET_UA_STATUS;
		break;
	case CPU_CTRL_GET_UTIL_INFO32:
		cmd = CPU_CTRL_GET_UTIL_INFO;
		break;
	case CPU_CTRL_SET_UA_STATUS:
	case CPU_CTRL_GET_UTIL_INFO:
		return -ENOTTY;
	default:
		return -ENOTTY;
	}
	return uad_dispatch(cmd, compat_ptr(arg), true);
}
#endif

static const struct proc_ops uad_ctrl_ops = {
	.proc_ioctl = uad_ioctl,
#ifdef CONFIG_COMPAT
	.proc_compat_ioctl = uad_compat_ioctl,
#endif
	.proc_lseek = default_llseek,
};

static void uad_input_event(struct input_handle *handle,
			    unsigned int type, unsigned int code, int value)
{
	unsigned long flags;

	if (type == EV_KEY && code == BTN_TOUCH && (value == 0 || value == 1)) {
		spin_lock_irqsave(&uad_touch_lock, flags);
		uad_touch_state = value;
		uad_touch_events++;
		spin_unlock_irqrestore(&uad_touch_lock, flags);
	}
}

static bool uad_input_match(struct input_handler *handler, struct input_dev *dev)
{
	if (!dev || !dev->name)
		return false;
	/* Marble uses Goodix GT9916S named "goodix_ts". */
	return !strncmp(dev->name, "goodix_ts", 9) ||
	       !strncmp(dev->name, "touchpanel", 10);
}

static int uad_input_connect(struct input_handler *handler,
			     struct input_dev *dev,
			     const struct input_device_id *id)
{
	struct input_handle *handle;
	int err;

	handle = kzalloc(sizeof(*handle), GFP_KERNEL);
	if (!handle)
		return -ENOMEM;
	handle->dev = dev;
	handle->handler = handler;
	handle->name = "oplus_uad_touch";

	err = input_register_handle(handle);
	if (err)
		goto err_free;
	err = input_open_device(handle);
	if (err)
		goto err_unreg;
	return 0;
err_unreg:
	input_unregister_handle(handle);
err_free:
	kfree(handle);
	return err;
}

static void uad_input_disconnect(struct input_handle *handle)
{
	input_close_device(handle);
	input_unregister_handle(handle);
	kfree(handle);
}

static const struct input_device_id uad_touch_ids[] = {
	{
		.flags = INPUT_DEVICE_ID_MATCH_EVBIT | INPUT_DEVICE_ID_MATCH_ABSBIT,
		.evbit = { BIT_MASK(EV_ABS) },
		.absbit = {
			[BIT_WORD(ABS_MT_POSITION_X)] =
				BIT_MASK(ABS_MT_POSITION_X) | BIT_MASK(ABS_MT_POSITION_Y),
		},
	},
	{},
};

static struct input_handler uad_touch_handler = {
	.event = uad_input_event,
	.match = uad_input_match,
	.connect = uad_input_connect,
	.disconnect = uad_input_disconnect,
	.name = "oplus_uad_touch",
	.id_table = uad_touch_ids,
};

static int uad_status_show(struct seq_file *m, void *unused)
{
	unsigned long bits, prev, curr, flags;
	int touch;
	u64 tevents, scnt, gcnt;

	mutex_lock(&uad_lock);
	bits = g_ua_status;
	prev = uad_last_prev_util;
	curr = uad_last_curr_util;
	scnt = uad_set_cnt;
	gcnt = uad_get_cnt;
	mutex_unlock(&uad_lock);

	spin_lock_irqsave(&uad_touch_lock, flags);
	touch = uad_touch_state;
	tevents = uad_touch_events;
	spin_unlock_irqrestore(&uad_touch_lock, flags);

	seq_printf(m, "ua_status=0x%lx audio_enable=%u audio_status=%u sa_enabled=%u prev_util=%lu curr_util=%lu touch=%d touch_events=%llu set_cnt=%llu get_cnt=%llu\n",
		   bits, READ_ONCE(marble_sa.audio_enable),
		   READ_ONCE(marble_sa.audio_status),
		   READ_ONCE(marble_sa.enabled),
		   prev, curr, touch, tevents, scnt, gcnt);
	return 0;
}

static int uad_touch_show(struct seq_file *m, void *unused)
{
	unsigned long flags;
	int touch;

	spin_lock_irqsave(&uad_touch_lock, flags);
	touch = uad_touch_state;
	spin_unlock_irqrestore(&uad_touch_lock, flags);
	seq_printf(m, "%d\n", touch);
	return 0;
}

static int uad_opp_show(struct seq_file *m, void *unused)
{
	cpumask_t seen;
	int cpu;

	cpumask_clear(&seen);
	for_each_online_cpu(cpu) {
		struct cpufreq_policy *pol;
		struct device *cpu_dev;
		struct em_perf_domain *pd;
		const struct cpufreq_frequency_table *pos;

		if (cpumask_test_cpu(cpu, &seen))
			continue;
		pol = cpufreq_cpu_get(cpu);
		if (!pol)
			continue;
		cpumask_or(&seen, &seen, pol->related_cpus);
		cpu_dev = get_cpu_device(cpumask_first(pol->related_cpus));
		pd = em_cpu_get(cpumask_first(pol->related_cpus));
		seq_printf(m, "cpus=%*pbl cap=%lu cur=%u min=%u max=%u em=%u\n",
			   cpumask_pr_args(pol->related_cpus),
			   arch_scale_cpu_capacity(cpumask_first(pol->related_cpus)),
			   pol->cur, pol->min, pol->max, pd ? 1 : 0);
		if (pol->freq_table) {
			cpufreq_for_each_valid_entry(pos, pol->freq_table) {
				unsigned long mv = 0;

				if (cpu_dev) {
					struct dev_pm_opp *opp =
						dev_pm_opp_find_freq_exact(cpu_dev,
							(unsigned long)pos->frequency * HZ_PER_KHZ,
							true);
					if (!IS_ERR(opp)) {
						mv = dev_pm_opp_get_voltage(opp) / 1000;
						dev_pm_opp_put(opp);
					}
				}
				seq_printf(m, "  khz=%u mv=%lu\n", pos->frequency, mv);
			}
		}
		cpufreq_cpu_put(pol);
	}
	return 0;
}

static int uag_pd_cap_show(struct seq_file *m, void *unused)
{
	cpumask_t seen;
	int cpu, clus = 0;

	cpumask_clear(&seen);
	for_each_online_cpu(cpu) {
		struct cpufreq_policy *pol;
		struct em_perf_domain *pd;
		struct em_perf_table *tbl;
		unsigned int first;
		int i;

		if (cpumask_test_cpu(cpu, &seen))
			continue;
		pol = cpufreq_cpu_get(cpu);
		if (!pol)
			continue;
		cpumask_or(&seen, &seen, pol->related_cpus);
		first = cpumask_first(pol->related_cpus);
		pd = em_cpu_get(first);
		seq_printf(m, "cluster=%d cpus=%*pbl cap_orig=%lu states=%d\n",
			   clus++, cpumask_pr_args(pol->related_cpus),
			   arch_scale_cpu_capacity(first),
			   pd ? pd->nr_perf_states : 0);
		if (pd) {
			rcu_read_lock();
			tbl = rcu_dereference(pd->em_table);
			if (tbl) {
				for (i = 0; i < pd->nr_perf_states; i++) {
					const struct em_perf_state *ps = &tbl->state[i];

					seq_printf(m, "  khz=%lu perf=%lu power=%lu cost=%lu\n",
						   ps->frequency, ps->performance,
						   ps->power, ps->cost);
				}
			}
			rcu_read_unlock();
		}
		cpufreq_cpu_put(pol);
	}
	return 0;
}

static int uag_multi_tl_show(struct seq_file *m, void *unused)
{
	cpumask_t seen;
	int cpu, clus = 0;

	cpumask_clear(&seen);
	for_each_online_cpu(cpu) {
		struct cpufreq_policy *pol;
		unsigned int first;

		if (cpumask_test_cpu(cpu, &seen))
			continue;
		pol = cpufreq_cpu_get(cpu);
		if (!pol)
			continue;
		cpumask_or(&seen, &seen, pol->related_cpus);
		first = cpumask_first(pol->related_cpus);
		seq_printf(m, "cluster=%d cpus=%*pbl cur=%u min=%u max=%u cap_orig=%lu therm_pressure=%lu\n",
			   clus++, cpumask_pr_args(pol->related_cpus),
			   pol->cur, pol->min, pol->max,
			   arch_scale_cpu_capacity(first),
			   arch_scale_thermal_pressure(first));
		cpufreq_cpu_put(pol);
	}
	return 0;
}

static int uag_game_show(struct seq_file *m, void *unused)
{
	seq_printf(m, "%u\n", READ_ONCE(uag_game_scene));
	return 0;
}

static int uag_game_open(struct inode *inode, struct file *file)
{
	return single_open(file, uag_game_show, NULL);
}

static ssize_t uag_game_write(struct file *file, const char __user *buf,
			      size_t count, loff_t *pos)
{
	char text[16];
	u32 val;

	if (!uad_set_privileged())
		return -EPERM;
	if (!count || count >= sizeof(text))
		return -EINVAL;
	if (copy_from_user(text, buf, count))
		return -EFAULT;
	if (memchr(text, '\0', count))
		return -EINVAL;
	text[count] = '\0';
	if (kstrtou32(strim(text), 10, &val) || val > 1)
		return -EINVAL;
	WRITE_ONCE(uag_game_scene, val);
	return count;
}

static const struct proc_ops uag_game_ops = {
	.proc_open = uag_game_open,
	.proc_read = seq_read,
	.proc_write = uag_game_write,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

static void uad_cleanup(void)
{
	if (uad_input_registered) {
		input_unregister_handler(&uad_touch_handler);
		uad_input_registered = false;
	}
	proc_remove(uag_tl_entry);
	proc_remove(uag_game_entry);
	proc_remove(uag_cap_entry);
	proc_remove(uag_dir);
	uag_tl_entry = uag_game_entry = uag_cap_entry = uag_dir = NULL;
	proc_remove(uad_opp_entry);
	proc_remove(uad_touch_entry);
	proc_remove(uad_status_entry);
	proc_remove(uad_ctrl_entry);
	proc_remove(uad_dir);
	uad_opp_entry = uad_touch_entry = uad_status_entry = uad_ctrl_entry = uad_dir = NULL;
}

static int __init uad_init(void)
{
	int ret;

	uad_dir = proc_mkdir("oplus_cpu", NULL);
	if (!uad_dir)
		return -ENOMEM;
	uad_ctrl_entry = proc_create("ua_ctrl", 0666, uad_dir, &uad_ctrl_ops);
	if (!uad_ctrl_entry)
		goto fail;
	uad_status_entry = proc_create_single("ua_status", 0440, uad_dir, uad_status_show);
	if (!uad_status_entry)
		goto fail;
	proc_set_user(uad_status_entry, GLOBAL_ROOT_UID, KGIDT_INIT(1000));
	uad_touch_entry = proc_create_single("oplus_touch_boost", 0440, uad_dir, uad_touch_show);
	if (!uad_touch_entry)
		goto fail;
	proc_set_user(uad_touch_entry, GLOBAL_ROOT_UID, KGIDT_INIT(1000));
	uad_opp_entry = proc_create_single("nonlinear_opp", 0440, uad_dir, uad_opp_show);
	if (!uad_opp_entry)
		goto fail;
	proc_set_user(uad_opp_entry, GLOBAL_ROOT_UID, KGIDT_INIT(1000));

	uag_dir = proc_mkdir("uag", NULL);
	if (!uag_dir)
		goto fail;
	uag_cap_entry = proc_create_single("pd_capacity_tbl", 0444, uag_dir, uag_pd_cap_show);
	if (!uag_cap_entry)
		goto fail;
	uag_game_entry = proc_create("is_game_scene", 0660, uag_dir, &uag_game_ops);
	if (!uag_game_entry)
		goto fail;
	proc_set_user(uag_game_entry, GLOBAL_ROOT_UID, KGIDT_INIT(1000));
	uag_tl_entry = proc_create_single("multi_tl_stat", 0440, uag_dir, uag_multi_tl_show);
	if (!uag_tl_entry)
		goto fail;
	proc_set_user(uag_tl_entry, GLOBAL_ROOT_UID, KGIDT_INIT(1000));

	ret = input_register_handler(&uad_touch_handler);
	if (!ret)
		uad_input_registered = true;
	else
		pr_warn("oplus_bsp_uad: input handler registration returned %d\n", ret);
	return 0;
fail:
	uad_cleanup();
	return -ENOMEM;
}

struct proc_dir_entry *oplus_uad_proc_dir(void)
{
	return READ_ONCE(uad_dir);
}
EXPORT_SYMBOL_GPL(oplus_uad_proc_dir);

module_init(uad_init);
module_exit(uad_cleanup);
MODULE_SOFTDEP("pre: sched-walt oplus_bsp_sched_assist oplus_bsp_frame_boost");
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Marble ColorOS UAD ua_ctrl, touch state and dynamic OPP bridge");
