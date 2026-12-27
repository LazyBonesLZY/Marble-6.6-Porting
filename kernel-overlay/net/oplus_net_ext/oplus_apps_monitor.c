// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPlus apps_monitor & app_power_monitor: per-app/interface TCP RTT
 * bucket accounting, heartbeat/push/traffic/retrans anomaly reporting,
 * and generic netlink family "apps_monitor".
 */

#include <linux/atomic.h>
#include <linux/capability.h>
#include <linux/cred.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/kernel.h>
#include <linux/list.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/netfilter.h>
#include <linux/netfilter_ipv4.h>
#include <linux/netfilter_ipv6.h>
#include <linux/rwlock.h>
#include <linux/skbuff.h>
#include <linux/slab.h>
#include <linux/sysctl.h>
#include <linux/tcp.h>
#include <linux/timekeeping.h>
#include <linux/timer.h>
#include <net/genetlink.h>
#include <net/sock.h>
#include <net/tcp.h>

#include "oplus_network_tuning.h"

#define MONITOR_APPS_NUM_MAX		32
#define IFACE_NUM_MAX			2
#define WLAN_INDEX			0
#define CELL_INDEX			1
#define ALL_IF_INDEX			IFACE_NUM_MAX

#define DEFAULT_RTT_EXCE_THRED		100
#define DEFAULT_RTT_GOOD_THRED		150
#define DEFAULT_RTT_FAIR_THRED		200
#define DEFAULT_RTT_POOR_THRED		250

#define TOP_APP_NUM			5
#define APP_HASH_SIZE			64
#define APP_HASH_MASK			(APP_HASH_SIZE - 1)
#define APP_MAX_UID_NODES		512
#define PERIOD_CHECK_TIME		10U
#define ALARM_DETECT_PERIOD		600U
#define ALARM_DETECT_COUNT		10U
#define REPORT_INTERVAL			1800U
#define REPORT_PERIOD_SEC		5U

#define APPS_MONITOR_FAMILY		"apps_monitor"
#define APPS_MONITOR_FAMILY_VERSION	1

enum {
	APPS_MONITOR_MSG_UNDEFINE,
	APPS_MONITOR_SET_ANDROID_PID,
	APPS_MONITOR_SET_APPS_UID,
	APPS_MONITOR_GET_APPS_CELL_RTT,
	APPS_MONITOR_GET_APPS_WLAN_RTT,
	APPS_MONITOR_GET_APPS_ALL_RTT,
	APPS_MONITOR_REPORT_APPS_CELL_RTT,
	APPS_MONITOR_REPORT_APPS_WLAN_RTT,
	APPS_MONITOR_REPORT_APPS_ALL_RTT,
	APPS_MOINTOR_SET_RTT_THRED,
	APPS_MONITOR_GET_DEV_RTT,
	APPS_MONITOR_REPORT_DEV_RTT,
	APPS_POWER_MONITOR_MSG_DL_CTRL,
	APPS_POWER_MONITOR_MSG_DL_RPT_CTRL,
	APPS_POWER_MONITOR_MSG_UL_INFO,
	APPS_POWER_MONITOR_MSG_UL_BEAT_ALARM,
	APPS_POWER_MONITOR_MSG_UL_PUSH_ALARM,
	APPS_POWER_MONITOR_MSG_UL_TRAFFIC_ALARM,
	__APPS_MONITOR_MSG_MAX,
};
#define APPS_MONITOR_MSG_MAX (__APPS_MONITOR_MSG_MAX - 1)

enum {
	APPS_MONITOR_CMD_UNSPEC,
	APPS_MONITOR_CMD_DOWNLINK,
	APPS_MONITOR_CMD_UPLINK,
	__APPS_MONITOR_CMD_MAX,
};
#define APPS_MONITOR_CMD_MAX (__APPS_MONITOR_CMD_MAX - 1)

struct rtt_params {
	u64 rtt_exce_count;
	u64 rtt_good_count;
	u64 rtt_fair_count;
	u64 rtt_poor_count;
	u64 rtt_bad_count;
	u64 rtt_total_count;
};

struct atomic_rtt_params {
	atomic64_t rtt_exce_count;
	atomic64_t rtt_good_count;
	atomic64_t rtt_fair_count;
	atomic64_t rtt_poor_count;
	atomic64_t rtt_bad_count;
};

struct rtt_params_thred {
	u32 rtt_exce_thred;
	u32 rtt_good_thred;
	u32 rtt_fair_thred;
	u32 rtt_poor_thred;
};

struct monitor_app_params {
	int app_uid;
	struct rtt_params app_rtt[IFACE_NUM_MAX];
};

#pragma pack(4)
struct app_beat_msg {
	u32 uid_val;
	u32 beat_period;
	u32 beat_count;
};

struct app_push_msg {
	u32 uid_val;
	u32 push_period;
	u32 push_count;
};

struct app_traffic_msg {
	u32 uid_val;
	u64 total_packets;
	u64 total_bytes;
	u64 send_packets;
	u64 send_bytes;
	u64 recv_packets;
	u64 recv_bytes;
};

struct app_retrans_msg {
	u32 uid_val;
	u64 app_retrans_total_packets;
	u64 app_retrans_syn_packets;
};

struct app_dl_ctl_msg {
	u32 msg_len;
	u32 start_flag;
};

