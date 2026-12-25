// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C), 2008-2019, oplus Mobile Comm Corp., Ltd.
 * Marble Linux 6.6.165 port of oplus_score ("net_score" genl + net/oplus_score sysctl):
 * - Sets .resv_start_op = __OPLUS_SCORE_CMD_MAX (required in 6.6 genetlink)
 * - Fixes donor OOB read in oplus_score_request_score (slot index i, not ifindex)
 * - Fixes donor copy typo in oplus_score_add_downlink (downlink_score_info[i].ifname)
 * - Fixes donor missing oplus_score_downlink_num = 0 in param_init
 * - Bounds-checks all netlink attribute lengths and avoids uninitialized stack bytes
 * - Uses timer_delete_sync() and synchronize_net() on module unload
 */
#include <linux/bitops.h>
#include <linux/capability.h>
#include <linux/cred.h>
#include <linux/err.h>
#include <linux/icmp.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/kernel.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/netdevice.h>
#include <linux/netfilter.h>
#include <linux/netfilter_ipv4.h>
#include <linux/netlink.h>
#include <linux/skbuff.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/sysctl.h>
#include <linux/tcp.h>
#include <linux/timer.h>
#include <linux/types.h>
#include <net/dst.h>
#include <net/genetlink.h>
#include <net/inet_connection_sock.h>
#include <net/ip.h>
#include <net/ipv6.h>
#include <net/route.h>
#include <net/sock.h>
#include <net/tcp.h>
#include <net/tcp_states.h>

#define IFNAME_LEN		16
#define OPLUS_TRUE		1
#define OPLUS_FALSE		0
#define REPORT_PERIOD		1
#define SCORE_WINDOW		3
#define OPLUS_UPLINK		1
#define OPLUS_DOWNLINK		0

struct link_score_msg_st {
	u32 link_index;
	s32 uplink_score;
	s32 downlink_score;
	u32 uplink_srtt;
	u32 uplink_packets;
	u32 uplink_retrans_packets;
	u32 uplink_retrans_rate;
	u32 downlink_srtt;
	u32 downlink_packets;
	u32 downlink_retrans_packets;
	u32 downlink_retrans_rate;
	u32 downlink_rate;
};

struct score_param_st {
	u32 score_debug;
	u32 threshold_retansmit;
	u32 threshold_normal;
	u32 smooth_factor;
	u32 protect_score;
	u32 threshold_gap;
};

struct uplink_score_info_st {
	u32 link_index;
	u32 uplink_rtt_stamp;
	u32 uplink_retrans_packets;
	u32 uplink_packets;
	s32 uplink_score_save[SCORE_WINDOW];
	u32 uplink_score_index;
	u32 uplink_srtt;
	u32 uplink_rtt_num;
	u32 seq;
	s32 uplink_score_count;
	u32 uplink_nodata_count;
	char ifname[IFNAME_LEN];
};

struct downlink_score_info_st {
	u32 link_index;
	u32 downlink_update_stamp;
	u32 downlink_retrans_packets;
	u32 downlink_packets;
	s32 downlink_score_save[SCORE_WINDOW];
	u32 downlink_score_index;
	u32 downlink_srtt;
	u32 downlink_rtt_num;
	u32 seq;
	s32 downlink_score_count;
	u32 downlink_nodata_count;
	char ifname[IFNAME_LEN];
};

#define MAX_LINK_SCORE		100
#define MAX_LINK_NUM		4
#define FOREGROUND_UID_MAX_NUM	10

static int oplus_score_uplink_num;
static int oplus_score_downlink_num;
static int oplus_score_enable_flag = 1;
static u32 oplus_score_foreground_uid[FOREGROUND_UID_MAX_NUM];
static DEFINE_MUTEX(oplus_score_uid_lock);
static u32 s_fg_uid_evict_idx;
static bool s_has_fg_uid;
static bool s_score_unloading;
static u32 oplus_score_user_pid;
static DEFINE_SPINLOCK(uplink_score_lock);
static struct uplink_score_info_st uplink_score_info[MAX_LINK_NUM];
static DEFINE_SPINLOCK(downlink_score_lock);
static struct downlink_score_info_st downlink_score_info[MAX_LINK_NUM];
static struct score_param_st oplus_score_param_info;
static struct ctl_table_header *oplus_score_table_hrd;
static struct timer_list oplus_score_report_timer;
static int oplus_score_debug;
static u32 para_rtt = 8;
static u32 para_rate = 8;
static u32 para_loss = 16;

#define WORST_VIDEO_RTT_THRESH	1000
#define WORST_RTT_THRESH	400
#define WORSE_RTT_THRESH	300
#define NORMAL_RTT_THRESH	200
#define WORST_BASE_SCORE	59
#define WORSE_BASE_SCORE	70
#define NORMAL_BASE_SCORE	80
#define GOOD_BASE_SCORE		100

static u32 test_foreground_uid;
static u32 test_link_index;
#define PACKET_PER_SEC		240
#define VIDEO_GOOD_RATE		400
#define SCORE_KEEP		3
#define VALID_RTT_THRESH	10

enum score_msg_type_et {
	OPLUS_SCORE_MSG_UNSPEC,
	OPLUS_SCORE_MSG_ENABLE,
	OPLUS_SCORE_MSG_FOREGROUND_ANDROID_UID,
	OPLUS_SCORE_MSG_REQUEST_SCORE,
	OPLUS_SCORE_MSG_ADD_LINK,
	OPLUS_SCORE_MSG_DEL_LINK,
	OPLUS_SCORE_MSG_CLEAR_LINK,
	OPLUS_SCORE_MSG_CONFIG,
	OPLUS_SCORE_MSG_REPORT_NETWORK_SCORE,
	OPLUS_SCORE_MSG_ADD_UID,
	OPLUS_SCORE_MSG_REMOVE_UID,
	OPLUS_SCORE_MSG_ADD_DPIID,
	OPLUS_SCORE_MSG_REMOVE_DPIID,
	__OPLUS_SCORE_MSG_MAX,
};
#define OPLUS_SCORE_MSG_MAX	(__OPLUS_SCORE_MSG_MAX - 1)

