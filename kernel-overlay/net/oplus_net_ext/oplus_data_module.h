/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Shared internal definitions for oplus_network_data_module.
 */

#ifndef _OPLUS_DATA_MODULE_H_
#define _OPLUS_DATA_MODULE_H_

#include <linux/types.h>
#include <linux/skbuff.h>

#define DPI_ID_APP_MASK		0xFFFF0000ULL
#define DPI_ID_FUNC_MASK	0xFFFFFF00ULL
#define DPI_IP_STREAM_MASK	0xFFFFFFFFULL
#define DPI_ID_UID_MASK		0xFFFFFFFF00000000ULL
#define DPI_ID_UID_BIT_OFFSET	32

#define DPI_ID_TMGP_SGAME_APP			0x10000ULL
#define DPI_ID_TMGP_SGAME_FUNC_GAME		0x10100ULL
#define DPI_ID_TMGP_SGAME_STREAM_GAME_DATA	0x10101ULL

#define DPI_ID_HEYTAP_MARKET_APP		0x20000ULL
#define DPI_ID_HEYTAP_MARKET_FUNC_DOWNLOAD	0x20100ULL
#define DPI_ID_HEYTAP_MARKET_STREAM_DL_DATA	0x20101ULL

#define DPI_ID_SYSTEM_APP			0x30000ULL
#define DPI_ID_LOG_KIT_FUNC			0x30100ULL
#define DPI_ID_LOG_KIT_STREAM_DATA		0x30101ULL

#define LIMIT_REDIRECT_MARK_MASK	0x000FFFFFU

enum dpi_type_e {
	DPI_TYPE_UNSPEC,
	DPI_TYPE_UID,
	DPI_TYPE_APP,
	DPI_TYPE_FUNC,
	DPI_TYPE_STREAM,
	DPI_TYPE_MAX,
};

enum dpi_match_state_e {
	DPI_MATCH_STATE_START,
	DPI_MATCH_STATE_MATCHING,
	DPI_MATCH_STATE_COMPLETE,
	DPI_MATCH_STATE_MAX,
};

enum comm_netlink_errcode_e {
	COMM_NETLINK_SUCC = 0,
	COMM_NETLINK_FAIL = 1,
	COMM_NETLINK_ERR_NONE_RECEIVER = 2,
	COMM_NETLINK_ERR_PARAM = 3,
	COMM_NETLINK_ERR_MEMORY = 4,
};

enum comm_netlink_event_id_e {
	COMM_NETLINK_EVENT_UNSPEC = 0,
	COMM_NETLINK_EVENT_SET_DPI_UID = 11,
	COMM_NETLINK_EVENT_GET_DPI_STREAM_SPEED = 12,
	COMM_NETLINK_EVENT_GET_ALL_UID_DPI_SPEED = 13,
	COMM_NETLINK_EVENT_SET_DPI_MATCH_ALL_UID = 14,
	COMM_NETLINK_EVENT_GET_WZRY_SERVER_IP = 51,
	COMM_NETLINK_EVENT_NOTIFY_WZRY_SERVER_IP = 52,
	COMM_NETLINK_EVENT_GET_WZRY_DATA = 53,
	COMM_NETLINK_EVENT_GET_WZRY_DELAY = 54,
	COMM_NETLINK_EVENT_SET_LOG_STREAM_IPADDR = 101,
	COMM_NETLINK_EVENT_MAX,
};

#define DPI_MAX_FILTER_ITEMS	32
#define DPI_MAX_LOG_IPS		10
#define DPI_MAX_HOSTNAME_LEN	128
#define WZRY_DELAY_RING_SIZE	10
#define WZRY_DOWN_MAX_COUNT	5

struct wzry_delay_item {
	u64 timestamp;
	u64 rx_ip_delay;
	u64 rx_udp_delay;
	u64 rx_user_delay;
	u64 tx_udp_delay;
	u64 tx_ip_delay;
	u64 tx_sched_delay;
	u32 down_packets;
	u32 up_packets;
	u64 down_delay_max[WZRY_DOWN_MAX_COUNT];
};

struct dpi_msg_header {
	u32 request_id;
	u32 ret_code;
	u32 event_id;
};

struct dpi_req_set_uid {
	u32 tmgp_sgame_uid;
	u32 logkit_uid;
	u32 heytap_market_uid;
};

