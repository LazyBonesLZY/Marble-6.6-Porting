// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPlus comm_netlink generic netlink transport with a minimal,
 * bounds-checked wire-compatible protobuf codec for netlink_msg.proto.
 */

#include <linux/atomic.h>
#include <linux/capability.h>
#include <linux/cred.h>
#include <linux/kernel.h>
#include <linux/list.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/wait.h>
#include <net/genetlink.h>

#include "oplus_data_module.h"

#define NETLINK_COMM_FAMILY_NAME	"comm_netlink"
#define NETLINK_COMM_FAMILY_VERSION	1
#define MAX_PB_RECURSION		2
#define MAX_NOTIFY_CLIENTS		64

enum comm_netlink_cmd_type_e {
	COMM_NETLINK_CMD_UNSPEC,
	COMM_NETLINK_CMD_DOWN,
	COMM_NETLINK_CMD_UP,
	__COMM_NETLINK_CMD_MAX,
};
#define COMM_NETLINK_CMD_MAX (__COMM_NETLINK_CMD_MAX - 1)

enum comm_netlink_msg_type_e {
	COMM_NETLINK_MSG_UNSPEC,
	COMM_NETLINK_MSG_REGISTER,
	COMM_NETLINK_MSG_UNREGISTER,
	COMM_NETLINK_MSG_REQUEST,
	COMM_NETLINK_MSG_RESPONSE,
	COMM_NETLINK_MSG_INFORM,
	COMM_NETLINK_MSG_NOTIFY,
	__COMM_NETLINK_MSG_MAX,
};
#define COMM_NETLINK_MSG_MAX (__COMM_NETLINK_MSG_MAX - 1)

struct req_node {
	struct hlist_node node;
	u32 id;
	atomic_t inflight;
	comm_nl_req_cb cb;
	comm_nl_free_cb free_cb;
};

struct notify_node {
	struct hlist_node node;
	u32 notify_pid;
};

static DEFINE_SPINLOCK(req_list_lock);
static DEFINE_SPINLOCK(notify_list_lock);
static HLIST_HEAD(req_list);
static DECLARE_WAIT_QUEUE_HEAD(req_unregister_wq);
static HLIST_HEAD(notify_list);
static u32 notify_count;

/* Minimal protobuf wire helpers */

static int pb_read_varint(const u8 *buf, size_t len, size_t *pos, u64 *out)
{
	u64 val = 0;
	unsigned int shift = 0;

	while (*pos < len) {
		u8 b = buf[(*pos)++];

		if (shift >= 64 || (shift == 63 && b > 1))
			return -EINVAL;
		val |= (u64)(b & 0x7f) << shift;
		if (!(b & 0x80)) {
			*out = val;
			return 0;
		}
		shift += 7;
	}
	return -EINVAL;
}

static int pb_skip_field(const u8 *buf, size_t len, size_t *pos, u32 wire)
{
	u64 v;

	switch (wire) {
	case 0:
		return pb_read_varint(buf, len, pos, &v);
	case 1:
		if (len - *pos < 8)
			return -EINVAL;
		*pos += 8;
		return 0;
	case 2:
		if (pb_read_varint(buf, len, pos, &v))
			return -EINVAL;
		if (v > len - *pos)
			return -EINVAL;
		*pos += (size_t)v;
		return 0;
	case 5:
		if (len - *pos < 4)
			return -EINVAL;
		*pos += 4;
		return 0;
	default:
		return -EINVAL;
	}
}

static int pb_read_bytes(const u8 *buf, size_t len, size_t *pos,
			 const u8 **sub, size_t *sub_len)
{
	u64 v;

	if (pb_read_varint(buf, len, pos, &v))
		return -EINVAL;
	if (v > len - *pos)
		return -EINVAL;
	*sub = buf + *pos;
	*sub_len = (size_t)v;
	*pos += (size_t)v;
	return 0;
}