enum score_cmd_type_et {
	OPLUS_SCORE_CMD_UNSPEC,
	OPLUS_SCORE_CMD_DOWNLINK,
	__OPLUS_SCORE_CMD_MAX,
};
#define OPLUS_SCORE_CMD_MAX	(__OPLUS_SCORE_CMD_MAX - 1)

#define OPLUS_SCORE_FAMILY_VERSION	1
#define OPLUS_SCORE_FAMILY_NAME		"net_score"

static int oplus_score_netlink_rcv_msg(struct sk_buff *skb, struct genl_info *info);

static const struct genl_ops oplus_score_genl_ops[] = {
	{
		.cmd = OPLUS_SCORE_CMD_DOWNLINK,
		.flags = 0,
		.doit = oplus_score_netlink_rcv_msg,
	},
};

static struct genl_family oplus_score_genl_family = {
	.id = 0,
	.hdrsize = 0,
	.name = OPLUS_SCORE_FAMILY_NAME,
	.version = OPLUS_SCORE_FAMILY_VERSION,
	.maxattr = OPLUS_SCORE_MSG_MAX,
	.resv_start_op = __OPLUS_SCORE_CMD_MAX,
	.ops = oplus_score_genl_ops,
	.n_ops = ARRAY_SIZE(oplus_score_genl_ops),
	.module = THIS_MODULE,
};

static int oplus_score_send_netlink_msg(int msg_type, const void *payload, int payload_len);
static int uplink_get_array_index_by_link_index(u32 link_index);

static s32 oplus_get_smooth_score(int link, int flag)
{
	int i, j = 0;
	u32 score_sum = 0;

	if (link < 0 || link >= MAX_LINK_NUM)
		return -1;

	if (flag) {
		for (i = 0; i < SCORE_WINDOW; i++) {
			if (uplink_score_info[link].uplink_score_save[i] > 0) {
				score_sum += uplink_score_info[link].uplink_score_save[i];
				j++;
			}
		}
	} else {
		for (i = 0; i < SCORE_WINDOW; i++) {
			if (downlink_score_info[link].downlink_score_save[i] > 0) {
				score_sum += downlink_score_info[link].downlink_score_save[i];
				j++;
			}
		}
	}
	return j == 0 ? -1 : (s32)(score_sum / j);
}

static int oplus_update_score_count(int link, int score, int flag)
{
	int ret = OPLUS_FALSE;

	if (score == -1)
		return OPLUS_TRUE;

	if (flag) {
		if (score > WORSE_BASE_SCORE) {
			if (++uplink_score_info[link].uplink_score_count > SCORE_KEEP)
				uplink_score_info[link].uplink_score_count = SCORE_KEEP;
		} else if (score <= WORST_BASE_SCORE && score >= 0) {
			if (--uplink_score_info[link].uplink_score_count < -SCORE_KEEP)
				uplink_score_info[link].uplink_score_count = -SCORE_KEEP;
		}
		if (((score > WORST_BASE_SCORE) && uplink_score_info[link].uplink_score_count >= 0) ||
		    ((score <= WORST_BASE_SCORE) && uplink_score_info[link].uplink_score_count <= 0))
			ret = OPLUS_TRUE;
	} else {
		if (score > WORSE_BASE_SCORE) {
			if (++downlink_score_info[link].downlink_score_count > SCORE_KEEP)
				downlink_score_info[link].downlink_score_count = SCORE_KEEP;
		} else if (score <= WORST_BASE_SCORE && score >= 0) {
			if (--downlink_score_info[link].downlink_score_count < -SCORE_KEEP)
				downlink_score_info[link].downlink_score_count = -SCORE_KEEP;
		}
		if (((score <= WORST_BASE_SCORE) && downlink_score_info[link].downlink_score_count <= 0) ||
		    ((score > WORST_BASE_SCORE) && downlink_score_info[link].downlink_score_count >= 0))
			ret = OPLUS_TRUE;
	}
	return ret;
}

