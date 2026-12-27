// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPlus DPI application matchers: TMGP SGame (0x10101), Heytap Market
 * (0x20101), and log kit stream (0x30101).
 */

#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/kernel.h>
#include <linux/mutex.h>
#include <linux/netfilter.h>
#include <linux/netfilter_ipv4.h>
#include <linux/netfilter_ipv6.h>
#include <linux/skbuff.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/sysctl.h>
#include <linux/timekeeping.h>
#include <linux/timer.h>
#include <linux/udp.h>
#include <net/sock.h>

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

/* TMGP SGame battle-stream stats & delay ring (donor wzry_stats parity,
 * zero kprobes; tracks inter-packet intervals via NF hooks only while active).
 */
struct wzry_delay_accum {
	u64 last_rx_ns;
	u64 last_tx_ns;
	u64 max_rx_gap_ns;
	u64 max_tx_gap_ns;
	u32 up_packets;
	u32 down_packets;
	u64 down_delay_max[WZRY_DOWN_MAX_COUNT];
};

static DEFINE_SPINLOCK(s_wzry_lock);
static struct wzry_delay_item s_wzry_ring[WZRY_DELAY_RING_SIZE];
static u32 s_wzry_ring_head;
static u32 s_wzry_ring_count;
static struct wzry_delay_accum s_wzry_cur;
static int s_wzry_debug;
static int s_wzry_delay_intvl = 1;
static int s_wzry_up_calc;
static int s_wzry_down_calc;
static bool s_wzry_active;
static bool s_wzry_unloading;
static struct timer_list s_wzry_timer;
static struct ctl_table_header *s_wzry_sysctl_hdr;

static void wzry_save_top_delay(u64 *arr, u64 val)
{
	int i, j;

	for (i = WZRY_DOWN_MAX_COUNT - 1; i >= 0; i--) {
		if (arr[i] < val)
			continue;
		break;
	}
	if (i < WZRY_DOWN_MAX_COUNT - 2) {
		for (j = WZRY_DOWN_MAX_COUNT - 1; j >= i + 2; j--)
			arr[j] = arr[j - 1];
	}
	if (i < WZRY_DOWN_MAX_COUNT - 1)
		arr[i + 1] = val;
}

static void wzry_nf_record(struct sk_buff *skb, int dir)
{
	struct sock *sk;
	u32 game_uid;
	u64 now_ns, gap;

	if (!skb || !READ_ONCE(s_wzry_active))
		return;
	game_uid = READ_ONCE(oplus_tmgp_sgame_uid);
	if (!game_uid)
		return;
	sk = skb_to_full_sk(skb);
	if (sk && sk_fullsock(sk)) {
		if (__kuid_val(READ_ONCE(sk->sk_uid)) != game_uid)
			return;
	} else if (dir) {
		return;
	}
	if (oplus_dpi_get_skb_id(skb, dir, 0) !=
	    DPI_ID_TMGP_SGAME_STREAM_GAME_DATA)
		return;

	spin_lock_bh(&s_wzry_lock);
	/* Sample in update order so concurrent packets cannot rewind last_*_ns. */
	now_ns = ktime_get_boottime_ns();
	if (dir) {
		if (s_wzry_cur.last_tx_ns && now_ns > s_wzry_cur.last_tx_ns) {
			gap = now_ns - s_wzry_cur.last_tx_ns;
			if (gap > s_wzry_cur.max_tx_gap_ns)
				s_wzry_cur.max_tx_gap_ns = gap;
		}
		s_wzry_cur.last_tx_ns = now_ns;
		s_wzry_cur.up_packets++;
		s_wzry_up_calc = 1;
	} else {
		if (s_wzry_cur.last_rx_ns && now_ns > s_wzry_cur.last_rx_ns) {
			gap = now_ns - s_wzry_cur.last_rx_ns;
			if (gap > s_wzry_cur.max_rx_gap_ns)
				s_wzry_cur.max_rx_gap_ns = gap;
			wzry_save_top_delay(s_wzry_cur.down_delay_max, gap);
		}
		s_wzry_cur.last_rx_ns = now_ns;
		s_wzry_cur.down_packets++;
		s_wzry_down_calc = 1;
	}
	spin_unlock_bh(&s_wzry_lock);
}

