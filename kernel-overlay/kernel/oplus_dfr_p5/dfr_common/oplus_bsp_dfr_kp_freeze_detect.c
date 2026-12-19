// SPDX-License-Identifier: GPL-2.0-only
/*
 * Key-process freeze detector using native 6.6 vendor hooks
 * (android_vh_try_to_freeze_todo_unfrozen). ZERO kprobes, log/trace only.
 */
#define pr_fmt(fmt) "kp_freeze_detect: " fmt

#include <linux/atomic.h>
#include <linux/kobject.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/sched.h>
#include <linux/string.h>
#include <linux/sysfs.h>
#include <linux/pm_qos.h>
#include <linux/tracepoint.h>
#include <trace/hooks/power.h>

#define CREATE_TRACE_POINTS
#include "kp_freeze_trace.h"

#define KP_FREEZE_APPID		20120
#define KP_FREEZE_TAG		"CriticalLog"
#define KP_FREEZE_EVENTID	"key_process_frozen"
#define MODULE_NODE_NAME	"kp_freeze_detect"

static atomic_t hook_enabled = ATOMIC_INIT(0);
static atomic64_t freeze_hit_count = ATOMIC64_INIT(0);
static struct kobject *kp_kobj;
static bool vh_registered;

static bool is_key_process(struct task_struct *tsk)
{
	struct task_struct *t;

	if (!tsk)
		return false;
	t = tsk->group_leader ? tsk->group_leader : tsk;
	return !strncmp(t->comm, "system_server", TASK_COMM_LEN) ||
	       !strncmp(t->comm, "surfaceflinger", TASK_COMM_LEN) ||
	       !strncmp(t->comm, "Binder:netd", TASK_COMM_LEN) ||
	       !strncmp(t->comm, "Binder:vold", TASK_COMM_LEN) ||
	       !strncmp(t->comm, "Binder:camerase", TASK_COMM_LEN) ||
	       !strncmp(t->comm, "audioserver", TASK_COMM_LEN);
}

static void kp_unfrozen_cb(void *unused, struct task_struct *p)
{
	if (!atomic_read(&hook_enabled) || !is_key_process(p))
		return;

	atomic64_inc(&freeze_hit_count);
	pr_info("key process %s:%d observed during freeze check\n", p->comm, p->pid);
	trace_key_process_frozen(ktime_to_ms(ktime_get_boottime()),
				 KP_FREEZE_APPID, KP_FREEZE_TAG,
				 KP_FREEZE_EVENTID, p->comm);
}

static ssize_t cgroup_hook_enabled_show(struct kobject *kobj,
					struct kobj_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%d\n", atomic_read(&hook_enabled));
}

static ssize_t cgroup_hook_enabled_store(struct kobject *kobj,
					 struct kobj_attribute *attr,
					 const char *buf, size_t count)
{
	bool val;
	int ret;

	ret = kstrtobool(buf, &val);
	if (ret)
		return ret;
	atomic_set(&hook_enabled, val ? 1 : 0);
	return count;
}

static ssize_t hit_count_show(struct kobject *kobj,
			      struct kobj_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%lld\n", (long long)atomic64_read(&freeze_hit_count));
}

static struct kobj_attribute cgroup_hook_attr = __ATTR_RW(cgroup_hook_enabled);
static struct kobj_attribute hit_count_attr = __ATTR_RO(hit_count);

static struct attribute *kp_attrs[] = {
	&cgroup_hook_attr.attr,
	&hit_count_attr.attr,
	NULL,
};

static const struct attribute_group kp_attr_group = {
	.name = MODULE_NODE_NAME,
	.attrs = kp_attrs,
};

static int __init kp_freeze_init(void)
{
	int ret;

	kp_kobj = kobject_create_and_add(MODULE_NODE_NAME, kernel_kobj);
	if (!kp_kobj)
		return -ENOMEM;

	ret = sysfs_create_group(kp_kobj, &kp_attr_group);
	if (ret) {
		kobject_put(kp_kobj);
		kp_kobj = NULL;
		return ret;
	}

	ret = register_trace_android_vh_try_to_freeze_todo_unfrozen(kp_unfrozen_cb, NULL);
	if (!ret)
		vh_registered = true;
	else
		pr_warn("try_to_freeze_todo_unfrozen hook unavailable: %d\n", ret);

	pr_info("initialized (hook-based observer, no kprobes)\n");
	return 0;
}

static void __exit kp_freeze_exit(void)
{
	if (kp_kobj) {
		sysfs_remove_group(kp_kobj, &kp_attr_group);
		kobject_put(kp_kobj);
		kp_kobj = NULL;
	}
	if (vh_registered) {
		unregister_trace_android_vh_try_to_freeze_todo_unfrozen(kp_unfrozen_cb, NULL);
		tracepoint_synchronize_unregister();
		vh_registered = false;
	}
}

module_init(kp_freeze_init);
module_exit(kp_freeze_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("OPlus key-process freeze detector (no kprobes, Marble 6.6)");
