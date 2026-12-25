// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPlus DPI core: classifies registered UID sockets via NF hooks,
 * tags sk->android_oem_data1 (consumed by oplus_game_first.ko), and
 * reports per-stream/UID throughput over comm_netlink.
 */

#include <linux/crc32.h>
#include <linux/hashtable.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/netfilter.h>
#include <linux/netfilter_ipv4.h>
#include <linux/netfilter_ipv6.h>
#include <linux/rcupdate.h>
#include <linux/skbuff.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/sysctl.h>
#include <linux/tcp.h>
#include <linux/timekeeping.h>
#include <linux/timer.h>
#include <linux/udp.h>
#include <net/ip.h>
#include <net/ipv6.h>
#include <net/sock.h>

#include "oplus_data_module.h"

#define DEFAULT_SPEED_CALC_INTVL_MS	1500U
#define DEFAULT_SPEED_EXPIRE_MS		2000U
#define DEFAULT_DPI_TIMEOUT_MS		5000U
#define DPI_HASH_BITS			3
#define DPI_MAX_SOCKETS			1024U
#define DPI_MAX_RSP_ITEMS		64U
#define NS_PER_MS			1000000ULL
#define NS_PER_SEC			1000000000ULL

enum dpi_level_type_e {
	DPI_LEVEL_UNSPEC,
	DPI_LEVEL_UID,
	DPI_LEVEL_APP,
	DPI_LEVEL_FUNC,
	DPI_LEVEL_STREAM,
	DPI_LEVEL_MAX,
};

struct stats_dir {
	u64 bytes;
	u64 last_bytes;
	u64 packets;
	u64 speed;
	u64 byte_uptime;
	u64 speed_uptime;
};

struct dpi_if_stats {
	struct hlist_node node;
	int if_idx;
	struct stats_dir rx;
	struct stats_dir tx;
};

struct dpi_hash_stats {
	struct dpi_if_stats total;
	u32 count;
	DECLARE_HASHTABLE(map, DPI_HASH_BITS);
};

struct dpi_result_node {
	struct hlist_node node;
	struct hlist_head child_list;
	u32 child_count;
	enum dpi_level_type_e level;
	struct dpi_result_node *parent;
	u32 uid;
	u64 update_time;
	u64 dpi_id;
	struct dpi_hash_stats stats;
};

struct dpi_socket_node {
	struct hlist_node tree_node;
	struct hlist_node list_node;
	struct dpi_result_node *result;
	struct dpi_match_data data;
	struct dpi_if_stats stats;
};

struct dpi_notify_node {
	struct hlist_node node;
	u64 dpi_id;
	dpi_notify_fn fn;
};

struct dpi_app_cfg {
	struct hlist_node node;
	struct rcu_head rcu;
	u32 uid;
	dpi_match_fn fn;
};

static DEFINE_SPINLOCK(s_dpi_lock);
static DEFINE_SPINLOCK(s_match_lock);
static HLIST_HEAD(s_notify_head);
static HLIST_HEAD(s_match_app_head);
static HLIST_HEAD(s_app_result_head);
static HLIST_HEAD(s_uid_result_head);
static DEFINE_HASHTABLE(s_socket_map, DPI_HASH_BITS + 1);

static int s_debug;
static u32 s_notify_count;
static u32 s_match_app_count;
static u32 s_result_count[DPI_LEVEL_MAX];
static u32 s_socket_count;
static u32 s_speed_intvl_ms = DEFAULT_SPEED_CALC_INTVL_MS;
static u32 s_speed_expire_ms = DEFAULT_SPEED_EXPIRE_MS;
static u32 s_dpi_timeout_ms = DEFAULT_DPI_TIMEOUT_MS;
static int s_match_all_uid;
static bool s_dpi_unloading;

static struct timer_list s_timeout_timer;
static struct ctl_table_header *s_dpi_sysctl_hdr;

static u32 tuple_hash(const struct dpi_tuple *t)
{
	return crc32_be(0, (const u8 *)t, sizeof(*t));
}

int oplus_dpi_register_result_notify(u64 dpi_id, dpi_notify_fn fn)
{
	struct dpi_notify_node *pos;

	if (!fn)
		return -EINVAL;
	spin_lock_bh(&s_dpi_lock);
	hlist_for_each_entry(pos, &s_notify_head, node) {
		if (pos->dpi_id == dpi_id) {
			spin_unlock_bh(&s_dpi_lock);
			return 0;
		}
	}
	pos = kmalloc(sizeof(*pos), GFP_ATOMIC);
	if (!pos) {
		spin_unlock_bh(&s_dpi_lock);
		return -ENOMEM;
	}
	INIT_HLIST_NODE(&pos->node);
	pos->dpi_id = dpi_id;
	pos->fn = fn;
	hlist_add_head(&pos->node, &s_notify_head);
	s_notify_count++;
	spin_unlock_bh(&s_dpi_lock);
	return 0;
}

