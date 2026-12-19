/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2022 Oplus. All rights reserved.
 * Marble 6.6 port: contention statistics enums and interfaces.
 */

#ifndef _KERN_LOCK_STAT_H_
#define _KERN_LOCK_STAT_H_

#include <linux/types.h>

enum lk_stat_type {
	LK_STAT_MUTEX = 0,
	LK_STAT_RWSEM_READ,
	LK_STAT_RWSEM_WRITE,
	LK_STAT_OSQ_MUTEX,
	LK_STAT_OSQ_RWSEM_READ,
	LK_STAT_OSQ_RWSEM_WRITE,
	LK_STAT_FUTEX_ART,
	LK_STAT_FUTEX_GC_COND,
	LK_STAT_LOCK_TYPES,
};

enum lk_watermark {
	LK_LOW_THRES = 0,
	LK_HIGH_THRES,
	LK_FATAL_THRES,
	LK_MAX_THRES,
};

enum lk_group_type {
	LK_GRP_UX = 0,
	LK_GRP_RT,
	LK_GRP_OT,
	LK_GRP_TYPES,
};

/* Wait kinds for boot_reliab_dir/contend_info & waiter_cnts. */
enum lk_reliab_type {
	LK_REL_MUTEX = 0,
	LK_REL_RWSEM,
	LK_REL_RTMUTEX,
	LK_REL_PCP_RWSEM,
	LK_REL_LOCK_TYPES,
};

void handle_wait_stats(int type, u64 time_ns);

#endif /* _KERN_LOCK_STAT_H_ */
