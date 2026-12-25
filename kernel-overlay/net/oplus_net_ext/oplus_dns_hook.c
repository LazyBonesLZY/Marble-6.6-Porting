// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPlus DNS hook: intercepts configured DNS A queries for quick-app
 * resolution with strict bounds checking and safe skb checksum handling.
 */

#include <asm/unaligned.h>
#include <linux/capability.h>
#include <linux/cred.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/netfilter.h>
#include <linux/netfilter_ipv4.h>
#include <linux/netfilter_ipv6.h>
#include <linux/skbuff.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/sysctl.h>
#include <linux/udp.h>
#include <net/checksum.h>
#include <net/genetlink.h>
#include <net/ip.h>
#include <net/ip6_checksum.h>
#include <net/ip6_route.h>
#include <net/ipv6.h>
#include <net/netfilter/nf_conntrack.h>

#include "oplus_network_tuning.h"

#define DNS_DST_PORT		53
#define MAX_DNS_HOOK_SIZE	20
#define MAX_QUERY_SIZE		10
#define MAX_URL_LEN		127
#define MAX_DNS_PACKET_LEN	500
#define DNS_HOOK_MARK_MASK	0x20000000U

#define DNS_RSP_FLAG		0x8000
#define DNS_RD_FLAG		0x0100
#define DNS_RA_FLAG		0x0080

#define OPLUS_DNS_HOOK_FAMILY_NAME	"dns_hook"
#define OPLUS_DNS_HOOK_FAMILY_VERSION	1

enum oplus_dns_hook_msg_type_e {
	OPLUS_DNS_HOOK_MSG_UNSPEC,
	OPLUS_DNS_HOOK_MSG_ENABLE,
	OPLUS_DNS_HOOK_MSG_ADD_URL,
	OPLUS_DNS_HOOK_MSG_DEL_URL,
	OPLUS_DNS_HOOK_MSG_CLEAR_URL,
	OPLUS_DNS_HOOK_MSG_FIRST_NOTIFY,
	__OPLUS_DNS_HOOK_MSG_MAX,
};
#define OPLUS_DNS_HOOK_MSG_MAX (__OPLUS_DNS_HOOK_MSG_MAX - 1)

enum oplus_dns_hook_cmd_type_e {
	OPLUS_DNS_HOOK_CMD_UNSPEC,
	OPLUS_DNS_HOOK_CMD_SET,
	OPLUS_DNS_HOOK_CMD_NOTIFY,
	__OPLUS_DNS_HOOK_CMD_MAX,
};
#define OPLUS_DNS_HOOK_CMD_MAX (__OPLUS_DNS_HOOK_CMD_MAX - 1)

struct dns_hook_data {
	u32 inuse;
	char url[MAX_URL_LEN + 1];
	__be32 addr;
};

struct dnshdr_wire {
	__be16 id;
	__be16 flag;
	__be16 query_count;
	__be16 ans_count;
	__be16 ns_count;
	__be16 ar_count;
} __packed;

struct dns_ans_item {
	__be16 name;
	__be16 type;
	__be16 cls;
	__be32 ttl;
	__be16 data_len;
	__be32 addr;
} __packed;

struct dns_query_match {
	u16 offset;
	__be32 addr;
};

static int s_debug;
static u32 s_dns_hook_enable = 1;
static u32 s_user_pid;
static u32 s_dns_hook_count;
static int s_first_notify;
static DEFINE_SPINLOCK(s_dns_hook_lock);
static struct dns_hook_data s_hook_addrs[MAX_DNS_HOOK_SIZE];
static struct ctl_table_header *s_dns_sysctl_hdr;
static struct genl_family s_dns_genl_family;

