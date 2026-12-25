// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2022-2028 Oplus. All rights reserved.
 * Marble Linux 6.6.165 port:
 * - Sets .resv_start_op = __OPLUS_GAME_FIRST_CMD_MAX (required in 6.6 genetlink)
 * - Bounds-checks netlink attributes before dereferencing payload
 * - Fixes donor inverted UID guard & matches either DPI OEM tag or active s_game_uid
 * - Properly unregisters netfilter hooks + synchronize_net() on module exit
 */
#include <linux/atomic.h>
#include <linux/bitops.h>
#include <linux/capability.h>
#include <linux/cred.h>
#include <linux/err.h>
#include <linux/file.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/marble_sa.h>
#include <linux/module.h>
#include <linux/netfilter.h>
#include <linux/netfilter_ipv4.h>
#include <linux/netlink.h>
#include <linux/preempt.h>
#include <linux/skbuff.h>
#include <linux/spinlock.h>
#include <linux/sysctl.h>
#include <linux/tracepoint.h>
#include <trace/events/net.h>
#include <linux/tcp.h>
#include <linux/types.h>
#include <linux/version.h>
#include <net/dsfield.h>
#include <net/dst.h>
#include <net/genetlink.h>
#include <net/inet_connection_sock.h>
#include <net/ip.h>
#include <net/ipv6.h>
#include <net/route.h>
#include <net/sock.h>
#include <net/tcp.h>
#include <net/tcp_states.h>
#include <uapi/linux/pkt_sched.h>

