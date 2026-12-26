// SPDX-License-Identifier: GPL-2.0-only
/*
 * Marble: OPlus HANS freezer notifications for Android 6.6.
 * Protocol and event semantics from vendor/oplus/kernel/hans,
 * Copyright (C) 2008-2019 OPLUS Mobile Comm Corp., Ltd.
 *
 * HANS userspace owns policy. Never alter a binder result, a signal, a
 * packet verdict or a task's freezer state here.
 */
#include <linux/capability.h>
#include <linux/cgroup.h>
#include <linux/cred.h>
#include <linux/uidgid.h>
#include <linux/freezer.h>
#include <linux/hashtable.h>
#include <linux/kfifo.h>
#include <linux/marble_sa.h>
#include <linux/module.h>
#include <linux/netfilter_ipv4.h>
#include <linux/netfilter_ipv6.h>
#include <linux/netlink.h>
#include <linux/sched/signal.h>
#include <linux/uaccess.h>
#include <linux/workqueue.h>
#include <net/genetlink.h>
#include <net/ip.h>
#include <net/ipv6.h>
#include <net/sock.h>
#include <net/tcp.h>
#include <net/udp.h>
#include <uapi/linux/android/binder.h>
#include <trace/hooks/binder.h>
#include <trace/hooks/signal.h>
#include "../../../drivers/android/binder_internal.h"

#define HANS_CMD_GENL			1
#define HANS_ATTR_MSG_GENL		1
#define NETLINK_PORT_HANS		0x15356
#define CPUCTL_VERSION			2
#define CHECK_KERN_SUPPORT_CGRPV2	(-8000)
#define SKIP_TRANS_BINDER_REPLY		(-9000)
#define UNSKIP_TRANS_BINDER_REPLY	(-9001)
#define HANS_USE_CGRPV2			(-99)
#define HANS_TRANS_BINDER_REPLY		(-100)
#define HANS_TRANS_BINDER_TRANSACTION	(-200)
#define HANS_APP_UID			10000
#define HANS_SYSTEM_UID			1000
#define HANS_SYSTEM_MAX			2000
#define HANS_RPC_SIZE			140
#define HANS_MAX_WATCHES		1024
#define HANS_STACK_TIMEOUT_MS		(30 * 60 * MSEC_PER_SEC)

enum hans_type {
	ASYNC_BINDER, SYNC_BINDER, FROZEN_TRANS, SIGNAL, PKG,
	SYNC_BINDER_CPUCTL, SIGNAL_CPUCTL, CPUCTL_TRANS, LOOP_BACK,
};

enum hans_pkg_cmd { ADD_ONE_UID, DEL_ONE_UID, DEL_ALL_UID };

/* ofreezer 1.0 ends before persistent. No native pointers or long fields. */
struct hans_message {
	s32 type;
	s32 port;
	s32 caller_uid;
	s32 caller_pid;
	s32 target_pid;
	s32 target_uid;
	s32 pkg_cmd;
	s32 code;
	char rpc_name[HANS_RPC_SIZE];
	s32 persistent;
};

static_assert(offsetof(struct hans_message, persistent) == 172);
static_assert(sizeof(struct hans_message) == 176);

static struct genl_family hans_family;
static void hans_disconnect(void);
static int hans_cgroup_info(void);
static DEFINE_MUTEX(hans_session_lock);
static struct sock *hans_peer;
static u32 hans_portid;
static bool hans_stopping;
static int hans_skip_trans_binder_reply;

/* No socket operations under allocator, signal or Binder locks. */
static DEFINE_KFIFO(hans_events, struct hans_message, 128);
static DEFINE_SPINLOCK(hans_event_lock);

static int hans_send(const struct hans_message *msg)
{
	struct sk_buff *skb;
	void *hdr;

	lockdep_assert_held(&hans_session_lock);
	if (!hans_peer || sock_flag(hans_peer, SOCK_DEAD))
		return -ENOTCONN;
	skb = genlmsg_new(nla_total_size(sizeof(*msg)), GFP_KERNEL);
	if (!skb)
		return -ENOMEM;
	hdr = genlmsg_put(skb, hans_portid, 0, &hans_family, 0, HANS_CMD_GENL);
	if (!hdr || nla_put(skb, HANS_ATTR_MSG_GENL, sizeof(*msg), msg)) {
		nlmsg_free(skb);
		return -EMSGSIZE;
	}
	genlmsg_end(skb, hdr);
	return genlmsg_unicast(&init_net, skb, hans_portid);
}

