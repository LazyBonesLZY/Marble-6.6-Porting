/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _MARBLE_FBG_INTERNAL_H
#define _MARBLE_FBG_INTERNAL_H

#include <linux/cred.h>
#include <linux/marble_sa.h>
#include <linux/proc_fs.h>

/* ColorOS ofb_stune_data boost types (matching donor frame_group.h) */
enum fbg_boost_type {
	BOOST_DEF_MIGR = 0,
	BOOST_DEF_FREQ,
	BOOST_UTIL_FRAME_RATE,
	BOOST_UTIL_MIN_THRESHOLD,
	BOOST_UTIL_MIN_OBTAIN_VIEW,
	BOOST_UTIL_MIN_TIMEOUT,
	BOOST_SF_IN_GPU,
	BOOST_SF_FREQ_NONGPU,
	BOOST_SF_MIGR_NONGPU,
	BOOST_SF_FREQ_GPU,
	BOOST_SF_MIGR_GPU,
	BOOST_ED_TASK_MID_DURATION,
	BOOST_ED_TASK_MID_UTIL,
	BOOST_ED_TASK_MAX_DURATION,
	BOOST_ED_TASK_MAX_UTIL,
	BOOST_ED_TASK_TIME_OUT_DURATION,
	BOOST_MAX_TYPE,
};

#define STUNE_DEF	0x444546
#define STUNE_SF	0x5346

struct ofb_stune_data {
	union {
		int level;
		int group_id;
	} m_rtg;
	int boost_freq;
	int boost_migr;
	int vutil_margin;
	int util_frame_rate;
	int util_min_threshold;
	int util_min_obtain_view;
	int util_min_timeout;
	int ed_task_boost_mid_duration;
	int ed_task_boost_mid_util;
	int ed_task_boost_max_duration;
	int ed_task_boost_max_util;
	int ed_task_boost_timeout_duration;
	int boost_sf_freq_nongpu;
	int boost_sf_migr_nongpu;
	int boost_sf_freq_gpu;
	int boost_sf_migr_gpu;
};
static_assert(sizeof(struct ofb_stune_data) == 68);

struct ofb_ctrl_cluster {
	pid_t tid;
	int cluster_id;
	char reserved[32];
};
static_assert(sizeof(struct ofb_ctrl_cluster) == 40);

enum fbg_group_id {
	SF_FRAME_GROUP_ID = 2,
	GAME_FRAME_GROUP_ID = 3,
	INPUTMETHOD_FRAME_GROUP_ID = 4,
	MULTI_FBG_ID = 5,
	MAX_NUM_FBG_ID = MULTI_FBG_ID + 5,
};

struct fbg_group_rt {
	bool active;
	bool rescue;
	bool obtain_view;
	u64 start;
	u64 until;
	u64 period;
	u64 curr_util;
	u64 prev_util;
	u32 cpu_mask;
	int stune[BOOST_MAX_TYPE];
	int vutil_margin;
};

bool fb_system(void);

/* fbg_sysctl.c */
int fbg_sysctl_init(void);
void fbg_sysctl_exit(void);
u32 fbg_sysctl_enabled(void);
u32 fbg_sysctl_debug(void);
u32 fbg_sysctl_slide(void);
u32 fbg_sysctl_input(void);

/* fbg_freq.c */
int fbg_freq_init(struct proc_dir_entry *fb_dir);
void fbg_freq_exit(void);
void fbg_freq_update_group(int id, bool active, bool rescue, bool obtain_view,
			   u64 start, u64 until, u64 period,
			   u64 curr_scale, u64 prev_scale, u32 cpu_mask);
void fbg_freq_kick(u32 cpu_mask);
int fbg_freq_apply_stune(const struct ofb_stune_data *d);
int fbg_freq_set_sf_gpu(int level);
void fbg_freq_set_cfbt_util_down(unsigned int q10);

#endif /* _MARBLE_FBG_INTERNAL_H */