int oplus_dpi_unregister_result_notify(u64 dpi_id)
{
	struct dpi_notify_node *pos;
	struct hlist_node *next;

	spin_lock_bh(&s_dpi_lock);
	hlist_for_each_entry_safe(pos, next, &s_notify_head, node) {
		if (pos->dpi_id == dpi_id) {
			hlist_del_init(&pos->node);
			kfree(pos);
			s_notify_count--;
			break;
		}
	}
	spin_unlock_bh(&s_dpi_lock);
	return 0;
}

int oplus_dpi_register_app_match(u32 uid, dpi_match_fn fn)
{
	struct dpi_app_cfg *pos;

	if (!fn)
		return -EINVAL;
	spin_lock_bh(&s_match_lock);
	hlist_for_each_entry(pos, &s_match_app_head, node) {
		if (pos->uid == uid) {
			WRITE_ONCE(pos->fn, fn);
			spin_unlock_bh(&s_match_lock);
			return 0;
		}
	}
	pos = kmalloc(sizeof(*pos), GFP_ATOMIC);
	if (!pos) {
		spin_unlock_bh(&s_match_lock);
		return -ENOMEM;
	}
	INIT_HLIST_NODE(&pos->node);
	pos->uid = uid;
	WRITE_ONCE(pos->fn, fn);
	hlist_add_head_rcu(&pos->node, &s_match_app_head);
	WRITE_ONCE(s_match_app_count, s_match_app_count + 1);
	spin_unlock_bh(&s_match_lock);
	return 0;
}

int oplus_dpi_unregister_app_match(u32 uid)
{
	struct dpi_app_cfg *pos;
	struct hlist_node *next;

	spin_lock_bh(&s_match_lock);
	hlist_for_each_entry_safe(pos, next, &s_match_app_head, node) {
		if (pos->uid == uid) {
			hlist_del_rcu(&pos->node);
			kfree_rcu(pos, rcu);
			WRITE_ONCE(s_match_app_count, s_match_app_count - 1);
			break;
		}
	}
	spin_unlock_bh(&s_match_lock);
	return 0;
}

static dpi_match_fn find_match_fn(u32 uid)
{
	struct dpi_app_cfg *pos;
	dpi_match_fn fn = NULL;

	rcu_read_lock();
	hlist_for_each_entry_rcu(pos, &s_match_app_head, node) {
		if (pos->uid == uid) {
			fn = READ_ONCE(pos->fn);
			break;
		}
	}
	rcu_read_unlock();
	return fn;
}

static void init_hash_stats(struct dpi_hash_stats *hs)
{
	memset(hs, 0, sizeof(*hs));
	INIT_HLIST_NODE(&hs->total.node);
	hash_init(hs->map);
}

static void destroy_hash_stats(struct dpi_hash_stats *hs)
{
	struct dpi_if_stats *pos;
	struct hlist_node *next;
	int bkt;

	hash_for_each_safe(hs->map, bkt, next, pos, node) {
		hash_del(&pos->node);
		kfree(pos);
	}
	hs->count = 0;
}

static inline bool dpi_ts_expired(u64 now, u64 ts, u64 expire_ns)
{
	return now > ts && (now - ts) > expire_ns;
}

static void update_speed_dir(struct stats_dir *d, u32 len, u64 now)
{
	u64 intvl_ns = (u64)max_t(u32, READ_ONCE(s_speed_intvl_ms), 100U) *
		       NS_PER_MS;
	u64 dt;

	d->bytes += len;
	d->packets++;
	if (now > d->byte_uptime)
		d->byte_uptime = now;
	if (!d->speed_uptime) {
		d->speed_uptime = now;
		d->last_bytes = d->bytes;
		return;
	}
	if (now <= d->speed_uptime)
		return;
	dt = now - d->speed_uptime;
	if (dt >= intvl_ns) {
		d->speed = div64_u64((d->bytes - d->last_bytes) * 8ULL *
				     NS_PER_SEC, dt);
		d->last_bytes = d->bytes;
		d->speed_uptime = now;
	}
}

static void update_hash_stats(u32 skb_len, int dir, int if_idx,
			      struct dpi_hash_stats *hs, u64 now)
{
	struct dpi_if_stats *pos;

	update_speed_dir(dir ? &hs->total.tx : &hs->total.rx, skb_len, now);
	hash_for_each_possible(hs->map, pos, node, if_idx) {
		if (pos->if_idx == if_idx) {
			update_speed_dir(dir ? &pos->tx : &pos->rx,
					 skb_len, now);
			return;
		}
	}
	if (hs->count >= 16)
		return;
	pos = kzalloc(sizeof(*pos), GFP_ATOMIC);
	if (!pos)
		return;
	pos->if_idx = if_idx;
	INIT_HLIST_NODE(&pos->node);
	hash_add(hs->map, &pos->node, if_idx);
	hs->count++;
	update_speed_dir(dir ? &pos->tx : &pos->rx, skb_len, now);
}

