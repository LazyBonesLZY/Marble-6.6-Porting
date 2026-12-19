/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _MARBLE_OPLUS_MM_KEVENT_FB_H_
#define _MARBLE_OPLUS_MM_KEVENT_FB_H_

#include <linux/types.h>
#include "oplus_mm_kevent.h"

#define MM_KEVENT_MAX_PAYLOAD_SIZE		MAX_PAYLOAD_DATASIZE
#define MAX_FUNC_LINE_SIZE			128U

enum {
	MM_FB_KEY_RATELIMIT_NONE = 0,
	MM_FB_KEY_RATELIMIT_1MIN = 60 * 1000,
	MM_FB_KEY_RATELIMIT_5MIN = 60 * 5 * 1000,
	MM_FB_KEY_RATELIMIT_30MIN = 60 * 30 * 1000,
	MM_FB_KEY_RATELIMIT_1H = MM_FB_KEY_RATELIMIT_30MIN * 2,
	MM_FB_KEY_RATELIMIT_1DAY = MM_FB_KEY_RATELIMIT_1H * 24,
};

enum OPLUS_MM_DIRVER_FB_EVENT_MODULE {
	OPLUS_MM_DIRVER_FB_EVENT_DISPLAY = 0,
	OPLUS_MM_DIRVER_FB_EVENT_AUDIO,
	OPLUS_MM_DIRVER_FB_EVENT_VIDEO,
};

#define OPLUS_AUDIO_EVENTID_ADSP_CRASH		10001U
#define OPLUS_AUDIO_EVENTID_HEADSET_DET		10009U
#define OPLUS_AUDIO_EVENTID_ADSP_RECOVERY_FAIL	10045U
#define OPLUS_AUDIO_EVENTID_DAEMON		10050U
#define OPLUS_VIDEO_EVENTID_VCP_CRASH		11019U
#define OPLUS_DISPLAY_EVENTID_DRIVER_ERR	12002U
#define OPLUS_DISPLAY_EVENTID_GPU_FAULT		12005U
#define OPLUS_MM_EVENTID_TEST_OR_DEBUG		30000U
#define OPLUS_MM_EVENTID_MAX			39999U

#define FB_NONE		0
#define FB_LOW		1
#define FB_HIGH		2
#define FB_ERROR	3
#define FB_FATAL	4
#define FB_TEST		5
#define FB_LEVEL_MAX	6

typedef struct mm_fb_param_t {
	enum OPLUS_MM_DIRVER_FB_EVENT_MODULE module;
	unsigned int event_id;
	unsigned int level;
	unsigned int delay_s;
	unsigned int limit_ms;
	char fn_ln[MAX_FUNC_LINE_SIZE];
	char payload[MAX_PAYLOAD_DATASIZE];
} mm_fb_param;

int upload_mm_fb_kevent_to_atlas_limit(unsigned int event_id,
				       unsigned char *payload, int limit_ms);
int upload_mm_fb_kevent_limit(mm_fb_param *param);
int upload_mm_kevent_fb_data(unsigned int event_id, const char *payload);

#endif /* _MARBLE_OPLUS_MM_KEVENT_FB_H_ */
