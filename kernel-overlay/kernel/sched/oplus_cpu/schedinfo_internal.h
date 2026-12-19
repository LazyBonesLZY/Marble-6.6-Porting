/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _MARBLE_SCHEDINFO_INTERNAL_H
#define _MARBLE_SCHEDINFO_INTERNAL_H

#include <linux/proc_fs.h>
#include <linux/sched.h>

bool si_privileged(void);

/* si_task_cpustats.c */
int si_task_cpustats_init(struct proc_dir_entry *task_info_dir);
void si_task_cpustats_exit(void);
void si_task_cpustats_on_runtime(struct task_struct *tsk, u64 runtime);

/* si_task_load.c */
int si_task_load_init(struct proc_dir_entry *task_info_dir);
void si_task_load_exit(void);
void si_task_load_on_runtime(struct task_struct *tsk, u64 runtime);

/* si_waker_identify.c */
int si_waker_identify_init(void);
void si_waker_identify_exit(void);

/* si_close_loop.c */
int si_close_loop_init(void);
void si_close_loop_exit(void);

#endif /* _MARBLE_SCHEDINFO_INTERNAL_H */
