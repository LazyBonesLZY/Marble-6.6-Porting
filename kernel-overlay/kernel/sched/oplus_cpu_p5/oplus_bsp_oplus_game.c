// SPDX-License-Identifier: GPL-2.0-only
/*
 * Marble standalone oplus_game (/proc/oplus_cpu_game/early_detect).
 * Completely disjoint from oplus_bsp_game_opt.ko (/proc/game_opt/early_detect).
 * FreqQoS requests strictly clamp to policy->max and thermal headroom.
 */
#include <linux/cpu.h>
#include <linux/cpufreq.h>
#include <linux/cpuhotplug.h>
#include <linux/cpumask.h>
#include <linux/cred.h>
#include <linux/export.h>
#include <linux/limits.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/notifier.h>
#include <linux/pid.h>
#include <linux/pm_qos.h>
#include <linux/proc_fs.h>
#include <linux/sched/task.h>
#include <linux/seq_file.h>
#include <linux/uaccess.h>
#include <linux/workqueue.h>

#define OG_MAX_ARGS	12

struct og_qos_slot {
	struct freq_qos_request min_req;
	struct freq_qos_request max_req;
	unsigned int min_khz;
	unsigned int max_khz;
};

static DEFINE_MUTEX(og_lock);
static struct proc_dir_entry *og_root;
static struct proc_dir_entry *og_ed_dir;
static struct proc_dir_entry *og_entries[7];
static struct pid *og_render_pid;
static unsigned int og_ed_enable;
static unsigned int og_debug_enable;
static unsigned int og_target_fps = 120;
static int og_ed_args[OG_MAX_ARGS] = { 10, 0, 0, 2, 4, 0, 3000, 5000, 8000, 4000, 12000, 2 };
static u64 og_frames;
static struct og_qos_slot og_qos[NR_CPUS];
static cpumask_t og_pending[2]; /* Offline writes, indexed by is_max. */
static int og_hp_state = -1;
static bool og_policy_nb_registered;
static bool og_ready;

enum og_node {
	OG_FRAME_PRODUCE = 0,
	OG_TARGET_FPS,
	OG_ED_ENABLE,
	OG_ED_ARGS,
	OG_EDB_MIN,
	OG_EDB_MAX,
	OG_DEBUG,
};

void early_detect_set_render_task(pid_t tid);

void early_detect_set_render_task(pid_t tid)
{
	struct pid *next = tid > 0 ? find_get_pid(tid) : NULL;

	mutex_lock(&og_lock);
	put_pid(og_render_pid);
	og_render_pid = next;
	mutex_unlock(&og_lock);
}
EXPORT_SYMBOL_GPL(early_detect_set_render_task);

static void og_release_qos_locked(void)
{
	int cpu;

	cpumask_clear(&og_pending[0]);
	cpumask_clear(&og_pending[1]);
	for_each_possible_cpu(cpu) {
		struct og_qos_slot *s = &og_qos[cpu];

		if (freq_qos_request_active(&s->min_req))
			freq_qos_remove_request(&s->min_req);
		if (freq_qos_request_active(&s->max_req))
			freq_qos_remove_request(&s->max_req);
		s->min_khz = 0;
		s->max_khz = 0;
	}
}

static bool og_privileged(void)
{
	return uid_eq(current_uid(), GLOBAL_ROOT_UID) ||
	       uid_eq(current_uid(), KUIDT_INIT(1000));
}

static int og_parse_limits(bool is_max, char *text, unsigned int *parsed,
			   cpumask_t *touched)
{
	char *pair, *id;
	unsigned int cpu, val;

	cpumask_clear(touched);
	while ((pair = strsep(&text, " \t\n"))) {
		if (!*pair)
			continue;
		id = strsep(&pair, ":");
		if (!pair || kstrtouint(id, 10, &cpu) || cpu >= nr_cpu_ids ||
		    cpu >= NR_CPUS || !cpu_present(cpu) ||
		    cpumask_test_cpu(cpu, touched))
			return -EINVAL;
		if (is_max && !strcmp(pair, "-1")) {
			val = 0;
		} else if (kstrtouint(pair, 10, &val)) {
			return -EINVAL;
		} else if (is_max && val == U32_MAX) {
			val = 0;
		}
		if (val > (unsigned int)S32_MAX)
			return -ERANGE;
		parsed[cpu] = val;
		cpumask_set_cpu(cpu, touched);
	}
	return cpumask_empty(touched) ? -EINVAL : 0;
}