static void oplus_score_calc_and_report(void)
{
	int i;

	for (i = 0; i < MAX_LINK_NUM; i++) {
		struct link_score_msg_st link_score_msg = {};
		u32 uplink_index, downlink_index;
		u32 uplink_packets, uplink_retrans_packets, uplink_srtt;
		u32 downlink_packets, downlink_retrans_packets, downlink_srtt;
		u32 uplink_total_packets, downlink_total_packets;
		u32 retrans_rate = 0, index = 0;
		s32 uplink_score, downlink_score;
		s32 uplink_smooth_score, downlink_smooth_score;
		int uplink_report = 0, downlink_report = 0;
		int downlink_rate = 0;
		int u_idx;

		spin_lock_bh(&downlink_score_lock);
		if (downlink_score_info[i].link_index == 0) {
			spin_unlock_bh(&downlink_score_lock);
			continue;
		}
		downlink_index = downlink_score_info[i].link_index;
		downlink_packets = downlink_score_info[i].downlink_packets;
		downlink_retrans_packets = downlink_score_info[i].downlink_retrans_packets;
		downlink_total_packets = downlink_packets + downlink_retrans_packets;
		downlink_srtt = downlink_score_info[i].downlink_srtt;
		downlink_score_info[i].downlink_packets = 0;
		downlink_score_info[i].downlink_retrans_packets = 0;
		downlink_score_info[i].downlink_rtt_num = 1;
		spin_unlock_bh(&downlink_score_lock);

		spin_lock_bh(&uplink_score_lock);
		u_idx = uplink_get_array_index_by_link_index(downlink_index);
		if (u_idx < 0 || u_idx >= MAX_LINK_NUM ||
		    uplink_score_info[u_idx].link_index != downlink_index) {
			spin_unlock_bh(&uplink_score_lock);
			continue;
		}
		uplink_index = uplink_score_info[u_idx].link_index;
		uplink_packets = uplink_score_info[u_idx].uplink_packets;
		uplink_retrans_packets = uplink_score_info[u_idx].uplink_retrans_packets;
		uplink_total_packets = uplink_packets + uplink_retrans_packets;
		uplink_srtt = uplink_score_info[u_idx].uplink_srtt;
		uplink_score_info[u_idx].uplink_packets = 0;
		uplink_score_info[u_idx].uplink_retrans_packets = 0;
		if (uplink_score_info[u_idx].uplink_rtt_num)
			uplink_score_info[u_idx].uplink_rtt_num = 1;

		if (uplink_total_packets == 0) {
			uplink_score = -1;
			uplink_score_info[u_idx].uplink_nodata_count++;
		} else {
			uplink_score_info[u_idx].uplink_nodata_count = 0;
			retrans_rate = (100 * uplink_retrans_packets) / uplink_total_packets;
			if (uplink_packets > ((READ_ONCE(para_rate) * PACKET_PER_SEC) >> 3)) {
				uplink_score = (s32)(GOOD_BASE_SCORE - (retrans_rate * READ_ONCE(para_loss)) / 8);
			} else if (uplink_srtt > WORST_VIDEO_RTT_THRESH) {
				uplink_score = (s32)(WORST_BASE_SCORE - (WORST_BASE_SCORE * retrans_rate * READ_ONCE(para_loss)) / 800);
			} else if (uplink_srtt > WORST_RTT_THRESH) {
				downlink_rate = (int)((downlink_packets * 1000U) / uplink_srtt);
				if (downlink_rate == 0)
					uplink_score = -1;
				else if (downlink_rate > VIDEO_GOOD_RATE)
					uplink_score = (s32)(GOOD_BASE_SCORE - (GOOD_BASE_SCORE * retrans_rate * READ_ONCE(para_loss)) / 800);
				else if (downlink_rate > PACKET_PER_SEC)
					uplink_score = (s32)(NORMAL_BASE_SCORE - (NORMAL_BASE_SCORE * retrans_rate * READ_ONCE(para_loss)) / 800);
				else
					uplink_score = (s32)(WORST_BASE_SCORE - (WORST_BASE_SCORE * retrans_rate * READ_ONCE(para_loss)) / 800);
			} else if (uplink_srtt > WORSE_RTT_THRESH) {
				uplink_score = (s32)(WORSE_BASE_SCORE - (WORSE_BASE_SCORE * retrans_rate * READ_ONCE(para_loss)) / 800);
			} else if (uplink_srtt > NORMAL_RTT_THRESH) {
				uplink_score = (s32)(NORMAL_BASE_SCORE - (NORMAL_BASE_SCORE * retrans_rate * READ_ONCE(para_loss)) / 800);
			} else {
				uplink_score = (s32)(GOOD_BASE_SCORE - (retrans_rate * READ_ONCE(para_loss)) / 8);
			}
			if (uplink_score <= 0)
				uplink_score = 1;
		}

		uplink_report = oplus_update_score_count(u_idx, uplink_score, OPLUS_UPLINK);
		if (uplink_report) {
			index = uplink_score_info[u_idx].uplink_score_index++ % SCORE_WINDOW;
			uplink_score_info[u_idx].uplink_score_save[index] = uplink_score;
		}
		uplink_smooth_score = oplus_get_smooth_score(u_idx, OPLUS_UPLINK);
		if (uplink_smooth_score == -1)
			uplink_report = 0;
		spin_unlock_bh(&uplink_score_lock);

		link_score_msg.uplink_srtt = uplink_srtt;
		link_score_msg.uplink_packets = uplink_packets;
		link_score_msg.uplink_retrans_packets = uplink_retrans_packets;
		link_score_msg.uplink_retrans_rate = retrans_rate;

		spin_lock_bh(&downlink_score_lock);
		if (downlink_score_info[i].link_index != downlink_index) {
			spin_unlock_bh(&downlink_score_lock);
			continue;
		}
		if (downlink_total_packets == 0) {
			downlink_score = -1;
			downlink_score_info[i].downlink_nodata_count++;
		} else {
			downlink_score_info[i].downlink_nodata_count = 0;
			retrans_rate = (100 * downlink_retrans_packets) / downlink_total_packets;
			if (downlink_packets > ((READ_ONCE(para_rate) * PACKET_PER_SEC) >> 3)) {
				downlink_score = (s32)(GOOD_BASE_SCORE - (retrans_rate * READ_ONCE(para_loss)) / 4);
			} else if (uplink_srtt > WORST_RTT_THRESH) {
				downlink_score = (s32)(WORST_BASE_SCORE - (WORST_BASE_SCORE * retrans_rate * READ_ONCE(para_loss)) / 800);
			} else {
				s64 penalty = div_s64(2LL * (s64)downlink_retrans_packets * (s64)uplink_srtt, 10);

				downlink_score = (s32)clamp_t(s64, 100LL - penalty, 0LL, 100LL);
			}
			if (downlink_score <= 0)
				downlink_score = 1;
		}
		if (downlink_total_packets < 15 && downlink_score > WORST_BASE_SCORE)
			downlink_score = -1;

		downlink_report = oplus_update_score_count(i, downlink_score, OPLUS_DOWNLINK);
		if (downlink_report) {
			index = downlink_score_info[i].downlink_score_index++ % SCORE_WINDOW;
			downlink_score_info[i].downlink_score_save[index] = downlink_score;
		}
		downlink_smooth_score = oplus_get_smooth_score(i, OPLUS_DOWNLINK);
		if (downlink_smooth_score == -1)
			downlink_report = 0;
		spin_unlock_bh(&downlink_score_lock);

		link_score_msg.downlink_srtt = downlink_srtt;
		link_score_msg.downlink_packets = downlink_packets;
		link_score_msg.downlink_retrans_packets = downlink_retrans_packets;
		link_score_msg.downlink_retrans_rate = retrans_rate;
		link_score_msg.downlink_rate = (u32)max(downlink_rate, 0);

		if (uplink_report || downlink_report) {
			link_score_msg.link_index = uplink_index;
			link_score_msg.uplink_score = (uplink_smooth_score == -1) ?
				downlink_smooth_score : uplink_smooth_score;
			link_score_msg.downlink_score = (downlink_smooth_score == -1) ?
				uplink_smooth_score : downlink_smooth_score;
			oplus_score_send_netlink_msg(OPLUS_SCORE_MSG_REPORT_NETWORK_SCORE,
						     &link_score_msg, sizeof(link_score_msg));
		}
	}
}