static int dns_send_first_event(const char *hostname)
{
	struct sk_buff *skb;
	u32 pid = READ_ONCE(s_user_pid);
	u32 name_len, payload_len;
	u8 *buf;
	void *head;
	int ret;

	if (!pid || !hostname)
		return -EINVAL;
	name_len = (u32)strnlen(hostname, MAX_URL_LEN);
	payload_len = sizeof(u32) + name_len;
	buf = kmalloc(payload_len, GFP_ATOMIC);
	if (!buf)
		return -ENOMEM;
	memcpy(buf, &name_len, sizeof(u32));
	memcpy(buf + sizeof(u32), hostname, name_len);

	skb = genlmsg_new(nla_total_size(payload_len), GFP_ATOMIC);
	if (!skb) {
		kfree(buf);
		return -ENOMEM;
	}
	head = genlmsg_put(skb, pid, 0, &s_dns_genl_family, 0,
			   OPLUS_DNS_HOOK_CMD_NOTIFY);
	if (!head || nla_put(skb, OPLUS_DNS_HOOK_MSG_FIRST_NOTIFY,
			     payload_len, buf)) {
		nlmsg_free(skb);
		kfree(buf);
		return -EMSGSIZE;
	}
	kfree(buf);
	genlmsg_end(skb, head);
	ret = genlmsg_unicast(&init_net, skb, pid);
	return ret < 0 ? ret : 0;
}

static int parse_dns_queries(const u8 *qdata, u32 qbytes, u16 query_count,
			     struct dns_query_match *matches, int *match_count,
			     int *querys_len, char *notify_url,
			     bool *should_notify)
{
	char tmpurl[MAX_URL_LEN + 1];
	u32 offset = 0;
	int matched = 0;
	u16 i;

	*should_notify = false;
	spin_lock_bh(&s_dns_hook_lock);
	for (i = 0; i < query_count; i++) {
		u32 pos = offset;
		u32 out = 0;
		bool first = true;
		int j;

		while (pos < qbytes) {
			u8 lab = qdata[pos++];

			if (lab == 0)
				break;
			if (lab >= 64 || pos + lab > qbytes) {
				spin_unlock_bh(&s_dns_hook_lock);
				return -EINVAL;
			}
			if (!first) {
				if (out + 1 >= MAX_URL_LEN) {
					spin_unlock_bh(&s_dns_hook_lock);
					return -EINVAL;
				}
				tmpurl[out++] = '.';
			}
			if (out + lab > MAX_URL_LEN) {
				spin_unlock_bh(&s_dns_hook_lock);
				return -EINVAL;
			}
			memcpy(tmpurl + out, qdata + pos, lab);
			out += lab;
			pos += lab;
			first = false;
		}
		tmpurl[out] = '\0';
		/* Validate QTYPE (2) and QCLASS (2): only synthesize A (1) / IN (1) answers. */
		if (pos + 4 > qbytes) {
			spin_unlock_bh(&s_dns_hook_lock);
			return -EINVAL;
		}

		if (get_unaligned_be16(qdata + pos) == 1 &&
		    get_unaligned_be16(qdata + pos + 2) == 1) {
			for (j = 0; j < MAX_DNS_HOOK_SIZE; j++) {
				if (!s_hook_addrs[j].inuse)
					continue;
				if (!strcmp(tmpurl, s_hook_addrs[j].url)) {
					matches[matched].offset =
						(u16)(offset + sizeof(struct dnshdr_wire));
					matches[matched].addr = s_hook_addrs[j].addr;
					matched++;
					if (!s_first_notify) {
						s_first_notify = 1;
						*should_notify = true;
						strscpy(notify_url, tmpurl,
							MAX_URL_LEN + 1);
					}
					break;
				}
			}
		}
		offset = pos + 4;
	}
	spin_unlock_bh(&s_dns_hook_lock);

	*match_count = matched;
	*querys_len = (int)offset;
	return 0;
}

