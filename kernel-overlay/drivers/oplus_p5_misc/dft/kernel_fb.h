/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _MARBLE_OPLUS_KERNEL_FEEDBACK_H_
#define _MARBLE_OPLUS_KERNEL_FEEDBACK_H_

#include <linux/types.h>

typedef enum {
	FB_STABILITY = 0,
	FB_FS,
	FB_STORAGE,
	FB_SENSOR,
	FB_BOOT,
	FB_CAMERA,
	FB_TRI_STATE_KEY,
	PSW_BSP_KEYPAD,
	FB_MAX_TYPE = PSW_BSP_KEYPAD,
} fb_tag;

#define FB_STABILITY_ID_CRASH	"202007272030"
#define FB_SENSOR_ID_CRASH	"10004"
#define FB_SENSOR_ID_QMI	"202007272041"

struct kernel_packet_info {
	int type;
	char log_tag[32];
	char event_id[20];
	size_t payload_length;
	unsigned char payload[];
} __packed;

int fb_kevent_send_to_user(struct kernel_packet_info *userinfo);
int oplus_kevent_fb(fb_tag tag_id, const char *event_id,
		    unsigned char *payload);
int oplus_kevent_fb_str(fb_tag tag_id, const char *event_id,
			unsigned char *str);

#endif /* _MARBLE_OPLUS_KERNEL_FEEDBACK_H_ */