static void oplus_score_maybe_arm_timer(void)
{
	if (!READ_ONCE(s_score_unloading) &&
	    READ_ONCE(oplus_score_enable_flag) &&
	    READ_ONCE(oplus_score_user_pid) &&
	    READ_ONCE(s_has_fg_uid) &&
	    (READ_ONCE(oplus_score_uplink_num) ||
	     READ_ONCE(oplus_score_downlink_num)))
		mod_timer(&oplus_score_report_timer, jiffies + REPORT_PERIOD * HZ);
}

static void oplus_score_report_timer_function(struct timer_list *t)
{
	if (READ_ONCE(s_score_unloading) ||
	    !READ_ONCE(oplus_score_enable_flag) ||
	    !READ_ONCE(oplus_score_user_pid) ||
	    !READ_ONCE(s_has_fg_uid) ||
	    (!READ_ONCE(oplus_score_uplink_num) &&
	     !READ_ONCE(oplus_score_downlink_num)))
		return;
	oplus_score_calc_and_report();
	oplus_score_maybe_arm_timer();
}

static int uplink_get_array_index_by_link_index(u32 link_index)
{
	int i;

	for (i = 0; i < MAX_LINK_NUM; i++)
		if (uplink_score_info[i].link_index == link_index)
			return i;
	return -1;
}

static int downlink_get_array_index_by_link_index(u32 link_index)
{
	int i;

	for (i = 0; i < MAX_LINK_NUM; i++)
		if (downlink_score_info[i].link_index == link_index)
			return i;
	return -1;
}

static int is_foreground_uid(u32 uid)
{
	int i;

	for (i = 0; i < FOREGROUND_UID_MAX_NUM; i++)
		if (uid == READ_ONCE(oplus_score_foreground_uid[i]))
			return OPLUS_TRUE;
	return OPLUS_FALSE;
}

static int oplus_score_send_netlink_msg(int msg_type, const void *payload, int payload_len)
{
	u32 portid = READ_ONCE(oplus_score_user_pid);
	struct sk_buff *skbuff;
	void *head;
	int ret;

	if (!portid || READ_ONCE(s_score_unloading))
		return -ENOTCONN;

	skbuff = genlmsg_new(nla_total_size(payload_len), GFP_ATOMIC);
	if (!skbuff)
		return -ENOMEM;

	head = genlmsg_put(skbuff, portid, 0, &oplus_score_genl_family, 0,
			   OPLUS_SCORE_CMD_DOWNLINK);
	if (!head || nla_put(skbuff, msg_type, payload_len, payload)) {
		nlmsg_free(skbuff);
		return -EMSGSIZE;
	}
	genlmsg_end(skbuff, head);

	ret = genlmsg_unicast(&init_net, skbuff, portid);
	if (ret == -ECONNREFUSED)
		cmpxchg(&oplus_score_user_pid, portid, 0);
	if (ret < 0 && READ_ONCE(oplus_score_debug) && net_ratelimit())
		pr_info("[oplus_score]: send_netlink_msg failed ret=%d\n", ret);
	return ret;
}

static void oplus_score_uplink_stat(struct sk_buff *skb, struct sock *sk,
				    u32 tcp_seq)
{
	struct tcp_sock *tp;
	struct inet_connection_sock *icsk;
	u32 link_index, srtt;
	int i;

	if (!sk || !skb->dev)
		return;
	tp = tcp_sk(sk);
	icsk = inet_csk(sk);
	link_index = (u32)skb->dev->ifindex;

	spin_lock_bh(&uplink_score_lock);
	i = uplink_get_array_index_by_link_index(link_index);
	if (i < 0) {
		spin_unlock_bh(&uplink_score_lock);
		return;
	}
	if (icsk->icsk_ca_state >= TCP_CA_Recovery && tp->high_seq != 0 &&
	    before(tcp_seq, tp->high_seq))
		uplink_score_info[i].uplink_retrans_packets++;
	else
		uplink_score_info[i].uplink_packets++;

	uplink_score_info[i].seq = tcp_seq;
	srtt = (tp->srtt_us >> 3) / 1000;
	if (srtt > VALID_RTT_THRESH) {
		uplink_score_info[i].uplink_rtt_num++;
		if (uplink_score_info[i].uplink_rtt_num != 0) {
			uplink_score_info[i].uplink_srtt =
				(uplink_score_info[i].uplink_srtt *
				 (uplink_score_info[i].uplink_rtt_num - 1) + srtt) /
				uplink_score_info[i].uplink_rtt_num;
			uplink_score_info[i].uplink_rtt_stamp = (u32)jiffies;
		}
	}
	spin_unlock_bh(&uplink_score_lock);
}

static int is_downlink_retrans_pack(u32 skb_seq, struct sock *sk)
{
	struct tcp_sock *tp = tcp_sk(sk);
	struct inet_connection_sock *icsk = inet_csk(sk);
	u32 now = (u32)jiffies;

	if (skb_seq == tp->rcv_nxt && !RB_EMPTY_ROOT(&tp->out_of_order_queue)) {
		int m = (int)(now - icsk->icsk_ack.lrcvtime) * 1000 / HZ;

		if (tp->srtt_us != 0 && m > 50)
			return OPLUS_TRUE;
	}
	return OPLUS_FALSE;
}

static void oplus_score_downlink_stat(struct sk_buff *skb, struct sock *sk,
				      u32 tcp_seq)
{
	struct tcp_sock *tp;
	u32 link_index, srtt;
	int i;

	if (!sk || !skb->dev)
		return;
	tp = tcp_sk(sk);
	link_index = (u32)skb->dev->ifindex;

	spin_lock_bh(&downlink_score_lock);
	i = downlink_get_array_index_by_link_index(link_index);
	if (i < 0) {
		spin_unlock_bh(&downlink_score_lock);
		return;
	}
	if (sk->sk_state != TCP_SYN_SENT && is_downlink_retrans_pack(tcp_seq, sk))
		downlink_score_info[i].downlink_retrans_packets++;
	else
		downlink_score_info[i].downlink_packets++;

	downlink_score_info[i].seq = tcp_seq;
	srtt = (tp->rcv_rtt_est.rtt_us >> 3) / 1000;
	if (srtt) {
		downlink_score_info[i].downlink_rtt_num++;
		if (downlink_score_info[i].downlink_rtt_num != 0) {
			downlink_score_info[i].downlink_srtt =
				(downlink_score_info[i].downlink_srtt *
				 (downlink_score_info[i].downlink_rtt_num - 1) + srtt) /
				downlink_score_info[i].downlink_rtt_num;
		}
		downlink_score_info[i].downlink_update_stamp = (u32)jiffies;
	}
	spin_unlock_bh(&downlink_score_lock);
}