static unsigned int wzry_in_hook(void *priv, struct sk_buff *skb,
				 const struct nf_hook_state *state)
{
	wzry_nf_record(skb, 0);
	return NF_ACCEPT;
}

static unsigned int wzry_out_hook(void *priv, struct sk_buff *skb,
				  const struct nf_hook_state *state)
{
	wzry_nf_record(skb, 1);
	return NF_ACCEPT;
}

static struct nf_hook_ops s_wzry_nf_ops[] __read_mostly = {
	{
		.hook = wzry_in_hook,
		.pf = NFPROTO_IPV4,
		.hooknum = NF_INET_LOCAL_IN,
		.priority = NF_IP_PRI_FILTER + 1,
	},
	{
		.hook = wzry_out_hook,
		.pf = NFPROTO_IPV4,
		.hooknum = NF_INET_POST_ROUTING,
		.priority = NF_IP_PRI_FILTER + 1,
	},
	{
		.hook = wzry_in_hook,
		.pf = NFPROTO_IPV6,
		.hooknum = NF_INET_LOCAL_IN,
		.priority = NF_IP_PRI_FILTER + 1,
	},
	{
		.hook = wzry_out_hook,
		.pf = NFPROTO_IPV6,
		.hooknum = NF_INET_POST_ROUTING,
		.priority = NF_IP_PRI_FILTER + 1,
	},
};

static void wzry_delay_timer_cb(struct timer_list *t)
{
	struct wzry_delay_item *it;
	u64 rx_gap, tx_gap;
	u32 up_pkts, down_pkts;
	int intvl = clamp_t(int, READ_ONCE(s_wzry_delay_intvl), 1, 60);

	if (READ_ONCE(s_wzry_unloading) || !READ_ONCE(s_wzry_active))
		return;

	spin_lock_bh(&s_wzry_lock);
	it = &s_wzry_ring[s_wzry_ring_head];
	memset(it, 0, sizeof(*it));
	it->timestamp = ktime_get_boottime_ns();
	rx_gap = s_wzry_cur.max_rx_gap_ns;
	tx_gap = s_wzry_cur.max_tx_gap_ns;
	down_pkts = s_wzry_cur.down_packets;
	up_pkts = s_wzry_cur.up_packets;
	it->rx_ip_delay = rx_gap;
	it->tx_sched_delay = tx_gap;
	it->down_packets = down_pkts;
	it->up_packets = up_pkts;
	memcpy(it->down_delay_max, s_wzry_cur.down_delay_max,
	       sizeof(it->down_delay_max));
	s_wzry_ring_head = (s_wzry_ring_head + 1) % WZRY_DELAY_RING_SIZE;
	if (s_wzry_ring_count < WZRY_DELAY_RING_SIZE)
		s_wzry_ring_count++;
	memset(&s_wzry_cur, 0, sizeof(s_wzry_cur));
	s_wzry_up_calc = 0;
	s_wzry_down_calc = 0;
	spin_unlock_bh(&s_wzry_lock);

	if (READ_ONCE(s_wzry_debug))
		pr_info_ratelimited("tmgp_sgame: flush up=%u down=%u rx_gap=%llu tx_gap=%llu\n",
				    up_pkts, down_pkts, rx_gap, tx_gap);

	if (!READ_ONCE(s_wzry_unloading) && READ_ONCE(s_wzry_active))
		mod_timer(&s_wzry_timer, jiffies + intvl * HZ);
}

