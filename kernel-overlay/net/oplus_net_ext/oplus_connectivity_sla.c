// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPlus Wi-Fi / Cellular dual-link SLA telemetry, packet marking,
 * and generic netlink control adapted for Linux 6.6.165.
 */

#include <linux/atomic.h>
#include <linux/capability.h>
#include <linux/cred.h>
#include <linux/if.h>
#include <linux/ip.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/netfilter.h>
#include <linux/netfilter_ipv4.h>
#include <linux/random.h>
#include <linux/rwlock.h>
#include <linux/skbuff.h>
#include <linux/string.h>
#include <linux/sysctl.h>
#include <linux/tcp.h>
#include <linux/udp.h>
#include <net/genetlink.h>
#include <net/ip.h>
#include <net/netfilter/nf_conntrack.h>
#include <net/netfilter/nf_conntrack_core.h>
#include <net/route.h>
#include <net/sock.h>
#include <net/tcp.h>

#define IFACE_NUM		3
#define IFACE_LEN		16
#define WLAN0_INDEX		0
#define WLAN1_INDEX		1
#define CELL_INDEX		2
#define MAIN_WLAN		WLAN0_INDEX
#define SECOND_WLAN		WLAN1_INDEX

#define GAME_NUM		10
#define WHITE_APP_NUM		64
#define DUAL_STA_APP_NUM	256
#define UID_MASK		100000U

#define MARK_MASK		0x00000FFFU
#define CT_MARK_APP_TYPE_OFFSET	16
#define CT_MARK_APP_TYPE_MASK	0x00FF0000U

#define INIT_APP_TYPE		0
#define UNKNOWN_APP_TYPE	0x0f
#define SLA_APP			11
#define DUAL_STA_APP		12

#define TIMESTAMP_ERROR_THRESHOLD	5

#define OPLUS_SLA_FAMILY		"oplus_sla"
#define OPLUS_SLA_FAMILY_VERSION	1

enum {
	OPLUS_SLA_CMD_UNSPEC			= 1,
	OPLUS_SLA_CMD_SET_ANDROID_PID		= 2,
	OPLUS_SLA_CMD_ENABLE			= 3,
	OPLUS_SLA_CMD_DISABLE			= 4,
	OPLUS_SLA_CMD_IFACE_CHANGED		= 5,
	OPLUS_SLA_CMD_SET_WHITE_LIST_APP	= 6,
	OPLUS_SLA_CMD_SET_DUAL_STA_LIST_APP	= 7,
	OPLUS_SLA_CMD_SET_GAME_LIST_APP		= 8,
	OPLUS_SLA_CMD_SET_VIDEO_LIST_APP	= 9,
	OPLUS_SLA_CMD_CHANGE_GAME_NETWORK	= 10,
	OPLUS_SLA_CMD_CHANGE_VIDEO_APP_NETWORK	= 11,
	OPLUS_SLA_CMD_CHANGE_DNS_NETWORK	= 12,
	OPLUS_SLA_CMD_UPDATE_WEIGHT		= 13,
	OPLUS_SLA_CMD_SET_KERNEL_DEBUG		= 14,
	OPLUS_SLA_CMD_CHANGE_VPN_STATE		= 15,
	OPLUS_SLA_CMD_CHANGE_DEFAULT_NETWORK	= 16,
	OPLUS_SLA_ENABLED_EVENT			= 18,
	OPLUS_SLA_DISABLED_EVENT		= 19,
	OPLUS_SLA_GAME_NETWORK_CHANGED_EVENT	= 20,
	OPLUS_SLA_CMD_SET_DOWNLOAD_LIST_APP	= 21,
	OPLUS_SLA_CMD_SET_DOWNLOAD_WEIGHT	= 22,
	__SLA_MSG_MAX,
};
#define OPLUS_SLA_MSG_MAX (__SLA_MSG_MAX - 1)

enum {
	OPLUS_SLA_UNSPEC,
	OPLUS_SLA_CMD_DOWNLINK,
	OPLUS_SLA_CMD_UPLINK,
	__OPLUS_SLA_CMD_MAX,
};
#define OPLUS_SLA_CMD_MAX (__OPLUS_SLA_CMD_MAX - 1)

enum {
	SLA_SKB_ACCEPT,
	SLA_SKB_CONTINUE,
	SLA_SKB_MARKED,
	SLA_SKB_DROP,
};

enum {
	GAME_UNSPEC = 0,
	GAME_WZRY = 1,
	GAME_CJZC = 2,
};

enum {
	WLAN0_MARK	= (1U << 8),
	WLAN1_MARK	= (1U << 9),
	CELL_MARK	= (1U << 10),
};
#define MAIN_WLAN_MARK		WLAN0_MARK
#define SECOND_WLAN_MARK	WLAN1_MARK

enum {
	SLA_MODE_INIT = 0,
	SLA_MODE_DUAL_WIFI = 1,
	SLA_MODE_WIFI_CELL = 2,
	SLA_MODE_DUAL_WIFI_CELL = 3,
};