static int og_set_policy_req_locked(struct cpufreq_policy *pol, bool is_max,
				    unsigned int val)
{
	unsigned int first = cpumask_first(pol->related_cpus);
	struct og_qos_slot *s;
	struct freq_qos_request *req;
	enum freq_qos_req_type type;
	unsigned int hw_max, clamped;
	int c, ret = 0;

	if (first >= NR_CPUS)
		return -EINVAL;
	s = &og_qos[first];
	req = is_max ? &s->max_req : &s->min_req;
	type = is_max ? FREQ_QOS_MAX : FREQ_QOS_MIN;

	lockdep_assert_held(&pol->rwsem);
	hw_max = pol->cpuinfo.max_freq;

	if (!val) {
		if (freq_qos_request_active(req))
			ret = freq_qos_remove_request(req);
		if (ret < 0)
			return ret;
		clamped = 0;
	} else {
		clamped = hw_max ? min(val, hw_max) : val;
		ret = freq_qos_request_active(req) ?
			freq_qos_update_request(req, (s32)clamped) :
			freq_qos_add_request(&pol->constraints, req, type,
					     (s32)clamped);
		if (ret < 0)
			return ret;
	}

	for_each_cpu(c, pol->related_cpus) {
		if (c < NR_CPUS) {
			if (is_max)
				og_qos[c].max_khz = clamped;
			else
				og_qos[c].min_khz = clamped;
		}
	}
	if (og_debug_enable)
		pr_info_ratelimited("oplus_game: cpu%u %s=%u kHz\n",
				    first, is_max ? "max" : "min", clamped);
	return 0;
}

static int og_apply_online_locked(bool is_max, cpumask_t *touched,
				  const unsigned int *parsed)
{
	int cpu, ret = 0;

	lockdep_assert_held(&og_lock);
	for_each_online_cpu(cpu) {
		struct cpufreq_policy *pol;
		unsigned int agg = 0;
		int c;

		if (cpumask_empty(touched))
			break;
		pol = cpufreq_cpu_get(cpu);
		if (!pol)
			continue;
		/* related_cpus is fixed before the policy is published. Do not
		 * wait on another cluster's limits update while holding og_lock.
		 */
		if (!cpumask_intersects(touched, pol->related_cpus)) {
			cpufreq_cpu_put(pol);
			continue;
		}
		down_read(&pol->rwsem);
		if (policy_is_inactive(pol))
			goto put;

		for_each_cpu_and(c, touched, pol->related_cpus) {
			if (!is_max)
				agg = max(agg, parsed[c]);
			else if (parsed[c] && (!agg || parsed[c] < agg))
				agg = parsed[c];
		}
		ret = og_set_policy_req_locked(pol, is_max, agg);
		if (!ret) {
			cpumask_andnot(touched, touched, pol->related_cpus);
			cpumask_andnot(&og_pending[is_max], &og_pending[is_max],
				       pol->related_cpus);
		}
put:
		up_read(&pol->rwsem);
		cpufreq_cpu_put(pol);
		if (ret)
			break;
	}
	return ret;
}

static int og_apply_limit(bool is_max, char *text)
{
	unsigned int parsed[NR_CPUS] = { 0 };
	cpumask_t touched;
	int cpu, ret;

	ret = og_parse_limits(is_max, text, parsed, &touched);
	if (ret)
		return ret;

	cpus_read_lock();
	mutex_lock(&og_lock);
	ret = og_ready ? og_apply_online_locked(is_max, &touched, parsed) : -ENODEV;
	if (!ret) {
		/* Preserve explicit clears and votes for non-leading siblings too. */
		for_each_cpu(cpu, &touched) {
			struct og_qos_slot *s = &og_qos[cpu];
			struct freq_qos_request *req = is_max ? &s->max_req : &s->min_req;

			if (freq_qos_request_active(req))
				freq_qos_remove_request(req);
			if (is_max)
				s->max_khz = parsed[cpu];
			else
				s->min_khz = parsed[cpu];
		}
		cpumask_or(&og_pending[is_max], &og_pending[is_max], &touched);
	}
	mutex_unlock(&og_lock);
	cpus_read_unlock();
	return ret;
}

/* CPUFREQ_CREATE_POLICY runs under policy->rwsem for write. Reacquire
 * policies in process context after hotplug, never from the notifier.
 * A reactivated policy does not generate another CREATE notification.
 */