static int pb_parse_header(const u8 *buf, size_t len, struct dpi_msg_header *hdr)
{
	size_t pos = 0;

	memset(hdr, 0, sizeof(*hdr));
	while (pos < len) {
		u64 tag, val;
		u32 field, wire;

		if (pb_read_varint(buf, len, &pos, &tag))
			return -EINVAL;
		field = (u32)(tag >> 3);
		wire = (u32)(tag & 0x7);
		if (wire == 0 && (field == 1 || field == 2 || field == 3)) {
			if (pb_read_varint(buf, len, &pos, &val))
				return -EINVAL;
			if (field == 1)
				hdr->request_id = (u32)val;
			else if (field == 2)
				hdr->ret_code = (u32)val;
			else
				hdr->event_id = (u32)val;
		} else if (pb_skip_field(buf, len, &pos, wire)) {
			return -EINVAL;
		}
	}
	return 0;
}

static int pb_parse_set_uid(const u8 *buf, size_t len,
			    struct dpi_req_set_uid *out)
{
	size_t pos = 0;

	memset(out, 0, sizeof(*out));
	while (pos < len) {
		u64 tag, val;
		u32 field, wire;

		if (pb_read_varint(buf, len, &pos, &tag))
			return -EINVAL;
		field = (u32)(tag >> 3);
		wire = (u32)(tag & 0x7);
		if (wire == 0 && (field >= 1 && field <= 3)) {
			if (pb_read_varint(buf, len, &pos, &val))
				return -EINVAL;
			if (field == 1)
				out->tmgp_sgame_uid = (u32)val;
			else if (field == 2)
				out->logkit_uid = (u32)val;
			else
				out->heytap_market_uid = (u32)val;
		} else if (pb_skip_field(buf, len, &pos, wire)) {
			return -EINVAL;
		}
	}
	return 0;
}

static int pb_parse_u32_packed_or_single(const u8 *buf, size_t len, size_t *pos,
					 u32 wire, u32 *arr, u32 *count,
					 u32 max_count)
{
	u64 val;

	if (wire == 0) {
		if (pb_read_varint(buf, len, pos, &val))
			return -EINVAL;
		if (*count < max_count)
			arr[(*count)++] = (u32)val;
		return 0;
	}
	if (wire == 2) {
		const u8 *sub;
		size_t sub_len, sub_pos = 0;

		if (pb_read_bytes(buf, len, pos, &sub, &sub_len))
			return -EINVAL;
		while (sub_pos < sub_len) {
			if (pb_read_varint(sub, sub_len, &sub_pos, &val))
				return -EINVAL;
			if (*count < max_count)
				arr[(*count)++] = (u32)val;
		}
		return 0;
	}
	return pb_skip_field(buf, len, pos, wire);
}

static int pb_parse_get_speed(const u8 *buf, size_t len,
			      struct dpi_req_get_speed *out, bool has_uid)
{
	size_t pos = 0;

	memset(out, 0, sizeof(*out));
	while (pos < len) {
		u64 tag, val;
		u32 field, wire;

		if (pb_read_varint(buf, len, &pos, &tag))
			return -EINVAL;
		field = (u32)(tag >> 3);
		wire = (u32)(tag & 0x7);
		if (field == 1) {
			if (pb_parse_u32_packed_or_single(buf, len, &pos, wire,
							  out->ifidx,
							  &out->n_ifidx,
							  DPI_MAX_FILTER_ITEMS))
				return -EINVAL;
		} else if (has_uid && field == 2) {
			if (pb_parse_u32_packed_or_single(buf, len, &pos, wire,
							  out->uid,
							  &out->n_uid,
							  DPI_MAX_FILTER_ITEMS))
				return -EINVAL;
		} else if (((has_uid && field == 3) || (!has_uid && field == 2)) &&
			   wire == 0) {
			if (pb_read_varint(buf, len, &pos, &val))
				return -EINVAL;
			out->speed_size = val;
		} else if (pb_skip_field(buf, len, &pos, wire)) {
			return -EINVAL;
		}
	}
	return 0;
}

static int pb_parse_set_log_ip(const u8 *buf, size_t len,
			       struct dpi_req_set_log_ip *out)
{
	size_t pos = 0;