struct oplus_dev_info {
	int if_up;
	int weight;
	u32 mark;
	char dev_name[IFACE_LEN];
};

struct dual_sta_weight {
	u32 main_weight;
	u32 second_weight;
};

struct oplus_white_app_info {
	u32 count;
	u32 uid[WHITE_APP_NUM];
};

struct oplus_dual_sta_info {
	u32 count;
	u32 uid[DUAL_STA_APP_NUM];
};

struct oplus_sla_game_info {
	u32 game_type;
	u32 uid;
	u32 mark;
};

static u32 oplus_sla_netlink_pid;
static int oplus_sla_enable_status;
static int oplus_sla_debug;
static int oplus_sla_def_net;
static int sla_work_mode = SLA_MODE_INIT;
static int dns_network = WLAN0_INDEX;
static int video_app_network = WLAN0_INDEX;
static int game_mark;
static int oplus_sla_vpn_connected;
static atomic_t ts_error_count = ATOMIC_INIT(0);

static u32 main_wlan_count;
static u32 second_wlan_count;

static struct dual_sta_weight download_weight = {
	.main_weight = 100,
	.second_weight = 0,
};

static struct oplus_white_app_info white_app_list;
static struct oplus_dual_sta_info dual_wifi_app_list;
static struct oplus_dual_sta_info download_app_list;
static struct oplus_dual_sta_info video_app_list;
static struct oplus_sla_game_info game_info[GAME_NUM];
static struct oplus_dev_info oplus_sla_info[IFACE_NUM];

static DEFINE_RWLOCK(sla_lock);
static DEFINE_RWLOCK(sla_game_lock);
static struct ctl_table_header *oplus_sla_table_hdr;
static struct genl_family oplus_sla_genl_family;

static u32 get_app_type(const struct nf_conn *ct)
{
	return (READ_ONCE(ct->mark) & CT_MARK_APP_TYPE_MASK) >> CT_MARK_APP_TYPE_OFFSET;
}

static void set_app_type(struct nf_conn *ct, u32 type)
{
	u32 old = READ_ONCE(ct->mark);
	u32 val = (type << CT_MARK_APP_TYPE_OFFSET) & CT_MARK_APP_TYPE_MASK;

	do {
	} while (!try_cmpxchg(&ct->mark, &old, (old & ~CT_MARK_APP_TYPE_MASK) | val));
}

static u32 get_ct_mark(const struct nf_conn *ct)
{
	return READ_ONCE(ct->mark) & MARK_MASK;
}

static void set_ct_mark(struct nf_conn *ct, u32 mark)
{
	u32 old = READ_ONCE(ct->mark);
	u32 val = mark & MARK_MASK;

	do {
	} while (!try_cmpxchg(&ct->mark, &old, (old & ~MARK_MASK) | val));
}

static bool is_same_app(u32 a, u32 b)
{
	return (a % UID_MASK) == (b % UID_MASK);
}

static bool get_skb_uid_val(struct sk_buff *skb, u32 *uid_out)
{
	struct sock *sk = skb_to_full_sk(skb);
	kuid_t kuid;

	if (!sk || !sk_fullsock(sk))
		return false;
	kuid = sock_i_uid(sk);
	if (!uid_valid(kuid))
		return false;
	*uid_out = __kuid_val(kuid);
	return true;
}

static bool is_ct_established_or_related(enum ip_conntrack_info ctinfo)
{
	return ctinfo == IP_CT_ESTABLISHED ||
	       ctinfo == IP_CT_ESTABLISHED_REPLY ||
	       ctinfo == IP_CT_RELATED ||
	       ctinfo == IP_CT_RELATED_REPLY;
}

static int oplus_sla_send_to_user(int msg_type, const void *payload, int len)
{
	struct sk_buff *skb;
	void *head;
	u32 pid = READ_ONCE(oplus_sla_netlink_pid);
	int ret;

	if (!pid || !payload || len <= 0)
		return -EINVAL;

	skb = genlmsg_new(nla_total_size(len), GFP_ATOMIC);
	if (!skb)
		return -ENOMEM;
	head = genlmsg_put(skb, pid, 0, &oplus_sla_genl_family, 0,
			   OPLUS_SLA_CMD_UPLINK);
	if (!head || nla_put(skb, msg_type, len, payload)) {
		nlmsg_free(skb);
		return -EMSGSIZE;
	}
	genlmsg_end(skb, head);
	ret = genlmsg_unicast(&init_net, skb, pid);
	return ret < 0 ? ret : 0;
}

static bool dst_is_lan_ip(struct sk_buff *skb)
{
	struct iphdr iph_buf;
	const struct iphdr *iph;
	const u8 *d;
	int nh_off = skb_network_offset(skb);

	if (nh_off < 0)
		return false;
	iph = skb_header_pointer(skb, nh_off,
				 sizeof(iph_buf), &iph_buf);
	if (!iph)
		return false;
	d = (const u8 *)&iph->daddr;
	return d[0] == 10 || (d[0] == 192 && d[1] == 168) ||
	       (d[0] == 172 && d[1] >= 16 && d[1] <= 31);
}