static uid_t get_uid_from_sock(const struct sock *sk)
{
	if (!sk || !sk_fullsock(sk) || !sk->sk_socket)
		return 0;
	return __kuid_val(sk->sk_uid);
}

static int skb_v4_check(struct sk_buff *skb, struct sock **sk_out, u32 *seq_out)
{
	struct iphdr iph_buf;
	struct tcphdr th_buf;
	const struct iphdr *iph;
	const struct tcphdr *tcph;
	struct sock *sk;
	uid_t sk_uid;
	int nh_off;

	if (!READ_ONCE(s_has_fg_uid) ||
	    (!READ_ONCE(oplus_score_uplink_num) &&
	     !READ_ONCE(oplus_score_downlink_num)))
		return OPLUS_FALSE;
	if (skb->protocol != htons(ETH_P_IP) || !skb->dev)
		return OPLUS_FALSE;
	nh_off = skb_network_offset(skb);
	if (nh_off < 0)
		return OPLUS_FALSE;
	iph = skb_header_pointer(skb, nh_off, sizeof(iph_buf), &iph_buf);
	if (!iph || iph->ihl < 5 || iph->protocol != IPPROTO_TCP)
		return OPLUS_FALSE;
	tcph = skb_header_pointer(skb, nh_off + iph->ihl * 4,
				  sizeof(th_buf), &th_buf);
	if (!tcph)
		return OPLUS_FALSE;
	sk = skb_to_full_sk(skb);
	if (!sk || !sk_fullsock(sk) || sk->sk_type != SOCK_STREAM ||
	    sk->sk_protocol != IPPROTO_TCP || sk->sk_state > TCP_SYN_SENT)
		return OPLUS_FALSE;
	if (ntohs(iph->tot_len) == (iph->ihl + tcph->doff) * 4 && (!tcph->syn && !tcph->fin))
		return OPLUS_FALSE;
	sk_uid = get_uid_from_sock(sk);
	if (!sk_uid || !is_foreground_uid(sk_uid))
		return OPLUS_FALSE;
	*sk_out = sk;
	*seq_out = ntohl(tcph->seq);
	return OPLUS_TRUE;
}

static int skb_v6_check(struct sk_buff *skb, struct sock **sk_out, u32 *seq_out)
{
	struct ipv6hdr ip6h_buf;
	struct tcphdr th_buf;
	const struct ipv6hdr *ipv6h;
	const struct tcphdr *tcph;
	struct sock *sk;
	uid_t sk_uid;
	int nh_off;

	if (!READ_ONCE(s_has_fg_uid) || (!READ_ONCE(oplus_score_uplink_num) &&
	    !READ_ONCE(oplus_score_downlink_num)))
		return OPLUS_FALSE;
	if (skb->protocol != htons(ETH_P_IPV6) || !skb->dev)
		return OPLUS_FALSE;
	nh_off = skb_network_offset(skb);
	if (nh_off < 0)
		return OPLUS_FALSE;
	ipv6h = skb_header_pointer(skb, nh_off, sizeof(ip6h_buf), &ip6h_buf);
	if (!ipv6h || ipv6h->nexthdr != NEXTHDR_TCP)
		return OPLUS_FALSE;
	tcph = skb_header_pointer(skb, nh_off + sizeof(*ipv6h),
				  sizeof(th_buf), &th_buf);
	if (!tcph)
		return OPLUS_FALSE;
	sk = skb_to_full_sk(skb);
	if (!sk || !sk_fullsock(sk) || sk->sk_type != SOCK_STREAM ||
	    sk->sk_protocol != IPPROTO_TCP || sk->sk_state > TCP_SYN_SENT)
		return OPLUS_FALSE;
	if (ntohs(ipv6h->payload_len) == tcph->doff * 4 && (!tcph->syn && !tcph->fin))
		return OPLUS_FALSE;
	sk_uid = get_uid_from_sock(sk);
	if (!sk_uid || !is_foreground_uid(sk_uid))
		return OPLUS_FALSE;
	*sk_out = sk;
	*seq_out = ntohl(tcph->seq);
	return OPLUS_TRUE;
}

static unsigned int oplus_score_postrouting_hook4(void *priv, struct sk_buff *skb,
						  const struct nf_hook_state *state)
{
	struct sock *sk;
	u32 seq;

	if (READ_ONCE(oplus_score_enable_flag) &&
	    skb_v4_check(skb, &sk, &seq) == OPLUS_TRUE)
		oplus_score_uplink_stat(skb, sk, seq);
	return NF_ACCEPT;
}

static unsigned int oplus_score_postrouting_hook6(void *priv, struct sk_buff *skb,
						  const struct nf_hook_state *state)
{
	struct sock *sk;
	u32 seq;

	if (READ_ONCE(oplus_score_enable_flag) &&
	    skb_v6_check(skb, &sk, &seq) == OPLUS_TRUE)
		oplus_score_uplink_stat(skb, sk, seq);
	return NF_ACCEPT;
}

static unsigned int oplus_score_input_hook4(void *priv, struct sk_buff *skb,
					    const struct nf_hook_state *state)
{
	struct sock *sk;
	u32 seq;

	if (READ_ONCE(oplus_score_enable_flag) &&
	    skb_v4_check(skb, &sk, &seq) == OPLUS_TRUE)
		oplus_score_downlink_stat(skb, sk, seq);
	return NF_ACCEPT;
}

static unsigned int oplus_score_input_hook6(void *priv, struct sk_buff *skb,
					    const struct nf_hook_state *state)
{
	struct sock *sk;
	u32 seq;

	if (READ_ONCE(oplus_score_enable_flag) &&
	    skb_v6_check(skb, &sk, &seq) == OPLUS_TRUE)
		oplus_score_downlink_stat(skb, sk, seq);
	return NF_ACCEPT;
}