static int wzry_action_event(u64 dpi_id, int start_stop)
{
	int intvl = clamp_t(int, READ_ONCE(s_wzry_delay_intvl), 1, 60);

	if (READ_ONCE(s_wzry_debug))
		pr_info_ratelimited("tmgp_sgame: dpi_id=0x%llx start_stop=%d intvl=%ds\n",
				    dpi_id, start_stop, intvl);

	if (start_stop && !READ_ONCE(s_wzry_unloading)) {
		WRITE_ONCE(s_wzry_active, true);
		mod_timer(&s_wzry_timer, jiffies + intvl * HZ);
	} else {
		WRITE_ONCE(s_wzry_active, false);
		timer_delete(&s_wzry_timer);
	}
	return 0;
}

static int wzry_req_get_battle_delay(u32 event_id,
				     const struct dpi_request_msg *req,
				     u8 **rsp_data, u32 *rsp_len)
{
	struct wzry_delay_item *snap;
	u32 count, start, i;
	int ret;

	snap = kcalloc(WZRY_DELAY_RING_SIZE, sizeof(*snap), GFP_ATOMIC);
	if (!snap)
		return COMM_NETLINK_ERR_MEMORY;

	spin_lock_bh(&s_wzry_lock);
	count = s_wzry_ring_count;
	start = (s_wzry_ring_head + WZRY_DELAY_RING_SIZE - count) %
		WZRY_DELAY_RING_SIZE;
	for (i = 0; i < count; i++)
		snap[i] = s_wzry_ring[(start + i) % WZRY_DELAY_RING_SIZE];
	spin_unlock_bh(&s_wzry_lock);

	ret = comm_nl_pack_game_delay_rsp(&req->header, snap, count,
					  rsp_data, rsp_len);
	kfree(snap);
	return ret;
}