static bool skb_is_dns(struct sk_buff *skb)
{
	struct iphdr iph_buf;
	const struct iphdr *iph;
	__be16 dport_buf;
	const __be16 *dport;
	int nh_off = skb_network_offset(skb);

	if (nh_off < 0)
		return false;
	iph = skb_header_pointer(skb, nh_off, sizeof(iph_buf), &iph_buf);
	if (!iph || iph->ihl < 5)
		return false;
	if (iph->protocol != IPPROTO_TCP && iph->protocol != IPPROTO_UDP)
		return false;
	dport = skb_header_pointer(skb, nh_off + iph->ihl * 4 + 2,
				   sizeof(dport_buf), &dport_buf);
	return dport && ntohs(*dport) == 53;
}

static void init_game_info(void)
{
	int i;

	write_lock_bh(&sla_game_lock);
	for (i = 1; i < GAME_NUM; i++)
		game_info[i].mark = MAIN_WLAN_MARK;
	write_unlock_bh(&sla_game_lock);
}

static bool uid_in_dual_list(const struct oplus_dual_sta_info *list, u32 uid,
			     bool exact)
{
	u32 i, count = min_t(u32, list->count, DUAL_STA_APP_NUM);

	for (i = 0; i < count; i++) {
		if (!list->uid[i])
			continue;
		if (exact ? (uid == list->uid[i]) :
			    is_same_app(uid, list->uid[i]))
			return true;
	}
	return false;
}

static bool is_game_app_skb(struct nf_conn *ct, struct sk_buff *skb)
{
	u32 app_type = get_app_type(ct);
	u32 uid, i;
	bool found = false;

	if (app_type > 0 && app_type < GAME_NUM)
		return true;
	if (app_type != INIT_APP_TYPE)
		return false;
	if (!get_skb_uid_val(skb, &uid))
		return false;

	read_lock_bh(&sla_game_lock);
	for (i = 1; i < GAME_NUM; i++) {
		if (game_info[i].uid && is_same_app(uid, game_info[i].uid)) {
			u32 mark = READ_ONCE(game_mark);

			set_app_type(ct, i);
			set_ct_mark(ct, mark ? mark : game_info[i].mark);
			found = true;
			break;
		}
	}
	read_unlock_bh(&sla_game_lock);
	return found;
}

static void detect_white_list_app_skb(struct nf_conn *ct, struct sk_buff *skb)
{
	u32 mode = READ_ONCE(sla_work_mode);
	u32 app_type = get_app_type(ct);
	u32 uid, i, count;

	if (mode != SLA_MODE_DUAL_WIFI && app_type == DUAL_STA_APP) {
		set_app_type(ct, INIT_APP_TYPE);
		app_type = INIT_APP_TYPE;
	}
	if (app_type != INIT_APP_TYPE || !get_skb_uid_val(skb, &uid))
		return;

	read_lock_bh(&sla_lock);
	count = min_t(u32, white_app_list.count, WHITE_APP_NUM);
	for (i = 0; i < count; i++) {
		if (white_app_list.uid[i] &&
		    is_same_app(uid, white_app_list.uid[i])) {
			set_app_type(ct, SLA_APP);
			read_unlock_bh(&sla_lock);
			return;
		}
	}
	read_unlock_bh(&sla_lock);

	if (mode != SLA_MODE_DUAL_WIFI)
		set_app_type(ct, UNKNOWN_APP_TYPE);
}

static bool is_dual_sta_white_app(struct nf_conn *ct, struct sk_buff *skb,
				  u32 *app_uid)
{
	u32 app_type = get_app_type(ct);
	u32 uid = 0;
	bool matched;

	if (!get_skb_uid_val(skb, &uid))
		return app_type == DUAL_STA_APP;
	*app_uid = uid;
	if (app_type == DUAL_STA_APP)
		return true;
	if (app_type == UNKNOWN_APP_TYPE)
		return false;

	read_lock_bh(&sla_lock);
	matched = uid_in_dual_list(&dual_wifi_app_list, uid, false);
	read_unlock_bh(&sla_lock);
	if (matched) {
		set_app_type(ct, DUAL_STA_APP);
		return true;
	}
	return false;
}

static int mark_game_app_skb(struct nf_conn *ct, struct sk_buff *skb,
			     enum ip_conntrack_info ctinfo)
{
	u32 app_type = get_app_type(ct);
	struct iphdr iph_buf;
	const struct iphdr *iph;
	u32 ct_mark, desired, gmark;
	int nh_off;

	if (app_type == 0 || app_type >= GAME_NUM)
		return SLA_SKB_CONTINUE;
	if (app_type != GAME_WZRY && app_type != GAME_CJZC)
		return SLA_SKB_ACCEPT;

