// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPlus cam_monitor and /proc/devinfo/camera_{main,wide,macro,front} bridge
 * populated strictly from Marble's real cam_sensor probe and state telemetry.
 */
#include <linux/errno.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/kobject.h>
#include <linux/ktime.h>
#include <linux/math64.h>
#include <linux/marble_devinfo.h>
#include <linux/marble_hw_bridge.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/sysfs.h>

#define CAM_MON_EVENTS_MAX	128

enum cam_devinfo_slot {
	CAM_DI_MAIN = 0,
	CAM_DI_WIDE,
	CAM_DI_MACRO,
	CAM_DI_FRONT,
	CAM_DI_MAX,
};

static const enum marble_devinfo_id cam_devinfo_ids[CAM_DI_MAX] = {
	[CAM_DI_MAIN] = MARBLE_DEVINFO_CAMERA_MAIN,
	[CAM_DI_WIDE] = MARBLE_DEVINFO_CAMERA_WIDE,
	[CAM_DI_MACRO] = MARBLE_DEVINFO_CAMERA_MACRO,
	[CAM_DI_FRONT] = MARBLE_DEVINFO_CAMERA_FRONT,
};

struct cam_devinfo_record {
	struct proc_dir_entry *entry;
	struct marble_cam_sensor_info info;
	bool valid;
};

struct cam_mon_event {
	u64 ts_ns;
	u32 slot;
	u32 sensor_id;
	u32 state;
	u8 probe_ok;
	char name[MARBLE_CAM_NAME_LEN];
};

static DEFINE_MUTEX(cam_bridge_lock);
static DEFINE_MUTEX(cam_devinfo_op_lock);
static u64 cam_last_update[MARBLE_CAM_MAX_SLOTS];
static struct cam_devinfo_record cam_di[CAM_DI_MAX];
static struct cam_mon_event *cam_events;
static unsigned int cam_event_head;
static unsigned int cam_event_count;
static bool cam_enable_dump;
static struct kobject *cam_ext_kobj;
static struct proc_dir_entry *cam_mon_proc;

static int cam_map_devinfo_slot(const struct marble_cam_sensor_info *info)
{
	if (info->sensor_name[0]) {
		if (strnstr(info->sensor_name, "ov64b", MARBLE_CAM_NAME_LEN) ||
		    strnstr(info->sensor_name, "OV64B", MARBLE_CAM_NAME_LEN))
			return CAM_DI_MAIN;
		if (strnstr(info->sensor_name, "imx355", MARBLE_CAM_NAME_LEN) ||
		    strnstr(info->sensor_name, "IMX355", MARBLE_CAM_NAME_LEN))
			return CAM_DI_WIDE;
		if (strnstr(info->sensor_name, "ov02b", MARBLE_CAM_NAME_LEN) ||
		    strnstr(info->sensor_name, "OV02B", MARBLE_CAM_NAME_LEN) ||
		    strnstr(info->sensor_name, "gc02m1", MARBLE_CAM_NAME_LEN) ||
		    strnstr(info->sensor_name, "GC02M1", MARBLE_CAM_NAME_LEN))
			return CAM_DI_MACRO;
		if (strnstr(info->sensor_name, "s5k3p9", MARBLE_CAM_NAME_LEN) ||
		    strnstr(info->sensor_name, "S5K3P9", MARBLE_CAM_NAME_LEN))
			return CAM_DI_FRONT;
	}

	switch (info->slot) {
	case 0:
		return CAM_DI_MAIN;
	case 1:
		return CAM_DI_FRONT;
	case 2:
		return CAM_DI_WIDE;
	case 3:
		return CAM_DI_MACRO;
	default:
		return -1;
	}
}