#define LOG_TAG "GAME_FIRST"
#define LOGK(fmt, args...)						\
	do {								\
		if (READ_ONCE(s_debug))					\
			pr_info("[%s]:" fmt "\n", LOG_TAG, ##args);	\
	} while (0)

#define OPLUS_TRUE	1
#define OPLUS_FALSE	0

#define DPI_ID_TMGP_SGAME_STREAM_GAME_DATA	0x10101
#define GAME_SKB_PRIORITY			TC_PRIO_INTERACTIVE
#define GAME_FAST_UDP_MAX_LEN			512U
#define GAME_WLAN_DSCP_EF			0xB8U /* DSCP 46 (EF) -> UP 6 -> HDD_LINUX_AC_VO */
#define GAME_THREAD_NAME			"Apoll"

static int s_debug;
static int s_game_uid;
static int s_battle_flag = OPLUS_FALSE;
static int s_game_alive = OPLUS_FALSE;
static struct ctl_table_header *oplus_game_first_ctl_header;
static u32 oplus_game_first_user_pid;
#define GAME_REPORT_COOLDOWN_JIFFIES	(HZ / 4)

static DEFINE_RAW_SPINLOCK(s_report_lock);
static atomic64_t s_last_rx_thread = ATOMIC64_INIT(0);
static atomic64_t s_last_tx_thread = ATOMIC64_INIT(0);
static unsigned long s_last_rx_jiffies;
static unsigned long s_last_tx_jiffies;

static void oplus_game_first_reset_reported_threads(void)
{
	unsigned long flags;

	raw_spin_lock_irqsave(&s_report_lock, flags);
	WRITE_ONCE(s_last_rx_jiffies, 0);
	WRITE_ONCE(s_last_tx_jiffies, 0);
	atomic64_set(&s_last_rx_thread, 0);
	atomic64_set(&s_last_tx_thread, 0);
	raw_spin_unlock_irqrestore(&s_report_lock, flags);
}

static bool oplus_game_first_claim_thread_report(atomic64_t *last_key,
						 unsigned long *last_jif,
						 pid_t tgid, pid_t pid,
						 unsigned long now_jif)
{
	s64 key = (s64)(((u64)(u32)tgid << 32) | (u32)pid);
	unsigned long flags;
	s64 old;

	if (unlikely(tgid <= 0 || pid <= 0))
		return false;
	if (likely(atomic64_read(last_key) == key))
		return false;

	raw_spin_lock_irqsave(&s_report_lock, flags);
	old = atomic64_read(last_key);
	if (old == key) {
		raw_spin_unlock_irqrestore(&s_report_lock, flags);
		return false;
	}
	if (old != 0 && *last_jif &&
	    time_before(now_jif, *last_jif + GAME_REPORT_COOLDOWN_JIFFIES)) {
		raw_spin_unlock_irqrestore(&s_report_lock, flags);
		return false;
	}
	WRITE_ONCE(*last_jif, now_jif ?: 1UL);
	atomic64_set(last_key, key);
	raw_spin_unlock_irqrestore(&s_report_lock, flags);
	return true;
}
static int s_tx_first = OPLUS_FALSE;
static int s_rx_first = OPLUS_FALSE;
static int s_test_tgid;
static int s_test_pid;
static int s_test_mode;

enum oplus_game_first_msg_type_et {
	OPLUS_GAME_FIRST_MSG_UNSPEC,
	OPLUS_GAME_FIRST_MSG_SET_GAME_UID,
	OPLUS_GAME_FIRST_MSG_BATTLE_STATE,
	OPLUS_GAME_FIRST_MSG_GAME_EXIT,
	OPLUS_GAME_FIRST_MSG_REPORT_THREAD_INFO,
	__OPLUS_GAME_FIRST_MSG_MAX,
};
#define OPLUS_GAME_FIRST_MSG_MAX (__OPLUS_GAME_FIRST_MSG_MAX - 1)

enum oplus_game_first_cmd_type_et {
	OPLUS_GAME_FIRST_CMD_UNSPEC,
	OPLUS_GAME_FIRST_CMD_DOWNLINK,
	__OPLUS_GAME_FIRST_CMD_MAX,
};
#define OPLUS_GAME_FIRST_CMD_MAX (__OPLUS_GAME_FIRST_CMD_MAX - 1)

#define OPLUS_GAME_FIRST_FAMILY_VERSION	1
#define OPLUS_GAME_FIRST_FAMILY_NAME	"game_first"

struct game_thread_info_st {
	u32 uid;
	u32 tgid;
	u32 pid;
};

static int oplus_game_first_netlink_rcv_msg(struct sk_buff *skb, struct genl_info *info);

static const struct genl_ops oplus_game_first_genl_ops[] = {
	{
		.cmd = OPLUS_GAME_FIRST_CMD_DOWNLINK,
		.flags = 0,
		.doit = oplus_game_first_netlink_rcv_msg,
	},
};

static struct genl_family oplus_game_first_genl_family = {
	.id = 0,
	.hdrsize = 0,
	.name = OPLUS_GAME_FIRST_FAMILY_NAME,
	.version = OPLUS_GAME_FIRST_FAMILY_VERSION,
	.maxattr = OPLUS_GAME_FIRST_MSG_MAX,
	.resv_start_op = __OPLUS_GAME_FIRST_CMD_MAX,
	.ops = oplus_game_first_genl_ops,
	.n_ops = ARRAY_SIZE(oplus_game_first_genl_ops),
	.module = THIS_MODULE,
};

static struct ctl_table oplus_game_first_sysctl_table[] = {
	{
		.procname = "s_debug",
		.data = &s_debug,
		.maxlen = sizeof(int),
		.mode = 0644,
		.proc_handler = proc_dointvec,
	},
	{
		.procname = "s_game_uid",
		.data = &s_game_uid,
		.maxlen = sizeof(int),
		.mode = 0644,
		.proc_handler = proc_dointvec,
	},
	{
		.procname = "s_test_tgid",
		.data = &s_test_tgid,
		.maxlen = sizeof(int),
		.mode = 0644,
		.proc_handler = proc_dointvec,
	},
	{
		.procname = "s_test_pid",
		.data = &s_test_pid,
		.maxlen = sizeof(int),
		.mode = 0644,
		.proc_handler = proc_dointvec,
	},
	{
		.procname = "s_test_mode",
		.data = &s_test_mode,
		.maxlen = sizeof(int),
		.mode = 0644,
		.proc_handler = proc_dointvec,
	},
	{
		.procname = "tx_first",
		.data = &s_tx_first,
		.maxlen = sizeof(int),
		.mode = 0644,
		.proc_handler = proc_dointvec,
	},
	{
		.procname = "rx_first",
		.data = &s_rx_first,
		.maxlen = sizeof(int),
		.mode = 0644,
		.proc_handler = proc_dointvec,
	},
	{}
};

static int oplus_game_first_send_netlink_msg(int msg_type, const void *payload, int payload_len)
{
	u32 portid = READ_ONCE(oplus_game_first_user_pid);
	struct sk_buff *skbuff;
	void *head;
	int ret;

	if (!portid)
		return -ENOTCONN;

	skbuff = genlmsg_new(nla_total_size(payload_len), GFP_ATOMIC);
	if (!skbuff)
		return -ENOMEM;

	head = genlmsg_put(skbuff, portid, 0, &oplus_game_first_genl_family, 0,
			   OPLUS_GAME_FIRST_CMD_DOWNLINK);
	if (!head || nla_put(skbuff, msg_type, payload_len, payload)) {
		nlmsg_free(skbuff);
		return -EMSGSIZE;
	}
	genlmsg_end(skbuff, head);

	ret = genlmsg_unicast(&init_net, skbuff, portid);
	if (ret < 0 && net_ratelimit())
		LOGK("send_netlink_msg failed ret=%d", ret);
	return ret;
}

static int oplus_game_first_netlink_rcv_msg(struct sk_buff *skb, struct genl_info *info)
{
	struct nlmsghdr *nlhdr = nlmsg_hdr(skb);
	struct genlmsghdr *genlhdr;
	struct nlattr *nla;
	int rem;

	if (!uid_eq(current_uid(), GLOBAL_ROOT_UID) &&
	    !uid_eq(current_uid(), KUIDT_INIT(1000)) &&
	    !(info && capable(CAP_NET_ADMIN)))
		return -EPERM;

	if (nlmsg_len(nlhdr) < GENL_HDRLEN + NLA_HDRLEN)
		return -EINVAL;

	genlhdr = nlmsg_data(nlhdr);
	nla = genlmsg_data(genlhdr);
	rem = nlmsg_len(nlhdr) - GENL_HDRLEN;
	if (!nla_ok(nla, rem))
		return -EINVAL;

	if (info->snd_portid)
		WRITE_ONCE(oplus_game_first_user_pid, info->snd_portid);

	LOGK("netlink_rcv_msg type=%u len=%u", nla_type(nla), nla_len(nla));
	switch (nla_type(nla)) {
	case OPLUS_GAME_FIRST_MSG_SET_GAME_UID: {
		int new_uid;

		if (nla_len(nla) < sizeof(u32))
			return -EINVAL;
		new_uid = (int)*(const u32 *)nla_data(nla);
		if (READ_ONCE(s_game_uid) != new_uid) {
			WRITE_ONCE(s_game_uid, new_uid);
			oplus_game_first_reset_reported_threads();
		}
		LOGK("set s_game_uid = %d", new_uid);
		return 0;
	}
	case OPLUS_GAME_FIRST_MSG_BATTLE_STATE: {
		const u32 *data;

		if (nla_len(nla) < 3 * sizeof(u32))
			return -EINVAL;
		data = nla_data(nla);
		WRITE_ONCE(s_battle_flag, (int)data[0]);
		WRITE_ONCE(s_tx_first, (int)data[1]);
		WRITE_ONCE(s_rx_first, (int)data[2]);
		if (data[0]) {
			WRITE_ONCE(s_game_alive, OPLUS_TRUE);
			oplus_game_first_reset_reported_threads();
		}
		return 0;
	}
	case OPLUS_GAME_FIRST_MSG_GAME_EXIT:
		WRITE_ONCE(s_battle_flag, OPLUS_FALSE);
		WRITE_ONCE(s_game_alive, OPLUS_FALSE);
		WRITE_ONCE(s_tx_first, OPLUS_FALSE);
		WRITE_ONCE(s_rx_first, OPLUS_FALSE);
		oplus_game_first_reset_reported_threads();
		return 0;
	default:
		return -EINVAL;
	}
}

static bool oplus_game_first_match_sock(struct sock *sk)
{
	int game_uid = READ_ONCE(s_game_uid);

	if (!sk_fullsock(sk))
		return false;
#ifdef CONFIG_ANDROID_VENDOR_OEM_DATA
	if (READ_ONCE(sk->android_oem_data1) == DPI_ID_TMGP_SGAME_STREAM_GAME_DATA)
		return true;
#endif
	if (game_uid > 0 && __kuid_val(READ_ONCE(sk->sk_uid)) == (u32)game_uid)
		return true;
	return false;
}

static void oplus_game_first_report_rx_task(struct sock *sk)
{
	struct game_thread_info_st info_msg;

	if (unlikely(READ_ONCE(s_test_mode))) {
		int uid = READ_ONCE(s_game_uid);
		int tgid = READ_ONCE(s_test_tgid);
		int pid = READ_ONCE(s_test_pid);

		if (uid && tgid && pid) {
			info_msg.uid = (u32)uid;
			info_msg.tgid = (u32)tgid;
			info_msg.pid = (u32)pid;
			oplus_game_first_send_netlink_msg(
				OPLUS_GAME_FIRST_MSG_REPORT_THREAD_INFO,
				&info_msg, sizeof(info_msg));
		}
		return;
	}

	if (!READ_ONCE(s_battle_flag) || !READ_ONCE(s_game_alive) ||
	    !READ_ONCE(s_rx_first) || !in_task())
		return;
	if (!sk || !oplus_game_first_match_sock(sk))
		return;

	if (oplus_game_first_claim_thread_report(&s_last_rx_thread,
						 &s_last_rx_jiffies,
						 current->tgid, current->pid,
						 jiffies)) {
		info_msg.uid = (u32)READ_ONCE(s_game_uid);
		info_msg.tgid = (u32)current->tgid;
		info_msg.pid = (u32)current->pid;
		oplus_game_first_send_netlink_msg(
			OPLUS_GAME_FIRST_MSG_REPORT_THREAD_INFO,
			&info_msg, sizeof(info_msg));
	}
}

static const struct marble_net_rvh_ops oplus_game_first_rvh_ops = {
	.udp_recvmsg = oplus_game_first_report_rx_task,
};

static inline u32 oplus_game_first_skb_prio(const struct sock *sk,
					    const struct sk_buff *skb)
{
	/*
	 * Under CONFIG_DEFAULT_FQ=y, sch_fq classifies only TC_PRIO_CONTROL (7)
	 * into &q->internal while both UP 6 and UP 7 map to HDD_LINUX_AC_VO in
	 * qcacld-3.0. Promote small non-GSO interactive UDP frames (<= 512B) to
	 * TC_PRIO_CONTROL for zero-queuing bypass, and keep bulk/TCP flows at
	 * TC_PRIO_INTERACTIVE (6) so asset downloads remain FQ-paced and fair.
	 */
	if (sk->sk_protocol == IPPROTO_UDP && skb->len <= GAME_FAST_UDP_MAX_LEN &&
	    !skb_is_gso(skb))
		return TC_PRIO_CONTROL;
	return GAME_SKB_PRIORITY;
}

static void oplus_game_first_net_dev_queue(void *unused, struct sk_buff *skb)
{
	struct sock *sk;

	(void)unused;
	if (!READ_ONCE(s_tx_first) || !skb)
		return;
	sk = skb_to_full_sk(skb);
	if (sk && oplus_game_first_match_sock(sk))
		skb->priority = oplus_game_first_skb_prio(sk, skb);
}

static void oplus_game_first_mark_wlan_dscp(struct sk_buff *skb,
					    const struct nf_hook_state *state)
{
	int nh_off;

	/*
	 * qcacld-3.0 hdd_select_queue() runs before trace_net_dev_queue/sch_fq,
	 * ignores incoming skb->priority, and maps IP header DSCP -> WMM AC.
	 * Stamp DSCP EF (46 -> UP 6 -> HDD_LINUX_AC_VO) on unmarked small UDP
	 * game frames egressing wlan* without touching cellular rmnet_data* TOS.
	 */
	if (!state || !state->out || strncmp(state->out->name, "wlan", 4) != 0)
		return;
	nh_off = skb_network_offset(skb);
	if (nh_off < 0)
		return;
	if (state->pf == NFPROTO_IPV4) {
		if (pskb_may_pull(skb, nh_off + sizeof(struct iphdr)) &&
		    (ip_hdr(skb)->tos & ~INET_ECN_MASK) == 0 &&
		    !skb_ensure_writable(skb, nh_off + sizeof(struct iphdr)))
			ipv4_change_dsfield(ip_hdr(skb), INET_ECN_MASK,
					    GAME_WLAN_DSCP_EF);
	} else if (state->pf == NFPROTO_IPV6) {
		if (pskb_may_pull(skb, nh_off + sizeof(struct ipv6hdr)) &&
		    (ipv6_get_dsfield(ipv6_hdr(skb)) & ~INET_ECN_MASK) == 0 &&
		    !skb_ensure_writable(skb, nh_off + sizeof(struct ipv6hdr)))
			ipv6_change_dsfield(ipv6_hdr(skb), INET_ECN_MASK,
					    GAME_WLAN_DSCP_EF);
	}
}

static unsigned int oplus_tx_class_postrouting_hook(void *priv, struct sk_buff *skb,
						    const struct nf_hook_state *state)
{
	struct sock *sk;
	u32 prio;

	if (!READ_ONCE(s_tx_first))
		return NF_ACCEPT;
	sk = skb_to_full_sk(skb);
	if (!sk)
		return NF_ACCEPT;
	if (oplus_game_first_match_sock(sk)) {
		prio = oplus_game_first_skb_prio(sk, skb);
		skb->priority = prio;
		if (prio == TC_PRIO_CONTROL)
			oplus_game_first_mark_wlan_dscp(skb, state);
	}
	return NF_ACCEPT;
}

static unsigned int oplus_rx_thread_info_output_hook(void *priv, struct sk_buff *skb,
						     const struct nf_hook_state *state)
{
	struct game_thread_info_st info_msg;
	struct sock *sk;

	if (unlikely(READ_ONCE(s_test_mode))) {
		int uid = READ_ONCE(s_game_uid);
		int tgid = READ_ONCE(s_test_tgid);
		int pid = READ_ONCE(s_test_pid);

		if (uid && tgid && pid) {
			info_msg.uid = (u32)uid;
			info_msg.tgid = (u32)tgid;
			info_msg.pid = (u32)pid;
			oplus_game_first_send_netlink_msg(OPLUS_GAME_FIRST_MSG_REPORT_THREAD_INFO,
							  &info_msg, sizeof(info_msg));
		}
		return NF_ACCEPT;
	}

	if (!READ_ONCE(s_battle_flag) || !READ_ONCE(s_game_alive) || !READ_ONCE(s_rx_first))
		return NF_ACCEPT;
	if (!in_task())
		return NF_ACCEPT;

	sk = skb_to_full_sk(skb);
	if (!sk || !oplus_game_first_match_sock(sk))
		return NF_ACCEPT;

	if (strnstr(current->comm, GAME_THREAD_NAME, 5) == NULL)
		return NF_ACCEPT;

	if (oplus_game_first_claim_thread_report(&s_last_tx_thread,
						 &s_last_tx_jiffies,
						 current->tgid, current->pid,
						 jiffies)) {
		info_msg.uid = (u32)READ_ONCE(s_game_uid);
		info_msg.tgid = (u32)current->tgid;
		info_msg.pid = (u32)current->pid;
		oplus_game_first_send_netlink_msg(OPLUS_GAME_FIRST_MSG_REPORT_THREAD_INFO,
						  &info_msg, sizeof(info_msg));
	}
	return NF_ACCEPT;
}

static const struct nf_hook_ops oplus_tx_class_netfilter_ops[] = {
	{
		.hook = oplus_rx_thread_info_output_hook,
		.pf = NFPROTO_IPV4,
		.hooknum = NF_INET_POST_ROUTING,
		.priority = NF_IP_PRI_FIRST,
	},
	{
		.hook = oplus_rx_thread_info_output_hook,
		.pf = NFPROTO_IPV6,
		.hooknum = NF_INET_POST_ROUTING,
		.priority = NF_IP_PRI_FIRST,
	},
	{
		.hook = oplus_tx_class_postrouting_hook,
		.pf = NFPROTO_IPV4,
		.hooknum = NF_INET_POST_ROUTING,
		.priority = NF_IP_PRI_FILTER + 1,
	},
	{
		.hook = oplus_tx_class_postrouting_hook,
		.pf = NFPROTO_IPV6,
		.hooknum = NF_INET_POST_ROUTING,
		.priority = NF_IP_PRI_FILTER + 1,
	},
};

static int __init oplus_game_first_init(void)
{
	int ret;

	ret = nf_register_net_hooks(&init_net, oplus_tx_class_netfilter_ops,
				    ARRAY_SIZE(oplus_tx_class_netfilter_ops));
	if (ret)
		return ret;

	oplus_game_first_ctl_header = register_net_sysctl(&init_net, "net/oplus_game_first",
							  oplus_game_first_sysctl_table);
	if (!oplus_game_first_ctl_header) {
		ret = -ENOMEM;
		goto err_nf;
	}

	ret = register_trace_net_dev_queue(oplus_game_first_net_dev_queue, NULL);
	if (ret)
		goto err_ctl;

	ret = genl_register_family(&oplus_game_first_genl_family);
	if (ret)
		goto err_tp;

	(void)marble_register_net_rvh_ops(&oplus_game_first_rvh_ops);
	return 0;

err_tp:
	unregister_trace_net_dev_queue(oplus_game_first_net_dev_queue, NULL);
	tracepoint_synchronize_unregister();
err_ctl:
	unregister_net_sysctl_table(oplus_game_first_ctl_header);
	oplus_game_first_ctl_header = NULL;
err_nf:
	nf_unregister_net_hooks(&init_net, oplus_tx_class_netfilter_ops,
				ARRAY_SIZE(oplus_tx_class_netfilter_ops));
	synchronize_net();
	return ret;
}

static void __exit oplus_game_first_exit(void)
{
	marble_unregister_net_rvh_ops(&oplus_game_first_rvh_ops);
	unregister_trace_net_dev_queue(oplus_game_first_net_dev_queue, NULL);
	tracepoint_synchronize_unregister();
	genl_unregister_family(&oplus_game_first_genl_family);
	if (oplus_game_first_ctl_header) {
		unregister_net_sysctl_table(oplus_game_first_ctl_header);
		oplus_game_first_ctl_header = NULL;
	}
	nf_unregister_net_hooks(&init_net, oplus_tx_class_netfilter_ops,
				ARRAY_SIZE(oplus_tx_class_netfilter_ops));
	synchronize_net();
}

module_init(oplus_game_first_init);
module_exit(oplus_game_first_exit);
MODULE_SOFTDEP("pre: oplus_network_data_module");
MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("OPlus game_first game packet prioritization and thread tracker");