static void og_replay_workfn(struct work_struct *work)
{
	unsigned int parsed[NR_CPUS];
	int i, cpu;

	cpus_read_lock();
	mutex_lock(&og_lock);
	for (i = 1; og_ready && i >= 0; i--) {
		cpumask_t touched = og_pending[i];

		if (cpumask_empty(&touched))
			continue;
		for_each_cpu(cpu, &touched)
			parsed[cpu] = i ? og_qos[cpu].max_khz : og_qos[cpu].min_khz;
		if (og_apply_online_locked(i, &touched, parsed))
			pr_warn_ratelimited("oplus_game: failed to replay offline QoS\n");
	}
	mutex_unlock(&og_lock);
	cpus_read_unlock();
}
static DECLARE_WORK(og_replay_work, og_replay_workfn);

static int og_cpu_online(unsigned int cpu)
{
	schedule_work(&og_replay_work);
	return 0;
}

static int og_policy_notifier(struct notifier_block *nb, unsigned long event,
			      void *data)
{
	struct cpufreq_policy *pol = data;
	unsigned int first;
	struct og_qos_slot *s;
	int c;

	if (event == CPUFREQ_CREATE_POLICY) {
		schedule_work(&og_replay_work);
		return NOTIFY_OK;
	}
	if (event != CPUFREQ_REMOVE_POLICY || !pol || cpumask_empty(pol->related_cpus))
		return NOTIFY_DONE;
	first = cpumask_first(pol->related_cpus);
	if (first >= NR_CPUS)
		return NOTIFY_DONE;

	mutex_lock(&og_lock);
	s = &og_qos[first];
	if (freq_qos_request_active(&s->min_req))
		freq_qos_remove_request(&s->min_req);
	if (freq_qos_request_active(&s->max_req))
		freq_qos_remove_request(&s->max_req);
	for_each_cpu(c, pol->related_cpus) {
		if (!cpumask_test_cpu(c, &og_pending[0]))
			og_qos[c].min_khz = 0;
		if (!cpumask_test_cpu(c, &og_pending[1]))
			og_qos[c].max_khz = 0;
	}
	mutex_unlock(&og_lock);
	return NOTIFY_OK;
}

static struct notifier_block og_policy_nb = {
	.notifier_call = og_policy_notifier,
};

static int og_show(struct seq_file *m, void *unused)
{
	enum og_node node = (unsigned long)m->private;
	int i, cpu;

	if (!og_privileged())
		return -EPERM;
	mutex_lock(&og_lock);
	switch (node) {
	case OG_TARGET_FPS:
		seq_printf(m, "%u\n", og_target_fps);
		break;
	case OG_ED_ENABLE:
		seq_printf(m, "%u\n", og_ed_enable);
		break;
	case OG_DEBUG:
		seq_printf(m, "%u\n", og_debug_enable);
		break;
	case OG_ED_ARGS:
		for (i = 0; i < OG_MAX_ARGS; i++)
			seq_printf(m, "%d%s", og_ed_args[i],
				   i == OG_MAX_ARGS - 1 ? "\n" : " ");
		break;
	case OG_EDB_MIN:
	case OG_EDB_MAX:
		for_each_present_cpu(cpu) {
			if (cpu < NR_CPUS)
				seq_printf(m, "%d:%u ", cpu,
					   node == OG_EDB_MIN ? og_qos[cpu].min_khz : og_qos[cpu].max_khz);
		}
		seq_putc(m, '\n');
		break;
	case OG_FRAME_PRODUCE:
		seq_printf(m, "frames=%llu\n", og_frames);
		break;
	}
	mutex_unlock(&og_lock);
	return 0;
}

static int og_open(struct inode *inode, struct file *file)
{
	return single_open(file, og_show, pde_data(inode));
}