struct app_ul_report_msg {
	u32 msg_len;
	u32 beat_app_count;
	u32 push_app_count;
	u32 traffic_app_count;
	u32 retrans_app_count;
	u64 sys_total_packets;
	u64 sys_total_bytes;
	u64 sys_send_packets;
	u64 sys_send_bytes;
	u64 sys_recv_packets;
	u64 sys_recv_bytes;
	u64 sys_retrans_total_packets;
	u64 sys_retrans_syn_packets;
	struct app_beat_msg app_beat_info[TOP_APP_NUM];
	struct app_push_msg app_push_info[TOP_APP_NUM];
	struct app_traffic_msg app_traffic_info[TOP_APP_NUM];
	struct app_retrans_msg app_retrans_info[TOP_APP_NUM];
};

struct app_ul_beat_alarm_msg {
	u32 msg_len;
	u32 uid_val;
	u32 beat_period;
};

struct app_ul_push_alarm_msg {
	u32 msg_len;
	u32 uid_val;
	u32 push_period;
};
#pragma pack()

struct app_power_info {
	u32 uid_val;
	u64 total_packets;
	u64 total_bytes;
	u64 send_packets;
	u64 send_bytes;
	u64 recv_packets;
	u64 recv_bytes;
	u64 retrans_total_packets;
	u64 retrans_syn_packets;
	u32 last_send_time;
	u32 beat_period;
	u32 beat_count;
	u32 last_active_time;
	u32 push_period;
	u32 push_count;
	u32 beat_alarm_start_time;
	u32 push_alarm_start_time;
};

struct app_power_node {
	struct list_head list;
	struct app_power_info info;
};

struct sys_stat_info {
	u64 total_packets;
	u64 total_bytes;
	u64 send_packets;
	u64 send_bytes;
	u64 recv_packets;
	u64 recv_bytes;
	u64 retrans_total_packets;
	u64 retrans_syn_packets;
};

static DEFINE_RWLOCK(s_apps_lock);
static DEFINE_RWLOCK(s_power_lock);
/* Serialize sysctl and netlink starts with the synchronous timer drain. */
static DEFINE_MUTEX(s_power_ctl_lock);

static int s_apps_num;
static u64 s_apps_generation;
static bool s_unloading;
static struct monitor_app_params s_apps_table[MONITOR_APPS_NUM_MAX];
static struct atomic_rtt_params s_dev_table[IFACE_NUM_MAX];
static struct rtt_params_thred s_rtt_thred = {
	DEFAULT_RTT_EXCE_THRED,
	DEFAULT_RTT_GOOD_THRED,
	DEFAULT_RTT_FAIR_THRED,
	DEFAULT_RTT_POOR_THRED,
};

static u32 s_apps_nl_pid;
static int s_apps_debug;
static int s_rtt_report_enable = 1;
static int s_rtt_report_sec = 5;
static struct timer_list s_rtt_timer;
static struct ctl_table_header *s_apps_sysctl_hdr;

static int s_app_monitor_start;
static int s_app_monitor_enable;
static int s_app_report_req;
static int s_beat_alarm_period;
static int s_push_alarm_period;
static u32 s_power_uid_count;
static struct sys_stat_info s_sys_stat;
static struct list_head s_power_hash[APP_HASH_SIZE];
static struct timer_list s_power_timer;
static struct ctl_table_header *s_power_sysctl_hdr;

static struct genl_family s_apps_genl_family;

static int apps_nl_send_to(u32 pid, int msg_type, const void *payload, int len)
{
	struct sk_buff *skb;
	void *head;
	int ret;

	if (!pid || !payload || len <= 0)
		return -EINVAL;
	skb = genlmsg_new(nla_total_size(len), GFP_ATOMIC);
	if (!skb)
		return -ENOMEM;
	head = genlmsg_put(skb, pid, 0, &s_apps_genl_family, 0,
			   APPS_MONITOR_CMD_UPLINK);
	if (!head || nla_put(skb, msg_type, len, payload)) {
		nlmsg_free(skb);
		return -EMSGSIZE;
	}
	genlmsg_end(skb, head);
	ret = genlmsg_unicast(&init_net, skb, pid);
	if (ret == -ECONNREFUSED)
		cmpxchg(&s_apps_nl_pid, pid, 0);
	return ret < 0 ? ret : 0;
}

static int apps_nl_send(int msg_type, const void *payload, int len)
{
	return apps_nl_send_to(READ_ONCE(s_apps_nl_pid), msg_type, payload, len);
}

static void reset_apps_table_locked(void)
{
	int i;

	s_apps_generation++;
	memset(s_apps_table, 0, sizeof(s_apps_table));
	for (i = 0; i < MONITOR_APPS_NUM_MAX; i++)
		s_apps_table[i].app_uid = -1;
}

static void merge_rtt_bucket(struct rtt_params *dst, const struct rtt_params *src)
{
	dst->rtt_exce_count += src->rtt_exce_count;
	dst->rtt_good_count += src->rtt_good_count;
	dst->rtt_fair_count += src->rtt_fair_count;
	dst->rtt_poor_count += src->rtt_poor_count;
	dst->rtt_bad_count += src->rtt_bad_count;
	dst->rtt_total_count += src->rtt_total_count;
}

static void update_rtt_bucket(struct rtt_params *p, int rtt)
{
	if (rtt <= (int)s_rtt_thred.rtt_exce_thred)
		p->rtt_exce_count++;
	else if (rtt <= (int)s_rtt_thred.rtt_good_thred)
		p->rtt_good_count++;
	else if (rtt <= (int)s_rtt_thred.rtt_fair_thred)
		p->rtt_fair_count++;
	else if (rtt <= (int)s_rtt_thred.rtt_poor_thred)
		p->rtt_poor_count++;
	else
		p->rtt_bad_count++;
	p->rtt_total_count++;
}