	nh_off = skb_network_offset(skb);
	if (nh_off < 0)
		return SLA_SKB_ACCEPT;
	iph = skb_header_pointer(skb, nh_off,
				 sizeof(iph_buf), &iph_buf);
	if (!iph || (iph->protocol != IPPROTO_UDP &&
		     iph->protocol != IPPROTO_TCP))
		return SLA_SKB_ACCEPT;

	ct_mark = get_ct_mark(ct);
	if (app_type == GAME_CJZC && iph->protocol == IPPROTO_TCP &&
	    is_ct_established_or_related(ctinfo)) {
		if (ct_mark == MAIN_WLAN_MARK)
			return SLA_SKB_ACCEPT;
		if (ct_mark == CELL_MARK) {
			skb->mark = CELL_MARK;
			return SLA_SKB_MARKED;
		}
	}

	gmark = READ_ONCE(game_mark);
	if (gmark) {
		desired = gmark & MARK_MASK;
	} else {
		read_lock_bh(&sla_game_lock);
		desired = game_info[app_type].mark;
		read_unlock_bh(&sla_game_lock);
	}
	skb->mark = desired;

	if (ct_mark && desired && ct_mark != desired) {
		if (!nf_ct_is_dying(ct) && nf_ct_is_confirmed(ct)) {
			nf_ct_kill(ct);
			return SLA_SKB_DROP;
		}
		skb->mark = ct_mark;
		return SLA_SKB_MARKED;
	}
	if (!ct_mark)
		set_ct_mark(ct, desired);
	return SLA_SKB_MARKED;
}

static u32 get_skb_mark_by_weight_locked(void)
{
	u64 total_w = 0, acc = 0;
	u32 r;
	int i;

	for (i = 0; i < IFACE_NUM; i++) {
		if (oplus_sla_info[i].if_up && oplus_sla_info[i].weight > 0)
			total_w += (u32)oplus_sla_info[i].weight;
	}
	if (!total_w)
		return oplus_sla_info[MAIN_WLAN].mark;

	r = get_random_u32_below((u32)min_t(u64, total_w, U32_MAX));
	for (i = 0; i < IFACE_NUM; i++) {
		if (oplus_sla_info[i].if_up && oplus_sla_info[i].weight > 0) {
			acc += (u32)oplus_sla_info[i].weight;
			if (r < acc)
				return oplus_sla_info[i].mark;
		}
	}
	return oplus_sla_info[MAIN_WLAN].mark;
}

static int mark_special_dual_wifi_flow(struct sock *sk, u32 app_uid,
				       struct nf_conn *ct, struct sk_buff *skb)
{
	u32 choose_mark = 0;
	bool is_dl, is_vid;

	read_lock_bh(&sla_lock);
	is_dl = uid_in_dual_list(&download_app_list, app_uid, true);
	is_vid = uid_in_dual_list(&video_app_list, app_uid, false);
	read_unlock_bh(&sla_lock);

	if (is_dl) {
		write_lock_bh(&sla_lock);
		if ((main_wlan_count + second_wlan_count) == 0 ||
		    (u64)main_wlan_count * download_weight.second_weight <
		    (u64)second_wlan_count * download_weight.main_weight) {
			choose_mark = MAIN_WLAN_MARK;
			main_wlan_count++;
		} else {
			choose_mark = SECOND_WLAN_MARK;
			second_wlan_count++;
		}
		write_unlock_bh(&sla_lock);
		skb->mark = choose_mark;
		set_ct_mark(ct, choose_mark);
		if (sk)
			WRITE_ONCE(sk->sk_mark, choose_mark);
		return SLA_SKB_MARKED;
	}
	if (is_vid) {
		int vnet = READ_ONCE(video_app_network);

		if (vnet == MAIN_WLAN)
			choose_mark = MAIN_WLAN_MARK;
		else if (vnet == SECOND_WLAN)
			choose_mark = SECOND_WLAN_MARK;
		if (choose_mark) {
			skb->mark = choose_mark;
			set_ct_mark(ct, choose_mark);
			return SLA_SKB_MARKED;
		}
	}
	return SLA_SKB_CONTINUE;
}