static void hans_drain(struct work_struct *work)
{
	struct hans_message msg;
	unsigned long flags;
	bool found;

	do {
		mutex_lock(&hans_session_lock);
		spin_lock_irqsave(&hans_event_lock, flags);
		found = kfifo_get(&hans_events, &msg);
		spin_unlock_irqrestore(&hans_event_lock, flags);
		if (found) {
			int send_ret = hans_send(&msg);

			if (send_ret == -ECONNREFUSED) {
				hans_disconnect();
				mutex_unlock(&hans_session_lock);
				break;
			}
			if (send_ret)
				pr_warn_ratelimited("oplus_hans: event delivery failed (%d)\n",
						    send_ret);
		}
		mutex_unlock(&hans_session_lock);
		cond_resched();
	} while (found);
}
static DECLARE_WORK(hans_work, hans_drain);

static int hans_queue(u32 portid, const struct hans_message *msg)
{
	unsigned long flags;
	int ret = 0;

	spin_lock_irqsave(&hans_event_lock, flags);
	if (!portid || portid != hans_portid)
		ret = -ENOTCONN;
	else if (!kfifo_put(&hans_events, *msg))
		ret = -ENOBUFS;
	spin_unlock_irqrestore(&hans_event_lock, flags);
	if (!ret)
		schedule_work(&hans_work);
	else if (ret == -ENOBUFS)
		pr_warn_ratelimited("oplus_hans: event queue full\n");
	return ret;
}

static struct hans_message hans_msg(int type, int uid, const char *name, int code)
{
	struct hans_message msg = {
		.type = type, .port = NETLINK_PORT_HANS, .pkg_cmd = -1,
		.caller_pid = -1, .caller_uid = -1, .target_pid = -1,
		.target_uid = uid, .code = code,
	};

	strscpy(msg.rpc_name, name, sizeof(msg.rpc_name));
	return msg;
}

static inline uid_t hans_task_uid(struct task_struct *p)
{
	uid_t uid;

	rcu_read_lock();
	uid = __kuid_val(task_uid(p));
	rcu_read_unlock();
	return uid;
}

static void hans_report(u32 portid, int type, struct task_struct *from,
			struct task_struct *to, const char *name, int code)
{
	struct hans_message msg = hans_msg(type, hans_task_uid(to), name, code);

	msg.caller_uid = hans_task_uid(from);
	msg.caller_pid = task_tgid_nr(from);
	msg.target_pid = task_tgid_nr(to);
	hans_queue(portid, &msg);
}

static bool hans_task_frozen_flags(struct task_struct *task)
{
	return cgroup_task_frozen(task) ||
	       (READ_ONCE(task->jobctl) & JOBCTL_TRAP_FREEZE) ||
	       (READ_ONCE(task->__state) & TASK_FROZEN) ||
	       freezing(task);
}

static bool hans_frozen(struct task_struct *task)
{
	struct task_struct *leader;
	bool frozen;

	/* Unified hierarchy, transition to frozen, and legacy freezer. */
	if (hans_task_frozen_flags(task))
		return true;

	/* Match donor is_frozen_tg(): check the thread-group leader as well. */
	rcu_read_lock();
	leader = READ_ONCE(task->group_leader);
	frozen = !leader || (leader != task && hans_task_frozen_flags(leader));
	rcu_read_unlock();
	return frozen;
}

