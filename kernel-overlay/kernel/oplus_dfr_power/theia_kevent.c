// SPDX-License-Identifier: GPL-2.0-only
/*
 * Theia Generic Netlink transport ("theia_monitor") for Marble 6.6.165.
 * Strict 6.6 compliance: .module, .resv_start_op, policy + nla_ok/nla_len checks,
 * bounded allocations, and tracked workqueue teardown.
 */
#define pr_fmt(fmt) "theia_kevent: " fmt

#include <linux/atomic.h>
#include <linux/capability.h>
#include <linux/cred.h>
#include <linux/uidgid.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/skbuff.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/workqueue.h>
#include <net/genetlink.h>
#include <net/netlink.h>

#include "theia_internal.h"

#define THEIA_SEND_EVENT_TAG	"CriticalLog"
#define THEIA_SEND_EVENT_ID	"Theia"
#define EVENT_BUF_LEN		256

struct theia_async_event {
	struct work_struct work;
	enum theia_event_id id;
	unsigned int log_info;
	char *extra_info;
};

static DEFINE_MUTEX(theia_nl_mutex);
static u32 theia_kevent_portid;
static struct workqueue_struct *theia_wq;
static atomic_t theia_exiting = ATOMIC_INIT(0);

static const struct nla_policy theia_genl_policy[THEIA_ATTR_TYPE_MAX + 1] = {
	[THEIA_ATTR_TYPE_COMMON_STRING] = { .type = NLA_BINARY, .len = MAX_PAYLOAD_DATASIZE },
	[THEIA_ATTR_TYPE_DCS_MSG] = { .type = NLA_BINARY, .len = MAX_PAYLOAD_DATASIZE },
	[THEIA_ATTR_TYPE_SEND_EVENT] = { .type = NLA_BINARY, .len = MAX_PAYLOAD_DATASIZE },
};

static struct genl_family theia_genl_family;

static int theia_kevent_downlink(struct sk_buff *skb, struct genl_info *info)
{
	struct nlattr *attr = NULL;
	char *pdata;
	int i, attr_len;

	if (!skb || !info)
		return -EINVAL;
	if (!uid_eq(current_uid(), GLOBAL_ROOT_UID) &&
	    !uid_eq(current_uid(), KUIDT_INIT(1000)) &&
	    !capable(CAP_NET_ADMIN))
		return -EPERM;

	for (i = THEIA_ATTR_TYPE_COMMON_STRING; i <= THEIA_ATTR_TYPE_MAX; i++) {
		if (info->attrs[i]) {
			attr = info->attrs[i];
			break;
		}
	}

	if (!attr || !info->nlhdr)
		return -EINVAL;
	if ((const unsigned char *)attr < (const unsigned char *)info->nlhdr ||
	    (size_t)((const unsigned char *)attr - (const unsigned char *)info->nlhdr) > info->nlhdr->nlmsg_len)
		return -EINVAL;
	if (!nla_ok(attr, (int)(info->nlhdr->nlmsg_len -
				((const unsigned char *)attr -
				 (const unsigned char *)info->nlhdr))))
		return -EINVAL;

	attr_len = nla_len(attr);
	if (attr_len <= 0 || attr_len >= MAX_PAYLOAD_DATASIZE)
		return -EINVAL;

	pdata = kzalloc(attr_len + 1, GFP_KERNEL);
	if (!pdata)
		return -ENOMEM;

	memcpy(pdata, nla_data(attr), attr_len);
	pdata[attr_len] = '\0';

	if (!strcmp(pdata, THEIA_KEVENT_MODULE) && info->snd_portid) {
		mutex_lock(&theia_nl_mutex);
		theia_kevent_portid = info->snd_portid;
		mutex_unlock(&theia_nl_mutex);
		pr_info("registered userspace listener portid=%u\n", info->snd_portid);
	}

	kfree(pdata);
	return 0;
}

static const struct genl_ops theia_genl_ops[] = {
	{
		.cmd = THEIA_CMD_DOWNLINK,
		.flags = 0,
		.doit = theia_kevent_downlink,
	},
};

static struct genl_family theia_genl_family = {
	.name = THEIA_FAMILY_NAME,
	.version = THEIA_FAMILY_VERSION,
	.maxattr = THEIA_ATTR_TYPE_MAX,
	.policy = theia_genl_policy,
	.module = THIS_MODULE,
	.ops = theia_genl_ops,
	.n_ops = ARRAY_SIZE(theia_genl_ops),
	.resv_start_op = __THEIA_CMD_MAX,
};

