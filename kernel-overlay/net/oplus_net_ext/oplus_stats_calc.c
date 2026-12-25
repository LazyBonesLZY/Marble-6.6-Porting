// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPlus per-interface / per-UID traffic stats calculator exposing
 * genl family "oplus_stats" and sysctl net/oplus_stats_calc.
 */

#include <linux/atomic.h>
#include <linux/capability.h>
#include <linux/cred.h>
#include <linux/hashtable.h>
#include <linux/if.h>
#include <linux/jhash.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/netfilter.h>
#include <linux/netfilter_ipv4.h>
#include <linux/netfilter_ipv6.h>
#include <linux/rcupdate.h>
#include <linux/skbuff.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/sysctl.h>
#include <net/genetlink.h>
#include <net/sock.h>

#include "oplus_network_tuning.h"

#define OPLUS_STATS_CALC_FAMILY_NAME	"oplus_stats"
#define OPLUS_STATS_CALC_FAMILY_VERSION	1
#define UPLOAD_MIN_LEN			256U
#define UPLOAD_MAX_LEN			3000U
#define STATS_MAX_ENTRIES		1024U

enum {
	OPLUS_STATS_CALC_MSG_UNSPEC,
	OPLUS_STATS_CALC_MSG_GET_ALL,
	OPLUS_STATS_CALC_MSG_SET_ENABLED,
	__OPLUS_STATS_CALC_MSG_MAX,
};
#define OPLUS_STATS_CALC_MSG_MAX (__OPLUS_STATS_CALC_MSG_MAX - 1)

enum {
	OPLUS_STATS_CALC_CMD_UNSPEC,
	OPLUS_STATS_CALC_CMD_DOWN,
	OPLUS_STATS_CALC_CMD_UP,
	__OPLUS_STATS_CALC_CMD_MAX,
};
#define OPLUS_STATS_CALC_CMD_MAX (__OPLUS_STATS_CALC_CMD_MAX - 1)

#pragma pack(4)
struct iface_uid_stats_value {
	char iface[IFNAMSIZ];
	u32 uid;
	u64 rx_bytes;
	u64 tx_bytes;
	u64 rx_packets;
	u64 tx_packets;
};
#pragma pack()

struct iface_uid_stats {
	struct hlist_node node;
	char iface[IFNAMSIZ];
	u32 uid;
	atomic64_t rx_bytes;
	atomic64_t tx_bytes;
	atomic64_t rx_packets;
	atomic64_t tx_packets;
};

static const u8 s_upload_magic[8] = {
	0xFF, 0xFF, 0xFF, 0x4D, 0x41, 0x47, 0x49, 0x43,
};

static DEFINE_SPINLOCK(s_stats_lock);
static DEFINE_HASHTABLE(s_stats_map, 8);
static int s_stats_enable = 1;
static int s_stats_enable_min;
static int s_stats_enable_max = 1;
static int s_debug;
static u32 s_stats_count;
static int s_upload_size = UPLOAD_MAX_LEN;
static int s_upload_min = UPLOAD_MIN_LEN;
static int s_upload_max = UPLOAD_MAX_LEN;
static struct ctl_table_header *s_stats_sysctl_hdr;
static struct genl_family s_stats_genl_family;

static u32 stats_hash_key(const char *iface, u32 uid)
{
	return jhash(iface, strnlen(iface, IFNAMSIZ - 1), uid);
}

static inline void stats_account(struct iface_uid_stats *pos, u32 len,
				 int is_rx)
{
	if (is_rx) {
		atomic64_add(len, &pos->rx_bytes);
		atomic64_inc(&pos->rx_packets);
	} else {
		atomic64_add(len, &pos->tx_bytes);
		atomic64_inc(&pos->tx_packets);
	}
}