static void update_dev_rtt_bucket(struct atomic_rtt_params *p, int rtt)
{
	if (rtt <= (int)READ_ONCE(s_rtt_thred.rtt_exce_thred))
		atomic64_inc(&p->rtt_exce_count);
	else if (rtt <= (int)READ_ONCE(s_rtt_thred.rtt_good_thred))
		atomic64_inc(&p->rtt_good_count);
	else if (rtt <= (int)READ_ONCE(s_rtt_thred.rtt_fair_thred))
		atomic64_inc(&p->rtt_fair_count);
	else if (rtt <= (int)READ_ONCE(s_rtt_thred.rtt_poor_thred))
		atomic64_inc(&p->rtt_poor_count);
	else
		atomic64_inc(&p->rtt_bad_count);
}

static void record_rtt(int if_idx, int rtt, struct sock *sk)
{
	u32 sk_uid;
	int i;

	if (rtt <= 0 || !sk || !sk_fullsock(sk) ||
	    if_idx < 0 || if_idx >= IFACE_NUM_MAX)
		return;
	if (!READ_ONCE(s_apps_nl_pid) || !READ_ONCE(s_rtt_report_enable))
		return;

	update_dev_rtt_bucket(&s_dev_table[if_idx], rtt);

	if (!READ_ONCE(s_apps_num))
		return;
	sk_uid = __kuid_val(READ_ONCE(sk->sk_uid));

	write_lock_bh(&s_apps_lock);
	for (i = 0; i < s_apps_num; i++) {
		if ((u32)s_apps_table[i].app_uid == sk_uid) {
			update_rtt_bucket(&s_apps_table[i].app_rtt[if_idx], rtt);
			break;
		}
	}
	write_unlock_bh(&s_apps_lock);
}

static void restore_apps_rtt_locked(const u8 *buf, int first, int nr_ifaces)
{
	int i, j;

	for (i = 0; i < s_apps_num; i++) {
		struct rtt_params *rtt = s_apps_table[i].app_rtt;

		/* The wire UID prefix can leave the u64 counters unaligned. */
		buf += sizeof(int);
		for (j = 0; j < nr_ifaces; j++) {
			struct rtt_params snap;

			memcpy(&snap, buf, sizeof(snap));
			merge_rtt_bucket(&rtt[first + j], &snap);
			buf += sizeof(snap);
		}
	}
}

static int report_apps_rtt(int if_idx)
{
	int count, entry_sz, msg_type, total, i, j, ret;
	int first, nr_ifaces;
	u64 generation;
	u32 pid;
	u8 *buf;

	if (if_idx == WLAN_INDEX)
		msg_type = APPS_MONITOR_REPORT_APPS_WLAN_RTT;
	else if (if_idx == CELL_INDEX)
		msg_type = APPS_MONITOR_REPORT_APPS_CELL_RTT;
	else if (if_idx == ALL_IF_INDEX)
		msg_type = APPS_MONITOR_REPORT_APPS_ALL_RTT;
	else
		return -EINVAL;

	first = if_idx == ALL_IF_INDEX ? 0 : if_idx;
	nr_ifaces = if_idx == ALL_IF_INDEX ? IFACE_NUM_MAX : 1;
	entry_sz = sizeof(int) + sizeof(struct rtt_params) * nr_ifaces;

	write_lock_bh(&s_apps_lock);
	count = s_apps_num;
	if (count <= 0) {
		write_unlock_bh(&s_apps_lock);
		return 0;
	}
	total = entry_sz * count;
	buf = kmalloc(total, GFP_ATOMIC);
	if (!buf) {
		write_unlock_bh(&s_apps_lock);
		return -ENOMEM;
	}
	/* Detach only the requested interfaces before another GET or timer. */
	generation = s_apps_generation;
	pid = READ_ONCE(s_apps_nl_pid);
	for (i = 0; i < count; i++) {
		struct monitor_app_params *app = &s_apps_table[i];
		u8 *dst = buf + i * entry_sz;

		memcpy(dst, &app->app_uid, sizeof(int));
		dst += sizeof(int);
		for (j = 0; j < nr_ifaces; j++) {
			struct rtt_params *rtt = &app->app_rtt[first + j];

			memcpy(dst, rtt, sizeof(*rtt));
			memset(rtt, 0, sizeof(*rtt));
			dst += sizeof(*rtt);
		}
	}
	write_unlock_bh(&s_apps_lock);

	ret = apps_nl_send_to(pid, msg_type, buf, total);
	if (ret) {
		write_lock_bh(&s_apps_lock);
		/* SET_APPS_UID resets even an identical UID list. */
		if (generation == s_apps_generation)
			restore_apps_rtt_locked(buf, first, nr_ifaces);
		write_unlock_bh(&s_apps_lock);
	}
	kfree(buf);
	return ret;
}