static struct sk_buff *build_dns_rsp(struct sk_buff *skb, int l3_off,
				     int l4_off, int dns_off, int query_len,
				     const struct dns_query_match *matches,
				     int match_count)
{
	struct dns_ans_item *ans;
	struct sk_buff *rsp;
	struct udphdr *uh;
	struct dnshdr_wire *dh;
	int ans_len = match_count * sizeof(*ans);
	int left_len;
	u8 *left_buf = NULL;
	int i;

	ans = kcalloc(match_count, sizeof(*ans), GFP_ATOMIC);
	if (!ans)
		return NULL;
	for (i = 0; i < match_count; i++) {
		ans[i].name = htons(0xC000U | matches[i].offset);
		ans[i].type = htons(1);
		ans[i].cls = htons(1);
		ans[i].ttl = htonl(0xff);
		ans[i].data_len = htons(sizeof(__be32));
		ans[i].addr = matches[i].addr;
	}

	if (ans_len <= 0 || l3_off < 0 || l4_off < l3_off ||
	    dns_off < l4_off + (int)sizeof(*uh) || query_len < 0) {
		kfree(ans);
		return NULL;
	}

	rsp = skb_copy_expand(skb, skb_headroom(skb),
			      skb_tailroom(skb) + ans_len, GFP_ATOMIC);
	if (!rsp) {
		kfree(ans);
		return NULL;
	}
	if (skb_linearize(rsp)) {
		kfree(ans);
		kfree_skb(rsp);
		return NULL;
	}
	if ((unsigned int)dns_off + sizeof(*dh) + (unsigned int)query_len > rsp->len)
		goto err_free;
	__skb_put_zero(rsp, ans_len);

	skb_set_network_header(rsp, l3_off);
	skb_set_transport_header(rsp, l4_off);

	if (rsp->protocol == htons(ETH_P_IP)) {
		struct iphdr *iph;
		__be32 tmp;
		u32 tot_len;

		if ((unsigned int)l3_off + sizeof(*iph) > rsp->len)
			goto err_free;
		iph = ip_hdr(rsp);
		tmp = iph->saddr;
		tot_len = ntohs(iph->tot_len);
		if (tot_len > U16_MAX - ans_len ||
		    (unsigned int)l3_off + tot_len + ans_len > rsp->len)
			goto err_free;
		iph->saddr = iph->daddr;
		iph->daddr = tmp;
		iph->tot_len = htons(tot_len + ans_len);
		ip_send_check(iph);
	} else {
		struct ipv6hdr *ip6h;
		struct in6_addr tmp;
		u32 plen;

		if ((unsigned int)l3_off + sizeof(*ip6h) > rsp->len)
			goto err_free;
		ip6h = ipv6_hdr(rsp);
		tmp = ip6h->saddr;
		plen = ntohs(ip6h->payload_len);
		if (plen > U16_MAX - ans_len ||
		    (unsigned int)l3_off + sizeof(*ip6h) + plen + ans_len > rsp->len)
			goto err_free;
		ip6h->saddr = ip6h->daddr;
		ip6h->daddr = tmp;
		ip6h->payload_len = htons(plen + ans_len);
	}

	uh = udp_hdr(rsp);
	{
		u32 orig_ulen = ntohs(uh->len);

		if (orig_ulen < sizeof(*uh) + sizeof(*dh) + (unsigned int)query_len ||
		    orig_ulen > U16_MAX - ans_len ||
		    (unsigned int)l4_off + orig_ulen + ans_len > rsp->len)
			goto err_free;
		uh->dest = uh->source;
		uh->source = htons(DNS_DST_PORT);
		uh->len = htons(orig_ulen + ans_len);
		uh->check = 0;

		left_len = (int)orig_ulen - (int)sizeof(*uh) -
			   (int)sizeof(*dh) - query_len;
	}
	if (left_len < 0)
		goto err_free;

	dh = (struct dnshdr_wire *)(rsp->data + dns_off);
	dh->flag = htons(DNS_RSP_FLAG | DNS_RD_FLAG | DNS_RA_FLAG);
	dh->ans_count = htons(match_count);
	dh->ns_count = 0;
	dh->ar_count = 0;

	if (left_len > 0) {
		left_buf = kmalloc(left_len, GFP_ATOMIC);
		if (!left_buf)
			goto err_free;
		if (skb_copy_bits(rsp, dns_off + sizeof(*dh) + query_len,
				  left_buf, left_len))
			goto err_free;
	}
	if (skb_store_bits(rsp, dns_off + sizeof(*dh) + query_len,
			   ans, ans_len))
		goto err_free;
	if (left_buf && skb_store_bits(rsp, dns_off + sizeof(*dh) + query_len +
				       ans_len, left_buf, left_len))
		goto err_free;
	kfree(left_buf);
	kfree(ans);

	if (rsp->protocol == htons(ETH_P_IP)) {
		struct iphdr *iph = ip_hdr(rsp);
		u16 ulen = ntohs(uh->len);
		__wsum csum = skb_checksum(rsp, l4_off, ulen, 0);

		uh->check = csum_tcpudp_magic(iph->saddr, iph->daddr, ulen,
					      IPPROTO_UDP, csum);
	} else {
		struct ipv6hdr *ip6h = ipv6_hdr(rsp);
		u16 ulen = ntohs(uh->len);
		__wsum csum = skb_checksum(rsp, l4_off, ulen, 0);

		uh->check = csum_ipv6_magic(&ip6h->saddr, &ip6h->daddr, ulen,
					    IPPROTO_UDP, csum);
	}
	if (!uh->check)
		uh->check = CSUM_MANGLED_0;
	rsp->ip_summed = CHECKSUM_UNNECESSARY;
	rsp->mark |= DNS_HOOK_MARK_MASK;
	return rsp;

err_free:
	kfree(left_buf);
	kfree(ans);
	kfree_skb(rsp);
	return NULL;
}