	memset(out, 0, sizeof(*out));
	while (pos < len) {
		u64 tag;
		u32 field, wire;

		if (pb_read_varint(buf, len, &pos, &tag))
			return -EINVAL;
		field = (u32)(tag >> 3);
		wire = (u32)(tag & 0x7);
		if (field == 1 && wire == 2) {
			const u8 *sub;
			size_t sub_len, copy_len;

			if (pb_read_bytes(buf, len, &pos, &sub, &sub_len))
				return -EINVAL;
			copy_len = min_t(size_t, sub_len,
					 DPI_MAX_HOSTNAME_LEN - 1);
			memcpy(out->hostname, sub, copy_len);
			out->hostname[copy_len] = '\0';
		} else if (field == 2) {
			if (pb_parse_u32_packed_or_single(buf, len, &pos, wire,
							  out->ipaddr,
							  &out->n_ipaddr,
							  DPI_MAX_LOG_IPS))
				return -EINVAL;
		} else if (pb_skip_field(buf, len, &pos, wire)) {
			return -EINVAL;
		}
	}
	return 0;
}

static int pb_parse_match_all(const u8 *buf, size_t len,
			      struct dpi_req_match_all *out)
{
	size_t pos = 0;

	memset(out, 0, sizeof(*out));
	while (pos < len) {
		u64 tag, val;
		u32 field, wire;

		if (pb_read_varint(buf, len, &pos, &tag))
			return -EINVAL;
		field = (u32)(tag >> 3);
		wire = (u32)(tag & 0x7);
		if (field == 1 && wire == 0) {
			if (pb_read_varint(buf, len, &pos, &val))
				return -EINVAL;
			out->enable = (u32)val;
		} else if (pb_skip_field(buf, len, &pos, wire)) {
			return -EINVAL;
		}
	}
	return 0;
}

static int pb_parse_request_msg(const u8 *buf, size_t len,
				struct dpi_request_msg *req)
{
	size_t pos = 0;

	memset(req, 0, sizeof(*req));
	while (pos < len) {
		const u8 *sub;
		size_t sub_len;
		u64 tag;
		u32 field, wire;
		int ret = 0;

		if (pb_read_varint(buf, len, &pos, &tag))
			return -EINVAL;
		field = (u32)(tag >> 3);
		wire = (u32)(tag & 0x7);
		if (wire != 2) {
			if (pb_skip_field(buf, len, &pos, wire))
				return -EINVAL;
			continue;
		}
		if (pb_read_bytes(buf, len, &pos, &sub, &sub_len))
			return -EINVAL;
		switch (field) {
		case 1:
			ret = pb_parse_header(sub, sub_len, &req->header);
			if (!ret)
				req->has_header = true;
			break;
		case 11:
			req->data_case = 11;
			ret = pb_parse_set_uid(sub, sub_len, &req->set_uid);
			break;
		case 12:
			req->data_case = 12;
			ret = pb_parse_get_speed(sub, sub_len, &req->get_speed,
						 true);
			break;
		case 13:
			req->data_case = 13;
			ret = pb_parse_set_log_ip(sub, sub_len,
						  &req->set_log_ip);
			break;
		case 14:
			req->data_case = 14;
			ret = pb_parse_get_speed(sub, sub_len, &req->get_speed,
						 false);
			break;
		case 15:
			req->data_case = 15;
			ret = pb_parse_match_all(sub, sub_len, &req->match_all);
			break;
		default:
			break;
		}
		if (ret)
			return ret;
	}
	return req->has_header ? 0 : -EINVAL;
}

static size_t pb_varint_size(u64 v)
{
	size_t n = 1;

	while (v >= 0x80) {
		v >>= 7;
		n++;
	}
	return n;
}

static size_t pb_write_varint(u8 *dst, u64 v)
{
	size_t n = 0;

	while (v >= 0x80) {
		dst[n++] = (u8)((v & 0x7f) | 0x80);
		v >>= 7;
	}
	dst[n++] = (u8)v;
	return n;
}

