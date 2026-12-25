// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPlus QR-scan flow accelerator/detector ("qr_monitor") for Marble 6.6.
 * Fixes donor bounds checks, spinlock safety, byte order, == vs = typos,
 * and unload ordering; uses sock_i_uid() and strnstr() on bounded copies.
 */

#include <linux/capability.h>
#include <linux/cred.h>
#include <linux/in6.h>
#include <linux/uidgid.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/netfilter.h>
#include <linux/netfilter_ipv4.h>
#include <linux/netfilter_ipv6.h>
#include <linux/skbuff.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/tcp.h>
#include <net/genetlink.h>
#include <net/ip.h>
#include <net/ipv6.h>
#include <net/sock.h>

#define QR_MONITOR_FAMILY		"qr_monitor"
#define QR_MONITOR_FAMILY_VERSION	1
#define QR_MAX_SCAN_BYTES		512

enum {
	QR_SCAN_MSG_UNDEFINE,
	QR_SET_ANDROID_PID,
	QR_SCAN_SET_PARAM,
	QR_SCAN_DETECTED,
	QR_SCAN_NO_CONTENT,
	QR_SCAN_NO_FOUND,
	QR_SCAN_POST_SUCCESS,
	QR_SCAN_BAD_GATEWAY,
	__QR_SCAN_MSG_MAX,
};
#define QR_SCAN_MSG_MAX (__QR_SCAN_MSG_MAX - 1)

enum {
	NETLINK_OPLUS_QR_CMD_UNSPEC,
	NETLINK_OPLUS_QR_HOOKS,
	__NETLINK_OPLUS_QR_CMD_MAX,
};
#define NETLINK_OPLUS_QR_CMD_MAX (__NETLINK_OPLUS_QR_CMD_MAX - 1)

struct qr_ipv4_info {
	u16 source;
	u16 dst;
	u32 saddr;
	u32 daddr;
};

struct qr_ipv6_info {
	u16 source;
	u16 dst;
	struct in6_addr saddr;
	struct in6_addr daddr;
};

static DEFINE_SPINLOCK(qr_lock);
static u32 qr_uid;
static bool qr_check_enabled;
static bool qr_unloading;
static u32 qr_netlink_pid;
static struct qr_ipv4_info qr_v4_info;
static struct qr_ipv6_info qr_v6_info;

static struct genl_family qr_monitor_genl_family;

static void qr_reset_flows_locked(void)
{
	memset(&qr_v4_info, 0, sizeof(qr_v4_info));
	memset(&qr_v6_info, 0, sizeof(qr_v6_info));
}

static int qr_send_event(int msg_type)
{
	struct sk_buff *skb;
	void *head;
	u32 pid = READ_ONCE(qr_netlink_pid);
	int ret;

	if (!pid || READ_ONCE(qr_unloading))
		return -EINVAL;

	skb = genlmsg_new(nla_total_size(0), GFP_ATOMIC);
	if (!skb)
		return -ENOMEM;
	head = genlmsg_put(skb, pid, 0, &qr_monitor_genl_family, 0,
			   NETLINK_OPLUS_QR_HOOKS);
	if (!head || nla_put(skb, msg_type, 0, NULL)) {
		nlmsg_free(skb);
		return -EMSGSIZE;
	}
	genlmsg_end(skb, head);
	ret = genlmsg_unicast(&init_net, skb, pid);
	return ret < 0 ? ret : 0;
}

static bool qr_match_uid(struct sk_buff *skb)
{
	struct sock *sk = skb_to_full_sk(skb);
	u32 target = READ_ONCE(qr_uid);

	if (!sk || !sk_fullsock(sk) || !target)
		return false;
	return __kuid_val(READ_ONCE(sk->sk_uid)) == target;
}

