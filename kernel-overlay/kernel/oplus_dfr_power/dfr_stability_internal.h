/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _DFR_STABILITY_INTERNAL_H
#define _DFR_STABILITY_INTERNAL_H

#include <linux/types.h>

/* keventupload generic netlink ABI */
#define OPLUS_KEVENT_FAMILY_NAME	"oplus_kevent"
#define OPLUS_KEVENT_FAMILY_VERSION	1
#define OPLUS_KEVENT_MAX_PAYLOAD	2048

enum oplus_kevent_cmd {
	OPLUS_KEVENT_CMD_UNSPEC = 0,
	OPLUS_KEVENT_CMD_REGISTER,
	OPLUS_KEVENT_CMD_UPLOAD,
	__OPLUS_KEVENT_CMD_MAX,
};
#define OPLUS_KEVENT_CMD_MAX (__OPLUS_KEVENT_CMD_MAX - 1)

enum oplus_kevent_attr {
	OPLUS_KEVENT_ATTR_UNSPEC = 0,
	OPLUS_KEVENT_ATTR_PID,
	OPLUS_KEVENT_ATTR_PACKET,
	OPLUS_KEVENT_ATTR_TAG,
	OPLUS_KEVENT_ATTR_EVENT_ID,
	OPLUS_KEVENT_ATTR_PAYLOAD,
	__OPLUS_KEVENT_ATTR_MAX,
};
#define OPLUS_KEVENT_ATTR_MAX (__OPLUS_KEVENT_ATTR_MAX - 1)

struct kernel_packet_info {
	int type;
	char log_tag[32];
	char event_id[20];
	size_t payload_length;
	unsigned char payload[];
} __packed;

/* frk_netlink generic netlink ABI */
#define OPLUS_FRK_FAMILY_NAME		"oplus_frk_nl"
#define OPLUS_FRK_FAMILY_VER		1

enum oplus_frk_event_no {
	THREAD_WATCHER_EVENT = 1,
	LOWMEM_WATCHER_EVENT = 2,
	PENDING_TRANSACTION_WATCHER_EVENT = 3,
};

enum oplus_frk_cmd {
	OPLUS_FRK_CMD_UNSPEC = 0,
	OPLUS_FRK_CMD_RECV,
	OPLUS_FRK_CMD_SEND,
	__OPLUS_FRK_CMD_MAX,
};
#define OPLUS_FRK_CMD_MAX (__OPLUS_FRK_CMD_MAX - 1)

enum oplus_frk_attr {
	OPLUS_FRK_ATTR_UNSPEC = 0,
	OPLUS_FRK_ATTR_MSG_GENL,
	__OPLUS_FRK_ATTR_MAX,
};
#define OPLUS_FRK_ATTR_MAX (__OPLUS_FRK_ATTR_MAX - 1)

/* Phoenix baseinfo */
struct phx_baseinfo {
	char stage[96];
	char error[96];
	char happen_time[64];
};

/* Exported symbols provided by oplus_bsp_dfr_stability.ko */
int kevent_send_to_user(struct kernel_packet_info *userinfo);
int phx_get_current_stage_len(void);
void phx_get_base_info(struct phx_baseinfo **baseinfo);
int phx_is_system_server_init_start(void);
int phx_is_system_boot_completed(void);
int phx_is_phoenix_boot_completed(void);
int phx_is_filesystem_ready(void);
int is_phoenix_enable(void);
void phx_set_boot_stage(const char *stage);
void phx_set_boot_error(const char *err_name);
void phx_monit(const char *monitoring_command);

/* Sub-module init/exit */
int dfr_keventupload_init(void);
void dfr_keventupload_exit(void);
int dfr_phoenix_init(void);
void dfr_phoenix_exit(void);
int dfr_shutdown_detect_init(void);
void dfr_shutdown_detect_exit(void);
int dfr_hung_task_init(void);
void dfr_hung_task_exit(void);
int dfr_fdleak_init(void);
void dfr_fdleak_exit(void);
int dfr_stability_helper_init(void);
void dfr_stability_helper_exit(void);

#endif /* _DFR_STABILITY_INTERNAL_H */
