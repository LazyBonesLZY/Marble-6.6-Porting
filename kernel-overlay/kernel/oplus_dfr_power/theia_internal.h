/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _THEIA_INTERNAL_H
#define _THEIA_INTERNAL_H

#include <linux/types.h>

#define THEIA_FAMILY_NAME		"theia_monitor"
#define THEIA_FAMILY_VERSION		1
#define THEIA_KEVENT_MODULE		"theia_kevent"

#define MAX_PAYLOAD_TAG_SIZE		128
#define MAX_PAYLOAD_EVENTID_SIZE	128
#define MAX_PAYLOAD_DATASIZE		1024

enum theia_attr_type {
	THEIA_ATTR_TYPE_UNDEFINED = 0,
	THEIA_ATTR_TYPE_COMMON_STRING,
	THEIA_ATTR_TYPE_DCS_MSG,
	THEIA_ATTR_TYPE_SEND_EVENT,
	__THEIA_ATTR_TYPE_MAX,
};
#define THEIA_ATTR_TYPE_MAX (__THEIA_ATTR_TYPE_MAX - 1)

enum theia_cmd_type {
	THEIA_CMD_UNSPEC = 0,
	THEIA_CMD_DOWNLINK,
	THEIA_CMD_UPLINK,
	__THEIA_CMD_MAX,
};
#define THEIA_CMD_MAX (__THEIA_CMD_MAX - 1)

enum theia_event_id {
	THEIA_EVENT_PWK_LIGHT_UP_MONITOR	= 0x0001,
	THEIA_EVENT_BRIGHT_SCREEN		= 0x0002,
	THEIA_EVENT_BLACK_SCREEN		= 0x0003,
	THEIA_EVENT_SF_FREEZE			= 0x0004,
	THEIA_EVENT_HUNGTASK			= 0x0101,
	THEIA_RECOVER_EVENT_PWK_KERNEL_MONITOR	= 0x1001,
	THEIA_RECOVER_EVENT_PWK_SYSTEM_MONITOR	= 0x1002,
};

struct theia_kevent_packet {
	int type;
	char tag[MAX_PAYLOAD_TAG_SIZE];
	char event_id[MAX_PAYLOAD_EVENTID_SIZE];
	size_t len;
	unsigned char data[];
} __packed;

int theia_kevent_init(void);
void theia_kevent_exit(void);
void theia_send_kevent(int type, const char *log_tag,
		       const char *event_id, const char *payload);
void theia_send_event(enum theia_event_id id, unsigned int log_info,
		      pid_t pid, const char *extra_info);
int theia_send_event_atomic(enum theia_event_id id, unsigned int log_info,
			    const char *extra_info);

int black_screen_timer_restart(void);
int bright_screen_timer_restart(void);
void set_pwk_flag(bool enable);

#endif /* _THEIA_INTERNAL_H */