static int cam_devinfo_show(struct seq_file *m, void *unused)
{
	int di = (int)(uintptr_t)m->private;
	struct marble_cam_sensor_info snap;
	char version[64];
	bool valid;

	if (di < 0 || di >= CAM_DI_MAX)
		return -EINVAL;

	mutex_lock(&cam_bridge_lock);
	valid = cam_di[di].valid;
	snap = cam_di[di].info;
	mutex_unlock(&cam_bridge_lock);

	if (!valid || !snap.is_probe_succeed || !snap.sensor_name[0])
		return -ENODATA;

	scnprintf(version, sizeof(version), "%s (id=0x%x)",
		  snap.sensor_name, snap.sensor_id);
	marble_devinfo_print(m, version, NULL, NULL);
	return 0;
}

static void cam_record_event_locked(const struct marble_cam_sensor_info *info)
{
	struct cam_mon_event *ev;

	if (!cam_events)
		return;
	ev = &cam_events[cam_event_head];
	ev->ts_ns = info->last_update_ns ? info->last_update_ns :
					   ktime_get_boottime_ns();
	ev->slot = info->slot;
	ev->sensor_id = info->sensor_id;
	ev->state = info->sensor_state;
	ev->probe_ok = info->is_probe_succeed;
	strscpy(ev->name, info->sensor_name, sizeof(ev->name));
	cam_event_head = (cam_event_head + 1) % CAM_MON_EVENTS_MAX;
	if (cam_event_count < CAM_MON_EVENTS_MAX)
		cam_event_count++;
}

static void cam_sync_devinfo(u32 hw_slot,
			     const struct marble_cam_sensor_info *info)
{
	int di, i;
	struct proc_dir_entry *old_entry = NULL;
	bool need_reg = false;

	if (hw_slot >= ARRAY_SIZE(cam_last_update))
		return;
	mutex_lock(&cam_devinfo_op_lock);
	/* The initial snapshot can arrive after a newer probe or unbind. */
	if (info->last_update_ns < cam_last_update[hw_slot]) {
		mutex_unlock(&cam_devinfo_op_lock);
		return;
	}
	cam_last_update[hw_slot] = info->last_update_ns;
	if (!info->present || !info->is_probe_succeed || !info->sensor_name[0]) {
		mutex_lock(&cam_bridge_lock);
		for (i = 0; i < CAM_DI_MAX; i++) {
			if (cam_di[i].valid && cam_di[i].info.slot == hw_slot) {
				old_entry = cam_di[i].entry;
				cam_di[i].entry = NULL;
				cam_di[i].valid = false;
				memset(&cam_di[i].info, 0,
				       sizeof(cam_di[i].info));
				break;
			}
		}
		if (info->present)
			cam_record_event_locked(info);
		mutex_unlock(&cam_bridge_lock);

		if (old_entry)
			marble_devinfo_unregister(old_entry);
		mutex_unlock(&cam_devinfo_op_lock);
		return;
	}

	di = cam_map_devinfo_slot(info);
	mutex_lock(&cam_bridge_lock);
	cam_record_event_locked(info);
	if (di >= 0 && di < CAM_DI_MAX) {
		cam_di[di].info = *info;
		cam_di[di].valid = true;
		if (!cam_di[di].entry)
			need_reg = true;
	}
	mutex_unlock(&cam_bridge_lock);

	if (need_reg) {
		struct proc_dir_entry *ent;

		ent = marble_devinfo_register(cam_devinfo_ids[di],
					      cam_devinfo_show,
					      (void *)(uintptr_t)di);
		if (ent) {
			mutex_lock(&cam_bridge_lock);
			cam_di[di].entry = ent;
			mutex_unlock(&cam_bridge_lock);
		}
	}
	mutex_unlock(&cam_devinfo_op_lock);
}

static void cam_on_update(void *ctx, u32 slot,
			  const struct marble_cam_sensor_info *info)
{
	if (!info)
		return;
	cam_sync_devinfo(slot, info);
}

static const struct marble_cam_listener cam_listener = {
	.owner = THIS_MODULE,
	.ctx = NULL,
	.on_update = cam_on_update,
};

