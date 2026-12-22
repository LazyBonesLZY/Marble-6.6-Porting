// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPlus TCP establish-event reporter (netlink_esreport) for Marble 6.6.
 *
 * Every TCP socket entering TCP_ESTABLISHED (observed through the
 * android_vh_tcp_state_change vendor hook in tcp_set_state()) is queued
 * in a bounded ring and delivered to the registered userspace listener
 * over the "oplus_es_report" generic netlink family.
 */

#include <linux/capability.h>
#include <linux/cred.h>
#include <linux/in6.h>
#include <linux/uidgid.h>
#include <linux/kernel.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/sched.h>
#include <linux/spinlock.h>
#include <linux/tracepoint.h>
#include <linux/workqueue.h>
#include <net/genetlink.h>
#include <net/inet_sock.h>
#include <net/ipv6.h>
#include <net/sock.h>
#include <net/tcp_states.h>
#include <trace/hooks/net.h>

#define ES_FAMILY_NAME		"oplus_es_report"
#define ES_FAMILY_VERSION	1
#define ES_RING_SIZE		128
#define ES_MAX_UID_FILTER	64
#define ES_BATCH_MAX		16

enum {
	ES_CMD_UNSPEC,
	ES_CMD_DOWN,
	ES_CMD_UP,
	__ES_CMD_MAX,
};
#define ES_CMD_MAX (__ES_CMD_MAX - 1)

enum {
	ES_ATTR_UNSPEC,
	ES_ATTR_SET_PID,	/* u32, ignored: sender portid is used */
	ES_ATTR_ENABLE,		/* u32 0/1 */
	ES_ATTR_UID_FILTER,	/* binary: u32 uid[] (empty = all uids) */
	ES_ATTR_EVENT,		/* binary: struct es_event (uplink only) */
	ES_ATTR_DROPPED,	/* u32: events dropped since last report */
	__ES_ATTR_MAX,
};
#define ES_ATTR_MAX (__ES_ATTR_MAX - 1)

struct es_event {
	__u32 uid;
	__u32 tgid;
	__u16 family;
	__u16 sport;
	__u16 dport;
	__u16 reserved;
	__u8 saddr[16];
	__u8 daddr[16];
	__u64 ts_ns;
} __packed;

static DEFINE_SPINLOCK(es_lock);
static struct es_event es_ring[ES_RING_SIZE];
static unsigned int es_head;
static unsigned int es_count;
static u32 es_dropped;

static u32 es_uid_filter[ES_MAX_UID_FILTER];
static unsigned int es_uid_filter_cnt;

static u32 es_portid;
static bool es_enabled;
static bool es_unloading;

static struct genl_family es_genl_family;
static void es_work_fn(struct work_struct *work);
static DECLARE_WORK(es_work, es_work_fn);

static bool es_uid_allowed_locked(u32 uid)
{
	unsigned int i;

	if (!es_uid_filter_cnt)
		return true;
	for (i = 0; i < es_uid_filter_cnt; i++) {
		if (es_uid_filter[i] == uid)
			return true;
	}
	return false;
}

static void es_fill_event(struct es_event *ev, struct sock *sk, u32 uid)
{
	const struct inet_sock *inet = inet_sk(sk);

	memset(ev, 0, sizeof(*ev));
	ev->uid = uid;
	ev->tgid = in_task() ? (u32)current->tgid : 0;
	ev->family = sk->sk_family;
	ev->sport = ntohs(inet->inet_sport);
	ev->dport = ntohs(inet->inet_dport);
	ev->ts_ns = ktime_get_boottime_ns();
	if (sk->sk_family == AF_INET) {
		memcpy(ev->saddr, &inet->inet_saddr, sizeof(inet->inet_saddr));
		memcpy(ev->daddr, &inet->inet_daddr, sizeof(inet->inet_daddr));
#if IS_ENABLED(CONFIG_IPV6)
	} else if (sk->sk_family == AF_INET6) {
		memcpy(ev->saddr, &sk->sk_v6_rcv_saddr, sizeof(struct in6_addr));
		memcpy(ev->daddr, &sk->sk_v6_daddr, sizeof(struct in6_addr));
#endif
	}
}

