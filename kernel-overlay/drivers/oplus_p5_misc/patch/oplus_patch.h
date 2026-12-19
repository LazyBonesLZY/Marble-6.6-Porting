/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _MARBLE_OPLUS_PATCH_H_
#define _MARBLE_OPLUS_PATCH_H_

#include <linux/list.h>
#include <linux/sched.h>
#include <linux/types.h>
#ifdef CONFIG_KPROBES
#include <linux/kprobes.h>
#endif

#define KPROBE_TYPE_KPROBE	0
#define KPROBE_TYPE_KRETPROBE	1
#define OPLUS_PATCH_SYM_MAX	65

struct log_entry {
	char comm[TASK_COMM_LEN];
	pid_t pid;
	char func[OPLUS_PATCH_SYM_MAX];
	s64 duration_ns;
};

struct hook_entry {
	struct list_head list;
	int type;
	int enabled;
	char name[OPLUS_PATCH_SYM_MAX];
#ifdef CONFIG_KPROBES
	struct kprobe kp;
	struct kretprobe rp;
#endif
};

#endif /* _MARBLE_OPLUS_PATCH_H_ */
