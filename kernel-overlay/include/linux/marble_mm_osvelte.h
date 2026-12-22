/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_MARBLE_MM_OSVELTE_H
#define _LINUX_MARBLE_MM_OSVELTE_H

#include <linux/bitops.h>
#include <linux/seq_file.h>
#include <linux/types.h>

struct proc_dir_entry;

extern struct proc_dir_entry *oplus_mem_proc_dir;

struct marble_osvelte_gpu_ops {
	u64 (*get_pid_bytes)(pid_t pid);
	int (*show_procinfo)(struct seq_file *m);
};

int marble_osvelte_register_gpu_ops(const struct marble_osvelte_gpu_ops *ops);
void marble_osvelte_unregister_gpu_ops(const struct marble_osvelte_gpu_ops *ops);
u64 marble_osvelte_gpu_pid_bytes(pid_t pid);
int marble_osvelte_gpu_show(struct seq_file *m);

enum oplus_mm_scene_bit {
	MM_SCENE_CAMERA = 0,
	MM_SCENE_CAMERA_PREOPEN = 1,
	MM_SCENE_DISPLAY_OFF = 2,
	NR_MM_SCENE_BIT,
};

extern unsigned long marble_osvelte_scene_mask;

typedef void (*marble_osvelte_scene_cb_t)(enum oplus_mm_scene_bit scene, bool on);

int marble_osvelte_register_scene_cb(marble_osvelte_scene_cb_t cb);
void marble_osvelte_unregister_scene_cb(marble_osvelte_scene_cb_t cb);
void marble_osvelte_notify_scene(enum oplus_mm_scene_bit scene, bool on);

static inline bool marble_osvelte_test_scene(enum oplus_mm_scene_bit nr)
{
	return nr < NR_MM_SCENE_BIT && test_bit(nr, &marble_osvelte_scene_mask);
}

static inline void marble_osvelte_set_scene(enum oplus_mm_scene_bit nr, bool on)
{
	if (nr >= NR_MM_SCENE_BIT)
		return;
	if (on)
		set_bit(nr, &marble_osvelte_scene_mask);
	else
		clear_bit(nr, &marble_osvelte_scene_mask);
}

#endif /* _LINUX_MARBLE_MM_OSVELTE_H */