static size_t pb_field_varint_size(u32 field, u64 v)
{
	return pb_varint_size(((u64)field << 3) | 0) + pb_varint_size(v);
}

static size_t pb_write_field_varint(u8 *dst, u32 field, u64 v)
{
	size_t n = pb_write_varint(dst, ((u64)field << 3) | 0);

	return n + pb_write_varint(dst + n, v);
}

static size_t pb_header_size(const struct dpi_msg_header *hdr)
{
	return pb_field_varint_size(1, hdr->request_id) +
	       pb_field_varint_size(2, hdr->ret_code) +
	       pb_field_varint_size(3, hdr->event_id);
}

static size_t pb_write_header_field(u8 *dst, const struct dpi_msg_header *hdr)
{
	size_t hlen = pb_header_size(hdr);
	size_t n = pb_write_varint(dst, (1ULL << 3) | 2);

	n += pb_write_varint(dst + n, hlen);
	n += pb_write_field_varint(dst + n, 1, hdr->request_id);
	n += pb_write_field_varint(dst + n, 2, hdr->ret_code);
	n += pb_write_field_varint(dst + n, 3, hdr->event_id);
	return n;
}

int comm_nl_pack_simple_rsp(const struct dpi_msg_header *hdr, u32 ret_code,
			    u8 **out_buf, u32 *out_len)
{
	struct dpi_msg_header rh = *hdr;
	size_t hlen, total;
	u8 *buf;

	rh.ret_code = ret_code;
	hlen = pb_header_size(&rh);
	total = 1 + pb_varint_size(hlen) + hlen;
	buf = kmalloc(total, GFP_ATOMIC);
	if (!buf)
		return COMM_NETLINK_ERR_MEMORY;
	*out_len = (u32)pb_write_header_field(buf, &rh);
	*out_buf = buf;
	return COMM_NETLINK_SUCC;
}

int comm_nl_pack_wzry_ip_rsp(const struct dpi_msg_header *hdr, u32 battle_ip,
			     u8 **out_buf, u32 *out_len)
{
	struct dpi_msg_header rh = *hdr;
	size_t hlen, sub_len, total, n;
	u8 *buf;

	rh.ret_code = COMM_NETLINK_SUCC;
	hlen = pb_header_size(&rh);
	sub_len = pb_field_varint_size(1, battle_ip);
	total = 1 + pb_varint_size(hlen) + hlen +
		pb_varint_size((12ULL << 3) | 2) + pb_varint_size(sub_len) +
		sub_len;
	buf = kmalloc(total, GFP_ATOMIC);
	if (!buf)
		return COMM_NETLINK_ERR_MEMORY;
	n = pb_write_header_field(buf, &rh);
	n += pb_write_varint(buf + n, (12ULL << 3) | 2);
	n += pb_write_varint(buf + n, sub_len);
	n += pb_write_field_varint(buf + n, 1, battle_ip);
	*out_buf = buf;
	*out_len = (u32)n;
	return COMM_NETLINK_SUCC;
}

int comm_nl_pack_wzry_ip_notify(u32 battle_ip, u8 **out_buf, u32 *out_len)
{
	struct dpi_msg_header hdr = {
		.request_id = 0,
		.ret_code = 0,
		.event_id = COMM_NETLINK_EVENT_NOTIFY_WZRY_SERVER_IP,
	};
	size_t hlen, sub_len, total, n;
	u8 *buf;

	hlen = pb_header_size(&hdr);
	sub_len = pb_field_varint_size(1, battle_ip);
	total = 1 + pb_varint_size(hlen) + hlen +
		pb_varint_size((11ULL << 3) | 2) + pb_varint_size(sub_len) +
		sub_len;
	buf = kmalloc(total, GFP_ATOMIC);
	if (!buf)
		return COMM_NETLINK_ERR_MEMORY;
	n = pb_write_header_field(buf, &hdr);
	n += pb_write_varint(buf + n, (11ULL << 3) | 2);
	n += pb_write_varint(buf + n, sub_len);
	n += pb_write_field_varint(buf + n, 1, battle_ip);
	*out_buf = buf;
	*out_len = (u32)n;
	return COMM_NETLINK_SUCC;
}