static const struct nf_hook_ops oplus_score_netfilter_ops[] = {
	{
		.hook = oplus_score_postrouting_hook4,
		.pf = NFPROTO_IPV4,
		.hooknum = NF_INET_POST_ROUTING,
		.priority = NF_IP_PRI_FILTER + 1,
	},
	{
		.hook = oplus_score_input_hook4,
		.pf = NFPROTO_IPV4,
		.hooknum = NF_INET_LOCAL_IN,
		.priority = NF_IP_PRI_FILTER + 1,
	},
	{
		.hook = oplus_score_postrouting_hook6,
		.pf = NFPROTO_IPV6,
		.hooknum = NF_INET_POST_ROUTING,
		.priority = NF_IP_PRI_FILTER + 1,
	},
	{
		.hook = oplus_score_input_hook6,
		.pf = NFPROTO_IPV6,
		.hooknum = NF_INET_LOCAL_IN,
		.priority = NF_IP_PRI_FILTER + 1,
	},
};

static void oplus_score_reset_link_counters(void)
{
	int i;

	spin_lock_bh(&uplink_score_lock);
	for (i = 0; i < MAX_LINK_NUM; i++) {
		uplink_score_info[i].uplink_retrans_packets = 0;
		uplink_score_info[i].uplink_packets = 0;
		uplink_score_info[i].uplink_nodata_count = 0;
		if (uplink_score_info[i].uplink_rtt_num)
			uplink_score_info[i].uplink_rtt_num = 1;
	}
	spin_unlock_bh(&uplink_score_lock);

	spin_lock_bh(&downlink_score_lock);
	for (i = 0; i < MAX_LINK_NUM; i++) {
		downlink_score_info[i].downlink_retrans_packets = 0;
		downlink_score_info[i].downlink_packets = 0;
		downlink_score_info[i].downlink_nodata_count = 0;
	}
	spin_unlock_bh(&downlink_score_lock);
}

static void oplus_score_apply_foreground_uids(const u32 *uids, int num)
{
	bool any = false;
	int i;

	if (num <= 0 || num > FOREGROUND_UID_MAX_NUM)
		return;

	mutex_lock(&oplus_score_uid_lock);
	for (i = 0; i < FOREGROUND_UID_MAX_NUM; i++) {
		u32 u = (i < num) ? uids[i] : 0;

		WRITE_ONCE(oplus_score_foreground_uid[i], u);
		if (u)
			any = true;
	}
	s_fg_uid_evict_idx = 0;
	WRITE_ONCE(s_has_fg_uid, any);
	mutex_unlock(&oplus_score_uid_lock);

	oplus_score_reset_link_counters();

	if (any)
		oplus_score_maybe_arm_timer();
}

static void oplus_score_add_foreground_uids(const u32 *uids, u32 num)
{
	bool any = false, added = false;
	u32 i;
	int j;

	if (!num || num > FOREGROUND_UID_MAX_NUM)
		return;

	mutex_lock(&oplus_score_uid_lock);
	for (i = 0; i < num; i++) {
		u32 u = uids[i];
		int empty = -1;
		bool exists = false;

		if (!u)
			continue;
		for (j = 0; j < FOREGROUND_UID_MAX_NUM; j++) {
			u32 cur = oplus_score_foreground_uid[j];

			if (cur == u) {
				exists = true;
				break;
			}
			if (!cur && empty < 0)
				empty = j;
		}
		if (exists)
			continue;
		if (empty < 0) {
			empty = (int)(s_fg_uid_evict_idx % FOREGROUND_UID_MAX_NUM);
			s_fg_uid_evict_idx++;
		}
		WRITE_ONCE(oplus_score_foreground_uid[empty], u);
		added = true;
	}
	for (j = 0; j < FOREGROUND_UID_MAX_NUM; j++) {
		if (oplus_score_foreground_uid[j]) {
			any = true;
			break;
		}
	}
	WRITE_ONCE(s_has_fg_uid, any);
	mutex_unlock(&oplus_score_uid_lock);

	if (added)
		oplus_score_reset_link_counters();
	if (any)
		oplus_score_maybe_arm_timer();
}

static void oplus_score_remove_foreground_uids(const u32 *uids, u32 num)
{
	bool any = false;
	u32 i;
	int j;

	if (!num || num > FOREGROUND_UID_MAX_NUM)
		return;

	mutex_lock(&oplus_score_uid_lock);
	for (i = 0; i < num; i++) {
		u32 u = uids[i];

		if (!u)
			continue;
		for (j = 0; j < FOREGROUND_UID_MAX_NUM; j++) {
			if (oplus_score_foreground_uid[j] == u)
				WRITE_ONCE(oplus_score_foreground_uid[j], 0);
		}
	}
	for (j = 0; j < FOREGROUND_UID_MAX_NUM; j++) {
		if (oplus_score_foreground_uid[j]) {
			any = true;
			break;
		}
	}
	WRITE_ONCE(s_has_fg_uid, any);
	mutex_unlock(&oplus_score_uid_lock);
}

static void oplus_score_add_link_idx(u32 link_index)
{
	struct net_device *dev;
	int i, j;

	if (!link_index)
		return;
	dev = dev_get_by_index(&init_net, link_index);
	if (!dev)
		return;

	spin_lock_bh(&uplink_score_lock);
	if (oplus_score_uplink_num < MAX_LINK_NUM &&
	    uplink_get_array_index_by_link_index(link_index) < 0) {
		for (i = 0; i < MAX_LINK_NUM; i++) {
			if (uplink_score_info[i].link_index != 0)
				continue;
			memset(&uplink_score_info[i], 0, sizeof(uplink_score_info[i]));
			uplink_score_info[i].link_index = link_index;
			strscpy(uplink_score_info[i].ifname, dev->name, IFNAME_LEN);
			for (j = 0; j < SCORE_WINDOW; j++)
				uplink_score_info[i].uplink_score_save[j] = -1;
			oplus_score_uplink_num++;
			break;
		}
	}
	spin_unlock_bh(&uplink_score_lock);

	spin_lock_bh(&downlink_score_lock);
	if (oplus_score_downlink_num < MAX_LINK_NUM &&
	    downlink_get_array_index_by_link_index(link_index) < 0) {
		for (i = 0; i < MAX_LINK_NUM; i++) {
			if (downlink_score_info[i].link_index != 0)
				continue;
			memset(&downlink_score_info[i], 0, sizeof(downlink_score_info[i]));
			downlink_score_info[i].link_index = link_index;
			/* Donor bug fix: copy into downlink_score_info[i].ifname, not uplink! */
			strscpy(downlink_score_info[i].ifname, dev->name, IFNAME_LEN);
			for (j = 0; j < SCORE_WINDOW; j++)
				downlink_score_info[i].downlink_score_save[j] = -1;
			oplus_score_downlink_num++;
			break;
		}
	}
	spin_unlock_bh(&downlink_score_lock);

	dev_put(dev);
	oplus_score_maybe_arm_timer();
}