static void add_iface_uid_stats(const char *iface, u32 uid, u32 len, int is_rx)
{
	u32 key = stats_hash_key(iface, uid);
	struct iface_uid_stats *pos;

	BUILD_BUG_ON(!IS_ALIGNED(offsetof(struct iface_uid_stats, rx_bytes),
				 sizeof(s64)));

	rcu_read_lock();
	hash_for_each_possible_rcu(s_stats_map, pos, node, key) {
		if (pos->uid == uid &&
		    !strncmp(pos->iface, iface, IFNAMSIZ)) {
			stats_account(pos, len, is_rx);
			rcu_read_unlock();
			return;
		}
	}
	rcu_read_unlock();

	spin_lock_bh(&s_stats_lock);
	hash_for_each_possible(s_stats_map, pos, node, key) {
		if (pos->uid == uid &&
		    !strncmp(pos->iface, iface, IFNAMSIZ)) {
			stats_account(pos, len, is_rx);
			spin_unlock_bh(&s_stats_lock);
			return;
		}
	}
	if (s_stats_count >= STATS_MAX_ENTRIES) {
		spin_unlock_bh(&s_stats_lock);
		return;
	}
	pos = kzalloc(sizeof(*pos), GFP_ATOMIC);
	if (!pos) {
		spin_unlock_bh(&s_stats_lock);
		return;
	}
	INIT_HLIST_NODE(&pos->node);
	strscpy(pos->iface, iface, IFNAMSIZ);
	pos->uid = uid;
	if (is_rx) {
		atomic64_set(&pos->rx_bytes, len);
		atomic64_set(&pos->rx_packets, 1);
	} else {
		atomic64_set(&pos->tx_bytes, len);
		atomic64_set(&pos->tx_packets, 1);
	}
	hash_add_rcu(s_stats_map, &pos->node, key);
	WRITE_ONCE(s_stats_count, s_stats_count + 1);
	spin_unlock_bh(&s_stats_lock);
}

static int stats_send_chunk(u32 pid, const u8 *data, u32 len)
{
	struct sk_buff *skb;
	void *head;
	int ret;

	if (!pid || !data || !len)
		return -EINVAL;
	skb = genlmsg_new(nla_total_size(len), GFP_KERNEL);
	if (!skb)
		return -ENOMEM;
	head = genlmsg_put(skb, pid, 0, &s_stats_genl_family, 0,
			   OPLUS_STATS_CALC_CMD_UP);
	if (!head || nla_put(skb, OPLUS_STATS_CALC_MSG_GET_ALL, len, data)) {
		nlmsg_free(skb);
		return -EMSGSIZE;
	}
	genlmsg_end(skb, head);
	ret = genlmsg_unicast(&init_net, skb, pid);
	return ret < 0 ? ret : 0;
}

static int send_all_stats(u32 pid)
{
	struct iface_uid_stats_value *snap = NULL;
	struct iface_uid_stats *pos;
	u32 alloc_cnt, copied = 0, chunk_sz, cur_len, data_len, i;
	u8 *buf;
	int bkt, ret = 0;

	chunk_sz = (u32)clamp_t(int, READ_ONCE(s_upload_size),
				UPLOAD_MIN_LEN, UPLOAD_MAX_LEN);

	alloc_cnt = READ_ONCE(s_stats_count);
	if (alloc_cnt) {
		alloc_cnt = min_t(u32, alloc_cnt + 16U, STATS_MAX_ENTRIES);
		snap = kvcalloc(alloc_cnt, sizeof(*snap), GFP_KERNEL);
		if (!snap)
			return -ENOMEM;

		spin_lock_bh(&s_stats_lock);
		hash_for_each(s_stats_map, bkt, pos, node) {
			if (copied < alloc_cnt) {
				struct iface_uid_stats_value *v = &snap[copied++];

				strscpy(v->iface, pos->iface, IFNAMSIZ);
				v->uid = pos->uid;
				v->rx_bytes = (u64)atomic64_read(&pos->rx_bytes);
				v->tx_bytes = (u64)atomic64_read(&pos->tx_bytes);
				v->rx_packets = (u64)atomic64_read(&pos->rx_packets);
				v->tx_packets = (u64)atomic64_read(&pos->tx_packets);
			}
		}
		spin_unlock_bh(&s_stats_lock);
	}

	buf = kmalloc(chunk_sz, GFP_KERNEL);
	if (!buf) {
		kvfree(snap);
		return -ENOMEM;
	}

	data_len = copied * sizeof(*snap);
	cur_len = 0;
	memcpy(buf + cur_len, s_upload_magic, sizeof(s_upload_magic));
	cur_len += sizeof(s_upload_magic);
	memcpy(buf + cur_len, &copied, sizeof(u32));
	cur_len += sizeof(u32);
	memcpy(buf + cur_len, &data_len, sizeof(u32));
	cur_len += sizeof(u32);

	for (i = 0; i < copied; i++) {
		if (chunk_sz - cur_len < sizeof(*snap)) {
			ret = stats_send_chunk(pid, buf, cur_len);
			if (ret)
				goto out;
			cur_len = 0;
		}
		memcpy(buf + cur_len, &snap[i], sizeof(*snap));
		cur_len += sizeof(*snap);
	}
	if (cur_len)
		ret = stats_send_chunk(pid, buf, cur_len);

out:
	kfree(buf);
	kvfree(snap);
	return ret;
}