static unsigned int oplus_sla_output_hook(void *priv, struct sk_buff *skb,
					  const struct nf_hook_state *state)
{
	struct nf_conn *ct;
	enum ip_conntrack_info ctinfo;
	u32 mode, app_uid = 0;
	int ret;

	if (!skb || !state || !READ_ONCE(oplus_sla_enable_status) ||
	    READ_ONCE(oplus_sla_vpn_connected))
		return NF_ACCEPT;

	ct = nf_ct_get(skb, &ctinfo);
	if (!ct)
		return NF_ACCEPT;

	if (READ_ONCE(oplus_sla_debug) && ctinfo == IP_CT_NEW) {
		struct dst_entry *dst = skb_dst(skb);
		u32 uid = 0;

		if (get_skb_uid_val(skb, &uid))
			pr_debug("oplus_sla: uid=%u dev=%s mark=0x%x ct=0x%x\n",
				 uid, (dst && dst->dev) ? dst->dev->name : "none",
				 skb->mark, ct->mark);
	}

	is_game_app_skb(ct, skb);
	detect_white_list_app_skb(ct, skb);

	if (READ_ONCE(oplus_sla_def_net) == CELL_INDEX)
		return NF_ACCEPT;

	mode = READ_ONCE(sla_work_mode);
	if (skb_is_dns(skb)) {
		u32 dns_mark = MAIN_WLAN_MARK;
		bool reroute = false;

		if (mode == SLA_MODE_DUAL_WIFI && READ_ONCE(dns_network)) {
			dns_mark = SECOND_WLAN_MARK;
			skb->mark = SECOND_WLAN_MARK;
			reroute = true;
		} else if (mode == SLA_MODE_WIFI_CELL &&
			   READ_ONCE(dns_network)) {
			dns_mark = CELL_MARK;
			skb->mark = CELL_MARK;
		}
		set_ct_mark(ct, dns_mark);
		if (reroute && ip_route_me_harder(state->net, state->sk, skb,
						  RTN_UNSPEC) < 0)
			return NF_DROP;
		return NF_ACCEPT;
	}

	if ((skb->mark & 0x10000U) || dst_is_lan_ip(skb))
		return NF_ACCEPT;

	if (mode == SLA_MODE_WIFI_CELL) {
		u32 app_type = get_app_type(ct);

		if (!((app_type > 0 && app_type < GAME_NUM) ||
		      app_type == SLA_APP))
			return NF_ACCEPT;
		ret = mark_game_app_skb(ct, skb, ctinfo);
		if (ret == SLA_SKB_ACCEPT)
			return NF_ACCEPT;
		if (ret == SLA_SKB_DROP)
			return NF_DROP;
		if (ret == SLA_SKB_MARKED)
			goto reroute;
	} else if (mode == SLA_MODE_DUAL_WIFI) {
		bool is_dual = is_dual_sta_white_app(ct, skb, &app_uid);
		bool is_dl;

		read_lock_bh(&sla_lock);
		is_dl = uid_in_dual_list(&download_app_list, app_uid, true);
		read_unlock_bh(&sla_lock);
		if (!is_dual && !is_dl)
			return NF_ACCEPT;
	}

	if (ctinfo == IP_CT_NEW) {
		struct sock *sk = skb_to_full_sk(skb);

		if (sk && mode == SLA_MODE_DUAL_WIFI &&
		    mark_special_dual_wifi_flow(sk, app_uid, ct, skb) ==
		    SLA_SKB_MARKED)
			goto reroute;
		if (sk) {
			u32 mark;

			read_lock_bh(&sla_lock);
			mark = get_skb_mark_by_weight_locked();
			read_unlock_bh(&sla_lock);
			skb->mark = mark;
			set_ct_mark(ct, mark);
		}
	} else if (is_ct_established_or_related(ctinfo)) {
		skb->mark = get_ct_mark(ct);
	}

	if (skb->mark == MAIN_WLAN_MARK)
		return NF_ACCEPT;

reroute:
	if (ip_route_me_harder(state->net, state->sk, skb, RTN_UNSPEC) < 0)
		return NF_DROP;
	return NF_ACCEPT;
}

static unsigned int oplus_sla_input_hook(void *priv, struct sk_buff *skb,
					 const struct nf_hook_state *state)
{
	struct iphdr iph_buf;
	struct tcphdr th_buf;
	const struct iphdr *iph;
	const struct tcphdr *th;
	struct sock *sk;
	struct tcp_sock *tp;
	__be32 opts[3];
	const __be32 *ptr;
	int nh_off, l4_off;

	if (!skb || !state || !state->net ||
	    !READ_ONCE(oplus_sla_enable_status) ||
	    !READ_ONCE(state->net->ipv4.sysctl_tcp_timestamps))
		return NF_ACCEPT;
	nh_off = skb_network_offset(skb);
	if (nh_off < 0)
		return NF_ACCEPT;
	iph = skb_header_pointer(skb, nh_off, sizeof(iph_buf), &iph_buf);
	if (!iph || iph->ihl < 5 || ip_is_fragment(iph) ||
	    iph->protocol != IPPROTO_TCP)
		return NF_ACCEPT;

	sk = skb_to_full_sk(skb);
	if (!sk || !sk_fullsock(sk) || sk->sk_type != SOCK_STREAM ||
	    sk->sk_protocol != IPPROTO_TCP || sk->sk_state == TCP_TIME_WAIT ||
	    sk->sk_state == TCP_NEW_SYN_RECV)
		return NF_ACCEPT;

	l4_off = nh_off + iph->ihl * 4;
	th = skb_header_pointer(skb, l4_off, sizeof(th_buf), &th_buf);
	if (!th || !th->ack || !th->syn || th->doff < 8)
		return NF_ACCEPT;

	ptr = skb_header_pointer(skb, l4_off + sizeof(th_buf),
				 sizeof(opts), opts);
	if (!ptr)
		return NF_ACCEPT;
	if (ptr[0] != htonl((TCPOPT_NOP << 24) | (TCPOPT_NOP << 16) |
			    (TCPOPT_TIMESTAMP << 8) | TCPOLEN_TIMESTAMP))
		return NF_ACCEPT;
	if (!ptr[2])
		return NF_ACCEPT;

	tp = tcp_sk(sk);
	/*
	 * Never disable netns-wide sysctl_tcp_timestamps from NF_INET_LOCAL_IN
	 * before tcp_v4_rcv() validates sequence numbers; only track telemetry.
	 */
	if (!between(ntohl(ptr[2]) - READ_ONCE(tp->tsoffset),
		     READ_ONCE(tp->retrans_stamp), tcp_time_stamp(tp))) {
		if (atomic_inc_return(&ts_error_count) >=
		    TIMESTAMP_ERROR_THRESHOLD)
			atomic_set(&ts_error_count, 0);
	} else {
		atomic_dec_if_positive(&ts_error_count);
	}
	return NF_ACCEPT;
}