static int report_dev_rtt(void)
{
	struct rtt_params snap[IFACE_NUM_MAX];
	u32 pid;
	int i, ret;

	/* Serialize report drains and rollback, not per-packet increments. */
	write_lock_bh(&s_apps_lock);
	pid = READ_ONCE(s_apps_nl_pid);
	for (i = 0; i < IFACE_NUM_MAX; i++) {
		snap[i].rtt_exce_count =
			(u64)atomic64_xchg(&s_dev_table[i].rtt_exce_count, 0);
		snap[i].rtt_good_count =
			(u64)atomic64_xchg(&s_dev_table[i].rtt_good_count, 0);
		snap[i].rtt_fair_count =
			(u64)atomic64_xchg(&s_dev_table[i].rtt_fair_count, 0);
		snap[i].rtt_poor_count =
			(u64)atomic64_xchg(&s_dev_table[i].rtt_poor_count, 0);
		snap[i].rtt_bad_count =
			(u64)atomic64_xchg(&s_dev_table[i].rtt_bad_count, 0);
		/* Derive the total from this batch, not a later exchange. */
		snap[i].rtt_total_count = snap[i].rtt_exce_count +
			snap[i].rtt_good_count + snap[i].rtt_fair_count +
			snap[i].rtt_poor_count + snap[i].rtt_bad_count;
	}
	write_unlock_bh(&s_apps_lock);

	ret = apps_nl_send_to(pid, APPS_MONITOR_REPORT_DEV_RTT, snap,
			      sizeof(snap));
	if (ret) {
		write_lock_bh(&s_apps_lock);
		for (i = 0; i < IFACE_NUM_MAX; i++) {
			atomic64_add((s64)snap[i].rtt_exce_count,
				     &s_dev_table[i].rtt_exce_count);
			atomic64_add((s64)snap[i].rtt_good_count,
				     &s_dev_table[i].rtt_good_count);
			atomic64_add((s64)snap[i].rtt_fair_count,
				     &s_dev_table[i].rtt_fair_count);
			atomic64_add((s64)snap[i].rtt_poor_count,
				     &s_dev_table[i].rtt_poor_count);
			atomic64_add((s64)snap[i].rtt_bad_count,
				     &s_dev_table[i].rtt_bad_count);
		}
		write_unlock_bh(&s_apps_lock);
	}
	return ret;
}

static void arm_rtt_timer(void)
{
	int sec = clamp_t(int, READ_ONCE(s_rtt_report_sec), 1, 60);

	if (!READ_ONCE(s_unloading) && READ_ONCE(s_rtt_report_enable) &&
	    READ_ONCE(s_apps_nl_pid))
		mod_timer(&s_rtt_timer, jiffies + sec * HZ);
}

static void rtt_timer_cb(struct timer_list *t)
{
	if (READ_ONCE(s_unloading) || !READ_ONCE(s_rtt_report_enable) ||
	    !READ_ONCE(s_apps_nl_pid))
		return;
	report_apps_rtt(ALL_IF_INDEX);
	report_dev_rtt();
	arm_rtt_timer();
}

/* Power monitor helpers */

static void free_power_nodes_locked(void)
{
	struct app_power_node *pos, *tmp;
	int i;

	for (i = 0; i < APP_HASH_SIZE; i++) {
		list_for_each_entry_safe(pos, tmp, &s_power_hash[i], list) {
			list_del(&pos->list);
			kfree(pos);
		}
	}
	s_power_uid_count = 0;
}

static void send_power_report(void)
{
	struct app_ul_report_msg *rep;
	struct app_power_node *pos;
	u32 beat_n = 0, push_n = 0, traf_n = 0, rtx_n = 0;
	int i;

	rep = kzalloc(sizeof(*rep), GFP_ATOMIC);
	if (!rep)
		return;

	read_lock_bh(&s_power_lock);
	rep->msg_len = sizeof(*rep);
	rep->sys_total_packets = s_sys_stat.total_packets;
	rep->sys_total_bytes = s_sys_stat.total_bytes;
	rep->sys_send_packets = s_sys_stat.send_packets;
	rep->sys_send_bytes = s_sys_stat.send_bytes;
	rep->sys_recv_packets = s_sys_stat.recv_packets;
	rep->sys_recv_bytes = s_sys_stat.recv_bytes;
	rep->sys_retrans_total_packets = s_sys_stat.retrans_total_packets;
	rep->sys_retrans_syn_packets = s_sys_stat.retrans_syn_packets;

	for (i = 0; i < APP_HASH_SIZE; i++) {
		list_for_each_entry(pos, &s_power_hash[i], list) {
			const struct app_power_info *ai = &pos->info;

			if (ai->beat_count && beat_n < TOP_APP_NUM) {
				rep->app_beat_info[beat_n].uid_val = ai->uid_val;
				rep->app_beat_info[beat_n].beat_period = ai->beat_period;
				rep->app_beat_info[beat_n].beat_count = ai->beat_count;
				beat_n++;
			}
			if (ai->push_count && push_n < TOP_APP_NUM) {
				rep->app_push_info[push_n].uid_val = ai->uid_val;
				rep->app_push_info[push_n].push_period = ai->push_period;
				rep->app_push_info[push_n].push_count = ai->push_count;
				push_n++;
			}
			if (ai->total_bytes && traf_n < TOP_APP_NUM) {
				rep->app_traffic_info[traf_n].uid_val = ai->uid_val;
				rep->app_traffic_info[traf_n].total_packets = ai->total_packets;
				rep->app_traffic_info[traf_n].total_bytes = ai->total_bytes;
				rep->app_traffic_info[traf_n].send_packets = ai->send_packets;
				rep->app_traffic_info[traf_n].send_bytes = ai->send_bytes;
				rep->app_traffic_info[traf_n].recv_packets = ai->recv_packets;
				rep->app_traffic_info[traf_n].recv_bytes = ai->recv_bytes;
				traf_n++;
			}
			if (ai->retrans_total_packets && rtx_n < TOP_APP_NUM) {
				rep->app_retrans_info[rtx_n].uid_val = ai->uid_val;
				rep->app_retrans_info[rtx_n].app_retrans_total_packets =
					ai->retrans_total_packets;
				rep->app_retrans_info[rtx_n].app_retrans_syn_packets =
					ai->retrans_syn_packets;
				rtx_n++;
			}
		}
	}
	rep->beat_app_count = beat_n;
	rep->push_app_count = push_n;
	rep->traffic_app_count = traf_n;
	rep->retrans_app_count = rtx_n;
	read_unlock_bh(&s_power_lock);

	apps_nl_send(APPS_POWER_MONITOR_MSG_UL_INFO, rep, sizeof(*rep));
	kfree(rep);
}

