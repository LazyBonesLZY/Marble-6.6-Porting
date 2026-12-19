// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPlus DPI application matchers: TMGP SGame (0x10101), Heytap Market
 * (0x20101), and log kit stream (0x30101).
 */

#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/kernel.h>
#include <linux/skbuff.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/udp.h>

#include "oplus_data_module.h"

static const u8 s_tmgp_sgame_stream_magic[] = {
	0x01, 0x02, 0x00, 0x00, 0x9a, 0xbc, 0xde, 0xf0,
	0x00, 0x01, 0x1a, 0x3b,
};

u32 oplus_tmgp_sgame_uid;
static u32 s_heytap_market_uid;
static u32 s_log_kit_uid;
static u32 s_game_server_ip;

static DEFINE_SPINLOCK(s_log_lock);
static char s_log_hostname[DPI_MAX_HOSTNAME_LEN];
static u32 s_log_ips[DPI_MAX_LOG_IPS];
static u32 s_log_ip_count;

static void dpi_app_free(void *data)
{
	kfree(data);
}

static bool tmgp_is_game_udp_packet(struct sk_buff *skb, int dir,
				    u32 *server_ip)
{
	struct iphdr iph_buf;
	const struct iphdr *iph;
	struct udphdr udph_buf;
	const struct udphdr *udph;
	u8 magic[sizeof(s_tmgp_sgame_stream_magic)];
	const u8 *payload;
	int nh_off, l4_off;

	if (!dir || skb->protocol != htons(ETH_P_IP))
		return false;

	nh_off = skb_network_offset(skb);
	if (nh_off < 0)
		return false;
	iph = skb_header_pointer(skb, nh_off, sizeof(iph_buf), &iph_buf);
	if (!iph || iph->protocol != IPPROTO_UDP || iph->ihl < 5)
		return false;

	l4_off = nh_off + iph->ihl * 4;
	udph = skb_header_pointer(skb, l4_off, sizeof(udph_buf), &udph_buf);
	if (!udph)
		return false;
	if (ntohs(udph->len) < sizeof(struct udphdr) + sizeof(magic))
		return false;

	payload = skb_header_pointer(skb, l4_off + sizeof(struct udphdr),
				     sizeof(magic), magic);
	if (!payload)
		return false;
	if (memcmp(payload, s_tmgp_sgame_stream_magic, sizeof(magic)) != 0)
		return false;

	*server_ip = ntohl(iph->daddr);
	return true;
}

static int tmgp_sgame_match(struct sk_buff *skb, int dir,
			    struct dpi_match_data *data)
{
	u32 server_ip = 0;

	if (tmgp_is_game_udp_packet(skb, dir, &server_ip)) {
		data->dpi_result = DPI_ID_TMGP_SGAME_STREAM_GAME_DATA;
		data->state = DPI_MATCH_STATE_COMPLETE;
		if (server_ip != READ_ONCE(s_game_server_ip)) {
			u8 *buf = NULL;
			u32 len = 0;

			WRITE_ONCE(s_game_server_ip, server_ip);
			if (comm_nl_pack_wzry_ip_notify(server_ip, &buf, &len) ==
			    COMM_NETLINK_SUCC && buf) {
				comm_nl_notify_event(buf, len);
				kfree(buf);
			}
		}
		return 0;
	}

	data->dpi_result = DPI_ID_TMGP_SGAME_APP;
	data->state = DPI_MATCH_STATE_COMPLETE;
	return 0;
}

static int heytap_market_match(struct sk_buff *skb, int dir,
			       struct dpi_match_data *data)
{
	struct iphdr iph_buf;
	struct ipv6hdr ip6h_buf;
	const struct iphdr *iph;
	const struct ipv6hdr *ip6h;
	bool tcp_or_udp = false;

	if (skb->protocol == htons(ETH_P_IP)) {
		iph = skb_header_pointer(skb, skb_network_offset(skb),
					 sizeof(iph_buf), &iph_buf);
		if (iph && (iph->protocol == IPPROTO_TCP ||
			    iph->protocol == IPPROTO_UDP))
			tcp_or_udp = true;
	} else if (skb->protocol == htons(ETH_P_IPV6)) {
		ip6h = skb_header_pointer(skb, skb_network_offset(skb),
					  sizeof(ip6h_buf), &ip6h_buf);
		if (ip6h && (ip6h->nexthdr == IPPROTO_TCP ||
			     ip6h->nexthdr == IPPROTO_UDP))
			tcp_or_udp = true;
	}

	if (!dir && tcp_or_udp)
		data->dpi_result = DPI_ID_HEYTAP_MARKET_STREAM_DL_DATA;
	else
		data->dpi_result = DPI_ID_HEYTAP_MARKET_APP;
	data->state = DPI_MATCH_STATE_COMPLETE;
	return 0;
}