static ssize_t cam_format_summary(char *buf, size_t size)
{
	struct marble_cam_sensor_info *snaps;
	int n, i;
	ssize_t len = 0;

	snaps = kcalloc(MARBLE_CAM_MAX_SLOTS, sizeof(*snaps), GFP_KERNEL);
	if (!snaps)
		return -ENOMEM;

	n = marble_cam_get_snapshot(snaps, MARBLE_CAM_MAX_SLOTS);
	if (n < 0) {
		kfree(snaps);
		return n;
	}

	len += scnprintf(buf + len, size - len,
			 "slot sensor id slave state probed ok fail on off\n");
	for (i = 0; i < n && len < (ssize_t)size; i++) {
		if (!snaps[i].present)
			continue;
		len += scnprintf(buf + len, size - len,
				 "%u %s 0x%x 0x%x %u %u %u %u %u %u\n",
				 snaps[i].slot,
				 snaps[i].sensor_name[0] ? snaps[i].sensor_name : "-",
				 snaps[i].sensor_id, snaps[i].slave_addr,
				 snaps[i].sensor_state,
				 snaps[i].is_probe_succeed,
				 snaps[i].probe_ok_count,
				 snaps[i].probe_fail_count,
				 snaps[i].streamon_count,
				 snaps[i].streamoff_count);
	}
	kfree(snaps);
	return len;
}

static ssize_t cam_format_monitor(char *buf, size_t size)
{
	unsigned int i, idx, start, count;
	ssize_t len = 0;

	len = cam_format_summary(buf, size);
	if (len < 0)
		return len;

	mutex_lock(&cam_bridge_lock);
	count = cam_event_count;
	start = count < CAM_MON_EVENTS_MAX ? 0 : cam_event_head;
	if (cam_events && count) {
		len += scnprintf(buf + len, size - len, "events(%u):\n", count);
		for (i = 0; i < count && len < (ssize_t)size; i++) {
			idx = (start + i) % CAM_MON_EVENTS_MAX;
			len += scnprintf(buf + len, size - len,
					 "  [%llu ms] slot=%u %s id=0x%x st=%u ok=%u\n",
					 div_u64(cam_events[idx].ts_ns, 1000000ULL),
					 cam_events[idx].slot,
					 cam_events[idx].name[0] ? cam_events[idx].name : "-",
					 cam_events[idx].sensor_id,
					 cam_events[idx].state,
					 cam_events[idx].probe_ok);
		}
	}
	mutex_unlock(&cam_bridge_lock);
	return len;
}

static ssize_t cam_mon_proc_read(struct file *file, char __user *buf,
				 size_t count, loff_t *pos)
{
	char *tmp;
	ssize_t len, ret;

	tmp = kmalloc(PAGE_SIZE, GFP_KERNEL);
	if (!tmp)
		return -ENOMEM;
	len = cam_format_monitor(tmp, PAGE_SIZE);
	if (len < 0) {
		kfree(tmp);
		return len;
	}
	ret = simple_read_from_buffer(buf, count, pos, tmp, len);
	kfree(tmp);
	return ret;
}

static const struct proc_ops cam_mon_proc_ops = {
	.proc_read = cam_mon_proc_read,
	.proc_lseek = default_llseek,
};

static ssize_t enable_dump_show(struct kobject *kobj,
				struct kobj_attribute *attr, char *buf)
{
	bool en;

	mutex_lock(&cam_bridge_lock);
	en = cam_enable_dump;
	mutex_unlock(&cam_bridge_lock);
	return sysfs_emit(buf, "%d\n", en);
}

static ssize_t enable_dump_store(struct kobject *kobj,
				 struct kobj_attribute *attr,
				 const char *buf, size_t count)
{
	bool en;

	if (kstrtobool(buf, &en))
		return -EINVAL;
	mutex_lock(&cam_bridge_lock);
	cam_enable_dump = en;
	mutex_unlock(&cam_bridge_lock);
	return count;
}
static struct kobj_attribute enable_dump_attr = __ATTR_RW(enable_dump);