static ssize_t og_write(struct file *f, const char __user *buf, size_t n, loff_t *pos)
{
	enum og_node node = (unsigned long)pde_data(file_inode(f));
	char text[128];
	unsigned int val;
	int ret = 0;

	if (!og_privileged())
		return -EPERM;
	if (!n || n >= sizeof(text))
		return -EINVAL;
	if (copy_from_user(text, buf, n))
		return -EFAULT;
	if (memchr(text, '\0', n))
		return -EINVAL;
	text[n] = '\0';

	if (node == OG_EDB_MIN || node == OG_EDB_MAX) {
		ret = og_apply_limit(node == OG_EDB_MAX, strim(text));
		return ret ? ret : (ssize_t)n;
	}

	cpus_read_lock();
	mutex_lock(&og_lock);
	switch (node) {
	case OG_FRAME_PRODUCE:
		if (og_ed_enable) {
			og_frames++;
			if (og_debug_enable)
				pr_info_ratelimited("oplus_game: frame=%llu fps=%u period_ns=%u\n",
						    og_frames, og_target_fps,
						    (u32)(NSEC_PER_SEC / og_target_fps));
		}
		break;
	case OG_TARGET_FPS:
		if (kstrtouint(strim(text), 10, &val) || val < 30 || val > 240)
			ret = -EINVAL;
		else
			og_target_fps = val;
		break;
	case OG_ED_ENABLE:
	case OG_DEBUG:
		if (kstrtouint(strim(text), 10, &val) || val > 1)
			ret = -EINVAL;
		else if (node == OG_ED_ENABLE) {
			og_ed_enable = val;
			if (!val)
				og_release_qos_locked();
		} else {
			og_debug_enable = val;
		}
		break;
	case OG_ED_ARGS: {
		int a[OG_MAX_ARGS];

		if (sscanf(strim(text), "%d %d %d %d %d %d %d %d %d %d %d %d",
			   &a[0], &a[1], &a[2], &a[3], &a[4], &a[5],
			   &a[6], &a[7], &a[8], &a[9], &a[10], &a[11]) != OG_MAX_ARGS)
			ret = -EINVAL;
		else
			memcpy(og_ed_args, a, sizeof(og_ed_args));
		break;
	}
	default:
		break;
	}
	mutex_unlock(&og_lock);
	cpus_read_unlock();
	return ret ? ret : (ssize_t)n;
}

static const struct proc_ops og_ops = {
	.proc_open = og_open,
	.proc_read = seq_read,
	.proc_write = og_write,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

static void og_cleanup(void)
{
	int i;

	for (i = ARRAY_SIZE(og_entries) - 1; i >= 0; i--) {
		proc_remove(og_entries[i]);
		og_entries[i] = NULL;
	}
	proc_remove(og_ed_dir);
	proc_remove(og_root);
	og_ed_dir = og_root = NULL;
	cpus_read_lock();
	mutex_lock(&og_lock);
	og_ready = false;
	og_release_qos_locked();
	put_pid(og_render_pid);
	og_render_pid = NULL;
	mutex_unlock(&og_lock);
	cpus_read_unlock();
	if (og_hp_state >= 0) {
		cpuhp_remove_state_nocalls(og_hp_state);
		og_hp_state = -1;
	}
	if (og_policy_nb_registered) {
		cpufreq_unregister_notifier(&og_policy_nb,
					    CPUFREQ_POLICY_NOTIFIER);
		og_policy_nb_registered = false;
	}
	cancel_work_sync(&og_replay_work);
}

static void __exit og_exit(void)
{
	og_cleanup();
}

static int __init og_init(void)
{
	static const char * const names[7] = {
		[OG_FRAME_PRODUCE] = "frame_produce",
		[OG_TARGET_FPS] = "target_fps",
		[OG_ED_ENABLE] = "ed_enable",
		[OG_ED_ARGS] = "ed_args",
		[OG_EDB_MIN] = "edb_cpu_min_freq",
		[OG_EDB_MAX] = "edb_cpu_max_freq",
		[OG_DEBUG] = "debug_enable",
	};
	unsigned long i;
	int ret;

	ret = cpufreq_register_notifier(&og_policy_nb, CPUFREQ_POLICY_NOTIFIER);
	if (ret)
		return ret;
	og_policy_nb_registered = true;
	ret = cpuhp_setup_state_nocalls(CPUHP_AP_ONLINE_DYN, "oplus_game:online",
				       og_cpu_online, NULL);
	if (ret < 0) {
		og_cleanup();
		return ret;
	}
	og_hp_state = ret;
	mutex_lock(&og_lock);
	og_ready = true;
	mutex_unlock(&og_lock);

	og_root = proc_mkdir("oplus_cpu_game", NULL);
	if (!og_root) {
		og_cleanup();
		return -ENOMEM;
	}
	og_ed_dir = proc_mkdir("early_detect", og_root);
	if (!og_ed_dir) {
		og_cleanup();
		return -ENOMEM;
	}
	for (i = 0; i < ARRAY_SIZE(names); i++) {
		umode_t mode = (i == OG_FRAME_PRODUCE) ? 0220 : 0660;

		og_entries[i] = proc_create_data(names[i], mode, og_ed_dir, &og_ops, (void *)i);
		if (!og_entries[i]) {
			og_cleanup();
			return -ENOMEM;
		}
		proc_set_user(og_entries[i], GLOBAL_ROOT_UID, KGIDT_INIT(1000));
	}
	return 0;
}

module_init(og_init);
module_exit(og_exit);
MODULE_SOFTDEP("pre: sched-walt");
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Marble ColorOS standalone oplus_game early_detect helper");
