/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _OPLUS_P5_KEYEVENT_HANDLER_H
#define _OPLUS_P5_KEYEVENT_HANDLER_H

#include <linux/notifier.h>

struct keyevent_notifier_param {
	unsigned int keycode;
	int down;
};

int keyevent_register_notifier(struct notifier_block *nb,
			       const unsigned int *events, size_t nr);
int keyevent_unregister_notifier(struct notifier_block *nb,
				 const unsigned int *events, size_t nr);

#endif /* _OPLUS_P5_KEYEVENT_HANDLER_H */