static struct dpi_socket_node *find_socket_node(const struct dpi_tuple *t)
{
	struct dpi_socket_node *pos;

	hash_for_each_possible(s_socket_map, pos, list_node, tuple_hash(t)) {
		if (!memcmp(&pos->data.tuple, t, sizeof(*t)))
			return pos;
	}
	return NULL;
}

static struct dpi_result_node *find_add_result(u32 uid, u64 dpi_id,
					       enum dpi_level_type_e level,
					       struct hlist_head *head,
					       struct dpi_result_node *parent,
					       u64 now)
{
	struct dpi_result_node *pos;

	hlist_for_each_entry(pos, head, node) {
		if (pos->dpi_id == dpi_id)
			return pos;
	}
	pos = kzalloc(sizeof(*pos), GFP_ATOMIC);
	if (!pos)
		return NULL;
	init_hash_stats(&pos->stats);
	pos->uid = uid;
	pos->level = level;
	pos->dpi_id = dpi_id;
	pos->update_time = now;
	pos->parent = parent;
	INIT_HLIST_HEAD(&pos->child_list);
	INIT_HLIST_NODE(&pos->node);
	hlist_add_head(&pos->node, head);
	if (parent)
		parent->child_count++;
	s_result_count[level]++;
	return pos;
}

static void clear_result_node(struct dpi_result_node *rn);

static int add_socket_to_tree(struct dpi_socket_node *sn, u64 now)
{
	u64 res = sn->data.dpi_result;
	struct dpi_result_node *app, *func, *stream, *uid_node;

	if (res & DPI_ID_UID_MASK) {
		uid_node = find_add_result(sn->data.uid, res & DPI_ID_UID_MASK,
					   DPI_LEVEL_UID, &s_uid_result_head,
					   NULL, now);
		if (!uid_node)
			return -ENOMEM;
		hlist_add_head(&sn->tree_node, &uid_node->child_list);
		sn->result = uid_node;
		uid_node->child_count++;
		return 0;
	}

	app = find_add_result(sn->data.uid, res & DPI_ID_APP_MASK,
			      DPI_LEVEL_APP, &s_app_result_head, NULL, now);
	if (!app)
		return -ENOMEM;
	func = find_add_result(sn->data.uid, res & DPI_ID_FUNC_MASK,
			       DPI_LEVEL_FUNC, &app->child_list, app, now);
	if (!func) {
		clear_result_node(app);
		return -ENOMEM;
	}
	stream = find_add_result(sn->data.uid, res, DPI_LEVEL_STREAM,
				 &func->child_list, func, now);
	if (!stream) {
		clear_result_node(func);
		return -ENOMEM;
	}
	hlist_add_head(&sn->tree_node, &stream->child_list);
	sn->result = stream;
	stream->child_count++;
	return 0;
}

static void notify_dpi_event_locked(u64 dpi_id, int start_stop)
{
	struct dpi_notify_node *pos;

	hlist_for_each_entry(pos, &s_notify_head, node) {
		if (pos->dpi_id == dpi_id)
			pos->fn(dpi_id, start_stop);
	}
}

static void clear_result_node(struct dpi_result_node *rn)
{
	if (!rn || !hlist_empty(&rn->child_list))
		return;
	hlist_del_init(&rn->node);
	destroy_hash_stats(&rn->stats);
	if (rn->parent) {
		rn->parent->child_count--;
		clear_result_node(rn->parent);
	}
	notify_dpi_event_locked(rn->dpi_id, 0);
	if (rn->level < DPI_LEVEL_MAX && s_result_count[rn->level])
		s_result_count[rn->level]--;
	kfree(rn);
}

static int parse_skb_tuple(struct sk_buff *skb, int dir, int nh_off,
			   struct dpi_tuple *tuple)
{
	struct iphdr iph_buf;
	struct ipv6hdr ip6h_buf;
	struct udphdr udph_buf;
	struct tcphdr tcph_buf;
	int l4_off;

	memset(tuple, 0, sizeof(*tuple));
	if (nh_off < 0)
		return -EINVAL;