static noinline int dns_hook_process_output(struct sk_buff *skb,
					    const struct nf_hook_state *state)
{
	struct dns_query_match *matches;
	struct sk_buff *rsp;
	struct dnshdr_wire dh_buf;
	const struct dnshdr_wire *dh;
	const struct udphdr *uh;
	struct udphdr uh_buf;
	int l3_off, l4_off, dns_off, qlen = 0, match_count = 0;
	u16 query_count, udp_len;
	u32 qbytes;
	u8 *qcopy;
	char notify_url[MAX_URL_LEN + 1];
	bool should_notify = false;

	if (!READ_ONCE(s_dns_hook_enable) || !READ_ONCE(s_dns_hook_count) ||
	    (skb->mark & DNS_HOOK_MARK_MASK))
		return -1;
	if (skb->len > MAX_DNS_PACKET_LEN)
		return -1;

	l3_off = skb_network_offset(skb);
	if (l3_off < 0)
		return -1;

	if (skb->protocol == htons(ETH_P_IP)) {
		struct iphdr iph_buf;
		const struct iphdr *iph = skb_header_pointer(skb, l3_off,
							     sizeof(iph_buf),
							     &iph_buf);

		if (!iph || iph->ihl < 5 || ip_is_fragment(iph) ||
		    iph->protocol != IPPROTO_UDP)
			return -1;
		l4_off = l3_off + iph->ihl * 4;
	} else if (skb->protocol == htons(ETH_P_IPV6)) {
		struct ipv6hdr ip6h_buf;
		const struct ipv6hdr *ip6h = skb_header_pointer(skb, l3_off,
								sizeof(ip6h_buf),
								&ip6h_buf);

		if (!ip6h || ip6h->nexthdr != IPPROTO_UDP)
			return -1;
		l4_off = l3_off + sizeof(*ip6h);
	} else {
		return -1;
	}

	uh = skb_header_pointer(skb, l4_off, sizeof(uh_buf), &uh_buf);
	if (!uh || uh->dest != htons(DNS_DST_PORT))
		return -1;
	udp_len = ntohs(uh->len);
	if (udp_len <= sizeof(*uh) + sizeof(*dh) || l4_off + udp_len > skb->len)
		return -1;

	dns_off = l4_off + sizeof(*uh);
	dh = skb_header_pointer(skb, dns_off, sizeof(dh_buf), &dh_buf);
	if (!dh)
		return -1;
	query_count = ntohs(dh->query_count);
	if (!query_count || query_count > MAX_QUERY_SIZE)
		return -1;

	qbytes = udp_len - sizeof(*uh) - sizeof(*dh);
	qcopy = kmalloc(qbytes, GFP_ATOMIC);
	if (!qcopy)
		return -1;
	if (skb_copy_bits(skb, dns_off + sizeof(*dh), qcopy, qbytes)) {
		kfree(qcopy);
		return -1;
	}

	matches = kcalloc(query_count, sizeof(*matches), GFP_ATOMIC);
	if (!matches) {
		kfree(qcopy);
		return -1;
	}
	if (parse_dns_queries(qcopy, qbytes, query_count, matches,
			      &match_count, &qlen, notify_url,
			      &should_notify)) {
		kfree(matches);
		kfree(qcopy);
		return -1;
	}
	kfree(qcopy);

	if (should_notify)
		dns_send_first_event(notify_url);
	if (!match_count) {
		kfree(matches);
		return -1;
	}

	rsp = build_dns_rsp(skb, l3_off, l4_off, dns_off, qlen,
			    matches, match_count);
	kfree(matches);
	if (!rsp)
		return -1;

	nf_reset_ct(rsp);
	nf_ct_attach(rsp, skb);
	/*
	 * Pass sk = NULL so SO_BINDTODEVICE / sk_bound_dev_if on netd's outbound
	 * query socket never forces the spoofed local DNS reply out wlan0/rmnet.
	 */
	if (skb->protocol == htons(ETH_P_IP)) {
		if (ip_route_me_harder(state->net, NULL, rsp, RTN_UNSPEC)) {
			kfree_skb(rsp);
			return -1;
		}
		ip_local_out(state->net, NULL, rsp);
	} else {
		if (ip6_route_me_harder(state->net, NULL, rsp)) {
			kfree_skb(rsp);
			return -1;
		}
		ip6_local_out(state->net, NULL, rsp);
	}
	return 0;
}