struct dpi_req_get_speed {
	u32 ifidx[DPI_MAX_FILTER_ITEMS];
	u32 n_ifidx;
	u32 uid[DPI_MAX_FILTER_ITEMS];
	u32 n_uid;
	u64 speed_size;
};

struct dpi_req_set_log_ip {
	char hostname[DPI_MAX_HOSTNAME_LEN];
	u32 ipaddr[DPI_MAX_LOG_IPS];
	u32 n_ipaddr;
};

struct dpi_req_match_all {
	u32 enable;
};

struct dpi_request_msg {
	struct dpi_msg_header header;
	bool has_header;
	u32 data_case;
	union {
		struct dpi_req_set_uid set_uid;
		struct dpi_req_get_speed get_speed;
		struct dpi_req_set_log_ip set_log_ip;
		struct dpi_req_match_all match_all;
	};
};

struct dpi_speed_item {
	u32 type;
	u32 uid;
	u32 ifidx;
	u64 dpi_id;
	u64 rx_speed;
	u64 tx_speed;
};

struct dpi_tuple {
	union {
		u32 local_ip;
		u32 local_ipv6[4];
	};
	union {
		u32 peer_ip;
		u32 peer_ipv6[4];
	};
	u16 local_port;
	u16 peer_port;
	u8 protocol;
	u8 is_ipv6;
	u16 reserved;
};

struct dpi_match_data {
	struct dpi_tuple tuple;
	u32 if_idx;
	u32 uid;
	u64 socket_cookie;
	u64 update_time;
	enum dpi_match_state_e state;
	u64 dpi_result;
};

typedef int (*dpi_match_fn)(struct sk_buff *skb, int dir,
			    struct dpi_match_data *data);
typedef int (*dpi_notify_fn)(u64 dpi_id, int start_stop);
typedef int (*comm_nl_req_cb)(u32 event_id, const struct dpi_request_msg *req,
			      u8 **rsp_data, u32 *rsp_len);
typedef void (*comm_nl_free_cb)(void *data);

/* oplus_comm_netlink.c */
int comm_netlink_module_init(void);
void comm_netlink_unregister_family(void);
void comm_netlink_module_exit(void);
int comm_nl_register_request(u32 event_id, comm_nl_req_cb cb,
			     comm_nl_free_cb free_cb);
void comm_nl_unregister_request(u32 event_id);
int comm_nl_notify_event(const u8 *data, u32 len);
int comm_nl_pack_simple_rsp(const struct dpi_msg_header *hdr, u32 ret_code,
			    u8 **out_buf, u32 *out_len);
int comm_nl_pack_wzry_ip_rsp(const struct dpi_msg_header *hdr, u32 battle_ip,
			     u8 **out_buf, u32 *out_len);
int comm_nl_pack_wzry_ip_notify(u32 battle_ip, u8 **out_buf, u32 *out_len);
int comm_nl_pack_speed_rsp(const struct dpi_msg_header *hdr,
			   const struct dpi_speed_item *items, u32 count,
			   u8 **out_buf, u32 *out_len);
int comm_nl_pack_game_delay_rsp(const struct dpi_msg_header *hdr,
				const struct wzry_delay_item *items, u32 count,
				u8 **out_buf, u32 *out_len);

/* oplus_dpi_core.c */
int oplus_dpi_module_init(void);
void oplus_dpi_module_fini(void);
int oplus_dpi_register_app_match(u32 uid, dpi_match_fn fn);
int oplus_dpi_unregister_app_match(u32 uid);
int oplus_dpi_register_result_notify(u64 dpi_id, dpi_notify_fn fn);
int oplus_dpi_unregister_result_notify(u64 dpi_id);
u64 oplus_dpi_get_skb_id(struct sk_buff *skb, int dir, int in_dev);

/* oplus_dpi_apps.c */
extern u32 oplus_tmgp_sgame_uid;
int oplus_dpi_set_tmgp_sgame_uid(u32 uid);
int oplus_dpi_set_heytap_market_uid(u32 uid);
int oplus_dpi_set_system_uid(u32 uid);
int oplus_dpi_apps_init(void);
void oplus_dpi_apps_fini(void);

/* oplus_cls_dpi.c */
int oplus_cls_dpi_init(void);
void oplus_cls_dpi_exit(void);

#endif /* _OPLUS_DATA_MODULE_H_ */