static size_t pb_speed_item_size(const struct dpi_speed_item *it)
{
	return pb_field_varint_size(1, it->type) +
	       pb_field_varint_size(2, it->uid) +
	       pb_field_varint_size(3, it->ifidx) +
	       pb_field_varint_size(4, it->dpi_id) +
	       pb_field_varint_size(5, it->rx_speed) +
	       pb_field_varint_size(6, it->tx_speed);
}

int comm_nl_pack_speed_rsp(const struct dpi_msg_header *hdr,
			   const struct dpi_speed_item *items, u32 count,
			   u8 **out_buf, u32 *out_len)
{
	struct dpi_msg_header rh = *hdr;
	size_t hlen, rsp_len = 0, total, n;
	u32 i;
	u8 *buf;

	rh.ret_code = COMM_NETLINK_SUCC;
	hlen = pb_header_size(&rh);
	for (i = 0; i < count; i++) {
		size_t ilen = pb_speed_item_size(&items[i]);

		rsp_len += 1 + pb_varint_size(ilen) + ilen;
	}
	total = 1 + pb_varint_size(hlen) + hlen +
		pb_varint_size((11ULL << 3) | 2) + pb_varint_size(rsp_len) +
		rsp_len;
	buf = kmalloc(total, GFP_ATOMIC);
	if (!buf)
		return COMM_NETLINK_ERR_MEMORY;
	n = pb_write_header_field(buf, &rh);
	n += pb_write_varint(buf + n, (11ULL << 3) | 2);
	n += pb_write_varint(buf + n, rsp_len);
	for (i = 0; i < count; i++) {
		size_t ilen = pb_speed_item_size(&items[i]);

		n += pb_write_varint(buf + n, (1ULL << 3) | 2);
		n += pb_write_varint(buf + n, ilen);
		n += pb_write_field_varint(buf + n, 1, items[i].type);
		n += pb_write_field_varint(buf + n, 2, items[i].uid);
		n += pb_write_field_varint(buf + n, 3, items[i].ifidx);
		n += pb_write_field_varint(buf + n, 4, items[i].dpi_id);
		n += pb_write_field_varint(buf + n, 5, items[i].rx_speed);
		n += pb_write_field_varint(buf + n, 6, items[i].tx_speed);
	}
	*out_buf = buf;
	*out_len = (u32)n;
	return COMM_NETLINK_SUCC;
}

static size_t pb_game_delay_item_size(const struct wzry_delay_item *it)
{
	size_t sz = pb_field_varint_size(1, it->timestamp) +
		    pb_field_varint_size(2, it->rx_ip_delay) +
		    pb_field_varint_size(3, it->rx_udp_delay) +
		    pb_field_varint_size(4, it->rx_user_delay) +
		    pb_field_varint_size(5, it->tx_udp_delay) +
		    pb_field_varint_size(6, it->tx_ip_delay) +
		    pb_field_varint_size(7, it->tx_sched_delay) +
		    pb_field_varint_size(8, it->down_packets) +
		    pb_field_varint_size(9, it->up_packets);
	u32 j;

	for (j = 0; j < WZRY_DOWN_MAX_COUNT; j++)
		sz += pb_field_varint_size(10, it->down_delay_max[j]);
	return sz;
}