static const char *hans_protected_reason(struct task_struct *task)
{
	struct walt_task_struct *wts;
	struct pid *tgid, *top, *aud;
	const char *reason = NULL;

	if (!task)
		return NULL;
	tgid = task_tgid(task);
	rcu_read_lock();
	top = rcu_dereference(marble_sa.top);
	if (top && tgid == top) {
		reason = "FROZEN_TRANS_FG_PROTECT";
	} else if (READ_ONCE(marble_sa.audio_status)) {
		aud = rcu_dereference(marble_sa.audio);
		if (aud && tgid == aud)
			reason = "FROZEN_TRANS_AUDIO_PROTECT";
	}
	rcu_read_unlock();
	if (reason)
		return reason;
	wts = marble_sa_wts(task);
	if (marble_sa_current(wts) && (READ_ONCE(wts->sa_im) & MSA_AUDIO))
		return "FROZEN_TRANS_AUDIO_PROTECT";
	return NULL;
}

/*
 * Parcel::writeInterfaceToken puts a String16 length at byte 12 and its
 * contents at byte 16. This is an untrusted, best-effort label, not the
 * identity of the caller. Never forward arbitrary parcel bytes on failure.
 */
static void hans_rpc_name(const struct binder_transaction_data *tr, char *name)
{
	struct {
		__le32 header[3];
		__le32 length;
		__le16 token[HANS_RPC_SIZE];
	} parcel;
	size_t size = min_t(size_t, tr->data_size, sizeof(parcel));
	unsigned int i, len;

	if (size < offsetof(typeof(parcel), token) ||
	    copy_from_user_nofault(&parcel, u64_to_user_ptr(tr->data.ptr.buffer), size))
		return;
	len = le32_to_cpu(parcel.length);
	if (!len || len >= HANS_RPC_SIZE || size < 16 + (len + 1) * 2 || parcel.token[len])
		return;
	for (i = 0; i < len; i++) {
		u16 c = le16_to_cpu(parcel.token[i]);

		if (c < 0x21 || c > 0x7e) {
			name[0] = '\0';
			return;
		}
		name[i] = c;
	}
	name[len] = '\0';
}

static void hans_transaction(void *unused, struct task_struct *from,
			     struct task_struct *to,
			     const struct binder_transaction_data *tr,
			     bool reply, u32 result)
{
	u32 portid = READ_ONCE(hans_portid);
	char name[HANS_RPC_SIZE] = {};
	uid_t uid;

	if (!portid || !from || !to || from == to)
		return;
	uid = hans_task_uid(to);
	/*
	 * CFS bandwidth CPUCTL wakeup must run BEFORE the frozen early-return,
	 * because CPU-throttled apps are not in a frozen cgroup.
	 */
	if (IS_ENABLED(CONFIG_CFS_BANDWIDTH) && !reply && !(tr->flags & TF_ONE_WAY) &&
	    (uid >= HANS_APP_UID || uid == HANS_SYSTEM_UID) &&
	    hans_task_uid(from) != uid &&
	    marble_sa_task_in_cpugrp(to)) {
		hans_report(portid, SYNC_BINDER_CPUCTL, from, to,
			    "SYNC_BINDER_CPUCTL", -1);
	}
	/* Also support ROMs that freeze the cgroup without BINDER_FREEZE. */
	if (result != BR_FROZEN_REPLY && result != BR_TRANSACTION_PENDING_FROZEN &&
	    !hans_frozen(to))
		return;
	if (reply) {
		if (uid >= HANS_APP_UID && hans_task_uid(from) <= HANS_SYSTEM_MAX)
			hans_report(portid, SYNC_BINDER, from, to, "SYNC_BINDER_REPLY", -1);
	} else if (uid >= HANS_APP_UID) {
		if (tr->flags & TF_ONE_WAY) {
			hans_rpc_name(tr, name);
			hans_report(portid, ASYNC_BINDER, from, to, name, tr->code);
		} else {
			hans_report(portid, SYNC_BINDER, from, to, "SYNC_BINDER", -1);
		}
	}
}

static void hans_alloc(void *unused, size_t size, size_t *space, int async,
		       bool *should_fail)
{
	struct binder_alloc *alloc;
	struct binder_proc *proc;
	u32 portid = READ_ONCE(hans_portid);

	if (!portid || !async || (*space >= 100 * SZ_1K &&
				  *space / 3 >= size + sizeof(struct binder_buffer)))
		return;
	/* The allocator is embedded in the pinned target proc in this tree. */
	alloc = container_of(space, struct binder_alloc, free_async_space);
	proc = container_of(alloc, struct binder_proc, alloc);
	if (READ_ONCE(proc->is_frozen) || hans_frozen(proc->tsk))
		hans_report(portid, ASYNC_BINDER, current, proc->tsk, "free_buffer_full", -1);
}