static unsigned int oplus_dns_hook_out(void *priv, struct sk_buff *skb,
				       const struct nf_hook_state *state)
{
	if (!skb || !state || !READ_ONCE(s_dns_hook_enable) ||
	    likely(!READ_ONCE(s_dns_hook_count)) ||
	    (skb->mark & DNS_HOOK_MARK_MASK))
		return NF_ACCEPT;
	if (dns_hook_process_output(skb, state) == 0) {
		kfree_skb(skb);
		return NF_STOLEN;
	}
	return NF_ACCEPT;
}

static struct nf_hook_ops s_dns_nf_ops[] __read_mostly = {
	{
		.hook = oplus_dns_hook_out,
		.pf = NFPROTO_IPV4,
		.hooknum = NF_INET_LOCAL_OUT,
		.priority = NF_IP_PRI_FILTER + 1,
	},
	{
		.hook = oplus_dns_hook_out,
		.pf = NFPROTO_IPV6,
		.hooknum = NF_INET_LOCAL_OUT,
		.priority = NF_IP_PRI_FILTER + 1,
	},
};

static int dns_add_url(const struct nlattr *nla)
{
	const u8 *data;
	u8 len;
	__be32 addr;
	int i, free_idx = -1, ret = 0;

	if (nla_len(nla) < 1)
		return -EINVAL;
	data = nla_data(nla);
	len = data[0];
	if (!len || len > MAX_URL_LEN || nla_len(nla) < 1 + len + 4)
		return -EINVAL;
	memcpy(&addr, data + 1 + len, sizeof(addr));

	spin_lock_bh(&s_dns_hook_lock);
	for (i = 0; i < MAX_DNS_HOOK_SIZE; i++) {
		if (s_hook_addrs[i].inuse) {
			if (strlen(s_hook_addrs[i].url) == len &&
			    !memcmp(s_hook_addrs[i].url, data + 1, len)) {
				s_hook_addrs[i].addr = addr;
				goto out;
			}
		} else if (free_idx < 0) {
			free_idx = i;
		}
	}
	if (free_idx >= 0) {
		memcpy(s_hook_addrs[free_idx].url, data + 1, len);
		s_hook_addrs[free_idx].url[len] = '\0';
		s_hook_addrs[free_idx].addr = addr;
		s_hook_addrs[free_idx].inuse = 1;
		s_dns_hook_count++;
	} else {
		ret = -ENOSPC;
	}
out:
	spin_unlock_bh(&s_dns_hook_lock);
	return ret;
}

static int dns_del_url(const struct nlattr *nla)
{
	const u8 *data;
	u8 len;
	int i;
	bool deleted = false;

	if (nla_len(nla) < 1)
		return -EINVAL;
	data = nla_data(nla);
	len = data[0];
	if (!len || len > MAX_URL_LEN || nla_len(nla) < 1 + len)
		return -EINVAL;

	spin_lock_bh(&s_dns_hook_lock);
	for (i = 0; i < MAX_DNS_HOOK_SIZE; i++) {
		if (s_hook_addrs[i].inuse &&
		    strlen(s_hook_addrs[i].url) == len &&
		    !memcmp(s_hook_addrs[i].url, data + 1, len)) {
			memset(&s_hook_addrs[i], 0, sizeof(s_hook_addrs[i]));
			if (s_dns_hook_count)
				s_dns_hook_count--;
			deleted = true;
		}
	}
	spin_unlock_bh(&s_dns_hook_lock);
	return deleted ? 0 : -ENOENT;
}

static int dns_clear_urls(void)
{
	spin_lock_bh(&s_dns_hook_lock);
	memset(s_hook_addrs, 0, sizeof(s_hook_addrs));
	s_dns_hook_count = 0;
	spin_unlock_bh(&s_dns_hook_lock);
	return 0;
}