static void oplus_score_del_link_idx(u32 link_index)
{
	int i;

	if (!link_index)
		return;

	spin_lock_bh(&uplink_score_lock);
	for (i = 0; i < MAX_LINK_NUM; i++) {
		if (uplink_score_info[i].link_index == link_index) {
			memset(&uplink_score_info[i], 0, sizeof(uplink_score_info[i]));
			if (oplus_score_uplink_num > 0)
				oplus_score_uplink_num--;
		}
	}
	spin_unlock_bh(&uplink_score_lock);

	spin_lock_bh(&downlink_score_lock);
	for (i = 0; i < MAX_LINK_NUM; i++) {
		if (downlink_score_info[i].link_index == link_index) {
			memset(&downlink_score_info[i], 0, sizeof(downlink_score_info[i]));
			if (oplus_score_downlink_num > 0)
				oplus_score_downlink_num--;
		}
	}
	spin_unlock_bh(&downlink_score_lock);
}

static void oplus_score_clear_links(void)
{
	spin_lock_bh(&uplink_score_lock);
	memset(uplink_score_info, 0, sizeof(uplink_score_info));
	oplus_score_uplink_num = 0;
	spin_unlock_bh(&uplink_score_lock);

	spin_lock_bh(&downlink_score_lock);
	memset(downlink_score_info, 0, sizeof(downlink_score_info));
	oplus_score_downlink_num = 0;
	spin_unlock_bh(&downlink_score_lock);
}

static int oplus_score_request_score(struct nlattr *nla)
{
	struct link_score_msg_st link_score_msg = {};
	u32 link_index;
	int i;

	if (nla_len(nla) < sizeof(u32))
		return -EINVAL;
	link_index = *(const u32 *)nla_data(nla);

	spin_lock_bh(&uplink_score_lock);
	i = uplink_get_array_index_by_link_index(link_index);
	if (i < 0) {
		spin_unlock_bh(&uplink_score_lock);
		return 0;
	}
	/* Donor bug fix: pass slot index i, not netdev ifindex link_index! */
	link_score_msg.uplink_score = oplus_get_smooth_score(i, OPLUS_UPLINK);
	spin_unlock_bh(&uplink_score_lock);

	spin_lock_bh(&downlink_score_lock);
	i = downlink_get_array_index_by_link_index(link_index);
	if (i < 0) {
		spin_unlock_bh(&downlink_score_lock);
		return 0;
	}
	link_score_msg.downlink_score = oplus_get_smooth_score(i, OPLUS_DOWNLINK);
	spin_unlock_bh(&downlink_score_lock);

	link_score_msg.link_index = link_index;
	oplus_score_send_netlink_msg(OPLUS_SCORE_MSG_REPORT_NETWORK_SCORE,
				     &link_score_msg, sizeof(link_score_msg));
	return 0;
}

static int oplus_score_netlink_rcv_msg(struct sk_buff *skb, struct genl_info *info)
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

	if (info->snd_portid) {
		u32 prev_pid = READ_ONCE(oplus_score_user_pid);

		WRITE_ONCE(oplus_score_user_pid, info->snd_portid);
		if (!prev_pid && nla_type(nla) != OPLUS_SCORE_MSG_ENABLE)
			oplus_score_maybe_arm_timer();
	}

	switch (nla_type(nla)) {
	case OPLUS_SCORE_MSG_ENABLE:
		if (nla_len(nla) < sizeof(u32))
			return -EINVAL;
		WRITE_ONCE(oplus_score_enable_flag, (int)*(const u32 *)nla_data(nla));
		if (READ_ONCE(oplus_score_enable_flag))
			oplus_score_maybe_arm_timer();
		return 0;
	case OPLUS_SCORE_MSG_FOREGROUND_ANDROID_UID: {
		const u32 *data;
		u32 num;

		if (nla_len(nla) < sizeof(u32))
			return -EINVAL;
		data = nla_data(nla);
		num = data[0];
		if (!num || num > FOREGROUND_UID_MAX_NUM ||
		    nla_len(nla) < (num + 1) * sizeof(u32))
			return -EINVAL;
		oplus_score_apply_foreground_uids(&data[1], (int)num);
		return 0;
	}
	case OPLUS_SCORE_MSG_REQUEST_SCORE:
		return oplus_score_request_score(nla);
	case OPLUS_SCORE_MSG_ADD_LINK:
		if (nla_len(nla) < sizeof(u32))
			return -EINVAL;
		oplus_score_add_link_idx(*(const u32 *)nla_data(nla));
		return 0;
	case OPLUS_SCORE_MSG_DEL_LINK:
		if (nla_len(nla) < sizeof(u32))
			return -EINVAL;
		oplus_score_del_link_idx(*(const u32 *)nla_data(nla));
		return 0;
	case OPLUS_SCORE_MSG_CLEAR_LINK:
		oplus_score_clear_links();
		return 0;
	case OPLUS_SCORE_MSG_CONFIG:
		if (nla_len(nla) < sizeof(struct score_param_st))
			return -EINVAL;
		spin_lock_bh(&uplink_score_lock);
		oplus_score_param_info = *(const struct score_param_st *)nla_data(nla);
		WRITE_ONCE(oplus_score_debug, (int)oplus_score_param_info.score_debug);
		spin_unlock_bh(&uplink_score_lock);
		return 0;
	case OPLUS_SCORE_MSG_ADD_UID:
	case OPLUS_SCORE_MSG_REMOVE_UID: {
		const u32 *data;
		u32 num;

		if (nla_len(nla) < sizeof(u32))
			return -EINVAL;
		data = nla_data(nla);
		num = data[0];
		if (!num || num > FOREGROUND_UID_MAX_NUM ||
		    nla_len(nla) < (num + 1) * sizeof(u32))
			return -EINVAL;
		if (nla_type(nla) == OPLUS_SCORE_MSG_ADD_UID)
			oplus_score_add_foreground_uids(&data[1], num);
		else
			oplus_score_remove_foreground_uids(&data[1], num);
		return 0;
	}
	case OPLUS_SCORE_MSG_ADD_DPIID:
	case OPLUS_SCORE_MSG_REMOVE_DPIID:
		if (nla_len(nla) < 2 * sizeof(u32))
			return -EINVAL;
		return 0;
	default:
		return -EINVAL;
	}
}