static u32 skb_uid_safe(struct sk_buff *skb)
{
	struct sock *sk = skb_to_full_sk(skb);

	if (!sk || !sk_fullsock(sk))
		return (u32)overflowuid;
	return __kuid_val(READ_ONCE(sk->sk_uid));
}

static unsigned int stats_in_hook(void *priv, struct sk_buff *skb,
				  const struct nf_hook_state *state)
{
	if (READ_ONCE(s_stats_enable) && skb && skb->dev)
		add_iface_uid_stats(skb->dev->name, skb_uid_safe(skb),
				    skb->len, 1);
	return NF_ACCEPT;
}

static unsigned int stats_out_hook(void *priv, struct sk_buff *skb,
				   const struct nf_hook_state *state)
{
	if (READ_ONCE(s_stats_enable) && skb && skb->dev)
		add_iface_uid_stats(skb->dev->name, skb_uid_safe(skb),
				    skb->len, 0);
	return NF_ACCEPT;
}

static struct nf_hook_ops s_stats_nf_ops[] __read_mostly = {
	{
		.hook = stats_in_hook,
		.pf = NFPROTO_IPV4,
		.hooknum = NF_INET_LOCAL_IN,
		.priority = NF_IP_PRI_FILTER + 1,
	},
	{
		.hook = stats_out_hook,
		.pf = NFPROTO_IPV4,
		.hooknum = NF_INET_POST_ROUTING,
		.priority = NF_IP_PRI_FILTER + 1,
	},
	{
		.hook = stats_in_hook,
		.pf = NFPROTO_IPV6,
		.hooknum = NF_INET_LOCAL_IN,
		.priority = NF_IP_PRI_FILTER + 1,
	},
	{
		.hook = stats_out_hook,
		.pf = NFPROTO_IPV6,
		.hooknum = NF_INET_POST_ROUTING,
		.priority = NF_IP_PRI_FILTER + 1,
	},
};

static int stats_genl_rcv(struct sk_buff *skb, struct genl_info *info)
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

	switch (nla_type(nla)) {
	case OPLUS_STATS_CALC_MSG_GET_ALL:
		return send_all_stats(info->snd_portid);
	case OPLUS_STATS_CALC_MSG_SET_ENABLED: {
		u32 enabled;

		if (nla_len(nla) == sizeof(u8))
			enabled = nla_get_u8(nla);
		else if (nla_len(nla) == sizeof(u32))
			enabled = nla_get_u32(nla);
		else
			return -EINVAL;
		WRITE_ONCE(s_stats_enable, enabled ? 1 : 0);
		return 0;
	}
	default:
		return -EINVAL;
	}
}