static int dns_genl_rcv(struct sk_buff *skb, struct genl_info *info)
{
	struct nlattr *nla;
	int rem;

	if (!info || !info->genlhdr || !info->snd_portid)
		return -EINVAL;
	if (!uid_eq(current_uid(), GLOBAL_ROOT_UID) &&
	    !uid_eq(current_uid(), KUIDT_INIT(1000)) &&
	    !capable(CAP_NET_ADMIN))
		return -EPERM;
	nla = genlmsg_data(info->genlhdr);
	rem = genlmsg_len(info->genlhdr);
	if (!nla_ok(nla, rem))
		return -EINVAL;
	WRITE_ONCE(s_user_pid, info->snd_portid);

	switch (nla_type(nla)) {
	case OPLUS_DNS_HOOK_MSG_ENABLE:
		if (nla_len(nla) < (int)sizeof(u32))
			return -EINVAL;
		WRITE_ONCE(s_dns_hook_enable, *(const u32 *)nla_data(nla));
		return 0;
	case OPLUS_DNS_HOOK_MSG_ADD_URL:
		return dns_add_url(nla);
	case OPLUS_DNS_HOOK_MSG_DEL_URL:
		return dns_del_url(nla);
	case OPLUS_DNS_HOOK_MSG_CLEAR_URL:
		return dns_clear_urls();
	default:
		return -EINVAL;
	}
}

static const struct genl_ops s_dns_genl_ops[] = {
	{
		.cmd = OPLUS_DNS_HOOK_CMD_SET,
		.flags = 0,
		.doit = dns_genl_rcv,
	},
};

static struct genl_family s_dns_genl_family = {
	.name = OPLUS_DNS_HOOK_FAMILY_NAME,
	.version = OPLUS_DNS_HOOK_FAMILY_VERSION,
	.module = THIS_MODULE,
	.maxattr = OPLUS_DNS_HOOK_MSG_MAX,
	.ops = s_dns_genl_ops,
	.n_ops = ARRAY_SIZE(s_dns_genl_ops),
	.resv_start_op = OPLUS_DNS_HOOK_CMD_MAX + 1,
};

static struct ctl_table s_dns_sysctl_table[] = {
	{
		.procname = "debug",
		.data = &s_debug,
		.maxlen = sizeof(s_debug),
		.mode = 0644,
		.proc_handler = proc_dointvec,
	},
	{
		.procname = "enable",
		.data = &s_dns_hook_enable,
		.maxlen = sizeof(s_dns_hook_enable),
		.mode = 0644,
		.proc_handler = proc_douintvec,
	},
	{
		.procname = "hook_count",
		.data = &s_dns_hook_count,
		.maxlen = sizeof(s_dns_hook_count),
		.mode = 0444,
		.proc_handler = proc_douintvec,
	},
	{
		.procname = "first_notify",
		.data = &s_first_notify,
		.maxlen = sizeof(s_first_notify),
		.mode = 0644,
		.proc_handler = proc_dointvec,
	},
	{}
};

int oplus_dns_hook_init(void)
{
	int ret;

	memset(s_hook_addrs, 0, sizeof(s_hook_addrs));
	s_dns_sysctl_hdr = register_net_sysctl(&init_net, "net/oplus_dns_hook",
					       s_dns_sysctl_table);
	if (!s_dns_sysctl_hdr)
		return -ENOMEM;

	ret = nf_register_net_hooks(&init_net, s_dns_nf_ops,
				    ARRAY_SIZE(s_dns_nf_ops));
	if (ret)
		goto err_sysctl;

	ret = genl_register_family(&s_dns_genl_family);
	if (ret)
		goto err_nf;
	return 0;

err_nf:
	nf_unregister_net_hooks(&init_net, s_dns_nf_ops,
				ARRAY_SIZE(s_dns_nf_ops));
	synchronize_net();
err_sysctl:
	unregister_net_sysctl_table(s_dns_sysctl_hdr);
	s_dns_sysctl_hdr = NULL;
	return ret;
}

void oplus_dns_hook_fini(void)
{
	genl_unregister_family(&s_dns_genl_family);
	nf_unregister_net_hooks(&init_net, s_dns_nf_ops,
				ARRAY_SIZE(s_dns_nf_ops));
	synchronize_net();
	if (s_dns_sysctl_hdr) {
		unregister_net_sysctl_table(s_dns_sysctl_hdr);
		s_dns_sysctl_hdr = NULL;
	}
}