static void power_timer_cb(struct timer_list *t)
{
	if (READ_ONCE(s_unloading) || !READ_ONCE(s_app_monitor_enable))
		return;
	send_power_report();
	read_lock_bh(&s_power_lock);
	if (!s_unloading && s_app_monitor_enable)
		mod_timer(&s_power_timer, jiffies + REPORT_PERIOD_SEC * HZ);
	read_unlock_bh(&s_power_lock);
}

static void power_monitor_start(void)
{
	mutex_lock(&s_power_ctl_lock);
	write_lock_bh(&s_power_lock);
	if (!s_unloading && !s_app_monitor_enable) {
		free_power_nodes_locked();
		memset(&s_sys_stat, 0, sizeof(s_sys_stat));
		WRITE_ONCE(s_app_monitor_enable, 1);
		mod_timer(&s_power_timer, jiffies + REPORT_PERIOD_SEC * HZ);
	}
	write_unlock_bh(&s_power_lock);
	mutex_unlock(&s_power_ctl_lock);
}

static void power_monitor_stop(void)
{
	mutex_lock(&s_power_ctl_lock);
	write_lock_bh(&s_power_lock);
	WRITE_ONCE(s_app_monitor_enable, 0);
	free_power_nodes_locked();
	memset(&s_sys_stat, 0, sizeof(s_sys_stat));
	write_unlock_bh(&s_power_lock);
	timer_delete_sync(&s_power_timer);
	mutex_unlock(&s_power_ctl_lock);
}

static void send_beat_alarm(u32 uid, u32 period)
{
	struct app_ul_beat_alarm_msg msg = {
		.msg_len = sizeof(msg),
		.uid_val = uid,
		.beat_period = period,
	};

	apps_nl_send(APPS_POWER_MONITOR_MSG_UL_BEAT_ALARM, &msg, sizeof(msg));
}

static void send_push_alarm(u32 uid, u32 period)
{
	struct app_ul_push_alarm_msg msg = {
		.msg_len = sizeof(msg),
		.uid_val = uid,
		.push_period = period,
	};

	apps_nl_send(APPS_POWER_MONITOR_MSG_UL_PUSH_ALARM, &msg, sizeof(msg));
}

static void power_update_app_info(struct sock *sk, const struct sk_buff *skb,
				  const struct tcphdr *tcph, int send,
				  int retrans)
{
	struct app_power_node *node = NULL, *pos;
	bool emit_beat = false, emit_push = false;
	u32 uid, now_sec, gap, period = 0;
	u32 bucket;

	if (!sk || !sk_fullsock(sk) || !skb || sk->sk_state > TCP_SYN_SENT)
		return;
	if (!READ_ONCE(s_app_monitor_enable))
		return;
	uid = __kuid_val(READ_ONCE(sk->sk_uid));
	if (uid < 10000)
		return;

	now_sec = (u32)ktime_get_boottime_seconds();
	bucket = uid & APP_HASH_MASK;

	write_lock_bh(&s_power_lock);
	if (!s_app_monitor_enable) {
		write_unlock_bh(&s_power_lock);
		return;
	}
	if (send && retrans) {
		s_sys_stat.retrans_total_packets++;
		if (tcph && tcph->syn)
			s_sys_stat.retrans_syn_packets++;
	} else {
		s_sys_stat.total_packets++;
		s_sys_stat.total_bytes += skb->len;
		if (send) {
			s_sys_stat.send_packets++;
			s_sys_stat.send_bytes += skb->len;
		} else {
			s_sys_stat.recv_packets++;
			s_sys_stat.recv_bytes += skb->len;
		}
	}

	list_for_each_entry(pos, &s_power_hash[bucket], list) {
		if (pos->info.uid_val == uid) {
			node = pos;
			break;
		}
	}
	if (!node && s_power_uid_count < APP_MAX_UID_NODES) {
		node = kzalloc(sizeof(*node), GFP_ATOMIC);
		if (node) {
			node->info.uid_val = uid;
			list_add(&node->list, &s_power_hash[bucket]);
			s_power_uid_count++;
		}
	}
	if (!node) {
		write_unlock_bh(&s_power_lock);
		return;
	}

	if (retrans) {
		node->info.retrans_total_packets++;
		if (tcph && tcph->syn)
			node->info.retrans_syn_packets++;
	}
	if (skb->len) {
		node->info.total_packets++;
		node->info.total_bytes += skb->len;
		if (send) {
			node->info.send_packets++;
			node->info.send_bytes += skb->len;
		} else {
			node->info.recv_packets++;
			node->info.recv_bytes += skb->len;
		}
	}
	if (!retrans && skb->len && node->info.last_active_time &&
	    now_sec > node->info.last_active_time) {
		gap = now_sec - node->info.last_active_time;
		if (send && node->info.last_send_time &&
		    gap >= PERIOD_CHECK_TIME && gap < REPORT_INTERVAL) {
			u32 c = node->info.beat_count;

			node->info.beat_period =
				(u32)div_u64((u64)node->info.beat_period * c + gap,
					     c + 1);
			if (!c)
				node->info.beat_alarm_start_time = now_sec;
			node->info.beat_count++;
			if (node->info.beat_count % ALARM_DETECT_COUNT == 0) {
				if (node->info.beat_alarm_start_time &&
				    now_sec >= node->info.beat_alarm_start_time) {
					u32 tg = now_sec -
						 node->info.beat_alarm_start_time;

					if (tg < ALARM_DETECT_PERIOD) {
						period = tg / ALARM_DETECT_COUNT;
						emit_beat = true;
					}
				}
				node->info.beat_alarm_start_time = now_sec;
			}
		} else if (!send && gap > PERIOD_CHECK_TIME &&
			   gap < REPORT_INTERVAL) {
			u32 c = node->info.push_count;

			node->info.push_period =
				(u32)div_u64((u64)node->info.push_period * c + gap,
					     c + 1);
			if (!c)
				node->info.push_alarm_start_time = now_sec;
			node->info.push_count++;
			if (node->info.push_count % ALARM_DETECT_COUNT == 0) {
				if (node->info.push_alarm_start_time &&
				    now_sec >= node->info.push_alarm_start_time) {
					u32 tg = now_sec -
						 node->info.push_alarm_start_time;

					if (tg < ALARM_DETECT_PERIOD) {
						period = tg / ALARM_DETECT_COUNT;
						emit_push = true;
					}
				}
				node->info.push_alarm_start_time = now_sec;
			}
		}
	}
	node->info.last_active_time = now_sec;
	if (send)
		node->info.last_send_time = now_sec;
	write_unlock_bh(&s_power_lock);

	if (emit_beat)
		send_beat_alarm(uid, period);
	if (emit_push)
		send_push_alarm(uid, period);
}