static int sla_set_uid_list_dual(struct oplus_dual_sta_info *dst,
				 const struct nlattr *nla)
{
	const u32 *info;
	u32 count, i;

	if (nla_len(nla) < (int)sizeof(u32))
		return -EINVAL;
	info = nla_data(nla);
	count = info[0];
	if (count > DUAL_STA_APP_NUM)
		return -EINVAL;
	if ((size_t)nla_len(nla) < sizeof(u32) * (count + 1))
		return -EINVAL;

	write_lock_bh(&sla_lock);
	memset(dst, 0, sizeof(*dst));
	dst->count = count;
	for (i = 0; i < count; i++)
		dst->uid[i] = info[i + 1];
	write_unlock_bh(&sla_lock);
	return 0;
}

static int sla_set_white_list(const struct nlattr *nla)
{
	const u32 *info;
	u32 count, i;

	if (nla_len(nla) < (int)sizeof(u32))
		return -EINVAL;
	info = nla_data(nla);
	count = info[0];
	if (count > WHITE_APP_NUM)
		return -EINVAL;
	if ((size_t)nla_len(nla) < sizeof(u32) * (count + 1))
		return -EINVAL;

	write_lock_bh(&sla_lock);
	memset(&white_app_list, 0, sizeof(white_app_list));
	white_app_list.count = count;
	for (i = 0; i < count; i++)
		white_app_list.uid[i] = info[i + 1];
	write_unlock_bh(&sla_lock);
	return 0;
}

static int sla_iface_changed(const struct nlattr *nla)
{
	const int *data;
	const char *ifname;
	size_t name_len;
	int index, up;
	u32 mark = 0;

	if (nla_len(nla) < (int)(2 * sizeof(int) + 1))
		return -EINVAL;
	data = nla_data(nla);
	index = data[0];
	up = data[1];
	if (index < 0 || index >= IFACE_NUM)
		return -EINVAL;

	ifname = (const char *)(data + 2);
	name_len = min_t(size_t, (size_t)nla_len(nla) - 2 * sizeof(int),
			 IFACE_LEN - 1);

	write_lock_bh(&sla_lock);
	if (up) {
		if (index == MAIN_WLAN)
			mark = MAIN_WLAN_MARK;
		else if (index == SECOND_WLAN)
			mark = SECOND_WLAN_MARK;
		else
			mark = CELL_MARK;
		oplus_sla_info[index].if_up = 1;
		oplus_sla_info[index].mark = mark;
		memcpy(oplus_sla_info[index].dev_name, ifname, name_len);
		oplus_sla_info[index].dev_name[name_len] = '\0';
	} else {
		memset(&oplus_sla_info[index], 0, sizeof(struct oplus_dev_info));
	}
	write_unlock_bh(&sla_lock);
	return 0;
}