int comm_nl_pack_game_delay_rsp(const struct dpi_msg_header *hdr,
				const struct wzry_delay_item *items, u32 count,
				u8 **out_buf, u32 *out_len)
{
	struct dpi_msg_header rh = *hdr;
	size_t hlen, rsp_len = 0, total, n;
	u32 i, j;
	u8 *buf;

	rh.ret_code = COMM_NETLINK_SUCC;
	hlen = pb_header_size(&rh);
	for (i = 0; i < count; i++) {
		size_t ilen = pb_game_delay_item_size(&items[i]);

		rsp_len += 1 + pb_varint_size(ilen) + ilen;
	}
	total = 1 + pb_varint_size(hlen) + hlen +
		pb_varint_size((13ULL << 3) | 2) + pb_varint_size(rsp_len) +
		rsp_len;
	buf = kmalloc(total, GFP_ATOMIC);
	if (!buf)
		return COMM_NETLINK_ERR_MEMORY;
	n = pb_write_header_field(buf, &rh);
	n += pb_write_varint(buf + n, (13ULL << 3) | 2);
	n += pb_write_varint(buf + n, rsp_len);
	for (i = 0; i < count; i++) {
		size_t ilen = pb_game_delay_item_size(&items[i]);

		n += pb_write_varint(buf + n, (1ULL << 3) | 2);
		n += pb_write_varint(buf + n, ilen);
		n += pb_write_field_varint(buf + n, 1, items[i].timestamp);
		n += pb_write_field_varint(buf + n, 2, items[i].rx_ip_delay);
		n += pb_write_field_varint(buf + n, 3, items[i].rx_udp_delay);
		n += pb_write_field_varint(buf + n, 4, items[i].rx_user_delay);
		n += pb_write_field_varint(buf + n, 5, items[i].tx_udp_delay);
		n += pb_write_field_varint(buf + n, 6, items[i].tx_ip_delay);
		n += pb_write_field_varint(buf + n, 7, items[i].tx_sched_delay);
		n += pb_write_field_varint(buf + n, 8, items[i].down_packets);
		n += pb_write_field_varint(buf + n, 9, items[i].up_packets);
		for (j = 0; j < WZRY_DOWN_MAX_COUNT; j++)
			n += pb_write_field_varint(buf + n, 10,
						   items[i].down_delay_max[j]);
	}
	*out_buf = buf;
	*out_len = (u32)n;
	return COMM_NETLINK_SUCC;
}

/* Request & notify registries */

int comm_nl_register_request(u32 event_id, comm_nl_req_cb cb,
			     comm_nl_free_cb free_cb)
{
	struct req_node *pos;

	if (!cb)
		return -EINVAL;

	spin_lock_bh(&req_list_lock);
	hlist_for_each_entry(pos, &req_list, node) {
		if (pos->id == event_id) {
			int ret = (pos->cb == cb) ? 0 : -EEXIST;

			spin_unlock_bh(&req_list_lock);
			return ret;
		}
	}
	pos = kmalloc(sizeof(*pos), GFP_ATOMIC);
	if (!pos) {
		spin_unlock_bh(&req_list_lock);
		return -ENOMEM;
	}
	INIT_HLIST_NODE(&pos->node);
	pos->id = event_id;
	atomic_set(&pos->inflight, 0);
	pos->cb = cb;
	pos->free_cb = free_cb;
	hlist_add_head(&pos->node, &req_list);
	spin_unlock_bh(&req_list_lock);
	return 0;
}

void comm_nl_unregister_request(u32 event_id)
{
	struct req_node *pos, *victim = NULL;
	struct hlist_node *next;

	spin_lock_bh(&req_list_lock);
	hlist_for_each_entry_safe(pos, next, &req_list, node) {
		if (pos->id == event_id) {
			hlist_del(&pos->node);
			victim = pos;
			break;
		}
	}
	spin_unlock_bh(&req_list_lock);

	if (victim) {
		wait_event(req_unregister_wq, atomic_read(&victim->inflight) == 0);
		kfree(victim);
	}
}

static int add_notify_client(u32 pid)
{
	struct notify_node *pos;

	if (!pid)
		return -EINVAL;

	spin_lock_bh(&notify_list_lock);
	hlist_for_each_entry(pos, &notify_list, node) {
		if (pos->notify_pid == pid) {
			spin_unlock_bh(&notify_list_lock);
			return 0;
		}
	}
	if (notify_count >= MAX_NOTIFY_CLIENTS) {
		spin_unlock_bh(&notify_list_lock);
		return -ENOSPC;
	}
	pos = kmalloc(sizeof(*pos), GFP_ATOMIC);
	if (!pos) {
		spin_unlock_bh(&notify_list_lock);
		return -ENOMEM;
	}
	INIT_HLIST_NODE(&pos->node);
	pos->notify_pid = pid;
	hlist_add_head(&pos->node, &notify_list);
	notify_count++;
	spin_unlock_bh(&notify_list_lock);
	return 0;
}