static int get_iface_index(const struct sk_buff *skb)
{
	if (!skb->dev)
		return -1;
	if (!strncmp(skb->dev->name, "wlan", 4))
		return WLAN_INDEX;
	if (!strncmp(skb->dev->name, "rmnet", 5) ||
	    !strncmp(skb->dev->name, "ccmni", 5))
		return CELL_INDEX;
	return -1;
}

static bool extract_tcp_hdr(struct sk_buff *skb, bool is_v6,
			    struct tcphdr *th_buf, const struct tcphdr **th_out)
{
	int nh_off = skb_network_offset(skb);
	int l4_off;

	if (nh_off < 0)
		return false;
	if (is_v6) {
		struct ipv6hdr ip6h_buf;
		const struct ipv6hdr *ip6h = skb_header_pointer(skb, nh_off,
								sizeof(ip6h_buf),
								&ip6h_buf);

		if (!ip6h || ip6h->nexthdr != NEXTHDR_TCP)
			return false;
		l4_off = nh_off + sizeof(*ip6h);
	} else {
		struct iphdr iph_buf;
		const struct iphdr *iph = skb_header_pointer(skb, nh_off,
							     sizeof(iph_buf),
							     &iph_buf);

		if (!iph || iph->ihl < 5 ||
		    (iph->frag_off & htons(IP_OFFSET)) ||
		    iph->protocol != IPPROTO_TCP)
			return false;
		l4_off = nh_off + iph->ihl * 4;
	}
	*th_out = skb_header_pointer(skb, l4_off, sizeof(*th_buf), th_buf);
	return *th_out != NULL;
}

static unsigned int apps_nf_hook(struct sk_buff *skb, bool is_v6, bool is_out)
{
	struct tcphdr th_buf;
	const struct tcphdr *th = NULL;
	struct sock *sk;
	struct tcp_sock *tp;
	int retrans = 0;

	if (!skb)
		return NF_ACCEPT;
	if (is_out) {
		if (!READ_ONCE(s_app_monitor_enable))
			return NF_ACCEPT;
	} else {
		if (!READ_ONCE(s_apps_nl_pid) &&
		    !READ_ONCE(s_app_monitor_enable))
			return NF_ACCEPT;
	}
	sk = skb_to_full_sk(skb);
	if (!sk || !sk_fullsock(sk) || sk->sk_type != SOCK_STREAM ||
	    sk->sk_protocol != IPPROTO_TCP || sk->sk_state > TCP_SYN_SENT)
		return NF_ACCEPT;

	tp = tcp_sk(sk);
	if (is_out) {
		struct inet_connection_sock *icsk = inet_csk(sk);

		if (!extract_tcp_hdr(skb, is_v6, &th_buf, &th))
			return NF_ACCEPT;
		if (icsk->icsk_ca_state >= TCP_CA_Recovery && tp->high_seq &&
		    before(ntohl(th->seq), tp->high_seq))
			retrans = 1;
		power_update_app_info(sk, skb, th, 1, retrans);
	} else {
		int rtt = (int)((tp->srtt_us >> 3) / 1000U);

		record_rtt(get_iface_index(skb), rtt, sk);
		power_update_app_info(sk, skb, NULL, 0, 0);
	}
	return NF_ACCEPT;
}

static unsigned int apps_out4(void *priv, struct sk_buff *skb,
			      const struct nf_hook_state *state)
{
	return apps_nf_hook(skb, false, true);
}

static unsigned int apps_in4(void *priv, struct sk_buff *skb,
			     const struct nf_hook_state *state)
{
	return apps_nf_hook(skb, false, false);
}

static unsigned int apps_out6(void *priv, struct sk_buff *skb,
			      const struct nf_hook_state *state)
{
	return apps_nf_hook(skb, true, true);
}

static unsigned int apps_in6(void *priv, struct sk_buff *skb,
			     const struct nf_hook_state *state)
{
	return apps_nf_hook(skb, true, false);
}