static void es_tcp_state_change(void *data, struct sock *sk,
				enum tcp_state_change_reason reason, int state)
{
	struct es_event ev;
	unsigned long flags;
	bool kick = false;
	u32 uid;

	if (reason != TCP_STATE_CHANGE_REASON_NORMAL ||
	    state != TCP_ESTABLISHED || !sk)
		return;
	if (!READ_ONCE(es_enabled) || READ_ONCE(es_unloading))
		return;
	if (!sk_fullsock(sk) || sk->sk_state == TCP_ESTABLISHED)
		return;
	if (sk->sk_family != AF_INET && sk->sk_family != AF_INET6)
		return;

	uid = from_kuid_munged(&init_user_ns, sock_net_uid(sock_net(sk), sk));
	es_fill_event(&ev, sk, uid);

	spin_lock_irqsave(&es_lock, flags);
	if (!es_uid_allowed_locked(uid)) {
		spin_unlock_irqrestore(&es_lock, flags);
		return;
	}
	if (es_count >= ES_RING_SIZE) {
		es_dropped++;
	} else {
		es_ring[(es_head + es_count) % ES_RING_SIZE] = ev;
		es_count++;
		kick = true;
	}
	spin_unlock_irqrestore(&es_lock, flags);

	if (kick)
		schedule_work(&es_work);
}

static int es_send_batch(u32 portid, const struct es_event *evs,
			 unsigned int n, u32 dropped)
{
	struct sk_buff *skb;
	size_t size;
	unsigned int i;
	void *hdr;

	size = nla_total_size(sizeof(u32)) +
	       n * nla_total_size(sizeof(struct es_event));
	skb = genlmsg_new(size, GFP_KERNEL);
	if (!skb)
		return -ENOMEM;
	hdr = genlmsg_put(skb, portid, 0, &es_genl_family, 0, ES_CMD_UP);
	if (!hdr)
		goto nla_fail;
	if (dropped && nla_put_u32(skb, ES_ATTR_DROPPED, dropped))
		goto nla_fail;
	for (i = 0; i < n; i++) {
		if (nla_put(skb, ES_ATTR_EVENT, sizeof(evs[i]), &evs[i]))
			goto nla_fail;
	}
	genlmsg_end(skb, hdr);
	return genlmsg_unicast(&init_net, skb, portid);

nla_fail:
	nlmsg_free(skb);
	return -EMSGSIZE;
}

static void es_work_fn(struct work_struct *work)
{
	struct es_event *batch;
	unsigned long flags;
	unsigned int n, i;
	u32 portid, dropped;

	batch = kcalloc(ES_BATCH_MAX, sizeof(*batch), GFP_KERNEL);
	if (!batch)
		return;

	for (;;) {
		spin_lock_irqsave(&es_lock, flags);
		portid = es_portid;
		n = min_t(unsigned int, es_count, ES_BATCH_MAX);
		for (i = 0; i < n; i++)
			batch[i] = es_ring[(es_head + i) % ES_RING_SIZE];
		es_head = (es_head + n) % ES_RING_SIZE;
		es_count -= n;
		dropped = es_dropped;
		es_dropped = 0;
		spin_unlock_irqrestore(&es_lock, flags);

		if (!n && !dropped)
			break;
		if (!portid || READ_ONCE(es_unloading))
			continue;
		if (es_send_batch(portid, batch, n, dropped) == -ECONNREFUSED) {
			/* Listener went away: stop reporting until it re-registers. */
			spin_lock_irqsave(&es_lock, flags);
			if (es_portid == portid) {
				es_portid = 0;
				WRITE_ONCE(es_enabled, false);
			}
			spin_unlock_irqrestore(&es_lock, flags);
		}
	}
	kfree(batch);
}