static ssize_t extension_dump_monitor_show(struct kobject *kobj,
					   struct kobj_attribute *attr,
					   char *buf)
{
	bool enabled;

	mutex_lock(&cam_bridge_lock);
	enabled = cam_enable_dump;
	mutex_unlock(&cam_bridge_lock);
	if (!enabled)
		return sysfs_emit(buf, "dump disabled\n");
	return cam_format_monitor(buf, PAGE_SIZE);
}
static struct kobj_attribute extension_dump_monitor_attr =
	__ATTR_RO(extension_dump_monitor);

static ssize_t extension_dump_state_show(struct kobject *kobj,
					 struct kobj_attribute *attr,
					 char *buf)
{
	return cam_format_summary(buf, PAGE_SIZE);
}
static struct kobj_attribute extension_dump_state_attr =
	__ATTR_RO(extension_dump_state);

static struct attribute *cam_ext_attrs[] = {
	&enable_dump_attr.attr,
	&extension_dump_monitor_attr.attr,
	&extension_dump_state_attr.attr,
	NULL,
};

static const struct attribute_group cam_ext_group = {
	.attrs = cam_ext_attrs,
};

static int __init oplus_cam_bridge_init(void)
{
	struct marble_cam_sensor_info *snaps;
	int i, n, ret;

	cam_events = kcalloc(CAM_MON_EVENTS_MAX, sizeof(*cam_events),
			     GFP_KERNEL);
	if (!cam_events)
		return -ENOMEM;

	cam_mon_proc = proc_create("cam_monitor", 0444, NULL, &cam_mon_proc_ops);
	if (!cam_mon_proc) {
		ret = -ENOMEM;
		goto err_events;
	}

	cam_ext_kobj = kobject_create_and_add("camera_extension_control",
					      kernel_kobj);
	if (!cam_ext_kobj) {
		ret = -ENOMEM;
		goto err_proc;
	}

	ret = sysfs_create_group(cam_ext_kobj, &cam_ext_group);
	if (ret)
		goto err_kobj;

	ret = marble_cam_register_listener(&cam_listener);
	if (ret)
		goto err_sysfs;

	/* Catch sensors that already probed before this module loaded. */
	snaps = kcalloc(MARBLE_CAM_MAX_SLOTS, sizeof(*snaps), GFP_KERNEL);
	if (snaps) {
		n = marble_cam_get_snapshot(snaps, MARBLE_CAM_MAX_SLOTS);
		for (i = 0; i < n; i++) {
			if (snaps[i].present)
				cam_sync_devinfo(snaps[i].slot, &snaps[i]);
		}
		kfree(snaps);
	}

	return 0;

err_sysfs:
	sysfs_remove_group(cam_ext_kobj, &cam_ext_group);
err_kobj:
	kobject_put(cam_ext_kobj);
	cam_ext_kobj = NULL;
err_proc:
	proc_remove(cam_mon_proc);
	cam_mon_proc = NULL;
err_events:
	kfree(cam_events);
	cam_events = NULL;
	return ret;
}
module_init(oplus_cam_bridge_init);

static void __exit oplus_cam_bridge_exit(void)
{
	int i;

	marble_cam_unregister_listener(&cam_listener);

	mutex_lock(&cam_devinfo_op_lock);
	for (i = 0; i < CAM_DI_MAX; i++) {
		struct proc_dir_entry *ent;

		mutex_lock(&cam_bridge_lock);
		ent = cam_di[i].entry;
		cam_di[i].entry = NULL;
		cam_di[i].valid = false;
		mutex_unlock(&cam_bridge_lock);

		if (ent)
			marble_devinfo_unregister(ent);
	}
	mutex_unlock(&cam_devinfo_op_lock);

	if (cam_ext_kobj) {
		sysfs_remove_group(cam_ext_kobj, &cam_ext_group);
		kobject_put(cam_ext_kobj);
		cam_ext_kobj = NULL;
	}
	proc_remove(cam_mon_proc);
	cam_mon_proc = NULL;
	kfree(cam_events);
	cam_events = NULL;
}
module_exit(oplus_cam_bridge_exit);

MODULE_DESCRIPTION("OPlus camera monitor and devinfo bridge for Marble cam_sensor");
MODULE_LICENSE("GPL");