static void hans_signal(void *unused, int sig, struct task_struct *from,
			struct task_struct *to)
{
	u32 portid = READ_ONCE(hans_portid);
	bool common_sig;

	if (!portid || !from || !to)
		return;
	common_sig = (sig == SIGKILL || sig == SIGTERM || sig == SIGABRT || sig == SIGQUIT || sig == SIGCONT);
	if (common_sig && hans_frozen(to)) {
		hans_report(portid, SIGNAL, from, to, "signal", sig);
		return;
	}
	/* Donor HANS uses type=SIGNAL for CPUCTL wakeup signals too (incl. SIGIO). */
	if (IS_ENABLED(CONFIG_CFS_BANDWIDTH) && (common_sig || sig == SIGIO) &&
	    marble_sa_task_in_cpugrp(to))
		hans_report(portid, SIGNAL, from, to, "signal", sig);
}

/* binder_preset publishes the two static Binder globals, not a proc ref. */
static struct hlist_head *hans_procs;
static struct mutex *hans_procs_lock;

static void hans_preset(void *unused, struct hlist_head *head, struct mutex *lock,
			struct binder_proc *proc)
{
	WRITE_ONCE(hans_procs, head);
	smp_store_release(&hans_procs_lock, lock);
}

/*
 * The list or stack is pinned by proc->inner_lock. Use the immutable sender
 * snapshot instead of chasing t->from into a different process during exit.
 */
static bool hans_incoming(struct binder_transaction *t, struct binder_thread *stack,
			  struct hans_message *msg, bool detail, int pid)
{
	bool need_reply;

	if (t->flags & TF_ONE_WAY)
		return false;
	if (stack) {
		bool incoming;

		spin_lock(&t->lock);
		incoming = t->to_thread == stack;
		spin_unlock(&t->lock);
		if (!incoming || ktime_ms_delta(ktime_get(), t->start_time) >= HANS_STACK_TIMEOUT_MS)
			return false;
	}
	need_reply = t->need_reply != 0;
	if (READ_ONCE(hans_skip_trans_binder_reply) && !need_reply)
		return false;
	if (detail) {
		if (__kuid_val(t->sender_euid) == msg->target_uid)
			return false;
		msg->caller_uid = __kuid_val(t->sender_euid);
		msg->caller_pid = t->from_pid;
		msg->target_pid = pid;
	}
	msg->code = need_reply ? HANS_TRANS_BINDER_TRANSACTION : HANS_TRANS_BINDER_REPLY;
	return true;
}

static bool hans_todo(struct list_head *todo, struct hans_message *msg, bool detail, int pid)
{
	struct binder_work *w;

	list_for_each_entry(w, todo, entry) {
		if (w->type == BINDER_WORK_TRANSACTION &&
		    hans_incoming(container_of(w, struct binder_transaction, work),
				  NULL, msg, detail, pid))
			return true;
	}
	return false;
}

static const char *hans_pending(struct binder_proc *proc, struct hans_message *msg, bool detail)
{
	struct list_head *fg_todo;
	struct rb_node *n;

	lockdep_assert_held(&proc->inner_lock);
	for (n = rb_first(&proc->threads); n; n = rb_next(n)) {
		struct binder_thread *thread = rb_entry(n, struct binder_thread, rb_node);
		struct binder_transaction *t;
		int depth = 0;

		if (hans_todo(&thread->todo, msg, detail, proc->pid))
			return detail ? "FROZEN_TRANS_THREAD1" : "FROZEN_TRANS_THREAD";
		for (t = thread->transaction_stack; t && depth < 64; depth++) {
			struct binder_transaction *next = NULL;

			if (hans_incoming(t, thread, msg, detail, proc->pid))
				return "FROZEN_TRANS_STACK";
			spin_lock(&t->lock);
			if (t->to_thread == thread)
				next = t->to_parent;
			else if (t->from == thread)
				next = t->from_parent;
			spin_unlock(&t->lock);
			if (next == t)
				break;
			t = next;
		}
	}
	if (hans_todo(&proc->todo, msg, detail, proc->pid))
		return detail ? "FROZEN_TRANS_PROC2" : "FROZEN_TRANS_PROC";
	rcu_read_lock();
	fg_todo = marble_binder_fg_list_head(proc);
	if (fg_todo && hans_todo(fg_todo, msg, detail, proc->pid)) {
		rcu_read_unlock();
		return detail ? "FROZEN_TRANS_FG_PROC2" : "FROZEN_TRANS_FG_PROC";
	}
	rcu_read_unlock();
	return NULL;
}