static struct ctl_table s_wzry_sysctl_table[] = {
	{
		.procname = "debug",
		.data = &s_wzry_debug,
		.maxlen = sizeof(s_wzry_debug),
		.mode = 0644,
		.proc_handler = proc_dointvec,
	},
	{
		.procname = "delay_intvl",
		.data = &s_wzry_delay_intvl,
		.maxlen = sizeof(s_wzry_delay_intvl),
		.mode = 0644,
		.proc_handler = proc_dointvec,
	},
	{
		.procname = "s_up_calc",
		.data = &s_wzry_up_calc,
		.maxlen = sizeof(s_wzry_up_calc),
		.mode = 0644,
		.proc_handler = proc_dointvec,
	},
	{
		.procname = "s_down_calc",
		.data = &s_wzry_down_calc,
		.maxlen = sizeof(s_wzry_down_calc),
		.mode = 0644,
		.proc_handler = proc_dointvec,
	},
	{}
};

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
	int nh_off = skb_network_offset(skb);
	bool tcp_or_udp = false;

	if (nh_off < 0)
		return 0;
	if (skb->protocol == htons(ETH_P_IP)) {
		iph = skb_header_pointer(skb, nh_off,
					 sizeof(iph_buf), &iph_buf);
		if (iph && (iph->protocol == IPPROTO_TCP ||
			    iph->protocol == IPPROTO_UDP))
			tcp_or_udp = true;
	} else if (skb->protocol == htons(ETH_P_IPV6)) {
		ip6h = skb_header_pointer(skb, nh_off,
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
	if (skb_network_offset(skb) < 0)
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

static DEFINE_MUTEX(s_uid_match_lock);

static int update_uid_matcher(u32 *slot, u32 new_uid, dpi_match_fn fn)
{
	u32 old_uid;
	int ret = 0;

	mutex_lock(&s_uid_match_lock);
	old_uid = *slot;
	if (old_uid == new_uid) {
		mutex_unlock(&s_uid_match_lock);
		return 0;
	}
	if (old_uid)
		ret |= oplus_dpi_unregister_app_match(old_uid);
	if (new_uid) {
		int r = oplus_dpi_register_app_match(new_uid, fn);

		if (r) {
			ret |= r;
			WRITE_ONCE(*slot, 0);
			mutex_unlock(&s_uid_match_lock);
			return ret;
		}
	}
	WRITE_ONCE(*slot, new_uid);
	mutex_unlock(&s_uid_match_lock);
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

	WRITE_ONCE(s_wzry_unloading, false);
	WRITE_ONCE(s_wzry_active, false);
	memset(s_wzry_ring, 0, sizeof(s_wzry_ring));
	memset(&s_wzry_cur, 0, sizeof(s_wzry_cur));
	s_wzry_ring_head = 0;
	s_wzry_ring_count = 0;
	timer_setup(&s_wzry_timer, wzry_delay_timer_cb, TIMER_DEFERRABLE);

	ret = comm_nl_register_request(COMM_NETLINK_EVENT_GET_WZRY_SERVER_IP,
				       wzry_req_get_server_ip, dpi_app_free);
	if (ret)
		return ret;
	ret = comm_nl_register_request(COMM_NETLINK_EVENT_SET_LOG_STREAM_IPADDR,
				       log_req_set_ip_addr, dpi_app_free);
	if (ret)
		goto err_srv;
	ret = comm_nl_register_request(COMM_NETLINK_EVENT_GET_WZRY_DELAY,
				       wzry_req_get_battle_delay, dpi_app_free);
	if (ret)
		goto err_log;
	s_wzry_sysctl_hdr = register_net_sysctl(&init_net, "net/tmgp_sgame",
						s_wzry_sysctl_table);
	if (!s_wzry_sysctl_hdr) {
		ret = -ENOMEM;
		goto err_delay;
	}
	ret = nf_register_net_hooks(&init_net, s_wzry_nf_ops,
				    ARRAY_SIZE(s_wzry_nf_ops));
	if (ret)
		goto err_ctl;
	ret = oplus_dpi_register_result_notify(DPI_ID_TMGP_SGAME_STREAM_GAME_DATA,
					       wzry_action_event);
	if (ret)
		goto err_nf;
	return 0;

err_nf:
	nf_unregister_net_hooks(&init_net, s_wzry_nf_ops,
				ARRAY_SIZE(s_wzry_nf_ops));
	synchronize_net();
err_ctl:
	unregister_net_sysctl_table(s_wzry_sysctl_hdr);
	s_wzry_sysctl_hdr = NULL;
err_delay:
	comm_nl_unregister_request(COMM_NETLINK_EVENT_GET_WZRY_DELAY);
err_log:
	comm_nl_unregister_request(COMM_NETLINK_EVENT_SET_LOG_STREAM_IPADDR);
err_srv:
	comm_nl_unregister_request(COMM_NETLINK_EVENT_GET_WZRY_SERVER_IP);
	return ret;
}

void oplus_dpi_apps_fini(void)
{
	WRITE_ONCE(s_wzry_unloading, true);
	WRITE_ONCE(s_wzry_active, false);
	comm_nl_unregister_request(COMM_NETLINK_EVENT_GET_WZRY_DELAY);
	comm_nl_unregister_request(COMM_NETLINK_EVENT_SET_LOG_STREAM_IPADDR);
	comm_nl_unregister_request(COMM_NETLINK_EVENT_GET_WZRY_SERVER_IP);
	oplus_dpi_unregister_result_notify(DPI_ID_TMGP_SGAME_STREAM_GAME_DATA);
	nf_unregister_net_hooks(&init_net, s_wzry_nf_ops,
				ARRAY_SIZE(s_wzry_nf_ops));
	synchronize_net();
	timer_delete_sync(&s_wzry_timer);
	if (s_wzry_sysctl_hdr) {
		unregister_net_sysctl_table(s_wzry_sysctl_hdr);
		s_wzry_sysctl_hdr = NULL;
	}
	update_uid_matcher(&oplus_tmgp_sgame_uid, 0, tmgp_sgame_match);
	update_uid_matcher(&s_heytap_market_uid, 0, heytap_market_match);
	update_uid_matcher(&s_log_kit_uid, 0, log_stream_match);
}