void theia_send_kevent(int type, const char *log_tag,
		       const char *event_id, const char *payload)
{
	struct theia_kevent_packet *pkt;
	struct sk_buff *skb;
	void *head;
	size_t data_len, pkt_len;
	u32 portid;
	int ret;

	if (!payload || !log_tag || !event_id)
		return;
	if (type < THEIA_ATTR_TYPE_COMMON_STRING || type > THEIA_ATTR_TYPE_MAX)
		return;

	data_len = strnlen(payload, MAX_PAYLOAD_DATASIZE - 1) + 1;
	pkt_len = sizeof(*pkt) + data_len;

	mutex_lock(&theia_nl_mutex);
	portid = theia_kevent_portid;
	if (!portid) {
		mutex_unlock(&theia_nl_mutex);
		return;
	}

	pkt = kzalloc(pkt_len, GFP_KERNEL);
	if (!pkt) {
		mutex_unlock(&theia_nl_mutex);
		return;
	}

	pkt->type = type;
	strscpy(pkt->tag, log_tag, sizeof(pkt->tag));
	strscpy(pkt->event_id, event_id, sizeof(pkt->event_id));
	pkt->len = data_len;
	memcpy(pkt->data, payload, data_len - 1);
	pkt->data[data_len - 1] = '\0';

	skb = genlmsg_new(nla_total_size(pkt_len), GFP_KERNEL);
	if (!skb) {
		kfree(pkt);
		mutex_unlock(&theia_nl_mutex);
		return;
	}

	head = genlmsg_put(skb, portid, 0, &theia_genl_family, 0, THEIA_CMD_UPLINK);
	if (!head) {
		nlmsg_free(skb);
		kfree(pkt);
		mutex_unlock(&theia_nl_mutex);
		return;
	}

	ret = nla_put(skb, type, pkt_len, pkt);
	kfree(pkt);
	if (ret) {
		nlmsg_free(skb);
		mutex_unlock(&theia_nl_mutex);
		return;
	}

	genlmsg_end(skb, head);
	ret = genlmsg_unicast(&init_net, skb, portid);
	if (ret)
		pr_debug("genlmsg_unicast failed: %d\n", ret);
	mutex_unlock(&theia_nl_mutex);
}

void theia_send_event(enum theia_event_id id, unsigned int log_info,
		      pid_t pid, const char *extra_info)
{
	char event_buf[EVENT_BUF_LEN];

	snprintf(event_buf, sizeof(event_buf),
		 "event_id: %d. loginfo: %u. pid: %d. extrainfo: %s",
		 id, log_info, pid, extra_info ? extra_info : "null");
	theia_send_kevent(THEIA_ATTR_TYPE_SEND_EVENT,
			  THEIA_SEND_EVENT_TAG, THEIA_SEND_EVENT_ID, event_buf);
}
EXPORT_SYMBOL_GPL(theia_send_event);

static void theia_async_work_fn(struct work_struct *work)
{
	struct theia_async_event *ev = container_of(work, struct theia_async_event, work);

	theia_send_event(ev->id, ev->log_info, 0, ev->extra_info);
	kfree(ev->extra_info);
	kfree(ev);
}

static DEFINE_SPINLOCK(theia_wq_lock);

int theia_send_event_atomic(enum theia_event_id id, unsigned int log_info,
			    const char *extra_info)
{
	struct theia_async_event *ev;
	unsigned long flags;
	bool queued = false;
	int err = -ENODEV;

	if (atomic_read(&theia_exiting) || !READ_ONCE(theia_wq))
		return -ENODEV;

	ev = kzalloc(sizeof(*ev), GFP_ATOMIC);
	if (!ev)
		return -ENOMEM;

	ev->id = id;
	ev->log_info = log_info;
	if (extra_info) {
		ev->extra_info = kstrdup(extra_info, GFP_ATOMIC);
		if (!ev->extra_info) {
			kfree(ev);
			return -ENOMEM;
		}
	}
	INIT_WORK(&ev->work, theia_async_work_fn);
	spin_lock_irqsave(&theia_wq_lock, flags);
	if (!atomic_read(&theia_exiting) && theia_wq) {
		queued = queue_work(theia_wq, &ev->work);
		err = queued ? 0 : -EBUSY;
	}
	spin_unlock_irqrestore(&theia_wq_lock, flags);
	if (!queued) {
		kfree(ev->extra_info);
		kfree(ev);
		return err;
	}
	return 0;
}
EXPORT_SYMBOL_GPL(theia_send_event_atomic);

int theia_kevent_init(void)
{
	struct workqueue_struct *wq;
	unsigned long flags;
	int ret;

	wq = alloc_workqueue("theia_kevent_wq", WQ_UNBOUND | WQ_MEM_RECLAIM, 1);
	if (!wq)
		return -ENOMEM;

	spin_lock_irqsave(&theia_wq_lock, flags);
	atomic_set(&theia_exiting, 0);
	theia_wq = wq;
	spin_unlock_irqrestore(&theia_wq_lock, flags);

	ret = genl_register_family(&theia_genl_family);
	if (ret) {
		spin_lock_irqsave(&theia_wq_lock, flags);
		atomic_set(&theia_exiting, 1);
		theia_wq = NULL;
		spin_unlock_irqrestore(&theia_wq_lock, flags);
		destroy_workqueue(wq);
		pr_err("genl_register_family failed: %d\n", ret);
		return ret;
	}
	return 0;
}

void theia_kevent_exit(void)
{
	struct workqueue_struct *wq;
	unsigned long flags;

	spin_lock_irqsave(&theia_wq_lock, flags);
	atomic_set(&theia_exiting, 1);
	wq = theia_wq;
	theia_wq = NULL;
	spin_unlock_irqrestore(&theia_wq_lock, flags);

	if (wq) {
		flush_workqueue(wq);
		destroy_workqueue(wq);
	}
	genl_unregister_family(&theia_genl_family);
	mutex_lock(&theia_nl_mutex);
	theia_kevent_portid = 0;
	mutex_unlock(&theia_nl_mutex);
}
