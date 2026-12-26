/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _MARBLE_GAME_OPT_INTERNAL_H
#define _MARBLE_GAME_OPT_INTERNAL_H

#include <linux/cred.h>
#include <linux/proc_fs.h>

struct proc_dir_entry *marble_game_create_geas(const struct proc_ops *ops);
bool game_opt_privileged(void);
pid_t game_opt_current_tgid(void);
unsigned int game_opt_target_fps(void);
void game_opt_on_external_frame(u64 ts_ns, int buffer, bool missed);

/* game_rt_task.c */
int game_rt_task_init(struct proc_dir_entry *root);
void game_rt_task_exit(void);
void game_rt_task_on_bind(pid_t game_tgid, pid_t render_tid);
void game_rt_task_on_frame(u64 until_ns, bool rescue, bool boost);
void game_rt_task_clear_hints(void);

/* game_cpu_load.c */
int game_cpu_load_init(struct proc_dir_entry *root,
		       struct proc_dir_entry *task_boost);
void game_cpu_load_exit(void);
void game_cpu_load_on_bind(pid_t game_tgid);
void game_cpu_load_on_frame(u64 period_ns);

/* game_yield_rwsem.c */
int game_yield_rwsem_init(struct proc_dir_entry *root);
void game_yield_rwsem_exit(void);
void game_yield_rwsem_on_bind(pid_t game_tgid);
void game_yield_on_frame(u64 period_ns);

/* frame_detect.c */
int game_frame_detect_init(struct proc_dir_entry *root);
void game_frame_detect_exit(void);
void game_frame_detect_on_bind(pid_t game_tgid, pid_t render_tid);
void game_frame_detect_on_frame(u64 now_ns, u64 period_ns, bool late);
void game_frame_detect_reset(void);

#endif /* _MARBLE_GAME_OPT_INTERNAL_H */