static DEFINE_MUTEX(oplus_score_sysctl_lock);

static int proc_set_test_foreground_uid(struct ctl_table *ctl, int write,
					void *buffer, size_t *lenp, loff_t *ppos)
{
	int ret = proc_douintvec(ctl, write, buffer, lenp, ppos);

	if (ret == 0 && write && READ_ONCE(test_foreground_uid))
		oplus_score_apply_foreground_uids(&test_foreground_uid, 1);
	return ret;
}

static int proc_set_test_link_index(struct ctl_table *ctl, int write,
				    void *buffer, size_t *lenp, loff_t *ppos)
{
	u32 old_link_index, new_link_index;
	int ret;

	mutex_lock(&oplus_score_sysctl_lock);
	old_link_index = test_link_index;
	ret = proc_douintvec(ctl, write, buffer, lenp, ppos);
	new_link_index = test_link_index;
	mutex_unlock(&oplus_score_sysctl_lock);

	if (ret == 0 && write) {
		if (new_link_index)
			oplus_score_add_link_idx(new_link_index);
		else if (old_link_index)
			oplus_score_del_link_idx(old_link_index);
	}
	return ret;
}

static struct ctl_table oplus_score_sysctl_table[] = {
	{
		.procname = "oplus_score_debug",
		.data = &oplus_score_debug,
		.maxlen = sizeof(int),
		.mode = 0644,
		.proc_handler = proc_dointvec,
	},
	{
		.procname = "oplus_para_rtt",
		.data = &para_rtt,
		.maxlen = sizeof(u32),
		.mode = 0644,
		.proc_handler = proc_douintvec,
	},
	{
		.procname = "oplus_score_para_rate",
		.data = &para_rate,
		.maxlen = sizeof(u32),
		.mode = 0644,
		.proc_handler = proc_douintvec,
	},
	{
		.procname = "oplus_score_para_loss",
		.data = &para_loss,
		.maxlen = sizeof(u32),
		.mode = 0644,
		.proc_handler = proc_douintvec,
	},
	{
		.procname = "test_foreground_uid",
		.data = &test_foreground_uid,
		.maxlen = sizeof(u32),
		.mode = 0644,
		.proc_handler = proc_set_test_foreground_uid,
	},
	{
		.procname = "test_link_index",
		.data = &test_link_index,
		.maxlen = sizeof(u32),
		.mode = 0644,
		.proc_handler = proc_set_test_link_index,
	},
	{}
};

static void oplus_score_param_init(void)
{
	oplus_score_uplink_num = 0;
	oplus_score_downlink_num = 0;
	oplus_score_enable_flag = 1;
	oplus_score_user_pid = 0;
	s_fg_uid_evict_idx = 0;
	s_has_fg_uid = false;
	s_score_unloading = false;
	memset(oplus_score_foreground_uid, 0, sizeof(oplus_score_foreground_uid));
	memset(uplink_score_info, 0, sizeof(uplink_score_info));
	memset(downlink_score_info, 0, sizeof(downlink_score_info));
	oplus_score_param_info.score_debug = 0;
	oplus_score_param_info.threshold_retansmit = 10;
	oplus_score_param_info.threshold_normal = 100;
	oplus_score_param_info.smooth_factor = 20;
	oplus_score_param_info.protect_score = 60;
	oplus_score_param_info.threshold_gap = 5;
}

static int __init oplus_score_init(void)
{
	int ret;

	oplus_score_param_init();
	timer_setup(&oplus_score_report_timer, oplus_score_report_timer_function,
		    TIMER_DEFERRABLE);
	ret = genl_register_family(&oplus_score_genl_family);
	if (ret) {
		timer_delete_sync(&oplus_score_report_timer);
		return ret;
	}

	ret = nf_register_net_hooks(&init_net, oplus_score_netfilter_ops,
				    ARRAY_SIZE(oplus_score_netfilter_ops));
	if (ret)
		goto err_genl;

	oplus_score_table_hrd = register_net_sysctl(&init_net, "net/oplus_score",
						    oplus_score_sysctl_table);
	if (!oplus_score_table_hrd) {
		ret = -ENOMEM;
		goto err_nf;
	}

	return 0;

err_nf:
	nf_unregister_net_hooks(&init_net, oplus_score_netfilter_ops,
				ARRAY_SIZE(oplus_score_netfilter_ops));
	synchronize_net();
err_genl:
	WRITE_ONCE(s_score_unloading, true);
	genl_unregister_family(&oplus_score_genl_family);
	timer_delete_sync(&oplus_score_report_timer);
	return ret;
}

static void __exit oplus_score_fini(void)
{
	WRITE_ONCE(s_score_unloading, true);
	genl_unregister_family(&oplus_score_genl_family);
	if (oplus_score_table_hrd) {
		unregister_net_sysctl_table(oplus_score_table_hrd);
		oplus_score_table_hrd = NULL;
	}
	nf_unregister_net_hooks(&init_net, oplus_score_netfilter_ops,
				ARRAY_SIZE(oplus_score_netfilter_ops));
	synchronize_net();
	timer_delete_sync(&oplus_score_report_timer);
}

module_init(oplus_score_init);
module_exit(oplus_score_fini);
MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("OPlus network quality score monitor (Marble 6.6)");