static struct nf_hook_ops s_apps_nf_ops[] __read_mostly = {
	{
		.hook = apps_out4,
		.pf = NFPROTO_IPV4,
		.hooknum = NF_INET_POST_ROUTING,
		.priority = NF_IP_PRI_FILTER + 1,
	},
	{
		.hook = apps_in4,
		.pf = NFPROTO_IPV4,
		.hooknum = NF_INET_LOCAL_IN,
		.priority = NF_IP_PRI_FILTER + 1,
	},
	{
		.hook = apps_out6,
		.pf = NFPROTO_IPV6,
		.hooknum = NF_INET_POST_ROUTING,
		.priority = NF_IP_PRI_FILTER + 1,
	},
	{
		.hook = apps_in6,
		.pf = NFPROTO_IPV6,
		.hooknum = NF_INET_LOCAL_IN,
		.priority = NF_IP_PRI_FILTER + 1,
	},
};

static int apps_nl_handle(struct sk_buff *skb, struct genl_info *info)
{
	struct nlattr *nla;
	int rem;

	if (!info || !info->genlhdr || !info->snd_portid)
		return -EINVAL;
	if (!uid_eq(current_uid(), GLOBAL_ROOT_UID) &&
	    !uid_eq(current_uid(), KUIDT_INIT(1000)) &&
	    !capable(CAP_NET_ADMIN))
		return -EPERM;
	if (READ_ONCE(s_unloading))
		return -ENODEV;
	nla = genlmsg_data(info->genlhdr);
	rem = genlmsg_len(info->genlhdr);
	if (!nla_ok(nla, rem))
		return -EINVAL;

	switch (nla_type(nla)) {
	case APPS_MONITOR_SET_ANDROID_PID:
		WRITE_ONCE(s_apps_nl_pid, info->snd_portid);
		arm_rtt_timer();
		return 0;
	case APPS_MONITOR_SET_APPS_UID: {
		const u32 *d;
		u32 n, i;

		if (nla_len(nla) < (int)sizeof(u32))
			return -EINVAL;
		d = nla_data(nla);
		n = d[0];
		if (n > MONITOR_APPS_NUM_MAX ||
		    (size_t)nla_len(nla) < sizeof(u32) * (n + 1))
			return -EINVAL;
		write_lock_bh(&s_apps_lock);
		reset_apps_table_locked();
		WRITE_ONCE(s_apps_num, (int)n);
		for (i = 0; i < n; i++)
			s_apps_table[i].app_uid = (int)d[i + 1];
		write_unlock_bh(&s_apps_lock);
		return 0;
	}
	case APPS_MOINTOR_SET_RTT_THRED: {
		const u32 *d;

		if (nla_len(nla) < (int)(5 * sizeof(u32)))
			return -EINVAL;
		d = nla_data(nla);
		if (d[0] != 4)
			return -EINVAL;
		write_lock_bh(&s_apps_lock);
		WRITE_ONCE(s_rtt_thred.rtt_exce_thred, d[1]);
		WRITE_ONCE(s_rtt_thred.rtt_good_thred, d[2]);
		WRITE_ONCE(s_rtt_thred.rtt_fair_thred, d[3]);
		WRITE_ONCE(s_rtt_thred.rtt_poor_thred, d[4]);
		write_unlock_bh(&s_apps_lock);
		return 0;
	}
	case APPS_MONITOR_GET_APPS_CELL_RTT:
		return report_apps_rtt(CELL_INDEX);
	case APPS_MONITOR_GET_APPS_WLAN_RTT:
		return report_apps_rtt(WLAN_INDEX);
	case APPS_MONITOR_GET_APPS_ALL_RTT:
		return report_apps_rtt(ALL_IF_INDEX);
	case APPS_MONITOR_GET_DEV_RTT:
		return report_dev_rtt();
	case APPS_POWER_MONITOR_MSG_DL_CTRL: {
		const struct app_dl_ctl_msg *m;

		if (nla_len(nla) < (int)sizeof(*m))
			return -EINVAL;
		m = nla_data(nla);
		if (m->msg_len != sizeof(*m))
			return -EINVAL;
		if (m->start_flag)
			power_monitor_start();
		else
			power_monitor_stop();
		return 0;
	}
	case APPS_POWER_MONITOR_MSG_DL_RPT_CTRL:
		send_power_report();
		read_lock_bh(&s_power_lock);
		if (!s_unloading && s_app_monitor_enable)
			mod_timer(&s_power_timer,
				  jiffies + REPORT_PERIOD_SEC * HZ);
		read_unlock_bh(&s_power_lock);
		return 0;
	default:
		return -EINVAL;
	}
}

static const struct genl_ops s_apps_genl_ops[] = {
	{
		.cmd = APPS_MONITOR_CMD_DOWNLINK,
		.flags = 0,
		.doit = apps_nl_handle,
	},
};

static struct genl_family s_apps_genl_family = {
	.name = APPS_MONITOR_FAMILY,
	.version = APPS_MONITOR_FAMILY_VERSION,
	.module = THIS_MODULE,
	.maxattr = APPS_MONITOR_MSG_MAX,
	.ops = s_apps_genl_ops,
	.n_ops = ARRAY_SIZE(s_apps_genl_ops),
	.resv_start_op = APPS_MONITOR_CMD_MAX + 1,
};

static int proc_power_start(struct ctl_table *ctl, int write,
			    void *buffer, size_t *lenp, loff_t *ppos)
{
	int ret = proc_dointvec(ctl, write, buffer, lenp, ppos);

	if (write && !ret) {
		if (s_app_monitor_start)
			power_monitor_start();
		else
			power_monitor_stop();
	}
	return ret;
}

