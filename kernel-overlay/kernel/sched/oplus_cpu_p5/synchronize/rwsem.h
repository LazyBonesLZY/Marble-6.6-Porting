/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2020-2022 Oplus. All rights reserved.
 * Marble 6.6 port: rw_semaphore::android_oem_data1 is intentionally untouched.
 */

#ifndef __OPLUS_RWSEM_H__
#define __OPLUS_RWSEM_H__

#include <linux/types.h>

struct lk_rwsem_osq_state {
	u64 start_ns;
	u64 budget_ns;
	u64 attempts;
	u64 taken;
	u64 timeouts;
	u64 deferred;
	unsigned int loops;
	bool expired;
};

#endif /* __OPLUS_RWSEM_H__ */
