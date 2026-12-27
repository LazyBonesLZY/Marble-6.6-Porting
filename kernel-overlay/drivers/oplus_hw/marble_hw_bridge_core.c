// SPDX-License-Identifier: GPL-2.0-only
/*
 * Unload-safe SRCU registries bridging Marble hardware drivers to OPlus
 * compatibility modules without kallsyms_lookup_name or offset probes.
 */
#include <linux/errno.h>
#include <linux/export.h>
#include <linux/ktime.h>
#include <linux/marble_hw_bridge.h>
#include <linux/mutex.h>
#include <linux/rcupdate.h>
#include <linux/srcu.h>
#include <linux/string.h>

DEFINE_STATIC_SRCU(marble_haptic_srcu);
static DEFINE_MUTEX(marble_haptic_lock);
static const struct marble_haptic_ops __rcu *marble_haptic_ops_ptr;

int marble_haptic_register_ops(const struct marble_haptic_ops *ops)
{
	int ret = 0;

	if (!ops || !ops->read_param || !ops->write_param)
		return -EINVAL;

	mutex_lock(&marble_haptic_lock);
	if (rcu_access_pointer(marble_haptic_ops_ptr)) {
		ret = -EBUSY;
		goto out;
	}
	rcu_assign_pointer(marble_haptic_ops_ptr, ops);
out:
	mutex_unlock(&marble_haptic_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(marble_haptic_register_ops);

void marble_haptic_unregister_ops(const struct marble_haptic_ops *ops)
{
	bool removed = false;

	if (!ops)
		return;

	mutex_lock(&marble_haptic_lock);
	if (rcu_access_pointer(marble_haptic_ops_ptr) == ops) {
		rcu_assign_pointer(marble_haptic_ops_ptr, NULL);
		removed = true;
	}
	mutex_unlock(&marble_haptic_lock);

	if (removed)
		synchronize_srcu(&marble_haptic_srcu);
}
EXPORT_SYMBOL_GPL(marble_haptic_unregister_ops);

int marble_haptic_op_read(enum marble_haptic_param param, int *val,
			  char *name, size_t name_sz)
{
	const struct marble_haptic_ops *ops;
	int idx, ret = -ENODEV;

	if (param >= MARBLE_HAPTIC_PARAM_MAX && !name)
		return -EINVAL;

	idx = srcu_read_lock(&marble_haptic_srcu);
	ops = srcu_dereference(marble_haptic_ops_ptr, &marble_haptic_srcu);
	if (!ops)
		goto out;

	if (name && name_sz)
		strscpy(name, ops->name ? ops->name : "unknown", name_sz);

	if (val && param < MARBLE_HAPTIC_PARAM_MAX)
		ret = ops->read_param(ops->ctx, param, val);
	else
		ret = 0;
out:
	srcu_read_unlock(&marble_haptic_srcu, idx);
	return ret;
}
EXPORT_SYMBOL_GPL(marble_haptic_op_read);

int marble_haptic_op_write(enum marble_haptic_param param, unsigned int val)
{
	const struct marble_haptic_ops *ops;
	int idx, ret = -ENODEV;

	if (param >= MARBLE_HAPTIC_PARAM_MAX)
		return -EINVAL;

	idx = srcu_read_lock(&marble_haptic_srcu);
	ops = srcu_dereference(marble_haptic_ops_ptr, &marble_haptic_srcu);
	if (ops)
		ret = ops->write_param(ops->ctx, param, val);
	srcu_read_unlock(&marble_haptic_srcu, idx);
	return ret;
}
EXPORT_SYMBOL_GPL(marble_haptic_op_write);

DEFINE_STATIC_SRCU(marble_audio_pa_srcu);
static DEFINE_MUTEX(marble_audio_pa_lock);
static const struct marble_audio_pa_ops __rcu *marble_audio_pa_ops_ptr;

int marble_audio_pa_register_ops(const struct marble_audio_pa_ops *ops)
{
	int ret = 0;

	if (!ops || !ops->get_count || !ops->get_info)
		return -EINVAL;

	mutex_lock(&marble_audio_pa_lock);
	if (rcu_access_pointer(marble_audio_pa_ops_ptr)) {
		ret = -EBUSY;
		goto out;
	}
	rcu_assign_pointer(marble_audio_pa_ops_ptr, ops);
out:
	mutex_unlock(&marble_audio_pa_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(marble_audio_pa_register_ops);

void marble_audio_pa_unregister_ops(const struct marble_audio_pa_ops *ops)
{
	bool removed = false;

	if (!ops)
		return;

	mutex_lock(&marble_audio_pa_lock);
	if (rcu_access_pointer(marble_audio_pa_ops_ptr) == ops) {
		rcu_assign_pointer(marble_audio_pa_ops_ptr, NULL);
		removed = true;
	}
	mutex_unlock(&marble_audio_pa_lock);

	if (removed)
		synchronize_srcu(&marble_audio_pa_srcu);
}
EXPORT_SYMBOL_GPL(marble_audio_pa_unregister_ops);

int marble_audio_pa_get_count(void)
{
	const struct marble_audio_pa_ops *ops;
	int idx, ret = 0;

	idx = srcu_read_lock(&marble_audio_pa_srcu);
	ops = srcu_dereference(marble_audio_pa_ops_ptr, &marble_audio_pa_srcu);
	if (ops)
		ret = ops->get_count(ops->ctx);
	srcu_read_unlock(&marble_audio_pa_srcu, idx);
	return ret;
}
EXPORT_SYMBOL_GPL(marble_audio_pa_get_count);

int marble_audio_pa_get_info(int index, struct marble_audio_pa_info *info)
{
	const struct marble_audio_pa_ops *ops;
	int idx, ret = -ENODEV;

	if (index < 0 || !info)
		return -EINVAL;

	memset(info, 0, sizeof(*info));
	idx = srcu_read_lock(&marble_audio_pa_srcu);
	ops = srcu_dereference(marble_audio_pa_ops_ptr, &marble_audio_pa_srcu);
	if (ops)
		ret = ops->get_info(ops->ctx, index, info);
	srcu_read_unlock(&marble_audio_pa_srcu, idx);
	return ret;
}
EXPORT_SYMBOL_GPL(marble_audio_pa_get_info);

DEFINE_STATIC_SRCU(marble_cam_srcu);
static DEFINE_MUTEX(marble_cam_lock);
static struct marble_cam_sensor_info marble_cam_slots[MARBLE_CAM_MAX_SLOTS];
static const struct marble_cam_listener __rcu *marble_cam_listener_ptr;

static void marble_cam_notify_listener(u32 slot,
				       const struct marble_cam_sensor_info *snap)
{
	const struct marble_cam_listener *listener;
	int idx;

	idx = srcu_read_lock(&marble_cam_srcu);
	listener = srcu_dereference(marble_cam_listener_ptr, &marble_cam_srcu);
	if (listener && listener->on_update)
		listener->on_update(listener->ctx, slot, snap);
	srcu_read_unlock(&marble_cam_srcu, idx);
}

void marble_cam_report_probe(u32 slot, const char *sensor_name,
			     const char *dev_name, u32 sensor_id,
			     u32 slave_addr, u32 sensor_id_reg, bool ok)
{
	struct marble_cam_sensor_info snap;
	struct marble_cam_sensor_info *entry;

	if (slot >= MARBLE_CAM_MAX_SLOTS)
		return;

	mutex_lock(&marble_cam_lock);
	entry = &marble_cam_slots[slot];
	entry->present = 1;
	entry->slot = slot;
	entry->sensor_id = sensor_id;
	entry->slave_addr = slave_addr;
	entry->sensor_id_reg = sensor_id_reg;
	/* A new candidate must not inherit success from a previous probe. */
	entry->is_probe_succeed = ok;
	if (ok)
		entry->probe_ok_count++;
	else
		entry->probe_fail_count++;
	strscpy(entry->sensor_name, sensor_name ?: "", sizeof(entry->sensor_name));
	strscpy(entry->dev_name, dev_name ?: "", sizeof(entry->dev_name));
	entry->last_update_ns = ktime_get_boottime_ns();
	snap = *entry;
	mutex_unlock(&marble_cam_lock);

	marble_cam_notify_listener(slot, &snap);
}
EXPORT_SYMBOL_GPL(marble_cam_report_probe);

void marble_cam_report_state(u32 slot, u32 sensor_state,
			     u32 streamon_count, u32 streamoff_count)
{
	struct marble_cam_sensor_info snap;
	struct marble_cam_sensor_info *entry;

	if (slot >= MARBLE_CAM_MAX_SLOTS)
		return;

	mutex_lock(&marble_cam_lock);
	entry = &marble_cam_slots[slot];
	if (!entry->present) {
		mutex_unlock(&marble_cam_lock);
		return;
	}
	entry->sensor_state = sensor_state;
	entry->streamon_count = streamon_count;
	entry->streamoff_count = streamoff_count;
	entry->last_update_ns = ktime_get_boottime_ns();
	snap = *entry;
	mutex_unlock(&marble_cam_lock);

	marble_cam_notify_listener(slot, &snap);
}
EXPORT_SYMBOL_GPL(marble_cam_report_state);

void marble_cam_unregister_slot(u32 slot)
{
	struct marble_cam_sensor_info snap;

	if (slot >= MARBLE_CAM_MAX_SLOTS)
		return;

	mutex_lock(&marble_cam_lock);
	memset(&marble_cam_slots[slot], 0, sizeof(marble_cam_slots[slot]));
	marble_cam_slots[slot].slot = slot;
	marble_cam_slots[slot].last_update_ns = ktime_get_boottime_ns();
	snap = marble_cam_slots[slot];
	mutex_unlock(&marble_cam_lock);

	marble_cam_notify_listener(slot, &snap);
}
EXPORT_SYMBOL_GPL(marble_cam_unregister_slot);

int marble_cam_get_snapshot(struct marble_cam_sensor_info *out,
			    size_t max_slots)
{
	size_t i, n;

	if (!out || !max_slots)
		return -EINVAL;

	n = min_t(size_t, max_slots, MARBLE_CAM_MAX_SLOTS);
	mutex_lock(&marble_cam_lock);
	for (i = 0; i < n; i++)
		out[i] = marble_cam_slots[i];
	mutex_unlock(&marble_cam_lock);
	return (int)n;
}
EXPORT_SYMBOL_GPL(marble_cam_get_snapshot);

int marble_cam_register_listener(const struct marble_cam_listener *listener)
{
	int ret = 0;

	if (!listener || !listener->on_update)
		return -EINVAL;

	mutex_lock(&marble_cam_lock);
	if (rcu_access_pointer(marble_cam_listener_ptr)) {
		ret = -EBUSY;
		goto out;
	}
	rcu_assign_pointer(marble_cam_listener_ptr, listener);
out:
	mutex_unlock(&marble_cam_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(marble_cam_register_listener);

void marble_cam_unregister_listener(const struct marble_cam_listener *listener)
{
	bool removed = false;

	if (!listener)
		return;

	mutex_lock(&marble_cam_lock);
	if (rcu_access_pointer(marble_cam_listener_ptr) == listener) {
		rcu_assign_pointer(marble_cam_listener_ptr, NULL);
		removed = true;
	}
	mutex_unlock(&marble_cam_lock);

	if (removed)
		synchronize_srcu(&marble_cam_srcu);
}
EXPORT_SYMBOL_GPL(marble_cam_unregister_listener);