static bool qr_extract_tcp_payload(struct sk_buff *skb, bool is_v6,
				   u16 *sport, u16 *dport,
				   u32 *v4_saddr, u32 *v4_daddr,
				   struct in6_addr *v6_saddr,
				   struct in6_addr *v6_daddr,
				   char *out_buf, size_t *out_len)
{
	struct tcphdr th_buf;
	const struct tcphdr *th;
	int nh_off, l4_off, data_off, payload_len;

	nh_off = skb_network_offset(skb);
	if (nh_off < 0)
		return false;

	if (!is_v6) {
		struct iphdr iph_buf;
		const struct iphdr *iph;

		if (skb->protocol != htons(ETH_P_IP))
			return false;
		iph = skb_header_pointer(skb, nh_off, sizeof(iph_buf),
					 &iph_buf);
		if (!iph || iph->ihl < 5 || ip_is_fragment(iph) ||
		    iph->protocol != IPPROTO_TCP)
			return false;
		*v4_saddr = ntohl(iph->saddr);
		*v4_daddr = ntohl(iph->daddr);
		l4_off = nh_off + iph->ihl * 4;
	} else {
		struct ipv6hdr ip6h_buf;
		const struct ipv6hdr *ip6h;
		__be16 frag_off = 0;
		u8 nexthdr;
		int l3_len;

		if (skb->protocol != htons(ETH_P_IPV6))
			return false;
		ip6h = skb_header_pointer(skb, nh_off, sizeof(ip6h_buf),
					  &ip6h_buf);
		if (!ip6h)
			return false;
		nexthdr = ip6h->nexthdr;
		l3_len = ipv6_skip_exthdr(skb, nh_off + sizeof(*ip6h),
					  &nexthdr, &frag_off);
		if (l3_len < 0 || (frag_off & htons(0xFFF8)) ||
		    nexthdr != IPPROTO_TCP)
			return false;
		*v6_saddr = ip6h->saddr;
		*v6_daddr = ip6h->daddr;
		l4_off = l3_len;
	}

	th = skb_header_pointer(skb, l4_off, sizeof(th_buf), &th_buf);
	if (!th || th->doff < 5)
		return false;
	*sport = ntohs(th->source);
	*dport = ntohs(th->dest);

	data_off = l4_off + th->doff * 4;
	if (data_off >= (int)skb->len)
		return false;
	payload_len = min_t(int, (int)skb->len - data_off, QR_MAX_SCAN_BYTES);
	if (skb_copy_bits(skb, data_off, out_buf, payload_len))
		return false;
	out_buf[payload_len] = '\0';
	*out_len = (size_t)payload_len;
	return true;
}

static noinline unsigned int qr_nf_handle(struct sk_buff *skb, bool is_v6,
					  bool is_tx)
{
	char buf[QR_MAX_SCAN_BYTES + 1];
	struct in6_addr v6_s = {}, v6_d = {};
	u32 v4_s = 0, v4_d = 0;
	u16 sport = 0, dport = 0;
	size_t plen = 0;
	unsigned long flags;
	bool matched = false;

	if (!skb || !READ_ONCE(qr_check_enabled) || READ_ONCE(qr_unloading))
		return NF_ACCEPT;
	if (!qr_match_uid(skb))
		return NF_ACCEPT;
	if (!qr_extract_tcp_payload(skb, is_v6, &sport, &dport, &v4_s, &v4_d,
				    &v6_s, &v6_d, buf, &plen))
		return NF_ACCEPT;

	if (is_tx) {
		if (strnstr(buf, "POST /mmtls/", plen)) {
			spin_lock_irqsave(&qr_lock, flags);
			if (!is_v6 && !qr_v4_info.source && !qr_v4_info.dst) {
				qr_v4_info.source = sport;
				qr_v4_info.dst = dport;
				qr_v4_info.saddr = v4_s;
				qr_v4_info.daddr = v4_d;
			} else if (is_v6 && !qr_v6_info.source &&
				   !qr_v6_info.dst) {
				qr_v6_info.source = sport;
				qr_v6_info.dst = dport;
				qr_v6_info.saddr = v6_s;
				qr_v6_info.daddr = v6_d;
			}
			spin_unlock_irqrestore(&qr_lock, flags);
			qr_send_event(QR_SCAN_POST_SUCCESS);
		}
		return NF_ACCEPT;
	}

	if (strnstr(buf, "204 No Content", plen)) {
		qr_send_event(QR_SCAN_NO_CONTENT);
		return NF_ACCEPT;
	}
	if (strnstr(buf, "Bad Gateway", plen)) {
		qr_send_event(QR_SCAN_BAD_GATEWAY);
		return NF_ACCEPT;
	}
	if (strnstr(buf, "Not Found", plen)) {
		qr_send_event(QR_SCAN_NO_FOUND);
		return NF_ACCEPT;
	}

	spin_lock_irqsave(&qr_lock, flags);
	if (!is_v6) {
		if (qr_v4_info.source && qr_v4_info.dst &&
		    dport == qr_v4_info.source &&
		    sport == qr_v4_info.dst &&
		    v4_d == qr_v4_info.saddr &&
		    v4_s == qr_v4_info.daddr)
			matched = true;
	} else {
		if (qr_v6_info.source && qr_v6_info.dst &&
		    dport == qr_v6_info.source &&
		    sport == qr_v6_info.dst &&
		    ipv6_addr_equal(&qr_v6_info.saddr, &v6_d) &&
		    ipv6_addr_equal(&qr_v6_info.daddr, &v6_s))
			matched = true;
	}
	spin_unlock_irqrestore(&qr_lock, flags);

	if (matched && strnstr(buf, "200 OK", plen))
		qr_send_event(QR_SCAN_DETECTED);
	return NF_ACCEPT;
}

static unsigned int qr_v4_out(void *priv, struct sk_buff *skb,
			      const struct nf_hook_state *state)
{
	if (!skb || likely(!READ_ONCE(qr_check_enabled)) ||
	    READ_ONCE(qr_unloading))
		return NF_ACCEPT;
	return qr_nf_handle(skb, false, true);
}

