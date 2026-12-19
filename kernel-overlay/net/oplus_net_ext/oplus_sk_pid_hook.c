// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPlus linkpower socket-port-to-PID tracker using the native 6.6
 * android_vh_tcp_connect vendor hook (zero kprobes, no KABI slot writes).
 */

#include <linux/cred.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/sched.h>
#include <linux/skbuff.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/tracepoint.h>
#include <net/inet_sock.h>
#include <net/sock.h>
#include <trace/hooks/net.h>

#include "oplus_linkpower.h"

#define SYSTEM_UID		1000U
#define SK_PID_ARRAY_LEN	50

struct sk_pid_entry {
	u16 sport;
	u16 pid;
};

static DEFINE_SPINLOCK(s_sk_pid_lock);
static struct sk_pid_entry s_sk_pid_array[SK_PID_ARRAY_LEN];

static void lp_tcp_connect_vh(void *data, struct sk_buff *skb)
{
	struct sock *sk;
	struct inet_sock *inet;
	u16 sport, pid;
	int i;

	if (!skb || !skb->sk)
		return;
	if (__kuid_val(current_uid()) != SYSTEM_UID)
		return;
	sk = sk_to_full_sk(skb->sk);
	if (!sk || !sk_fullsock(sk))
		return;
	inet = inet_sk(sk);
	sport = ntohs(inet->inet_sport);
	pid = (u16)current->tgid;
	if (!sport || !pid)
		return;

	spin_lock_bh(&s_sk_pid_lock);
	for (i = 0; i < SK_PID_ARRAY_LEN; i++) {
		if (!s_sk_pid_array[i].sport && !s_sk_pid_array[i].pid) {
			s_sk_pid_array[i].sport = sport;
			s_sk_pid_array[i].pid = pid;
			break;
		}
		if (s_sk_pid_array[i].sport == sport) {
			s_sk_pid_array[i].pid = pid;
			break;
		}
	}
	spin_unlock_bh(&s_sk_pid_lock);
}

u16 lp_lookup_pid_by_sport(u16 sport)
{
	u16 pid = 0;
	int i;

	if (!sport)
		return 0;
	spin_lock_bh(&s_sk_pid_lock);
	for (i = 0; i < SK_PID_ARRAY_LEN; i++) {
		if (s_sk_pid_array[i].sport == sport) {
			pid = s_sk_pid_array[i].pid;
			break;
		}
	}
	spin_unlock_bh(&s_sk_pid_lock);
	return pid;
}

int lp_sk_pid_hook_nlmsg(const struct nlattr *nla)
{
	struct sk_pid_entry snap[SK_PID_ARRAY_LEN];

	if (nla_type(nla) != NETLINK_REQUEST_SK_PORT_AND_PID)
		return -EINVAL;

	spin_lock_bh(&s_sk_pid_lock);
	memcpy(snap, s_sk_pid_array, sizeof(snap));
	memset(s_sk_pid_array, 0, sizeof(s_sk_pid_array));
	spin_unlock_bh(&s_sk_pid_lock);

	return lp_netlink_send_to_user(NETLINK_RESPONSE_SK_PORT_AND_PID,
				       snap, sizeof(snap));
}

int lp_sk_pid_hook_init(void)
{
	memset(s_sk_pid_array, 0, sizeof(s_sk_pid_array));
	return register_trace_android_vh_tcp_connect(lp_tcp_connect_vh, NULL);
}

void lp_sk_pid_hook_fini(void)
{
	unregister_trace_android_vh_tcp_connect(lp_tcp_connect_vh, NULL);
	tracepoint_synchronize_unregister();
}
