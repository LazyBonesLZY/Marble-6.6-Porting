/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_MARBLE_HW_BRIDGE_H
#define _LINUX_MARBLE_HW_BRIDGE_H

#include <linux/errno.h>
#include <linux/types.h>

struct module;

enum marble_haptic_param {
	MARBLE_HAPTIC_VMAX = 0,
	MARBLE_HAPTIC_GAIN,
	MARBLE_HAPTIC_F0,
	MARBLE_HAPTIC_RTP,
	MARBLE_HAPTIC_INDEX,
	MARBLE_HAPTIC_ACTIVATE_MODE,
	MARBLE_HAPTIC_LRA_RESISTANCE,
	MARBLE_HAPTIC_PARAM_MAX,
};

struct marble_haptic_ops {
	const char *name;
	struct module *owner;
	void *ctx;
	int (*read_param)(void *ctx, enum marble_haptic_param param, int *val);
	int (*write_param)(void *ctx, enum marble_haptic_param param,
			   unsigned int val);
};

#define MARBLE_AUDIO_PA_NAME_LEN	32

struct marble_audio_pa_info {
	u8 valid;
	int index;
	u32 channel;
	u32 chip_id;
	int status;
	u32 mute_st;
	u32 amppd_st;
	s32 cali_re;
	s32 cali_f0;
	s32 cali_q;
	u32 re_min;
	u32 re_max;
	s8 cali_result;
	u8 cali_check_st;
	u8 cur_prof;
	u8 set_prof;
	int dsm_state;
	u8 monitor_switch;
	s32 temp_pre_val;
	s32 vol_pre_val;
	char name[MARBLE_AUDIO_PA_NAME_LEN];
};

struct marble_audio_pa_ops {
	struct module *owner;
	void *ctx;
	int (*get_count)(void *ctx);
	int (*get_info)(void *ctx, int index,
			struct marble_audio_pa_info *info);
};

#define MARBLE_CAM_MAX_SLOTS		8
#define MARBLE_CAM_NAME_LEN		32

struct marble_cam_sensor_info {
	u8 present;
	u8 is_probe_succeed;
	u32 slot;
	u32 sensor_id;
	u32 slave_addr;
	u32 sensor_id_reg;
	u32 sensor_state;
	u32 streamon_count;
	u32 streamoff_count;
	u32 probe_ok_count;
	u32 probe_fail_count;
	u64 last_update_ns;
	char sensor_name[MARBLE_CAM_NAME_LEN];
	char dev_name[MARBLE_CAM_NAME_LEN];
};

typedef void (*marble_cam_listener_fn)(void *ctx, u32 slot,
				       const struct marble_cam_sensor_info *info);

struct marble_cam_listener {
	struct module *owner;
	void *ctx;
	marble_cam_listener_fn on_update;
};

#ifdef CONFIG_MARBLE_HW_BRIDGE
int marble_haptic_register_ops(const struct marble_haptic_ops *ops);
void marble_haptic_unregister_ops(const struct marble_haptic_ops *ops);
int marble_haptic_op_read(enum marble_haptic_param param, int *val,
			  char *name, size_t name_sz);
int marble_haptic_op_write(enum marble_haptic_param param, unsigned int val);

int marble_audio_pa_register_ops(const struct marble_audio_pa_ops *ops);
void marble_audio_pa_unregister_ops(const struct marble_audio_pa_ops *ops);
int marble_audio_pa_get_count(void);
int marble_audio_pa_get_info(int index, struct marble_audio_pa_info *info);

void marble_cam_report_probe(u32 slot, const char *sensor_name,
			     const char *dev_name, u32 sensor_id,
			     u32 slave_addr, u32 sensor_id_reg, bool ok);
void marble_cam_report_state(u32 slot, u32 sensor_state,
			     u32 streamon_count, u32 streamoff_count);
void marble_cam_unregister_slot(u32 slot);
int marble_cam_get_snapshot(struct marble_cam_sensor_info *out,
			    size_t max_slots);
int marble_cam_register_listener(const struct marble_cam_listener *listener);
void marble_cam_unregister_listener(const struct marble_cam_listener *listener);
#else
static inline int marble_haptic_register_ops(const struct marble_haptic_ops *ops)
{
	return 0;
}
static inline void marble_haptic_unregister_ops(const struct marble_haptic_ops *ops) { }
static inline int marble_haptic_op_read(enum marble_haptic_param param, int *val,
					char *name, size_t name_sz)
{
	return -ENODEV;
}
static inline int marble_haptic_op_write(enum marble_haptic_param param,
					 unsigned int val)
{
	return -ENODEV;
}

static inline int marble_audio_pa_register_ops(const struct marble_audio_pa_ops *ops)
{
	return 0;
}
static inline void marble_audio_pa_unregister_ops(const struct marble_audio_pa_ops *ops) { }
static inline int marble_audio_pa_get_count(void)
{
	return 0;
}
static inline int marble_audio_pa_get_info(int index,
					   struct marble_audio_pa_info *info)
{
	return -ENODEV;
}

static inline void marble_cam_report_probe(u32 slot, const char *sensor_name,
					   const char *dev_name, u32 sensor_id,
					   u32 slave_addr, u32 sensor_id_reg,
					   bool ok) { }
static inline void marble_cam_report_state(u32 slot, u32 sensor_state,
					   u32 streamon_count,
					   u32 streamoff_count) { }
static inline void marble_cam_unregister_slot(u32 slot) { }
static inline int marble_cam_get_snapshot(struct marble_cam_sensor_info *out,
					  size_t max_slots)
{
	return 0;
}
static inline int marble_cam_register_listener(
		const struct marble_cam_listener *listener)
{
	return 0;
}
static inline void marble_cam_unregister_listener(
		const struct marble_cam_listener *listener) { }
#endif

#endif /* _LINUX_MARBLE_HW_BRIDGE_H */