static int hans_check(const struct hans_message *req)
{
	struct mutex *lock;
	struct binder_proc *proc;
	int ret = 0;

	if (req->target_uid == CHECK_KERN_SUPPORT_CGRPV2)
		return hans_cgroup_info();
	if (req->target_uid == SKIP_TRANS_BINDER_REPLY) {
		WRITE_ONCE(hans_skip_trans_binder_reply, 1);
		return 0;
	}
	if (req->target_uid == UNSKIP_TRANS_BINDER_REPLY) {
		WRITE_ONCE(hans_skip_trans_binder_reply, 0);
		return 0;
	}
	if (req->target_uid < 0)
		return -EINVAL;
	lock = smp_load_acquire(&hans_procs_lock);
	if (!lock)
		return -EAGAIN;
	mutex_lock(lock);
	hlist_for_each_entry(proc, READ_ONCE(hans_procs), proc_node) {
		struct hans_message msg;
		const char *name;

		if (hans_task_uid(proc->tsk) != req->target_uid)
			continue;
		msg = hans_msg(req->type, req->target_uid, "", 1);
		name = hans_protected_reason(proc->tsk);
		if (!name) {
			spin_lock(&proc->inner_lock);
			name = hans_pending(proc, &msg, req->persistent == 2);
			spin_unlock(&proc->inner_lock);
		} else {
			msg.target_pid = proc->pid;
		}
		if (name) {
			strscpy(msg.rpc_name, name, sizeof(msg.rpc_name));
			ret = hans_queue(READ_ONCE(hans_portid), &msg);
			if (ret)
				break;
		}
	}
	mutex_unlock(lock);
	return ret;
}

/* PKG: one-shot TCP wakeups plus a one-second persistent payload history. */
struct hans_watch {
	struct hlist_node node;
	uid_t uid;
	bool armed;
	bool persistent;
	u64 last_payload;
};

static DEFINE_HASHTABLE(hans_watches, 6);
static DEFINE_SPINLOCK(hans_watch_lock);
static unsigned int hans_nr_watches;

static struct hans_watch *hans_lookup(uid_t uid)
{
	struct hans_watch *watch;

	hash_for_each_possible(hans_watches, watch, node, uid)
		if (watch->uid == uid)
			return watch;
	return NULL;
}

static void hans_remove(struct hans_watch *watch)
{
	hash_del(&watch->node);
	WRITE_ONCE(hans_nr_watches, hans_nr_watches - 1);
	kfree(watch);
}

static void hans_clear(void)
{
	struct hans_watch *watch;
	struct hlist_node *tmp;
	int bkt;

	spin_lock_bh(&hans_watch_lock);
	hash_for_each_safe(hans_watches, bkt, tmp, watch, node)
		hans_remove(watch);
	spin_unlock_bh(&hans_watch_lock);
}

