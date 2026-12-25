// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C), 2008-2020, OPLUS Mobile Comm Corp., Ltd
 * Marble Linux 6.6.165 port:
 * - Fixes NULL skb_dst(skb) dereference
 * - Replaces unsafe sk->sk_socket->file->f_cred deref with sock_i_uid(sk)
 * - Synchronizes game monitor config under spinlock + synchronize_net() on exit
 */
#include <linux/atomic.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/netdevice.h>
#include <linux/netfilter.h>
#include <linux/netfilter_ipv4.h>
#include <linux/netfilter_ipv6.h>
#include <linux/skbuff.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <net/dsfield.h>
#include <net/dst.h>
#include <net/inet_ecn.h>
#include <net/netfilter/nf_conntrack.h>
#include <net/sock.h>
#include <uapi/linux/pkt_sched.h>
#include "oplus_routerboost.h"

#define DETECT_PKT_THRED	32
#define RB_GAME_DSCP_EF		0xB8U

static DEFINE_SPINLOCK(rb_cfg_lock);
static u32 detect_game_uid;
static char detect_ifname[IFNAMSIZ];
static atomic_t detect_playing_pkt_cnt = ATOMIC_INIT(0);
static int is_game_playing;

void set_game_monitor_uid(u32 uid)
{
	WRITE_ONCE(detect_game_uid, uid);
}

void set_game_monitor_wlan_index(u32 monitor_wlan_index)
{
	unsigned long flags;

	spin_lock_irqsave(&rb_cfg_lock, flags);
	if (monitor_wlan_index == 0)
		strscpy(detect_ifname, WLAN0, sizeof(detect_ifname));
	else if (monitor_wlan_index == 1)
		strscpy(detect_ifname, WLAN1, sizeof(detect_ifname));
	else
		detect_ifname[0] = '\0';
	spin_unlock_irqrestore(&rb_cfg_lock, flags);
}

void set_game_playing_state(u32 is_playing)
{
	int active = (is_playing == 1) ? 1 : 0;

	if (active)
		atomic_set(&detect_playing_pkt_cnt, 0);
	WRITE_ONCE(is_game_playing, active);
}

static bool is_game_monitor_interface(const char *dev_name)
{
	unsigned long flags;
	bool match;

	if (!dev_name)
		return false;
	spin_lock_irqsave(&rb_cfg_lock, flags);
	match = (detect_ifname[0] == '\0') || (strcmp(dev_name, detect_ifname) == 0);
	spin_unlock_irqrestore(&rb_cfg_lock, flags);
	return match;
}

static void detect_game_stream_info(struct sk_buff *skb)
{
	int send_msg[10] = { 0 };
	struct dst_entry *dst;
	struct net_device *dev;
	struct nf_conn *ct;
	enum ip_conntrack_info ctinfo;
	struct sock *sk;
	struct iphdr iph_buf;
	const struct iphdr *iph;
	const unsigned char *dstip, *srcip;
	int nh_off;
	u32 target_uid = READ_ONCE(detect_game_uid);
	u32 uid;

	if (!skb || !target_uid)
		return;

	sk = skb_to_full_sk(skb);
	if (!sk || !sk_fullsock(sk))
		return;

	uid = __kuid_val(READ_ONCE(sk->sk_uid));
	if (uid != target_uid)
		return;

	dst = skb_dst(skb);
	if (!dst || !dst->dev)
		return;
	dev = dst->dev;
	if (!is_game_monitor_interface(dev->name))
		return;

	ct = nf_ct_get(skb, &ctinfo);
	if (!ct)
		return;

	nh_off = skb_network_offset(skb);
	if (nh_off < 0)
		return;
	iph = skb_header_pointer(skb, nh_off, sizeof(iph_buf), &iph_buf);
	if (!iph || iph->ihl < 5 || iph->protocol != IPPROTO_UDP)
		return;

	dstip = (const unsigned char *)&iph->daddr;
	srcip = (const unsigned char *)&iph->saddr;
	send_msg[0] = (int)uid;
	send_msg[1] = iph->protocol;
	send_msg[2] = dstip[0];
	send_msg[3] = dstip[1];
	send_msg[4] = dstip[2];
	send_msg[5] = dstip[3];
	send_msg[6] = srcip[0];
	send_msg[7] = srcip[1];
	send_msg[8] = srcip[2];
	send_msg[9] = srcip[3];

	if (ctinfo == IP_CT_NEW) {
		routerboost_genl_msg_send_to_user(ROUTERBOOST_MSG_REPOET_GAME_STREEM_INFO,
						  send_msg, sizeof(send_msg));
	} else if (READ_ONCE(is_game_playing)) {
		int cnt = atomic_inc_return(&detect_playing_pkt_cnt);

		if (cnt <= DETECT_PKT_THRED) {
			routerboost_genl_msg_send_to_user(ROUTERBOOST_MSG_REPOET_GAME_PKT_INFO,
							  send_msg, sizeof(send_msg));
			if (cnt == DETECT_PKT_THRED)
				routerboost_genl_msg_send_to_user(ROUTERBOOST_MSG_REPOET_GAME_PKT_INFO_FIN,
								  send_msg, sizeof(send_msg));
		}
	}
}