static int proc_power_report(struct ctl_table *ctl, int write,
			     void *buffer, size_t *lenp, loff_t *ppos)
{
	int ret = proc_dointvec(ctl, write, buffer, lenp, ppos);

	if (write && !ret && s_app_report_req)
		send_power_report();
	return ret;
}

static int proc_beat_alarm(struct ctl_table *ctl, int write,
			   void *buffer, size_t *lenp, loff_t *ppos)
{
	int ret = proc_dointvec(ctl, write, buffer, lenp, ppos);

	if (write && !ret && s_beat_alarm_period > 0)
		send_beat_alarm(0, (u32)s_beat_alarm_period);
	return ret;
}

static int proc_push_alarm(struct ctl_table *ctl, int write,
			   void *buffer, size_t *lenp, loff_t *ppos)
{
	int ret = proc_dointvec(ctl, write, buffer, lenp, ppos);

	if (write && !ret && s_push_alarm_period > 0)
		send_push_alarm(0, (u32)s_push_alarm_period);
	return ret;
}

static int proc_rtt_enable(struct ctl_table *ctl, int write,
			   void *buffer, size_t *lenp, loff_t *ppos)
{
	int ret = proc_dointvec(ctl, write, buffer, lenp, ppos);

	/* A disabled timer stops rearming; the listener can still be live. */
	if (write && !ret && !timer_pending(&s_rtt_timer))
		arm_rtt_timer();
	return ret;
}

static struct ctl_table s_apps_sysctl_table[] = {
	{
		.procname = "apps_monitor_debug",
		.data = &s_apps_debug,
		.maxlen = sizeof(s_apps_debug),
		.mode = 0644,
		.proc_handler = proc_dointvec,
	},
	{
		.procname = "rrt_period_report_enable",
		.data = &s_rtt_report_enable,
		.maxlen = sizeof(s_rtt_report_enable),
		.mode = 0644,
		.proc_handler = proc_rtt_enable,
	},
	{}
};

static struct ctl_table s_power_sysctl_table[] = {
	{
		.procname = "app_monitor_start",
		.data = &s_app_monitor_start,
		.maxlen = sizeof(s_app_monitor_start),
		.mode = 0644,
		.proc_handler = proc_power_start,
	},
	{
		.procname = "app_report_request",
		.data = &s_app_report_req,
		.maxlen = sizeof(s_app_report_req),
		.mode = 0644,
		.proc_handler = proc_power_report,
	},
	{
		.procname = "app_beat_alarn_period",
		.data = &s_beat_alarm_period,
		.maxlen = sizeof(s_beat_alarm_period),
		.mode = 0644,
		.proc_handler = proc_beat_alarm,
	},
	{
		.procname = "app_push_alarn_period",
		.data = &s_push_alarm_period,
		.maxlen = sizeof(s_push_alarm_period),
		.mode = 0644,
		.proc_handler = proc_push_alarm,
	},
	{}
};

int oplus_apps_monitor_init(void)
{
	int i, ret;

	for (i = 0; i < APP_HASH_SIZE; i++)
		INIT_LIST_HEAD(&s_power_hash[i]);
	reset_apps_table_locked();
	timer_setup(&s_rtt_timer, rtt_timer_cb, TIMER_DEFERRABLE);
	timer_setup(&s_power_timer, power_timer_cb, TIMER_DEFERRABLE);

	s_apps_sysctl_hdr = register_net_sysctl(&init_net,
						"net/oplus_apps_monitor",
						s_apps_sysctl_table);
	if (!s_apps_sysctl_hdr)
		return -ENOMEM;

	s_power_sysctl_hdr = register_net_sysctl(&init_net,
						 "net/oplus_app_power_monitor",
						 s_power_sysctl_table);
	if (!s_power_sysctl_hdr) {
		ret = -ENOMEM;
		goto err_apps_ctl;
	}

	ret = nf_register_net_hooks(&init_net, s_apps_nf_ops,
				    ARRAY_SIZE(s_apps_nf_ops));
	if (ret)
		goto err_power_ctl;

	ret = genl_register_family(&s_apps_genl_family);
	if (ret)
		goto err_nf;

	return 0;

err_nf:
	nf_unregister_net_hooks(&init_net, s_apps_nf_ops,
				ARRAY_SIZE(s_apps_nf_ops));
	synchronize_net();
err_power_ctl:
	unregister_net_sysctl_table(s_power_sysctl_hdr);
	s_power_sysctl_hdr = NULL;
	/* The sysctl can start monitoring before NF/genl registration. */
	power_monitor_stop();
err_apps_ctl:
	unregister_net_sysctl_table(s_apps_sysctl_hdr);
	s_apps_sysctl_hdr = NULL;
	return ret;
}

void oplus_apps_monitor_fini(void)
{
	if (s_power_sysctl_hdr) {
		unregister_net_sysctl_table(s_power_sysctl_hdr);
		s_power_sysctl_hdr = NULL;
	}
	if (s_apps_sysctl_hdr) {
		unregister_net_sysctl_table(s_apps_sysctl_hdr);
		s_apps_sysctl_hdr = NULL;
	}
	nf_unregister_net_hooks(&init_net, s_apps_nf_ops,
				ARRAY_SIZE(s_apps_nf_ops));
	synchronize_net();

	WRITE_ONCE(s_rtt_report_enable, 0);
	write_lock_bh(&s_power_lock);
	WRITE_ONCE(s_unloading, true);
	WRITE_ONCE(s_app_monitor_enable, 0);
	free_power_nodes_locked();
	write_unlock_bh(&s_power_lock);

	timer_shutdown_sync(&s_rtt_timer);
	timer_shutdown_sync(&s_power_timer);
	genl_unregister_family(&s_apps_genl_family);
}