	if (skb->protocol == htons(ETH_P_IP)) {
		const struct iphdr *iph = skb_header_pointer(skb, nh_off,
							     sizeof(iph_buf),
							     &iph_buf);

		if (!iph || iph->ihl < 5 || (iph->frag_off & htons(IP_OFFSET)))
			return -EINVAL;
		if (iph->protocol != IPPROTO_UDP &&
		    iph->protocol != IPPROTO_TCP)
			return -EINVAL;
		tuple->protocol = iph->protocol;
		if (dir) {
			tuple->local_ip = ntohl(iph->saddr);
			tuple->peer_ip = ntohl(iph->daddr);
		} else {
			tuple->local_ip = ntohl(iph->daddr);
			tuple->peer_ip = ntohl(iph->saddr);
		}
		l4_off = nh_off + iph->ihl * 4;
	} else if (skb->protocol == htons(ETH_P_IPV6)) {
		const struct ipv6hdr *ip6h = skb_header_pointer(skb, nh_off,
								sizeof(ip6h_buf),
								&ip6h_buf);
		__be16 frag_off = 0;
		u8 nexthdr;

		if (!ip6h)
			return -EINVAL;
		nexthdr = ip6h->nexthdr;
		l4_off = ipv6_skip_exthdr(skb, nh_off + sizeof(*ip6h),
					  &nexthdr, &frag_off);
		if (l4_off < 0 || (frag_off & htons(0xFFF8)))
			return -EINVAL;
		if (nexthdr != IPPROTO_UDP && nexthdr != IPPROTO_TCP)
			return -EINVAL;
		tuple->protocol = nexthdr;
		tuple->is_ipv6 = 1;
		if (dir) {
			memcpy(tuple->local_ipv6, &ip6h->saddr, 16);
			memcpy(tuple->peer_ipv6, &ip6h->daddr, 16);
		} else {
			memcpy(tuple->peer_ipv6, &ip6h->saddr, 16);
			memcpy(tuple->local_ipv6, &ip6h->daddr, 16);
		}
	} else {
		return -EINVAL;
	}

	if (tuple->protocol == IPPROTO_UDP) {
		const struct udphdr *uh = skb_header_pointer(skb, l4_off,
							     sizeof(udph_buf),
							     &udph_buf);

		if (!uh)
			return -EINVAL;
		tuple->local_port = ntohs(dir ? uh->source : uh->dest);
		tuple->peer_port = ntohs(dir ? uh->dest : uh->source);
	} else {
		const struct tcphdr *th = skb_header_pointer(skb, l4_off,
							     sizeof(tcph_buf),
							     &tcph_buf);

		if (!th)
			return -EINVAL;
		tuple->local_port = ntohs(dir ? th->source : th->dest);
		tuple->peer_port = ntohs(dir ? th->dest : th->source);
	}
	return 0;
}

static bool get_skb_uid_safe(struct sk_buff *skb, u32 *out_uid)
{
	struct sock *sk = skb_to_full_sk(skb);
	kuid_t kuid;

	if (!sk || !sk_fullsock(sk))
		return false;
	kuid = READ_ONCE(sk->sk_uid);
	if (!uid_valid(kuid))
		return false;
	*out_uid = __kuid_val(kuid);
	return true;
}

u64 oplus_dpi_get_skb_id(struct sk_buff *skb, int dir, int in_dev)
{
	struct dpi_tuple tuple;
	struct dpi_socket_node *sn;
	struct sock *sk;
	u32 uid = 0;
	u64 result = 0;
	int nh_off;

	if (!skb)
		return 0;
	if (get_skb_uid_safe(skb, &uid) && find_match_fn(uid)) {
#ifdef CONFIG_ANDROID_VENDOR_OEM_DATA
		sk = skb_to_full_sk(skb);
		if (sk && sk_fullsock(sk))
			return READ_ONCE(sk->android_oem_data1);
#endif
	}

	if (!READ_ONCE(s_socket_count))
		return 0;

	(void)in_dev;
	nh_off = skb_network_offset(skb);
	if (parse_skb_tuple(skb, dir, nh_off, &tuple))
		return 0;

	spin_lock_bh(&s_dpi_lock);
	sn = find_socket_node(&tuple);
	if (sn && sn->data.state == DPI_MATCH_STATE_COMPLETE)
		result = sn->data.dpi_result;
	spin_unlock_bh(&s_dpi_lock);
	return result;
}

static void update_socket_stats(struct sk_buff *skb, int dir,
				struct dpi_socket_node *sn, u64 now)
{
	struct dpi_result_node *rn;
	int if_idx;

	if (!skb->dev)
		return;
	if_idx = skb->dev->ifindex;
	sn->data.update_time = now;
	update_speed_dir(dir ? &sn->stats.tx : &sn->stats.rx, skb->len, now);
	for (rn = sn->result; rn; rn = rn->parent) {
		rn->update_time = now;
		update_hash_stats(skb->len, dir, if_idx, &rn->stats, now);
	}
}

