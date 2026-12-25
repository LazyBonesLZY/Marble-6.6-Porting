// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPlus linkpower data wakeup logger using PM notifier and
 * android_vh_early_resume_begin (zero kprobes).
 */

#include <linux/atomic.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/netfilter.h>
#include <linux/netfilter_ipv4.h>
#include <linux/netfilter_ipv6.h>
#include <linux/notifier.h>
#include <linux/skbuff.h>
#include <linux/suspend.h>
#include <linux/tcp.h>
#include <linux/timekeeping.h>
#include <linux/tracepoint.h>
#include <linux/udp.h>
#include <net/ip.h>
#include <net/ipv6.h>
#include <net/sock.h>
#include <trace/hooks/suspend.h>

#include "oplus_linkpower.h"

static atomic_t s_pm_wakeup = ATOMIC_INIT(0);

static void lp_early_resume_vh(void *data, void *unused)
{
	atomic_set(&s_pm_wakeup, 1);
}

static int lp_pm_notify(struct notifier_block *nb, unsigned long mode,
			void *unused)
{
	if (mode == PM_POST_SUSPEND)
		atomic_set(&s_pm_wakeup, 1);
	return NOTIFY_DONE;
}

static struct notifier_block s_lp_pm_nb = {
	.notifier_call = lp_pm_notify,
};

static bool is_loopback_v6(const struct in6_addr *a)
{
	return ipv6_addr_loopback(a);
}

static void lp_log_wakeup_pkt(struct sk_buff *skb, bool is_v6, bool is_out)
{
	struct tcphdr th_buf;
	struct udphdr uh_buf;
	struct sock *sk;
	int nh_off, l4_off, proto;
	u16 sport, dport;
	u8 fin = 0, rst = 0;
	u32 sk_uid = 0;
	u16 sk_pid = 0;

	if (!skb || !atomic_read(&s_pm_wakeup))
		return;
	nh_off = skb_network_offset(skb);
	if (nh_off < 0)
		return;

	if (is_v6) {
		struct ipv6hdr ip6h_buf;
		const struct ipv6hdr *ip6h;
		__be16 frag_off = 0;
		u8 nexthdr;

		if (skb->protocol != htons(ETH_P_IPV6))
			return;
		ip6h = skb_header_pointer(skb, nh_off, sizeof(ip6h_buf),
					  &ip6h_buf);
		if (!ip6h)
			return;
		if (is_loopback_v6(&ip6h->saddr) ||
		    is_loopback_v6(&ip6h->daddr))
			return;
		nexthdr = ip6h->nexthdr;
		l4_off = ipv6_skip_exthdr(skb, nh_off + sizeof(*ip6h),
					  &nexthdr, &frag_off);
		if (l4_off < 0 || (frag_off & htons(0xFFF8)))
			return;
		proto = nexthdr;
	} else {
		struct iphdr iph_buf;
		const struct iphdr *iph;

		if (skb->protocol != htons(ETH_P_IP))
			return;
		iph = skb_header_pointer(skb, nh_off, sizeof(iph_buf),
					 &iph_buf);
		if (!iph || iph->ihl < 5 || (iph->frag_off & htons(IP_OFFSET)))
			return;
		if (iph->saddr == htonl(INADDR_LOOPBACK) ||
		    iph->daddr == htonl(INADDR_LOOPBACK))
			return;
		proto = iph->protocol;
		l4_off = nh_off + iph->ihl * 4;
	}

	if (proto == IPPROTO_TCP) {
		const struct tcphdr *th = skb_header_pointer(skb, l4_off,
							     sizeof(th_buf),
							     &th_buf);

		if (!th)
			return;
		sport = ntohs(th->source);
		dport = ntohs(th->dest);
		fin = th->fin;
		rst = th->rst;
	} else if (proto == IPPROTO_UDP) {
		const struct udphdr *uh = skb_header_pointer(skb, l4_off,
							     sizeof(uh_buf),
							     &uh_buf);

		if (!uh)
			return;
		sport = ntohs(uh->source);
		dport = ntohs(uh->dest);
	} else {
		return;
	}

	if (atomic_xchg(&s_pm_wakeup, 0) == 0)
		return;

	sk = skb_to_full_sk(skb);
	if (sk && sk_fullsock(sk))
		sk_uid = __kuid_val(READ_ONCE(sk->sk_uid));
	sk_pid = lp_lookup_pid_by_sport(is_out ? sport : dport);

	pr_info("data_wakeup_hook: ts_ms=%llu in=%u proto=%d port=[%u:%u] uid=%u pid=%u fin=%u rst=%u\n",
		ktime_get_real_ns() / NSEC_PER_MSEC, is_out ? 0U : 1U,
		proto, sport, dport, sk_uid, sk_pid, fin, rst);
}

static unsigned int lp_in4(void *priv, struct sk_buff *skb,
			   const struct nf_hook_state *state)
{
	lp_log_wakeup_pkt(skb, false, false);
	return NF_ACCEPT;
}

static unsigned int lp_in6(void *priv, struct sk_buff *skb,
			   const struct nf_hook_state *state)
{
	lp_log_wakeup_pkt(skb, true, false);
	return NF_ACCEPT;
}

static unsigned int lp_out4(void *priv, struct sk_buff *skb,
			    const struct nf_hook_state *state)
{
	lp_log_wakeup_pkt(skb, false, true);
	return NF_ACCEPT;
}

static unsigned int lp_out6(void *priv, struct sk_buff *skb,
			    const struct nf_hook_state *state)
{
	lp_log_wakeup_pkt(skb, true, true);
	return NF_ACCEPT;
}

static struct nf_hook_ops s_lp_nf_ops[] __read_mostly = {
	{
		.hook = lp_in4,
		.pf = NFPROTO_IPV4,
		.hooknum = NF_INET_LOCAL_IN,
		.priority = NF_IP_PRI_FIRST,
	},
	{
		.hook = lp_in6,
		.pf = NFPROTO_IPV6,
		.hooknum = NF_INET_LOCAL_IN,
		.priority = NF_IP_PRI_FIRST,
	},
	{
		.hook = lp_out4,
		.pf = NFPROTO_IPV4,
		.hooknum = NF_INET_LOCAL_OUT,
		.priority = NF_IP_PRI_LAST,
	},
	{
		.hook = lp_out6,
		.pf = NFPROTO_IPV6,
		.hooknum = NF_INET_LOCAL_OUT,
		.priority = NF_IP_PRI_LAST,
	},
};

int lp_data_wakeup_hook_init(void)
{
	int ret;

	ret = register_pm_notifier(&s_lp_pm_nb);
	if (ret)
		return ret;
	ret = register_trace_android_vh_early_resume_begin(lp_early_resume_vh,
							   NULL);
	if (ret)
		goto err_pm;
	ret = nf_register_net_hooks(&init_net, s_lp_nf_ops,
				    ARRAY_SIZE(s_lp_nf_ops));
	if (ret)
		goto err_vh;
	return 0;

err_vh:
	unregister_trace_android_vh_early_resume_begin(lp_early_resume_vh,
						       NULL);
	tracepoint_synchronize_unregister();
err_pm:
	unregister_pm_notifier(&s_lp_pm_nb);
	return ret;
}

void lp_data_wakeup_hook_fini(void)
{
	nf_unregister_net_hooks(&init_net, s_lp_nf_ops,
				ARRAY_SIZE(s_lp_nf_ops));
	synchronize_net();
	unregister_trace_android_vh_early_resume_begin(lp_early_resume_vh,
						       NULL);
	tracepoint_synchronize_unregister();
	unregister_pm_notifier(&s_lp_pm_nb);
}
