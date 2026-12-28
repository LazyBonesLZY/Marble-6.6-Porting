/* SPDX-License-Identifier: GPL-2.0-only */
/* ColorOS control words: sched_assist/{sa_sysfs,sa_priority,sa_pipeline}.c */
#define MSA_SET		BIT(7)
#define MSA_RESET	BIT(8)
#define MSA_SET_PRIO	BIT(9)
#ifndef MSA_PRIO_MAX
#define MSA_PRIO_MAX	10U
#endif
#define MSA_SLOTS	6

static int msa_update_ux(u32 old, u32 value, bool ioctl, u32 *next)
{
	u32 prio = old & MSA_PRIO, types = old & MSA_TYPES;
	u32 mask = value & MSA_TYPES;

	if ((value & ~(MSA_TYPES | MSA_PRIO | MSA_SET | MSA_RESET | MSA_SET_PRIO)) ||
	    (value >> 24) > MSA_PRIO_MAX ||
	    ((value & MSA_SET) && (value & MSA_RESET)) ||
	    (!ioctl && (value & MSA_RESET)))
		return -EINVAL;
	if (value & MSA_SET_PRIO)
		prio = value & MSA_PRIO;
	if (value & MSA_RESET) {
		types = mask;
	} else if (value & MSA_SET) {
		if (!ioctl && (value & MSA_PRIO))
			prio = value & MSA_PRIO;
		types = (mask || !ioctl) ? types | mask : 0;
	} else if (ioctl && (value & MSA_SET_PRIO)) {
		if (!types)
			return -EPERM;
	} else if (!value && !ioctl) {
		types &= MSA_ANIMATOR;
		prio = 0;
	} else {
		types = mask ? types & ~mask : 0;
	}
	if (!types)
		prio = 0;
	if ((prio >> 24) > MSA_PRIO_MAX)
		return -EINVAL;
	*next = prio | types;
	return 0;
}

static int msa_update_im(u32 old, int value, bool app, u32 *next)
{
	int bit = value > 64 ? value - 64 : value;
	u32 allowed = MSA_AUDIO | MSA_IM_SF | MSA_IM_RENDERENGINE | MSA_IM_WEBVIEW |
		      MSA_IM_CAMERA_HAL | MSA_IM_HWBINDER | MSA_IM_LAUNCHER |
		      MSA_IM_SS_LOCK_OWNER | MSA_IM_FORBID_SET_CPU_AFFINITY |
		      MSA_IM_SYSTEMSERVER | MSA_IM_MIDASD | MSA_IM_AUDIO_CAMERA_HAL |
		      MSA_IM_AFFINITY_THREAD | MSA_IM_TPD_SET_CPU_AFFINITY |
		      MSA_IM_COMPRESS_THREAD | MSA_IM_RENDER_THREAD |
		      MSA_IM_GC_DAEMON;

	if (bit <= 0 || bit > 19 || !(allowed & BIT(bit)))
		return -EOPNOTSUPP;
	if (app && !(BIT(bit) & (MSA_AUDIO | MSA_IM_RENDER_THREAD | MSA_IM_GC_DAEMON)))
		return -EPERM;
	*next = value > 64 ? old & ~BIT(bit) : old | BIT(bit);
	return 0;
}

static int msa_pipe_word(int code, unsigned int cpus, u32 *word)
{
	u32 ux = (5U << 24) | MSA_HEAVY;
	int cpu = code;

	if (code == -3 || code > 300) {
		ux = (10U << 24) | MSA_LIGHT;
		cpu = code == -3 ? -1 : code - 300;
	} else if (code == -2 || code > 200) {
		ux = (6U << 24) | MSA_LIGHT;
		cpu = code == -2 ? -1 : code - 200;
	}
	if (cpu != -1 && (cpu <= 0 || cpu >= cpus || cpu >= WALT_NR_CPUS))
		return -EINVAL;
	*word = ux | ((cpu + 1) << 8);
	return 0;
}

static u32 msa_scene_change(u32 old, u32 value)
{
	if (!value)
		return 0;
	return value & MSA_SET ? old | (value & ~MSA_SET) : old & ~value;
}