static void del_notify_client(u32 pid)
{
	struct notify_node *pos;
	struct hlist_node *next;

	spin_lock_bh(&notify_list_lock);
	hlist_for_each_entry_safe(pos, next, &notify_list, node) {
		if (pos->notify_pid == pid) {
			hlist_del(&pos->node);
			notify_count--;
			kfree(pos);
			break;
		}
	}
	spin_unlock_bh(&notify_list_lock);
}

static struct genl_family comm_genl_family;

static int send_one_msg(u32 pid, u16 attr_type, const u8 *data, u32 len)
{
	struct sk_buff *skb;
	void *head;
	int ret;

	if (!pid || !data || !len)
		return -EINVAL;

	skb = genlmsg_new(nla_total_size(len), GFP_ATOMIC);
	if (!skb)
		return -ENOMEM;
	head = genlmsg_put(skb, pid, 0, &comm_genl_family, 0,
			   COMM_NETLINK_CMD_UP);
	if (!head || nla_put(skb, attr_type, len, data)) {
		nlmsg_free(skb);
		return -EMSGSIZE;
	}
	genlmsg_end(skb, head);
	ret = genlmsg_unicast(&init_net, skb, pid);
	return ret < 0 ? ret : 0;
}

int comm_nl_notify_event(const u8 *data, u32 len)
{
	u32 pids[MAX_NOTIFY_CLIENTS];
	struct notify_node *pos;
	u32 count = 0, i;

	if (!data || !len)
		return -EINVAL;

	spin_lock_bh(&notify_list_lock);
	hlist_for_each_entry(pos, &notify_list, node) {
		if (count < MAX_NOTIFY_CLIENTS)
			pids[count++] = pos->notify_pid;
	}
	spin_unlock_bh(&notify_list_lock);

	for (i = 0; i < count; i++) {
		if (send_one_msg(pids[i], COMM_NETLINK_MSG_NOTIFY,
				 data, len) == -ECONNREFUSED)
			del_notify_client(pids[i]);
	}
	return 0;
}

static int comm_netlink_handle_request(u32 pid, const u8 *data, size_t len)
{
	struct dpi_request_msg *req;
	struct req_node *pos;
	comm_nl_req_cb cb = NULL;
	comm_nl_free_cb free_cb = NULL;
	u8 *rsp = NULL;
	u32 rsp_len = 0;
	int ret;

	req = kzalloc(sizeof(*req), GFP_KERNEL);
	if (!req)
		return -ENOMEM;
	if (pb_parse_request_msg(data, len, req)) {
		kfree(req);
		return -EINVAL;
	}

	{
		struct req_node *matched = NULL;

		spin_lock_bh(&req_list_lock);
		hlist_for_each_entry(pos, &req_list, node) {
			if (pos->id == req->header.event_id) {
				atomic_inc(&pos->inflight);
				matched = pos;
				cb = pos->cb;
				free_cb = pos->free_cb;
				break;
			}
		}
		spin_unlock_bh(&req_list_lock);
		pos = matched;
	}

	if (!cb) {
		ret = comm_nl_pack_simple_rsp(&req->header,
					      COMM_NETLINK_ERR_NONE_RECEIVER,
					      &rsp, &rsp_len);
		if (ret == COMM_NETLINK_SUCC && rsp) {
			send_one_msg(pid, COMM_NETLINK_MSG_RESPONSE,
				     rsp, rsp_len);
			kfree(rsp);
		}
		kfree(req);
		return 0;
	}

	ret = cb(req->header.event_id, req, &rsp, &rsp_len);
	if (ret != COMM_NETLINK_SUCC) {
		u8 *err_rsp = NULL;
		u32 err_len = 0;

		if (comm_nl_pack_simple_rsp(&req->header, (u32)ret,
					    &err_rsp, &err_len) ==
		    COMM_NETLINK_SUCC && err_rsp) {
			send_one_msg(pid, COMM_NETLINK_MSG_RESPONSE,
				     err_rsp, err_len);
			kfree(err_rsp);
		}
	} else if (rsp && rsp_len) {
		send_one_msg(pid, COMM_NETLINK_MSG_RESPONSE, rsp, rsp_len);
	}
	if (rsp && free_cb)
		free_cb(rsp);
	if (pos && atomic_dec_and_test(&pos->inflight))
		wake_up_all(&req_unregister_wq);
	kfree(req);
	return 0;
}