static void dpi_handle_match(struct sk_buff *skb, int dir)
{
	struct dpi_tuple tuple;
	struct dpi_socket_node *sn;
	struct sock *sk;
	dpi_match_fn match_fn;
	u32 uid = 0;
	u64 now;

	if (!skb || !skb->dev)
		return;
	if (!READ_ONCE(s_match_app_count) && !READ_ONCE(s_match_all_uid))
		return;
	if (!get_skb_uid_safe(skb, &uid))
		return;
	match_fn = find_match_fn(uid);
	if (!match_fn && !READ_ONCE(s_match_all_uid))
		return;
	if (parse_skb_tuple(skb, dir, skb_network_offset(skb), &tuple))
		return;

	sk = skb_to_full_sk(skb);
	if (!sk || !sk_fullsock(sk))
		return;

	spin_lock_bh(&s_dpi_lock);
	now = ktime_get_raw_ns();
	sn = find_socket_node(&tuple);
	if (sn) {
		if (sn->data.state == DPI_MATCH_STATE_COMPLETE) {
			update_socket_stats(skb, dir, sn, now);
			spin_unlock_bh(&s_dpi_lock);
			return;
		}
	} else {
		if (s_socket_count >= DPI_MAX_SOCKETS) {
			spin_unlock_bh(&s_dpi_lock);
			return;
		}
		sn = kzalloc(sizeof(*sn), GFP_ATOMIC);
		if (!sn) {
			spin_unlock_bh(&s_dpi_lock);
			return;
		}
		INIT_HLIST_NODE(&sn->tree_node);
		INIT_HLIST_NODE(&sn->list_node);
		sn->data.tuple = tuple;
		sn->data.if_idx = skb->dev->ifindex;
		sn->data.uid = uid;
		sn->data.update_time = now;
		sn->data.state = DPI_MATCH_STATE_MATCHING;
		hash_add(s_socket_map, &sn->list_node, tuple_hash(&tuple));
		s_socket_count++;
		if (s_socket_count == 1 && !READ_ONCE(s_dpi_unloading)) {
			u32 delay_ms = max_t(u32, READ_ONCE(s_dpi_timeout_ms),
					     1000U);

			mod_timer(&s_timeout_timer,
				  jiffies + msecs_to_jiffies(delay_ms));
		}
#ifdef CONFIG_ANDROID_VENDOR_OEM_DATA
		{
			u64 existing = READ_ONCE(sk->android_oem_data1);

			if (existing) {
				sn->data.state = DPI_MATCH_STATE_COMPLETE;
				sn->data.dpi_result = existing;
				if (!add_socket_to_tree(sn, now)) {
					update_socket_stats(skb, dir, sn, now);
					notify_dpi_event_locked(existing, 1);
				} else {
					hash_del(&sn->list_node);
					s_socket_count--;
					kfree(sn);
				}
				spin_unlock_bh(&s_dpi_lock);
				return;
			}
		}
#endif
	}

	if (match_fn) {
		match_fn(skb, dir, &sn->data);
	} else {
		sn->data.dpi_result = DPI_ID_UID_MASK &
				      ((u64)uid << DPI_ID_UID_BIT_OFFSET);
		sn->data.state = DPI_MATCH_STATE_COMPLETE;
	}
	if (sn->data.state == DPI_MATCH_STATE_COMPLETE) {
		if (!add_socket_to_tree(sn, now)) {
			update_socket_stats(skb, dir, sn, now);
			notify_dpi_event_locked(sn->data.dpi_result, 1);
#ifdef CONFIG_ANDROID_VENDOR_OEM_DATA
			WRITE_ONCE(sk->android_oem_data1, sn->data.dpi_result);
#endif
		} else {
			hash_del(&sn->list_node);
			s_socket_count--;
			kfree(sn);
		}
	}
	spin_unlock_bh(&s_dpi_lock);
}

static void dpi_clear_expired(bool clear_all)
{
	struct dpi_socket_node *pos;
	struct hlist_node *next;
	u64 now;
	u64 timeout_ns = (u64)READ_ONCE(s_dpi_timeout_ms) * NS_PER_MS;
	int bkt;

	spin_lock_bh(&s_dpi_lock);
	now = ktime_get_raw_ns();
	hash_for_each_safe(s_socket_map, bkt, next, pos, list_node) {
		if (clear_all ||
		    dpi_ts_expired(now, pos->data.update_time, timeout_ns)) {
			s_socket_count--;
			hash_del(&pos->list_node);
			hlist_del_init(&pos->tree_node);
			if (pos->result) {
				pos->result->child_count--;
				clear_result_node(pos->result);
			}
			kfree(pos);
		}
	}
	spin_unlock_bh(&s_dpi_lock);
}

static void dpi_timeout_cb(struct timer_list *t)
{
	u32 delay_ms = max_t(u32, READ_ONCE(s_dpi_timeout_ms), 1000U);

	if (READ_ONCE(s_dpi_unloading))
		return;
	dpi_clear_expired(false);
	if (!READ_ONCE(s_dpi_unloading) && READ_ONCE(s_socket_count))
		mod_timer(&s_timeout_timer,
			  jiffies + msecs_to_jiffies(delay_ms));
}

static unsigned int dpi_output_hook(void *priv, struct sk_buff *skb,
				    const struct nf_hook_state *state)
{
	dpi_handle_match(skb, 1);
	return NF_ACCEPT;
}