static int log_stream_match(struct sk_buff *skb, int dir,
			    struct dpi_match_data *data)
{
	struct iphdr iph_buf;
	const struct iphdr *iph;
	u32 addr, i, count;
	bool matched = false;

	if (skb->protocol != htons(ETH_P_IP))
		goto out_app;
	iph = skb_header_pointer(skb, skb_network_offset(skb),
				 sizeof(iph_buf), &iph_buf);
	if (!iph || iph->protocol != IPPROTO_TCP)
		goto out_app;

	addr = dir ? ntohl(iph->daddr) : ntohl(iph->saddr);
	spin_lock_bh(&s_log_lock);
	count = min_t(u32, s_log_ip_count, DPI_MAX_LOG_IPS);
	for (i = 0; i < count; i++) {
		if (s_log_ips[i] && s_log_ips[i] == addr) {
			matched = true;
			break;
		}
	}
	spin_unlock_bh(&s_log_lock);

	data->dpi_result = matched ? DPI_ID_LOG_KIT_STREAM_DATA :
				     DPI_ID_SYSTEM_APP;
	data->state = DPI_MATCH_STATE_COMPLETE;
	return 0;

out_app:
	data->dpi_result = DPI_ID_SYSTEM_APP;
	data->state = DPI_MATCH_STATE_COMPLETE;
	return 0;
}

static int update_uid_matcher(u32 *slot, u32 new_uid, dpi_match_fn fn)
{
	u32 old_uid = *slot;
	int ret = 0;

	if (old_uid == new_uid)
		return 0;
	if (old_uid)
		ret |= oplus_dpi_unregister_app_match(old_uid);
	if (new_uid)
		ret |= oplus_dpi_register_app_match(new_uid, fn);
	*slot = new_uid;
	return ret;
}

int oplus_dpi_set_tmgp_sgame_uid(u32 uid)
{
	return update_uid_matcher(&oplus_tmgp_sgame_uid, uid, tmgp_sgame_match);
}

int oplus_dpi_set_heytap_market_uid(u32 uid)
{
	return update_uid_matcher(&s_heytap_market_uid, uid,
				  heytap_market_match);
}

int oplus_dpi_set_system_uid(u32 uid)
{
	return update_uid_matcher(&s_log_kit_uid, uid, log_stream_match);
}

static int wzry_req_get_server_ip(u32 event_id,
				  const struct dpi_request_msg *req,
				  u8 **rsp_data, u32 *rsp_len)
{
	return comm_nl_pack_wzry_ip_rsp(&req->header,
					READ_ONCE(s_game_server_ip),
					rsp_data, rsp_len);
}

static int log_req_set_ip_addr(u32 event_id, const struct dpi_request_msg *req,
			       u8 **rsp_data, u32 *rsp_len)
{
	u32 count;

	if (req->data_case != 13)
		return COMM_NETLINK_ERR_PARAM;
	count = min_t(u32, req->set_log_ip.n_ipaddr, DPI_MAX_LOG_IPS);

	spin_lock_bh(&s_log_lock);
	strscpy(s_log_hostname, req->set_log_ip.hostname,
		sizeof(s_log_hostname));
	memset(s_log_ips, 0, sizeof(s_log_ips));
	if (count)
		memcpy(s_log_ips, req->set_log_ip.ipaddr, count * sizeof(u32));
	s_log_ip_count = count;
	spin_unlock_bh(&s_log_lock);

	return comm_nl_pack_simple_rsp(&req->header, COMM_NETLINK_SUCC,
				       rsp_data, rsp_len);
}

int oplus_dpi_apps_init(void)
{
	int ret;

	ret = comm_nl_register_request(COMM_NETLINK_EVENT_GET_WZRY_SERVER_IP,
				       wzry_req_get_server_ip, dpi_app_free);
	if (ret)
		return ret;
	ret = comm_nl_register_request(COMM_NETLINK_EVENT_SET_LOG_STREAM_IPADDR,
				       log_req_set_ip_addr, dpi_app_free);
	if (ret) {
		comm_nl_unregister_request(COMM_NETLINK_EVENT_GET_WZRY_SERVER_IP);
		return ret;
	}
	return 0;
}

void oplus_dpi_apps_fini(void)
{
	comm_nl_unregister_request(COMM_NETLINK_EVENT_SET_LOG_STREAM_IPADDR);
	comm_nl_unregister_request(COMM_NETLINK_EVENT_GET_WZRY_SERVER_IP);
	update_uid_matcher(&oplus_tmgp_sgame_uid, 0, tmgp_sgame_match);
	update_uid_matcher(&s_heytap_market_uid, 0, heytap_market_match);
	update_uid_matcher(&s_log_kit_uid, 0, log_stream_match);
}