static void routerboost_mark_game_skb(struct sk_buff *skb, bool is_v6)
{
	struct dst_entry *dst;
	struct sock *sk;
	u32 target_uid = READ_ONCE(detect_game_uid);
	int nh_off;

	if (!skb || !target_uid || !READ_ONCE(is_game_playing))
		return;
	if (!READ_ONCE(rb_prio_enable) && !READ_ONCE(rb_dscp_enable))
		return;

	sk = skb_to_full_sk(skb);
	if (!sk || !sk_fullsock(sk))
		return;
	if (__kuid_val(READ_ONCE(sk->sk_uid)) != target_uid)
		return;

	dst = skb_dst(skb);
	if (!dst || !dst->dev || !is_game_monitor_interface(dst->dev->name))
		return;

	{
		bool is_fast_udp = (sk->sk_protocol == IPPROTO_UDP &&
				    skb->len <= 512U && !skb_is_gso(skb));

		if (READ_ONCE(rb_prio_enable))
			skb->priority = is_fast_udp ?
					TC_PRIO_CONTROL : TC_PRIO_INTERACTIVE;

		/*
		 * Only stamp DSCP EF (AC_VO) on unmarked interactive small UDP
		 * frames so bulk TCP downloads do not starve Wi-Fi AC_VO airtime,
		 * and check DSCP == 0 before skb_ensure_writable() to avoid
		 * unnecessary pskb_expand_head() copies on cloned packets.
		 */
		if (!READ_ONCE(rb_dscp_enable) || !is_fast_udp)
			return;
	}

	nh_off = skb_network_offset(skb);
	if (nh_off < 0)
		return;
	if (!is_v6) {
		if (pskb_may_pull(skb, nh_off + sizeof(struct iphdr)) &&
		    (ip_hdr(skb)->tos & ~INET_ECN_MASK) == 0 &&
		    !skb_ensure_writable(skb, nh_off + sizeof(struct iphdr)))
			ipv4_change_dsfield(ip_hdr(skb), INET_ECN_MASK,
					    RB_GAME_DSCP_EF);
	} else {
		if (pskb_may_pull(skb, nh_off + sizeof(struct ipv6hdr)) &&
		    (ipv6_get_dsfield(ipv6_hdr(skb)) & ~INET_ECN_MASK) == 0 &&
		    !skb_ensure_writable(skb, nh_off + sizeof(struct ipv6hdr)))
			ipv6_change_dsfield(ipv6_hdr(skb), INET_ECN_MASK,
					    RB_GAME_DSCP_EF);
	}
}

static unsigned int routerboost_nf_output_hook_func(void *priv, struct sk_buff *skb,
						    const struct nf_hook_state *state)
{
	routerboost_mark_game_skb(skb, false);
	detect_game_stream_info(skb);
	return NF_ACCEPT;
}

static unsigned int routerboost_nf_output_v6_hook_func(void *priv, struct sk_buff *skb,
						       const struct nf_hook_state *state)
{
	routerboost_mark_game_skb(skb, true);
	return NF_ACCEPT;
}

static const struct nf_hook_ops routerboost_nf_hook_ops[] = {
	{
		.hook = routerboost_nf_output_hook_func,
		.pf = NFPROTO_IPV4,
		.hooknum = NF_INET_LOCAL_OUT,
		.priority = NF_IP_PRI_CONNTRACK + 2,
	},
	{
		.hook = routerboost_nf_output_v6_hook_func,
		.pf = NFPROTO_IPV6,
		.hooknum = NF_INET_LOCAL_OUT,
		.priority = NF_IP_PRI_CONNTRACK + 2,
	},
};

int routerboost_game_monitor_init(void)
{
	return nf_register_net_hooks(&init_net, routerboost_nf_hook_ops,
				     ARRAY_SIZE(routerboost_nf_hook_ops));
}

void routerboost_game_monitor_exit(void)
{
	nf_unregister_net_hooks(&init_net, routerboost_nf_hook_ops,
				ARRAY_SIZE(routerboost_nf_hook_ops));
	synchronize_net();
}