static int oplus_sla_genl_handle(struct sk_buff *skb, struct genl_info *info)
{
	struct nlattr *nla;
	int rem, val;

	if (!info || !info->genlhdr || !info->snd_portid)
		return -EINVAL;
	if (!uid_eq(current_uid(), GLOBAL_ROOT_UID) &&
	    !uid_eq(current_uid(), KUIDT_INIT(1000)) &&
	    !ns_capable(genl_info_net(info)->user_ns, CAP_NET_ADMIN))
		return -EPERM;
	nla = genlmsg_data(info->genlhdr);
	rem = genlmsg_len(info->genlhdr);
	if (!nla_ok(nla, rem))
		return -EINVAL;

	switch (nla_type(nla)) {
	case OPLUS_SLA_CMD_SET_ANDROID_PID:
		WRITE_ONCE(oplus_sla_netlink_pid, info->snd_portid);
		return 0;
	case OPLUS_SLA_CMD_IFACE_CHANGED:
		return sla_iface_changed(nla);
	case OPLUS_SLA_CMD_ENABLE:
		if (nla_len(nla) < (int)sizeof(int))
			return -EINVAL;
		val = *(const int *)nla_data(nla);
		write_lock_bh(&sla_lock);
		oplus_sla_enable_status = 1;
		sla_work_mode = val;
		write_unlock_bh(&sla_lock);
		oplus_sla_send_to_user(OPLUS_SLA_ENABLED_EVENT,
				       &val, sizeof(val));
		return 0;
	case OPLUS_SLA_CMD_DISABLE: {
		bool send = false;

		if (nla_len(nla) < (int)sizeof(int))
			return -EINVAL;
		val = *(const int *)nla_data(nla);
		init_game_info();
		write_lock_bh(&sla_lock);
		if (oplus_sla_enable_status && val) {
			if (val == sla_work_mode) {
				oplus_sla_enable_status = 0;
				sla_work_mode = SLA_MODE_INIT;
			}
			dns_network = 0;
			video_app_network = 0;
			send = true;
		}
		write_unlock_bh(&sla_lock);
		if (send)
			oplus_sla_send_to_user(OPLUS_SLA_DISABLED_EVENT,
					       &val, sizeof(val));
		return 0;
	}
	case OPLUS_SLA_CMD_SET_WHITE_LIST_APP:
		return sla_set_white_list(nla);
	case OPLUS_SLA_CMD_SET_DUAL_STA_LIST_APP:
		return sla_set_uid_list_dual(&dual_wifi_app_list, nla);
	case OPLUS_SLA_CMD_SET_VIDEO_LIST_APP:
		return sla_set_uid_list_dual(&video_app_list, nla);
	case OPLUS_SLA_CMD_SET_DOWNLOAD_LIST_APP:
		return sla_set_uid_list_dual(&download_app_list, nla);
	case OPLUS_SLA_CMD_SET_GAME_LIST_APP: {
		const u32 *d;

		if (nla_len(nla) < (int)(2 * sizeof(u32)))
			return -EINVAL;
		d = nla_data(nla);
		if (d[0] >= GAME_NUM)
			return -EINVAL;
		write_lock_bh(&sla_game_lock);
		game_info[d[0]].uid = d[1];
		game_info[d[0]].game_type = d[0];
		game_info[d[0]].mark = MAIN_WLAN_MARK;
		write_unlock_bh(&sla_game_lock);
		return 0;
	}
	case OPLUS_SLA_CMD_CHANGE_GAME_NETWORK: {
		const u32 *d;
		int fb[2];

		if (nla_len(nla) < (int)(2 * sizeof(u32)))
			return -EINVAL;
		d = nla_data(nla);
		if (d[0] >= GAME_NUM)
			return -EINVAL;
		write_lock_bh(&sla_game_lock);
		if (d[1] == CELL_INDEX)
			game_info[d[0]].mark = CELL_MARK;
		else if (d[1] == WLAN0_INDEX)
			game_info[d[0]].mark = MAIN_WLAN_MARK;
		write_unlock_bh(&sla_game_lock);
		fb[0] = (int)d[0];
		fb[1] = (int)d[1];
		oplus_sla_send_to_user(OPLUS_SLA_GAME_NETWORK_CHANGED_EVENT,
				       fb, sizeof(fb));
		return 0;
	}
	case OPLUS_SLA_CMD_UPDATE_WEIGHT: {
		const int *w;

		if (nla_len(nla) < (int)(3 * sizeof(int)))
			return -EINVAL;
		w = nla_data(nla);
		write_lock_bh(&sla_lock);
		oplus_sla_info[0].weight = w[0];
		oplus_sla_info[1].weight = w[1];
		oplus_sla_info[2].weight = w[2];
		write_unlock_bh(&sla_lock);
		return 0;
	}
	case OPLUS_SLA_CMD_SET_DOWNLOAD_WEIGHT: {
		const u32 *w;

		if (nla_len(nla) < (int)(2 * sizeof(u32)))
			return -EINVAL;
		w = nla_data(nla);
		write_lock_bh(&sla_lock);
		download_weight.main_weight = w[0];
		download_weight.second_weight = w[1];
		main_wlan_count = 0;
		second_wlan_count = 0;
		write_unlock_bh(&sla_lock);
		return 0;
	}
	case OPLUS_SLA_CMD_CHANGE_DEFAULT_NETWORK:
		if (nla_len(nla) < (int)sizeof(u32))
			return -EINVAL;
		WRITE_ONCE(oplus_sla_def_net, (int)*(const u32 *)nla_data(nla));
		return 0;
	case OPLUS_SLA_CMD_SET_KERNEL_DEBUG:
		if (nla_len(nla) < (int)sizeof(u32))
			return -EINVAL;
		WRITE_ONCE(oplus_sla_debug, (int)*(const u32 *)nla_data(nla));
		return 0;
	case OPLUS_SLA_CMD_CHANGE_VPN_STATE:
		if (nla_len(nla) < (int)sizeof(u32))
			return -EINVAL;
		WRITE_ONCE(oplus_sla_vpn_connected,
			   (int)*(const u32 *)nla_data(nla));
		return 0;
	case OPLUS_SLA_CMD_CHANGE_VIDEO_APP_NETWORK:
		if (nla_len(nla) < (int)sizeof(u32))
			return -EINVAL;
		WRITE_ONCE(video_app_network, (int)*(const u32 *)nla_data(nla));
		return 0;
	case OPLUS_SLA_CMD_CHANGE_DNS_NETWORK:
		if (nla_len(nla) < (int)sizeof(u32))
			return -EINVAL;
		WRITE_ONCE(dns_network, (int)*(const u32 *)nla_data(nla));
		return 0;
	default:
		return -EINVAL;
	}
}