static int hans_package(const struct hans_message *req)
{
	struct hans_watch *watch, *new = NULL;
	int uid = req->target_uid;
	int ret = 0;

	if (req->pkg_cmd == DEL_ALL_UID) {
		hans_clear();
		return 0;
	}
	if (uid < HANS_APP_UID)
		return -EINVAL;
	if (req->pkg_cmd == ADD_ONE_UID) {
		if (req->persistent < 0 || req->persistent > 2)
			return -EINVAL;
		if (req->persistent != 2)
			new = kzalloc(sizeof(*new), GFP_KERNEL);
	} else if (req->pkg_cmd != DEL_ONE_UID) {
		return -EINVAL;
	}
	spin_lock_bh(&hans_watch_lock);
	watch = hans_lookup(uid);
	if (!watch) {
		if (req->pkg_cmd == DEL_ONE_UID || req->persistent == 2)
			goto out;
		if (!new || hans_nr_watches >= HANS_MAX_WATCHES) {
			ret = new ? -ENOSPC : -ENOMEM;
			goto out;
		}
		watch = new;
		new = NULL;
		watch->uid = uid;
		hash_add(hans_watches, &watch->node, uid);
		WRITE_ONCE(hans_nr_watches, hans_nr_watches + 1);
	}
	if (req->pkg_cmd == DEL_ONE_UID) {
		watch->armed = false;
	} else if (req->persistent == 2) {
		watch->persistent = false;
		watch->last_payload = 0;
	} else if (req->persistent == 1) {
		watch->persistent = true;
	} else if (watch->last_payload && ktime_get_ns() - watch->last_payload < NSEC_PER_SEC) {
		struct hans_message msg = hans_msg(PKG, uid, "PKG", -1);

		msg.caller_uid = uid;
		ret = hans_queue(hans_portid, &msg);
		watch->armed = !!ret;
	} else {
		watch->armed = true;
	}
	if (!watch->armed && !watch->persistent)
		hans_remove(watch);
out:
	spin_unlock_bh(&hans_watch_lock);
	kfree(new);
	return ret;
}

static unsigned int hans_input(void *unused, struct sk_buff *skb,
			       const struct nf_hook_state *state)
{
	u32 portid = READ_ONCE(hans_portid);
	struct hans_watch *watch;
	int offset = skb_network_offset(skb);
	unsigned short frag_off = 0;
	unsigned int l4_hdr_len;
	bool has_payload = false;
	struct sock *sk;
	u8 proto;
	uid_t uid;

	if (!portid || !READ_ONCE(hans_nr_watches) || offset < 0)
		return NF_ACCEPT;
	sk = skb_to_full_sk(skb);
	if (!sk || !sk_fullsock(sk))
		return NF_ACCEPT;
	proto = READ_ONCE(sk->sk_protocol);
	if (proto != IPPROTO_TCP && proto != IPPROTO_UDP)
		return NF_ACCEPT;
	uid = __kuid_val(sock_i_uid(sk));
	if (uid < HANS_APP_UID)
		return NF_ACCEPT;
	if (state->pf == NFPROTO_IPV4) {
		struct iphdr iph_buf, *ih;

		ih = skb_header_pointer(skb, offset, sizeof(iph_buf), &iph_buf);
		if (!ih || ih->ihl < 5 || ih->protocol != proto ||
		    ip_is_fragment(ih))
			return NF_ACCEPT;
		offset += ih->ihl * 4;
	} else {
		int nexthdr = ipv6_find_hdr(skb, &offset, -1, &frag_off, NULL);

		if (nexthdr != proto || frag_off)
			return NF_ACCEPT;
	}
	if (proto == IPPROTO_TCP) {
		struct tcphdr header, *th;

		th = skb_header_pointer(skb, offset, sizeof(header), &header);
		if (!th || th->doff < 5)
			return NF_ACCEPT;
		l4_hdr_len = (unsigned int)th->doff * 4U;
		if (offset + l4_hdr_len > skb->len)
			return NF_ACCEPT;
		has_payload = (offset + l4_hdr_len < skb->len);
	} else {
		struct udphdr uh_buf, *uh;
		unsigned int ulen;

		uh = skb_header_pointer(skb, offset, sizeof(uh_buf), &uh_buf);
		if (!uh)
			return NF_ACCEPT;
		l4_hdr_len = sizeof(struct udphdr);
		ulen = ntohs(uh->len);
		if (ulen < l4_hdr_len || offset + l4_hdr_len > skb->len)
			return NF_ACCEPT;
		has_payload = (ulen > l4_hdr_len && offset + l4_hdr_len < skb->len);
		/* Ignore zero-length UDP probes when waking frozen apps. */
		if (!has_payload)
			return NF_ACCEPT;
	}
	spin_lock_bh(&hans_watch_lock);
	watch = hans_lookup(uid);
	if (watch && portid == READ_ONCE(hans_portid)) {
		if (watch->persistent && has_payload)
			watch->last_payload = ktime_get_ns();
		if (watch->armed) {
			struct hans_message msg = hans_msg(PKG, uid, "PKG", -1);

			msg.caller_uid = uid;
			if (!hans_queue(portid, &msg)) {
				watch->armed = false;
				if (!watch->persistent)
					hans_remove(watch);
			}
		}
	}
	spin_unlock_bh(&hans_watch_lock);
	return NF_ACCEPT;
}