static int es_set_uid_filter(const struct nlattr *nla)
{
	const u32 *uids = nla_data(nla);
	int len = nla_len(nla);
	unsigned int cnt, i;
	unsigned long flags;

	if (len < 0 || len % sizeof(u32))
		return -EINVAL;
	cnt = len / sizeof(u32);
	if (cnt > ES_MAX_UID_FILTER)
		return -E2BIG;

	spin_lock_irqsave(&es_lock, flags);
	for (i = 0; i < cnt; i++)
		es_uid_filter[i] = uids[i];
	es_uid_filter_cnt = cnt;
	spin_unlock_irqrestore(&es_lock, flags);
	return 0;
}

static int es_genl_doit(struct sk_buff *skb, struct genl_info *info)
{
	unsigned long flags;
	int ret = 0;

	if (!uid_eq(current_uid(), GLOBAL_ROOT_UID) &&
	    !uid_eq(current_uid(), KUIDT_INIT(1000)) &&
	    !uid_eq(current_uid(), KUIDT_INIT(1001)) &&
	    !capable(CAP_NET_ADMIN))
		return -EPERM;
	if (!info || !info->snd_portid)
		return -EINVAL;
	if (READ_ONCE(es_unloading))
		return -ENODEV;

	if (info->attrs[ES_ATTR_SET_PID]) {
		spin_lock_irqsave(&es_lock, flags);
		es_portid = info->snd_portid;
		spin_unlock_irqrestore(&es_lock, flags);
	}
	if (info->attrs[ES_ATTR_UID_FILTER]) {
		ret = es_set_uid_filter(info->attrs[ES_ATTR_UID_FILTER]);
		if (ret)
			return ret;
	}
	if (info->attrs[ES_ATTR_ENABLE]) {
		u32 en = nla_get_u32(info->attrs[ES_ATTR_ENABLE]);

		spin_lock_irqsave(&es_lock, flags);
		if (en && !es_portid)
			es_portid = info->snd_portid;
		if (!en) {
			es_count = 0;
			es_head = 0;
			es_dropped = 0;
		}
		WRITE_ONCE(es_enabled, !!en);
		spin_unlock_irqrestore(&es_lock, flags);
	}
	return 0;
}

static const struct nla_policy es_policy[ES_ATTR_MAX + 1] = {
	[ES_ATTR_SET_PID]	= { .type = NLA_U32 },
	[ES_ATTR_ENABLE]	= NLA_POLICY_MAX(NLA_U32, 1),
	[ES_ATTR_UID_FILTER]	= { .type = NLA_BINARY,
				    .len = ES_MAX_UID_FILTER * sizeof(u32) },
	[ES_ATTR_EVENT]		= { .type = NLA_REJECT },
	[ES_ATTR_DROPPED]	= { .type = NLA_REJECT },
};

static const struct genl_ops es_genl_ops[] = {
	{
		.cmd = ES_CMD_DOWN,
		.flags = 0,
		.doit = es_genl_doit,
	},
};

static struct genl_family es_genl_family = {
	.name = ES_FAMILY_NAME,
	.version = ES_FAMILY_VERSION,
	.maxattr = ES_ATTR_MAX,
	.policy = es_policy,
	.module = THIS_MODULE,
	.ops = es_genl_ops,
	.n_ops = ARRAY_SIZE(es_genl_ops),
	.resv_start_op = ES_CMD_MAX + 1,
};

static int __init oplus_es_report_init(void)
{
	int ret;

	ret = genl_register_family(&es_genl_family);
	if (ret)
		return ret;

	ret = register_trace_android_vh_tcp_state_change(es_tcp_state_change,
							 NULL);
	if (ret) {
		genl_unregister_family(&es_genl_family);
		return ret;
	}
	return 0;
}

static void __exit oplus_es_report_exit(void)
{
	WRITE_ONCE(es_unloading, true);
	WRITE_ONCE(es_enabled, false);
	unregister_trace_android_vh_tcp_state_change(es_tcp_state_change, NULL);
	tracepoint_synchronize_unregister();
	cancel_work_sync(&es_work);
	genl_unregister_family(&es_genl_family);
	cancel_work_sync(&es_work);
}

module_init(oplus_es_report_init);
module_exit(oplus_es_report_exit);
MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("OPlus TCP establish event report (netlink_esreport)");
