/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) 2021 Oplus Technology (Shanghai) Corp., Ltd.
 */

#ifndef _OPLUS_IPA_THERMAL_H
#define _OPLUS_IPA_THERMAL_H

#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/types.h>
#include <linux/workqueue.h>

#define VIRTUAL_TEMP			45000
#define DEFAULT_SWITCH_ON_TEMP		37000
#define CDEV_GRANT_NUM			6
#define MAX_POWER_BUDGET		1000
#define MIN_POWER_BUDGET		(-1000)
#define CPU_POWER_MAX			9999
#define CLUSTER_NUM			6

#define IPA_POLL_MIN_MS			50
#define IPA_POLL_MAX_MS			60000
#define IPA_MAX_MIN_POWER_MW		1000000U
#define IPA_MAX_LIMIT_KHZ		10000000U
#define IPA_TEMP_MIN_MC			(-40000)
#define IPA_TEMP_MAX_MC			150000
#define IPA_DEFAULT_TEMP_MC		25000

struct oplus_ipa_param {
	s64 err_integral;
	s32 prev_err;
	int switch_on_temp;
	int control_temp;

	u32 sustainable_power;
	s32 k_po;
	s32 k_pu;
	s32 k_i;
	s32 k_d;
	s32 i_max;
	s32 integral_cutoff;

	u32 polling_delay_on;
	u32 polling_delay_off;

	bool switched_on;
	bool use_power_budget;
	int power_budget;
	bool use_thermalcontrol_limit;
	u32 cdev_min_power[CDEV_GRANT_NUM];
	u32 clt_state_limit[CLUSTER_NUM];
};

struct oplus_ipa_cluster_stat {
	int first_cpu;
	u32 ncpus;
	u32 cur_freq_khz;
	u32 max_freq_khz;
	u32 req_power_mw;
	u32 max_power_mw;
	u32 granted_power_mw;
	bool em_microwatts;
	bool em_valid;
};

struct oplus_ipa_telemetry {
	int temp_mc;
	const char *temp_source;
	u32 num_clusters;
	u32 total_req_power;
	u32 total_max_power;
	u32 pid_power_range;
	u32 total_granted_power;
	struct oplus_ipa_cluster_stat clusters[CLUSTER_NUM];
};

struct oplus_thermal_data {
	struct mutex lock;
	struct list_head node;
	struct delayed_work ipa_work;
	struct oplus_ipa_param ipa_param;
	struct oplus_ipa_telemetry telem;
	bool enabled;
	bool exiting;
	bool from_dt;
};

#endif /* _OPLUS_IPA_THERMAL_H */