static const struct nf_hook_ops hans_nf[] = {
	{ .hook = hans_input, .pf = NFPROTO_IPV4, .hooknum = NF_INET_LOCAL_IN,
	  .priority = NF_IP_PRI_SELINUX_LAST + 1 },
#if IS_ENABLED(CONFIG_IPV6)
	{ .hook = hans_input, .pf = NFPROTO_IPV6, .hooknum = NF_INET_LOCAL_IN,
	  .priority = NF_IP6_PRI_SELINUX_LAST + 1 },
#endif
};

static void hans_disconnect(void)
{
	unsigned long flags;

	lockdep_assert_held(&hans_session_lock);
	spin_lock_irqsave(&hans_event_lock, flags);
	WRITE_ONCE(hans_portid, 0);
	kfifo_reset(&hans_events);
	spin_unlock_irqrestore(&hans_event_lock, flags);
	hans_clear();
	if (hans_peer) {
		sock_put(hans_peer);
		hans_peer = NULL;
	}
}

static int hans_release(struct notifier_block *nb, unsigned long event, void *data)
{
	struct netlink_notify *n = data;

	if (event != NETLINK_URELEASE || n->protocol != NETLINK_GENERIC ||
	    n->net != &init_net || n->portid != READ_ONCE(hans_portid))
		return NOTIFY_DONE;
	mutex_lock(&hans_session_lock);
	if (hans_portid == n->portid && hans_peer && sock_flag(hans_peer, SOCK_DEAD))
		hans_disconnect();
	mutex_unlock(&hans_session_lock);
	return NOTIFY_OK;
}

static struct notifier_block hans_notifier = { .notifier_call = hans_release };

static int hans_cgroup_info(void)
{
	struct hans_message msg = hans_msg(PKG, -1, "PKG", HANS_USE_CGRPV2);

	if (!IS_ENABLED(CONFIG_CGROUPS))
		return -EOPNOTSUPP;
	return hans_send(&msg);
}

static int hans_connect(struct sock *sk, u32 portid)
{
	struct hans_message msg = hans_msg(LOOP_BACK, -1, "loop back", CPUCTL_VERSION);
	int ret;

	if (hans_peer && sock_flag(hans_peer, SOCK_DEAD))
		hans_disconnect();
	if (hans_peer && hans_peer != sk)
		return -EBUSY;
	if (!hans_peer) {
		sock_hold(sk);
		hans_peer = sk;
		WRITE_ONCE(hans_portid, portid);
	}
	ret = hans_send(&msg);
	if (!ret)
		ret = hans_cgroup_info();
	if (ret)
		hans_disconnect();
	return ret;
}