static unsigned int dpi_input_hook(void *priv, struct sk_buff *skb,
				   const struct nf_hook_state *state)
{
	dpi_handle_match(skb, 0);
	return NF_ACCEPT;
}

static struct nf_hook_ops dpi_nf_ops[] __read_mostly = {
	{
		.hook = dpi_output_hook,
		.pf = NFPROTO_IPV4,
		.hooknum = NF_INET_POST_ROUTING,
		.priority = NF_IP_PRI_FILTER - 1,
	},
	{
		.hook = dpi_input_hook,
		.pf = NFPROTO_IPV4,
		.hooknum = NF_INET_LOCAL_IN,
		.priority = NF_IP_PRI_FILTER - 1,
	},
	{
		.hook = dpi_output_hook,
		.pf = NFPROTO_IPV6,
		.hooknum = NF_INET_POST_ROUTING,
		.priority = NF_IP_PRI_FILTER - 1,
	},
	{
		.hook = dpi_input_hook,
		.pf = NFPROTO_IPV6,
		.hooknum = NF_INET_LOCAL_IN,
		.priority = NF_IP_PRI_FILTER - 1,
	},
};

static int dpi_uid_tmgp_sgame_sysctl(struct ctl_table *table, int write,
				     void *buffer, size_t *lenp, loff_t *ppos)
{
	u32 uid = READ_ONCE(oplus_tmgp_sgame_uid);
	struct ctl_table tmp = *table;
	int ret;

	tmp.data = &uid;
	ret = proc_douintvec(&tmp, write, buffer, lenp, ppos);
	if (!ret && write)
		ret = oplus_dpi_set_tmgp_sgame_uid(uid);
	return ret;
}

static struct ctl_table dpi_sysctl_table[] = {
	{
		.procname = "debug",
		.data = &s_debug,
		.maxlen = sizeof(s_debug),
		.mode = 0644,
		.proc_handler = proc_dointvec,
	},
	{
		.procname = "speed_intvl",
		.data = &s_speed_intvl_ms,
		.maxlen = sizeof(s_speed_intvl_ms),
		.mode = 0644,
		.proc_handler = proc_douintvec,
	},
	{
		.procname = "speed_expire",
		.data = &s_speed_expire_ms,
		.maxlen = sizeof(s_speed_expire_ms),
		.mode = 0644,
		.proc_handler = proc_douintvec,
	},
	{
		.procname = "dpi_timeout",
		.data = &s_dpi_timeout_ms,
		.maxlen = sizeof(s_dpi_timeout_ms),
		.mode = 0644,
		.proc_handler = proc_douintvec,
	},
	{
		.procname = "uid_tmgp_sgame",
		.data = &oplus_tmgp_sgame_uid,
		.maxlen = sizeof(oplus_tmgp_sgame_uid),
		.mode = 0644,
		.proc_handler = dpi_uid_tmgp_sgame_sysctl,
	},
	{
		.procname = "s_notify_count",
		.data = &s_notify_count,
		.maxlen = sizeof(s_notify_count),
		.mode = 0444,
		.proc_handler = proc_douintvec,
	},
	{
		.procname = "s_match_app_count",
		.data = &s_match_app_count,
		.maxlen = sizeof(s_match_app_count),
		.mode = 0444,
		.proc_handler = proc_douintvec,
	},
	{
		.procname = "dpi_app_result_count",
		.data = &s_result_count[DPI_LEVEL_APP],
		.maxlen = sizeof(s_result_count[DPI_LEVEL_APP]),
		.mode = 0444,
		.proc_handler = proc_douintvec,
	},
	{
		.procname = "dpi_func_result_count",
		.data = &s_result_count[DPI_LEVEL_FUNC],
		.maxlen = sizeof(s_result_count[DPI_LEVEL_FUNC]),
		.mode = 0444,
		.proc_handler = proc_douintvec,
	},
	{
		.procname = "dpi_stream_result_count",
		.data = &s_result_count[DPI_LEVEL_STREAM],
		.maxlen = sizeof(s_result_count[DPI_LEVEL_STREAM]),
		.mode = 0444,
		.proc_handler = proc_douintvec,
	},
	{
		.procname = "s_match_socket_count",
		.data = &s_socket_count,
		.maxlen = sizeof(s_socket_count),
		.mode = 0444,
		.proc_handler = proc_douintvec,
	},
	{
		.procname = "s_match_all_uid",
		.data = &s_match_all_uid,
		.maxlen = sizeof(s_match_all_uid),
		.mode = 0644,
		.proc_handler = proc_dointvec,
	},
	{}
};

static void dpi_free_cb(void *data)
{
	kfree(data);
}

static bool u32_in_arr(const u32 *arr, u32 n, u32 val)
{
	u32 i;

	for (i = 0; i < n; i++) {
		if (arr[i] == val)
			return true;
	}
	return false;
}