static int comm_netlink_recv_msg(struct sk_buff *skb, struct genl_info *info)
{
	struct nlattr *nla;
	int rem;
	u32 pid;

	if (!info || !info->genlhdr || !info->snd_portid)
		return -EINVAL;
	if (!uid_eq(current_uid(), GLOBAL_ROOT_UID) &&
	    !uid_eq(current_uid(), KUIDT_INIT(1000)) &&
	    !ns_capable(genl_info_net(info)->user_ns, CAP_NET_ADMIN))
		return -EPERM;
	nla = genlmsg_data(info->genlhdr);
	rem = genlmsg_len(info->genlhdr);
	if (!nla_ok(nla, rem))
		return -EINVAL;
	pid = info->snd_portid;

	switch (nla_type(nla)) {
	case COMM_NETLINK_MSG_REGISTER:
		return add_notify_client(pid);
	case COMM_NETLINK_MSG_UNREGISTER:
		del_notify_client(pid);
		return 0;
	case COMM_NETLINK_MSG_REQUEST:
		return comm_netlink_handle_request(pid, nla_data(nla),
						   nla_len(nla));
	case COMM_NETLINK_MSG_INFORM:
		return 0;
	default:
		return -EINVAL;
	}
}

static const struct genl_ops comm_genl_ops[] = {
	{
		.cmd = COMM_NETLINK_CMD_DOWN,
		.flags = 0,
		.doit = comm_netlink_recv_msg,
	},
};

static struct genl_family comm_genl_family = {
	.name = NETLINK_COMM_FAMILY_NAME,
	.version = NETLINK_COMM_FAMILY_VERSION,
	.module = THIS_MODULE,
	.maxattr = COMM_NETLINK_MSG_MAX,
	.ops = comm_genl_ops,
	.n_ops = ARRAY_SIZE(comm_genl_ops),
	.resv_start_op = COMM_NETLINK_CMD_MAX + 1,
};

static bool comm_genl_registered;

int comm_netlink_module_init(void)
{
	int ret = genl_register_family(&comm_genl_family);

	if (!ret)
		comm_genl_registered = true;
	return ret;
}

void comm_netlink_unregister_family(void)
{
	if (comm_genl_registered) {
		genl_unregister_family(&comm_genl_family);
		comm_genl_registered = false;
	}
}

void comm_netlink_module_exit(void)
{
	struct notify_node *npos;
	struct req_node *rpos;
	struct hlist_node *next;

	comm_netlink_unregister_family();

	spin_lock_bh(&notify_list_lock);
	hlist_for_each_entry_safe(npos, next, &notify_list, node) {
		hlist_del(&npos->node);
		kfree(npos);
	}
	notify_count = 0;
	spin_unlock_bh(&notify_list_lock);

	{
		HLIST_HEAD(victims);

		spin_lock_bh(&req_list_lock);
		hlist_move_list(&req_list, &victims);
		spin_unlock_bh(&req_list_lock);

		hlist_for_each_entry_safe(rpos, next, &victims, node) {
			hlist_del(&rpos->node);
			wait_event(req_unregister_wq, atomic_read(&rpos->inflight) == 0);
			kfree(rpos);
		}
	}
}
