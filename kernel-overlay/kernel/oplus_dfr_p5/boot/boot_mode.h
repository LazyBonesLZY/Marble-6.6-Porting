/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2018-2020 Oplus. All rights reserved.
 */
#ifndef _OPLUS_BOOT_H
#define _OPLUS_BOOT_H

#include <linux/types.h>

enum {
	MSM_BOOT_MODE__NORMAL,
	MSM_BOOT_MODE__FASTBOOT,
	MSM_BOOT_MODE__RECOVERY,
	MSM_BOOT_MODE__FACTORY,
	MSM_BOOT_MODE__RF,
	MSM_BOOT_MODE__WLAN,
	MSM_BOOT_MODE__MOS,
	MSM_BOOT_MODE__CHARGE,
	MSM_BOOT_MODE__SILENCE,
	MSM_BOOT_MODE__SAU,
	MSM_BOOT_MODE__AGING = 998,
	MSM_BOOT_MODE__SAFE = 999,
};

bool qpnp_is_power_off_charging(void);
bool qpnp_is_charger_reboot(void);
bool op_is_monitorable_boot(void);
int get_boot_mode(void);

/* Internal init/exit helpers for merged oplus_bsp_boot_projectinfo module */
int oplus_boot_mode_init(void);
void oplus_boot_mode_exit(void);

#endif /* _OPLUS_BOOT_H */