static bool stats_valid(u64 now, u64 expire_ns, const struct dpi_if_stats *st,
			u64 min_speed)
{
	if (dpi_ts_expired(now, st->rx.speed_uptime, expire_ns) &&
	    dpi_ts_expired(now, st->tx.speed_uptime, expire_ns))
		return false;
	if (min_speed && st->rx.speed < min_speed && st->tx.speed < min_speed)
		return false;
	return (st->rx.speed >= 1000 || st->tx.speed >= 1000);
}

static void fill_speed_item(struct dpi_speed_item *it,
			    const struct dpi_result_node *rn,
			    const struct dpi_if_stats *st,
			    u64 now, u64 expire_ns)
{
	it->type = (u32)rn->level;
	it->uid = rn->uid;
	it->ifidx = (u32)st->if_idx;
	it->dpi_id = rn->dpi_id;
	it->rx_speed = !dpi_ts_expired(now, st->rx.speed_uptime, expire_ns) ?
		       div64_u64(st->rx.speed, 1000) : 0;
	it->tx_speed = !dpi_ts_expired(now, st->tx.speed_uptime, expire_ns) ?
		       div64_u64(st->tx.speed, 1000) : 0;
}

static void collect_result_items(const struct dpi_result_node *rn,
				 const struct dpi_req_get_speed *q,
				 u64 now, u64 expire_ns,
				 struct dpi_speed_item *items, u32 *count)
{
	const struct dpi_if_stats *st;
	u32 i;

	if (*count >= DPI_MAX_RSP_ITEMS)
		return;
	if (!q->n_ifidx) {
		if (stats_valid(now, expire_ns, &rn->stats.total,
				q->speed_size))
			fill_speed_item(&items[(*count)++], rn,
					&rn->stats.total, now, expire_ns);
		return;
	}
	for (i = 0; i < q->n_ifidx && *count < DPI_MAX_RSP_ITEMS; i++) {
		hash_for_each_possible(rn->stats.map, st, node, q->ifidx[i]) {
			if (st->if_idx == (int)q->ifidx[i] &&
			    stats_valid(now, expire_ns, st, q->speed_size)) {
				fill_speed_item(&items[(*count)++], rn, st,
						now, expire_ns);
				break;
			}
		}
	}
}

static int req_set_dpi_uid(u32 event_id, const struct dpi_request_msg *req,
			   u8 **rsp_data, u32 *rsp_len)
{
	if (req->data_case != 11)
		return COMM_NETLINK_ERR_PARAM;
	oplus_dpi_set_tmgp_sgame_uid(req->set_uid.tmgp_sgame_uid);
	oplus_dpi_set_heytap_market_uid(req->set_uid.heytap_market_uid);
	oplus_dpi_set_system_uid(req->set_uid.logkit_uid);
	return comm_nl_pack_simple_rsp(&req->header, COMM_NETLINK_SUCC,
				       rsp_data, rsp_len);
}

static int req_set_match_all(u32 event_id, const struct dpi_request_msg *req,
			     u8 **rsp_data, u32 *rsp_len)
{
	if (req->data_case != 15)
		return COMM_NETLINK_ERR_PARAM;
	WRITE_ONCE(s_match_all_uid, req->match_all.enable ? 1 : 0);
	return comm_nl_pack_simple_rsp(&req->header, COMM_NETLINK_SUCC,
				       rsp_data, rsp_len);
}

static int req_get_speed_common(const struct dpi_request_msg *req, bool all_uid,
				u8 **rsp_data, u32 *rsp_len)
{
	struct dpi_speed_item *items;
	struct dpi_result_node *app, *func, *stream, *uidn;
	u64 now;
	u64 expire_ns = (u64)READ_ONCE(s_speed_expire_ms) * NS_PER_MS;
	u32 count = 0;
	int ret;

	items = kcalloc(DPI_MAX_RSP_ITEMS, sizeof(*items), GFP_ATOMIC);
	if (!items)
		return COMM_NETLINK_ERR_MEMORY;

	spin_lock_bh(&s_dpi_lock);
	now = ktime_get_raw_ns();
	if (all_uid) {
		hlist_for_each_entry(uidn, &s_uid_result_head, node)
			collect_result_items(uidn, &req->get_speed, now,
					     expire_ns, items, &count);
		hlist_for_each_entry(app, &s_app_result_head, node)
			collect_result_items(app, &req->get_speed, now,
					     expire_ns, items, &count);
	} else {
		hlist_for_each_entry(app, &s_app_result_head, node) {
			if (req->get_speed.n_uid &&
			    !u32_in_arr(req->get_speed.uid,
					req->get_speed.n_uid, app->uid))
				continue;
			hlist_for_each_entry(func, &app->child_list, node)
				hlist_for_each_entry(stream, &func->child_list,
						     node)
					collect_result_items(stream,
							     &req->get_speed,
							     now, expire_ns,
							     items, &count);
		}
	}
	spin_unlock_bh(&s_dpi_lock);

	ret = comm_nl_pack_speed_rsp(&req->header, items, count,
				     rsp_data, rsp_len);
	kfree(items);
	return ret;
}