static const struct genl_ops oplus_sla_genl_ops[] = {
	{
		.cmd = OPLUS_SLA_CMD_DOWNLINK,
		.flags = 0,
		.doit = oplus_sla_genl_handle,
	},
};

static struct genl_family oplus_sla_genl_family = {
	.name = OPLUS_SLA_FAMILY,
	.version = OPLUS_SLA_FAMILY_VERSION,
	.module = THIS_MODULE,
	.maxattr = OPLUS_SLA_MSG_MAX,
	.ops = oplus_sla_genl_ops,
	.n_ops = ARRAY_SIZE(oplus_sla_genl_ops),
	.resv_start_op = OPLUS_SLA_CMD_MAX + 1,
};

static struct nf_hook_ops oplus_sla_ops[] __read_mostly = {
	{
		.hook = oplus_sla_output_hook,
		.pf = NFPROTO_IPV4,
		.hooknum = NF_INET_LOCAL_OUT,
		.priority = NF_IP_PRI_CONNTRACK + 1,
	},
	{
		.hook = oplus_sla_input_hook,
		.pf = NFPROTO_IPV4,
		.hooknum = NF_INET_LOCAL_IN,
		.priority = NF_IP_PRI_FILTER + 1,
	},
};

static struct ctl_table oplus_sla_sysctl_table[] = {
	{
		.procname = "oplus_sla_enable",
		.data = &oplus_sla_enable_status,
		.maxlen = sizeof(oplus_sla_enable_status),
		.mode = 0644,
		.proc_handler = proc_dointvec,
	},
	{
		.procname = "oplus_sla_debug",
		.data = &oplus_sla_debug,
		.maxlen = sizeof(oplus_sla_debug),
		.mode = 0644,
		.proc_handler = proc_dointvec,
	},
	{
		.procname = "oplus_sla_vpn_connected",
		.data = &oplus_sla_vpn_connected,
		.maxlen = sizeof(oplus_sla_vpn_connected),
		.mode = 0644,
		.proc_handler = proc_dointvec,
	},
	{
		.procname = "game_mark",
		.data = &game_mark,
		.maxlen = sizeof(game_mark),
		.mode = 0644,
		.proc_handler = proc_dointvec,
	},
	{}
};

static int __init oplus_sla_init(void)
{
	int ret;

	init_game_info();
	oplus_sla_table_hdr = register_net_sysctl(&init_net, "net/oplus_sla",
						  oplus_sla_sysctl_table);
	if (!oplus_sla_table_hdr)
		return -ENOMEM;

	ret = nf_register_net_hooks(&init_net, oplus_sla_ops,
				    ARRAY_SIZE(oplus_sla_ops));
	if (ret)
		goto err_sysctl;

	ret = genl_register_family(&oplus_sla_genl_family);
	if (ret)
		goto err_nf;

	pr_info("oplus_connectivity_sla: initialized\n");
	return 0;

err_nf:
	nf_unregister_net_hooks(&init_net, oplus_sla_ops,
				ARRAY_SIZE(oplus_sla_ops));
	synchronize_net();
err_sysctl:
	unregister_net_sysctl_table(oplus_sla_table_hdr);
	oplus_sla_table_hdr = NULL;
	return ret;
}

static void __exit oplus_sla_exit(void)
{
	genl_unregister_family(&oplus_sla_genl_family);
	nf_unregister_net_hooks(&init_net, oplus_sla_ops,
				ARRAY_SIZE(oplus_sla_ops));
	synchronize_net();
	if (oplus_sla_table_hdr) {
		unregister_net_sysctl_table(oplus_sla_table_hdr);
		oplus_sla_table_hdr = NULL;
	}
	pr_info("oplus_connectivity_sla: exited\n");
}

module_init(oplus_sla_init);
module_exit(oplus_sla_exit);
MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("OPlus Wi-Fi/cellular dual-link SLA telemetry and genl");
