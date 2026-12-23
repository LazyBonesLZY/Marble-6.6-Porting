/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _MARBLE_MIDAS_INTERNAL_H
#define _MARBLE_MIDAS_INTERNAL_H

#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/mutex.h>
#include <linux/proc_fs.h>
#include <linux/sched.h>
#include <linux/spinlock.h>

#define MIDAS_DEV_VERSION	3
#define MIDAS_MAX_DEVS		1
#define MIDAS_ENTRY_MAX		128
#define MIDAS_BUF_NUM		2
#define MIDAS_STATE_MAX		60
#define MIDAS_CPU_MAX		8
#define MIDAS_CLUSTER_NR	3

enum midas_mmap_type {
	MMAP_CPU = 0,
	MMAP_MEM,
	MMAP_OCH,
	MMAP_TYPE_MAX,
};

enum {
	MIDAS_ID_PID = 0,
	MIDAS_ID_TGID,
	MIDAS_ID_PROC_TOTAL,
	MIDAS_ID_UID = 2,
	MIDAS_ID_TOTAL,
};

struct midas_id_entry {
	unsigned int id[MIDAS_ID_TOTAL];
	unsigned int type;
	char name[MIDAS_ID_PROC_TOTAL][TASK_COMM_LEN];
	unsigned long long time_in_state[MIDAS_STATE_MAX];
};

struct midas_cpu_entry {
	unsigned long long time_in_state[MIDAS_STATE_MAX];
};

struct midas_cpu_mmap_data {
	unsigned int cnt;
	struct midas_id_entry entrys[MIDAS_ENTRY_MAX];
	struct midas_cpu_entry cpu_entrys[MIDAS_CPU_MAX];
};

struct midas_cpu_mmap_pool {
	struct midas_cpu_mmap_data buf[MIDAS_BUF_NUM];
};

struct midas_och_item {
	unsigned int freq_khz;
	unsigned int voltage_mv;
	unsigned long long time_ms;
};

struct midas_cpu_och_data {
	unsigned int cnt;
	struct midas_och_item info[MIDAS_STATE_MAX];
};

struct midas_mem_mmap_data {
	unsigned long totalram_kb;
	unsigned long freeram_kb;
	unsigned long bufferram_kb;
	unsigned long sharedram_kb;
	unsigned long totalswap_kb;
	unsigned long freeswap_kb;
	unsigned long mem_unit;
};

struct midas_priv_info {
	int type;
	struct mutex lock;
	unsigned int buf_idx;
	void *mmap_addr;
	size_t mmap_size;
};

bool midas_privileged(void);

/* midas_cpu.c */
int midas_cpu_init(struct proc_dir_entry *dir);
void midas_cpu_exit(void);
void midas_cpu_on_runtime(struct task_struct *tsk, u64 runtime);
int midas_ioctl_get_time_in_state(void *kdata, struct midas_priv_info *info);
int midas_ioctl_get_och(void *kdata, struct midas_priv_info *info);

/* midas_mem.c */
int midas_ioctl_get_meminfo(void *kdata, struct midas_priv_info *info);
int midas_ioctl_get_totalmem(void *kdata, struct midas_priv_info *info);

/* midas_binder_stats.c */
int binder_stats_dev_init(void);
void binder_stats_dev_exit(void);

#endif /* _MARBLE_MIDAS_INTERNAL_H */