static unsigned int qr_v6_out(void *priv, struct sk_buff *skb,
			      const struct nf_hook_state *state)
{
	if (!skb || likely(!READ_ONCE(qr_check_enabled)) ||
	    READ_ONCE(qr_unloading))
		return NF_ACCEPT;
	return qr_nf_handle(skb, true, true);
}

static unsigned int qr_v4_in(void *priv, struct sk_buff *skb,
			     const struct nf_hook_state *state)
{
	if (!skb || likely(!READ_ONCE(qr_check_enabled)) ||
	    READ_ONCE(qr_unloading))
		return NF_ACCEPT;
	return qr_nf_handle(skb, false, false);
}

static unsigned int qr_v6_in(void *priv, struct sk_buff *skb,
			     const struct nf_hook_state *state)
{
	if (!skb || likely(!READ_ONCE(qr_check_enabled)) ||
	    READ_ONCE(qr_unloading))
		return NF_ACCEPT;
	return qr_nf_handle(skb, true, false);
}

static struct nf_hook_ops qr_nf_ops[] __read_mostly = {
	{
		.hook = qr_v4_out,
		.pf = NFPROTO_IPV4,
		.hooknum = NF_INET_LOCAL_OUT,
		.priority = NF_IP_PRI_FILTER + 2,
	},
	{
		.hook = qr_v6_out,
		.pf = NFPROTO_IPV6,
		.hooknum = NF_INET_LOCAL_OUT,
		.priority = NF_IP_PRI_FILTER + 2,
	},
	{
		.hook = qr_v4_in,
		.pf = NFPROTO_IPV4,
		.hooknum = NF_INET_LOCAL_IN,
		.priority = NF_IP_PRI_FILTER + 2,
	},
	{
		.hook = qr_v6_in,
		.pf = NFPROTO_IPV6,
		.hooknum = NF_INET_LOCAL_IN,
		.priority = NF_IP_PRI_FILTER + 2,
	},
};

static int qr_genl_handle(struct sk_buff *skb, struct genl_info *info)
{
	struct nlattr *nla;
	unsigned long flags;
	int rem;

	if (!uid_eq(current_uid(), GLOBAL_ROOT_UID) &&
	    !uid_eq(current_uid(), KUIDT_INIT(1000)) &&
	    !capable(CAP_NET_ADMIN))
		return -EPERM;
	if (!info || !info->genlhdr || !info->snd_portid)
		return -EINVAL;
	if (READ_ONCE(qr_unloading))
		return -ENODEV;
	nla = genlmsg_data(info->genlhdr);
	rem = genlmsg_len(info->genlhdr);
	if (!nla_ok(nla, rem))
		return -EINVAL;

	switch (nla_type(nla)) {
	case QR_SET_ANDROID_PID:
		WRITE_ONCE(qr_netlink_pid, info->snd_portid);
		return 0;
	case QR_SCAN_SET_PARAM: {
		const u32 *data;

		if (nla_len(nla) < (int)(2 * sizeof(u32)))
			return -EINVAL;
		data = nla_data(nla);
		spin_lock_irqsave(&qr_lock, flags);
		WRITE_ONCE(qr_uid, data[0]);
		WRITE_ONCE(qr_check_enabled, !!data[1]);
		if (!data[1])
			qr_reset_flows_locked();
		spin_unlock_irqrestore(&qr_lock, flags);
		return 0;
	}
	default:
		return -EINVAL;
	}
}

static const struct genl_ops qr_genl_ops[] = {
	{
		.cmd = NETLINK_OPLUS_QR_HOOKS,
		.flags = 0,
		.doit = qr_genl_handle,
	},
};

static struct genl_family qr_monitor_genl_family = {
	.name = QR_MONITOR_FAMILY,
	.version = QR_MONITOR_FAMILY_VERSION,
	.module = THIS_MODULE,
	.maxattr = QR_SCAN_MSG_MAX,
	.ops = qr_genl_ops,
	.n_ops = ARRAY_SIZE(qr_genl_ops),
	.resv_start_op = NETLINK_OPLUS_QR_CMD_MAX + 1,
};

static int __init oplus_qr_scan_init(void)
{
	int ret;

	ret = genl_register_family(&qr_monitor_genl_family);
	if (ret)
		return ret;
	ret = nf_register_net_hooks(&init_net, qr_nf_ops,
				    ARRAY_SIZE(qr_nf_ops));
	if (ret) {
		genl_unregister_family(&qr_monitor_genl_family);
		return ret;
	}
	return 0;
}

static void __exit oplus_qr_scan_exit(void)
{
	WRITE_ONCE(qr_unloading, true);
	WRITE_ONCE(qr_check_enabled, false);
	nf_unregister_net_hooks(&init_net, qr_nf_ops, ARRAY_SIZE(qr_nf_ops));
	synchronize_net();
	genl_unregister_family(&qr_monitor_genl_family);
}

module_init(oplus_qr_scan_init);
module_exit(oplus_qr_scan_exit);
MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("OPlus QR scan flow detector (qr_monitor)");