static int req_get_stream_speed(u32 event_id, const struct dpi_request_msg *req,
				u8 **rsp_data, u32 *rsp_len)
{
	if (req->data_case != 12)
		return COMM_NETLINK_ERR_PARAM;
	return req_get_speed_common(req, false, rsp_data, rsp_len);
}

static int req_get_all_uid_speed(u32 event_id,
				 const struct dpi_request_msg *req,
				 u8 **rsp_data, u32 *rsp_len)
{
	if (req->data_case != 14)
		return COMM_NETLINK_ERR_PARAM;
	return req_get_speed_common(req, true, rsp_data, rsp_len);
}

int oplus_dpi_module_init(void)
{
	int ret;

	WRITE_ONCE(s_dpi_unloading, false);
	timer_setup(&s_timeout_timer, dpi_timeout_cb, TIMER_DEFERRABLE);
	s_dpi_sysctl_hdr = register_net_sysctl(&init_net, "net/oplus_dpi",
					       dpi_sysctl_table);
	if (!s_dpi_sysctl_hdr) {
		timer_delete_sync(&s_timeout_timer);
		return -ENOMEM;
	}

	ret = nf_register_net_hooks(&init_net, dpi_nf_ops,
				    ARRAY_SIZE(dpi_nf_ops));
	if (ret)
		goto err_sysctl;

	ret = comm_nl_register_request(COMM_NETLINK_EVENT_SET_DPI_UID,
				       req_set_dpi_uid, dpi_free_cb);
	if (ret)
		goto err_nf;
	ret = comm_nl_register_request(COMM_NETLINK_EVENT_GET_DPI_STREAM_SPEED,
				       req_get_stream_speed, dpi_free_cb);
	if (ret)
		goto err_r1;
	ret = comm_nl_register_request(COMM_NETLINK_EVENT_GET_ALL_UID_DPI_SPEED,
				       req_get_all_uid_speed, dpi_free_cb);
	if (ret)
		goto err_r2;
	ret = comm_nl_register_request(COMM_NETLINK_EVENT_SET_DPI_MATCH_ALL_UID,
				       req_set_match_all, dpi_free_cb);
	if (ret)
		goto err_r3;

	return 0;

err_r3:
	comm_nl_unregister_request(COMM_NETLINK_EVENT_GET_ALL_UID_DPI_SPEED);
err_r2:
	comm_nl_unregister_request(COMM_NETLINK_EVENT_GET_DPI_STREAM_SPEED);
err_r1:
	comm_nl_unregister_request(COMM_NETLINK_EVENT_SET_DPI_UID);
err_nf:
	nf_unregister_net_hooks(&init_net, dpi_nf_ops, ARRAY_SIZE(dpi_nf_ops));
	synchronize_net();
err_sysctl:
	unregister_net_sysctl_table(s_dpi_sysctl_hdr);
	s_dpi_sysctl_hdr = NULL;
	timer_delete_sync(&s_timeout_timer);
	return ret;
}

void oplus_dpi_module_fini(void)
{
	struct dpi_notify_node *npos;
	struct dpi_app_cfg *apos;
	struct hlist_node *next;

	WRITE_ONCE(s_dpi_unloading, true);
	comm_nl_unregister_request(COMM_NETLINK_EVENT_SET_DPI_MATCH_ALL_UID);
	comm_nl_unregister_request(COMM_NETLINK_EVENT_GET_ALL_UID_DPI_SPEED);
	comm_nl_unregister_request(COMM_NETLINK_EVENT_GET_DPI_STREAM_SPEED);
	comm_nl_unregister_request(COMM_NETLINK_EVENT_SET_DPI_UID);
	nf_unregister_net_hooks(&init_net, dpi_nf_ops, ARRAY_SIZE(dpi_nf_ops));
	synchronize_net();
	timer_delete_sync(&s_timeout_timer);
	if (s_dpi_sysctl_hdr) {
		unregister_net_sysctl_table(s_dpi_sysctl_hdr);
		s_dpi_sysctl_hdr = NULL;
	}
	dpi_clear_expired(true);

	spin_lock_bh(&s_dpi_lock);
	hlist_for_each_entry_safe(npos, next, &s_notify_head, node) {
		hlist_del_init(&npos->node);
		kfree(npos);
	}
	s_notify_count = 0;
	spin_unlock_bh(&s_dpi_lock);

	spin_lock_bh(&s_match_lock);
	hlist_for_each_entry_safe(apos, next, &s_match_app_head, node) {
		hlist_del_rcu(&apos->node);
		kfree_rcu(apos, rcu);
	}
	WRITE_ONCE(s_match_app_count, 0);
	spin_unlock_bh(&s_match_lock);
	rcu_barrier();
}
