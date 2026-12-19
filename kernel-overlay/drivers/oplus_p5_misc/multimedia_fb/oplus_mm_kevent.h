/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _MARBLE_OPLUS_MM_KEVENT_H_
#define _MARBLE_OPLUS_MM_KEVENT_H_

#include <linux/types.h>

#define MAX_PAYLOAD_TAG			128U
#define MAX_PAYLOAD_EVENTID		128U
#define MAX_PAYLOAD_DATASIZE		512U

#define MM_KEVENT_MODULE_SIZE_MAX	16U
#define MM_KEVENT_MODULE_LEN_MAX	64U

#define MM_KEVENT_BAD_VALUE		(-1)
#define MM_KEVENT_NO_ERROR		0

#define OPLUS_NETLINK_MM_DBG_LV1	0x1
#define OPLUS_NETLINK_MM_DBG_LV2	0x2

#define DP_FB_EVENT			"mm_kevent_dp"
#define ATLAS_FB_EVENT			"mm_kevent_atlas"

struct mm_kevent_module {
	u32 pid;
	char modl[MM_KEVENT_MODULE_LEN_MAX];
};

typedef void (*mm_kevent_recv_user_func)(int type, int flags, char *data);

struct mm_kevent_packet {
	int type;
	char tag[MAX_PAYLOAD_TAG];
	char event_id[MAX_PAYLOAD_EVENTID];
	size_t len;
	unsigned char data[];
} __packed;

int mm_fb_kevent_send_to_user(struct mm_kevent_packet *userinfo);
void mm_fb_kevent_set_recv_user(mm_kevent_recv_user_func recv_func);

#endif /* _MARBLE_OPLUS_MM_KEVENT_H_ */