static const struct nla_policy
s_stats_genl_policy[OPLUS_STATS_CALC_MSG_MAX + 1] = {
	[OPLUS_STATS_CALC_MSG_GET_ALL] = { .type = NLA_UNSPEC },
	[OPLUS_STATS_CALC_MSG_SET_ENABLED] = {
		.type = NLA_BINARY,
		.len = sizeof(u32),
	},
};

static const struct genl_ops s_stats_genl_ops[] = {
	{
		.cmd = OPLUS_STATS_CALC_CMD_DOWN,
		.flags = 0,
		.doit = stats_genl_rcv,
	},
};

static struct genl_family s_stats_genl_family = {
	.name = OPLUS_STATS_CALC_FAMILY_NAME,
	.version = OPLUS_STATS_CALC_FAMILY_VERSION,
	.module = THIS_MODULE,
	.maxattr = OPLUS_STATS_CALC_MSG_MAX,
	.policy = s_stats_genl_policy,
	.ops = s_stats_genl_ops,
	.n_ops = ARRAY_SIZE(s_stats_genl_ops),
	.resv_start_op = OPLUS_STATS_CALC_CMD_MAX + 1,
};

static struct ctl_table s_stats_sysctl_table[] = {
	{
		.procname = "enable",
		.data = &s_stats_enable,
		.maxlen = sizeof(s_stats_enable),
		.mode = 0644,
		.proc_handler = proc_dointvec_minmax,
		.extra1 = &s_stats_enable_min,
		.extra2 = &s_stats_enable_max,
	},
	{
		.procname = "debug",
		.data = &s_debug,
		.maxlen = sizeof(s_debug),
		.mode = 0644,
		.proc_handler = proc_dointvec,
	},
	{
		.procname = "count",
		.data = &s_stats_count,
		.maxlen = sizeof(s_stats_count),
		.mode = 0444,
		.proc_handler = proc_douintvec,
	},
	{
		.procname = "upload_size",
		.data = &s_upload_size,
		.maxlen = sizeof(s_upload_size),
		.mode = 0644,
		.proc_handler = proc_dointvec_minmax,
		.extra1 = &s_upload_min,
		.extra2 = &s_upload_max,
	},
	{}
};

int oplus_stats_calc_init(void)
{
	int ret;

	s_stats_sysctl_hdr = register_net_sysctl(&init_net,
						 "net/oplus_stats_calc",
						 s_stats_sysctl_table);
	if (!s_stats_sysctl_hdr)
		return -ENOMEM;

	ret = nf_register_net_hooks(&init_net, s_stats_nf_ops,
				    ARRAY_SIZE(s_stats_nf_ops));
	if (ret)
		goto err_sysctl;

	ret = genl_register_family(&s_stats_genl_family);
	if (ret)
		goto err_nf;
	return 0;

err_nf:
	nf_unregister_net_hooks(&init_net, s_stats_nf_ops,
				ARRAY_SIZE(s_stats_nf_ops));
	synchronize_net();
err_sysctl:
	unregister_net_sysctl_table(s_stats_sysctl_hdr);
	s_stats_sysctl_hdr = NULL;
	return ret;
}

void oplus_stats_calc_fini(void)
{
	struct iface_uid_stats *pos;
	struct hlist_node *next;
	int bkt;

	genl_unregister_family(&s_stats_genl_family);
	nf_unregister_net_hooks(&init_net, s_stats_nf_ops,
				ARRAY_SIZE(s_stats_nf_ops));
	synchronize_net();
	if (s_stats_sysctl_hdr) {
		unregister_net_sysctl_table(s_stats_sysctl_hdr);
		s_stats_sysctl_hdr = NULL;
	}
	spin_lock_bh(&s_stats_lock);
	hash_for_each_safe(s_stats_map, bkt, next, pos, node) {
		hash_del(&pos->node);
		kfree(pos);
	}
	s_stats_count = 0;
	spin_unlock_bh(&s_stats_lock);
}
