/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C), 2008-2020, OPLUS Mobile Comm Corp., Ltd
 * Marble Linux 6.6.165 port of OPlus RouterBoost game monitor.
 */
#ifndef OPLUS_ROUTER_BOOST_H_
#define OPLUS_ROUTER_BOOST_H_

#include <linux/types.h>

enum ROUTERBOOST_MSG {
	ROUTERBOOST_MSG_UNSPEC                      = 0,
	ROUTERBOOST_MSG_SET_ANDROID_PID             = 1,
	ROUTERBOOST_MSG_SET_KERNEL_DEBUG            = 2,
	ROUTERBOOST_MSG_SET_GAME_UID                = 3,
	ROUTERBOOST_MSG_REPOET_GAME_STREEM_INFO     = 4,
	ROUTERBOOST_MSG_SET_WLAN_INDEX              = 5,
	ROUTERBOOST_MSG_SET_GAME_PLAYING_STATE      = 6,
	ROUTERBOOST_MSG_REPOET_GAME_PKT_INFO        = 7,
	ROUTERBOOST_MSG_REPOET_GAME_PKT_INFO_FIN    = 8,
	__ROUTERBOOST_MSG_MAX
};

enum ROUTERBOOST_CMD {
	ROUTERBOOST_CMD_UNSPEC    = 0,
	ROUTERBOOST_CMD_DOWNLINK  = 1,
	ROUTERBOOST_CMD_UPLINK    = 2,
	__ROUTERBOOST_CMD_MAX
};

#define ROUTERBOOSt_MSG_MAX	(__ROUTERBOOST_MSG_MAX - 1)
#define ROUTERBOOST_CMD_MAX	(__ROUTERBOOST_CMD_MAX - 1)
#define ROUTERBOOST_FAMILY_VERSION	1
#define ROUTERBOOST_FAMILY	"routerboost"

#define WLAN0 "wlan0"
#define WLAN1 "wlan1"

extern int routerboost_debug;
extern int rb_prio_enable;
extern int rb_dscp_enable;
int routerboost_genl_msg_send_to_user(int msg_type, const void *payload, int payload_len);

void set_game_monitor_uid(u32 uid);
void set_game_monitor_wlan_index(u32 wlan_index);
void set_game_playing_state(u32 is_game_playing);

int routerboost_game_monitor_init(void);
void routerboost_game_monitor_exit(void);
#endif /* OPLUS_ROUTER_BOOST_H_ */