static int hans_receive(struct sk_buff *skb, struct genl_info *info)
{
	struct nlattr *attr = info->attrs[HANS_ATTR_MSG_GENL];
	struct sock *sk = NETLINK_CB(skb).sk;
	struct hans_message req = {};
	int ret;

	if (!sk || !info->snd_portid || genl_info_net(info) != &init_net)
		return -EPERM;
	if (!uid_eq(current_uid(), GLOBAL_ROOT_UID) &&
	    !uid_eq(current_uid(), KUIDT_INIT(1000)) &&
	    !capable(CAP_NET_ADMIN))
		return -EPERM;
	if (!attr || nla_len(attr) < offsetof(struct hans_message, persistent) ||
	    nla_len(attr) > sizeof(req) + 1)
		return -EINVAL;
	nla_memcpy(&req, attr, sizeof(req));

	/* Neither nlmsg_pid nor the payload's port is a trusted destination. */
	mutex_lock(&hans_session_lock);
	if (hans_stopping)
		ret = -ESHUTDOWN;
	else if (req.type == LOOP_BACK)
		ret = hans_connect(sk, info->snd_portid);
	else if (hans_peer != sk || hans_portid != info->snd_portid)
		ret = -EPERM;
	else if (req.type == PKG)
		ret = hans_package(&req);
	else if (req.type == FROZEN_TRANS || req.type == CPUCTL_TRANS)
		ret = hans_check(&req);
	else
		ret = -EOPNOTSUPP;
	mutex_unlock(&hans_session_lock);
	return ret;
}

static const struct nla_policy hans_policy[] = {
	[HANS_ATTR_MSG_GENL] = { .type = NLA_BINARY, .len = sizeof(struct hans_message) + 1 },
};

static const struct genl_ops hans_ops[] = {
	{
		.cmd = HANS_CMD_GENL,
		.flags = 0,
		.doit = hans_receive,
	},
};

static struct genl_family hans_family = {
	.name = "oplus_hans",
	.version = 1,
	.resv_start_op = HANS_CMD_GENL + 1,
	.maxattr = HANS_ATTR_MSG_GENL,
	.policy = hans_policy,
	.ops = hans_ops,
	.n_ops = ARRAY_SIZE(hans_ops),
	.module = THIS_MODULE,
};

static int __init hans_init(void)
{
	int ret;

	ret = register_trace_android_vh_binder_preset(hans_preset, NULL);
	if (ret)
		return ret;
	ret = register_trace_android_vh_binder_transaction_result(hans_transaction, NULL);
	if (ret)
		goto preset;
	ret = register_trace_android_vh_binder_alloc_new_buf_locked(hans_alloc, NULL);
	if (ret)
		goto transaction;
	ret = register_trace_android_vh_do_send_sig_info(hans_signal, NULL);
	if (ret)
		goto alloc;
	ret = nf_register_net_hooks(&init_net, hans_nf, ARRAY_SIZE(hans_nf));
	if (ret)
		goto signal;
	ret = netlink_register_notifier(&hans_notifier);
	if (ret)
		goto net;
	ret = genl_register_family(&hans_family);
	if (!ret)
		return 0;
	netlink_unregister_notifier(&hans_notifier);
net:
	nf_unregister_net_hooks(&init_net, hans_nf, ARRAY_SIZE(hans_nf));
	synchronize_net();
signal:
	unregister_trace_android_vh_do_send_sig_info(hans_signal, NULL);
alloc:
	unregister_trace_android_vh_binder_alloc_new_buf_locked(hans_alloc, NULL);
transaction:
	unregister_trace_android_vh_binder_transaction_result(hans_transaction, NULL);
preset:
	unregister_trace_android_vh_binder_preset(hans_preset, NULL);
	tracepoint_synchronize_unregister();
	return ret;
}

static void __exit hans_exit(void)
{
	mutex_lock(&hans_session_lock);
	hans_stopping = true;
	hans_disconnect();
	mutex_unlock(&hans_session_lock);
	genl_unregister_family(&hans_family);
	netlink_unregister_notifier(&hans_notifier);
	nf_unregister_net_hooks(&init_net, hans_nf, ARRAY_SIZE(hans_nf));
	synchronize_net();
	unregister_trace_android_vh_do_send_sig_info(hans_signal, NULL);
	unregister_trace_android_vh_binder_alloc_new_buf_locked(hans_alloc, NULL);
	unregister_trace_android_vh_binder_transaction_result(hans_transaction, NULL);
	unregister_trace_android_vh_binder_preset(hans_preset, NULL);
	tracepoint_synchronize_unregister();
	cancel_work_sync(&hans_work);
}

module_init(hans_init);
module_exit(hans_exit);
MODULE_DESCRIPTION("OPlus HANS Binder and cgroup freezer notifications");
MODULE_LICENSE("GPL v2");
