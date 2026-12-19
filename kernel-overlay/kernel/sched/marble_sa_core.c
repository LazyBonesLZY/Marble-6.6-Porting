// SPDX-License-Identifier: GPL-2.0-only
/* Non-modular readers (including block I/O) must not depend on a .ko. */
#include <linux/export.h>
#include <linux/marble_sa.h>

struct marble_sa_policy marble_sa;
EXPORT_SYMBOL_GPL(marble_sa);

u32 marble_eas_iowait_skip_min = 1;
EXPORT_SYMBOL_GPL(marble_eas_iowait_skip_min);
